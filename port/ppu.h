/*
 * port/ppu.h
 *
 * Software PPU (Pixel Processing Unit) for the native port.
 *
 * Emulates the GBA's display controller: text/affine/bitmap backgrounds,
 * objects (normal + affine), window masking, mosaic, layer blending and
 * brightness effects. Renders the 240x160 frame into gFramebuffer as
 * RGB565, which the platform backend scales and presents.
 */
#ifndef PORT_PPU_H
#define PORT_PPU_H

#include "gba/types.h"

#define PORT_SCREEN_WIDTH 240
#define PORT_SCREEN_HEIGHT 160

extern u16 gFramebuffer[PORT_SCREEN_WIDTH * PORT_SCREEN_HEIGHT];

/* Render one frame from the emulated VRAM/OAM/palettes/registers. */
void Port_PpuRender(void);

#endif // PORT_PPU_H
