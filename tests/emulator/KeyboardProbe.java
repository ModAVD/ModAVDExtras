// SPDX-License-Identifier: LGPL-3.0-or-later
package org.modavd.extrasprobe;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import android.os.Bundle;
import android.os.Debug;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowManager;
import java.util.HashSet;
import java.util.concurrent.atomic.AtomicLongArray;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * An independent receipt for an entire sequence of real Android KeyEvents.
 * Do not log every key under load: logcat itself can lose individual records.
 * The UI thread collects events in memory; a test-only request takes a snapshot.
 */
public final class KeyboardProbe extends Activity {
    private static final String TAG = "ExtrasKeyboard";
    private static final String ACTION = "org.modavd.extrasprobe.KEYBOARD_MEASURE";
    private final StringBuilder received = new StringBuilder();
    private final HashSet<Integer> pressed = new HashSet<>();
    private final AtomicLongArray workerCpu = new AtomicLongArray(2);
    private final long[] sampleCpu = new long[2];
    private volatile boolean running;
    private static volatile long sink;
    private String token;
    private boolean loaded;
    private int sample, anomalies, downs, ups, expectedLength;
    private boolean completionAnnounced;
    private long sampleWall, sampleUptime, lastKey;
    // Per received character, both relative to the reset: when this Activity
    // got it, and the time the guest kernel stamped on the key event.
    private final long[] arrivalUs = new long[4096], eventMs = new long[4096];
    private boolean receiverRegistered;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            if (!token.equals(intent.getStringExtra("token"))) return;
            String request = intent.getStringExtra("request");
            if ("reset".equals(intent.getStringExtra("operation"))) {
                sample = intent.getIntExtra("sample", -1);
                expectedLength = intent.getIntExtra("length", 0);
                completionAnnounced = false;
                received.setLength(0);
                pressed.clear();
                anomalies = downs = ups = 0;
                sampleWall = SystemClock.elapsedRealtimeNanos();
                sampleUptime = SystemClock.uptimeMillis();
                lastKey = sampleWall;
                for (int i = 0; i < 2; ++i) sampleCpu[i] = workerCpu.get(i);
            }
            try {
                JSONObject result = new JSONObject();
                result.put("sample", sample);
                if ("timing".equals(intent.getStringExtra("operation"))) {
                    // Deltas and 256 characters per receipt keep the line below
                    // the 4 KB limit of one logcat record.
                    int from = intent.getIntExtra("from", 0);
                    int total = Math.min(received.length(), arrivalUs.length);
                    JSONArray arrivals = new JSONArray(), events = new JSONArray();
                    for (int i = from; i < Math.min(from + 256, total); ++i) {
                        arrivals.put(arrivalUs[i] - (i == from ? 0 : arrivalUs[i - 1]));
                        events.put(eventMs[i] - (i == from ? 0 : eventMs[i - 1]));
                    }
                    result.put("loaded", loaded);
                    result.put("total", total);
                    result.put("arrival_us", arrivals);
                    result.put("event_ms", events);
                    Log.i(TAG, token + " " + request + " " + result.toString());
                    return;
                }
                result.put("text", received.toString());
                result.put("downs", downs);
                result.put("ups", ups);
                result.put("pressed", pressed.size());
                result.put("anomalies", anomalies);
                result.put("wall_ns", SystemClock.elapsedRealtimeNanos() - sampleWall);
                result.put("last_key_ns", lastKey - sampleWall);
                result.put("processors", Runtime.getRuntime().availableProcessors());
                result.put("loaded", loaded);
                JSONArray cpus = new JSONArray();
                for (int i = 0; i < 2; ++i) cpus.put(workerCpu.get(i) - sampleCpu[i]);
                result.put("worker_cpu_ns", cpus);
                Log.i(TAG, token + " " + request + " " + result.toString());
            } catch (JSONException e) {
                Log.e(TAG, "receipt encoding failed", e);
            }
        }
    };

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        token = getIntent().getStringExtra("token");
        loaded = getIntent().getBooleanExtra("load", false);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
            View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        View view = new View(this);
        view.setFocusableInTouchMode(true);
        view.requestFocus();
        setContentView(view);
        IntentFilter filter = new IntentFilter(ACTION);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
        else registerReceiver(receiver, filter);
        receiverRegistered = true;
        if (loaded) {
            running = true;
            for (int i = 0; i < 2; ++i) {
                final int worker = i;
                new Thread(() -> {
                    long x = 1 + worker;
                    long start = Debug.threadCpuTimeNanos();
                    // Two continuously runnable CPU-bound threads; expose
                    // actual per-thread CPU time rather than infer load.
                    while (running) {
                        for (int n = 0; n < 16384; ++n) {
                            x ^= x << 13;
                            x ^= x >>> 7;
                            x ^= x << 17;
                        }
                        sink = x;
                        workerCpu.set(worker, Debug.threadCpuTimeNanos() - start);
                    }
                }, "KeyboardLoad-" + worker).start();
            }
        }
    }

    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (focus && receiverRegistered) Log.i(TAG, token + " READY");
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        final int code = event.getKeyCode();
        final int before = received.length();
        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            ++downs;
            if (!pressed.add(code)) ++anomalies;
            int character = event.getUnicodeChar();
            if (code == KeyEvent.KEYCODE_ENTER && (character == 0 || character == '\n'))
                received.append('\n');
            else if (code == KeyEvent.KEYCODE_TAB && (character == 0 || character == '\t'))
                received.append('\t');
            else if (character != 0)
                received.appendCodePoint(character);
            else if (code != KeyEvent.KEYCODE_SHIFT_LEFT && code != KeyEvent.KEYCODE_SHIFT_RIGHT)
                ++anomalies;
        } else if (event.getAction() == KeyEvent.ACTION_UP) {
            ++ups;
            if (!pressed.remove(code)) ++anomalies;
        } else {
            ++anomalies;
        }
        lastKey = SystemClock.elapsedRealtimeNanos();
        for (int i = before; i < Math.min(received.length(), arrivalUs.length); ++i) {
            arrivalUs[i] = (lastKey - sampleWall) / 1000;
            eventMs[i] = event.getEventTime() - sampleUptime;
        }
        // One timestampable completion marker, not a per-key log or an
        // acknowledgement to the library. The final snapshot still checks
        // every character, extra late events and key pairing.
        if (!completionAnnounced && expectedLength > 0 &&
                received.length() >= expectedLength && pressed.isEmpty()) {
            completionAnnounced = true;
            Log.i(TAG, token + " DONE " + sample);
        }
        return true;
    }

    @Override protected void onDestroy() {
        running = false;
        if (receiverRegistered) unregisterReceiver(receiver);
        super.onDestroy();
    }
}
