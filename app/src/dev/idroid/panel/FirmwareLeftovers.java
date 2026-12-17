// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * What a download of another build left in the firmware's directory. An update of the app can
 * move a device to a newer build, whose members have other names: nothing would go on with the
 * old ones or delete them, and they are gigabytes. The directory says in BUILD whose it is.
 */
final class FirmwareLeftovers {
    static final String BUILD = "build";

    private FirmwareLeftovers() { }

    /**
     * Makes `dir` that of `build`, whose members are `members` (the device tree first), and
     * deletes what is there of another. A directory from before there was a BUILD keeps the
     * files with this build's names, but not the tree: its name is the same in every build.
     * False if something could not be deleted; it is tried again the next time.
     */
    static boolean clear(File dir, String build, String[] members) throws IOException {
        File[] files = dir.listFiles();
        if (files == null) return true;  // no directory: nothing was downloaded
        File stamp = new File(dir, BUILD);
        String had = stamp.exists()
                ? new String(Files.readAllBytes(stamp.toPath()), StandardCharsets.UTF_8).trim() : null;
        if (build.equals(had)) return true;
        boolean clean = true;
        for (File f : files) {
            if (f.equals(stamp) || !f.isFile() || (had == null && ofMember(f.getName(), members))) continue;
            if (!f.delete() && f.exists()) clean = false;
        }
        if (clean) Files.write(stamp.toPath(), (build + "\n").getBytes(StandardCharsets.UTF_8));
        return clean;
    }

    /** Whether the file is one of the images, or of its download (NAME.part, NAME.part.chunks). */
    private static boolean ofMember(String file, String[] members) {
        for (int i = 1; i < members.length; i++) {
            String name = members[i].substring(members[i].lastIndexOf('/') + 1);
            if (file.equals(name) || file.startsWith(name + ".part")) return true;
        }
        return false;
    }
}
