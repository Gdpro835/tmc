/*
 * port/gba_hw.c
 *
 * Emulated GBA hardware core: memory regions, address translation, DMA,
 * timers, interrupts, keypad, vblank pacing and the EEPROM chip.
 */
#include "gba_hw.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "gba/io_reg.h"
#include "gba/macro.h"

/* Portable error logging: logcat on Android, stderr on the desktop. */
#ifdef __ANDROID__
#include <android/log.h>
#define PORT_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "tmc", __VA_ARGS__)
#else
#define PORT_LOGE(...) fprintf(stderr, __VA_ARGS__)
#endif

/* ------------------------------------------------------------------ */
/* Memory regions                                                      */
/* ------------------------------------------------------------------ */

/*
 * The GBA address space is mapped at its real addresses with mmap, so
 * the unmodified game code (C globals linked at 0x02000000/0x03000000
 * and absolute-address accesses like 0x02001b40 / 0x0600d000) all resolve
 * to the same memory. The EEPROM window (0xD000000) is not mapped; it is
 * intercepted by the DMA engine before any address translation.
 */

u8* gEwram;   // 0x02000000, 256 KiB
u8* gIwram;   // 0x03000000, 32 KiB
u8* gVram;    // 0x06000000, 96 KiB
u8* gOam;     // 0x07000000, 1 KiB
u8* gPltt;    // 0x05000000, 1 KiB
u8* gIoRegs;  // 0x04000000, I/O registers
u8* gFlash;   // 0x0E000000, 64 KiB flash (save data)

static u8* sRom;
static u32 sRomSize;

/* mmap a region at a fixed GBA address. Returns the mapping or NULL. */
static u8* mapFixed(u32 addr, size_t size, int prot) {
    void* p = mmap((void*)(uintptr_t)addr, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        PORT_LOGE("tmc: mmap(MAP_FIXED) failed at 0x%08lx size %zu",
                  (unsigned long)addr, size);
        return NULL;
    }
    return (u8*)p;
}

void Port_SetRom(const u8* rom, u32 romSize) {
    /* The ROM is provided as a host buffer; copy it into a mapping placed
     * at 0x08000000 so absolute ROM reads work. */
    u8* p = mapFixed(0x08000000, (size_t)romSize, PROT_READ | PROT_WRITE);
    if (p == NULL) {
        /* Absolute ROM reads (0x08xxxxxx) will not resolve without a fixed
         * mapping; warn loudly so the crash is not mysterious. */
        PORT_LOGE("tmc: ROM mmap at 0x08000000 failed; absolute ROM "
                  "accesses will not work (host-buffer fallback only)");
        sRom = (u8*)rom; // fall back to the host buffer (no absolute ROM map)
        sRomSize = romSize;
        return;
    }
    memcpy(p, rom, romSize);
    sRom = p;
    sRomSize = romSize;
}

u32 Port_GetRomSize(void) {
    return sRomSize;
}

void* Port_MapAddr(u32 addr) {
    /* With mmap at real addresses, GBA addresses are already valid host
     * pointers. Host pointers pass through unchanged. The EEPROM window
     * (0xD000000) is never routed here: the DMA engine intercepts it. */
    return (void*)(uintptr_t)addr;
}

/* ------------------------------------------------------------------ */
/* DMA                                                                 */
/* ------------------------------------------------------------------ */

#define EEPROM_WINDOW_BASE 0x0D000000u
#define EEPROM_WINDOW_SIZE 0x00000004u

static inline u32 rd32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}

static inline void wr32(u8* p, u32 v) {
    memcpy(p, &v, 4);
}

static u32 dmaUnitSize(u16 ctrl) {
    u32 sel = (ctrl >> 12) & 7;
    if (sel == 2) {
        return 1; // 8-bit
    }
    if (sel == 1 || sel == 3) {
        return 4; // 32-bit (incl. "special")
    }
    return 2; // 16-bit
}

/* ---- EEPROM chip (backs the 0xD000000 window) ----
 *
 * The game bit-bangs the EEPROM over DMA3. Command streams written to
 * 0xD000000:
 *   read:  [cmd=1][addr bits, LSB-first][dummy 1][dummy 1]
 *   write: [cmd=0][dummy 1][addr bits, LSB-first][64 data bits, LSB-first]
 * Reads from 0xD000000 produce, for a read command: 4 junk halfwords
 * followed by the 64 data bits (MSB-first within each 16-bit group).
 * After a write completes, reads return an ack (bit 0 set) which the
 * game polls. Data is stored as 8-byte blocks. */

