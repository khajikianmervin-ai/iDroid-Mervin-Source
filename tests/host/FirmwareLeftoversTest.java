// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Arrays;

public final class FirmwareLeftoversTest {
    private static final String[] OLD = {"Firmware/all_flash/tree.im4p", "1.dmg", "2.dmg.aea"};
    private static final String[] NEW = {"Firmware/all_flash/tree.im4p", "3.dmg", "4.dmg.aea"};

    private static File dir(String... files) throws IOException {
        File d = Files.createTempDirectory("leftovers").toFile();
        for (String f : files) Files.write(new File(d, f).toPath(), new byte[] {1});
        return d;
    }

    private static void holds(File d, String... want) {
        String[] got = d.list();
        Arrays.sort(got);
        Arrays.sort(want);
        if (!Arrays.equals(got, want)) throw new AssertionError(Arrays.toString(got) + ", want " + Arrays.toString(want));
    }

    private static void clear(File d, String build, String[] members) throws IOException {
        if (!FirmwareLeftovers.clear(d, build, members)) throw new AssertionError("not clean");
    }

    public static void main(String[] args) throws IOException {
        // Paused by an app from before the build was noted, then updated to the next firmware.
        File d = dir("tree.im4p", "1.dmg", "2.dmg.aea.part", "2.dmg.aea.part.chunks");
        clear(d, "B", NEW);
        holds(d, "build");
        // What the new build downloads stays, whole or not.
        for (String f : new String[] {"tree.im4p", "3.dmg", "4.dmg.aea.part", "4.dmg.aea.part.chunks"})
            Files.write(new File(d, f).toPath(), new byte[] {1});
        clear(d, "B", NEW);
        holds(d, "build", "tree.im4p", "3.dmg", "4.dmg.aea.part", "4.dmg.aea.part.chunks");
        // The build after it, even where a member kept its name.
        clear(d, "C", new String[] {NEW[0], "3.dmg", "5.dmg.aea"});
        holds(d, "build");

        // The same firmware after the update: the download goes on, with the small tree fetched again.
        d = dir("tree.im4p", "1.dmg", "2.dmg.aea.part", "2.dmg.aea.part.chunks");
        clear(d, "A", OLD);
        holds(d, "build", "1.dmg", "2.dmg.aea.part", "2.dmg.aea.part.chunks");

        clear(new File(d, "none"), "A", OLD);  // nothing was downloaded: no directory is made
        if (new File(d, "none").exists()) throw new AssertionError("made a directory");
        System.out.println("FirmwareLeftoversTest passed");
    }
}
