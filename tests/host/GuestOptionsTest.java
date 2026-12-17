// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;

/**
 * The options the field types and the file it writes, as Kernel.lines reads them back: the lines
 * survive the round trip, blanks and padding do not, and clearing the field removes the file so
 * the boot returns to its own defaults.
 */
public final class GuestOptionsTest {
    private static void check(boolean pass, String what) {
        if (!pass) throw new AssertionError(what);
    }

    private static void checkText(List<String> args, String expected, String what) {
        String text = GuestOptions.text(args);
        check(expected.equals(text), what + ": " + text);
    }

    public static void main(String[] args) throws Exception {
        // The field's own lines: padding, blank lines and Windows' newlines dropped as Kernel drops them.
        check(GuestOptions.arguments("--log load,missing\n  --scratch /sd/logs  \n\n--only Safari\n").size() == 3,
                "three arguments");
        check("--scratch /sd/logs".equals(GuestOptions.arguments("  --scratch /sd/logs  ").get(0)),
                "a padded argument is trimmed");
        check(GuestOptions.arguments("--log vm\r\n--sileo\r\n").size() == 2, "a carriage return is dropped");
        check(GuestOptions.arguments("   \n\n").isEmpty(), "blanks only");
        check(GuestOptions.arguments(null).isEmpty(), "nothing typed");

        // Only the lines starting with a dash are options, and a file holding none of them is not
        // the guest's own defaults, since its lines still reach ikernel.
        check(GuestOptions.options(GuestOptions.arguments("--log trap\nmissing\n--only Safari\n")) == 2,
                "the options among the arguments");
        check(GuestOptions.options(GuestOptions.arguments("trap,missing\n")) == 0,
                "a file whose lines are none of them options");
        check(GuestOptions.options(null) == 0, "no file");

        checkText(GuestOptions.arguments("--log trap\n--sileo\n"), "--log trap\n--sileo", "a round trip");
        checkText(GuestOptions.arguments(""), "", "nothing typed");
        checkText(null, "", "no arguments");

        // Every line of the reference is one argument as kernel/main.cpp's option loop reads it,
        // so copying a line cannot give ikernel an argument it rejects through usage(): a flag and
        // its value on separate lines, a value always following the flag that takes it, and the
        // options that take no value never given one.
        String[] lines = GuestOptions.OPTIONS.split("\n");
        for (int i = 0; i < lines.length; i++) {
            String line = lines[i];
            check(line.indexOf(' ') < 0, "one argument per line: " + line);
            if (!line.startsWith("-")) {
                check(i > 0 && GuestOptions.takesValue(lines[i - 1]),
                        "a value follows the option that takes it: " + line);
                continue;
            }
            if (GuestOptions.takesValue(line))
                check(i + 1 < lines.length && !lines[i + 1].startsWith("-"),
                        "an option that takes a value has one after it: " + line);
        }
        check(!GuestOptions.takesValue("--no-qos-nice"), "an option read alone takes no value");
        check(GuestOptions.takesValue("--log"), "an option with a value");

        File dir = Files.createTempDirectory("ikernel-args").toFile();
        File file = new File(dir, "ikernel.args");
        try {
            GuestOptions.save(file, "--log trap,missing\n--probe-after 2000\n");
            String body = new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
            check("--log trap,missing\n--probe-after 2000\n".equals(body), "one argument per line");
            check(GuestOptions.arguments(body).size() == 2, "read back as arguments");

            // Replaced whole, so a boot cannot read half of what was typed.
            GuestOptions.save(file, "  --sileo  \n");
            check("--sileo\n".equals(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8)),
                    "the file is replaced whole");

            GuestOptions.save(file, "   \n");
            check(!file.exists(), "clearing removes the file");
            GuestOptions.save(new File(dir, "missing/ikernel.args"), "");
            check(!new File(dir, "missing").exists(), "nothing to remove");

            File nested = new File(dir, "mac/ikernel.args");
            GuestOptions.save(nested, "--log frames\n");
            check("--log frames\n".equals(new String(Files.readAllBytes(nested.toPath()), StandardCharsets.UTF_8)),
                    "the directory is created");
            Files.delete(nested.toPath());
        } finally {
            Files.deleteIfExists(new File(dir, "mac").toPath());
            Files.deleteIfExists(file.toPath());
            Files.deleteIfExists(dir.toPath());
        }
        System.out.println("GuestOptionsTest passed");
    }
}