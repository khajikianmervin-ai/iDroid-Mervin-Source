// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.framebench;

import android.app.Instrumentation;
import android.app.UiAutomation;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;

/** One continuous triangular drag, timed on the same monotonic clock as SurfaceFlinger. */
public final class Drag extends Instrumentation {
    private static final long SAMPLE_NS = 8_333_333;
    private Bundle args;

    @Override public void onCreate(Bundle options) {
        super.onCreate(options);
        args = options;
        start();
    }

    private static long inject(UiAutomation ui, long down, int action, float x, float y) {
        long eventMs = SystemClock.uptimeMillis();
        MotionEvent event = MotionEvent.obtain(down, eventMs, action, x, y, 0);
        event.setSource(InputDevice.SOURCE_TOUCHSCREEN);
        try {
            if (!ui.injectInputEvent(event, false)) throw new IllegalStateException("input refused");
            return eventMs * 1_000_000L;
        } finally {
            event.recycle();
        }
    }

    @Override public void onStart() {
        Bundle result = new Bundle();
        UiAutomation ui = getUiAutomation();
        long down = 0;
        float x = 0, y = 0;
        boolean pressed = false;
        try {
            long duration = Integer.parseInt(args.getString("seconds")) * 1_000_000_000L;
            int width = Integer.parseInt(args.getString("width"));
            int height = Integer.parseInt(args.getString("height"));
            boolean vertical = "vertical".equals(args.getString("axis"));
            int insetPercent = Integer.parseInt(args.getString("insetPercent", "0"));
            if (insetPercent < 0 || insetPercent > 20) throw new IllegalArgumentException("insetPercent");
            double inset = insetPercent / 100.0;
            double span = vertical ? 0.40 : 0.56;
            long lead = Math.round(inset / span * 700_000_000L);
            x = width * (vertical ? 0.5f : 0.78f);
            y = height * (vertical ? 0.70f : 0.5f);
            int moves = 0;
            down = SystemClock.uptimeMillis();
            long start = System.nanoTime();
            long downEvent = inject(ui, down, MotionEvent.ACTION_DOWN, x, y);
            pressed = true;
            for (;;) {
                long elapsed = System.nanoTime() - start;
                if (elapsed >= duration) break;
                // Move at the same speed throughout. After the lead-in, both reversals
                // stay away from the touch-down point when comparing page visibility.
                long cycle = Math.max(0, elapsed - lead);
                double phase = (cycle % 1_400_000_000L) / 700_000_000.0;
                double travel = elapsed < lead ? span * elapsed / 700_000_000.0
                        : inset + span * (phase <= 1 ? phase : 2 - phase);
                if (vertical) y = (float)(height * (0.70 - travel));
                else x = (float)(width * (0.78 - travel));
                inject(ui, down, MotionEvent.ACTION_MOVE, x, y);
                moves++;
                long next = start + (elapsed / SAMPLE_NS + 1) * SAMPLE_NS;
                long delay = next - System.nanoTime();
                if (delay > 0) Thread.sleep(delay / 1_000_000, (int)(delay % 1_000_000));
            }
            long upEvent = inject(ui, down, MotionEvent.ACTION_UP, x, y);
            pressed = false;
            result.putString("endNs", Long.toString(System.nanoTime()));
            result.putString("startNs", Long.toString(start));
            result.putString("downEventNs", Long.toString(downEvent));
            result.putString("upEventNs", Long.toString(upEvent));
            result.putString("moves", Integer.toString(moves));
            result.putString("insetPercent", Integer.toString(insetPercent));
            finish(android.app.Activity.RESULT_OK, result);
        } catch (Exception e) {
            if (pressed) {
                try { inject(ui, down, MotionEvent.ACTION_CANCEL, x, y); }
                catch (RuntimeException ignored) { }
            }
            result.putString("failure", e.toString());
            finish(0, result);
        }
    }
}
