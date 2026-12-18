// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.util.DisplayMetrics;
import android.view.Display;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Runtime, fail-closed selection of the vivo V2256A's small built-in cover display. */
final class MacLandscapeDisplaySelector {
    private static final double MAX_COVER_DIAGONAL_RATIO = 0.72d;
    private static final double MAX_COVER_PIXEL_AREA_RATIO = 0.60d;

    private MacLandscapeDisplaySelector() { }

    static final class Selection {
        final Display targetDisplay;
        final String reason;
        final String inventory;

        Selection(Display display, String gate, String displays) {
            targetDisplay = display;
            reason = gate;
            inventory = displays;
        }
    }

    private static final class Geometry {
        final Display display;
        final Display.Mode mode;
        final DisplayMetrics metrics;
        final int width;
        final int height;
        final double diagonalInches;
        final long pixelArea;

        Geometry(Display display) {
            this.display = display;
            Display.Mode currentMode = null;
            DisplayMetrics realMetrics = new DisplayMetrics();
            int w = 0;
            int h = 0;
            double diagonal = 0d;
            try {
                currentMode = display != null ? display.getMode() : null;
                if (display != null) display.getRealMetrics(realMetrics);
                if (currentMode != null) {
                    w = currentMode.getPhysicalWidth();
                    h = currentMode.getPhysicalHeight();
                }
                if (w > 0 && h > 0 && positiveFinite(realMetrics.xdpi) && positiveFinite(realMetrics.ydpi)) {
                    diagonal = Math.hypot(w / (double) realMetrics.xdpi, h / (double) realMetrics.ydpi);
                }
            } catch (Throwable ignored) {
                // Unknown geometry is deliberately rejected by the pure policy below.
            }
            mode = currentMode;
            metrics = realMetrics;
            width = w;
            height = h;
            diagonalInches = diagonal;
            pixelArea = w > 0 && h > 0 ? (long) w * (long) h : 0L;
        }

        boolean hasKnownSize() {
            return width > 0 && height > 0 && positiveFinite(diagonalInches);
        }
    }

    static Selection selectForActivity(Context context, int activityDisplayId) {
        DisplayManager manager = context.getSystemService(DisplayManager.class);
        if (manager == null) return new Selection(null, "display_manager_unavailable", "<unavailable>");

        Display[] displays;
        try {
            displays = manager.getDisplays();
        } catch (Throwable t) {
            return new Selection(null, "display_inventory_failed:" + t.getClass().getSimpleName(), "<failed>");
        }
        if (displays == null) displays = new Display[0];

        final boolean supportedDevice = isTargetDevice();
        Display defaultDisplay = manager.getDisplay(Display.DEFAULT_DISPLAY);
        Geometry inner = new Geometry(defaultDisplay);
        String baseFailure = null;
        if (!supportedDevice) baseFailure = "unsupported_device";
        else if (defaultDisplay == null || !defaultDisplay.isValid()) baseFailure = "default_inner_display_unavailable";
        // V2256A's Android 15 display inventory reports isInternal=false for both panels.
        // The default display ID plus its known large geometry identifies the inner panel here.
        else if (!inner.hasKnownSize()) baseFailure = "default_inner_size_unknown";

        List<Display> candidates = new ArrayList<>();
        List<String> inventory = new ArrayList<>();
        for (Display display : displays) {
            if (display == null) continue;
            Geometry geometry = new Geometry(display);
            boolean internal = isInternal(display);
            int flags = safeFlags(display);
            String candidateReason;
            if (baseFailure != null) {
                candidateReason = baseFailure;
            } else {
                candidateReason = MacLandscapePolicy.coverDisplayRejectionReason(
                        display.getDisplayId(), Display.DEFAULT_DISPLAY, supportedDevice,
                        internal, flags, Display.FLAG_PRESENTATION,
                        geometry.width, geometry.height, geometry.diagonalInches,
                        inner.width, inner.height, inner.diagonalInches);
            }
            if (candidateReason == null) candidates.add(display);
            inventory.add(describe(display, geometry, internal, flags, candidateReason));
        }

        Display uniqueCandidate = candidates.size() == 1 ? candidates.get(0) : null;
        String gate;
        if (baseFailure != null) gate = baseFailure;
        else if (candidates.isEmpty()) gate = "no_verified_cover_display";
        else if (candidates.size() != 1) gate = "ambiguous_cover_displays";
        else {
            String activityGate = MacLandscapePolicy.activityDisplayRejectionReason(
                    activityDisplayId, Display.DEFAULT_DISPLAY, uniqueCandidate.getDisplayId());
            gate = activityGate == null ? "eligible" : activityGate;
        }

        String details = "device=" + Build.MANUFACTURER + "/" + Build.MODEL + "/" + Build.DEVICE
                + " supportedV2256A=" + supportedDevice
                + " activityDisplay=" + activityDisplayId
                + " defaultInner=" + describeInner(inner)
                + " coverCandidates=" + candidateIds(candidates)
                + " gate=" + gate
                + " displays=[" + join(inventory, " | ") + "]";
        return new Selection("eligible".equals(gate) ? uniqueCandidate : null, gate, details);
    }

