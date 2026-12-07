/*
 * port/syscalls.c
 *
 * Native implementations of the GBA BIOS system calls the game uses,
 * with the same semantics as the ARM BIOS routines:
 *
 *   svc 0x1  RegisterRamReset   svc 0x6  Div
 *   svc 0x5  VBlankIntrWait     svc 0x8  Sqrt
 *   svc 0xB  CpuSet             svc 0xE  BgAffineSet
 *   svc 0xF  ObjAffineSet       svc 0x11 LZ77UnCompWram
 *   svc 0x12 LZ77UnCompVram     svc 0x19 SoundBiasReset/Set
 *
 * Also provides Random() (the game's LCG, previously in assembly),
 * ram_IntrMain() (the interrupt dispatcher previously in assembly) and
 * the DivAndMod helper used by the shadow syscall.h.
 */
#include <math.h>
#include <string.h>

#include "gba_hw.h"
#include "gba/io_reg.h"
#include "gba/macro.h"
#include "gba/multi_boot.h"
#include "gba/syscall.h"

/* Diagnostic: log entry into each BIOS syscall so that if the process aborts
 * during init, logcat shows the last syscall reached before the abort. */
#define SYS_LOG(name) PORT_LOGE("tmc: syscall %s", name)

/* The game's RNG state. Defined here (it lived in assembly in the ROM);
 * the asm Random() below is reimplemented natively. */
u32 gRand;

/* ------------------------------------------------------------------ */
/* Random (LCG from asm/src/code_08000E44.s)                           */
/* ------------------------------------------------------------------ */

u32 Random(void) {
    u32 t = gRand + (gRand << 1);
    t = (t >> 13) | (t << 19); // rotate right by 13
    gRand = t;
    return t >> 1;
}

/* ------------------------------------------------------------------ */
/* Division                                                            */
/* ------------------------------------------------------------------ */

s32 Div(s32 num, s32 denom) {
    if (denom == 0) {
        return 0;
    }
    return num / denom;
}

struct Port_DivModResult Port_DivMod(s32 num, s32 denom) {
    struct Port_DivModResult r;
    if (denom == 0) {
        r.lo = 0;
        r.hi = 0;
        return r;
    }
    r.lo = num / denom;
    r.hi = num % denom;
    return r;
}

/* ------------------------------------------------------------------ */
/* Math helpers                                                        */
/* ------------------------------------------------------------------ */

u16 Sqrt(u32 num) {
    return (u16)(u32)sqrtf((float)num);
}

/* Declared by the ROM's syscall.h but unused by the decompiled code;
 * returns the angle in 1/4096 of a circle (best-effort semantics). */
u16 ArcTan2(s16 x, s16 y) {
    double angle = atan2((double)y, (double)x);
    if (angle < 0) {
        angle += 2 * M_PI;
    }
    return (u16)(angle / (2 * M_PI) * 4096.0);
}

/* ------------------------------------------------------------------ */
/* CPU block transfers (svc 0xB / fast variant)                        */
/* ------------------------------------------------------------------ */

void CpuSet(const void* srcIn, void* destIn, u32 control) {
    SYS_LOG("CpuSet");
    void* src = (void*)(uintptr_t)srcIn;
    void* dest = (void*)(uintptr_t)destIn;
    u32 unit = (control & CPU_SET_32BIT) ? 4 : 2;
    u32 count = control & 0x1FFFFF;

    if (control & CPU_SET_SRC_FIXED) {
        u32 value;
        memcpy(&value, src, unit);
        u8* d = (u8*)dest;
        for (u32 i = 0; i < count; i++) {
            memcpy(d + i * unit, &value, unit);
        }
    } else {
        memcpy(dest, src, count * unit);
    }
}

void CpuFastSet(const void* srcIn, void* destIn, u32 control) {
    SYS_LOG("CpuFastSet");
    void* src = (void*)(uintptr_t)srcIn;
    void* dest = (void*)(uintptr_t)destIn;
    u32 count = control & 0xFFFFF; // 32-bit units

    if (control & CPU_FAST_SET_SRC_FIXED) {
        u32 value;
        memcpy(&value, src, 4);
        u8* d = (u8*)dest;
        for (u32 i = 0; i < count; i++) {
            memcpy(d + i * 4, &value, 4);
        }
    } else {
        memcpy(dest, src, count * 4);
    }
}

