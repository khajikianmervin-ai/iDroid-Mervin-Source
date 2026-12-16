// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Locale;
import java.util.Properties;

/**
 * The APK of a release as GitHub lists it, and what the server's answers to its download mean.
 * No Android here, so tests/android/UpdateAssetTest.java runs it on a JVM.
 */
final class UpdateAsset {
    /** What a response to a request for the rest of the file means (answer). */
    static final int APPEND = 0, RESTART = 1, COMPLETE = 2, REFUSED = 3;

    final String version, url, page;
    final long size;      // bytes; 0 when GitHub does not say
    final String sha256;  // the file's SHA-256, lower-case hex; null when GitHub does not say
    final boolean beta;   // of a pre-release ("0.9-86-gabc1234"), not of a release

    UpdateAsset(String version, String url, String page, long size, String sha256, boolean beta) {
        this.version = version;
        this.url = url;
        this.page = page;
        this.size = size;
        this.sha256 = sha256;
        this.beta = beta;
    }

    /** A version that can name its file: not empty, and letters, digits, dots and dashes only. */
    static boolean nameable(String version) {
        if (version.isEmpty()) return false;
        for (int i = 0; i < version.length(); i++) {
            char c = version.charAt(i);
            boolean ok = c >= '0' && c <= '9' || c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c == '.' || c == '-';
            if (!ok) return false;
        }
        return true;
    }

    /** Whether it can be asked for: a version that names its file, and a web address of an .apk. */
    boolean downloadable() {
        if (!nameable(version) || size < 0) return false;
        String s = url.toLowerCase(Locale.ROOT);
        if (!s.startsWith("https://") && !s.startsWith("http://")) return false;
        int end = s.indexOf('?');
        if (end < 0) end = s.indexOf('#');
        String path = end < 0 ? s : s.substring(0, end);
        return path.endsWith(".apk");
    }

    /**
     * The digest GitHub gives an asset, "sha256:<64 hex digits>", as that hex. Null when it is
     * none: GitHub omits the digest of assets uploaded before it kept them, and its value is
     * then the word "null".
     */
    static String digest(String digest) {
        final String prefix = "sha256:";
        if (digest == null || !digest.startsWith(prefix)) return null;
        String hex = digest.substring(prefix.length());
        if (hex.length() != 64) return null;
        for (int i = 0; i < hex.length(); i++) {
            char c = hex.charAt(i);
            boolean ok = c >= '0' && c <= '9' || c >= 'a' && c <= 'f' || c >= 'A' && c <= 'F';
            if (!ok) return null;
        }
        return hex.toLowerCase(Locale.ROOT);
    }

    /**
     * What a response means to a download that has `have` of the file and asked for the rest
     * from there. APPEND: what it carries goes on from what is there (206). RESTART: it is the
     * whole file, so what is there is not the start of it (200: the server gave no range, or
     * the file on the server is another one than the ETag named). COMPLETE: there was nothing
     * left to ask for (416 with as much as the file has); RESTART too where more is there than
     * the file has, so it is not the start of it. REFUSED: every other answer, a 416 with less
     * than the file has among them, which no server gives a range that it has.
     */
    static int answer(int code, long have, long size) {
        if (code == 206) return APPEND;
        if (code == 200) return RESTART;
        if (code == 416 && size > 0 && have >= size) return have == size ? COMPLETE : RESTART;
        return REFUSED;
    }

    /** Whether a size the server gives is the one GitHub lists; either not saying one agrees. */
    static boolean sameSize(long listed, long said) {
        return listed <= 0 || said <= 0 || listed == said;
    }

    /** The file's SHA-256, lower-case hex. */
    static String sha256(File f) throws IOException {
        final MessageDigest d;
        try {
            d = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException("no SHA-256", e);
        }
        byte[] buf = new byte[1 << 16];
        try (InputStream in = new FileInputStream(f)) {
            for (int n; (n = in.read(buf)) > 0; ) d.update(buf, 0, n);
        }
        StringBuilder out = new StringBuilder(64);
        for (byte b : d.digest()) out.append(Character.forDigit((b >> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
        return out.toString();
    }

    /** Itself in a file of its own, whole or not at all (written beside, then renamed). */
    void store(File f) throws IOException {
        Properties p = new Properties();
        p.setProperty("version", version);
        p.setProperty("url", url);
        p.setProperty("page", page);
        p.setProperty("size", String.valueOf(size));
        p.setProperty("sha256", sha256 == null ? "" : sha256);
        p.setProperty("beta", String.valueOf(beta));
        File next = new File(f.getPath() + ".new");
        try (FileOutputStream out = new FileOutputStream(next)) {
            p.store(out, null);
            out.getFD().sync();
        }
        if (!next.renameTo(f)) {
            next.delete();
            throw new IOException("cannot rename " + next);
        }
    }

    /**
     * What store wrote, for the release `version` names; null when the file is not that
     * release's or says what cannot be asked for (a process that ended after the download
     * left the APK and this beside it).
     */
    static UpdateAsset load(File f, String version) throws IOException {
        if (!nameable(version) || !f.isFile()) return null;
        Properties p = new Properties();
        try (InputStream in = new FileInputStream(f)) {
            p.load(in);
        }
        if (!version.equals(p.getProperty("version"))) return null;
        String size = p.getProperty("size", "");
        if (!size.matches("[0-9]{1,18}")) return null;
        // Stored as the hex it was checked to be (digest), which is what digest reads back.
        String hex = p.getProperty("sha256", "");
        UpdateAsset a = new UpdateAsset(version, p.getProperty("url", ""), p.getProperty("page", ""),
                Long.parseLong(size), hex.isEmpty() ? null : digest("sha256:" + hex),
                Boolean.parseBoolean(p.getProperty("beta", "false")));
        return a.downloadable() ? a : null;
    }
}
