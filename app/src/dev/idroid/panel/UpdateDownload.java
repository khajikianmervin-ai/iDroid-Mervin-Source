// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * A newer version of the app (UpdateCheck's release), downloaded here and not in the browser:
 * its APK, as GitHub lists it (UpdateAsset), to files/update/VERSION.apk.part, beside the ETag
 * of the file it is a start of (VERSION.etag), so that a download goes on from where it
 * stopped; whole and checked, files/update/VERSION.apk with VERSION.info beside it, which
 * UpdateActivity has Android install over this one. Run by DownloadService as the firmware's
 * is (FirmwareDownload), with a notification; `status` is what the notification and the
 * settings' row show. One connection: the file is some tens of MB.
 */
final class UpdateDownload {
    private static final String TAG = "iDroid";
    static final String CHANNEL = "update";
    /** A partial answer's Content-Range, which is for the range that was asked for. */
    private static final Pattern PARTIAL = Pattern.compile("bytes +([0-9]+)-([0-9]+)/([0-9]+|\\*)",
            Pattern.CASE_INSENSITIVE);
    private static final long MARGIN = 64L << 20;  // free storage kept beyond the file

    enum Phase { IDLE, CONNECTING, DOWNLOADING, WAITING, VERIFYING, READY, FAILED }

    /** What the notification and the settings show; written by the download's thread. */
    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile UpdateAsset asset;
        volatile long done, total;  // bytes
        volatile double speed;      // bytes a second, smoothed
        volatile int retryIn;       // seconds, while WAITING
        volatile String error;      // while FAILED
    }

    /** What start() found: the download began, one is under way, its file is here, or it cannot be. */
    static final int STARTED = 0, RUNNING = 1, READY = 2, UNAVAILABLE = 3;

    static final Status status = new Status();

    private final Context context;
    private volatile boolean stopped;
    private volatile HttpURLConnection connection;
    private int wholeButWrong;  // downloads that ended whole and were not the file

    UpdateDownload(Context c) {
        context = c.getApplicationContext();
    }

    static File dir(Context c) {
        return new File(Kernel.home(c), "update");
    }

    /** Where the APK goes, whole and checked. */
    static File file(Context c, String version) {
        return new File(dir(c), version + ".apk");
    }

    private static File part(Context c, String version) {
        return new File(dir(c), version + ".apk.part");
    }

    private static File etagFile(Context c, String version) {
        return new File(dir(c), version + ".etag");
    }

    private static File info(Context c, String version) {
        return new File(dir(c), version + ".info");
    }

    /** The APK of that version as it was downloaded and checked, with what GitHub said of it; null where there is none. */
    static UpdateAsset ready(Context c, String version) {
        if (!file(c, version).isFile()) return null;
        try {
            return UpdateAsset.load(info(c, version), version);
        } catch (IOException e) {
            Log.w(TAG, "update: cannot read " + info(c, version), e);
            return null;
        }
    }

    /**
     * Downloads it, in DownloadService. READY: its APK is here already, to be installed.
     * RUNNING: a download is under way, this one's or another's. UNAVAILABLE: the service has
     * the firmware's download or install now, or there is no file to ask for.
     */
    static int start(Context c, UpdateAsset a) {
        UpdateAsset here = ready(c, a.version);
        if (here != null) {
            adopt(here);
            return READY;
        }
        if (underWay(status.phase)) return RUNNING;
        if (!a.downloadable() || DownloadService.busy()) return UNAVAILABLE;
        status.asset = a;
        status.error = null;
        status.done = 0;
        status.total = a.size;
        status.phase = Phase.CONNECTING;  // from here the service has it
        try {
            DownloadService.startUpdate(c);
        } catch (RuntimeException e) {  // not let start: nothing is under way
            Log.w(TAG, "update: the download cannot start", e);
            status.error = String.valueOf(e);
            status.phase = Phase.FAILED;
            return UNAVAILABLE;
        }
        return STARTED;
    }

    private static boolean underWay(Phase p) {
        return p == Phase.CONNECTING || p == Phase.DOWNLOADING || p == Phase.WAITING || p == Phase.VERIFYING;
    }

    /** A file found downloaded: what `status` says of it, as a download that just ended would. */
    private static void adopt(UpdateAsset a) {
        status.asset = a;
        status.error = null;
        status.speed = 0;
        status.done = status.total = a.size;
        status.phase = Phase.READY;
    }

    /** A new look for a version: what the last download said of itself is not shown any more. */
    static void forget() {
        if (status.phase == Phase.FAILED) status.phase = Phase.IDLE;
    }

    /** The download's file is not wanted: what there is of it goes, and what said of it. Not while it is under way. */
    static void discard(Context c) {
        if (status.asset == null || underWay(status.phase)) return;
        String version = status.asset.version;
        part(c, version).delete();
        etagFile(c, version).delete();
        file(c, version).delete();
        info(c, version).delete();
        status.phase = Phase.IDLE;
        c.getSystemService(NotificationManager.class).cancel(DownloadService.UPDATE_NOTIFICATION);
    }

    /** The user wants no pre-release builds (the settings' switch off): one of them on its way is stopped, one that waits here goes. */
    static void discardBeta(Context c) {
        if (status.asset == null || !status.asset.beta) return;
        if (underWay(status.phase)) DownloadService.pause(c);
        else discard(c);
    }

    /** The service could not take it after all (the firmware's work came first): said as failed, so that it can be asked for again. */
    static void refuse(Context c) {
        status.error = c.getString(R.string.update_unavailable);
        status.phase = Phase.FAILED;
    }

    /**
     * At a start of the app. What a download left of versions that are not newer than this
     * one goes (the one just installed among them); a newer one's APK is still to be
     * installed, so its notification is posted again, and no more (present).
     *
     * @return the update that waits to be installed, or null where there is none
     */
    static UpdateAsset sweep(Context c) {
        UpdateAsset found = null;
        File[] left = dir(c).listFiles();
        String current = UpdateCheck.currentVersion(c);
        if (left != null) for (File f : left) {
            String name = f.getName();
            int dot = name.lastIndexOf('.');
            String version = dot > 0 ? name.substring(0, dot) : "";
            boolean newer = UpdateAsset.nameable(version) && UpdateCheck.compareBuild(version, current) > 0;
            UpdateAsset a = newer && name.endsWith(".apk") ? ready(c, version) : null;
            if (a != null) found = a;
            else if (!newer) f.delete();
        }
        NotificationManager nm = c.getSystemService(NotificationManager.class);
        if (found == null) {
            nm.cancel(DownloadService.UPDATE_NOTIFICATION);
            return null;
        }
        adopt(found);
        Log.i(TAG, "update: iDroid " + found.version + " is downloaded still");
        announce(c);
        return found;
    }

    /** Ends the download where it is, and what it had goes (from any thread): run() returns with IDLE. */
    void stop() {
        stopped = true;
        HttpURLConnection c = connection;
        if (c != null) c.disconnect();
    }

    private static final class Stopped extends IOException { }

    /** A download that trying again would not mend. */
    private static final class Failed extends IOException {
        final boolean noSpace;

        Failed(String why, boolean noSpace) {
            super(why);
            this.noSpace = noSpace;
        }
    }

    /** Downloads what is missing; returns when the file is here, was cancelled, or failed for good. */
    void run() {
        UpdateAsset a = status.asset;
        File part = part(context, a.version), whole = file(context, a.version), etag = etagFile(context, a.version);
        wholeButWrong = 0;
        int wait = 2;
        while (true) {
            status.phase = Phase.CONNECTING;
            status.speed = 0;
            try {
                dir(context).mkdirs();
                // More than the file's size is not a start of it.
                if (status.total > 0 && part.length() > status.total) drop(part, etag);
                status.done = part.length();
                if (!(status.total > 0 && status.done == status.total)) {
                    long free = Setup.freeStorage(context);
                    if (free < (status.total > 0 ? status.total - status.done : 0) + MARGIN)
                        throw new Failed(context.getString(R.string.firmware_no_space), true);
                    fetch(a.url, part, etag);
                }
                status.phase = Phase.VERIFYING;
                if (!isTheFile(a, part)) {
                    // Whole, and not what GitHub lists: once more, for bytes that came wrong.
                    drop(part, etag);
                    if (++wholeButWrong > 1) throw new Failed(context.getString(R.string.update_corrupt), false);
                    throw new IOException("the download is not the file GitHub lists; downloading it again");
                }
                whole.delete();
                a.store(info(context, a.version));
                if (!part.renameTo(whole)) throw new Failed("cannot rename " + part, false);
                etag.delete();
                Log.i(TAG, "update: iDroid " + a.version + " downloaded");
                adopt(a);
                return;
            } catch (Stopped e) {
                drop(part, etag);
                status.done = 0;
                status.phase = Phase.IDLE;
                return;
            } catch (Failed e) {
                Log.e(TAG, "update download failed", e);
                status.error = e.getMessage();
                status.phase = Phase.FAILED;
                return;
            } catch (IOException e) {
                if (stopped) {
                    drop(part, etag);
                    status.done = 0;
                    status.phase = Phase.IDLE;
                    return;
                }
                if (isNoSpace(e)) {
                    Log.e(TAG, "update download failed", e);
                    status.error = e.getMessage();
                    status.phase = Phase.FAILED;
                    return;
                }
                // The network, most likely: again, after a while that grows to half a minute.
                Log.w(TAG, "update download: " + e + "; again in " + wait + " s");
                status.speed = 0;
                status.phase = Phase.WAITING;
                for (int s = wait; s > 0 && !stopped; s--) {
                    status.retryIn = s;
                    try {
                        Thread.sleep(1000);
                    } catch (InterruptedException x) {
                        stop();
                    }
                }
                if (stopped) {
                    drop(part, etag);
                    status.done = 0;
                    status.phase = Phase.IDLE;
                    return;
                }
                wait = Math.min(wait * 2, 30);
            } catch (RuntimeException e) {
                Log.e(TAG, "update download failed", e);
                status.error = String.valueOf(e);
                status.phase = Phase.FAILED;
                return;
            }
        }
    }

    /** Whether what is on the storage is the file: of the size GitHub lists, and of its digest where it gives one. */
    private boolean isTheFile(UpdateAsset a, File part) throws IOException {
        return !(status.total > 0 && part.length() != status.total)
                && (a.sha256 == null || a.sha256.equals(UpdateAsset.sha256(part)));
    }

    private static void drop(File part, File etag) {
        part.delete();
        etag.delete();
    }

    /**
     * The rest of the file to `part`, from where its ETag says what is there is a start of it,
     * and where the server's answer says it goes (UpdateAsset.answer). Returns with the file
     * whole, or throws what ended it.
     */
    private void fetch(String url, File part, File etag) throws IOException {
        long have = part.length();
        String tag = have > 0 && etag.isFile() ? new String(readAll(etag), StandardCharsets.US_ASCII) : null;
        if (have > 0 && (tag == null || tag.isEmpty())) {  // bytes with nothing to say of what they are
            drop(part, etag);
            have = 0;
            tag = null;
        }
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        connection = c;
        c.setConnectTimeout(20_000);
        c.setReadTimeout(30_000);
        c.setRequestProperty("User-Agent", "iDroid/" + UpdateCheck.currentVersion(context));  // github.com answers 403 to a request without one
        c.setRequestProperty("Accept-Encoding", "identity");
        if (have > 0) {
            // Bounded where the size is known (FirmwareRange.requestHeader's reason); the rest otherwise.
            c.setRequestProperty("Range", status.total > 0 ? FirmwareRange.requestHeader(have, status.total - 1)
                    : "bytes=" + have + '-');
            c.setRequestProperty("If-Range", tag);
        }
        if (stopped) {
            connection = null;
            c.disconnect();
            throw new Stopped();
        }
        int code;
        try {
            code = c.getResponseCode();
        } catch (IOException e) {
            connection = null;
            c.disconnect();
            throw e;
        }
        if (code == 404 || code == 410) {
            connection = null;
            c.disconnect();
            throw new Failed(context.getString(R.string.update_gone, code), false);
        }
        int answer = UpdateAsset.answer(code, have, status.total);
        if (answer == UpdateAsset.REFUSED) {
            connection = null;
            c.disconnect();
            throw new IOException("HTTP " + code);
        }
        if (answer == UpdateAsset.COMPLETE) {
            connection = null;
            c.disconnect();
            return;
        }
        long said = answer == UpdateAsset.APPEND ? sizeOf(c, have) : c.getContentLengthLong();
        if (!UpdateAsset.sameSize(status.total, said)) {
            connection = null;
            c.disconnect();
            throw new Failed(context.getString(R.string.update_changed), false);
        }
        if (answer == UpdateAsset.RESTART) {
            drop(part, etag);
            have = 0;
        }
        if (status.total <= 0) status.total = said;
        status.phase = Phase.DOWNLOADING;
        status.done = have;
        try (InputStream in = c.getInputStream();
             FileOutputStream out = new FileOutputStream(part, answer == UpdateAsset.APPEND)) {
            // Before the bytes: what is had from here on is of the file this ETag names.
            writeEtag(etag, c.getHeaderField("ETag"));
            byte[] buf = new byte[64 << 10];
            long sampleAt = System.nanoTime(), sampleDone = have;
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                out.write(buf, 0, n);
                have += n;
                status.done = have;
                if (status.total > 0 && have > status.total) {
                    drop(part, etag);
                    throw new Failed(context.getString(R.string.update_changed), false);
                }
                long now = System.nanoTime();
                if (now - sampleAt >= 1_000_000_000L) {
                    double rate = (have - sampleDone) * 1e9 / (now - sampleAt);
                    status.speed = status.speed == 0 ? rate : 0.8 * status.speed + 0.2 * rate;
                    sampleAt = now;
                    sampleDone = have;
                }
            }
            if (status.total <= 0) status.total = have;  // the server said nothing of the size: this is all there was
            if (have != status.total) throw new IOException("the connection ended early");
        } finally {
            connection = null;
            c.disconnect();
        }
    }

    /** The file's size as a partial answer says it, where its range is the one that was asked for: the rest from `from`. */
    private static long sizeOf(HttpURLConnection c, long from) throws IOException {
        String header = FirmwareRange.singleContentRange(c.getHeaderFields());
        Matcher range = PARTIAL.matcher(header == null ? "" : header.trim());
        if (!range.matches()) throw new IOException("invalid Content-Range");
        try {
            if (Long.parseLong(range.group(1)) != from || Long.parseLong(range.group(2)) < from)
                throw new IOException("unexpected Content-Range");
            return "*".equals(range.group(3)) ? -1 : Long.parseLong(range.group(3));
        } catch (NumberFormatException e) {
            throw new IOException("invalid Content-Range", e);
        }
    }

    private static void writeEtag(File etag, String tag) throws IOException {
        if (tag == null || tag.isEmpty()) {  // none given: a later start cannot trust what is had
            etag.delete();
            return;
        }
        try (FileOutputStream out = new FileOutputStream(etag)) {
            out.write(tag.getBytes(StandardCharsets.US_ASCII));
            out.getFD().sync();
        }
    }

    private static boolean isNoSpace(IOException e) {
        String m = String.valueOf(e.getMessage());
        return m.contains("ENOSPC") || m.contains("No space left");
    }

    private static byte[] readAll(File f) throws IOException {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[1024];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    // ---- what is shown ----

    /** How much there is of the file, how fast it comes, and what is left of it. */
    static String progress(Context c) {
        if (status.phase == Phase.CONNECTING) return c.getString(R.string.update_connecting);
        if (status.phase == Phase.WAITING) return c.getString(R.string.firmware_waiting, status.retryIn);
        if (status.phase == Phase.VERIFYING) return c.getString(R.string.firmware_verifying);
        String text = status.total > 0
                ? c.getString(R.string.firmware_progress, Setup.bytes(status.done), Setup.bytes(status.total))
                : Setup.bytes(status.done);
        if (status.phase == Phase.DOWNLOADING && status.speed > 0 && status.total > status.done)
            text += " · " + c.getString(R.string.firmware_speed, Setup.bytes((long) status.speed),
                    Setup.duration(c, (long) ((status.total - status.done) / status.speed)));
        return text;
    }

    static int permille() {
        return status.total > 0 ? (int) (status.done * 1000 / status.total) : 0;
    }

    /** The settings' row while a download is under way, its file waits to be installed, or it failed: the text; null otherwise. */
    static String row(Context c) {
        UpdateAsset a = status.asset;
        switch (status.phase) {
            case READY:
                return c.getString(R.string.update_row_ready, a.version);
            case FAILED:
                return c.getString(R.string.update_not_downloaded, a.version, status.error);
            case IDLE:
                return null;
            default:
                return status.total > 0 && status.phase == Phase.DOWNLOADING
                        ? c.getString(R.string.update_row_progress, a.version, (int) (status.done * 100 / status.total))
                        : progress(c);
        }
    }

    /**
     * The download ended while the app is in front, or its file was found still here at a
     * start: the user is told by the notification, a failure's being its text, which opens
     * the settings' row. A file to install that just came is also shown (UpdateActivity) where
     * the app is in front: the user asked for it. One found at a start is not: they came for
     * what runs, and said "later" to it or none; the notification and the row are where it waits.
     */
    static void present(Context c) {
        announce(c);
        UpdateAsset a = status.asset;
        if (!IdroidApp.inFront() || a == null) return;
        if (status.phase == Phase.READY) UpdateActivity.open(c, a);
        else if (status.phase == Phase.FAILED)
            android.widget.Toast.makeText(c, c.getString(R.string.update_not_downloaded, a.version, status.error),
                    android.widget.Toast.LENGTH_LONG).show();
    }

    /** The notification of what came of the download: a file to install (which opens UpdateActivity), or why there is none. */
    private static void announce(Context c) {
        NotificationManager nm = c.getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, c.getString(R.string.update_channel),
                NotificationManager.IMPORTANCE_LOW));
        UpdateAsset a = status.asset;
        if (status.phase == Phase.READY) {
            nm.notify(DownloadService.UPDATE_NOTIFICATION, notice(c,
                    c.getString(R.string.update_downloaded, a.version), c.getString(R.string.update_downloaded_detail),
                    PendingIntent.getActivity(c, 0, new Intent(c, UpdateActivity.class).putExtra(UpdateActivity.VERSION, a.version)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), PendingIntent.FLAG_IMMUTABLE)));
        } else if (status.phase == Phase.FAILED) {
            nm.notify(DownloadService.UPDATE_NOTIFICATION, notice(c,
                    c.getString(R.string.update_not_downloaded, a.version, status.error), "",
                    PendingIntent.getActivity(c, 1, new Intent(c, SettingsActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                            PendingIntent.FLAG_IMMUTABLE)));
        }
    }

    private static Notification notice(Context c, String title, String detail, PendingIntent open) {
        return new Notification.Builder(c, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(title)
                .setContentText(detail)
                .setContentIntent(open)
                .setAutoCancel(true)
                .build();
    }
}