#define EEPROM_BUF_BYTES 0x2000

static u8 sEepromBuf[EEPROM_BUF_BYTES];
static u16 sEepromBlocks = 0x80; // 512 bytes = 64 blocks of 8
static u8 sEepromAddrWidth = 6;  // 6 bits for 512-byte, 14 for 8 KiB
static char sEepromPath[512];
static int sEepromDirty;

typedef enum {
    EEPROM_IDLE = 0,
    EEPROM_READ_ADDR,
    EEPROM_READ_DUMMY,
    EEPROM_READ_DATA,
    EEPROM_WRITE_DUMMY,
    EEPROM_WRITE_ADDR,
    EEPROM_WRITE_DATA,
} EepromPhase;

static EepromPhase sEepromPhase;
static u16 sEepromAddr;
static u8 sEepromBitIdx;
static u8 sEepromData[8];
static u8 sEepromAddrBitsLeft;
static int sEepromLastCmd; // for ack polling after writes

void Port_EepromSetConfig(u16 blocks, u8 addrWidth) {
    sEepromBlocks = blocks;
    sEepromAddrWidth = addrWidth;
}

void Port_EepromInit(const char* path) {
    memset(sEepromBuf, 0xFF, sizeof(sEepromBuf));
    sEepromPath[0] = '\0';
    sEepromDirty = 0;
    sEepromPhase = EEPROM_IDLE;
    sEepromLastCmd = -1;
    if (path != NULL) {
        strncpy(sEepromPath, path, sizeof(sEepromPath) - 1);
        FILE* f = fopen(path, "rb");
        if (f != NULL) {
            size_t n = fread(sEepromBuf, 1, sizeof(sEepromBuf), f);
            (void)n;
            fclose(f);
        }
    }
}

void Port_EepromFlush(void) {
    if (sEepromPath[0] != '\0' && sEepromDirty) {
        FILE* f = fopen(sEepromPath, "wb");
        if (f != NULL) {
            fwrite(sEepromBuf, 1, sizeof(sEepromBuf), f);
            fclose(f);
        }
        sEepromDirty = 0;
    }
}

static void eepromResetTransfer(void) {
    sEepromAddr = 0;
    sEepromBitIdx = 0;
    sEepromAddrBitsLeft = sEepromAddrWidth;
    memset(sEepromData, 0, sizeof(sEepromData));
}

/* Feed one halfword written to the EEPROM window. */
static void eepromFeed(u16 value) {
    u8 bit = (value & 1) ? 1 : 0;

    switch (sEepromPhase) {
        case EEPROM_IDLE:
            sEepromLastCmd = bit ? 1 : 0;
            eepromResetTransfer();
            sEepromPhase = sEepromLastCmd == 1 ? EEPROM_READ_ADDR : EEPROM_WRITE_DUMMY;
            break;

        case EEPROM_READ_ADDR:
            sEepromAddr = (sEepromAddr >> 1) | (bit ? (u16)0x8000 : (u16)0);
            if (--sEepromAddrBitsLeft == 0) {
                sEepromBitIdx = 2;
                sEepromPhase = EEPROM_READ_DUMMY;
            }
            break;

        case EEPROM_READ_DUMMY:
            if (--sEepromBitIdx == 0) {
                sEepromBitIdx = 0;
                sEepromPhase = EEPROM_READ_DATA;
            }
            break;

        case EEPROM_WRITE_DUMMY:
            sEepromPhase = EEPROM_WRITE_ADDR;
            break;

        case EEPROM_WRITE_ADDR:
            sEepromAddr = (sEepromAddr >> 1) | (bit ? (u16)0x8000 : (u16)0);
            if (--sEepromAddrBitsLeft == 0) {
                sEepromPhase = EEPROM_WRITE_DATA;
            }
            break;

        case EEPROM_WRITE_DATA:
            if (bit) {
                sEepromData[sEepromBitIdx / 8] |= (u8)(1u << (sEepromBitIdx % 8));
            } else {
                sEepromData[sEepromBitIdx / 8] &= (u8)~(1u << (sEepromBitIdx % 8));
            }
            if (++sEepromBitIdx == 64) {
                u16 block = sEepromAddr & (sEepromBlocks - 1);
                memcpy(sEepromBuf + block * 8, sEepromData, 8);
                sEepromDirty = 1;
                sEepromPhase = EEPROM_IDLE;
            }
            break;

        case EEPROM_READ_DATA:
            /* The game never writes during the read-data phase. */
            break;
    }
}

