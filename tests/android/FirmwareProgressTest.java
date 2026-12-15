// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;

public final class FirmwareProgressTest {
    public static void main(String[] args) throws IOException {
        Path part = Files.createTempFile("part", ".bin");
        Path list = Files.createTempFile("chunks", ".log");
        long[] got = {4, 2};
        FirmwareDownload.status.done = 6;
        try (FileOutputStream out = new FileOutputStream(part.toFile());
             FileOutputStream log = new FileOutputStream(list.toFile())) {
            out.write(new byte[10]);
            FileOutputStream broken = new FileOutputStream(list.toFile(), true);
            broken.close();
            for (int attempt = 0; attempt < 2; attempt++) {
                FirmwareDownload.status.done += 4;
                try {
                    FirmwareDownload.recordChunk(out.getChannel(), broken, got, 1, 6, true);
                    throw new AssertionError("accepted closed log");
                } catch (IOException expected) {
                    if (got[1] != 2 || FirmwareDownload.status.done != 6)
                        throw new AssertionError("progress after failed log = " + FirmwareDownload.status.done);
                }
            }
            FirmwareDownload.status.done += 4;
            FirmwareDownload.recordChunk(out.getChannel(), log, got, 1, 6, true);
            if (got[1] != 6 || FirmwareDownload.status.done != 10) throw new AssertionError();
            System.out.println("FirmwareProgressTest passed");
        } finally {
            Files.deleteIfExists(part);
            Files.deleteIfExists(list);
        }
    }
}
