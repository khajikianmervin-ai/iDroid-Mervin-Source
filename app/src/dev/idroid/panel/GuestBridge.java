// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.*;
import android.content.*;
import android.os.*;
import android.system.*;
import android.util.AtomicFile;
import android.util.Log;
import android.widget.Toast;
import org.json.JSONObject;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.concurrent.*;

final class GuestBridge {
    private static final ScheduledExecutorService worker = Executors.newSingleThreadScheduledExecutor();
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static FileDescriptor input;
    private static Context context;
    private static String instance, identity, session;
    private static ScheduledFuture<?> task;
    private static final ByteArrayOutputStream line = new ByteArrayOutputStream();
    private static boolean oversized;
    // One request owns the atomic mailbox until the guest acknowledges its nonce.
    private static final ArrayDeque<Request> requests = new ArrayDeque<>();
    private static Request inflight;
    private static long lastConfig, lastStatus;
    private static final LinkedHashMap<String, String> posted = new LinkedHashMap<>();
    private static final class Request {
        final JSONObject value;
        final String nonce = UUID.randomUUID().toString();
        final long deadline = SystemClock.elapsedRealtime() + 120000;
        long last;
        int retries;
        Request(JSONObject value) throws Exception { this.value = value.put("nonce", nonce); }
    }
    static void start(Context c) {
        Context app = c.getApplicationContext();
        worker.execute(() -> {
            if (Device.current(app) != Device.PHONE) return;
            String current = Volumes.identity(Device.PHONE.home(app));
            if (current == null || Volumes.EMPTY.equals(current)) return;
            String active = InstancePrefs.active(app);
            if (!active.equals(instance) || !current.equals(identity)) close();
            context = app; instance = active; identity = current;
            if (session == null) {
                session = UUID.randomUUID().toString();
                InstancePrefs.get(app, "guest-notifications", active).edit().remove("status").apply();
                NotificationManager nm = app.getSystemService(NotificationManager.class);
                for (android.service.notification.StatusBarNotification n : nm.getActiveNotifications())
                    if (n.getTag() != null && n.getTag().startsWith("ios:")) nm.cancel(n.getTag(), n.getId());
            }
            if (task == null) task = worker.scheduleWithFixedDelay(GuestBridge::tick, 0, 250, TimeUnit.MILLISECONDS);
        });
    }
    static void stop() { worker.execute(GuestBridge::close); }
    static void launch(Context c, String id, String environment) {
        if (!IosApps.valid(id)) return;
        start(c);
        worker.execute(() -> {
            if (context == null || !environment.equals(instance)) return;
            try {
                requests.removeIf(r -> "launch".equals(r.value.optString("kind")));
                if (inflight != null && "launch".equals(inflight.value.optString("kind"))) inflight = null;
                if (requests.size() < 64) requests.addFirst(new Request(new JSONObject().put("kind", "launch").put("bundle", id)));
            } catch (Exception e) { Log.w("iDroid", "Cannot queue app launch", e); }
        });
    }
    static void dismiss(Context c, String key) {
        worker.execute(() -> {
            String value = posted.remove(key);
            if (value == null || context == null) return;
            try {
                JSONObject info = new JSONObject(value);
                if (requests.size() < 64) requests.addLast(new Request(new JSONObject().put("kind", "dismiss")
                        .put("bundle", info.getString("bundle")).put("bulletin", info.getString("bulletin"))));
            } catch (Exception e) { Log.w("iDroid", "Cannot dismiss guest notification", e); }
        });
    }
    private static void close() {
        if (task != null) task.cancel(false);
        task = null; inflight = null; requests.clear(); lastConfig = lastStatus = 0;
        if (input != null) try { Os.close(input); } catch (ErrnoException ignored) { }
        input = null; line.reset(); oversized = false;
        if (context != null) {
            NotificationManager manager = context.getSystemService(NotificationManager.class);
            for (String tag : posted.keySet()) manager.cancel(tag, 0);
            InstancePrefs.get(context, "guest-notifications", instance).edit().remove("status").apply();
        }
        posted.clear(); context = null; instance = identity = session = null;
    }
    private static void tick() {
        try {
            synchronized (Kernel.class) {
                Context c = context;
                if (c == null) return;
                if (Device.current(c) != Device.PHONE || BackupActivity.busy || SettingsActivity.deleting
                        || !instance.equals(InstancePrefs.active(c)) || !identity.equals(Volumes.identity(Device.PHONE.home(c)))) {
                    close(); return;
                }
                if (input == null) input = openPipe(c);
                byte[] bytes = new byte[4096];
                for (int batch = 0; batch < 8; batch++) {
                    int n;
                    try { n = Os.read(input, bytes, 0, bytes.length); }
                    catch (ErrnoException e) { if (e.errno == OsConstants.EAGAIN) break; throw e; }
                    if (n <= 0) break;
                    for (int i = 0; i < n; i++) {
                        if (bytes[i] == '\n') {
                            String message = !oversized && line.size() > 0 ? line.toString("UTF-8") : null;
                            line.reset(); oversized = false;
                            if (message != null) {
                                try { event(new JSONObject(message)); }
                                catch (org.json.JSONException e) { Log.w("iDroid", "Invalid guest event", e); }
                            }
                        } else if (line.size() < 4095 && !oversized) line.write(bytes[i]);
                        else { line.reset(); oversized = true; }
                    }
                }
                long now = SystemClock.elapsedRealtime();
                if (lastStatus != 0 && now - lastStatus > 15000) {
                    InstancePrefs.get(c, "guest-notifications").edit().remove("status").apply();
                    lastStatus = 0;
                }
                boolean on = InstancePrefs.get(c, "guest-notifications").getBoolean("enabled", false);
                if (!on && !posted.isEmpty()) {
                    NotificationManager nm = c.getSystemService(NotificationManager.class);
                    for (String tag : posted.keySet()) nm.cancel(tag, 0);
                    posted.clear();
                }
                for (Iterator<Request> it = requests.iterator(); it.hasNext(); ) {
                    Request request = it.next();
                    if (now < request.deadline) continue;
                    if ("launch".equals(request.value.optString("kind"))) failedLaunch(c);
                    it.remove();
                }
                if (inflight != null && now >= inflight.deadline) {
                    if ("launch".equals(inflight.value.optString("kind"))) failedLaunch(c);
                    inflight = null;
                }
                if (inflight == null) {
                    if (launchReady(c)) {
                        inflight = requests.pollFirst();
                    } else {
                        for (Iterator<Request> it = requests.iterator(); it.hasNext(); ) {
                            Request candidate = it.next();
                            if (!"launch".equals(candidate.value.optString("kind"))) {
                                it.remove();
                                inflight = candidate;
                                break;
                            }
                        }
                    }
                    if (inflight == null && now - lastConfig >= 5000) {
                        inflight = new Request(new JSONObject().put("kind", "configure").put("enabled", on));
                        lastConfig = now;
                    }
                }
                if (inflight != null && now - inflight.last >= 1500) {
                    if ("launch".equals(inflight.value.optString("kind")) && !launchReady(c)) {
                        inflight.last = 0;
                        requests.addFirst(inflight);
                        inflight = null;
                    } else {
                        inflight.last = now;
                        send(inflight.value);
                    }
                }
            }
        } catch (Exception e) {
            Log.w("iDroid", "Guest bridge unavailable", e);
            if (input != null) try { Os.close(input); } catch (ErrnoException ignored) { }
            input = null; line.reset();
        }
    }
    private static FileDescriptor openPipe(Context c) throws Exception {
        File pipe = new File(Device.PHONE.home(c), "guest-events.fifo");
        try { Os.mkfifo(pipe.getPath(), 0600); }
        catch (ErrnoException e) { if (e.errno != OsConstants.EEXIST) throw e; }
        FileDescriptor fd = Os.open(pipe.getPath(), OsConstants.O_RDWR | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW | OsConstants.O_CLOEXEC, 0);
        android.system.StructStat stat = Os.fstat(fd);
        if (!OsConstants.S_ISFIFO(stat.st_mode) || stat.st_uid != android.os.Process.myUid() || (stat.st_mode & 0077) != 0 || stat.st_nlink != 1) {
            Os.close(fd); throw new IOException("Invalid event pipe");
        }
        return fd;
    }
    private static boolean send(JSONObject object) throws Exception {
        AtomicFile file = new AtomicFile(new File(Device.PHONE.home(context), "guest-app.request"));
        FileOutputStream stream = file.startWrite();
        try {
            Os.fchmod(stream.getFD(), 0600);
            stream.write(object.put("session", session).toString().getBytes(StandardCharsets.UTF_8));
            file.finishWrite(stream);
        } catch (Exception e) { file.failWrite(stream); throw e; }
        return Installer.quickAction(context, (byte)'O');
    }
    private static void event(JSONObject value) throws Exception {
        if (session == null || !session.equals(value.optString("session"))) return;
        String kind = value.optString("kind");
        if ("launch".equals(kind) || "ack".equals(kind)) {
            if (inflight == null || !inflight.nonce.equals(value.optString("nonce"))) return;
            if (value.optBoolean("ok")) { inflight = null; return; }
            if (value.optBoolean("retryable") && "launch".equals(kind) && inflight.retries < 2) {
                Request retry = inflight;
                ++retry.retries;
                retry.last = SystemClock.elapsedRealtime();
                inflight = null;
                requests.addLast(retry);
                return;
            }
            inflight = null;
            if ("launch".equals(kind)) {
                Context c = context;
                if (c != null) main.post(() -> Toast.makeText(c, R.string.tools_launch_failed, Toast.LENGTH_LONG).show());
            }
            return;
        }
        if ("status".equals(kind)) {
            lastStatus = SystemClock.elapsedRealtime();
            InstancePrefs.get(context, "guest-notifications").edit().putString("status", value.optBoolean("ok") ? "connected" : "unavailable").apply();
            return;
        }
        if (!InstancePrefs.get(context, "guest-notifications").getBoolean("enabled", false)) return;
        String bundle = value.optString("bundle"), bulletin = value.optString("bulletin");
        if (!IosApps.valid(bundle) || bulletin.isEmpty() || bulletin.length() > 256) return;
        String tag = "ios:" + instance + ":" + bundle + ":" + bulletin;
        NotificationManager nm = context.getSystemService(NotificationManager.class);
        if ("remove".equals(kind)) { nm.cancel(tag, 0); posted.remove(tag); return; }
        if (!"notification".equals(kind) || !InstancePrefs.get(context, "guest-notifications").getBoolean("app:" + bundle, true)) return;
        if (Build.VERSION.SDK_INT >= 33 && context.checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                != android.content.pm.PackageManager.PERMISSION_GRANTED) return;
        String channel = "ios:" + instance + ":" + bundle;
        nm.createNotificationChannel(new NotificationChannel(channel, bundle + " · " + instance, NotificationManager.IMPORTANCE_DEFAULT));
        Intent open = IosApps.intent(context, bundle, instance).setData(android.net.Uri.parse("idroid://open/" + android.net.Uri.encode(tag)));
        PendingIntent tap = PendingIntent.getActivity(context, 0, open, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Intent remove = new Intent(context, GuestNotificationReceiver.class).putExtra("key", tag)
                .setData(android.net.Uri.parse("idroid://dismiss/" + android.net.Uri.encode(tag)));
        PendingIntent dismiss = PendingIntent.getBroadcast(context, 0, remove, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification publicVersion = new Notification.Builder(context, channel).setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(bundle).setContentText(context.getString(R.string.tools_notification_private)).build();
        Notification notification = new Notification.Builder(context, channel).setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(trim(value.optString("title"), 120)).setContentText(trim(value.optString("body"), 500))
                .setSubText("iDroid · " + bundle + " · " + instance).setContentIntent(tap).setDeleteIntent(dismiss)
                .setVisibility(Notification.VISIBILITY_PRIVATE).setPublicVersion(publicVersion)
                .setOnlyAlertOnce(posted.containsKey(tag)).setAutoCancel(true).build();
        nm.notify(tag, 0, notification);
        posted.put(tag, new JSONObject().put("bundle", bundle).put("bulletin", bulletin).toString());
        if (posted.size() > 40) { String first = posted.keySet().iterator().next(); nm.cancel(first, 0); posted.remove(first); }
    }
    private static boolean launchReady(Context c) {
        return Kernel.launchReady(c) && HomeReady.isSince(c, 0);
    }

    private static void failedLaunch(Context c) {
        if (c != null)
            main.post(() -> Toast.makeText(c, R.string.tools_launch_failed, Toast.LENGTH_LONG).show());
    }

    private static String trim(String s, int length) { return s.length() > length ? s.substring(0, length) : s; }
}