/* Produce one halfword read from the EEPROM window. */
static u16 eepromRead(void) {
    if (sEepromPhase == EEPROM_READ_DATA) {
        if (sEepromBitIdx < 4) {
            sEepromBitIdx++;
            return 0xFFFF; // junk
        }
        if (sEepromBitIdx < 68) {
            u32 block = sEepromAddr & (sEepromBlocks - 1);
            u64 data = 0;
            memcpy(&data, sEepromBuf + block * 8, 8);
            u32 bitIdx = sEepromBitIdx - 4;
            u32 bit = (data >> (63 - bitIdx)) & 1;
            sEepromBitIdx++;
            return bit ? 0x0001 : 0x0000;
        }
        sEepromPhase = EEPROM_IDLE;
        return 0xFFFF;
    }

    // Ack poll after a completed write.
    if (sEepromPhase == EEPROM_IDLE && sEepromLastCmd == 0) {
        return 0x0001;
    }
    return 0xFFFF;
}

static int inEepromWindow(u32 addr) {
    return addr >= EEPROM_WINDOW_BASE && addr < EEPROM_WINDOW_BASE + EEPROM_WINDOW_SIZE;
}

void Port_RunDMA(void) {
    for (int ch = 0; ch < 4; ch++) {
        u8* base = gIoRegs + (0xB0 + ch * 0xC);
        u32 cnt = rd32(base + 8);

        if ((cnt & (DMA_ENABLE << 16)) == 0) {
            continue;
        }

        u32 sad = rd32(base + 0);
        u32 dad = rd32(base + 4);
        u16 ctrl = (u16)(cnt >> 16);
        u32 len = cnt & 0xFFF;
        u32 unit = dmaUnitSize(ctrl);
        u32 nbytes = len * unit;

        if (inEepromWindow(dad)) {
            // DMA into the EEPROM window: feed the command stream.
            u8* s = (u8*)Port_MapAddr(sad);
            for (u32 i = 0; i < nbytes; i += unit) {
                u16 v;
                memcpy(&v, s + i, unit);
                eepromFeed(v);
            }
        } else if (inEepromWindow(sad)) {
            // DMA out of the EEPROM window: produce the response.
            u8* d = (u8*)Port_MapAddr(dad);
            for (u32 i = 0; i < nbytes; i += unit) {
                u16 v = eepromRead();
                memcpy(d + i, &v, unit);
            }
        } else {
            void* src = Port_MapAddr(sad);
            void* dst = Port_MapAddr(dad);
            if (ctrl & (DMA_SRC_FIXED << 16)) {
                u32 val = rd32((u8*)src);
                u8* d = (u8*)dst;
                for (u32 i = 0; i < nbytes; i += 4) {
                    wr32(d + i, val);
                }
            } else {
                memcpy(dst, src, nbytes);
            }
        }

        // Hardware clears the enable bit when the transfer completes.
        wr32(base + 8, cnt & ~(DMA_ENABLE << 16));
    }
}

/* ------------------------------------------------------------------ */
/* Timers / interrupts                                                 */
/* ------------------------------------------------------------------ */

static u16 sTimerVal[4];

void Port_RunTimers(void) {
    // Frame-granular timers: sufficient for game logic that polls timer
    // counters; sub-frame precision is not needed for the port.
    for (int i = 0; i < 4; i++) {
        if (sTimerVal[i] == 0xFFFF) {
            sTimerVal[i] = 0;
            Port_FireInterrupt(INTR_FLAG_TIMER0 << i);
        } else {
            sTimerVal[i]++;
        }
    }
}

void Port_FireInterrupt(u16 flag) {
    if (REG_IME == 0) {
        return;
    }
    if ((REG_IE & flag) == 0) {
        return;
    }
    REG_IF |= flag;
    /* Native port: dispatch through the C interrupt handler
     * (ram_IntrMain in port/syscalls.c) instead of the ROM's interrupt
     * vector, which would point into non-executable ROM data here. */
    extern void ram_IntrMain(void);
    ram_IntrMain();
}

/* ------------------------------------------------------------------ */
/* Keypad                                                              */
/* ------------------------------------------------------------------ */

void Port_SetKeys(u16 held) {
    /* KEYINPUT is active-low on real hardware; ReadKeyInput() inverts. */
    *(vu16*)(gIoRegs + REG_OFFSET_KEYINPUT) = (u16)(~held & KEYS_MASK);
}

/* ------------------------------------------------------------------ */
/* VBlank pacing                                                       */
/* ------------------------------------------------------------------ */

static atomic_int sFrameDone;

