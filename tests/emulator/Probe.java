// SPDX-License-Identifier: LGPL-3.0-or-later
package org.modavd.extrasprobe;

import android.app.Activity;
import android.content.pm.ActivityInfo;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;

/** Only the deterministic test activity, no network or permissions. */
public final class Probe extends Activity {
    private static final String TAG = "ExtrasProbe";
    private String token;
    private void record(String message) {
        Log.i(TAG, token + " " + message);
    }
    private void immersive() {
        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
            View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        token = getIntent().getStringExtra("token");
        boolean moving = getIntent().getBooleanExtra("moving", false);
        int phase = getIntent().getIntExtra("phase", 0);
        setRequestedOrientation(getIntent().getBooleanExtra("landscape", false)
            ? ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE : ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        immersive();
        setContentView(new Pattern(moving, phase, getIntent().getBooleanExtra("boundary", false)));
    }
    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (focus) immersive();
    }
    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        record("K " + event.getAction() + " " + event.getKeyCode() + " " + event.getUnicodeChar());
        return true;
    }

    private final class Pattern extends View {
        private final boolean moving;
        private final boolean boundary;
        private int phase;
        private Bitmap[] pictures;
        private boolean announced;
        Pattern(boolean moving, int phase, boolean boundary) {
            super(Probe.this);
            this.moving = moving;
            this.boundary = boundary;
            this.phase = phase;
            setFocusableInTouchMode(true);
            requestFocus();
        }
        // Every pixel is defined in screen coordinates. No text, fonts, antialiasing or density scaling.
        private Bitmap picture(int w, int h, int invert) {
            int[] pixels = new int[w * h];
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    int rgb;
                    if (y < 4 || y >= h - 4) rgb = 0x72a13c;
                    else if (x < 4 || (boundary && x >= w - 4)) rgb = 0x912de4;
                    else if (x < w / 3) rgb = 0xdc4068;
                    else if (x < 2 * w / 3) rgb = 0x257aac;
                    else {
                        // The strict chart holds the last gradient column through
                        // the right edge; no abrupt jump into a different edge color.
                        int gx = boundary ? x : Math.min(x, w - 5);
                        rgb = ((gx * 255 / (w - 1)) << 16) | ((y * 255 / (h - 1)) << 8) | 0x53;
                    }
                    int d = Math.max(0, Math.min(7, 19 - Math.min(x, w - 1 - x))) *
                        Math.max(0, Math.min(7, 19 - Math.min(y, h - 1 - y)));
                    if (d != 0) {
                        int corner;
                        if (y < h / 2) corner = x < w / 2 ? 0xea213e : 0x37bb12;
                        else corner = x < w / 2 ? 0x2813e1 : 0xc48119;
                        // Eight-pixel apron around a solid corner. Endpoints share
                        // the adjacent solid color. The shared frame generation
                        // process was observed to differ at some color transitions;
                        // its internal sampling/rounding algorithm is not established.
                        int mixed = 0;
                        for (int shift : new int[] {0, 8, 16}) {
                            int c = ((corner >> shift) & 255) * d + ((rgb >> shift) & 255) * (49 - d);
                            mixed |= ((c + 24) / 49) << shift;
                        }
                        rgb = mixed;
                    }
                    if (!boundary) {
                        // Blue is exact and constant within each strict frame (opposite
                        // in the alternate phase), while R/G identify rows and corners.
                        // Preserve the multicolor-edge chart in the diagnostic mode.
                        rgb = (rgb & 0xffff00) | 0x53;
                    }
                    pixels[y * w + x] = 0xff000000 | (invert == 0 ? rgb : rgb ^ 0xffffff);
                }
            }
            Bitmap image = Bitmap.createBitmap(pixels, w, h, Bitmap.Config.ARGB_8888);
            image.setDensity(Bitmap.DENSITY_NONE);
            return image;
        }
        @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
            if (pictures != null) {
                for (Bitmap image : pictures) image.recycle();
            }
            pictures = w > 24 && h > 24 ? new Bitmap[] {picture(w, h, 0), picture(w, h, 1)} : null;
            announced = false;
        }
        @Override protected void onDraw(Canvas canvas) {
            if (pictures == null) return;
            canvas.drawBitmap(pictures[phase], 0, 0, null);
            if (!announced) {
                record("READY " + getWidth() + " " + getHeight() + " " + getWindowManager().getDefaultDisplay().getRotation());
                announced = true;
            }
            if (moving) {
                phase ^= 1;
                postInvalidateDelayed(150);
            }
        }
        @Override public boolean onTouchEvent(MotionEvent event) {
            // Console touch coordinates are absolute display coordinates, not
            // relative to this View (whose origin can change during immersive
            // mode/rotation). Record both for diagnosing a viewport mismatch.
            long callbackUptimeMs = SystemClock.uptimeMillis();
            int[] location = new int[2];
            getLocationOnScreen(location);
            if (event.getPointerCount() > 0) {
                record("V " + location[0] + " " + location[1] + " " +
                    event.getX(0) + " " + event.getY(0) + " " +
                    event.getRawX(0) + " " + event.getRawY(0));
            }
            StringBuilder line = new StringBuilder("T ");
            line.append(event.getActionMasked()).append(' ').append(event.getActionIndex());
            for (int i = 0; i < event.getPointerCount(); ++i) {
                line.append(' ').append(event.getPointerId(i)).append(':')
                    .append(event.getRawX(i)).append(':').append(event.getRawY(i)).append(':')
                    .append(event.getPressure(i));
            }
            record(line.toString());
            // Separate diagnostics keep the existing T event oracle unchanged.
            // Event/down and callback times are all the guest uptime clock.
            record("TT " + event.getActionMasked() + " " + event.getDownTime() + " " +
                event.getEventTime() + " " + callbackUptimeMs);
            return true;
        }
    }
}
