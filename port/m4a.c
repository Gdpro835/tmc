/*
 * port/m4a.c
 *
 * Native M4A (music player) interface.
 *
 * The ROM's src/gba/m4a.c drives the GBA's hardware sound channels via
 * DMA and I/O registers. In the native port that file is excluded from
 * the build and replaced by this module.
 *
 * Phase 1 (this file): a silent stub. The game's sound.c calls into
 * these functions normally; no audio is produced yet. A real M4A
 * synthesis engine (sequenced music + PCM/voice playback) will be
 * wired in behind these same signatures in a later phase.
 */
#include "gba/m4a.h"

/* Tables the ROM's m4a.c iterated over; kept so any remaining
 * references link. Contents are not used by the stub engine. */
const MusicPlayer gMusicPlayers[1];
const Song gSongTable[1];

void m4aSoundMain(void) {
}

void m4aSoundVSync(void) {
}

void m4aSoundInit(void) {
}

void m4aSongNumStart(u16 n) {
    (void)n;
}

void m4aSongNumStartOrContinue(u16 n) {
    (void)n;
}

void m4aSongNumStop(u16 n) {
    (void)n;
}

void m4aMPlayAllStop(void) {
}

void m4aMPlayImmInit(MusicPlayerInfo* mplayInfo) {
    (void)mplayInfo;
}

void m4aMPlayTempoControl(MusicPlayerInfo* mplayInfo, u16 tempo) {
    (void)mplayInfo;
    (void)tempo;
}

void m4aMPlayVolumeControl(MusicPlayerInfo* mplayInfo, u16 trackBits, u16 volume) {
    (void)mplayInfo;
    (void)trackBits;
    (void)volume;
}

void m4aSoundVSyncOn(void) {
}

void m4aSoundVSyncOff(void) {
}
