// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ComponentName;
import android.content.Context;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import android.view.Display;
import android.view.Surface;

import java.util.Arrays;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.FutureTask;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.TimeUnit;

import rikka.shizuku.Shizuku;

/**
 * Temporarily locks only the verified vivo V2256A cover display to landscape while macOS runs
 * there. All rotation commands run in a Shizuku UserService; this class never invokes su.
 */
final class MacLandscapeEnforcer {
    private static final String TAG = "iDroid";
    private static final String RESTORE_PREFS = "mac-desktop-rotation-restore";
    private static final String KEY_ACTIVE = "active";
    private static final String KEY_DISPLAY_ID = "display_id";
    private static final String KEY_ORIGINAL = "original_user_rotation";
    private static final String WM = "/system/bin/wm";
    private static final int EXPECTED_SHIZUKU_UID = 2000;
    private static final int SHIZUKU_REQUEST_CODE = MacLandscapeDiagnostics.PERMISSION_REQUEST_CODE;
    private static final long SERVICE_TIMEOUT_SECONDS = 20;
    private static final int COMMAND_TIMEOUT_MS = 10000;

    interface ErrorListener {
        void onFailure(String diagnostic);
    }

    private Context app;
    private final SharedPreferences restorePrefs;
    private final ErrorListener errors;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService worker;
    private final Object serviceLock = new Object();
    private final Shizuku.UserServiceArgs userServiceArgs;
    private volatile boolean desired;
    private volatile boolean closed;
    private volatile int desiredDisplayId = Display.INVALID_DISPLAY;
    private volatile int desiredRotation = -1;
    private volatile boolean errorReported;
    private volatile String triggerContext = "not evaluated";
    private volatile String lastCommandSummary = "no wm command run";
    private volatile IBinder userServiceBinder;
    private CountDownLatch serviceReady = new CountDownLatch(0);
    private boolean userServiceBinding;
    private volatile boolean userServiceUnavailable;
    private volatile boolean managerOpenRequested;

