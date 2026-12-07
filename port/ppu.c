/*
 * port/ppu.c
 *
 * Software PPU for the native port. See port/ppu.h.
 *
 * Rendering model:
 *   - Each of the 4 background layers is sampled per pixel (text, affine
 *     or bitmap mode depending on DISPCNT).
 *   - Objects are rasterized into a per-pixel layer buffer (with their
 *     priority and blend flag), in reverse OAM order so that
 *     lower-indexed objects win ties, as on real hardware.
 *   - Windows (WIN0/WIN1 + WININ/WINOUT, object windows) mask layers.
 *   - Layer blending (BLDCNT: none/blend/lighten/darken) and object
 *     blend mode (BLDALPHA) are applied during compositing.
 *
 * Memory map note: this decompilation uses VRAM = 0x6000000, OAM =
 * 0x7000000, palette = 0x5000000 (see include/gba/defines.h).
 */
#include "ppu.h"

#include <math.h>
#include <string.h>

#include "gba_hw.h"
#include "gba/io_reg.h"

u16 gFramebuffer[PORT_SCREEN_WIDTH * PORT_SCREEN_HEIGHT];

/* ---- aligned accessors (buffers are 8-byte aligned) ---- */

static inline u16 vramU16(u32 off) {
    u16 v;
    memcpy(&v, gVram + off, 2);
    return v;
}

static inline u8 vramU8(u32 off) {
    return gVram[off];
}

static inline u16 oamU16(u32 off) {
    u16 v;
    memcpy(&v, gOam + off, 2);
    return v;
}

static inline u16 plttU16(u32 off) {
    u16 v;
    memcpy(&v, gPltt + off, 2);
    return v;
}

/* ------------------------------------------------------------------ */
/* Layer helpers                                                       */
/* ------------------------------------------------------------------ */

#define LAYER_BG0 0
#define LAYER_BG1 1
#define LAYER_BG2 2
#define LAYER_BG3 3
#define LAYER_OBJ 4
#define LAYER_COUNT 5

/* WININ bit positions per layer. */
#define WIN_BIT_BG0 0x01
#define WIN_BIT_BG1 0x02
#define WIN_BIT_BG2 0x04
#define WIN_BIT_BG3 0x08
#define WIN_BIT_OBJ 0x10
#define WIN_BIT_BD  0x20

static const u16 sLayerWinBit[LAYER_COUNT] = {
    WIN_BIT_BG0, WIN_BIT_BG1, WIN_BIT_BG2, WIN_BIT_BG3, WIN_BIT_OBJ,
};

/* ------------------------------------------------------------------ */
/* Background layer setup                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    u16 cnt;
    u16 hOffset;
    u16 vOffset;
    int isAffine;
    int isBitmap;
    int mode;          // DISPCNT video mode
    int charBase;      // VRAM offset of character data
    int screenBase;    // VRAM offset of the tile map
    int mosaic;        // mosaic size (0 = off)
    u32 mapWidth;      // tile map width in tiles
    u32 mapHeight;
    u32 texSize;       // affine texture size in pixels
} BgLayer;

static BgLayer sBg[4];

/* VRAM layout (include/gba/defines.h):
 *   BG char base block  = 0x4000 bytes, field = BGxCNT bits 2-3
 *   BG screen base block = 0x800 bytes, field = BGxCNT bits 8-12
 *   OBJ_VRAM0 = +0x10000, OBJ_VRAM1 = +0x14000
 * BGxCNT: bits 0-1 priority, 2-3 char base, 4 = 512-color,
 * 6 = mosaic, 7 = 8bpp, 8-12 screen base, 14-15 size. */

