// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;

import java.util.ArrayList;
import java.util.List;

/**
 * What the Mac has of this phone: processors, memory, and the size of its screen. Each is read
 * as macOS starts ({@link Kernel}); {@link #booted} remembers what it started with, so that the
 * settings can say when a restart is due.
 */
final class MacSpecs {
    private static final String PREFS = "mac-specs", CORES = "cores", MEMORY = "memory_gb",
            HEIGHT = "screen_height", SHARE = "share", BOOTED = "booted";
    /** A Mac's memory sizes, in GB. */
    private static final int[] SIZES = {4, 6, 8, 12, 16, 24, 32};
    /** 16:9 heights to choose from below the phone's own. */
    private static final int[] HEIGHTS = {720, 900, 1080, 1440};

    /**
     * macOS draws a panel's pixels one for one, so on a phone's screen all of them make a desk of
     * tiny windows. Setup Assistant's still fits in this.
     */
    private static final int DEFAULT_HEIGHT = 900;

    /** 0 in each: all the phone has. */
    final int cores, memoryGb, height;

    /** The phone's folder that the Mac has as a volume ({@link MacShare}), or null. */
    final String share;

    private MacSpecs(int cores, int memoryGb, int height, String share) {
        this.cores = cores;
        this.memoryGb = memoryGb;
        this.height = height;
        this.share = share;
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static MacSpecs load(Context c) {
        SharedPreferences p = prefs(c);
        return new MacSpecs(p.getInt(CORES, 0), p.getInt(MEMORY, 0), p.getInt(HEIGHT, DEFAULT_HEIGHT),
                p.getString(SHARE, null));
    }

    static void setCores(Context c, int n) { prefs(c).edit().putInt(CORES, n).apply(); }
    static void setMemory(Context c, int gb) { prefs(c).edit().putInt(MEMORY, gb).apply(); }
    static void setHeight(Context c, int h) { prefs(c).edit().putInt(HEIGHT, h).apply(); }
    static void setShare(Context c, String path) { prefs(c).edit().putString(SHARE, path).apply(); }

    /** ikernel's options for these (kernel/specs.h). */
    List<String> options() {
        List<String> o = new ArrayList<>();
        if (cores > 0) {
            o.add("--cores");
            o.add(String.valueOf(cores));
        }
        if (memoryGb > 0) {
            o.add("--memory");
            o.add(String.valueOf(memoryGb * 1024));
        }
        if (share != null && MacShare.allowed()) {
            o.add("--share");
            o.add(share);
        }
        return o;
    }

    /** Everything that takes a restart, as one line. */
    static String line(Context c) {
        MacSpecs s = load(c);
        return s.cores + " " + s.memoryGb + " " + MacDesktop.panelSpec(Device.macPanelGeometry(c))
                + " " + Gpu.limitedRate(c) + " " + (MacShare.allowed() ? s.share : null);
    }

    static void booted(Context c, String line) { prefs(c).edit().putString(BOOTED, line).apply(); }

    /** Whether the Mac that started last did so with other choices than are made now. */
    static boolean restartDue(Context c) {
        String was = prefs(c).getString(BOOTED, null);
        return was != null && !was.equals(line(c));
    }

    static int phoneCores() {
        return Math.max(1, (int) android.system.Os.sysconf(android.system.OsConstants._SC_NPROCESSORS_CONF));
    }

    static int phoneMemoryGb(Context c) {
        android.app.ActivityManager.MemoryInfo m = new android.app.ActivityManager.MemoryInfo();
        c.getSystemService(android.app.ActivityManager.class).getMemoryInfo(m);
        return nominalGb(m.totalMem);
    }

    /** The size a phone is sold as: Android's total leaves out what the hardware keeps. */
    static int nominalGb(long bytes) {
        double gb = bytes / (double) (1L << 30);
        for (int size : SIZES) if (gb <= size && gb > size * 0.82) return size;
        return (int) Math.ceil(gb);
    }

    /** The sizes below the phone's own; 0, all of it, comes first. */
    static int[] memoryChoices(int phoneGb) {
        return below(SIZES, phoneGb);
    }

    static int[] heightChoices(int fullHeight) {
        return below(HEIGHTS, fullHeight);
    }

    private static int[] below(int[] sizes, int full) {
        int n = 0;
        while (n < sizes.length && sizes[n] < full) ++n;
        int[] out = new int[n + 1];
        for (int i = 0; i < n; ++i) out[i + 1] = sizes[n - 1 - i];
        return out;
    }

    /** A panel of {w, h, ppi} made `height` high: the same size in the hand, of fewer and larger pixels. */
    static int[] scaled(int[] panel, int height) {
        if (height <= 0 || height >= panel[1]) return panel;
        int w = (int) Math.round((double) panel[0] * height / panel[1]) & ~1;
        int ppi = Math.max(120, (int) Math.round((double) panel[2] * height / panel[1]));
        return new int[] {w, height & ~1, ppi};
    }
}