    private final Shizuku.OnBinderReceivedListener binderReceived = () -> {
        Log.i(TAG, "mac-rotation Shizuku binder received");
        MacLandscapeDiagnostics.record(app, "Shizuku binder received");
        errorReported = false;
        userServiceUnavailable = false;
        managerOpenRequested = false;
        scheduleReconcile();
    };
    private final Shizuku.OnBinderDeadListener binderDead = () -> {
        MacLandscapeDiagnostics.record(app, "Shizuku server binder died; any UserService exit is recorded separately");
        MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_binder_lost);
        userServiceUnavailable = false;
        synchronized (serviceLock) {
            userServiceBinder = null;
            userServiceBinding = false;
            serviceReady.countDown();
        }
        Log.w(TAG, "mac-rotation Shizuku binder died; saved restore point retained");
        scheduleReconcile();
    };
    private final Shizuku.OnRequestPermissionResultListener permissionResult = (requestCode, result) -> {
        if (requestCode != SHIZUKU_REQUEST_CODE) return;
        errorReported = false;
        MacLandscapeDiagnostics.recordPermissionCallback(app, requestCode, result);
        MacLandscapeDiagnostics.record(app, "Shizuku permission result callback requestCode=" + requestCode
                + " result=" + result + " checkSelfPermission() raw=" + safePermissionValue());
        Log.i(TAG, "mac-rotation Shizuku permission result="
                + (result == PackageManager.PERMISSION_GRANTED ? "granted" : "denied"));
        if (result == PackageManager.PERMISSION_GRANTED) scheduleReconcile();
        else reportFailure("Shizuku permission denied by user");
    };
    private final ServiceConnection userServiceConnection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder service) {
            userServiceUnavailable = false;
            CountDownLatch ready;
            synchronized (serviceLock) {
                userServiceBinder = service;
                userServiceBinding = false;
                ready = serviceReady;
            }
            ready.countDown();
            errorReported = false;
            MacLandscapeDiagnostics.record(app, "UserService onServiceConnected callback component=" + name
                    + " binderAlive=" + (service != null && service.isBinderAlive())
                    + " shizukuUid=" + safeShizukuUid());
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_connected);
            if (service != null) {
                try {
                    service.linkToDeath(userServiceDeath, 0);
                } catch (RemoteException e) {
                    MacLandscapeDiagnostics.record(app, "UserService linkToDeath failed: " + describeThrowable(e));
                }
                recordUserServiceServerStart(service);
            }
            Log.i(TAG, "mac-rotation UserService connected; shizukuUid=" + safeShizukuUid());
            scheduleReconcile();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            MacLandscapeDiagnostics.record(app, "UserService server exit observed via onServiceDisconnected component=" + name);
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_disconnected);
            userServiceUnavailable = true;
            synchronized (serviceLock) {
                userServiceBinder = null;
                userServiceBinding = false;
                serviceReady.countDown();
            }
            Log.w(TAG, "mac-rotation UserService disconnected");
            scheduleReconcile();
        }
    };

    private final IBinder.DeathRecipient userServiceDeath = () -> {
        MacLandscapeDiagnostics.record(app, "UserService server exit observed via Binder.DeathRecipient");
        MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_disconnected);
        userServiceUnavailable = true;
        synchronized (serviceLock) {
            userServiceBinder = null;
            userServiceBinding = false;
            serviceReady.countDown();
        }
        scheduleReconcile();
    };

    MacLandscapeEnforcer(Context context, ErrorListener errorListener) {
        app = context.getApplicationContext();
        restorePrefs = app.getSharedPreferences(RESTORE_PREFS, Context.MODE_PRIVATE);
        errors = errorListener;
        ThreadFactory factory = task -> {
            Thread thread = new Thread(task, "idroid-mac-landscape");
            thread.setDaemon(true);
            return thread;
        };
        worker = Executors.newSingleThreadExecutor(factory);
        userServiceArgs = MacLandscapeUserServiceConfig.create(
                new ComponentName(app, MacLandscapeUserService.class));
        MacLandscapeDiagnostics.beginEnforcerSession(app);
        MacLandscapeDiagnostics.record(app, "MacLandscapeEnforcer created; UserService version=4; permission="
                + MacLandscapeDiagnostics.permissionStatus(app));
        try {
            Shizuku.addBinderReceivedListenerSticky(binderReceived);
            Shizuku.addBinderDeadListener(binderDead);
            Shizuku.addRequestPermissionResultListener(permissionResult);
        } catch (Throwable t) {
            Log.w(TAG, "mac-rotation Shizuku listener setup failed", t);
        }
    }

    /**
     * Compute a landscape rotation from this display's physical mode and live rotation.
     * Unknown geometry is rejected rather than guessing a device-specific rotation.
     */
    static int landscapeRotation(Display display) {
        if (display == null) return -1;
        Display.Mode mode = display.getMode();
        if (mode == null) return -1;
        return MacLandscapePolicy.landscapeRotation(
                mode.getPhysicalWidth(), mode.getPhysicalHeight(), display.getRotation(),
                Surface.ROTATION_0, Surface.ROTATION_90,
                Surface.ROTATION_180, Surface.ROTATION_270);
    }

    void reconcile(boolean shouldLock, int displayId, int landscapeRotation, String context) {
        if (closed) return;
        boolean changed = desired != shouldLock
                || (shouldLock && (desiredDisplayId != displayId || desiredRotation != landscapeRotation));
        desired = shouldLock;
        desiredDisplayId = shouldLock ? displayId : Display.INVALID_DISPLAY;
        desiredRotation = shouldLock ? landscapeRotation : -1;
        triggerContext = context == null ? "unknown" : context;
        if (changed) errorReported = false;
        worker.execute(this::reconcileOnWorker);
    }

    void close() {
        if (closed) return;
        desired = false;
        desiredDisplayId = Display.INVALID_DISPLAY;
        desiredRotation = -1;
        closed = true;
        try {
            Shizuku.removeBinderReceivedListener(binderReceived);
            Shizuku.removeBinderDeadListener(binderDead);
            Shizuku.removeRequestPermissionResultListener(permissionResult);
        } catch (Throwable t) {
            Log.w(TAG, "mac-rotation Shizuku listener cleanup failed", t);
        }
        worker.execute(() -> {
            MacLandscapeDiagnostics.record(app, "MacLandscapeEnforcer closing; restore pending policy before UserService unbind");
            if (!restoreIfPending()) reportFailure("restore on Activity close");
            unbindUserService();
        });
        worker.shutdown();
    }

    private void scheduleReconcile() {
        if (closed) return;
        try {
            worker.execute(this::reconcileOnWorker);
        } catch (RuntimeException e) {
            Log.w(TAG, "mac-rotation could not schedule Shizuku retry", e);
        }
    }

    private void reconcileOnWorker() {
        if (!desired) {
            if (!restoreIfPending()) reportFailure("restore previous rotation policy");
            return;
        }
        if (errorReported) return;

        final int displayId = desiredDisplayId;
        final int rotation = desiredRotation;
        if (displayId == Display.INVALID_DISPLAY || rotation < 0 || rotation > 3) {
            Log.w(TAG, "mac-rotation invalid target: display=" + displayId + " rotation=" + rotation
                    + " trigger=" + triggerContext);
            return;
        }

        // A display may remain visible after the guest exits or fails to boot. Restore rather
        // than leaving a system-wide rotation lock behind.
        if (Device.current(app) != Device.MAC || !Kernel.macGuestRunning(app)) {
            Log.i(TAG, "mac-rotation guest gate failed; restoring if pending; trigger=" + triggerContext);
            if (!restoreIfPending()) reportFailure("restore after macOS guest stopped");
            return;
        }

        if (restorePrefs.getBoolean(KEY_ACTIVE, false)) {
            int oldDisplay = restorePrefs.getInt(KEY_DISPLAY_ID, Display.INVALID_DISPLAY);
            if (oldDisplay == displayId) {
                if (!stillWanted(displayId, rotation)) return;
                ShellResult current = runWm("query-existing", displayId);
                String policy = current.ok() ? parseUserRotation(current.stdout) : null;
                MacLandscapeDiagnostics.recordPolicyReadback(app, "query-existing", displayId,
                        "lock " + rotation, policy, current.ok(), isVerifiedCoverTarget(displayId));
                if (policy == null) {
                    reportFailure("verify existing lock; " + describe(current));
                    return;
                }
                if (("lock " + rotation).equals(policy)) {
                    errorReported = false;
                    Log.i(TAG, "mac-rotation already matches; display=" + displayId + " rotation=" + rotation
                            + " trigger=" + triggerContext);
                    return;
                }
                if (!stillWanted(displayId, rotation)) {
                    if (!restoreIfPending()) reportFailure("restore after cancellation");
                    return;
                }
                ShellResult set = runWm("reapply-lock", displayId, "lock", Integer.toString(rotation));
                if (!set.ok()) {
                    restoreIfPending();
                    reportFailure("reapply landscape lock; " + describe(set));
                    return;
                }
                ShellResult verify = runWm("verify-reapplied-lock", displayId);
                String observed = verify.ok() ? parseUserRotation(verify.stdout) : null;
                MacLandscapeDiagnostics.recordPolicyReadback(app, "verify-reapplied-lock", displayId,
                        "lock " + rotation, observed, verify.ok(), isVerifiedCoverTarget(displayId));
                if (!verify.ok() || !("lock " + rotation).equals(observed)) {
                    restoreIfPending();
                    reportFailure("verify reapplied lock; " + describe(verify));
                    return;
                }
                errorReported = false;
                Log.i(TAG, "mac-rotation lock verified; display=" + displayId + " rotation=" + rotation
                        + " trigger=" + triggerContext);
                if (!stillWanted(displayId, rotation) && !restoreIfPending()) {
                    reportFailure("restore after state change");
                }
                return;
            }
            if (!restoreIfPending()) {
                reportFailure("restore previous display before retarget");
                return;
            }
        }
        if (!stillWanted(displayId, rotation)) return;

        // The worker rechecks guest state before making the system-wide change.
        if (Device.current(app) != Device.MAC || !Kernel.macGuestRunning(app)) {
            Log.i(TAG, "mac-rotation guest stopped before command; trigger=" + triggerContext);
            return;
        }
        if (!stillWanted(displayId, rotation)) return;

        ShellResult current = runWm("read-original-policy", displayId);
        String original = current.ok() ? parseUserRotation(current.stdout) : null;
        if (original == null) {
            reportFailure("read original policy; " + describe(current));
            return;
        }
        if (!stillWanted(displayId, rotation)) return;

        boolean saved = restorePrefs.edit()
                .putInt(KEY_DISPLAY_ID, displayId)
                .putString(KEY_ORIGINAL, original)
                .putBoolean(KEY_ACTIVE, true)
                .commit();
        if (!saved) {
            reportFailure("save restore point failed; original=" + original);
            return;
        }
        Log.i(TAG, "mac-rotation restore point saved: display=" + displayId + " original=" + original
                + " targetRotation=" + rotation + " trigger=" + triggerContext);
        if (!stillWanted(displayId, rotation)) {
            if (!restoreIfPending()) reportFailure("restore after cancellation");
            return;
        }

        ShellResult set = runWm("lock-landscape", displayId, "lock", Integer.toString(rotation));
        if (!set.ok()) {
            restoreIfPending();
            reportFailure("lock landscape failed; " + describe(set));
            return;
        }
        ShellResult verify = runWm("verify-landscape-lock", displayId);
        String observed = verify.ok() ? parseUserRotation(verify.stdout) : null;
        MacLandscapeDiagnostics.recordPolicyReadback(app, "verify-landscape-lock", displayId,
                "lock " + rotation, observed, verify.ok(), isVerifiedCoverTarget(displayId));
        if (!verify.ok() || !("lock " + rotation).equals(observed)) {
            restoreIfPending();
            reportFailure("landscape lock readback mismatch; expected=lock " + rotation + "; " + describe(verify));
            return;
        }
        errorReported = false;
        Log.i(TAG, "mac-rotation policy readback matched; display=" + displayId + " policy=lock " + rotation
                + " trigger=" + triggerContext + "; this confirms policy only, not physical panel movement");
        if (!stillWanted(displayId, rotation) && !restoreIfPending()) {
            reportFailure("restore after state change");
        }
    }

    private boolean stillWanted(int displayId, int rotation) {
        return !closed && desired && desiredDisplayId == displayId && desiredRotation == rotation
                && isVerifiedCoverTarget(displayId);
    }

    private boolean isVerifiedCoverTarget(int displayId) {
        return displayId == MacLandscapeCommandPolicy.COVER_DISPLAY_ID
                && MacLandscapeDisplaySelector.isVerifiedCoverDisplay(app, displayId);
    }

    private boolean restoreIfPending() {
        if (!restorePrefs.getBoolean(KEY_ACTIVE, false)) return true;
        final int displayId = restorePrefs.getInt(KEY_DISPLAY_ID, Display.INVALID_DISPLAY);
        final String original = restorePrefs.getString(KEY_ORIGINAL, null);
        if (displayId == Display.INVALID_DISPLAY || !isValidUserRotation(original)) {
            Log.w(TAG, "mac-rotation invalid saved restore point; display=" + displayId + " policy=" + original);
            return false;
        }
        if (!isVerifiedCoverTarget(displayId)) {
            MacLandscapeDiagnostics.recordPolicyReadback(app, "restore-target-rejected", displayId,
                    original, null, false, false);
            if (displayId == Display.DEFAULT_DISPLAY
                    || MacLandscapeDisplaySelector.isDisplayPresent(app, displayId)) {
                boolean cleared = restorePrefs.edit()
                        .putBoolean(KEY_ACTIVE, false)
                        .remove(KEY_DISPLAY_ID)
                        .remove(KEY_ORIGINAL)
                        .commit();
                Log.w(TAG, "mac-rotation discarded non-cover restore snapshot without wm command; display="
                        + displayId + " cleared=" + cleared);
                return cleared;
            }
            Log.w(TAG, "mac-rotation kept restore snapshot because its display is unavailable; no wm command; display="
                    + displayId);
            return false;
        }
        String[] restoreArgs = original.split(" ");
        ShellResult restored = runWm("restore-original-policy", displayId, restoreArgs);
        if (!restored.ok()) {
            Log.w(TAG, "mac-rotation restore command failed; " + describe(restored));
            return false;
        }
        ShellResult verify = runWm("verify-restored-policy", displayId);
        String observed = verify.ok() ? parseUserRotation(verify.stdout) : null;
        MacLandscapeDiagnostics.recordPolicyReadback(app, "verify-restored-policy", displayId,
                original, observed, verify.ok(), false);
        if (!verify.ok() || !original.equals(observed)) {
            Log.w(TAG, "mac-rotation restore readback mismatch; expected=" + original + "; " + describe(verify));
            return false;
        }
        boolean cleared = restorePrefs.edit()
                .putBoolean(KEY_ACTIVE, false)
                .remove(KEY_DISPLAY_ID)
                .remove(KEY_ORIGINAL)
                .commit();
        if (cleared) Log.i(TAG, "mac-rotation restored and snapshot cleared: display=" + displayId
                + " policy=" + original);
        return cleared;
    }

    private ShellResult runWm(String operation, int displayId, String... action) {
        if (!isVerifiedCoverTarget(displayId)) {
            ShellResult rejected = new ShellResult(-1, "", "", false,
                    "target display is no longer the uniquely verified V2256A cover display", safeShizukuUid());
            lastCommandSummary = describe(rejected);
            MacLandscapeDiagnostics.recordWmCommand(app, operation, displayId, "not executed: target rejected",
                    false, lastCommandSummary);
            Log.w(TAG, "mac-rotation command blocked before execution op=" + operation
                    + " display=" + displayId + " " + lastCommandSummary + " trigger=" + triggerContext);
            return rejected;
        }
        String[] argv = new String[4 + action.length];
        argv[0] = WM;
        argv[1] = "user-rotation";
        argv[2] = "-d";
        argv[3] = Integer.toString(displayId);
        System.arraycopy(action, 0, argv, 4, action.length);
        ShellResult result;
        if (userServiceUnavailable) {
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_fallback);
            result = runShizukuProcessFallback(operation, displayId, argv,
                    "UserService path previously unavailable");
        } else {
            try {
                IBinder binder = awaitUserService();
                if (binder == null) {
                    result = userServiceUnavailable
                            ? runShizukuProcessFallback(operation, displayId, argv, "UserService bind did not connect")
                            : new ShellResult(-1, "", "", false, lastCommandSummary, safeShizukuUid());
                } else {
                    Parcel data = Parcel.obtain();
                    Parcel reply = Parcel.obtain();
                    try {
                        data.writeInterfaceToken(MacLandscapeUserService.DESCRIPTOR);
                        data.writeStringArray(argv);
                        data.writeInt(COMMAND_TIMEOUT_MS);
                        if (!binder.transact(MacLandscapeUserService.TRANSACTION_EXEC, data, reply, 0)) {
                            result = new ShellResult(-1, "", "", false, "UserService transact returned false",
                                    safeShizukuUid());
                        } else {
                            reply.readException();
                            int exitCode = reply.readInt();
                            String stdout = reply.readString();
                            String stderr = reply.readString();
                            boolean timedOut = reply.readInt() != 0;
                            String error = reply.readString();
                            int serviceUid = reply.readInt();
                            result = new ShellResult(exitCode, stdout, stderr, timedOut, error, serviceUid);
                        }
                    } finally {
                        reply.recycle();
                        data.recycle();
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "mac-rotation UserService command transaction failed op=" + operation, t);
                result = userServiceUnavailable
                        ? runShizukuProcessFallback(operation, displayId, argv,
                                "UserService bind/connection failed: " + describeThrowable(t))
                        : new ShellResult(-1, "", "", false, describeThrowable(t), safeShizukuUid());
            }
        }
        lastCommandSummary = describe(result);
        MacLandscapeDiagnostics.recordWmCommand(app, operation, displayId, Arrays.toString(argv),
                result.ok(), lastCommandSummary);
        Log.println(result.ok() ? Log.INFO : Log.WARN, TAG,
                "mac-rotation command op=" + operation + " argv=" + Arrays.toString(argv)
                        + " shizukuUid=" + safeShizukuUid() + " userServiceUid=" + result.userServiceUid
                        + " " + lastCommandSummary + " trigger=" + triggerContext);
        return result;
    }

    private ShellResult runShizukuProcessFallback(String operation, int displayId, String[] argv, String cause) {
        boolean binderAvailable;
        try {
            binderAvailable = Shizuku.pingBinder();
        } catch (Throwable ignored) {
            binderAvailable = false;
        }
        String rejected = MacLandscapeCommandPolicy.rejectionReason(displayId,
                isVerifiedCoverTarget(displayId), binderAvailable, safeShizukuUid(), safePermissionValue());
        if (rejected != null || !ensureShizukuPermission()) {
            String reason = rejected == null ? lastCommandSummary : rejected;
            MacLandscapeDiagnostics.record(app, "Shizuku newProcess fallback blocked op=" + operation
                    + " display=" + displayId + " reason=" + reason);
            return new ShellResult(-1, "", "", false, "fallback blocked: " + reason, safeShizukuUid());
        }
        // Re-check after permission/status work and immediately before invoking Shizuku's process API.
        try {
            binderAvailable = Shizuku.pingBinder();
        } catch (Throwable ignored) {
            binderAvailable = false;
        }
        rejected = MacLandscapeCommandPolicy.rejectionReason(displayId,
                isVerifiedCoverTarget(displayId), binderAvailable, safeShizukuUid(), safePermissionValue());
        if (rejected != null) {
            MacLandscapeDiagnostics.record(app, "Shizuku newProcess fallback blocked at execution boundary op="
                    + operation + " display=" + displayId + " reason=" + rejected);
            return new ShellResult(-1, "", "", false, "fallback blocked before process start: " + rejected,
                    safeShizukuUid());
        }
        MacLandscapeDiagnostics.record(app, "Shizuku newProcess fallback begin op=" + operation
                + " argv=" + Arrays.toString(argv) + " uid=" + safeShizukuUid() + " cause=" + cause);
        java.lang.Process process = null;
        FutureTask<String> stdoutTask = null;
        FutureTask<String> stderrTask = null;
        try {
            Method newProcess = Shizuku.class.getDeclaredMethod("newProcess",
                    String[].class, String[].class, String.class);
            newProcess.setAccessible(true);
            Object value = newProcess.invoke(null, new Object[]{argv, null, null});
            if (!(value instanceof java.lang.Process)) {
                return new ShellResult(-1, "", "", false, "Shizuku newProcess returned an unexpected object",
                        safeShizukuUid());
            }
            process = (java.lang.Process) value;
            final java.lang.Process running = process;
            stdoutTask = new FutureTask<>(() -> readBounded(running.getInputStream()));
            stderrTask = new FutureTask<>(() -> readBounded(running.getErrorStream()));
            Thread stdoutReader = new Thread(stdoutTask, "idroid-wm-fallback-stdout");
            Thread stderrReader = new Thread(stderrTask, "idroid-wm-fallback-stderr");
            stdoutReader.setDaemon(true);
            stderrReader.setDaemon(true);
            stdoutReader.start();
            stderrReader.start();
            if (!process.waitFor(COMMAND_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                process.destroyForcibly();
                return new ShellResult(-1, getOutput(stdoutTask), getOutput(stderrTask), true,
                        "Shizuku newProcess timed out after " + COMMAND_TIMEOUT_MS + " ms", safeShizukuUid());
            }
            return new ShellResult(process.exitValue(), getOutput(stdoutTask), getOutput(stderrTask), false,
                    "", safeShizukuUid());
        } catch (Throwable t) {
            if (process != null) process.destroyForcibly();
            Throwable causeException = t instanceof java.lang.reflect.InvocationTargetException
                    && t.getCause() != null ? t.getCause() : t;
            return new ShellResult(-1, getOutput(stdoutTask), getOutput(stderrTask), false,
                    "Shizuku newProcess fallback failed: " + describeThrowable(causeException), safeShizukuUid());
        }
    }

    private static String readBounded(InputStream input) throws IOException {
        java.io.ByteArrayOutputStream output = new java.io.ByteArrayOutputStream();
        byte[] buffer = new byte[1024];
        int count;
        while ((count = input.read(buffer)) != -1) {
            int remaining = 8192 - output.size();
            if (remaining > 0) output.write(buffer, 0, Math.min(count, remaining));
        }
        return new String(output.toByteArray(), StandardCharsets.UTF_8).trim();
    }

    private static String getOutput(FutureTask<String> task) {
        if (task == null) return "";
        try {
            return task.get(2, TimeUnit.SECONDS);
        } catch (Exception e) {
            return "<output read failed: " + e.getClass().getSimpleName() + ">";
        }
    }

    private IBinder awaitUserService() throws Exception {
        if (!ensureShizukuPermission()) return null;
        CountDownLatch ready;
        boolean startBinding = false;
        synchronized (serviceLock) {
            if (userServiceBinder != null && userServiceBinder.isBinderAlive()) return userServiceBinder;
            if (!userServiceBinding) {
                serviceReady = new CountDownLatch(1);
                userServiceBinding = true;
                startBinding = true;
            }
            ready = serviceReady;
        }
        if (startBinding) {
            try {
                MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_binding);
                MacLandscapeDiagnostics.record(app, "UserService bind begin; shizukuUid=" + safeShizukuUid()
                        + " serverVersion=" + safeShizukuVersion() + " processSuffix=mac-landscape");
                Log.i(TAG, "mac-rotation UserService bind request; shizukuUid=" + safeShizukuUid()
                        + " serverVersion=" + Shizuku.getVersion() + " processSuffix=mac-landscape");
                Shizuku.bindUserService(userServiceArgs, userServiceConnection);
                MacLandscapeDiagnostics.record(app, "UserService bind request returned; awaiting onServiceConnected callback");
                Log.i(TAG, "mac-rotation UserService bind request returned; awaiting connection callback");
            } catch (Throwable t) {
                MacLandscapeDiagnostics.record(app, "UserService bind failed: " + describeThrowable(t));
                Log.w(TAG, "mac-rotation Shizuku bindUserService failed; shizukuUid="
                        + safeShizukuUid() + " serverVersion=" + Shizuku.getVersion(), t);
                synchronized (serviceLock) {
                    userServiceBinding = false;
                    serviceReady.countDown();
                }
                MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_bind_failed);
                userServiceUnavailable = true;
                throw new IllegalStateException("Shizuku UserService bind failed", t);
            }
        }
        if (!ready.await(SERVICE_TIMEOUT_SECONDS, TimeUnit.SECONDS)) {
            MacLandscapeDiagnostics.record(app, "UserService callback wait timed out after "
                    + SERVICE_TIMEOUT_SECONDS + "s; beginning peekUserService");
            int runningVersion = peekUserServiceAfterTimeout();
            if (runningVersion >= 0) ready.await(2, TimeUnit.SECONDS);
            boolean cleared = false;
            synchronized (serviceLock) {
                IBinder connected = userServiceBinder;
                if (connected != null && connected.isBinderAlive()) return connected;
                userServiceUnavailable = true;
                if (MacLandscapeBindingState.shouldClearTimedOutBinding(serviceReady == ready, false)) {
                    userServiceBinding = false;
                    cleared = true;
                }
            }
            Log.w(TAG, "mac-rotation UserService connection timeout; peekVersion=" + runningVersion
                    + " bindingStateCleared=" + cleared + " serverVersion=" + safeShizukuVersion());
            MacLandscapeDiagnostics.record(app, "UserService callback timeout final; peekVersion=" + runningVersion
                    + " bindingStateCleared=" + cleared + " serverVersion=" + safeShizukuVersion());
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_timed_out);
            throw new IllegalStateException("Shizuku UserService connection timeout");
        }
        synchronized (serviceLock) {
            if (userServiceBinder == null || !userServiceBinder.isBinderAlive()) {
                userServiceBinding = false;
                MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_disconnected);
                throw new IllegalStateException("Shizuku UserService did not connect");
            }
            return userServiceBinder;
        }
    }

    private int peekUserServiceAfterTimeout() {
        try {
            if (!Shizuku.pingBinder()) {
                MacLandscapeDiagnostics.record(app, "peekUserService skipped: Shizuku binder unavailable; result=-2");
                return -2;
            }
            MacLandscapeDiagnostics.record(app, "peekUserService begin after bind timeout");
            int version = Shizuku.peekUserService(userServiceArgs, userServiceConnection);
            MacLandscapeDiagnostics.record(app, "peekUserService returned runningVersion=" + version);
            Log.i(TAG, "mac-rotation UserService peek after timeout; runningVersion=" + version);
            return version;
        } catch (Throwable t) {
            MacLandscapeDiagnostics.record(app, "peekUserService failed: " + describeThrowable(t));
            Log.w(TAG, "mac-rotation UserService peek after timeout failed", t);
            return -2;
        }
    }

    private int safeShizukuVersion() {
        try {
            return Shizuku.pingBinder() ? Shizuku.getVersion() : -1;
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private int safePermissionValue() {
        try {
            return Shizuku.pingBinder() ? Shizuku.checkSelfPermission() : Integer.MIN_VALUE;
        } catch (Throwable ignored) {
            return Integer.MIN_VALUE;
        }
    }

    private void recordUserServiceServerStart(IBinder service) {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(MacLandscapeUserService.DESCRIPTOR);
            if (!service.transact(MacLandscapeUserService.TRANSACTION_STATUS, data, reply, 0)) {
                MacLandscapeDiagnostics.record(app, "UserService server start status query transact returned false");
                return;
            }
            reply.readException();
            int uid = reply.readInt();
            int pid = reply.readInt();
            long startedWallMillis = reply.readLong();
            long startedElapsedMillis = reply.readLong();
            MacLandscapeDiagnostics.record(app, "UserService server start observed by client; uid=" + uid
                    + " pid=" + pid + " startedWallMillis=" + startedWallMillis
                    + " startedElapsedMillis=" + startedElapsedMillis
                    + " expectedShellUid=" + EXPECTED_SHIZUKU_UID);
        } catch (Throwable t) {
            MacLandscapeDiagnostics.record(app, "UserService server start status query failed: " + describeThrowable(t));
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    private boolean ensureShizukuPermission() {
        try {
            if (!Shizuku.pingBinder()) {
                requestShizukuStartup();
                lastCommandSummary = "Shizuku is not running; start it in wireless debugging mode";
                MacLandscapeDiagnostics.record(app, "UserService bind blocked: Shizuku binder unavailable");
                return false;
            }
            int shizukuUid = Shizuku.getUid();
            if (shizukuUid != EXPECTED_SHIZUKU_UID) {
                lastCommandSummary = "Shizuku UID=" + shizukuUid
                        + "; expected shell UID 2000 from wireless debugging";
                MacLandscapeDiagnostics.record(app, "UserService bind blocked: unexpected Shizuku UID=" + shizukuUid
                        + "; expected=" + EXPECTED_SHIZUKU_UID);
                return false;
            }
            int permission = Shizuku.checkSelfPermission();
            MacLandscapeDiagnostics.record(app, "checkSelfPermission() raw=" + permission + " ("
                    + (permission == PackageManager.PERMISSION_GRANTED ? "GRANTED" : "DENIED")
                    + "); Shizuku UID=" + shizukuUid);
            if (permission != PackageManager.PERMISSION_GRANTED) {
                lastCommandSummary = "iDroid Shizuku permission not confirmed; tap Request Shizuku authorization in Settings";
                MacLandscapeDiagnostics.record(app, "UserService bind blocked: permission not confirmed; no bindUserService call");
                return false;
            }
            MacLandscapeDiagnostics.record(app, "Shizuku permission confirmed; UserService bind may proceed");
            return true;
        } catch (Throwable t) {
            lastCommandSummary = "Shizuku status check failed: " + t.getClass().getSimpleName()
                    + ": " + t.getMessage();
            MacLandscapeDiagnostics.record(app, "UserService bind blocked: permission check threw " + describeThrowable(t));
            return false;
        }
    }

    private void requestShizukuStartup() {
        if (managerOpenRequested || closed) return;
        managerOpenRequested = true;
        main.post(() -> {
            if (closed) return;
            boolean opened = HostPrivilege.requestShizukuOrOpenManager(app);
            Log.i(TAG, "mac-rotation Shizuku startup help opened=" + opened);
            if (!opened) reportFailure("Shizuku is not running; start wireless debugging Shizuku first");
        });
    }

    private int safeShizukuUid() {
        try {
            return Shizuku.pingBinder() ? Shizuku.getUid() : -1;
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private void unbindUserService() {
        try {
            IBinder binder;
            boolean shouldUnbind;
            synchronized (serviceLock) {
                binder = userServiceBinder;
                shouldUnbind = userServiceBinding || binder != null;
            }
            if (!shouldUnbind) {
                MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_idle);
                return;
            }
            if (binder != null && binder.isBinderAlive()) {
                Parcel data = Parcel.obtain();
                Parcel reply = Parcel.obtain();
                try {
                    data.writeInterfaceToken(MacLandscapeUserService.DESCRIPTOR);
                    MacLandscapeDiagnostics.record(app, "UserService server exit request begin before unbind");
                    if (binder.transact(MacLandscapeUserService.TRANSACTION_EXIT, data, reply, 0)) {
                        reply.readException();
                        int uid = reply.readInt();
                        int pid = reply.readInt();
                        MacLandscapeDiagnostics.record(app, "UserService server exit request acknowledged before unbind"
                                + "; serverUid=" + uid + " serverPid=" + pid);
                    } else {
                        MacLandscapeDiagnostics.record(app, "UserService server exit request transact returned false");
                    }
                } catch (Throwable t) {
                    MacLandscapeDiagnostics.record(app, "UserService server exit request failed: " + describeThrowable(t));
                } finally {
                    reply.recycle();
                    data.recycle();
                }
            }
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_unbinding);
            MacLandscapeDiagnostics.record(app, "Shizuku.unbindUserService begin remove=true");
            Shizuku.unbindUserService(userServiceArgs, userServiceConnection, true);
            MacLandscapeDiagnostics.record(app, "Shizuku.unbindUserService returned");
            MacLandscapeDiagnostics.updateUserServiceStatus(app, R.string.mac_desktop_shizuku_userservice_idle);
            synchronized (serviceLock) {
                userServiceBinder = null;
                userServiceBinding = false;
            }
        } catch (Throwable t) {
            Log.w(TAG, "mac-rotation UserService unbind failed", t);
        }
    }

    private static String describe(ShellResult result) {
        return "exit=" + result.exitCode + " timedOut=" + result.timedOut
                + " stdout=" + quote(result.stdout) + " stderr=" + quote(result.stderr)
                + (result.error.isEmpty() ? "" : " error=" + quote(result.error));
    }

    private static String describeThrowable(Throwable throwable) {
        StringBuilder text = new StringBuilder();
        Throwable current = throwable;
        int depth = 0;
        while (current != null && depth++ < 8) {
            if (text.length() > 0) text.append(" <- ");
            text.append(current.getClass().getSimpleName());
            String message = current.getMessage();
            if (message != null && !message.isEmpty()) text.append(": ").append(message);
            current = current.getCause();
        }
        if (current != null) text.append(" <- …");
        return text.toString();
    }

    private static String quote(String value) {
        if (value == null || value.isEmpty()) return "\"\"";
        String text = value.replace("\n", "\\n").replace("\r", "\\r");
        if (text.length() > 1200) text = text.substring(0, 1200) + "…";
        return "\"" + text + "\"";
    }

    private static String parseUserRotation(String output) {
        if (output == null) return null;
        String line = output.trim();
        if ("free".equals(line)) return "free";
        if (line.matches("lock\\s+[0-3]")) {
            int split = line.indexOf(' ');
            return "lock " + line.substring(split + 1).trim();
        }
        return null;
    }

    private static boolean isValidUserRotation(String value) {
        return "free".equals(value) || (value != null && value.matches("lock [0-3]"));
    }

    private void reportFailure(String operation) {
        String detail = operation + "; last=" + lastCommandSummary + "; trigger=" + triggerContext;
        Log.w(TAG, "macOS cover-display rotation failed: " + detail);
        if (errorReported) return;
        errorReported = true;
        if (errors != null && !closed) {
            String visible = detail.length() > 260 ? detail.substring(0, 257) + "…" : detail;
            main.post(() -> errors.onFailure(visible));
        }
    }

    private static final class ShellResult {
        final int exitCode;
        final String stdout;
        final String stderr;
        final boolean timedOut;
        final String error;
        final int userServiceUid;

        ShellResult(int code, String out, String err, boolean timeout, String failure, int uid) {
            exitCode = code;
            stdout = out == null ? "" : out;
            stderr = err == null ? "" : err;
            timedOut = timeout;
            error = failure == null ? "" : failure;
            userServiceUid = uid;
        }

        boolean ok() {
            return exitCode == 0 && !timedOut && error.isEmpty();
        }
    }
}
