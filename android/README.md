# TMC — Android port

A native Android port of the zeldaret/tmc (Minish Cap) GBA decompilation.
The decompiled C game logic and the port layer are compiled with the Android
NDK into `libtmc.so`; a small JNI bridge feeds keypad state in and blits the
240×160 software-rendered frame to a `SurfaceView`.

This reuses the same native port as the desktop build (`port/`), so the
memory model, PPU, SWI emulation and asm/data stubs are shared.

## Prerequisites

- Android Studio (or the Android command-line tools + Gradle)
- Android NDK **29.0.14206865** (set in `app/build.gradle`; change it to an
  NDK you have installed if needed)
- Android SDK with **compileSdk 34**, build tools, and a JDK 17
- A **USA Minish Cap `.gba` ROM** (not included — see below)

## Build

Open the `android/` directory in Android Studio and let it sync (this also
generates the Gradle wrapper). Then:

```
./gradlew :app:assembleDebug
```

or build a release:

```
./gradlew :app:assembleRelease
```

The APK lands in `android/app/build/outputs/apk/`. Install it:

```
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
```

> If you don't have the Gradle wrapper generated yet, run `gradle wrapper`
> in `android/` (with Gradle 8.7+ installed) or just open the project in
> Android Studio, which creates it on first sync.

## Supply the ROM

The repo contains no game assets. Push your ROM to the app's external files
dir (no permission needed):

```
adb shell mkdir -p /sdcard/Android/data/org.tmc/files
adb push your_rom.gba /sdcard/Android/data/org.tmc/files/rom.gba
```

Alternatively, place `rom.gba` in `android/app/src/main/assets/` and the app
will extract it to internal storage on first launch. The ROM must be the
**USA** build (the native code is compiled with `-DUSA -DENGLISH`).

EEPROM saves are written to `tmc_eeprom.bin` in the app's internal files.

## Controls

- **Touch**: left half of the screen is a D-pad; right side has A, B,
  START and SELECT buttons (laid out dynamically to fit the screen).
- **Keyboard** (TV/Chromebook/emulator): D-pad arrows, Enter/Space = A,
  B = B, Tab/Alt = SELECT, Menu/Enter = START, Comma/Shift-left = L,
  Period/Shift-right = R.

## Architecture

```
android/app/src/main/cpp/CMakeLists.txt   native build (game + port + JNI)
android/app/src/main/cpp/android_jni.c    JNI bridge (init, keys, framebuffer)
android/app/src/main/cpp/assets/          pre-generated offset stubs (all-0)
android/app/src/main/java/org/tmc/        MainActivity, TmcNative
```

- **Memory**: identical to the desktop port. The GBA address space is mmap'd
  at its real addresses (`port/gba_hw.c`), so raw absolute-address accesses
  (I/O, VRAM, OAM, palette, ROM) resolve to emulated memory. The game's named
  globals live in the normal `.bss`/`.data`.
- **Rendering**: the game runs on its own native thread at ~59.7 fps;
  `VBlankIntrWait` → `Port_ArmFrameDoneAndWait` paces, fires vblank and renders
  a frame (RGB565) into `gFramebuffer`. The JNI bridge converts it to RGBA8888
  and the app blits it to the surface, aspect-corrected and scaled.
- **Input**: `nativeSetKeys` writes the GBA KEYINPUT bitmask; touch/keyboard
  in `MainActivity` maintain the mask.
- **Offsets**: `assets/map_offsets.h` / `gfx_offsets.h` are pre-generated
  stubs (every offset `#defined` to 0) so the game links and boots. Real
  offsets require a ROM and `tools/src/asset_processor`; regenerate with
  `python3 port/gen_offsets.py` and copy `build/native/assets/*.h` into
  `cpp/assets/` before a release build.

## Status

The native library compiles and links cleanly for Android (verified with the
host toolchain across all ~625 C sources with `-fPIC`, producing `libtmc.so`
with exported JNI symbols). Audio is silent (the M4A backend is a stub) and
the asm/data stubs return 0 — a real ROM is required to see actual gameplay.
