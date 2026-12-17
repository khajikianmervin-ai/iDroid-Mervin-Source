// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.List;

public final class MacFeaturesTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        check(MacFeatures.ALL.length == 1 && MacFeatures.SOFTWARE_UPDATE.equals(MacFeatures.ALL[0]),
                "feature list: software update");
        check(MacFeatures.offArgs(name -> true).isEmpty(), "enabled feature adds no flag");
        List<String> off = MacFeatures.offArgs(name -> false);
        check(off.size() == 2 && "-mac-feature-off".equals(off.get(0))
                && MacFeatures.SOFTWARE_UPDATE.equals(off.get(1)), "disabled feature adds flag pair");
    }
}
