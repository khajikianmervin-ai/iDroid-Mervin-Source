// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Fail-closed checks shared by rotation commands and their Shizuku shell fallback. */
final class MacLandscapeCommandPolicy {
    static final int COVER_DISPLAY_ID = 1;
    static final int SHIZUKU_SHELL_UID = 2000;
    static final int PERMISSION_GRANTED = 0;

    private MacLandscapeCommandPolicy() {}

    static String rejectionReason(int displayId, boolean uniquelyVerifiedV2256ACover,
                                  boolean shizukuBinderAvailable, int shizukuUid,
                                  int permissionValue) {
        if (displayId != COVER_DISPLAY_ID) return "target_is_not_cover_display_1";
        if (!uniquelyVerifiedV2256ACover) return "target_is_not_uniquely_verified_v2256a_cover";
        if (!shizukuBinderAvailable) return "shizuku_binder_unavailable";
        if (shizukuUid != SHIZUKU_SHELL_UID) return "shizuku_uid_is_not_shell_2000";
        if (permissionValue != PERMISSION_GRANTED) return "shizuku_permission_not_granted";
        return null;
    }

    /** A permission callback is not evidence: only a successful readback of the cover lock is. */
    static boolean isVerifiedLandscapeReadback(int displayId, boolean uniquelyVerifiedV2256ACover,
                                               boolean commandSucceeded, String expected, String actual) {
        return displayId == COVER_DISPLAY_ID && uniquelyVerifiedV2256ACover && commandSucceeded
                && expected != null && expected.matches("lock [0-3]") && expected.equals(actual);
    }
}
