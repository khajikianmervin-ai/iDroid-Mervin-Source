// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.charset.StandardCharsets;
import java.util.function.BooleanSupplier;

/** Timing and wire format for the foreground scanner. */
final class BluetoothDiscovery {
    static final int SCAN_MS = 10_000;

    // bluetoothd reprograms the same LE scan at boot and periodically when
    // idle. Only a request following panel input can start a scan. Consume
    // that input once, even if the guest immediately changes its filters.
    private long interaction, sequence, consumed;
    // Allow a scan in Settings followed immediately by a scan in an app.
    // Each of three slots can be used once per rolling thirty seconds.
    private final long[] available = new long[3];
    private int next;

    synchronized void input(long now) {
        interaction = now;
        ++sequence;
    }

    synchronized void pause() {
        consumed = sequence;
    }

    // Snapshot eligibility before waiting for a stable scan. A second tap
    // during that wait belongs to the next request, even in the same ms.
    static final class Request {
        private final long time, input;

        private Request(long time, long input) {
            this.time = time;
            this.input = input;
        }

        boolean hasInput() { return input != 0; }
    }

    synchronized Request request(long now) {
        boolean recent = sequence > consumed && now >= interaction && now - interaction <= 2000;
        return new Request(now, recent ? sequence : 0);
    }

    synchronized boolean consume(Request request) {
        if (request.input <= consumed) return false;
        consumed = request.input;
        return true;
    }

    // Serialize starts across panel sessions without holding the lock used
    // by input and pause on the UI thread during the Android service call.
    boolean tryStart(long now, BooleanSupplier start) {
        synchronized (available) {
            if (now < available[next] || !start.getAsBoolean()) return false;
            available[next] = now + 30_000;
            next = (next + 1) % available.length;
            return true;
        }
    }

    // LE startScan has no synchronous acceptance result.
    boolean reserve(Request request) {
        return consume(request) && tryStart(request.time, () -> true);
    }

    // One SOCK_SEQPACKET record. Six address bytes in network order,
    // address type, connectable, signed dBm, then up to two 31-byte PDUs.
    static byte[] record(byte[] address, int addressType, boolean connectable, int rssi, byte[] ad) {
        if (address == null || address.length != 6 || (addressType != 0 && addressType != 1)
                || rssi < -127 || (rssi > 20 && rssi != 127)
                || ad == null || ad.length == 0 || ad.length > 62) return null;
        byte[] packet = new byte[9 + ad.length];
        System.arraycopy(address, 0, packet, 0, 6);
        packet[6] = (byte) addressType;
        packet[7] = (byte) (connectable ? 1 : 0);
        packet[8] = (byte) rssi;
        System.arraycopy(ad, 0, packet, 9, ad.length);
        return packet;
    }

    // A Classic record contains the address, little-endian Class of Device,
    // signed dBm and the UTF-8 remote name (Bluetooth Core Vol 3 C, 3.2.2).
    static byte[] accessory(byte[] address, int deviceClass, int rssi, String name) {
        if (address == null || address.length != 6 || (deviceClass & 0xff000003) != 0
                || rssi < -127 || rssi > 20
                || name == null || name.length() > 248 || name.trim().isEmpty()) return null;
        for (int i = 0; i < name.length(); i++) {
            if (Character.isISOControl(name.charAt(i))) return null;
        }
        byte[] utf8 = name.getBytes(StandardCharsets.UTF_8);
        if (utf8.length > 248) return null;
        byte[] packet = new byte[10 + utf8.length];
        System.arraycopy(address, 0, packet, 0, 6);
        packet[6] = (byte) deviceClass;
        packet[7] = (byte) (deviceClass >> 8);
        packet[8] = (byte) (deviceClass >> 16);
        packet[9] = (byte) rssi;
        System.arraycopy(utf8, 0, packet, 10, utf8.length);
        return packet;
    }
}
