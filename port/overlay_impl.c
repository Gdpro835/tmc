/*
 * port/overlay_impl.c -- C reimplementations of overlay ARM functions that
 * the decompiled game code calls through function pointers stored in IWRAM.
 *
 * These functions live in the undecompiled ARM assembly (asm/src/intr.s) and
 * are normally copied to IWRAM by InitOverlays, then invoked via &sym. In the
 * native port we cannot execute ARM code from mmap'd IWRAM, so each function
 * is reimplemented in C here. The weak stubs in port/asm_stubs.c are
 * overridden by these strong definitions.
 */

#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

/* ------------------------------------------------------------------ */
/* MakeFadeBuff256  (asm/src/intr.s @ 0x080B2124)                      */
/*                                                                     */
/* void MakeFadeBuff256(u8* readBuf, u8* writeBuf, u16 count, u8 bright) */
/*                                                                     */
/* Reads `count` halfwords from readBuf, extracts three 5-bit channels  */
/* (RGB555), scales each by the brightness/count factors, looks up each */
/* channel in a palette table selected by the brightness preference at */
/* 0x02000006, combines the three lookups, and writes 16 halfwords to  */
/* writeBuf.                                                           */
/* ------------------------------------------------------------------ */
void ram_MakeFadeBuff256(u8* readBuf, u8* writeBuf, u16 count, u8 bright) {
    u32 r3 = (u32)count * (u32)bright;            /* mul r3, r2, r3 */
    u32 r2 = 0x400u - ((u32)count << 2);          /* sub r2, #0x400, r2, lsl #2 */

    /* Brightness preference byte at EWRAM 0x02000006. */
    u8 pref = *(u8*)0x02000006u;

    /* Palette table in ROM at gUnk_08000F54; each entry is 16 bytes
     * (4 u32), indexed by pref. The first 3 u32s are palette base ptrs. */
    u32* entry = (u32*)((u8*)0x08000F54u + ((u32)pref << 4));
    u16* pal0 = (u16*)(uintptr_t)entry[0];
    u16* pal1 = (u16*)(uintptr_t)entry[1];
    u16* pal2 = (u16*)(uintptr_t)entry[2];

    u32 mask = 0x3e;  /* r7 */

    for (int i = 0; i < 16; i++) {
        u16 r6 = *(u16*)readBuf;
        readBuf += 2;
        r6 = (u16)(r6 << 1);

        u32 r4 = mask & r6;
        r4 = r4 * r2 + r3;

        u32 r5 = mask & (r6 >> 5);
        r5 = r5 * r2 + r3;

        u32 r6b = mask & (r6 >> 10);
        r6b = r6b * r2 + r3;

        r4 = mask & (r4 >> 10);
        r5 = mask & (r5 >> 10);
        r6b = mask & (r6b >> 10);

        u16 out = (u16)(*(u16*)(pal0 + r4)
                      | *(u16*)(pal1 + r5)
                      | *(u16*)(pal2 + r6b));

        *(u16*)writeBuf = out;
        writeBuf += 2;
    }
}
