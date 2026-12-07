/*
 * port/gba_hw.h
 *
 * Emulated GBA hardware core for the native port.
 *
 * The port maps the GBA's absolute memory regions at their real addresses
 * (EWRAM 0x02000000, IWRAM 0x03000000, I/O 0x04000000, palette 0x05000000,
 * VRAM 0x06000000, OAM 0x07000000, ROM 0x08000000) using mmap, so the
 * unmodified game code — which addresses these regions both through C
 * globals (EWRAM_DATA/IWRAM_DATA, linked at their real addresses) and
 * through absolute addresses — runs against a single consistent address
 * space. Port_MapAddr is therefore the identity map.
 *
 * The core provides:
 *   - mmap'd memory regions (gEwram, gIwram, gVram, gOam, gPltt, gIoRegs)
 *   - DMA channel execution (triggered lazily at vblank, like real
 *     hardware completing transfers between frames)
 *   - the EEPROM chip behind the 0xD000000 I/O window
 *   - timers and the interrupt controller
 *   - vblank pacing between the host loop and the game's VBlankIntrWait
 */
#ifndef PORT_GBA_HW_H
#define PORT_GBA_HW_H

#include "gba/types.h"
#include <stdio.h>

/* Portable error logging: logcat on Android, stderr on the desktop.
 * Defined here (not in gba_hw.c) so every port translation unit
 * (e.g. syscalls.c) can log through PORT_LOGE. */
#ifdef __ANDROID__
#include <android/log.h>
#define PORT_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "tmc", __VA_ARGS__)
#else
#define PORT_LOGE(...) fprintf(stderr, __VA_ARGS__)
#endif

/* ---- Emulated memory regions (mmap'd at their real GBA addresses) ---- */
extern u8* gEwram;   // 0x02000000, 256 KiB
extern u8* gIwram;   // 0x03000000, 32 KiB
extern u8* gVram;    // 0x06000000, 96 KiB
extern u8* gOam;     // 0x07000000, 1 KiB
extern u8* gPltt;    // 0x05000000, 1 KiB
extern u8* gIoRegs;  // 0x04000000, I/O registers
extern u8* gFlash;   // 0x0E000000, 64 KiB flash (save data)

/* ---- ROM image (mmap'd at 0x08000000) ---- */
void Port_SetRom(const u8* rom, u32 romSize);
u32 Port_GetRomSize(void);

/* Map a GBA absolute address to the emulated memory that backs it.
 * With mmap at real addresses this is the identity map; it exists so
 * port code has a single translation point and host pointers pass
 * through unchanged. */
void* Port_MapAddr(u32 addr);

/* ---- Lifecycle ---- */
void Port_HwInit(void);

/* ---- DMA ---- */
void Port_RunDMA(void);

/* ---- EEPROM command stream (direct, bypassing the DMA engine) ---- */
void Port_EepromFeed(u16 value);
u16 Port_EepromRead(void);

/* ---- Timers / interrupts ---- */
void Port_RunTimers(void);
void Port_FireInterrupt(u16 flag);

/* ---- Keypad ---- */
void Port_SetKeys(u16 held);

/* ---- VBlank pacing ----
 * Called by the game's VBlankIntrWait(): pace to the next vblank, fire
 * the vblank interrupt (ram_IntrMain -> VBlankIntr, which performs the
 * queued vblank DMA), then render the frame. */
void Port_ArmFrameDoneAndWait(void);
int Port_FrameDoneIsSet(void);
void Port_ResetFrameDone(void);

/* ---- EEPROM chip (backs the 0xD000000 window) ---- */
void Port_EepromSetConfig(u16 blocks, u8 addrWidth);
void Port_EepromInit(const char* path);
void Port_EepromFlush(void);

#endif // PORT_GBA_HW_H
