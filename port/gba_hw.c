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

/* PORT_LOGE is defined in gba_hw.h. */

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

/* gGfxGroups: ROM-backed table of GfxItem* pointers (declared as
 * `extern const GfxItem* gGfxGroups[]` in the game code). The ROM table at
 * 0x08100aa8 holds 139 entries of 4-byte GBA ROM addresses; on the host we
 * need 8-byte pointers, so Port_InitGfxGroups copies and widens each entry
 * after the ROM is mapped. Defined here (not in asm_stubs.c) so the linker
 * resolves the game's extern reference to this real array. */
const void* gGfxGroups[256];

/* gPaletteGroups: ROM-backed table of PaletteGroup* pointers (declared as
 * `extern const PaletteGroup* gPaletteGroups[]` in the game code). The ROM
 * table at 0x080ff850 holds 208 entries of 4-byte GBA ROM addresses; on the
 * host we need 8-byte pointers, so Port_InitPaletteGroups copies and widens
 * each entry after the ROM is mapped. */
const void* gPaletteGroups[256];

/* Forward declarations: these are defined below Port_SetRom but called from
 * it, so the NDK compiler needs explicit prototypes (implicit declarations
 * conflict with the void return type). */
void Port_InitGfxGroups(void);
void Port_InitPaletteGroups(void);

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
    /* The ROM is provided as a host buffer; copy it into mappings placed at
     * the GBA cartridge ROM window bases so absolute ROM reads work. A
     * 16 MiB cartridge is mirrored across 0x08000000, 0x0A000000 and
     * 0x0C000000 on real hardware; the decompiled code (and DMA descriptors)
     * addresses the upper mirrors, so map all three to the same image. */
    u32 romBases[] = { 0x08000000u, 0x0A000000u, 0x0C000000u };
    u8* primary = NULL;
    for (size_t i = 0; i < sizeof(romBases) / sizeof(romBases[0]); i++) {
        u8* p = mapFixed(romBases[i], (size_t)romSize, PROT_READ | PROT_WRITE);
        if (p == NULL) {
            PORT_LOGE("tmc: ROM mmap at 0x%08lx failed; ROM mirror %zu "
                      "unmapped (absolute ROM accesses there will fault)",
                      (unsigned long)romBases[i], i);
            continue;
        }
        memcpy(p, rom, romSize);
        if (i == 0) {
            primary = p;
        }
    }
    if (primary == NULL) {
        /* Absolute ROM reads will not resolve without a fixed mapping; warn
         * loudly so the crash is not mysterious. */
        PORT_LOGE("tmc: ROM mmap at 0x08000000 failed; absolute ROM "
                  "accesses will not work (host-buffer fallback only)");
        sRom = (u8*)rom; // fall back to the host buffer (no absolute ROM map)
        sRomSize = romSize;
        return;
    }
    sRom = primary;
    sRomSize = romSize;

    /* Initialize gGfxGroups from the ROM table at 0x08100aa8. The ROM holds
     * 4-byte GBA pointers; widen each to a host pointer so the game's
     * `gGfxGroups[group]` (8-byte load on x86-64/arm64) reads correctly. */
    Port_InitGfxGroups();

    /* Initialize gPaletteGroups from the ROM table at 0x080ff850 (same
     * widening approach as gGfxGroups). */
    Port_InitPaletteGroups();
}

void Port_InitGfxGroups(void) {
    if (sRom == NULL) {
        return;
    }
    /* ROM table at 0x08100aa8: 139 entries (entry 0 = NULL, then 138
     * pointers to GfxItem arrays in ROM). */
    const u32* romTable = (const u32*)(sRom + (0x08100aa8u - 0x08000000u));
    for (int i = 0; i < 256; i++) {
        u32 ptr = romTable[i];
        if (ptr == 0 || ptr == 0xFFFFFFFF) {
            gGfxGroups[i] = NULL;
        } else {
            /* GBA ROM pointer -> host pointer (ROM is mapped at 0x08000000). */
            gGfxGroups[i] = (const void*)(uintptr_t)ptr;
        }
    }
}

void Port_InitPaletteGroups(void) {
    if (sRom == NULL) {
        return;
    }
    /* ROM table at 0x080ff850: 208 entries (entry 0 = NULL, then 207
     * pointers to PaletteGroup arrays in ROM). */
    const u32* romTable = (const u32*)(sRom + (0x080ff850u - 0x08000000u));
    for (int i = 0; i < 256; i++) {
        u32 ptr = romTable[i];
        if (ptr == 0 || ptr == 0xFFFFFFFF) {
            gPaletteGroups[i] = NULL;
        } else {
            /* GBA ROM pointer -> host pointer (ROM is mapped at 0x08000000). */
            gPaletteGroups[i] = (const void*)(uintptr_t)ptr;
        }
    }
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

/* True if a 32-bit GBA address falls inside a region the port has mapped at
 * its real address. Used by the DMA engine to skip (rather than fault on)
 * descriptors that point outside the emulated address space. */
static int isGbaMapped(u32 addr) {
    struct { u32 base; u32 size; } regions[] = {
        { 0x02000000u, 0x40000u }, /* EWRAM */
        { 0x03000000u, 0x9000u },  /* IWRAM */
        { 0x04000000u, 0x1000u },  /* I/O */
        { 0x05000000u, 0x0400u },  /* palette */
        { 0x06000000u, 0x18000u }, /* VRAM */
        { 0x07000000u, 0x0400u },  /* OAM */
        { 0x08000000u, sRomSize }, /* ROM window 0 */
        { 0x0A000000u, sRomSize }, /* ROM window 1 (mirror) */
        { 0x0C000000u, sRomSize }, /* ROM window 2 (mirror) */
        { 0x0E000000u, 0x10000u }, /* FLASH */
    };
    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); i++) {
        if (addr >= regions[i].base && addr < regions[i].base + regions[i].size) {
            return 1;
        }
    }
    return 0;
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

