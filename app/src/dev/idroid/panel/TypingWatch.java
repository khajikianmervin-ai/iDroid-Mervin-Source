// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** Looks at the pictures while the keyboard is open, and only when there is a new one. */
final class TypingWatch extends Thread {
    /** Told the place each time the pictures say it, on the watch's own thread. */
    interface Listener {
        void typingAt(float place);
    }

    private static final long EVERY_MS = 150;
    private final Listener listener;
    private volatile boolean done;
    private static volatile long keyAt;

    TypingWatch(Listener listener) {
        super("typing-spot");
        setDaemon(true);
        this.listener = listener;
    }

    /** A key that can type something went down. */
    static void key() {
        keyAt = android.os.SystemClock.uptimeMillis();
    }

    static long lastKey() {
        return keyAt;
    }

    void finish() {
        done = true;
        interrupt();
    }

    @Override
    public void run() {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
        int[] before = null, after = null;
        int w = 0, h = 0;
        long seen = -1;
        float last = -1;
        try {
            while (!done) {
                Thread.sleep(EVERY_MS);
                long frames = DisplayLink.frames();
                if (frames == seen) continue;
                android.graphics.Bitmap picture = DisplayLink.picture();
                if (picture == null) continue;
                seen = frames;
                if (after == null || picture.getWidth() != w || picture.getHeight() != h) {
                    w = picture.getWidth();
                    h = picture.getHeight();
                    before = null;
                    after = new int[w * h];
                }
                picture.getPixels(after, 0, w, 0, 0, w, h);
                picture.recycle();
                if (before == null) {
                    before = after;
                    after = new int[w * h];
                    continue;
                }
                boolean typed = android.os.SystemClock.uptimeMillis() - keyAt < TypingSpot.TYPED_MS;
                float place = TypingSpot.find(before, after, w, h, typed, last);
                int[] t = before;
                before = after;
                after = t;
                if (place < 0 || done) continue;
                last = place;
                listener.typingAt(place);
            }
        } catch (InterruptedException e) {
            // the keyboard is gone
        } catch (RuntimeException | OutOfMemoryError e) {
            android.util.Log.w("iDroid", "the typing's place is not looked for: " + e);
        }
    }
}
