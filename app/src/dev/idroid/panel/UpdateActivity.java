// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * A newer version of the app, downloaded by UpdateDownload, installed over this one by
 * Android's installer: whose confirmation is Android's own. Before it, the file is checked to
 * be this app's, newer, and signed as this one is (Android replaces an app only with one
 * signed alike), and Android's leave to install apps is asked for where it is not given.
 * The system that runs is shut down first: Android ends this process when it replaces the
 * app. Started in front of the user only (UpdateDownload, the settings' row), since starting
 * the installer is allowed only then.
 */
public final class UpdateActivity extends Activity {
    static final String VERSION = "version";
    private static final String STATUS = "dev.idroid.panel.update.STATUS";  // Android's answer to a session
    private static final String SESSION = "session";
    private static final String TAG = "iDroid";

    private PackageInstaller installer;
    private UpdateAsset asset;
    private AlertDialog dialog;
    private int session = -1;  // the one handed to Android, until it is answered
    private boolean asked;     // out for Android's leave to install: onResume answers it
    private boolean registered;

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(AppLanguage.wrap(base));
    }

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        String version = getIntent().getStringExtra(VERSION);
        asset = version != null ? UpdateDownload.ready(this, version) : null;
        if (asset == null) {  // gone: installed already, or another one's day
            finish();
            return;
        }
        installer = getPackageManager().getPackageInstaller();
        IntentFilter filter = new IntentFilter(STATUS);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(status, filter, Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(status, filter);
        registered = true;
        session = saved == null ? -1 : saved.getInt(SESSION, -1);
        if (session >= 0) waiting();  // made anew under Android's confirmation
        else new Thread(this::check, "update-check").start();
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putInt(SESSION, session);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!asked) return;
        asked = false;
        if (getPackageManager().canRequestPackageInstalls()) confirm();
        // Still not given: the dialog that asked for it is where the user left it.
    }

    @Override
    protected void onDestroy() {
        abandon();  // unanswered, with nobody left to answer to
        if (registered) unregisterReceiver(status);
        super.onDestroy();
    }

    @Override
    public void finish() {
        // The notification that told of the file answered: by the install, or by the user.
        getSystemService(NotificationManager.class).cancel(DownloadService.UPDATE_NOTIFICATION);
        super.finish();
    }

    /** In front of the user: they tapped for it, or the download ended while they are here. */
    static void open(Context c, UpdateAsset a) {
        c.startActivity(new Intent(c, UpdateActivity.class).putExtra(VERSION, a.version)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
    }

    /** The file is what it is said to be, on a thread of its own: reading a package is not at once. */
    private void check() {
        final int problem = problem(this, UpdateDownload.file(this, asset.version));
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed()) return;
            if (problem == 0) leave();
            else wrongFile(getString(problem, asset.version), problem);
        });
    }

    /** Android's leave to install apps, where it is not given: without it the confirmation ends in "not allowed". */
    private void leave() {
        if (getPackageManager().canRequestPackageInstalls()) confirm();
        else show(Dialogs.builder(this)
                .setTitle(title())
                .setMessage(R.string.update_permission_body)
                .setPositiveButton(R.string.update_permission_allow, (d, w) -> {
                    asked = true;
                    try {
                        startActivity(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                Uri.parse("package:" + getPackageName())));
                    } catch (RuntimeException e) {  // a system without that screen: the installer says it itself
                        asked = false;
                        confirm();
                    }
                })
                .setNegativeButton(R.string.update_later, (d, w) -> finish()));
    }

    private void confirm() {
        Dialogs.danger(show(Dialogs.builder(this)  // it stops the system that runs
                .setTitle(title())
                .setMessage(R.string.update_install_body)
                .setPositiveButton(R.string.update_install, (d, w) -> install())
                .setNegativeButton(R.string.update_later, (d, w) -> finish())
                .setNeutralButton(R.string.update_delete, (d, w) -> {
                    UpdateDownload.discard(this);
                    finish();
                })));
    }

    private void install() {
        if (DownloadService.running() || DownloadService.installing()) {
            // Its worker is ended with this process, and a firmware half prepared is left.
            Toast.makeText(this, R.string.settings_device_busy, Toast.LENGTH_LONG).show();
            return;
        }
        show(Dialogs.builder(this)
                .setTitle(title())
                .setMessage(R.string.update_preparing)
                .setCancelable(false));
        new Thread(() -> {
            try {
                if (!Setup.needed(this)) Kernel.shutdown();  // as a shut down is, not as a failure is written down
                handOver();
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "update: not handed to the installer", e);
                abandon();
                done(() -> notInstalled(getString(R.string.update_hand_over_failed, String.valueOf(e.getMessage()))));
            }
        }, "update-install").start();
    }

    /** The file to a session of Android's installer, which is then committed: its answer comes to `status`. */
    private void handOver() throws IOException {
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(getPackageName());
        session = installer.createSession(params);  // the installer of record is this app
        // Mutable: Android puts its answer in. To this app alone.
        PendingIntent told = PendingIntent.getBroadcast(this, session, new Intent(STATUS).setPackage(getPackageName()),
                Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
        File apk = UpdateDownload.file(this, asset.version);
        try (PackageInstaller.Session s = installer.openSession(session)) {
            // Closed before the commit: Android takes a session with no writer open ("Files still open").
            try (InputStream in = new FileInputStream(apk);
                 OutputStream out = s.openWrite("base.apk", 0, -1)) {
                byte[] buf = new byte[1 << 20];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                s.fsync(out);
            }
            s.commit(told.getIntentSender());
        }
        Log.i(TAG, "update: iDroid " + asset.version + " handed to the installer (session " + session + ")");
        done(this::waiting);
    }

    /** Handed over: Android's confirmation is coming. The user may still call it off, with the session. */
    private void waiting() {
        show(Dialogs.builder(this)
                .setTitle(title())
                .setMessage(R.string.update_waiting)
                .setNegativeButton(R.string.update_cancel, (d, w) -> finish()));
    }

    private final BroadcastReceiver status = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent intent) {
            int result = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, Integer.MIN_VALUE);
            Log.i(TAG, "update: the installer answers " + result + " (" + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE) + ")");
            if (result == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                // Android asks the user itself. This activity is in front of them, which is what lets it.
                Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
                if (confirm != null) try {
                    startActivity(confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
                    return;
                } catch (RuntimeException e) {
                    Log.w(TAG, "update: the installer's confirmation cannot be shown", e);
                }
                abandon();
                notInstalled(getString(R.string.update_not_installed, asset.version, ""));
                return;
            }
            if (result == PackageInstaller.STATUS_SUCCESS) {  // the process's end is next: Android replaces the app
                session = -1;
                finish();
                return;
            }
            // No answer yet, and none to act on: a system's own word on the way is not a failure.
            // (One phone's installer said -1 first, 36 ms after the commit, the session alive.)
            if (!failed(result)) return;
            session = -1;  // answered: Android's, not to be abandoned
            // Called off says so by itself; the rest with what the installer said of it.
            String why = result == PackageInstaller.STATUS_FAILURE_ABORTED ? ""
                    : intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            notInstalled(getString(R.string.update_not_installed, asset.version, why == null ? "" : " " + why));
        }
    };

    /** One of the failures Android names; anything else is no answer. */
    private static boolean failed(int status) {
        switch (status) {
            case PackageInstaller.STATUS_FAILURE:
            case PackageInstaller.STATUS_FAILURE_ABORTED:
            case PackageInstaller.STATUS_FAILURE_BLOCKED:
            case PackageInstaller.STATUS_FAILURE_CONFLICT:
            case PackageInstaller.STATUS_FAILURE_INCOMPATIBLE:
            case PackageInstaller.STATUS_FAILURE_INVALID:
            case PackageInstaller.STATUS_FAILURE_STORAGE:
            case PackageInstaller.STATUS_FAILURE_TIMEOUT:
                return true;
            default:
                return false;
        }
    }

    /** Not installed. The file is still here, so it can be handed over again. */
    private void notInstalled(String text) {
        show(Dialogs.builder(this)
                .setTitle(title())
                .setMessage(text)
                .setPositiveButton(R.string.update_try_again, (d, w) -> leave())
                .setNegativeButton(R.string.update_later, (d, w) -> finish())
                .setNeutralButton(R.string.update_page, (d, w) -> {
                    UpdateCheck.open(this, asset.page);
                    finish();
                }));
    }

    /**
     * The file cannot be what replaces this app. Not a package: once more. Not newer: from
     * where it came. Signed with another key: Android installs no such one over an app, as a
     * rule, so it is said; it can be tried all the same, for a system that makes an exception.
     */
    private void wrongFile(String text, int problem) {
        AlertDialog.Builder b = Dialogs.builder(this)
                .setTitle(R.string.update_wrong_file_title)
                .setMessage(text)
                .setNegativeButton(android.R.string.cancel, (d, w) -> finish());
        if (problem == R.string.update_bad_file) b.setPositiveButton(R.string.update_download_again, (d, w) -> {
            UpdateDownload.file(this, asset.version).delete();
            UpdateDownload.start(this, asset);
            finish();
        });
        else if (problem == R.string.update_other_signer) {
            b.setPositiveButton(R.string.update_install_anyway, (d, w) -> leave())
                    .setNeutralButton(R.string.update_page, (d, w) -> {
                        UpdateCheck.open(this, asset.page);
                        finish();
                    });
        }
        else b.setPositiveButton(R.string.update_page, (d, w) -> {
            UpdateCheck.open(this, asset.page);
            finish();
        });
        show(b);
    }

    private String title() {
        return getString(R.string.update_install_title, asset.version);
    }

    private AlertDialog show(AlertDialog.Builder b) {
        if (dialog != null) dialog.dismiss();
        // Back is as its leaving button: what is left is no empty window over the screen.
        b.setOnCancelListener(d -> finish());
        return dialog = b.show();
    }

    private void done(Runnable onMain) {
        runOnUiThread(() -> {
            if (!isFinishing() && !isDestroyed()) onMain.run();
        });
    }

    private void abandon() {
        if (session < 0) return;
        try {
            installer.abandonSession(session);
        } catch (RuntimeException e) {
            Log.w(TAG, "update: the session is Android's already", e);  // answered: it was not to be
        }
        session = -1;
    }

    /** Why the file cannot replace this app (what is to be said of it), or 0 where it can. Not on the main thread. */
    static int problem(Context c, File apk) {
        PackageManager pm = c.getPackageManager();
        int flags = Build.VERSION.SDK_INT >= 28 ? PackageManager.GET_SIGNING_CERTIFICATES : PackageManager.GET_SIGNATURES;
        PackageInfo got = pm.getPackageArchiveInfo(apk.getPath(), flags), have;
        try {
            have = pm.getPackageInfo(c.getPackageName(), flags);
        } catch (PackageManager.NameNotFoundException e) {
            return 0;  // this app's own: it is there
        }
        if (got == null || !c.getPackageName().equals(got.packageName)) return R.string.update_bad_file;
        if (code(got) <= code(have)) return R.string.update_not_newer;  // Android puts no older one over a newer
        return signedAlike(got, have) ? 0 : R.string.update_other_signer;
    }

    private static long code(PackageInfo p) {
        return Build.VERSION.SDK_INT >= 28 ? p.getLongVersionCode() : p.versionCode;
    }

    /** Signed as this app is: by a key Android has this app signed with, which one it was rotated from still is. */
    private static boolean signedAlike(PackageInfo got, PackageInfo have) {
        if (Build.VERSION.SDK_INT >= 28) {
            if (got.signingInfo == null || have.signingInfo == null) return true;  // not said: Android decides
            Signature[] now = have.signingInfo.getApkContentsSigners();
            Signature[] then = got.signingInfo.hasMultipleSigners()
                    ? got.signingInfo.getApkContentsSigners() : got.signingInfo.getSigningCertificateHistory();
            for (Signature a : now) for (Signature b : then) if (a.equals(b)) return true;
            return false;
        }
        if (got.signatures == null || have.signatures == null) return true;
        for (Signature a : have.signatures) for (Signature b : got.signatures) if (a.equals(b)) return true;
        return false;
    }
}