/* The 0xD000000 EEPROM window is mmap'd in Port_HwInit. Direct accesses
 * (e.g. REG_EEPROM = *(vu16*)0xd000000, used to poll the EEPROM status)
 * read/write that mapping. eepromFeed/eepromRead keep it in sync with the
 * emulated command stream by writing through eepromWindowSet. */
static void eepromWindowSet(u16 v) {
    volatile u8* w = (volatile u8*)(uintptr_t)0x0D000000u;
    w[0] = (u8)(v & 0xFF);
    w[1] = (u8)(v >> 8);
    w[2] = (u8)(v & 0xFF);
    w[3] = (u8)(v >> 8);
}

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
                eepromWindowSet(0x0001); // write-complete ack for the poll
            }
            break;

        case EEPROM_READ_DATA:
            /* The game never writes during the read-data phase. */
            break;
    }
}

/* Produce one halfword read from the EEPROM window. */
static u16 eepromRead(void) {
    u16 v;
    if (sEepromPhase == EEPROM_READ_DATA) {
        if (sEepromBitIdx < 4) {
            sEepromBitIdx++;
            v = 0xFFFF; // junk
        } else if (sEepromBitIdx < 68) {
            u32 block = sEepromAddr & (sEepromBlocks - 1);
            u64 data = 0;
            memcpy(&data, sEepromBuf + block * 8, 8);
            u32 bitIdx = sEepromBitIdx - 4;
            u32 bit = (data >> (63 - bitIdx)) & 1;
            sEepromBitIdx++;
            v = bit ? 0x0001 : 0x0000;
        } else {
            sEepromPhase = EEPROM_IDLE;
            v = 0xFFFF;
        }
    } else if (sEepromPhase == EEPROM_IDLE && sEepromLastCmd == 0) {
        // Ack poll after a completed write.
        v = 0x0001;
    } else {
        v = 0xFFFF;
    }
    eepromWindowSet(v);
    return v;
}

/* Public wrappers: the EEPROM command stream can be driven directly from
 * host code (e.g. DMA3Transfer in the save system) without going through
 * the DMA engine, whose 32-bit registers cannot hold a 64-bit host pointer. */
void Port_EepromFeed(u16 value) {
    eepromFeed(value);
}

u16 Port_EepromRead(void) {
    return eepromRead();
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

        PORT_LOGE("tmc: DMA ch%d enable sad=0x%08lx dad=0x%08lx ctrl=0x%04x "
                  "len=%u unit=%u nbytes=%u",
                  ch, (unsigned long)sad, (unsigned long)dad, ctrl, len, unit,
                  nbytes);

        /* Skip descriptors whose endpoints fall outside the emulated address
         * space: a raw access there would fault the host process. Log once
         * per bad descriptor so the offending setup can be traced. */
        if (!inEepromWindow(dad) && !inEepromWindow(sad) &&
            (!isGbaMapped(sad) || !isGbaMapped(dad))) {
            PORT_LOGE("tmc: DMA ch%d skipped (unmapped endpoint sad=0x%08lx "
                      "dad=0x%08lx)", ch, (unsigned long)sad,
                      (unsigned long)dad);
            wr32(base + 8, cnt & ~(DMA_ENABLE << 16));
            continue;
        }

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

    // Execute any DMA descriptors the vblank interrupt (or earlier code in
    // the frame) queued. Port_RunDMA is also pumped by DmaWait, but running
    // it once per frame covers async DMA that has no explicit DmaWait.
    Port_RunDMA();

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

    /* EEPROM window (0xD000000, 4 bytes): mapped so direct accesses
     * (REG_EEPROM polls) do not fault. eepromFeed/eepromRead keep the
     * mapping in sync with the command stream via eepromWindowSet. */
    if (mapFixed(0x0D000000, 4, PROT_READ | PROT_WRITE) == NULL) {
        PORT_LOGE("tmc: FATAL: EEPROM window 0xD000000 could not be mapped");
    }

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
    /* GBA reset value for KEYINPUT: all bits 1 = no key pressed (active-low).
     * Without this, ReadKeyInput() computes ~0 & KEYS_MASK = all keys pressed,
     * triggering DoSoftReset() -> SoftReset() which zeroes REG_IME/REG_IE and
     * the vblank interrupt is never dispatched, so WaitForNextFrame spins
     * forever. */
    *(vu16*)(gIoRegs + REG_OFFSET_KEYINPUT) = (u16)KEYS_MASK;
}
