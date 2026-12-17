// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/** Keeps the last bounded, line-aligned GPU host log before the next run replaces it. */
final class GpuLogRetention {
    private GpuLogRetention() { }

    static void preserveTail(File home, String sourceName, String previousName, long maxBytes)
            throws IOException {
        File source = new File(home, sourceName);
        File previous = new File(home, previousName);
        if (!source.isFile() || source.length() == 0 || maxBytes <= 0) {
            previous.delete();
            return;
        }
        File tmp = File.createTempFile("previous-gpu-", ".tmp", home);
        try {
            try (RandomAccessFile in = new RandomAccessFile(source, "r");
                 FileOutputStream out = new FileOutputStream(tmp)) {
                long end = in.length();
                long start = Math.max(0, end - maxBytes);
                in.seek(start == 0 ? 0 : start - 1);
                int preceding = start == 0 ? '\n' : in.read();
                byte[] data = new byte[(int) (end - start)];
                in.readFully(data);
                int offset = 0;
                if (preceding != '\n') {
                    while (offset < data.length && data[offset++] != '\n') { }
                }
                if (offset < data.length) out.write(data, offset, data.length - offset);
            }
            if (tmp.length() == 0) {
                previous.delete();
                return;
            }
            Files.move(tmp.toPath(), previous.toPath(), StandardCopyOption.REPLACE_EXISTING);
            tmp = null;
        } finally {
            if (tmp != null) tmp.delete();
        }
    }
}
