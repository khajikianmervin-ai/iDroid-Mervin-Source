// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;

/**
 * The arguments ikernel is told at the next start: files/ikernel.args, one argument per line,
 * which Kernel.lines reads it as. Settings' developer diagnostics types them here instead of
 * over adb, so a diagnostic needs no cable and the file reaches Share logs as it is.
 *
 * Nothing here touches Android, so the text and its file are checked as a unit test.
 */
final class GuestOptions {
    private GuestOptions() { }

    /** The field's lines as arguments: trimmed, and the blanks dropped, as Kernel reads them. */
    static List<String> arguments(String text) {
        List<String> args = new ArrayList<>();
        if (text == null) return args;
        for (String line : text.split("\n")) {
            String trimmed = line.trim();
            if (!trimmed.isEmpty()) args.add(trimmed);
        }
        return args;
    }

    /** The field's text for arguments, one per line. */
    static String text(List<String> args) {
        StringBuilder text = new StringBuilder();
        if (args != null)
            for (String arg : args) {
                if (text.length() > 0) text.append('\n');
                text.append(arg);
            }
        return text.toString();
    }

    /**
     * The options a diagnostic needs, one argument per line, each a whole argument as
     * kernel/main.cpp's option loop reads it: a flag and its value on separate lines, so copying
     * a line cannot give ikernel an argument it rejects through usage(). The flags describing
     * the display, the panel and the rendering links belong to the app itself and are not typed
     * here (Kernel.java:138-236, Gpu.java:236-244); what these do is worded in the strings
     * beside the field.
     */
    static final String OPTIONS =
            "--log\n"
          + "trap,missing,load,vm,path,enter,caller,frames\n"
          + "-e\n"
          + "KEY=VALUE\n"
          + "--guest-env\n"
          + "KEY=VALUE\n"
          + "--only\n"
          + "PROGRAM\n"
          + "--pid\n"
          + "N\n"
          + "--probe-after\n"
          + "N\n"
          + "--probe\n"
          + "ADDR[:HITS[:REG[:OFF]]]\n"
          + "--poke\n"
          + "ADDR=VALUE\n"
          + "--scratch\n"
          + "DIR\n"
          + "--no-qos-nice\n"
          + "--pacga-trap\n"
          + "--avc-decoder\n"
          + "--hevc-decoder\n";

    /**
     * How many of the arguments are options: the ones starting with a dash, since a value on its
     * own line belongs to the flag before it. The rest still reach ikernel as they are, so a file
     * holding no options is not the guest's own defaults.
     */
    static int options(List<String> args) {
        int count = 0;
        if (args != null)
            for (String arg : args)
                if (arg.startsWith("-")) count++;
        return count;
    }

    /** The options kernel/main.cpp's option loop reads alone, without a value after them. */
    private static final java.util.Set<String> ALONE = new java.util.HashSet<>(java.util.Arrays.asList(
            "--no-qos-nice", "--pacga-trap", "--avc-decoder", "--hevc-decoder"));

    /** Whether an option takes its value on the line after it. */
    static boolean takesValue(String option) {
        return option.startsWith("-") && !ALONE.contains(option);
    }

    /**
     * Writes the file, one argument per line, replaced whole so a boot cannot read half of it.
     * Nothing left removes it: the file is absent normally, and safe mode on iPhone reads none.
     */
    static void save(File file, String text) throws IOException {
        List<String> args = arguments(text);
        if (args.isEmpty()) {
            Files.deleteIfExists(file.toPath());
            return;
        }
        File parent = file.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs())
            throw new IOException("cannot create " + parent);
        File fresh = new File(file.getPath() + ".new");
        StringBuilder body = new StringBuilder();
        for (String arg : args) {
            body.append(arg).append('\n');
        }
        try {
            Files.write(fresh.toPath(), body.toString().getBytes(StandardCharsets.UTF_8));
            // Replacing rather than writing in place, so a boot reads the whole file or none of
            // it: an atomic rename as InstallJobs.java:142 does, and a replacing move where a
            // platform refuses to rename over a file that is already there.
            try {
                Files.move(fresh.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE);
            } catch (IOException atomic) {
                Files.move(fresh.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
        } catch (IOException e) {
            fresh.delete();
            throw new IOException("cannot write " + file.getName());
        }
    }
}
