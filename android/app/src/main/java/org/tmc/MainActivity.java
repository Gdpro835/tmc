package org.tmc;

import android.app.Activity;
import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Rect;
import android.os.Bundle;
import android.util.Log;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Main activity: hosts a SurfaceView on which the native renderer blits
 * the 240x160 game frame (scaled, aspect-corrected), and translates touch
 * and keyboard input into GBA keypad state.
 *
 * The native game runs on its own thread at ~59.7 fps; this activity only
 * copies the finished framebuffer to the surface and pushes key state.
 */
public class MainActivity extends Activity implements SurfaceHolder.Callback {

    private static final String TAG = "tmc";

    /* GBA KEYINPUT logical bit layout (active-high after inversion). */
    private static final int KEY_A       = 0x0001;
    private static final int KEY_B       = 0x0002;
    private static final int KEY_SELECT  = 0x0004;
    private static final int KEY_START    = 0x0008;
    private static final int KEY_RIGHT   = 0x0010;
    private static final int KEY_LEFT    = 0x0020;
    private static final int KEY_UP      = 0x0040;
    private static final int KEY_DOWN    = 0x0080;
    private static final int KEY_L       = 0x0100;
    private static final int KEY_R       = 0x0200;

    private SurfaceView mSurface;
    private SurfaceHolder mHolder;
    private RenderThread mRender;

    /* Frame bitmap (240x160 ARGB_8888) reused every frame. */
    private Bitmap mFrame;

    /* Touch button regions, recomputed on surface size change. */
    private final List<Button> mButtons = new ArrayList<>();
    private int mHeldButton = -1;
    private int mKeyboardState = 0;

    /** A rectangular on-screen button mapped to a keypad bit. */
    private static final class Button {
        final int bit;
        int left, top, right, bottom;
        Button(int bit) { this.bit = bit; }
        boolean hit(int x, int y) {
            return x >= left && x <= right && y >= top && y <= bottom;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);

        mSurface = findViewById(R.id.surface);
        mHolder = mSurface.getHolder();
        mHolder.addCallback(this);

        mFrame = Bitmap.createBitmap(240, 160, Bitmap.Config.ARGB_8888);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        String rom = resolveRom();
        if (rom == null) {
            runOnUiThread(() -> Toast.makeText(this,
                    "No ROM found. Place a .gba at app/files/rom.gba or assets/rom.gba.",
                    Toast.LENGTH_LONG).show());
            return;
        }
        String eeprom = new File(getFilesDir(), "tmc_eeprom.bin").getAbsolutePath();
        int rc = TmcNative.nativeInit(rom, eeprom);
        if (rc != 0) {
            Log.e(TAG, "nativeInit failed: rc=" + rc);
            runOnUiThread(() -> Toast.makeText(this,
                    "Native init failed (rc=" + rc + ").", Toast.LENGTH_LONG).show());
            return;
        }
        mRender = new RenderThread();
        mRender.start();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        layoutButtons(width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        if (mRender != null) {
            mRender.quit();
            mRender = null;
        }
    }

    /* ------------------------------------------------------------------ */
    /* ROM resolution                                                      */
    /* ------------------------------------------------------------------ */

    private String resolveRom() {
        // 1. App-internal files dir.
        File f = new File(getFilesDir(), "rom.gba");
        if (f.isFile()) {
            return f.getAbsolutePath();
        }
        // 2. App-specific external storage (no permission needed).
        File ext = new File(getExternalFilesDir(null), "rom.gba");
        if (ext.isFile()) {
            return ext.getAbsolutePath();
        }
        // 3. Extract from assets if a ROM was bundled there.
        File out = new File(getFilesDir(), "rom.gba");
        if (copyAssetToFile("rom.gba", out)) {
            Log.i(TAG, "Extracted ROM from assets to " + out);
            return out.getAbsolutePath();
        }
        return null;
    }

    private boolean copyAssetToFile(String assetName, File out) {
        AssetManager am = getAssets();
        InputStream in = null;
        OutputStream os = null;
        try {
            in = am.open(assetName);
            os = new FileOutputStream(out);
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) {
                os.write(buf, 0, n);
            }
            return true;
        } catch (Exception e) {
            Log.w(TAG, "No bundled asset " + assetName + ": " + e.getMessage());
            return false;
        } finally {
            try { if (os != null) os.close(); } catch (Exception ignored) { }
            try { if (in != null) in.close(); } catch (Exception ignored) { }
        }
    }

    /* ------------------------------------------------------------------ */
    /* On-screen control layout                                            */
    /* ------------------------------------------------------------------ */

