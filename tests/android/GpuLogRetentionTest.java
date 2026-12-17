// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/** Host-side regression tests for preserving the previous GPU host log. */
public class GpuLogRetentionTest {
    public static void main(String[] args) throws Exception {
        File dir = Files.createTempDirectory("gpu-boot").toFile();
        File log = new File(dir, "gpu-host.log");
        File previous = new File(dir, "gpu-host.previous.log");
        try {
            Files.write(log.toPath(), "one\ntwo\nthree\n".getBytes(StandardCharsets.UTF_8));
            GpuLogRetention.preserveTail(dir, "gpu-host.log", "gpu-host.previous.log", 8);
            String saved = new String(Files.readAllBytes(previous.toPath()), StandardCharsets.UTF_8);
            if (!"three\n".equals(saved))
                throw new AssertionError("GPU log must start at a line boundary: " + saved);

            Files.write(log.toPath(), "new run\n".getBytes(StandardCharsets.UTF_8));
            GpuLogRetention.preserveTail(dir, "gpu-host.log", "gpu-host.previous.log", 64);
            saved = new String(Files.readAllBytes(previous.toPath()), StandardCharsets.UTF_8);
            if (!"new run\n".equals(saved)) throw new AssertionError("GPU log was not refreshed");

            Files.delete(log.toPath());
            GpuLogRetention.preserveTail(dir, "gpu-host.log", "gpu-host.previous.log", 64);
            if (previous.exists()) throw new AssertionError("stale GPU log retained without source");
        } finally {
            log.delete();
            previous.delete();
            dir.delete();
        }
        System.out.println("GpuLogRetention OK");
    }
}
