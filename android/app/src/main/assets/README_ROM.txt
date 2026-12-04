TMC Android -- ROM placement
===========================

This repository does NOT include the Minish Cap ROM (it is a copyrighted
game asset). To run the app you must supply a valid GBA ROM yourself.

The app looks for the ROM in these locations, in order:

  1. App internal files:     /data/data/org.tmc/files/rom.gba
  2. App external files:     /sdcard/Android/data/org.tmc/files/rom.gba
                             (push it there with adb, no permission needed)
  3. Bundled asset:          android/app/src/main/assets/rom.gba
                             (the app extracts it to internal storage on
                             first launch)

The ROM must be a USA Minish Cap .gba image (the build defines -DUSA
-DENGLISH -DREVISION=0).

Quickest way to try it:
  adb push your_rom.gba /sdcard/Android/data/org.tmc/files/rom.gba
  (create the directory first if needed)

EEPROM saves are written to app internal files: tmc_eeprom.bin
