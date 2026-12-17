// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

import static java.nio.file.LinkOption.NOFOLLOW_LINKS;

public final class ContainerDatabaseTest {
    private static void check(boolean ok, Path path) {
        if (!ok) throw new AssertionError(path);
    }

    private static void clean(Path path) throws IOException {
        if (Files.isDirectory(path, NOFOLLOW_LINKS)) {
            try (DirectoryStream<Path> entries = Files.newDirectoryStream(path)) {
                for (Path p : entries) clean(p);
            }
        }
        Files.delete(path);
    }

    public static void main(String[] args) throws IOException {
        Path temp = Files.createTempDirectory("container-db");
        try {
            Path root = temp.resolve("root");
            Path library = root.resolve("private/var/mobile/Library");
            Path dir = library.resolve("MobileContainerManager");
            Path db = dir.resolve("references.sqlite3");
            Path backup = dir.resolve("references.sqlite3.zero");
            Files.createDirectories(dir);
            check(!ContainerDatabase.setAsideIfZero(root), db);
            check(Files.notExists(db), db);
            for (int size : new int[]{4096, 3239936}) {
                byte[] zeros = new byte[size];
                Files.write(db, zeros);
                check(ContainerDatabase.setAsideIfZero(root), db);
                check(Files.notExists(db) && Arrays.equals(zeros, Files.readAllBytes(backup)), backup);
                Files.write(db, new byte[8192]);
                check(!ContainerDatabase.setAsideIfZero(root), db);
                check(Files.size(db) == 8192 && Files.size(backup) == size, backup);
                Files.delete(backup);
            }
            for (String suffix : new String[]{"-wal", "-shm", "-journal"}) {
                Path sidecar = dir.resolve("references.sqlite3" + suffix);
                Files.write(sidecar, new byte[]{42});
                check(!ContainerDatabase.setAsideIfZero(root), sidecar);
                check(Files.size(db) == 8192 && Files.readAllBytes(sidecar)[0] == 42, sidecar);
                Files.delete(sidecar);
            }
            Files.write(db, new byte[0]);
            check(!ContainerDatabase.setAsideIfZero(root), db);
            byte[] data = new byte[32769];
            for (int index : new int[]{0, 16384, data.length - 1}) {
                data[index] = 1;
                Files.write(db, data);
                check(!ContainerDatabase.setAsideIfZero(root), db);
                check(Arrays.equals(data, Files.readAllBytes(db)), db);
                data[index] = 0;
            }
            try (RandomAccessFile large = new RandomAccessFile(db.toFile(), "rw")) {
                large.setLength(0);
                large.setLength(17L << 20);
            }
            check(!ContainerDatabase.setAsideIfZero(root), db);
            Files.delete(db);

            Path outside = Files.write(temp.resolve("outside"), new byte[4096]);
            Files.createSymbolicLink(db, outside);
            check(!ContainerDatabase.setAsideIfZero(root) && Files.isSymbolicLink(db), db);
            Files.delete(db);
            Files.write(db, new byte[4096]);
            Path real = Files.move(library, temp.resolve("real"));
            Files.createSymbolicLink(library, real);
            check(!ContainerDatabase.setAsideIfZero(root), library);
            check(Files.exists(db) && Files.notExists(backup), db);
            System.out.println("ContainerDatabaseTest passed");
        } finally {
            clean(temp);
        }
    }
}
