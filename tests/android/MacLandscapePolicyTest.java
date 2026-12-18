// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class MacLandscapePolicyTest {
    private static void check(int actual, int expected, String message) {
        if (actual != expected) {
            throw new AssertionError(message + ": expected " + expected + ", got " + actual);
        }
    }

    private static void checkReason(String actual, String expected, String message) {
        if (expected == null ? actual != null : !expected.equals(actual)) {
            throw new AssertionError(message + ": expected " + expected + ", got " + actual);
        }
    }

    private static String coverReason(int displayId, boolean supportedDevice, boolean internal,
                                      int flags, int width, int height, double diagonalInches) {
        return MacLandscapePolicy.coverDisplayRejectionReason(displayId, 0, supportedDevice,
                internal, flags, 0x8, width, height, diagonalInches,
                1080, 2400, 6.536d);
    }

    public static void main(String[] args) {
        final int r0 = 0, r90 = 1, r180 = 2, r270 = 3;

        // The V2256A reports both panels as internal=false. Its unique 682x422, 3-inch panel passes.
        checkReason(coverReason(1, true, false, 0x4083, 682, 422, 3.005d), null,
                "V2256A cover geometry passes");
        checkReason(coverReason(0, true, false, 0x4083, 1080, 2400, 6.536d), "default_display",
                "default inner display is rejected");
        checkReason(coverReason(1, true, false, 0x8, 682, 422, 3.005d), "presentation_or_unknown_flags",
                "presentation display is rejected");
        checkReason(coverReason(2, true, false, 0x4083, 1920, 1080, 24.0d),
                "non_internal_not_verified_v2256a_cover_geometry", "ordinary USB-C display is rejected");
        checkReason(coverReason(1, false, false, 0x4083, 682, 422, 3.005d), "unsupported_device",
                "other device model is rejected");
        checkReason(coverReason(1, true, false, 0, 0, 682, 3.0d), "physical_size_unknown",
                "unknown physical mode fails closed");
        checkReason(coverReason(1, true, true, 0, 800, 1200, 6.0d),
                "not_verified_v2256a_cover_geometry", "large secondary display is rejected");

        checkReason(MacLandscapePolicy.activityDisplayRejectionReason(1, 0, 1), null,
                "Activity on verified cover is eligible");
        checkReason(MacLandscapePolicy.activityDisplayRejectionReason(0, 0, 1), "activity_on_inner_display",
                "Activity on default inner display is rejected");
        checkReason(MacLandscapePolicy.activityDisplayRejectionReason(2, 0, 1), "activity_not_on_cover_display",
                "Activity on another display is rejected");

        // Portrait-natural display: only 90/270 are landscape.
        check(MacLandscapePolicy.landscapeRotation(1080, 2400, r0, r0, r90, r180, r270), r90,
                "portrait natural at rotation 0");
        check(MacLandscapePolicy.landscapeRotation(1080, 2400, r90, r0, r90, r180, r270), r90,
                "portrait natural already at rotation 90");
        check(MacLandscapePolicy.landscapeRotation(1080, 2400, r180, r0, r90, r180, r270), r270,
                "portrait natural at rotation 180");
        check(MacLandscapePolicy.landscapeRotation(1080, 2400, r270, r0, r90, r180, r270), r270,
                "portrait natural already at rotation 270");

        // Landscape-natural display: 0/180 are landscape, regardless of current side.
        check(MacLandscapePolicy.landscapeRotation(2400, 1080, r0, r0, r90, r180, r270), r0,
                "landscape natural at rotation 0");
        check(MacLandscapePolicy.landscapeRotation(2400, 1080, r90, r0, r90, r180, r270), r0,
                "landscape natural at rotation 90");
        check(MacLandscapePolicy.landscapeRotation(2400, 1080, r180, r0, r90, r180, r270), r180,
                "landscape natural at rotation 180");
        check(MacLandscapePolicy.landscapeRotation(2400, 1080, r270, r0, r90, r180, r270), r180,
                "landscape natural at rotation 270");
        check(MacLandscapePolicy.landscapeRotation(682, 422, r270, r0, r90, r180, r270), r180,
                "V2256A cover at logged rotation 3 selects nearest landscape rotation 2");

        check(MacLandscapePolicy.landscapeRotation(0, 2400, r0, r0, r90, r180, r270), -1,
                "unknown physical width");
        check(MacLandscapePolicy.landscapeRotation(1080, 2400, -1, r0, r90, r180, r270), -1,
                "unknown rotation");
    }
}
