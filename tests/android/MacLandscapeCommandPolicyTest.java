// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class MacLandscapeCommandPolicyTest {
    private static void checkReason(String actual, String expected, String message) {
        if (expected == null ? actual != null : !expected.equals(actual)) {
            throw new AssertionError(message + ": expected " + expected + ", got " + actual);
        }
    }

    public static void main(String[] args) {
        checkReason(MacLandscapeCommandPolicy.rejectionReason(1, true, true, 2000, 0), null,
                "verified cover Display 1 with Shizuku shell UID is allowed");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(0, true, true, 2000, 0),
                "target_is_not_cover_display_1", "inner display is always rejected");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(2, false, true, 2000, 0),
                "target_is_not_cover_display_1", "USB-C or other external display is rejected");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(1, false, true, 2000, 0),
                "target_is_not_uniquely_verified_v2256a_cover", "unknown cover is rejected");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(1, true, true, 0, 0),
                "shizuku_uid_is_not_shell_2000", "root-mode Shizuku is outside the requested path");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(1, true, true, 2000, -1),
                "shizuku_permission_not_granted", "missing permission is rejected");
        checkReason(MacLandscapeCommandPolicy.rejectionReason(1, true, false, 2000, 0),
                "shizuku_binder_unavailable", "disconnected Shizuku is rejected");
        if (!MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(1, true, true, "lock 3", "lock 3"))
            throw new AssertionError("successful matching cover readback verifies landscape");
        if (MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(1, true, false, "lock 3", "lock 3"))
            throw new AssertionError("failed wm command must not verify landscape");
        if (MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(0, true, true, "lock 3", "lock 3"))
            throw new AssertionError("inner display readback must never verify cover landscape");
        if (MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(1, false, true, "lock 3", "lock 3"))
            throw new AssertionError("unverified cover identity must never verify landscape");
        if (MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(1, true, true, "lock 3", "free"))
            throw new AssertionError("mismatched direction readback must not verify landscape");
        if (MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(1, true, true, "free", "free"))
            throw new AssertionError("free rotation policy is not a landscape lock");
    }
}
