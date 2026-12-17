// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.MacAddress;
import android.os.Build;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.system.StructStat;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;

/** Foreground BLE discovery only. No commands go to Android's controller. */
final class BluetoothLink {
    private static final String TAG = "iDroidBluetooth";
    // The rate limit survives a temporary loss of focus.
    private static final BluetoothDiscovery discovery = new BluetoothDiscovery();

    static File path(Context c) {
        return new File(Device.PHONE.home(c), "discovery.sock");
    }

    static boolean supported(Context c) {
        // Require a separate Nearby devices grant, even with Location permission.
        return Build.VERSION.SDK_INT >= 31
                && c.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE);
    }

    static boolean permitted(Context c) {
        return supported(c)
                && c.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED
                && c.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    static BluetoothAdapter adapter(Context c) {
        if (!permitted(c)) return null;
        try {
            BluetoothManager manager = c.getSystemService(BluetoothManager.class);
            return manager == null ? null : manager.getAdapter();
        } catch (RuntimeException e) {
            return null;
        }
    }

    static BluetoothLeScanner scanner(Context c) {
        try {
            BluetoothAdapter adapter = adapter(c);
            return adapter != null && adapter.isEnabled() ? adapter.getBluetoothLeScanner() : null;
        } catch (RuntimeException e) {
            return null;  // permission revoked, or the Bluetooth service stopped
        }
    }

    static BluetoothLink open(Activity c, Runnable powerOn, Runnable reconcile) {
        if (!supported(c) || Device.current(c) != Device.PHONE) return null;
        try {
            return new BluetoothLink(c, powerOn, reconcile);
        } catch (ErrnoException | IOException | RuntimeException e) {
            Log.w(TAG, "BLE link unavailable");
            return null;
        }
    }

    private final Activity activity;
    private final Runnable powerOn, reconcile;
    private final LocalSocket bound = new LocalSocket(LocalSocket.SOCKET_SEQPACKET);
    private final LocalServerSocket listener;
    private volatile boolean closed;
    private LocalSocket current;
    private boolean awaitingAccess;

    private BluetoothLink(Activity activity, Runnable powerOn, Runnable reconcile) throws IOException, ErrnoException {
        this.activity = activity;
        this.powerOn = powerOn;
        this.reconcile = reconcile;
        File path = path(activity);
        try {
            StructStat st = Os.lstat(path.getPath());
            if (!OsConstants.S_ISSOCK(st.st_mode) || st.st_uid != android.os.Process.myUid() || !path.delete())
                throw new IOException("Socket in use");
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) throw e;
        }
        try {
            bound.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            listener = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException | RuntimeException e) {
            bound.close();
            throw e;
        }
        new Thread(this::serve, "ble-discovery").start();
    }

    private static void shutdown(FileDescriptor fd) {
        if (fd == null) return;
        try { Os.shutdown(fd, OsConstants.SHUT_RDWR); } catch (ErrnoException ignored) { }
    }

    synchronized void close() {
        closed = true;
        discovery.pause();
        notifyAll();
        shutdown(bound.getFileDescriptor());
        if (current != null) shutdown(current.getFileDescriptor());
    }

    void input() {
        discovery.input(SystemClock.elapsedRealtime());
    }

    // Let the controller queue its scan while Android asks for access.
    // The socket worker remains idle until the panel has focus again.
    synchronized void accessResult(boolean allowed) {
        if (!awaitingAccess || closed) return;
        if (allowed) input();
        else discovery.pause();
        awaitingAccess = false;
        notifyAll();
    }

    private void requestAccess() {
        synchronized (this) {
            if (closed) return;
            awaitingAccess = true;
        }
        activity.runOnUiThread(() -> { if (!closed) powerOn.run(); });
        synchronized (this) {
            while (!closed && awaitingAccess) {
                try { wait(); }
                catch (InterruptedException e) { close(); Thread.currentThread().interrupt(); }
            }
        }
    }

    private void serve() {
        try {
            while (!closed) {
                LocalSocket accepted = listener.accept();
                try (LocalSocket peer = accepted) {
                    synchronized (this) {
                        if (closed) break;
                        current = peer;
                    }
                    if (peer.getPeerCredentials().getUid() == android.os.Process.myUid())
                        handle(peer.getFileDescriptor());
                } catch (ErrnoException | IOException | RuntimeException e) {
                    if (!closed) Log.w(TAG, "BLE scan unavailable");
                } finally {
                    synchronized (this) { current = null; }
                }
            }
        } catch (IOException e) {
            if (!closed) Log.w(TAG, "BLE link closed");
        } finally {
            try { listener.close(); } catch (IOException ignored) { }
            try { bound.close(); } catch (IOException ignored) { }
        }
    }

    private void handle(FileDescriptor fd) throws ErrnoException, IOException {
        BluetoothDiscovery.Request request = discovery.request(SystemClock.elapsedRealtime());
        if (!HomeReady.isSince(activity, 0)) return;
        StructPollfd p = new StructPollfd();
        p.fd = fd;
        p.events = (short) OsConstants.POLLIN;
        StructPollfd[] fds = {p};
        Os.fcntlInt(fd, OsConstants.F_SETFL, OsConstants.O_NONBLOCK);
        // Only an opening controller sends 'P'. A scan is a connection held
        // open with no input. Discard short filter changes without a prompt.
        if (Os.poll(fds, 350) != 0) {
            byte[] msg = new byte[2];
            if (!closed && (p.revents & OsConstants.POLLIN) != 0
                    && Os.read(fd, msg, 0, msg.length) == 1 && msg[0] == 'P'
                    && scanner(activity) == null) {
                if (request.hasInput()) {
                    requestAccess();
                } else {
                    // A late controller open cannot prompt. Recheck on the UI
                    // thread so iOS does not stay on without radio access.
                    activity.runOnUiThread(() -> { if (!closed) reconcile.run(); });
                }
            }
            return;
        }
        if (closed || !discovery.reserve(request)) return;
        BluetoothLeScanner scanner = scanner(activity);
        if (scanner == null || closed) return;
        class Reports extends ScanCallback {
            volatile boolean stopped;

            @Override public void onScanFailed(int error) {
                if (closed || stopped) return;
                Log.w(TAG, "BLE scan failed " + error);
                shutdown(fd);
            }

            @Override public void onScanResult(int type, ScanResult result) {
                if (closed || stopped) return;
                try {
                    ScanRecord record = result.getScanRecord();
                    BluetoothDevice device = result.getDevice();
                    if (record == null || device == null) return;
                    // Android 12-14 has no public address type. For discovery
                    // only, use the public-address encoding on those releases.
                    int addressType = Build.VERSION.SDK_INT >= 35 ? device.getAddressType() : 0;
                    byte[] packet = BluetoothDiscovery.record(MacAddress.fromString(device.getAddress()).toByteArray(),
                            addressType, result.isConnectable(), result.getRssi(), record.getBytes());
                    if (packet != null) Os.write(fd, packet, 0, packet.length);
                } catch (ErrnoException | IOException | RuntimeException ignored) {
                    // A late callback or a full socket drops this record. Never log device data.
                }
            }
        }
        Reports callback = new Reports();
        long end = SystemClock.elapsedRealtime() + BluetoothDiscovery.SCAN_MS;
        try {
            scanner.startScan(callback);
            long left = end - SystemClock.elapsedRealtime();
            if (left > 0 && !closed) Os.poll(fds, (int) left);
        } finally {
            callback.stopped = true;
            scanner.stopScan(callback);
        }
    }
}
