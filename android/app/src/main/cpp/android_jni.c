/*
 * android/app/src/main/cpp/android_jni.c
 *
 * JNI bridge between the Android app (org.tmc.TmcNative) and the native
 * Minish Cap port. Responsibilities:
 *
 *   nativeInit(romPath, eepromPath)
 *       Load the GBA ROM from disk, map the GBA address space, place the
 *       ROM at 0x08000000, init the EEPROM chip, and start AgbMain() on a
 *       dedicated game thread. Returns 0 on success, non-zero on failure.
 *
 *   nativeSetKeys(held)
 *       Push the current keypad state (GBA KEYINPUT bit layout, see
 *       KEYS_MASK / Port_SetKeys) into the emulated KEYINPUT register.
 *
 *   nativeGetFrameRgba()
 *       Copy the latest rendered frame (RGB565, 240x160) into a static
 *       RGBA8888 buffer and return it as a direct java.nio.ByteBuffer
 *       (240*160*4 bytes) for the Java side to blit to a Surface.
 *
 * The game self-paces: AgbMain() -> VBlankIntrWait() -> Port_ArmFrameDoneAndWait()
 * sleeps to 59.7275 Hz, fires vblank and renders a frame into gFramebuffer.
 * This file only surfaces the finished frame and the keypad state.
 */
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gba_hw.h"
#include "ppu.h"

/* The decompiled game's entry point (src/main.c). */
extern void AgbMain(void);

#define TMC_WIDTH  PORT_SCREEN_WIDTH
#define TMC_HEIGHT PORT_SCREEN_HEIGHT

/* ---- framebuffer (RGBA8888) + access mutex ---- */
static uint8_t  sRgba[TMC_WIDTH * TMC_HEIGHT * 4];
static pthread_mutex_t sFbMutex = PTHREAD_MUTEX_INITIALIZER;
static jobject  sRgbaBuffer = NULL; /* cached direct ByteBuffer wrapper */

/* ---- game thread ---- */
static pthread_t sGameThread;
static int       sGameStarted = 0;

static void* runGame(void* arg) {
    (void)arg;
    AgbMain();
    return NULL;
}

/* Read a file into a freshly allocated buffer. Returns NULL on failure. */
static uint8_t* loadFile(const char* path, uint32_t* outSize) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    uint8_t* buf = (uint8_t*)malloc((size_t)size);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *outSize = (uint32_t)size;
    return buf;
}

JNIEXPORT jint JNICALL Java_org_tmc_TmcNative_nativeInit(
        JNIEnv* env, jclass clazz, jstring romPath, jstring eepromPath) {
    (void)clazz;
    if (sGameStarted) {
        return -1;
    }

    const char* romStr = (romPath != NULL)
        ? (*env)->GetStringUTFChars(env, romPath, NULL) : NULL;
    const char* eepStr = (eepromPath != NULL)
        ? (*env)->GetStringUTFChars(env, eepromPath, NULL) : NULL;
    if (romStr == NULL) {
        if (romPath != NULL) (*env)->ReleaseStringUTFChars(env, romPath, romStr);
        if (eepStr != NULL) (*env)->ReleaseStringUTFChars(env, eepromPath, eepStr);
        return -2;
    }

    uint32_t romSize = 0;
    uint8_t* rom = loadFile(romStr, &romSize);
    if (rom == NULL) {
        fprintf(stderr, "tmc: cannot load ROM '%s'\n", romStr);
        if (romPath != NULL) (*env)->ReleaseStringUTFChars(env, romPath, romStr);
        if (eepStr != NULL) (*env)->ReleaseStringUTFChars(env, eepromPath, eepStr);
        return -3;
    }

    /* Map the GBA address space at its real addresses. */
    Port_HwInit();

    /* Place the ROM at 0x08000000 (Port_SetRom copies it into the mapping). */
    Port_SetRom(rom, romSize);
    free(rom); /* Port_SetRom made its own copy */

    /* EEPROM persistence (path may be NULL -> default). */
    if (eepStr != NULL) {
        Port_EepromInit(eepStr);
        (*env)->ReleaseStringUTFChars(env, eepromPath, eepStr);
    } else {
        Port_EepromInit("tmc_eeprom.bin");
    }
    if (romPath != NULL) (*env)->ReleaseStringUTFChars(env, romPath, romStr);

    /* Start the game on its own thread. */
    if (pthread_create(&sGameThread, NULL, runGame, NULL) != 0) {
        return -4;
    }
    pthread_detach(sGameThread);
    sGameStarted = 1;
    return 0;
}

JNIEXPORT void JNICALL Java_org_tmc_TmcNative_nativeSetKeys(
        JNIEnv* env, jclass clazz, jint held) {
    (void)env;
    (void)clazz;
    Port_SetKeys((u16)(held & 0x03FF));
}

/* Convert the RGB565 framebuffer to RGBA8888 under the frame lock. */
static void copyFrameRgba(void) {
    pthread_mutex_lock(&sFbMutex);
    for (int i = 0; i < TMC_WIDTH * TMC_HEIGHT; i++) {
        uint16_t c = gFramebuffer[i];
        uint8_t r = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
        uint8_t g = (uint8_t)(((c >> 5) & 0x3F) * 255 / 63);
        uint8_t b = (uint8_t)((c & 0x1F) * 255 / 31);
        uint8_t* px = sRgba + i * 4;
        px[0] = r;
        px[1] = g;
        px[2] = b;
        px[3] = 0xFF;
    }
    pthread_mutex_unlock(&sFbMutex);
}

JNIEXPORT jobject JNICALL Java_org_tmc_TmcNative_nativeGetFrameRgba(
        JNIEnv* env, jclass clazz) {
    (void)clazz;
    copyFrameRgba();
    if (sRgbaBuffer == NULL) {
        sRgbaBuffer = (*env)->NewDirectByteBuffer(env, sRgba,
                                                  (jlong)(TMC_WIDTH * TMC_HEIGHT * 4));
    }
    return sRgbaBuffer;
}