    /** Used before restoring a persisted policy: never send wm to a display not verified as cover now. */
    static boolean isVerifiedCoverDisplay(Context context, int displayId) {
        Selection selection = selectForActivity(context, displayId);
        return "eligible".equals(selection.reason) && selection.targetDisplay != null
                && selection.targetDisplay.getDisplayId() == displayId;
    }

    static boolean isDisplayPresent(Context context, int displayId) {
        DisplayManager manager = context.getSystemService(DisplayManager.class);
        if (manager == null) return false;
        try {
            Display display = manager.getDisplay(displayId);
            return display != null && display.isValid();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean isTargetDevice() {
        return "vivo".equalsIgnoreCase(Build.MANUFACTURER)
                && "V2256A".equalsIgnoreCase(Build.MODEL);
    }

    private static boolean isInternal(Display display) {
        if (display == null || Build.VERSION.SDK_INT < 29) return false;
        try {
            return display.isInternal();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static int safeFlags(Display display) {
        try {
            return display.getFlags();
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private static String describe(Display display, Geometry geometry, boolean internal, int flags,
                                   String candidateReason) {
        String name;
        int rotation = -1;
        int state = -1;
        try { name = display.getName(); } catch (Throwable t) { name = "<unavailable>"; }
        try { rotation = display.getRotation(); } catch (Throwable ignored) { }
        try { state = display.getState(); } catch (Throwable ignored) { }
        name = clean(name);
        String mode = geometry.mode == null ? "unknown" : geometry.width + "x" + geometry.height
                + "@" + String.format(Locale.ROOT, "%.2f", geometry.mode.getRefreshRate());
        DisplayMetrics metrics = geometry.metrics;
        return "{id=" + display.getDisplayId() + ",name='" + name + "',typeClass="
                + (internal ? "BUILT_IN" : "EXTERNAL_OR_VIRTUAL") + ",internal=" + internal
                + ",flags=0x" + String.format(Locale.ROOT, "%08x", flags)
                + ",presentation=" + (flags >= 0 && (flags & Display.FLAG_PRESENTATION) != 0)
                + ",mode=" + mode + ",rotation=" + rotation + ",state=" + state
                + ",realMetrics=" + metrics.widthPixels + "x" + metrics.heightPixels
                + "@" + metrics.densityDpi + "dpi,xdpi=" + String.format(Locale.ROOT, "%.1f", metrics.xdpi)
                + ",ydpi=" + String.format(Locale.ROOT, "%.1f", metrics.ydpi)
                + ",diagonalIn=" + String.format(Locale.ROOT, "%.3f", geometry.diagonalInches)
                + ",pxArea=" + geometry.pixelArea + ",candidate="
                + (candidateReason == null ? "verified_cover" : candidateReason) + "}";
    }

    private static String describeInner(Geometry geometry) {
        if (geometry.display == null) return "unavailable";
        return "id=" + geometry.display.getDisplayId() + ",internal=" + isInternal(geometry.display)
                + ",mode=" + geometry.width + "x" + geometry.height
                + ",diagonalIn=" + String.format(Locale.ROOT, "%.3f", geometry.diagonalInches);
    }

    private static String candidateIds(List<Display> candidates) {
        List<String> ids = new ArrayList<>();
        for (Display display : candidates) ids.add(Integer.toString(display.getDisplayId()));
        return join(ids, ",");
    }

    private static String clean(String value) {
        if (value == null || value.isEmpty()) return "<empty>";
        String cleaned = value.replace("\\", "_").replace("'", "_").replace(",", "_")
                .replace("[", "_").replace("]", "_").replace("|", "_");
        return cleaned.length() > 100 ? cleaned.substring(0, 100) : cleaned;
    }

    private static String join(List<String> values, String delimiter) {
        StringBuilder out = new StringBuilder();
        for (String value : values) {
            if (out.length() != 0) out.append(delimiter);
            out.append(value);
        }
        return out.toString();
    }

    private static boolean positiveFinite(double value) {
        return value > 0d && !Double.isNaN(value) && !Double.isInfinite(value);
    }
}
