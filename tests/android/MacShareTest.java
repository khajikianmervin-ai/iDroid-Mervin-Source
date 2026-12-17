// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** The path of a folder chosen in Android's file picker. */
public final class MacShareTest {
    private static void check(String want, String authority, String id) {
        String got = SharePath.of(authority, id, "/storage/emulated/0");
        if (!java.util.Objects.equals(want, got)) throw new AssertionError(id + ": " + got + ", not " + want);
    }

    public static void main(String[] args) {
        String storage = "com.android.externalstorage.documents";
        check("/storage/emulated/0/Download", storage, "primary:Download");
        check("/storage/emulated/0/A b/c:d", storage, "primary:A b/c:d");
        check("/storage/emulated/0", storage, "primary:");
        check("/storage/emulated/0/Documents/x", storage, "home:x");
        check("/storage/1234-ABCD/Music", storage, "1234-ABCD:Music");
        check(null, storage, "Download");
        check(null, "com.google.android.apps.docs.storage", "acc=1;doc=2");
        check(null, "com.android.providers.downloads.documents", "downloads");
        System.out.println("MacShareTest: ok");
    }
}
