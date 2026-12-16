// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.drawable.Icon;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Handler;
import android.net.Uri;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;
import android.widget.Toast;

import java.io.IOException;

/**
 * The firmware's download (FirmwareDownload) and then its install (FirmwareInstall), in the
 * foreground with a notification, so that they go on while the user is elsewhere and the
 * screen is off: they take a while. The app's own update is downloaded the same way
 * (UpdateDownload).
 */
public final class DownloadService extends Service {
    static final String START = "dev.idroid.panel.download.START", PAUSE = "dev.idroid.panel.download.PAUSE",
            UPDATE = "dev.idroid.panel.download.UPDATE";
    private static final String CLEAN = "dev.idroid.panel.download.CLEAN";
    private static final String CHANNEL = "download";
    private static final int NOTIFICATION = 1;  // (2 is the running system's, BackgroundService)
    static final int UPDATE_NOTIFICATION = 3;

    private static FirmwareDownload running;  // main thread; also while the install runs
    private static volatile FirmwareInstall installing;
    private static UpdateDownload updating;  // main thread; while the app's own update downloads
    private static volatile boolean localRun;
    private static volatile boolean cancelled;
    private static boolean cleaning;  // main thread
    static boolean cleaning() { return cleaning; }

    /** Whether the service has work: the firmware's, or the app's own update. */
    static boolean busy() {
        return running != null || installing != null || updating != null || cleaning || localRun;
    }

    // Started by the user's tap on a release (UpdateCheck), so a plain start is allowed.
    static void startUpdate(Context c) {
        c.startService(new Intent(c, DownloadService.class).setAction(UPDATE));
    }
    static void clean(Context c, Device device) {
        c.startService(new Intent(c, DownloadService.class).setAction(CLEAN).putExtra("model", device.model));
    }
    static boolean localRunning() { return localRun; }
    // Started from the guide on screen, so a plain start is allowed; the service then puts itself
    // in the foreground, and a phone that refuses that leaves no foreground owed (see onStartCommand).
    static void startLocal(Context c, Uri uri) {
        c.startService(new Intent(c, DownloadService.class).setAction(START).setData(uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
    }
    private final Handler main = new Handler(Looper.getMainLooper());
    private PowerManager.WakeLock wake;
    private WifiManager.WifiLock wifi;

    static void start(Context c) {
        c.startService(new Intent(c, DownloadService.class).setAction(START));
    }

    static void pause(Context c) {
        c.startService(new Intent(c, DownloadService.class).setAction(PAUSE));
    }

    static boolean running() {
        return running != null;
    }

    static boolean installing() {
        return installing != null;
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(AppLanguage.wrap(base));
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? null : intent.getAction();
        if (PAUSE.equals(action)) {
            if (cleaning) return START_NOT_STICKY;
            if (updating != null) { updating.stop(); return START_NOT_STICKY; }  // the update's: what it had goes
            if (localRun) { cancelled = true; if (installing != null) installing.stop(); return START_NOT_STICKY; }
            if (installing != null) return START_NOT_STICKY;  // it would start over: it goes on
            if (running != null) running.stop();
            else stopSelf();
            return START_NOT_STICKY;
        }
        if (UPDATE.equals(action)) return update();
        final Uri local = intent == null ? null : intent.getData();
        final boolean cleanup = CLEAN.equals(action);
        // The first foreground notification is built before the worker starts.
        if (running == null) {
            cleaning = cleanup;
            localRun = !cleanup && local != null;
        }
        foreground(NOTIFICATION, notification());
        if (running != null) return START_NOT_STICKY;
        final FirmwareDownload d = new FirmwareDownload(this);
        running = d;
        cancelled = false;
        wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "iDroid:download");
        wake.acquire();
        wifi = getSystemService(WifiManager.class).createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "iDroid:download");
        if (local == null && !cleanup) wifi.acquire();
        new Thread(() -> {
            try {
                if (cleanup) {
                    int notice = clearStaging(intent.getStringExtra("model"));
                    main.post(() -> Toast.makeText(this, notice, Toast.LENGTH_LONG).show());
                } else if (local != null) {
                    installing = new FirmwareInstall(this, local);
                    if (!cancelled && !Kernel.hasFirmware(this)) installing.run();
                } else {
                    if (!FirmwareDownload.downloaded(this)) d.run();
                    else FirmwareDownload.status.phase = FirmwareDownload.Phase.DONE;
                    if (!cancelled && FirmwareDownload.status.phase == FirmwareDownload.Phase.DONE && !Kernel.hasFirmware(this)) {
                        installing = new FirmwareInstall(this);
                        if (!cancelled) installing.run();
                    }
                }
            } finally {
                main.post(() -> {
                    main.removeCallbacks(update);
                    running = null;
                    installing = null;
                    localRun = false;
                    cleaning = false;
                    if (wake.isHeld()) wake.release();
                    if (wifi.isHeld()) wifi.release();
                    stopForeground(STOP_FOREGROUND_REMOVE);
                    // Refused the foreground, the progress was a plain notification: remove it too.
                    getSystemService(NotificationManager.class).cancel(NOTIFICATION);
                    stopSelf();
                });
            }
        }, "firmware download").start();
        if (!cleanup) main.postDelayed(update, 1000);
        return START_NOT_STICKY;
    }

    private void foreground(int id, Notification n) {
        try {
            // Name the manifest's type: some Android 17 phones take a foreground service started
            // without one as of type "none" and refuse it (InvalidForegroundServiceTypeException).
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q)
                startForeground(id, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
            else
                startForeground(id, n);
        } catch (RuntimeException e) {
            // Refused all the same: rather than the app ending, the work goes on as a plain
            // service, so best with iDroid open.
            Log.w("iDroid", "download: not let into the foreground", e);
        }
    }

