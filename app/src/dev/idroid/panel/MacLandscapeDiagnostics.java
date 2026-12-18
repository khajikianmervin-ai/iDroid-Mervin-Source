// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

import rikka.shizuku.Shizuku;

/** Diagnostics and the explicit user-initiated Shizuku authorization flow for cover rotation. */
final class MacLandscapeDiagnostics {
    static final String FILE_NAME = "mac-landscape-shizuku.txt";
    static final int PERMISSION_REQUEST_CODE = 0x4d52;
    private static final String TAG = "iDroid";
    private static final int MAX_BYTES = 512 * 1024;
    private static final Object FILE_LOCK = new Object();
    private static final String STATUS_PREFS = "mac-landscape-shizuku-status";
    private static final String KEY_REQUEST = "request";
    private static final String KEY_CALLBACK = "callback";
    private static final String KEY_USER_SERVICE = "user_service";
    private static final String KEY_WM_COMMAND = "wm_command";
    private static final String KEY_READBACK = "readback";
    private static final String KEY_LANDSCAPE_VERIFIED = "landscape_verified";
    private static final AtomicBoolean REQUEST_PENDING = new AtomicBoolean();
    private static final AtomicBoolean LISTENER_REGISTERED = new AtomicBoolean();
    private static volatile Context appContext;

    private static final Shizuku.OnRequestPermissionResultListener permissionResult = (requestCode, result) -> {
        if (requestCode != PERMISSION_REQUEST_CODE) return;
        REQUEST_PENDING.set(false);
        Context context = appContext;
        String raw = safePermissionRaw();
        record(context, "permission result callback result=" + result
                + " (" + permissionName(result) + "); checkSelfPermission() raw=" + raw);
        recordPermissionCallback(context, PERMISSION_REQUEST_CODE, result);
    };

    private MacLandscapeDiagnostics() {}