static void setupBgLayers(void) {
    u16 dispcnt = REG_DISPCNT;
    int mode = dispcnt & 3;

    for (int i = 0; i < 4; i++) {
        BgLayer* bg = &sBg[i];
        u16 cnt = ((u16*)gIoRegs)[(0x8 + i * 2) / 2];
        bg->cnt = cnt;
        bg->hOffset = ((u16*)gIoRegs)[(0x10 + i * 4) / 2];
        bg->vOffset = ((u16*)gIoRegs)[(0x12 + i * 4) / 2];
        bg->mode = mode;
        bg->mosaic = 0;

        bg->charBase = (cnt & 0x000C) << 12;     // char block * 0x4000
        bg->screenBase = (cnt & 0x1F00) << 3;    // screen block * 0x800

        if (mode >= 3) {
            bg->isBitmap = (i == 0) || (mode == 5 && i == 1);
            bg->isAffine = 0;
            bg->mapWidth = 0;
            bg->mapHeight = 0;
            bg->texSize = 0;
            continue;
        }

        if (i >= 2) {
            bg->isAffine = 1;
            bg->isBitmap = 0;
            switch (cnt & 0xC000) {
                case 0x0000: bg->texSize = 128; break;
                case 0x4000: bg->texSize = 256; break;
                case 0x8000: bg->texSize = 512; break;
                default:     bg->texSize = 1024; break;
            }
            bg->mapWidth = bg->texSize / 8;
            bg->mapHeight = bg->texSize / 8;
        } else {
            bg->isAffine = 0;
            bg->isBitmap = 0;
            switch (cnt & 0xC000) {
                case 0x0000: bg->mapWidth = 32; bg->mapHeight = 32; break;
                case 0x4000: bg->mapWidth = 32; bg->mapHeight = 64; break;
                case 0x8000: bg->mapWidth = 64; bg->mapHeight = 32; break;
                default:     bg->mapWidth = 64; bg->mapHeight = 64; break;
            }
            bg->texSize = 0;
        }
    }

    u16 mosaicReg = REG_MOSAIC;
    for (int i = 0; i < 4; i++) {
        sBg[i].mosaic = (mosaicReg >> (i * 4)) & 0xF;
    }
}

/* ------------------------------------------------------------------ */
/* Text background sampling                                           */
/* ------------------------------------------------------------------ */

static u16 bgTextColor(const BgLayer* bg, int x, int y) {
    u32 mapX = (u32)(x + bg->hOffset);
    u32 mapY = (u32)(y + bg->vOffset);

    u32 tileX = mapX >> 3;
    u32 tileY = mapY >> 3;
    tileX %= bg->mapWidth;
    tileY %= bg->mapHeight;

    u32 mapOff = (u32)bg->screenBase + (tileY * bg->mapWidth + tileX) * 2;
    u16 entry = vramU16(mapOff);

    int hFlip = 0, vFlip = 0;
    int is8bpp = (bg->cnt & 0x0080) != 0;
    int is512 = (bg->cnt & 0x0010) != 0;

    if (is8bpp) {
        /* 8bpp 256-color: 10-bit tile, 4-bit palette number. */
        u32 tile = entry & 0x3FF;
        u32 pal = (entry >> 12) & 0xF;
        u32 tileBase = (u32)bg->charBase + tile * 64;
        u8 pixel = vramU8(tileBase + (mapY & 7) * 8 + (mapX & 7));
        return plttU16((pal << 4) + pixel);
    }

    /* 4bpp (16-color or 512-color): 8-bit tile, flips, palette bit(s). */
    u32 tile = entry & 0xFF;
    hFlip = (entry >> 10) & 1;
    vFlip = (entry >> 9) & 1;
    u32 pal = is512 ? ((entry >> 12) & 0x1F) : ((entry >> 8) & 1);
    u32 tileBase = (u32)bg->charBase + tile * 32;

    int px = mapX & 7;
    int py = mapY & 7;
    if (hFlip) {
        px = 7 - px;
    }
    if (vFlip) {
        py = 7 - py;
    }

    u8 byte = vramU8(tileBase + py * 8 + (px >> 1));
    u8 pixel = (byte >> ((px & 1) * 4)) & 0xF;
    return plttU16((pal << 4) + pixel);
}

