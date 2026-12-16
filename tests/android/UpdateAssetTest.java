// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

public class UpdateAssetTest {
    public static void main(String[] args) throws IOException {
        // The digest: GitHub's, in either case; nothing of the rest.
        String hex = "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef";
        if (!UpdateAsset.digest("sha256:" + hex).equals(hex.toLowerCase(java.util.Locale.ROOT))) throw new AssertionError();
        for (String none : new String[] {null, "null", "", "sha256:", "sha256:abc", "md5:" + hex,
                "sha256:" + hex + "0", "sha256:" + hex.substring(0, 63) + "g"})
            if (UpdateAsset.digest(none) != null) throw new AssertionError(none);

        // What can be asked for: an .apk on the web, under a version that names its file.
        String apk = "https://github.com/tiann/iDroid/releases/download/v0.9/iDroid-v0.9.apk";
        if (!new UpdateAsset("0.9", apk, "page", 1, null, false).downloadable()) throw new AssertionError();
        if (!new UpdateAsset("0.9-86-gb8ea481", apk + "?download=1", "page", 1, null, false).downloadable()) throw new AssertionError();
        for (UpdateAsset no : new UpdateAsset[] {
                new UpdateAsset("0.9", "https://github.com/tiann/iDroid/releases/tag/v0.9", "page", 1, null, false),
                new UpdateAsset("0.9", "file:///data/iDroid.apk", "page", 1, null, false),
                new UpdateAsset("../0.9", apk, "page", 1, null, false),
                new UpdateAsset("0/9", apk, "page", 1, null, false),
                new UpdateAsset("", apk, "page", 1, null, false),
                new UpdateAsset("0.9", apk, "page", -1, null, false)})
            if (no.downloadable()) throw new AssertionError(no.version + " " + no.url);

        // What the server's answers mean.
        if (UpdateAsset.answer(206, 100, 1000) != UpdateAsset.APPEND) throw new AssertionError();
        if (UpdateAsset.answer(200, 100, 1000) != UpdateAsset.RESTART) throw new AssertionError();
        if (UpdateAsset.answer(200, 0, 1000) != UpdateAsset.RESTART) throw new AssertionError();
        if (UpdateAsset.answer(416, 1000, 1000) != UpdateAsset.COMPLETE) throw new AssertionError();
        if (UpdateAsset.answer(416, 1001, 1000) != UpdateAsset.RESTART) throw new AssertionError();
        if (UpdateAsset.answer(416, 100, 1000) != UpdateAsset.REFUSED) throw new AssertionError();
        if (UpdateAsset.answer(416, 1000, 0) != UpdateAsset.REFUSED) throw new AssertionError();
        for (int code : new int[] {404, 410, 500, 501, 503, 302, 204})
            if (UpdateAsset.answer(code, 100, 1000) != UpdateAsset.REFUSED) throw new AssertionError(code);

        // The sizes agree, or one of them does not say.
        if (!UpdateAsset.sameSize(1000, 1000) || !UpdateAsset.sameSize(0, 1000) || !UpdateAsset.sameSize(1000, -1))
            throw new AssertionError();
        if (UpdateAsset.sameSize(1000, 999)) throw new AssertionError();

        File dir = Files.createTempDirectory("idroid-update-asset").toFile();
        try {
            // The file's SHA-256: of "abc" what is known.
            File f = new File(dir, "abc");
            Files.write(f.toPath(), "abc".getBytes(StandardCharsets.US_ASCII));
            String known = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
            if (!UpdateAsset.sha256(f).equals(known)) throw new AssertionError(UpdateAsset.sha256(f));

            // Stored and loaded: the same; not as another release's, nor with a name that is not one.
            UpdateAsset a = new UpdateAsset("0.9-86-gb8ea481", apk, "https://github.com/tiann/iDroid/releases", 26843545L, known, true);
            File info = new File(dir, "0.9-86-gb8ea481.info");
            a.store(info);
            UpdateAsset b = UpdateAsset.load(info, "0.9-86-gb8ea481");
            if (b == null || !b.url.equals(a.url) || !b.page.equals(a.page) || b.size != a.size || !known.equals(b.sha256)
                    || !b.beta)
                throw new AssertionError();
            if (UpdateAsset.load(info, "0.9-87-g0000000") != null) throw new AssertionError();
            if (UpdateAsset.load(new File(dir, "0.9.info"), "0.9") != null) throw new AssertionError();
            if (UpdateAsset.load(info, "../0.9-86-gb8ea481") != null) throw new AssertionError();

            // Without a digest and a size, as an older asset is listed; and not of a pre-release.
            new UpdateAsset("0.9", apk, "page", 0, null, false).store(new File(dir, "0.9.info"));
            UpdateAsset c = UpdateAsset.load(new File(dir, "0.9.info"), "0.9");
            if (c == null || c.sha256 != null || c.size != 0 || c.beta) throw new AssertionError();
            if (new File(dir, "0.9.info.new").exists()) throw new AssertionError();
        } finally {
            for (File f : dir.listFiles()) f.delete();
            dir.delete();
        }
        System.out.println("UpdateAsset OK");
    }
}
