// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.*;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.*;

final class StorageUsage {
    static final class Item {
        final String label;
        final File file;
        final boolean clearable;
        final long bytes;
        Item(String label, File file, boolean clearable, long bytes) {
            this.label = label; this.file = file; this.clearable = clearable; this.bytes = bytes;
        }
    }
    static long bytes(File file, Path exclude) throws IOException {
        if (!Files.exists(file.toPath(), LinkOption.NOFOLLOW_LINKS)) return 0;
        long[] size = {0}; Set<Object> seen = new HashSet<>();
        Files.walkFileTree(file.toPath(), new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult preVisitDirectory(Path p, BasicFileAttributes a) {
                return p.equals(exclude) ? FileVisitResult.SKIP_SUBTREE : FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult visitFileFailed(Path p, IOException error) throws IOException {
                if (error instanceof NoSuchFileException) return FileVisitResult.CONTINUE;
                throw error;
            }
            @Override public FileVisitResult visitFile(Path p, BasicFileAttributes a) {
                if (a.isRegularFile() && (a.fileKey() == null || seen.add(a.fileKey()))) size[0] += a.size();
                return FileVisitResult.CONTINUE;
            }
        });
        return size[0];
    }
    static List<Item> scan(Context c) throws IOException {
        File home = Device.PHONE.home(c), root = new File(home, "root");
        List<Item> out = new ArrayList<>();
        out.add(new Item(c.getString(R.string.tools_storage_firmware), root, false,
                bytes(root, new File(root, "private/var").toPath())));
        add(out, c.getString(R.string.tools_storage_downloads), new File(home, "firmware"), true);
        add(out, c.getString(R.string.tools_storage_data), new File(root, "private/var"), false);
        File[] entries = new File(root, "private/var/mobile/Containers/Data/Application").listFiles();
        if (entries != null) for (File dir : entries) {
            String id = IosApps.identifier(dir);
            if (id == null) continue;
            add(out, id, dir, false);
            add(out, id + " · " + c.getString(R.string.tools_storage_cache), new File(dir, "Library/Caches"), true);
            add(out, id + " · " + c.getString(R.string.tools_storage_temporary), new File(dir, "tmp"), true);
        }
        File[] profiles = Volumes.store(home).listFiles();
        if (profiles != null) for (File file : profiles) {
            if (file.getName().startsWith(".")) continue;
            Volumes.name(file.getName());
            add(out, c.getString(R.string.tools_storage_instance, file.getName()), file, true);
        }
        return out;
    }
    private static void add(List<Item> items, String label, File file, boolean clear) throws IOException {
        if (Files.isDirectory(file.toPath(), LinkOption.NOFOLLOW_LINKS)) items.add(new Item(label, file, clear, bytes(file, null)));
    }
    static void clear(Context c, Item item, String expected) throws IOException {
        File home = Device.PHONE.home(c);
        if (Device.current(c) != Device.PHONE || !expected.equals(Volumes.identity(home)) || !item.clearable)
            throw new IOException(c.getString(R.string.backup_busy));
        Path path = item.file.toPath(), root = home.toPath();
        if (!item.file.getCanonicalFile().equals(item.file.getAbsoluteFile()) || !path.startsWith(root))
            throw new IOException("Invalid cleanup path");
        Path profiles = Volumes.store(home).toPath();
        boolean profile = path.getParent().equals(profiles) && !item.file.getName().startsWith(".")
                && !item.file.getName().equals(Volumes.active(home));
        Path apps = new File(home, "root/private/var/mobile/Containers/Data/Application").toPath();
        boolean caches = path.startsWith(apps) && ((path.getNameCount() == apps.getNameCount() + 3
                && path.endsWith("Library/Caches")) || (path.getNameCount() == apps.getNameCount() + 2 && path.endsWith("tmp")));
        if (!profile && !caches && !path.equals(new File(home, "firmware").toPath())) throw new IOException("Invalid cleanup category");
        if (!Files.isDirectory(path, LinkOption.NOFOLLOW_LINKS)) return;
        if (profile) {
            InstancePrefs.clear(c, item.file.getName());
            clearPendingShares(home, item.file.getName());
        }
        Files.walkFileTree(path, new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.delete(file); return FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult postVisitDirectory(Path dir, IOException error) throws IOException {
                if (error != null) throw error;
                if (profile || !dir.equals(path)) Files.delete(dir);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    private static void clearPendingShares(File home, String name) throws IOException {
        File pending = new File(home, "pending-shares");
        if ("Default".equals(name)) {
            File[] entries = pending.listFiles();
            if (entries == null) return;
            for (File entry : entries)
                if (entry.getName().startsWith("install-")) deleteTree(entry.toPath());
        } else {
            deleteTree(new File(pending, "volume-" + name).toPath());
        }
    }

    private static void deleteTree(Path path) throws IOException {
        if (!Files.exists(path, LinkOption.NOFOLLOW_LINKS)) return;
        Files.walkFileTree(path, new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult postVisitDirectory(Path dir, IOException error) throws IOException {
                if (error != null) throw error;
                Files.delete(dir);
                return FileVisitResult.CONTINUE;
            }
        });
    }
}