/* ------------------------------------------------------------------ */
/* Affine background sampling                                          */
/* ------------------------------------------------------------------ */

static u16 bgAffineColor(const BgLayer* bg, int x, int y, s16 pa, s16 pb, s16 pc, s16 pd, s32 dx, s32 dy) {
    s32 texX = ((s32)pa * x + (s32)pb * y + dx) >> 16;
    s32 texY = ((s32)pc * x + (s32)pd * y + dy) >> 16;

    u32 mask = bg->texSize - 1;
    texX &= mask;
    texY &= mask;

    u32 mapOff = (u32)bg->screenBase + ((texY >> 3) * bg->mapWidth + (texX >> 3));
    u8 tile = vramU8(mapOff);

    u32 tileBase = (u32)bg->charBase + (u32)tile * 64;
    u8 pixel = vramU8(tileBase + (texY & 7) * 8 + (texX & 7));
    u16 pal = (tile >> 10) & 0x1F;

    return plttU16((pal << 4) + pixel);
}

/* ------------------------------------------------------------------ */
/* Bitmap background sampling                                          */
/* ------------------------------------------------------------------ */

static u16 bgBitmapColor(const BgLayer* bg, int x, int y) {
    if (bg->mode == 3) {
        /* 240x160 16bpp bitmap (BG0 only), VRAM + 0x4000. */
        return vramU16(0x4000 + ((u32)y * 240 + x) * 2);
    }
    if (bg->mode == 4) {
        /* 240x160 8bpp bitmap (BG0), palette base = BG0CNT bits 0-4. */
        u8 pixel = vramU8(0x4000 + (u32)y * 240 + x);
        u16 palBase = (sBg[0].cnt & 0x1F) << 4;
        return plttU16(palBase + pixel);
    }
    /* mode 5: BG0 = 240x160 16bpp, BG1 = 160x128 16bpp (VRAM + 0x14000). */
    if (bg->cnt == sBg[0].cnt) {
        return vramU16(0x4000 + ((u32)y * 240 + x) * 2);
    }
    int bx = x - bg->hOffset;
    int by = y - bg->vOffset;
    if (bx < 0 || bx >= 160 || by < 0 || by >= 128) {
        return 0;
    }
    return vramU16(0x14000 + ((u32)by * 160 + bx) * 2);
}

/* ------------------------------------------------------------------ */
/* Object rendering                                                    */
/* ------------------------------------------------------------------ */

static u16 sObjColor[PORT_SCREEN_WIDTH * PORT_SCREEN_HEIGHT];
static u8 sObjPriority[PORT_SCREEN_WIDTH * PORT_SCREEN_HEIGHT];
static u8 sObjBlend[PORT_SCREEN_WIDTH * PORT_SCREEN_HEIGHT];

#define OBJ_BLEND 0x01

typedef struct {
    int x1, y1, x2, y2;
} WindowRect;

static WindowRect sObjWindows[32];
static int sObjWindowCount;

static void objDims(u8 shape, u8 size, int* w, int* h) {
    int base = 8 << size;
    if (shape == 0) {
        *w = base;
        *h = base;
    } else if (shape == 1) {
        *w = base;
        *h = 8;
    } else {
        *w = 8;
        *h = base;
    }
}

