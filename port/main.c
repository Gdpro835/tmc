/*
 * port/main.c
 *
 * Native port entry point. Loads a Minish Cap GBA ROM image, maps the GBA
 * address space at its real addresses, initialises the emulated hardware
 * core, and hands control to the decompiled game's AgbMain() — the same
 * entry point the ROM's crt0.s would call on hardware.
 *
 * Usage: tmc <rom.gba> [eeprom.bin]
 *
 * The ROM is required (the repository contains no game assets); the
 * optional second argument is a path for the persisted EEPROM save file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <execinfo.h>

#include "gba_hw.h"

/* The decompiled game's entry point (src/main.c). */
extern void AgbMain(void);

static void sigHandler(int sig, siginfo_t* si, void* ctx) {
    (void)ctx;
    fprintf(stderr, "\ntmc: signal %d (si_addr=%p) at:\n",
            sig, si->si_addr);
    void* frames[64];
    int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, 2);
    _exit(128 + sig);
}

static u8* loadRom(const char* path, u32* outSize) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "tmc: cannot open ROM '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        fprintf(stderr, "tmc: ROM '%s' is empty\n", path);
        return NULL;
    }
    u8* buf = (u8*)malloc((size_t)size);
    if (buf == NULL) {
        fclose(f);
        fprintf(stderr, "tmc: out of memory loading ROM\n");
        return NULL;
    }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        fprintf(stderr, "tmc: failed to read ROM '%s'\n", path);
        return NULL;
    }
    fclose(f);
    *outSize = (u32)size;
    return buf;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <rom.gba> [eeprom.bin]\n", argv[0]);
        return 1;
    }

    /* Install crash handlers so faults print a useful backtrace. */
    struct sigaction sa;
    sa.sa_sigaction = sigHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);

    u32 romSize;
    u8* rom = loadRom(argv[1], &romSize);
    if (rom == NULL) {
        return 1;
    }

    /* Map the GBA address space at its real addresses. */
    Port_HwInit();

    /* Place the ROM at 0x08000000. */
    Port_SetRom(rom, romSize);

    /* EEPROM persistence (optional). */
    const char* eepromPath = (argc >= 3) ? argv[2] : "tmc_eeprom.bin";
    Port_EepromInit(eepromPath);

    fprintf(stderr, "tmc: loaded %u-byte ROM, entering AgbMain\n", romSize);

    /* Run the game. AgbMain() never returns on hardware; the port's
     * VBlankIntrWait() paces frames, fires vblank interrupts and renders. */
    AgbMain();

    Port_EepromFlush();
    return 0;
}