/* ------------------------------------------------------------------ */
/* Affine matrix setup (svc 0xE / 0xF)                                 */
/* ------------------------------------------------------------------ */
/*
 * Algorithm mirrors the GBA BIOS (and mGBA's HLE oracle):
 *   [ pa  pb ]   [ sx·cosθ   -sx·sinθ ]
 *   [ pc  pd ] = [ sy·sinθ   sy·cosθ  ]
 * with θ from the high byte of the rotation/alpha field, scales taken
 * as 16.8 fixed, and the translation derived from the reference point.
 */

void BgAffineSet(struct BgAffineSrcData* src, struct BgAffineDstData* dest, s32 count) {
    for (s32 i = 0; i < count; i++) {
        float ox = (float)(s32)src[i].texX / 256.0f;
        float oy = (float)(s32)src[i].texY / 256.0f;
        float cx = (float)src[i].scrX;
        float cy = (float)src[i].scrY;
        float sx = (float)src[i].sx / 256.0f;
        float sy = (float)src[i].sy / 256.0f;
        float theta = ((float)(src[i].alpha >> 8) / 128.0f) * (float)M_PI;

        float a = cosf(theta);
        float b = sinf(theta);
        float c = b;
        float d = a;

        a *= sx;
        b = -b * sx;
        c *= sy;
        d *= sy;

        float rx = ox - (a * cx + b * cy);
        float ry = oy - (c * cx + d * cy);

        dest[i].pa = (s16)(a * 256.0f);
        dest[i].pb = (s16)(b * 256.0f);
        dest[i].pc = (s16)(c * 256.0f);
        dest[i].pd = (s16)(d * 256.0f);
        dest[i].dx = (s32)(rx * 256.0f);
        dest[i].dy = (s32)(ry * 256.0f);
    }
}

void ObjAffineSet(struct ObjAffineSrcData* src, void* destIn, s32 count, s32 offset) {
    u16* dest = (u16*)(void*)(uintptr_t)destIn;

    /* Object affine matrices live in OAM itself: matrix i sits at
     * OAM + 6 + i*32 with pa/pb/pc/pd at byte offsets 0/8/16/24.
     * The BIOS "offset" parameter (8 for objects) is the halfword
     * spacing between matrix entries; elements are written at
     * 0 / offset/2 / offset / offset*3/2 halfwords, and each matrix
     * advances the destination by offset*2 halfwords (32 bytes). */
    for (s32 i = 0; i < count; i++) {
        float sx = (float)src[i].xScale / 256.0f;
        float sy = (float)src[i].yScale / 256.0f;
        float theta = ((float)(src[i].rotation >> 8) / 128.0f) * (float)M_PI;

        float a = cosf(theta);
        float b = sinf(theta);
        float c = b;
        float d = a;

        a *= sx;
        b = -b * sx;
        c *= sy;
        d *= sy;

        u16* m = dest + i * offset * 2;
        m[0] = (u16)(s16)(a * 256.0f);
        m[offset / 2] = (u16)(s16)(b * 256.0f);
        m[offset] = (u16)(s16)(c * 256.0f);
        m[offset * 3 / 2] = (u16)(s16)(d * 256.0f);
    }
}

/* ------------------------------------------------------------------ */
/* LZ77 decompression (svc 0x11 / 0x12)                                */
/* ------------------------------------------------------------------ */

static void lz77UnComp(const void* srcIn, void* destIn) {
    void* src = (void*)(uintptr_t)srcIn;
    void* dest = (void*)(uintptr_t)destIn;
    const u8* s = (const u8*)src;
    u8* d = (u8*)dest;

    while (1) {
        u32 ctrl = *(const u32*)s;
        s += 4;
        for (int i = 0; i < 8; i++) {
            if (ctrl & 0x80000000) {
                *d++ = *s++;
            } else {
                u32 len = (ctrl >> 12) & 0x0FFF;
                u32 off = (ctrl & 0x0FFF) + 1;
                const u8* ref = d - off;
                for (u32 k = 0; k < len + 3; k++) {
                    *d++ = ref[k];
                }
            }
            ctrl <<= 1;
        }
    }
}

