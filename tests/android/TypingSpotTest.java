// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

public final class TypingSpotTest {
    private static final int W = 1600, H = 900;

    private static void near(float got, float want, String what) {
        if (Math.abs(got - want) > 0.01f) throw new AssertionError(what + ": " + got + ", not " + want);
    }

    private static int[] white() {
        int[] p = new int[W * H];
        java.util.Arrays.fill(p, 0xffffffff);
        return p;
    }

    private static int[] box(int[] p, int x, int y, int w, int h, int color) {
        for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) p[j * W + i] = color;
        return p;
    }

    public static void main(String[] args) {
        int[] still = white();
        near(TypingSpot.find(still, white(), W, H, true, -1), -1, "nothing changed");
        near(TypingSpot.find(still, box(white(), 700, 441, 2, 18, 0xff000000), W, H, false, -1), 0.5f, "the point blinks");
        near(TypingSpot.find(still, box(white(), 700, 441, 1, 18, 0xffdddddd), W, H, false, -1), 0.5f, "half faded");
        near(TypingSpot.find(still, box(white(), 700, 441, 2, 18, 0xfffafafa), W, H, false, -1), -1, "dither");
        near(TypingSpot.find(still, box(white(), 700, 441, 12, 18, 0xff000000), W, H, false, -1), -1, "a letter nobody typed");
        near(TypingSpot.find(still, box(white(), 700, 441, 12, 18, 0xff000000), W, H, true, -1), 0.5f, "a letter typed");
        near(TypingSpot.find(still, box(white(), 100, 100, 900, 600, 0xff000000), W, H, true, -1), -1, "a window opened");
        int[] clock = box(box(white(), 1500, 5, 40, 12, 0xff000000), 700, 621, 2, 18, 0xff000000);
        near(TypingSpot.find(still, clock, W, H, true, -1), 0.7f, "the clock too, on the way to the point");
        int[] two = box(box(white(), 1400, 5, 90, 14, 0xff000000), 700, 621, 8, 18, 0xff000000);
        near(TypingSpot.find(still, two, W, H, true, 0.69f), 0.7f, "the one nearest to the last");
        System.out.println("TypingSpotTest ok");
    }
}