    private void layoutButtons(int width, int height) {
        mButtons.clear();

        // D-pad: left ~55% of the screen, centered vertically.
        int dpH = (int) (width * 0.55f);
        int dpW = (int) (dpH * 0.8f);
        if (dpW > dpH) dpW = dpH;
        int dpx = (width - dpH) / 2;
        int dpy = (height - dpW) / 2;
        int midX = dpx + dpW / 2;
        int midY = dpy + dpW / 2;
        int pad = Math.max(2, dpW / 8);

        Button up    = new Button(KEY_UP);
        up.left = dpx + pad;            up.top = dpy;            up.right = dpx + dpW - pad;  up.bottom = midY;
        Button down  = new Button(KEY_DOWN);
        down.left = dpx + pad;          down.top = midY;         down.right = dpx + dpW - pad; down.bottom = dpy + dpW;
        Button left  = new Button(KEY_LEFT);
        left.left = dpx;                left.top = midY + pad;   left.right = midX;           left.bottom = dpy + dpW - pad;
        Button right = new Button(KEY_RIGHT);
        right.left = midX;              right.top = midY + pad;  right.right = dpx + dpW;     right.bottom = dpy + dpW - pad;

        // Action buttons: right side.
        int bw = Math.max(48, width / 10);
        int bh = Math.max(48, height / 8);
        Button a = new Button(KEY_A);
        a.left = width - bw - Math.max(16, width / 40); a.top = height - bh - Math.max(24, height / 20);
        a.right = width - Math.max(16, width / 40);    a.bottom = height - Math.max(24, height / 20);
        Button b = new Button(KEY_B);
        b.left = a.left - bw - Math.max(16, width / 40); b.top = a.top;
        b.right = a.left - Math.max(16, width / 40);      b.bottom = a.bottom;

        Button start = new Button(KEY_START);
        start.left = width - bw - Math.max(16, width / 40); start.top = Math.max(16, height / 30);
        start.right = width - Math.max(16, width / 40);      start.bottom = start.top + bh / 2;
        Button select = new Button(KEY_SELECT);
        select.left = start.left - bw - Math.max(16, width / 40); select.top = start.top;
        select.right = start.left - Math.max(16, width / 40);      select.bottom = start.bottom;

        mButtons.add(up);
        mButtons.add(down);
        mButtons.add(left);
        mButtons.add(right);
        mButtons.add(a);
        mButtons.add(b);
        mButtons.add(start);
        mButtons.add(select);
    }

    /* ------------------------------------------------------------------ */
    /* Touch input                                                         */
    /* ------------------------------------------------------------------ */

    @Override
    public boolean onTouchEvent(android.view.MotionEvent event) {
        int action = event.getActionMasked();
        float x = event.getX();
        float y = event.getY();

        if (action == android.view.MotionEvent.ACTION_DOWN) {
            int idx = hitButton((int) x, (int) y);
            if (idx >= 0) {
                mHeldButton = idx;
                pushKeys();
            }
        } else if (action == android.view.MotionEvent.ACTION_MOVE) {
            if (mHeldButton >= 0 && mHeldButton < 4) {
                // D-pad: re-evaluate the direction under the finger.
                int idx = hitButton((int) x, (int) y);
                if (idx >= 0 && idx < 4) {
                    mHeldButton = idx;
                } else {
                    mHeldButton = -1;
                }
                pushKeys();
            }
        } else if (action == android.view.MotionEvent.ACTION_UP
                || action == android.view.MotionEvent.ACTION_CANCEL) {
            mHeldButton = -1;
            pushKeys();
        }
        return true;
    }

    private int hitButton(int x, int y) {
        for (int i = 0; i < mButtons.size(); i++) {
            if (mButtons.get(i).hit(x, y)) {
                return i;
            }
        }
        return -1;
    }

    private int touchBits() {
        int bits = 0;
        if (mHeldButton >= 0 && mHeldButton < mButtons.size()) {
            bits |= mButtons.get(mHeldButton).bit;
        }
        return bits;
    }

    private void pushKeys() {
        TmcNative.nativeSetKeys(touchBits() | mKeyboardState);
    }

    /* ------------------------------------------------------------------ */
    /* Keyboard input                                                       */
    /* ------------------------------------------------------------------ */