int Port_FrameDoneIsSet(void) {
    return atomic_load(&sFrameDone) != 0;
}

void Port_ResetFrameDone(void) {
    atomic_store(&sFrameDone, 0);
}

/* PPU render hook (defined in port/ppu.c). Declared here to keep the
 * hardware core self-contained; the port wires it in at startup. */
extern void Port_PpuRender(void);

/* Frame period for the GBA's 59.7275 Hz vblank rate (~16.7358 ms). */
#define FRAME_PERIOD_NS 16735769

/* Called by the game's VBlankIntrWait(): pace to the next vblank, fire
 * the vblank interrupt (the game's VBlankIntr performs queued vblank
 * DMA), then render the frame. */
void Port_ArmFrameDoneAndWait(void) {
    static struct timespec sNextVblank;
    static int sFirst = 1;
    struct timespec now;

    if (sFirst) {
        clock_gettime(CLOCK_MONOTONIC, &sNextVblank);
        sFirst = 0;
    }

    // Sleep until the next vblank deadline (with a small tolerance to
    // avoid drift accumulating over long sessions).
    clock_gettime(CLOCK_MONOTONIC, &now);
    while (1) {
        long elapsed = (sNextVblank.tv_sec - now.tv_sec) * 1000000000L
                     + (sNextVblank.tv_nsec - now.tv_nsec);
        if (elapsed <= 0) {
            break;
        }
        long sleepNs = elapsed > 2000000 ? elapsed - 1500000 : elapsed;
        struct timespec req = { sleepNs / 1000000000L, sleepNs % 1000000000L };
        nanosleep(&req, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
    }

    // Advance the deadline.
    sNextVblank.tv_nsec += FRAME_PERIOD_NS;
    while (sNextVblank.tv_nsec >= 1000000000L) {
        sNextVblank.tv_nsec -= 1000000000L;
        sNextVblank.tv_sec++;
    }

    atomic_store(&sFrameDone, 1);

    // Fire the vblank interrupt first: the game's VBlankIntr() performs
    // the queued vblank DMA (palette/VRAM updates) for the next frame.
    Port_FireInterrupt(INTR_FLAG_VBLANK);

    // Render the frame the game just finished setting up.
    Port_PpuRender();
}

void Port_HwInit(void) {
    gEwram  = mapFixed(0x02000000, 0x40000, PROT_READ | PROT_WRITE);
    /* 32 KiB plus one page of slack: the game stores pointer-sized values
     * at the tail of IWRAM (e.g. INTR_VECTOR at 0x03007FFC); a native
     * 64-bit store there would straddle the 0x8000 boundary, so map an
     * extra page to absorb it. */
    gIwram  = mapFixed(0x03000000, 0x9000, PROT_READ | PROT_WRITE);
    gIoRegs = mapFixed(0x04000000, 0x1000, PROT_READ | PROT_WRITE);
    gPltt   = mapFixed(0x05000000, 0x400,  PROT_READ | PROT_WRITE);
    gVram   = mapFixed(0x06000000, 0x18000, PROT_READ | PROT_WRITE);
    gOam    = mapFixed(0x07000000, 0x400,  PROT_READ | PROT_WRITE);
    gFlash  = mapFixed(0x0E000000, 0x10000, PROT_READ | PROT_WRITE);

    /* A failed fixed mapping would make every raw absolute-address access
     * fault; abort with a clear message instead of a mysterious NULL deref
     * in memset() below. */
    if (gEwram == NULL || gIwram == NULL || gIoRegs == NULL ||
        gPltt == NULL || gVram == NULL || gOam == NULL || gFlash == NULL) {
        PORT_LOGE("tmc: FATAL: one or more GBA memory regions could not be "
                  "mapped at their fixed addresses (EWRAM=%p IWRAM=%p I/O=%p "
                  "PLTT=%p VRAM=%p OAM=%p FLASH=%p)",
                  (void*)gEwram, (void*)gIwram, (void*)gIoRegs,
                  (void*)gPltt, (void*)gVram, (void*)gOam, (void*)gFlash);
        abort();
    }

    memset(gEwram, 0, 0x40000);
    memset(gIwram, 0, 0x9000);
    memset(gIoRegs, 0, 0x1000);
    memset(gPltt, 0, 0x400);
    memset(gVram, 0, 0x18000);
    memset(gOam, 0, 0x400);
    memset(gFlash, 0xFF, 0x10000);
    memset(sTimerVal, 0, sizeof(sTimerVal));
    atomic_store(&sFrameDone, 0);
}
