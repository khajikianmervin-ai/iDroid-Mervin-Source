// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

/**
 * Shizuku UserService endpoint. The service process inherits Shizuku's privileged identity
 * (UID 2000 for wireless-debugging Shizuku); commands are passed as argv, never shell text.
 */
public final class MacLandscapeUserService extends Binder {
    private static final String TAG = "iDroid";
    static final String DESCRIPTOR = "dev.idroid.panel.IMacLandscapeUserService";
    static final int TRANSACTION_EXEC = IBinder.FIRST_CALL_TRANSACTION;
    static final int TRANSACTION_STATUS = IBinder.FIRST_CALL_TRANSACTION + 1;
    static final int TRANSACTION_EXIT = IBinder.FIRST_CALL_TRANSACTION + 2;
    private static final int MAX_OUTPUT_BYTES = 8192;
    private final long serverStartedWallMillis = System.currentTimeMillis();
    private final long serverStartedElapsedMillis = SystemClock.elapsedRealtime();

    public MacLandscapeUserService() {
        super();
        Log.i(TAG, "mac-rotation UserService server start; uid=" + Process.myUid()
                + " pid=" + Process.myPid() + " startedWallMillis=" + serverStartedWallMillis
                + " startedElapsedMillis=" + serverStartedElapsedMillis);
        try {
            Runtime.getRuntime().addShutdownHook(new Thread(() -> Log.i(TAG,
                    "mac-rotation UserService server exit shutdownHook; uid=" + Process.myUid()
                            + " pid=" + Process.myPid()), "idroid-mac-landscape-exit"));
        } catch (Throwable t) {
            Log.w(TAG, "mac-rotation UserService server exit shutdown hook unavailable", t);
        }
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code == IBinder.INTERFACE_TRANSACTION) {
            if (reply != null) reply.writeString(DESCRIPTOR);
            return true;
        }
        if (code == TRANSACTION_STATUS) {
            data.enforceInterface(DESCRIPTOR);
            reply.writeNoException();
            reply.writeInt(Process.myUid());
            reply.writeInt(Process.myPid());
            reply.writeLong(serverStartedWallMillis);
            reply.writeLong(serverStartedElapsedMillis);
            return true;
        }
        if (code == TRANSACTION_EXIT) {
            data.enforceInterface(DESCRIPTOR);
            Log.i(TAG, "mac-rotation UserService server exit requested; uid=" + Process.myUid()
                    + " pid=" + Process.myPid());
            reply.writeNoException();
            reply.writeInt(Process.myUid());
            reply.writeInt(Process.myPid());
            return true;
        }
        if (code == TRANSACTION_EXEC) {
            data.enforceInterface(DESCRIPTOR);
            String[] argv = data.createStringArray();
            int timeoutMs = data.readInt();
            ExecResult result = execute(argv, timeoutMs);
            reply.writeNoException();
            reply.writeInt(result.exitCode);
            reply.writeString(result.stdout);
            reply.writeString(result.stderr);
            reply.writeInt(result.timedOut ? 1 : 0);
            reply.writeString(result.error);
            reply.writeInt(Process.myUid());
            return true;
        }
        return super.onTransact(code, data, reply, flags);
    }

    private static ExecResult execute(String[] argv, int timeoutMs) {
        if (Process.myUid() != 2000) {
            return new ExecResult(-1, "", "", false,
                    "UserService UID=" + Process.myUid() + "; expected shell UID 2000");
        }
        String invalid = validateCommand(argv, timeoutMs);
        if (invalid != null) return new ExecResult(-1, "", "", false, invalid);
        java.lang.Process process = null;
        FutureTask<String> stdoutTask = null;
        FutureTask<String> stderrTask = null;
        try {
            process = new ProcessBuilder(argv).start();
            final java.lang.Process running = process;
            stdoutTask = new FutureTask<>(() -> readBounded(running.getInputStream()));
            stderrTask = new FutureTask<>(() -> readBounded(running.getErrorStream()));
            Thread stdoutReader = new Thread(stdoutTask, "idroid-wm-stdout");
            Thread stderrReader = new Thread(stderrTask, "idroid-wm-stderr");
            stdoutReader.setDaemon(true);
            stderrReader.setDaemon(true);
            stdoutReader.start();
            stderrReader.start();

            if (!process.waitFor(Math.max(1000, timeoutMs), TimeUnit.MILLISECONDS)) {
                process.destroyForcibly();
                return new ExecResult(-1, getOutput(stdoutTask), getOutput(stderrTask), true,
                        "command timed out after " + timeoutMs + " ms");
            }
            return new ExecResult(process.exitValue(), getOutput(stdoutTask), getOutput(stderrTask), false, "");
        } catch (IOException e) {
            if (process != null) process.destroyForcibly();
            return new ExecResult(-1, getOutput(stdoutTask), getOutput(stderrTask), false,
                    e.getClass().getSimpleName() + ": " + e.getMessage());
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            if (process != null) process.destroyForcibly();
            return new ExecResult(-1, getOutput(stdoutTask), getOutput(stderrTask), false, "interrupted");
        }
    }

    /** Accept only the wm user-rotation grammar used by MacLandscapeEnforcer. */
    private static String validateCommand(String[] argv, int timeoutMs) {
        if (argv == null || argv.length < 4 || argv.length > 6) return "invalid argv length";
        if (!"/system/bin/wm".equals(argv[0]) || !"user-rotation".equals(argv[1])
                || !"-d".equals(argv[2])) return "command is not wm user-rotation";
        try {
            int displayId = Integer.parseInt(argv[3]);
            if (displayId < 0 || displayId > 32767) return "display id out of range";
        } catch (NumberFormatException e) {
            return "invalid display id";
        }
        if (argv.length == 4) {
            // Query the existing policy.
        } else if (argv.length == 5 && "free".equals(argv[4])) {
            // Restore the unlocked rotation policy.
        } else if (argv.length == 6 && "lock".equals(argv[4])
                && argv[5] != null && argv[5].matches("[0-3]")) {
            // Lock to one of Android's four rotation values.
        } else {
            return "unsupported user-rotation arguments";
        }
        if (timeoutMs < 1000 || timeoutMs > 10000) return "timeout out of range";
        return null;
    }

    private static String getOutput(FutureTask<String> task) {
        if (task == null) return "";
        try {
            return task.get(2, TimeUnit.SECONDS);
        } catch (Exception e) {
            return "<output read failed: " + e.getClass().getSimpleName() + ">";
        }
    }

    private static String readBounded(InputStream input) throws IOException {
        ByteArrayOutputStream output = new ByteArrayOutputStream();
        byte[] buffer = new byte[1024];
        int count;
        while ((count = input.read(buffer)) != -1) {
            int remaining = MAX_OUTPUT_BYTES - output.size();
            if (remaining > 0) output.write(buffer, 0, Math.min(count, remaining));
        }
        String text = new String(output.toByteArray(), StandardCharsets.UTF_8).trim();
        return text;
    }

    private static final class ExecResult {
        final int exitCode;
        final String stdout;
        final String stderr;
        final boolean timedOut;
        final String error;

        ExecResult(int code, String out, String err, boolean timeout, String failure) {
            exitCode = code;
            stdout = out;
            stderr = err;
            timedOut = timeout;
            error = failure;
        }
    }
}
