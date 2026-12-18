// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Small, testable rule for recovering a UserService bind that never delivered its callback. */
final class MacLandscapeBindingState {
    private MacLandscapeBindingState() {}

    static boolean shouldClearTimedOutBinding(boolean sameAttempt, boolean binderAlive) {
        return sameAttempt && !binderAlive;
    }
}
