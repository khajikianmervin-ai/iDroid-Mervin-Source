// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Pure display-geometry logic, kept Android-free for host-side tests. */
final class MacLandscapePolicy {
    private static final double MAX_COVER_DIAGONAL_RATIO = 0.72d;
    private static final double MAX_COVER_PIXEL_AREA_RATIO = 0.60d;
    private static final int V2256A_COVER_SHORT_SIDE_PX = 422;
    private static final int V2256A_COVER_LONG_SIDE_PX = 682;
    private static final int V2256A_COVER_SHORT_TOLERANCE_PX = 12;
    private static final int V2256A_COVER_LONG_TOLERANCE_PX = 20;
    private static final double V2256A_COVER_MIN_DIAGONAL_IN = 2.70d;
    private static final double V2256A_COVER_MAX_DIAGONAL_IN = 3.30d;

    private MacLandscapePolicy() { }

    /**
     * Accepts only the V2256A's verified small-panel geometry. This device reports both physical
     * panels as non-internal, so isInternal() is diagnostic metadata, not a cover-screen gate.
     * Unknown flags, Presentation displays, other-sized USB-C displays and ambiguous candidates
     * fail closed; the caller separately requires the Activity to be on the unique candidate.
     */
    static String coverDisplayRejectionReason(int displayId, int defaultDisplayId,
                                              boolean supportedDevice, boolean internal,
                                              int flags, int presentationFlag,
                                              int width, int height, double diagonalInches,
                                              int innerWidth, int innerHeight, double innerDiagonalInches) {
        if (!supportedDevice) return "unsupported_device";
        if (displayId == defaultDisplayId) return "default_display";
        if (flags < 0 || (flags & presentationFlag) != 0) return "presentation_or_unknown_flags";
        if (width <= 0 || height <= 0 || innerWidth <= 0 || innerHeight <= 0
                || !positiveFinite(diagonalInches) || !positiveFinite(innerDiagonalInches)) {
            return "physical_size_unknown";
        }
        if (!isVerifiedV2256ACoverGeometry(width, height, diagonalInches)) {
            return internal ? "not_verified_v2256a_cover_geometry"
                    : "non_internal_not_verified_v2256a_cover_geometry";
        }
        long area = (long) width * (long) height;
        long innerArea = (long) innerWidth * (long) innerHeight;
        if (area <= 0 || innerArea <= 0) return "physical_size_unknown";
        double diagonalRatio = diagonalInches / innerDiagonalInches;
        double areaRatio = area / (double) innerArea;
        if (diagonalRatio > MAX_COVER_DIAGONAL_RATIO || areaRatio > MAX_COVER_PIXEL_AREA_RATIO) {
            return "not_significantly_smaller_than_inner";
        }
        return null;
    }

    private static boolean isVerifiedV2256ACoverGeometry(int width, int height, double diagonalInches) {
        if (width <= 0 || height <= 0 || !positiveFinite(diagonalInches)) return false;
        int shortSide = Math.min(width, height);
        int longSide = Math.max(width, height);
        return Math.abs(shortSide - V2256A_COVER_SHORT_SIDE_PX) <= V2256A_COVER_SHORT_TOLERANCE_PX
                && Math.abs(longSide - V2256A_COVER_LONG_SIDE_PX) <= V2256A_COVER_LONG_TOLERANCE_PX
                && diagonalInches >= V2256A_COVER_MIN_DIAGONAL_IN
                && diagonalInches <= V2256A_COVER_MAX_DIAGONAL_IN;
    }

    /** Gate the live Activity against the unique cover candidate, never against an assumed ID. */
    static String activityDisplayRejectionReason(int activityDisplayId, int defaultDisplayId,
                                                 int candidateDisplayId) {
        if (activityDisplayId == defaultDisplayId) return "activity_on_inner_display";
        if (activityDisplayId < 0) return "activity_display_unavailable";
        if (activityDisplayId != candidateDisplayId) return "activity_not_on_cover_display";
        return null;
    }

    /**
     * Returns the nearest landscape rotation for this physical display, or -1 if its natural mode
     * or current rotation is unknown. Rotation constants are supplied by the Android caller.
     */
    static int landscapeRotation(int physicalWidth, int physicalHeight, int currentRotation,
                                 int rotation0, int rotation90, int rotation180, int rotation270) {
        if (physicalWidth <= 0 || physicalHeight <= 0) return -1;
        boolean naturalLandscape = physicalWidth > physicalHeight;
        if (naturalLandscape) {
            if (currentRotation == rotation0 || currentRotation == rotation180) return currentRotation;
            if (currentRotation == rotation90) return rotation0;
            if (currentRotation == rotation270) return rotation180;
        } else {
            if (currentRotation == rotation90 || currentRotation == rotation270) return currentRotation;
            if (currentRotation == rotation0) return rotation90;
            if (currentRotation == rotation180) return rotation270;
        }
        return -1;
    }

    private static boolean positiveFinite(double value) {
        return value > 0d && !Double.isNaN(value) && !Double.isInfinite(value);
    }
}