/* Render all objects into the layer buffers. */
static void renderObjects(int mode) {
    memset(sObjColor, 0, sizeof(sObjColor));
    memset(sObjPriority, 0xFF, sizeof(sObjPriority));
    memset(sObjBlend, 0, sizeof(sObjBlend));
    sObjWindowCount = 0;

    u32 objVramBase = (mode >= 3) ? 0x14000 : 0x10000;

    /* Reverse order: lower-indexed objects win priority ties. The GBA OAM
     * holds 128 object entries (8 bytes each = 0x400 total); iterating
     * more than that would read past the mapped OAM region and fault. */
    for (int i = 127; i >= 0; i--) {
        u32 off = (u32)i * 8;
        u16 w0 = oamU16(off + 0);
        u16 w1 = oamU16(off + 2);
        u16 w2 = oamU16(off + 4);
        u16 w3 = oamU16(off + 6);

        u8 y = w0 & 0xFF;
        u8 affineMode = (w0 >> 8) & 3;
        u8 objMode = (w0 >> 10) & 3;
        u8 bpp = (w0 >> 13) & 1;
        u8 shape = (w0 >> 14) & 3;
        u8 size = (w1 >> 14) & 3;
        u16 x = w1 & 0x1FF;
        u16 tileNum = w2 & 0x3FF;
        u8 priority = (w2 >> 10) & 3;
        u8 paletteNum = (w2 >> 12) & 0xF;

        if (objMode == 2) {
            /* Object window: defines a mask rectangle. */
            if (sObjWindowCount < 32) {
                WindowRect* r = &sObjWindows[sObjWindowCount++];
                int s = 8 << ((w1 >> 14) & 3);
                r->x1 = x;
                r->y1 = y;
                r->x2 = x + s;
                r->y2 = y + s;
            }
            continue;
        }

        if (affineMode != 0) {
            /* Affine object: matrix from the OAM affine table (OAM + 6 +
             * matrixNum * 32, pa/pb/pc/pd at byte offsets 0/8/16/24). */
            u32 matOff = 6 + (u32)((w1 >> 9) & 0x1F) * 32;
            s16 pa = (s16)oamU16(matOff + 0);
            s16 pb = (s16)oamU16(matOff + 8);
            s16 pc = (s16)oamU16(matOff + 16);
            s16 pd = (s16)oamU16(matOff + 24);

            int dim = 8 << size;
            int rect = dim;
            if (affineMode == 3) {
                rect *= 2; // double-size affine
            }
            int half = rect / 2;
            u32 mask = dim - 1;

            for (int sy = 0; sy < rect; sy++) {
                int screenY = y + sy - half;
                if (screenY < 0 || screenY >= PORT_SCREEN_HEIGHT) {
                    continue;
                }
                for (int sx = 0; sx < rect; sx++) {
                    int screenX = (x + sx - half) & 0x1FF;
                    if (screenX >= PORT_SCREEN_WIDTH) {
                        continue;
                    }
                    s32 texX = ((s32)pa * (sx - half) + (s32)pb * (sy - half)) >> 16;
                    s32 texY = ((s32)pc * (sx - half) + (s32)pd * (sy - half)) >> 16;
                    if (((texX | texY) & ~mask) != 0) {
                        continue; // outside the source texture
                    }
                    u32 tileBase = objVramBase + (u32)tileNum * 64;
                    u8 pixel = vramU8(tileBase + (texY & 7) * 8 + (texX & 7));
                    if (pixel == 0) {
                        continue;
                    }
                    u16 pal = bpp ? 0x200 : (0x200 + (u32)paletteNum * 16);
                    u16 color = plttU16(pal + pixel);
                    u32 idx = (u32)screenY * PORT_SCREEN_WIDTH + screenX;
                    sObjColor[idx] = color;
                    sObjPriority[idx] = priority;
                    sObjBlend[idx] = (objMode == 1) ? OBJ_BLEND : 0;
                }
            }
            continue;
        }

        int w, h;
        objDims(shape, size, &w, &h);

        for (int sy = 0; sy < h; sy++) {
            int screenY = y + sy;
            if (screenY < 0 || screenY >= PORT_SCREEN_HEIGHT) {
                continue;
            }
            for (int sx = 0; sx < w; sx++) {
                int screenX = (x + sx) & 0x1FF;
                if (screenX >= PORT_SCREEN_WIDTH) {
                    continue;
                }

                int tileX = sx >> 3;
                int tileY = sy >> 3;
                u32 tile = tileNum + (u32)tileY * (w >> 3) + tileX;
                u32 tileBase = objVramBase + tile * (bpp ? 64 : 32);

                u8 pixel;
                if (bpp) {
                    pixel = vramU8(tileBase + (sy & 7) * 8 + (sx & 7));
                } else {
                    u8 byte = vramU8(tileBase + (sy & 7) * 8 + ((sx & 7) >> 1));
                    pixel = (byte >> ((sx & 1) * 4)) & 0xF;
                }
                if (pixel == 0) {
                    continue;
                }

                u16 pal = bpp ? 0x200 : (0x200 + (u32)paletteNum * 16);
                u16 color = plttU16(pal + pixel);

                u32 idx = (u32)screenY * PORT_SCREEN_WIDTH + screenX;
                sObjColor[idx] = color;
                sObjPriority[idx] = priority;
                sObjBlend[idx] = (objMode == 1) ? OBJ_BLEND : 0;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Compositing / blending                                              */
/* ------------------------------------------------------------------ */

static inline u8 rgb565ToR(u16 c) { return (c >> 11) & 0x1F; }
static inline u8 rgb565ToG(u16 c) { return (c >> 5) & 0x3F; }
static inline u8 rgb565ToB(u16 c) { return c & 0x1F; }
static inline u16 rgbTo565(u8 r, u8 g, u8 b) {
    return ((r & 0x1F) << 11) | ((g & 0x3F) << 5) | (b & 0x1F);
}

static u16 blendColors(u16 c1, u16 c2, u8 a, u8 b) {
    u8 r = (u8)((rgb565ToR(c1) * a + rgb565ToR(c2) * b + 128) / 256);
    u8 g = (u8)((rgb565ToG(c1) * a + rgb565ToG(c2) * b + 128) / 256);
    u8 bl = (u8)((rgb565ToB(c1) * a + rgb565ToB(c2) * b + 128) / 256);
    return rgbTo565(r, g, bl);
}

static u16 lightenDark(u16 c1, u16 c2, u8 brightness, int lighten) {
    u8 scale = brightness >> 4; // 0..15, BLDY top nibble
    u8 r2 = (u8)((rgb565ToR(c2) * scale + 8) / 16);
    u8 g2 = (u8)((rgb565ToG(c2) * scale + 8) / 16);
    u8 b2 = (u8)((rgb565ToB(c2) * scale + 8) / 16);
    if (lighten) {
        return rgbTo565(
            rgb565ToR(c1) > r2 ? rgb565ToR(c1) : r2,
            rgb565ToG(c1) > g2 ? rgb565ToG(c1) : g2,
            rgb565ToB(c1) > b2 ? rgb565ToB(c1) : b2);
    }
    return rgbTo565(
        rgb565ToR(c1) < r2 ? rgb565ToR(c1) : r2,
        rgb565ToG(c1) < g2 ? rgb565ToG(c1) : g2,
        rgb565ToB(c1) < b2 ? rgb565ToB(c1) : b2);
}

static int windowInside(int x, int y) {
    if (REG_DISPCNT & DISPCNT_WIN0_ON) {
        u16 wx1 = REG_WIN0H & 0xFF;
        u16 wx2 = REG_WIN0H >> 8;
        u16 wy1 = REG_WIN0V & 0xFF;
        u16 wy2 = REG_WIN0V >> 8;
        if (wx1 <= wx2 && wy1 <= wy2 && x >= wx1 && x <= wx2 && y >= wy1 && y <= wy2) {
            return 1;
        }
    }
    if (REG_DISPCNT & DISPCNT_WIN1_ON) {
        u16 wx1 = REG_WIN1H & 0xFF;
        u16 wx2 = REG_WIN1H >> 8;
        u16 wy1 = REG_WIN1V & 0xFF;
        u16 wy2 = REG_WIN1V >> 8;
        if (wx1 <= wx2 && wy1 <= wy2 && x >= wx1 && x <= wx2 && y >= wy1 && y <= wy2) {
            return 1;
        }
    }
    return 0;
}

static int inObjWindow(int x, int y) {
    for (int i = 0; i < sObjWindowCount; i++) {
        WindowRect* r = &sObjWindows[i];
        if (x >= r->x1 && x <= r->x2 && y >= r->y1 && y <= r->y2) {
            return 1;
        }
    }
    return 0;
}

static void compositePixel(int x, int y, u16* out) {
    u16 dispcnt = REG_DISPCNT;
    int mode = dispcnt & 3;
    int insideWin = windowInside(x, y);
    int objWindowOn = (dispcnt & DISPCNT_OBJWIN_ON) != 0;

    u16 winin = REG_WININ;
    u16 winout = REG_WINOUT;

    /* Background colors / priorities, and whether each layer draws. */
    u16 bgColor[4];
    u8 bgPri[4];
    int bgDraw[4];
    for (int i = 0; i < 4; i++) {
        bgDraw[i] = (dispcnt & (0x100 << i)) != 0 &&
            ((insideWin && (winin & sLayerWinBit[i])) ||
             (!insideWin && (winout & sLayerWinBit[i])));
        bgColor[i] = 0;
        bgPri[i] = sBg[i].cnt & 3;
    }

    s16 affPa[2], affPb[2], affPc[2], affPd[2];
    s32 affDx[2], affDy[2];
    if (mode < 3) {
        affPa[0] = (s16)((u16*)gIoRegs)[0x20 / 2];
        affPb[0] = (s16)((u16*)gIoRegs)[0x22 / 2];
        affPc[0] = (s16)((u16*)gIoRegs)[0x24 / 2];
        affPd[0] = (s16)((u16*)gIoRegs)[0x26 / 2];
        affDx[0] = (s32)((u16*)gIoRegs)[0x28 / 2] | ((s32)((u16*)gIoRegs)[0x2A / 2] << 16);
        affDy[0] = (s32)((u16*)gIoRegs)[0x2C / 2] | ((s32)((u16*)gIoRegs)[0x2E / 2] << 16);
        affPa[1] = (s16)((u16*)gIoRegs)[0x30 / 2];
        affPb[1] = (s16)((u16*)gIoRegs)[0x32 / 2];
        affPc[1] = (s16)((u16*)gIoRegs)[0x34 / 2];
        affPd[1] = (s16)((u16*)gIoRegs)[0x36 / 2];
        affDx[1] = (s32)((u16*)gIoRegs)[0x38 / 2] | ((s32)((u16*)gIoRegs)[0x3A / 2] << 16);
        affDy[1] = (s32)((u16*)gIoRegs)[0x3C / 2] | ((s32)((u16*)gIoRegs)[0x3E / 2] << 16);
    }

    for (int i = 0; i < 4; i++) {
        if (!bgDraw[i]) {
            continue;
        }
        const BgLayer* bg = &sBg[i];
        int ms = bg->mosaic;
        int sx = (ms > 1) ? (x / ms) * ms : x;

        if (bg->isBitmap) {
            bgColor[i] = bgBitmapColor(bg, sx, y);
        } else if (bg->isAffine) {
            int slot = i - 2;
            bgColor[i] = bgAffineColor(bg, x, y, affPa[slot], affPb[slot], affPc[slot], affPd[slot], affDx[slot], affDy[slot]);
        } else {
            bgColor[i] = bgTextColor(bg, sx, y);
        }
    }

    /* Object layer. */
    u32 idx = (u32)y * PORT_SCREEN_WIDTH + x;
    u16 objColor = 0;
    u8 objPri = 0xFF;
    u8 objFlag = 0;
    if ((dispcnt & DISPCNT_OBJ_ON) &&
        ((insideWin && (winin & WIN_BIT_OBJ)) || (!insideWin && (winout & WIN_BIT_OBJ)))) {
        if (!objWindowOn || inObjWindow(x, y)) {
            objColor = sObjColor[idx];
            objPri = sObjPriority[idx];
            objFlag = sObjBlend[idx];
        }
    }

    /* Pick the topmost layer per draw set. Lower priority value = on top;
     * objects beat backgrounds at equal priority; lower BG index wins
     * BG-vs-BG ties. */
    u16 bldcnt = REG_BLDCNT;
    u8 effect = (bldcnt >> 6) & 3;
    u16 tgt1 = bldcnt & 0x3F;
    u16 tgt2 = bldcnt >> 8;

    /* Top background for the whole pixel. */
    u16 topBg = 0;
    u8 topBgPri = 0xFF;
    int hasBg = 0;
    for (int i = 0; i < 4; i++) {
        if (bgDraw[i] && (bgPri[i] < topBgPri)) {
            topBgPri = bgPri[i];
            topBg = bgColor[i];
            hasBg = 1;
        }
    }

    /* Overall top layer (for the non-effect path). */
    u16 bestAll = 0;
    u8 priAll = 0xFF;
    int bestIsObj = 0;
    if (hasBg) {
        bestAll = topBg;
        priAll = topBgPri;
        bestIsObj = 0;
    }
    if (objPri != 0xFF) {
        if (objPri < priAll || (objPri == priAll && !bestIsObj)) {
            priAll = objPri;
            bestAll = objColor;
            bestIsObj = 1;
        }
    }

    u16 result;
    if (effect != 0) {
        /* TGT1: lowest priority among the target-1 layers. */
        u16 c1 = 0;
        u8 p1 = 0xFF;
        if (tgt1 & WIN_BIT_BG0) {
            for (int i = 0; i < 4; i++) {
                if (bgDraw[i] && (tgt1 & sLayerWinBit[i]) && bgPri[i] < p1) { p1 = bgPri[i]; c1 = bgColor[i]; }
            }
        }
        if (tgt1 & WIN_BIT_OBJ && objPri != 0xFF) {
            if (objPri < p1) { p1 = objPri; c1 = objColor; }
        }
        /* TGT2: lowest priority among the target-2 layers. */
        u16 c2 = 0;
        u8 p2 = 0xFF;
        if (tgt2 & WIN_BIT_BG0) {
            for (int i = 0; i < 4; i++) {
                if (bgDraw[i] && (tgt2 & (sLayerWinBit[i] << 8)) && bgPri[i] < p2) { p2 = bgPri[i]; c2 = bgColor[i]; }
            }
        }
        if (tgt2 & (WIN_BIT_OBJ << 8) && objPri != 0xFF) {
            if (objPri < p2) { p2 = objPri; c2 = objColor; }
        }

        if (p1 != 0xFF && p2 != 0xFF) {
            if (effect == 1) {
                u16 alpha = REG_BLDALPHA;
                result = blendColors(c1, c2, alpha & 0xFF, alpha >> 8);
            } else {
                result = lightenDark(c1, c2, REG_BLDY, effect == 2);
            }
        } else {
            result = bestAll;
        }
    } else {
        result = bestAll;
    }

    /* Object blend mode: blend the object with the background below it. */
    if (objFlag & OBJ_BLEND && hasBg) {
        u16 alpha = REG_BLDALPHA;
        result = blendColors(topBg, objColor, alpha & 0xFF, alpha >> 8);
    }

    *out = result;
}

/* ------------------------------------------------------------------ */
/* Main render                                                         */
/* ------------------------------------------------------------------ */

void Port_PpuRender(void) {
    u16 dispcnt = REG_DISPCNT;

    if (dispcnt & DISPCNT_FORCED_BLANK) {
        memset(gFramebuffer, 0, sizeof(gFramebuffer));
        return;
    }

    setupBgLayers();
    renderObjects(dispcnt & 3);

    for (int y = 0; y < PORT_SCREEN_HEIGHT; y++) {
        for (int x = 0; x < PORT_SCREEN_WIDTH; x++) {
            compositePixel(x, y, &gFramebuffer[y * PORT_SCREEN_WIDTH + x]);
        }
    }
}
