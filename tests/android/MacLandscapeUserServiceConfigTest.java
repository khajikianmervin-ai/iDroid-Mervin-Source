// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.lang.reflect.Field;

import rikka.shizuku.Shizuku;

public final class MacLandscapeUserServiceConfigTest {
    private static Object readField(Shizuku.UserServiceArgs args, String name) throws Exception {
        Field field = args.getClass().getDeclaredField(name);
        field.setAccessible(true);
        return field.get(args);
    }

    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    public static void main(String[] args) throws Exception {
        // ComponentName is only carried into UserServiceArgs; no Android framework calls are needed.
        Shizuku.UserServiceArgs config = MacLandscapeUserServiceConfig.create(null);
        check("mac-landscape".equals(readField(config, "processName")),
                "UserService process name suffix must be non-null and stable");
        check("idroid-mac-landscape".equals(readField(config, "tag")),
                "UserService tag must remain stable");
        check(Integer.valueOf(4).equals(readField(config, "versionCode")),
                "UserService version must be incremented");
        check(Boolean.FALSE.equals(readField(config, "daemon")),
                "UserService must remain non-daemon");
    }
}