    @Override
    public boolean onKeyDown(int keyCode, android.view.KeyEvent event) {
        int bit = keyBit(keyCode, true);
        if (bit != 0) {
            mKeyboardState |= bit;
            pushKeys();
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, android.view.KeyEvent event) {
        int bit = keyBit(keyCode, false);
        if (bit != 0) {
            mKeyboardState &= ~bit;
            pushKeys();
            return true;
        }
        return super.onKeyUp(keyCode, event);
    }

    private int keyBit(int keyCode, boolean down) {
        switch (keyCode) {
            case android.view.KeyEvent.KEYCODE_DPAD_UP:    return KEY_UP;
            case android.view.KeyEvent.KEYCODE_DPAD_DOWN:  return KEY_DOWN;
            case android.view.KeyEvent.KEYCODE_DPAD_LEFT:  return KEY_LEFT;
            case android.view.KeyEvent.KEYCODE_DPAD_RIGHT: return KEY_RIGHT;
            case android.view.KeyEvent.KEYCODE_DPAD_CENTER:
            case android.view.KeyEvent.KEYCODE_ENTER:
            case android.view.KeyEvent.KEYCODE_MENU:      return KEY_START;
            case android.view.KeyEvent.KEYCODE_A:
            case android.view.KeyEvent.KEYCODE_SPACE:     return KEY_A;
            case android.view.KeyEvent.KEYCODE_B:         return KEY_B;
            case android.view.KeyEvent.KEYCODE_COMMA:     return KEY_L;
            case android.view.KeyEvent.KEYCODE_PERIOD:    return KEY_R;
            case android.view.KeyEvent.KEYCODE_SHIFT_LEFT:
            case android.view.KeyEvent.KEYCODE_NUMPAD_1:  return KEY_L;
            case android.view.KeyEvent.KEYCODE_SHIFT_RIGHT:
            case android.view.KeyEvent.KEYCODE_NUMPAD_2:  return KEY_R;
            case android.view.KeyEvent.KEYCODE_ALT_LEFT:
            case android.view.KeyEvent.KEYCODE_TAB:       return KEY_SELECT;
            default:                                      return 0;
        }
    }

    /* ------------------------------------------------------------------ */
    /* Render thread: blit the native framebuffer to the surface           */
    /* ------------------------------------------------------------------ */

    private final class RenderThread extends Thread {
        private volatile boolean mRunning = true;
        private int mFrames = 0;

        void quit() {
            mRunning = false;
            interrupt();
        }

        @Override
        public void run() {
            long frameIntervalNs = 1_000_000_000L / 60L;
            long next = System.nanoTime();
            while (mRunning && mHolder != null && mHolder.getSurface().isValid()) {
                int n = mFrames++;
                /* Step markers for the first 40 frames help pinpoint where
                 * the render thread stalls or aborts in native code. */
                boolean dbg = n < 40;
                Canvas canvas = null;
                try {
                    if (dbg) Log.i(TAG, "render[" + n + "] lockCanvas");
                    canvas = mHolder.lockCanvas();
                    if (canvas != null) {
                        if (dbg) Log.i(TAG, "render[" + n + "] lockCanvas ok");
                        ByteBuffer fb = TmcNative.nativeGetFrameRgba();
                        if (fb != null) {
                            if (dbg) Log.i(TAG, "render[" + n + "] got fb");
                            fb.rewind();
                            mFrame.copyPixelsFromBuffer(fb);
                            if (dbg) Log.i(TAG, "render[" + n + "] pixels copied");

                            int vw = canvas.getWidth();
                            int vh = canvas.getHeight();
                            // Aspect-correct 240:160 (3:2) scaled to fit.
                            float scale = Math.min((float) vw / 240f, (float) vh / 160f);
                            int dw = (int) (240f * scale);
                            int dh = (int) (160f * scale);
                            int dx = (vw - dw) / 2;
                            int dy = (vh - dh) / 2;
                            canvas.drawBitmap(mFrame, null,
                                    new Rect(dx, dy, dx + dw, dy + dh), null);
                            if (dbg) Log.i(TAG, "render[" + n + "] drew");
                        }
                    }
                } catch (Exception e) {
                    Log.w(TAG, "render error: " + e.getMessage());
                } finally {
                    if (canvas != null) {
                        try {
                            if (dbg) Log.i(TAG, "render[" + n + "] unlock");
                            mHolder.unlockCanvasAndPost(canvas);
                        } catch (Exception ignored) { }
                    }
                }

                next += frameIntervalNs;
                long sleep = next - System.nanoTime();
                if (sleep > 0) {
                    try {
                        Thread.sleep(sleep / 1_000_000L, (int) (sleep % 1_000_000L));
                    } catch (InterruptedException ie) {
                        mRunning = false;
                    }
                } else {
                    next = System.nanoTime();
                }
            }
        }
    }
}