void LZ77UnCompWram(const void* src, void* dest) {
    SYS_LOG("LZ77UnCompWram");
    lz77UnComp(src, dest);
}

void LZ77UnCompVram(const void* src, void* dest) {
    SYS_LOG("LZ77UnCompVram");
    lz77UnComp(src, dest);
}

/* ------------------------------------------------------------------ */
/* RL decompression (declared by the ROM, unused by current code)      */
/* ------------------------------------------------------------------ */

static void rlUnComp(const void* srcIn, void* destIn) {
    void* src = (void*)(uintptr_t)srcIn;
    void* dest = (void*)(uintptr_t)destIn;
    const u8* s = (const u8*)src;
    u8* d = (u8*)dest;

    while (1) {
        u8 ctrl = *s++;
        if (ctrl == 0) {
            break;
        }
        if (ctrl & 0x80) {
            u32 len = (ctrl >> 4) + 3;
            u32 off = ((ctrl & 0x0F) << 8) | *s++;
            const u8* ref = d - off;
            for (u32 k = 0; k < len; k++) {
                *d++ = ref[k];
            }
        } else if (ctrl & 0x40) {
            u32 len = ctrl & 0x3F;
            for (u32 k = 0; k < len; k++) {
                *d++ = *s++;
            }
        } else {
            u32 len = ctrl + 3;
            for (u32 k = 0; k < len; k++) {
                *d++ = *s++;
            }
        }
    }
}

void RLUnCompWram(const void* src, void* dest) {
    SYS_LOG("RLUnCompWram");
    rlUnComp(src, dest);
}

void RLUnCompVram(const void* src, void* dest) {
    SYS_LOG("RLUnCompVram");
    rlUnComp(src, dest);
}

/* ------------------------------------------------------------------ */
/* Reset / sound bias / multi boot                                     */
/* ------------------------------------------------------------------ */

void RegisterRamReset(u32 resetFlags) {
    SYS_LOG("RegisterRamReset");
    if (resetFlags & RESET_EWRAM) {
        memset(gEwram, 0, sizeof(gEwram));
    }
    if (resetFlags & RESET_IWRAM) {
        memset(gIwram, 0, sizeof(gIwram));
    }
    if (resetFlags & RESET_PALETTE) {
        memset(gPltt, 0, sizeof(gPltt));
    }
    if (resetFlags & RESET_VRAM) {
        memset(gVram, 0, sizeof(gVram));
    }
    if (resetFlags & RESET_OAM) {
        memset(gOam, 0, sizeof(gOam));
    }
    if (resetFlags & RESET_REGS) {
        memset(gIoRegs, 0, sizeof(gIoRegs));
        /* GBA reset value: KEYINPUT all 1s = no key pressed. Must be restored
         * after zeroing I/O; otherwise all keys read as pressed and trigger a
         * soft reset that zeroes REG_IME/REG_IE, hanging the vblank wait. */
        *(vu16*)(gIoRegs + REG_OFFSET_KEYINPUT) = (u16)KEYS_MASK;
    }
    /* SIO / sound register ranges are part of the I/O file. */
}

void SoftReset(u32 resetFlags) {
    (void)resetFlags;
    REG_IME = 0;
    REG_IE = 0;
    REG_IF = 0;
    RegisterRamReset(RESET_ALL);
}

void SoundBiasReset(void) {
}

void SoundBiasSet(void) {
}

int MultiBoot(struct MultiBootParam* mp) {
    (void)mp;
    return -1; // no multi-boot slave in the native port
}

/* ------------------------------------------------------------------ */
/* VBlank wait / interrupt dispatcher                                  */
/* ------------------------------------------------------------------ */

void VBlankIntrWait(void) {
    SYS_LOG("VBlankIntrWait");
    Port_ArmFrameDoneAndWait();
}

/* Defined in src/interrupts.c; called by the port's interrupt dispatch. */
extern void VBlankIntr(void);
extern void HBlankIntr(void);

void ram_IntrMain(void) {
    u16 flags = REG_IF;
    REG_IF = 0;
    if (flags & INTR_FLAG_VBLANK) {
        VBlankIntr();
    }
    if (flags & INTR_FLAG_HBLANK) {
        HBlankIntr();
    }
}
