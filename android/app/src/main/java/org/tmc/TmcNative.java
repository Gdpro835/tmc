package org.tmc;

import java.nio.ByteBuffer;

/**
 * JNI bindings to the native Minish Cap port (libtmc.so).
 *
 * The native side runs the game on its own thread at ~59.7 fps; these
 * methods let the app push keypad state and pull the latest rendered frame.
 */
final class TmcNative {

    static {
        System.loadLibrary("tmc");
    }

    private TmcNative() {
    }

    /**
     * Load the ROM, init hardware and start the game thread.
     *
     * @param romPath     absolute path to a .gba ROM
     * @param eepromPath  absolute path for the EEPROM save file (may be null)
     * @return 0 on success, non-zero on failure
     */
    static native int nativeInit(String romPath, String eepromPath);

    /**
     * Push the current keypad state. {@code held} uses the GBA KEYINPUT
     * bit layout: A=0x1, B=0x2, SELECT=0x4, START=0x8, RIGHT=0x10,
     * LEFT=0x20, UP=0x40, DOWN=0x80, L=0x100, R=0x200.
     */
    static native void nativeSetKeys(int held);

    /**
     * Copy the latest frame into a direct RGBA8888 ByteBuffer
     * (240*160*4 bytes, position 0, for Bitmap.copyPixelsFromBuffer).
     */
    static native ByteBuffer nativeGetFrameRgba();
}
