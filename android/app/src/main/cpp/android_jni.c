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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unwind.h>
#include <ucontext.h>
#include <dlfcn.h>

#include <android/log.h>

#include "gba_hw.h"
#include "ppu.h"

/* The decompiled game's entry point (src/main.c). */
extern void AgbMain(void);

#define TMC_WIDTH  PORT_SCREEN_WIDTH
#define TMC_HEIGHT PORT_SCREEN_HEIGHT
#define TMC_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "tmc", __VA_ARGS__)

/* ---- crash diagnostics -------------------------------------------------
 * Log the faulting address, the crashing instruction pointer and a
 * symbolized backtrace to logcat so a native crash can be pinpointed.
 * The NDK has no execinfo/backtrace, but it provides _Unwind_Backtrace via
 * <unwind.h>; dladdr resolves the global symbol nearest each IP. */
struct CrashCtx {
    void* frames[32];
    int   count;
};

static _Unwind_Reason_Code crashTrace(struct _Unwind_Context* ctx, void* arg) {
    struct CrashCtx* c = (struct CrashCtx*)arg;
    if (c->count < 32) {
        c->frames[c->count++] = (void*)_Unwind_GetIP(ctx);
    }
    return _URC_NO_REASON;
}

/* Log one IP, resolving it with dladdr when possible. */
static void symAt(int idx, uintptr_t ip) {
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (ip != 0 && dladdr((void*)ip, &info) != 0 && info.dli_sname != NULL) {
        TMC_LOGE("    #%d  %p  %s+0x%x", idx, (void*)ip, info.dli_sname,
                 (unsigned)(ip - (uintptr_t)info.dli_saddr));
    } else {
        TMC_LOGE("    #%d  %p  (no symbol)", idx, (void*)ip);
    }
}

/* Extract the faulting program counter from the signal context. */
static uintptr_t crashPc(void* ctx) {
#if defined(__aarch64__)
    return (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.pc;
#elif defined(__arm__)
    return (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.arm_pc;
#elif defined(__i386__) || defined(__x86_64__)
    return (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.gregs[REG_RIP];
#else
    (void)ctx;
    return 0;
#endif
}

static void sigHandler(int sig, siginfo_t* si, void* ctx) {
    char tname[64] = {0};
    pthread_getname_np(pthread_self(), tname, sizeof(tname));
    uintptr_t pc = crashPc(ctx);

    TMC_LOGE("tmc: signal %d on thread '%s', fault addr=%p, crash pc=%p "
             "(EWRAM=%p IWRAM=%p VRAM=%p OAM=%p PLTT=%p I/O=%p)",
             sig, tname, si->si_addr, (void*)pc,
             (void*)gEwram, (void*)gIwram, (void*)gVram,
             (void*)gOam, (void*)gPltt, (void*)gIoRegs);
    symAt(-1, pc);

    struct CrashCtx c;
    c.count = 0;
    _Unwind_Backtrace(crashTrace, &c);
    TMC_LOGE("tmc: backtrace (%d frames):", c.count);
    for (int i = 0; i < c.count; i++) {
        symAt(i, (uintptr_t)c.frames[i]);
    }

    /* Restore the default handler and re-raise so the process terminates
     * with the original signal (visible in logcat / tombstone). */
    signal(sig, SIG_DFL);
    raise(sig);
}

static void installCrashHandlers(void) {
    struct sigaction sa;
    sa.sa_sigaction = sigHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
}

/* ---- framebuffer (RGBA8888) + access mutex ---- */
static uint8_t  sRgba[TMC_WIDTH * TMC_HEIGHT * 4];
static pthread_mutex_t sFbMutex = PTHREAD_MUTEX_INITIALIZER;
static jobject  sRgbaBuffer = NULL; /* cached direct ByteBuffer wrapper */
static unsigned sRenderFrames = 0;  /* diagnostics: frames copied to sRgba */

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

    /* Install crash handlers first, so any fault (including during init)
     * produces a useful logcat backtrace. */
    installCrashHandlers();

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
        TMC_LOGE("tmc: cannot load ROM '%s'", romStr);
        if (romPath != NULL) (*env)->ReleaseStringUTFChars(env, romPath, romStr);
        if (eepStr != NULL) (*env)->ReleaseStringUTFChars(env, eepromPath, eepStr);
        return -3;
    }
    TMC_LOGE("tmc: loaded %u-byte ROM '%s'", romSize, romStr);

    /* Map the GBA address space at its real addresses. */
    Port_HwInit();

    /* Log host addresses of the shared static framebuffer objects so a crash
     * fault addr can be mapped back to a specific object in the backtrace. */
    TMC_LOGE("tmc: static addrs sRgba=%p sFbMutex=%p gFramebuffer=%p",
             (void*)sRgba, (void*)&sFbMutex, (void*)gFramebuffer);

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

    TMC_LOGE("tmc: entering AgbMain on game thread");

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
    if (sRenderFrames < 30) {
        TMC_LOGE("tmc: copyFrameRgba frame #%u (gFramebuffer=%p)",
                 sRenderFrames, (void*)gFramebuffer);
    }
    sRenderFrames++;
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
