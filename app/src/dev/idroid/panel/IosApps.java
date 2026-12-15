// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;
import android.graphics.drawable.Icon;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Map;

final class IosApps {
    static boolean valid(String id) { return id != null && id.matches("[A-Za-z0-9][A-Za-z0-9.-]{0,254}"); }
    static Map<String, String> plist(File f) {
        try {
            if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS) || f.length() > 1048576
                    || !f.getCanonicalFile().equals(f.getAbsoluteFile())) return null;
            return IpaPayload.read(Files.readAllBytes(f.toPath()));
        } catch (IOException | RuntimeException e) { return null; }
    }
    static String identifier(File container) {
        Map<String, String> values = plist(new File(container, ".com.apple.mobile_container_manager.metadata.plist"));
        String id = values == null ? null : values.get("MCMMetadataIdentifier");
        return valid(id) ? id : null;
    }
    static final class App {
        final String id, label;
        App(String id, String label) { this.id = id; this.label = label == null || label.isEmpty() ? id : label; }
    }
    static List<App> list(File home) {
        List<App> result = new ArrayList<>();
        scan(new File(home, "root/Applications"), result);
        File[] containers = new File(home, "root/private/var/containers/Bundle/Application").listFiles();
        if (containers != null) for (File container : containers) scan(container, result);
        result.sort(Comparator.comparing(a -> a.label));
        return result;
    }
    private static void scan(File dir, List<App> result) {
        File[] files = dir.listFiles();
        if (files == null) return;
        for (File file : files) {
            if (!file.getName().endsWith(".app")) continue;
            Map<String, String> info = plist(new File(file, "Info.plist"));
            if (info == null || !valid(info.get("CFBundleIdentifier"))) continue;
            String id = info.get("CFBundleIdentifier");
            if (result.stream().anyMatch(a -> a.id.equals(id))) continue;
            result.add(new App(id, info.getOrDefault("CFBundleDisplayName", info.get("CFBundleName"))));
        }
    }
    static Intent intent(Context c, String id, String instance) {
        return new Intent(c, AppLaunchActivity.class).setAction("dev.idroid.panel.OPEN_APP")
                .putExtra("bundle", id).putExtra("instance", instance)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
    }
    static boolean pin(Context c, App app) {
        ShortcutManager manager = c.getSystemService(ShortcutManager.class);
        if (manager == null || !manager.isRequestPinShortcutSupported()) return false;
        String instance = InstancePrefs.active(c);
        return manager.requestPinShortcut(new ShortcutInfo.Builder(c, "ios:" + instance + ":" + app.id)
                .setShortLabel(app.label).setLongLabel(app.label + " · " + instance)
                .setIcon(Icon.createWithResource(c, R.mipmap.ic_launcher))
                .setIntent(intent(c, app.id, instance)).build(), null);
    }
}
