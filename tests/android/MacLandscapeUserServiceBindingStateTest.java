// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class MacLandscapeUserServiceBindingStateTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    public static void main(String[] args) {
        check(MacLandscapeBindingState.shouldClearTimedOutBinding(true, false),
                "current timed-out attempt must be cleared so the next reconcile can bind again");
        check(!MacLandscapeBindingState.shouldClearTimedOutBinding(false, false),
                "a stale timeout must not clear a newer bind attempt");
        check(!MacLandscapeBindingState.shouldClearTimedOutBinding(true, true),
                "a live binder that arrived during timeout handling must be retained");
    }
}
