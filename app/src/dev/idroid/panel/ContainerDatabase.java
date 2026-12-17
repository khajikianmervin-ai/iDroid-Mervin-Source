// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Objects;

import static java.nio.file.LinkOption.NOFOLLOW_LINKS;

/** Before launchd starts, give containermanagerd one chance to recreate a database
 * left entirely zero-filled by an interrupted first boot (#1200, #2492). */
final class ContainerDatabase {
    private ContainerDatabase() { }

    static boolean setAsideIfZero(Path root) throws IOException {
        if (!Files.isDirectory(root, NOFOLLOW_LINKS)) return false;
        Path dir = root;
        for (String part : new String[]{"private", "var", "mobile", "Library", "MobileContainerManager"}) {
            dir = dir.resolve(part);
            if (!Files.isDirectory(dir, NOFOLLOW_LINKS)) return false;
        }
        String name = "references.sqlite3";
        Path db = dir.resolve(name);
        if (!Files.isRegularFile(db, NOFOLLOW_LINKS)) return false;
        BasicFileAttributes before = Files.readAttributes(db, BasicFileAttributes.class, NOFOLLOW_LINKS);
        long size = before.size();
        // Empty files are valid for SQLite. Bound work on the boot path (the larger
        // report was 3,239,936 bytes), and check every byte, including the last page.
        if (!before.isRegularFile() || size == 0 || size > (16L << 20)) return false;
        try (InputStream in = Files.newInputStream(db, NOFOLLOW_LINKS)) {
            byte[] buf = new byte[16384];
            long left = size;
            while (left > 0) {
                int n = in.read(buf);
                if (n <= 0 || n > left) return false;
                for (int i = 0; i < n; i++) if (buf[i] != 0) return false;
                left -= n;
            }
            if (in.read() != -1) return false;
        }
        // A journal or WAL could recover the database. Leave the entire set to SQLite.
        // Keep the first backup even if a second attempt fails the same way.
        for (String suffix : new String[]{"-journal", "-wal", "-shm", ".zero"})
            if (!Files.notExists(dir.resolve(name + suffix), NOFOLLOW_LINKS)) return false;
        BasicFileAttributes after = Files.readAttributes(db, BasicFileAttributes.class, NOFOLLOW_LINKS);
        if (!after.isRegularFile() || size != after.size()
                || !before.lastModifiedTime().equals(after.lastModifiedTime())
                || !Objects.equals(before.fileKey(), after.fileKey())) return false;
        Files.move(db, dir.resolve(name + ".zero"));
        return true;
    }
}
