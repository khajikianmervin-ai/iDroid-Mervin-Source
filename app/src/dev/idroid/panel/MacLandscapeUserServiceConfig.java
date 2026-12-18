// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ComponentName;

import rikka.shizuku.Shizuku;

/** Shared UserService arguments; processNameSuffix is required by Shizuku API 13.1.5. */
final class MacLandscapeUserServiceConfig {
    private static final String TAG = "idroid-mac-landscape";
    private static final String PROCESS_NAME_SUFFIX = "mac-landscape";
    private static final int VERSION = 4;

    private MacLandscapeUserServiceConfig() {}

    static Shizuku.UserServiceArgs create(ComponentName component) {
        return new Shizuku.UserServiceArgs(component)
                .tag(TAG)
                .version(VERSION)
                .daemon(false)
                .processNameSuffix(PROCESS_NAME_SUFFIX);
    }
}
