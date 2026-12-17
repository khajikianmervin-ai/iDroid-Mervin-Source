// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * Where on the Mac's picture the typing goes, told from the picture: macOS says nothing of its
 * insertion point to the display, but the point blinks, and letters appear where it is. Two
 * pictures a moment apart differ there and, on a still screen, nowhere else.
 */
final class TypingSpot {
    /** How long after a key what appears on the picture is taken for what it typed. */
    static final long TYPED_MS = 700;

    private static final int SAME = 24;  // the channels' differences added up: less is dither
    private static final int GAP = 3;    // rows without a change inside one change

    private TypingSpot() {}

    /**
     * The middle of the insertion point, or of what was typed, as a part (0..1) of the way down
     * the picture, or -1 where the two pictures (ARGB, w by h) do not say. Only a thin upright
     * line is an insertion point; with `typed`, any change about a line of text high will do,
     * the one nearest to `last` (a place as returned, or -1) where there are several.
     */
    static float find(int[] before, int[] after, int w, int h, boolean typed, float last) {
        float found = -1;
        long best = 0;
        int top = -1, end = -1, left = w, right = -1;
        long changed = 0;
        for (int y = 0; y <= h; y++) {
            int l = w, r = -1;
            if (y < h) {
                for (int x = 0, i = y * w; x < w; x++, i++) {
                    int a = before[i], b = after[i];
                    if (a == b) continue;
                    if (Math.abs((a >> 16 & 255) - (b >> 16 & 255)) + Math.abs((a >> 8 & 255) - (b >> 8 & 255))
                            + Math.abs((a & 255) - (b & 255)) < SAME) continue;
                    if (x < l) l = x;
                    r = x;
                    changed++;
                }
            }
            if (r >= 0) {
                if (top < 0) top = y;
                end = y + 1;
                left = Math.min(left, l);
                right = Math.max(right, r + 1);
            }
            if (top < 0 || (y < h && y - end < GAP)) continue;
            int high = end - top, wide = right - left;
            float middle = (top + end) / 2f / h;
            if (wide <= Math.max(4, w / 400) && high >= h / 90 && high <= h / 10 && high >= 3 * wide) return middle;
            if (typed && high >= h / 180 && high <= h / 10) {
                long score = last >= 0 ? 1 + (long) ((1 - Math.abs(middle - last)) * 1000) : changed;
                if (score > best) {
                    best = score;
                    found = middle;
                }
            }
            top = end = right = -1;
            left = w;
            changed = 0;
        }
        return found;
    }
}