    /**
     * The app's own update downloads here as the firmware does (UpdateDownload). One at a
     * time with it: an update is not downloaded over a firmware's download or install, which
     * its install would end with this process (UpdateCheck has the browser then).
     */
    private int update() {
        if (updating != null) return START_NOT_STICKY;
        if (running != null || installing != null || cleaning || localRun) {
            UpdateDownload.refuse(this);
            stopSelf();
            return START_NOT_STICKY;
        }
        foreground(UPDATE_NOTIFICATION, updateNotification());
        final UpdateDownload d = new UpdateDownload(this);
        updating = d;
        wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "iDroid:download");
        wake.acquire();
        wifi = getSystemService(WifiManager.class).createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "iDroid:download");
        wifi.acquire();
        new Thread(() -> {
            try {
                d.run();
            } finally {
                main.post(() -> {
                    main.removeCallbacks(update);
                    updating = null;
                    if (wake.isHeld()) wake.release();
                    if (wifi.isHeld()) wifi.release();
                    stopForeground(STOP_FOREGROUND_REMOVE);
                    // What came of it is the notification's, and where the app is in front, its screen too (UpdateDownload.present).
                    UpdateDownload.present(this);
                    stopSelf();
                });
            }
        }, "app update").start();
        main.postDelayed(update, 1000);
        return START_NOT_STICKY;
    }

    // Android 15+ limits background dataSync time. End the service promptly;
    // the worker retains completed download chunks and releases its locks in finally.
    @Override
    public void onTimeout(int startId, int fgsType) {
        cancelled = true;
        FirmwareDownload download = running;
        FirmwareInstall install = installing;
        UpdateDownload appUpdate = updating;
        main.removeCallbacks(update);
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
        if (install != null) install.stop();
        if (download != null) download.stop();
        if (appUpdate != null) appUpdate.stop();
    }

    // 清理和安装共用服务的任务槽。确认后设备可能已改变，须在切换锁内重新核对。
    private int clearStaging(String model) {
        synchronized (Kernel.class) {
            Device device = Device.current(this);
            if (!device.model.equals(model) || Kernel.hasFirmware(this)) return R.string.staging_changed;
            try {
                FirmwareStaging.clear(device.home(this));
                return R.string.staging_cleared;
            } catch (IOException | RuntimeException e) {
                Log.w("iDroid", "Could not clean unfinished install", e);
                return R.string.staging_failed;
            }
        }
    }
    private final Runnable update = new Runnable() {
        @Override
        public void run() {
            if (running == null && updating == null) return;
            getSystemService(NotificationManager.class).notify(updating != null ? UPDATE_NOTIFICATION : NOTIFICATION, notification());
            main.postDelayed(this, 1000);
        }
    };

    /** The app's own update downloading: how much there is, and an end to it. */
    private Notification updateNotification() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(UpdateDownload.CHANNEL, getString(R.string.update_channel),
                NotificationManager.IMPORTANCE_LOW));
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, SettingsActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                PendingIntent.FLAG_IMMUTABLE);
        PendingIntent cancel = PendingIntent.getService(this, 1,
                new Intent(this, DownloadService.class).setAction(PAUSE), PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, UpdateDownload.CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(getString(R.string.update_notification_title, UpdateDownload.status.asset.version))
                .setContentText(UpdateDownload.progress(this))
                .setProgress(1000, UpdateDownload.permille(), UpdateDownload.status.total <= 0)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(open)
                .addAction(new Notification.Action.Builder(
                        Icon.createWithResource(this, R.drawable.ic_launcher_monochrome),
                        getString(R.string.update_cancel), cancel).build())
                .build();
    }

    private Notification notification() {
        if (updating != null) return updateNotification();
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.notification_channel),
                NotificationManager.IMPORTANCE_LOW));
        FirmwareDownload.Status s = FirmwareDownload.status;
        boolean install = installing != null;
        String text;
        int permille;
        if (cleaning) {
            text = getString(R.string.staging_working);
            permille = 0;
        } else if (install) {
            FirmwareInstall.Status i = FirmwareInstall.status;
            permille = (int) (i.done * 1000 / FirmwareInstall.total());
            text = SetupActivity.installStep(this) + " · " + permille / 10 + " % · " + FirmwareInstall.progressDetail(this);
        } else if (localRun) {
            permille = 0;
            text = getString(R.string.local_install);
        } else {
            permille = (int) (s.done * 1000 / FirmwareDownload.total(this));
            text = getString(R.string.firmware_progress, Setup.bytes(s.done), Setup.bytes(FirmwareDownload.total(this)));
            if (s.phase == FirmwareDownload.Phase.DOWNLOADING && s.speed > 0)
                text += " · " + getString(R.string.firmware_speed, Setup.bytes((long) s.speed),
                        Setup.duration(this, (long) ((FirmwareDownload.total(this) - s.done) / s.speed)));
        }
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, SetupActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                PendingIntent.FLAG_IMMUTABLE);
        PendingIntent pause = PendingIntent.getService(this, 1,
                new Intent(this, DownloadService.class).setAction(PAUSE), PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(Device.current(this).words(getString(cleaning ? R.string.firmware_title
                        : install || localRun ? R.string.notification_title_install : R.string.notification_title)))
                .setContentText(text)
                .setProgress(1000, permille, cleaning)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(open);
        if (!cleaning && (!install || localRun))
            b.addAction(new Notification.Action.Builder(
                    Icon.createWithResource(this, R.drawable.ic_launcher_monochrome),
                    getString(localRun ? R.string.local_cancel : R.string.firmware_pause), pause).build());
        return b.build();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
