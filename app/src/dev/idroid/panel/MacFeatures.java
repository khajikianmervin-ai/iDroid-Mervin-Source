// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.ArrayList;
import java.util.List;

/**
 * macOS guest features the user can turn off in Settings. The names are passed to fwprep
 * as {@code -mac-feature-off NAME}; tools/fwprep/macos.go (macFeatures) has the same names
 * and the daemons and agents each controls.
 */
final class MacFeatures {
    static final String PREFS = "mac-features";
    static final String SOFTWARE_UPDATE = "software-update";
    /** Every switch on the Settings page, in the order shown. */
    static final String[] ALL = {SOFTWARE_UPDATE};

    /** Whether a feature is on. */
    interface Enabled {
        boolean isOn(String name);
    }

    private MacFeatures() { }

    /** fwprep arguments for the features this setting has turned off. */
    static List<String> offArgs(Enabled enabled) {
        List<String> args = new ArrayList<>();
        for (String name : ALL) {
            if (enabled.isOn(name)) continue;
            args.add("-mac-feature-off");
            args.add(name);
        }
        return args;
    }
}