    static String permissionStatus(Context context) {
        boolean binder = false;
        String uid = "unavailable";
        String version = "unavailable";
        String raw = "unavailable (Shizuku binder not connected)";
        try {
            binder = Shizuku.pingBinder();
            if (binder) {
                uid = Integer.toString(Shizuku.getUid());
                version = Integer.toString(Shizuku.getVersion());
                raw = safePermissionRaw();
            }
        } catch (Throwable t) {
            raw = "threw " + t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage());
        }
        return "Shizuku binder=" + binder + "; UID=" + uid + "; serverVersion=" + version
                + "; checkSelfPermission() raw=" + raw;
    }

    /** A live API snapshot plus separately persisted dispatch, callback, bind, command and readback results. */
    static String statusPanel(Context context) {
        android.content.SharedPreferences state = context.getApplicationContext()
                .getSharedPreferences(STATUS_PREFS, Context.MODE_PRIVATE);
        String request = state.getString(KEY_REQUEST, context.getString(R.string.mac_desktop_shizuku_request_not_sent));
        String callback = state.getString(KEY_CALLBACK, context.getString(R.string.mac_desktop_shizuku_callback_not_received));
        String service = state.getString(KEY_USER_SERVICE, context.getString(R.string.mac_desktop_shizuku_userservice_idle));
        String command = state.getString(KEY_WM_COMMAND, context.getString(R.string.mac_desktop_shizuku_wm_not_run));
        String readback = state.getString(KEY_READBACK, context.getString(R.string.mac_desktop_shizuku_readback_not_verified));
        boolean verified = state.getBoolean(KEY_LANDSCAPE_VERIFIED, false);
        String effect = context.getString(verified
                ? R.string.mac_desktop_shizuku_landscape_verified
                : R.string.mac_desktop_shizuku_landscape_unverified);
        return context.getString(R.string.mac_desktop_shizuku_state_panel,
                binderStatus(), safePermissionRaw(), request, callback, service,
                compact(command, 500), compact(readback, 500), effect);
    }

    private static String binderStatus() {
        try {
            boolean connected = Shizuku.pingBinder();
            if (!connected) return "disconnected";
            String uid;
            String version;
            try { uid = Integer.toString(Shizuku.getUid()); }
            catch (Throwable t) { uid = "unavailable (" + describe(t) + ")"; }
            try { version = Integer.toString(Shizuku.getVersion()); }
            catch (Throwable t) { version = "unavailable (" + describe(t) + ")"; }
            return "connected; UID=" + uid + "; serverVersion=" + version;
        } catch (Throwable t) {
            return "check failed: " + describe(t);
        }
    }

    static void beginEnforcerSession(Context context) {
        if (context == null) return;
        Context localized = localizedContext(context);
        REQUEST_PENDING.set(false);
        android.content.SharedPreferences state = statusPrefs(context);
        state.edit()
                .putString(KEY_REQUEST, localized.getString(R.string.mac_desktop_shizuku_request_not_sent))
                .putString(KEY_CALLBACK, localized.getString(R.string.mac_desktop_shizuku_callback_not_received))
                .putString(KEY_USER_SERVICE, localized.getString(R.string.mac_desktop_shizuku_userservice_idle))
                .putString(KEY_WM_COMMAND, localized.getString(R.string.mac_desktop_shizuku_wm_not_run))
                .putString(KEY_READBACK, localized.getString(R.string.mac_desktop_shizuku_readback_not_verified))
                .putBoolean(KEY_LANDSCAPE_VERIFIED, false)
                .apply();
    }

    static void updateRequestStatus(Context context, String status) {
        putStatus(context, KEY_REQUEST, status);
    }

    static void recordPermissionCallback(Context context, int requestCode, int result) {
        if (requestCode != PERMISSION_REQUEST_CODE) return;
        REQUEST_PENDING.set(false);
        String status = context == null
                ? "result=" + result + " (" + permissionName(result) + "); callback only"
                : localizedContext(context).getString(R.string.mac_desktop_shizuku_callback_value,
                        result, permissionName(result));
        putStatus(context, KEY_CALLBACK, status);
    }

    static void updateUserServiceStatus(Context context, int statusResource) {
        if (context == null) return;
        putStatus(context, KEY_USER_SERVICE, localizedContext(context).getString(statusResource));
    }

    static void recordWmCommand(Context context, String operation, int displayId,
                                String argv, boolean success, String result) {
        String status = "op=" + operation + "; display=" + displayId + "; argv=" + argv
                + "; commandOk=" + success + "; " + result;
        putStatus(context, KEY_WM_COMMAND, status);
    }

    static void recordPolicyReadback(Context context, String operation, int displayId,
                                     String expected, String actual, boolean commandSucceeded,
                                     boolean verifiedCover) {
        boolean landscapeVerified = MacLandscapeCommandPolicy.isVerifiedLandscapeReadback(
                displayId, verifiedCover, commandSucceeded, expected, actual);
        String status = "op=" + operation + "; display=" + displayId + "; commandOk="
                + commandSucceeded + "; expected=" + String.valueOf(expected)
                + "; readback=" + String.valueOf(actual) + "; matched=" + landscapeVerified;
        if (context == null) return;
        statusPrefs(context).edit()
                .putString(KEY_READBACK, status)
                .putBoolean(KEY_LANDSCAPE_VERIFIED, landscapeVerified)
                .apply();
        record(context, "cover rotation readback " + status);
    }

    private static android.content.SharedPreferences statusPrefs(Context context) {
        return context.getApplicationContext().getSharedPreferences(STATUS_PREFS, Context.MODE_PRIVATE);
    }

    private static Context localizedContext(Context context) {
        return AppLanguage.wrap(context.getApplicationContext());
    }

    private static void putStatus(Context context, String key, String status) {
        if (context == null) return;
        statusPrefs(context).edit().putString(key, status).apply();
    }

    private static String compact(String value, int max) {
        if (value == null) return "unavailable";
        String oneLine = value.replace('\n', ' ').replace('\r', ' ').trim();
        return oneLine.length() <= max ? oneLine : oneLine.substring(0, max - 1) + "…";
    }

    /** Called only by the visible settings button; background rotation never requests permission. */
    static void requestPermissionFromUser(Context context) {
        Context app = context == null ? null : context.getApplicationContext();
        appContext = app;
        ensurePermissionResultListener();
        record(app, "user tapped Request Shizuku authorization");
        updateRequestStatus(app, context.getString(R.string.mac_desktop_shizuku_request_dispatching));
        try {
            if (!Shizuku.pingBinder()) {
                boolean opened = HostPrivilege.requestShizukuOrOpenManager(app);
                record(app, "authorization request not sent: Shizuku binder unavailable; startupHelpOpened=" + opened);
                updateRequestStatus(app, context.getString(R.string.mac_desktop_shizuku_request_not_dispatched));
                return;
            }
            String uid;
            try {
                uid = Integer.toString(Shizuku.getUid());
            } catch (Throwable t) {
                uid = "unavailable (" + describe(t) + ")";
            }
            String raw = safePermissionRaw();
            record(app, "user authorization precheck shizukuUid=" + uid
                    + " checkSelfPermission() raw=" + raw
                    + "; API status is diagnostic only and will not suppress the user request");
            if (!REQUEST_PENDING.compareAndSet(false, true)) {
                record(app, "authorization request skipped: request already pending");
                updateRequestStatus(app, context.getString(R.string.mac_desktop_shizuku_request_already_pending));
                return;
            }
            record(app, "Shizuku.requestPermission dispatch begin requestCode=" + PERMISSION_REQUEST_CODE);
            Shizuku.requestPermission(PERMISSION_REQUEST_CODE);
            record(app, "Shizuku.requestPermission dispatch returned requestCode=" + PERMISSION_REQUEST_CODE);
            updateRequestStatus(app, context.getString(R.string.mac_desktop_shizuku_request_returned));
        } catch (Throwable t) {
            REQUEST_PENDING.set(false);
            record(app, "user authorization request failed: " + describe(t));
            updateRequestStatus(app, context.getString(R.string.mac_desktop_shizuku_request_failed,
                    t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage())));
        }
    }

    static void record(Context context, String message) {
        String stamp = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.ROOT).format(new Date());
        String line = stamp + " elapsedRealtime=" + SystemClock.elapsedRealtime()
                + " pid=" + Process.myPid() + " tid=" + Process.myTid() + " " + message + "\n";
        Log.i(TAG, "mac-rotation diag " + message);
        if (context == null) return;
        File file = new File(context.getApplicationContext().getFilesDir(), FILE_NAME);
        synchronized (FILE_LOCK) {
            try {
                trimIfNeeded(file);
                try (FileOutputStream out = new FileOutputStream(file, true)) {
                    out.write(line.getBytes("UTF-8"));
                    out.getFD().sync();
                }
            } catch (IOException e) {
                Log.w(TAG, "mac-rotation diagnostic event file write failed", e);
            }
        }
    }

    private static void ensurePermissionResultListener() {
        if (!LISTENER_REGISTERED.compareAndSet(false, true)) return;
        try {
            Shizuku.addRequestPermissionResultListener(permissionResult);
        } catch (Throwable t) {
            LISTENER_REGISTERED.set(false);
            Log.w(TAG, "mac-rotation permission result listener setup failed", t);
        }
    }

    private static String safePermissionRaw() {
        try {
            int value = Shizuku.checkSelfPermission();
            return value + " (" + permissionName(value) + ")";
        } catch (Throwable t) {
            return "threw " + t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage());
        }
    }

    private static String permissionName(int value) {
        if (value == PackageManager.PERMISSION_GRANTED) return "GRANTED";
        if (value == PackageManager.PERMISSION_DENIED) return "DENIED";
        return "UNKNOWN";
    }

    private static String describe(Throwable t) {
        String message = t.getMessage();
        return t.getClass().getSimpleName() + (message == null || message.isEmpty() ? "" : ": " + message);
    }

    private static void trimIfNeeded(File file) throws IOException {
        if (!file.isFile() || file.length() <= MAX_BYTES) return;
        int keep = MAX_BYTES / 2;
        byte[] tail = new byte[keep];
        int count;
        try (RandomAccessFile input = new RandomAccessFile(file, "r")) {
            input.seek(Math.max(0, input.length() - keep));
            count = input.read(tail);
        }
        int start = 0;
        while (start < count && tail[start++] != '\n') {}
        File temp = new File(file.getParentFile(), FILE_NAME + ".tmp");
        try (FileOutputStream out = new FileOutputStream(temp, false)) {
            out.write("[older diagnostic events trimmed]\n".getBytes("UTF-8"));
            if (start < count) out.write(tail, start, count - start);
        }
        if (!temp.renameTo(file)) {
            temp.delete();
            throw new IOException("could not replace diagnostic event log");
        }
    }
}
