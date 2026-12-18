// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTimestamp;
import android.media.AudioTrack;
import android.os.Build;
import android.os.Process;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's audio link (kernel/hostlink.h): what the phone's speaker
 * plays, played on this device. The link is up once the phone's audio server is, and sends
 * samples only while something plays there. Reconnects for as long as it runs.
 *
 * The AudioTrack is stopped while silent so AudioFlinger does not starve
 * and accumulate idle underruns, uses low-latency mode with a compact jitter buffer, and
 * publishes its live output latency so HapticLink can align concurrent haptics with the
 * acoustic output.
 */
final class AudioLink {
    private static final String TAG = "iDroidAudio";
    private static final int FORMAT = 0x55414449;  // 'IDAU'
    /** Silence after the last received PCM chunk before stopping the track to avoid underruns. */
    private static final int IDLE_MS = 50;
    /** Target jitter cushion ahead of the playback head: absorbs a 21.3 ms guest IO cycle. */
    private static final int TARGET_MS = 25;
    /** Requested track capacity, subject to Android's minimum. */
    private static final int BUFFER_MS = 60;
    /** Discard oldest queued stream frames if total lag exceeds this threshold. */
    private static final int MAX_LAG_MS = 120;
    /** Upper bound on reported audio-to-haptic sync delay. */
    private static final int MAX_SYNC_MS = 250;
    /** Conservative initial HAL output latency estimate until AudioTrack.getTimestamp locks in. */
    private static final int DEFAULT_HAL_MS = 25;

    private volatile boolean running = true;
    private boolean started;
    private File path;
    private volatile HostSocket socket;
    private Thread thread;
    private android.content.Context app;
    private volatile int latencyMs;
    // The UI can select an output while the audio thread opens or replaces its track.
    // Guard the reference and every UI access through it against release().
    private AudioTrack routingTrack;
    private static final SessionAudioOutput SESSION_OUTPUT = new SessionAudioOutput();
    private static boolean observingOutputs;
    private AudioManager outputs;
    private SessionAudioOutput.Selection outputSelection = new SessionAudioOutput.Selection();
    private volatile boolean reprimeForOutput;

    synchronized AudioDeviceInfo preferredOutput() {
        int selected = outputSelection.get();
        if (selected == SessionAudioOutput.Selection.DEFAULT || outputs == null) return null;
        for (AudioDeviceInfo output : outputs.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
            if (output.getId() == selected && output.isSink()) return output;
        }
        outputSelection.clearIf(selected);
        return null;
    }

    // The listener belongs to the app's audio manager, not to the transient panel link.
    private static synchronized void observeOutputs(AudioManager manager) {
        if (observingOutputs) return;
        manager.registerAudioDeviceCallback(new AudioDeviceCallback() {
            @Override public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
                for (AudioDeviceInfo output : removed)
                    if (output.isSink()) SESSION_OUTPUT.removed(output.getId());
            }
        }, null);
        observingOutputs = true;
    }

    synchronized AudioDeviceInfo routedOutput() {
        return routingTrack == null ? null : routingTrack.getRoutedDevice();
    }

    synchronized boolean usesAutomaticOutput() {
        return outputSelection.isAutomatic();
    }

    synchronized boolean preferOutput(AudioDeviceInfo output) {
        if (!running || outputs == null || (output != null && !output.isSink())) return false;
        int selected = output == null ? SessionAudioOutput.Selection.DEFAULT : output.getId();
        if (selected == outputSelection.get() && !outputSelection.isAutomatic()) return true;
        outputSelection.set(selected);
        reprimeForOutput = routingTrack != null;
        return true;
    }

    private synchronized boolean takeOutputReprime() {
        boolean requested = reprimeForOutput;
        reprimeForOutput = false;
        return requested;
    }

    private static boolean setTrackOutput(AudioTrack track, AudioDeviceInfo output) {
        try {
            return track.setPreferredDevice(output);
        } catch (IllegalStateException | IllegalArgumentException | SecurityException | UnsupportedOperationException ignored) {
            return false;
        }
    }

    private synchronized AudioTrack openTrack(int rate, int mask, int bufferBytes) throws IOException {
        if (!running) throw new IOException("audio link stopped");
        AudioDeviceInfo selected = preferredOutput();
        AudioDeviceInfo preferredOutput = selected != null ? selected : automaticOutput();
        // An OEM can pin a low-latency track to the system route. For an explicit
        // device prefer a normal media track, still scoped to iDroid alone.
        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setSampleRate(rate).setChannelMask(mask)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(bufferBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(selected == null && !systemAudioEffects()
                        ? AudioTrack.PERFORMANCE_MODE_LOW_LATENCY : AudioTrack.PERFORMANCE_MODE_NONE)
                .build();
        routingTrack = track;
        if (preferredOutput != null && !setTrackOutput(track, preferredOutput) && selected != null) {
            outputSelection.clearIf(selected.getId());
            AudioDeviceInfo fallback = automaticOutput();
            if (fallback != null && fallback.getId() != selected.getId()) setTrackOutput(track, fallback);
        }
        reprimeForOutput = false;
        return track;
    }

    private static int startThreshold(AudioTrack track, int rate, int bufferFrames) {
        int target = Math.min(rate * TARGET_MS / 1000, Math.max(1, bufferFrames / 2));
        // A short alert may never fill the whole track, the default streaming threshold.
        if (Build.VERSION.SDK_INT >= 31) track.setStartThresholdInFrames(target);
        return target;
    }

    /**
     * Current end-to-end speaker output latency in milliseconds while audio is actively playing,
     * or 0 while silent. Used by HapticLink to keep concurrent haptics aligned with sound.
     */
    int outputLatencyMs() {
        return latencyMs;
    }

    private AudioDeviceInfo headset;

    private AudioDeviceInfo automaticOutput() {
        return outputSelection.isAutomatic() ? headset : null;
    }

    private static int outputId(AudioDeviceInfo device) {
        return device == null ? SessionAudioOutput.Selection.DEFAULT : device.getId();
    }

    // The input-device and audio-device notifications can arrive in either order.
    // A controller route change reprimes only the host AudioTrack, never the guest socket.
    void devicesChanged(Context context) {
        if (!running) return;
        AudioDeviceInfo device = GamepadAudio.headset(context);
        synchronized (this) {
            if (!running) return;
            headset = device;
            AudioDeviceInfo selected = preferredOutput();
            AudioDeviceInfo desired = selected != null ? selected : automaticOutput();
            if (routingTrack != null && outputId(desired) != outputId(routingTrack.getPreferredDevice()))
                reprimeForOutput = true;
        }
    }

    /** Whether the user opted in to system audio effects (normal mixer) for guest audio. */
    private boolean systemAudioEffects() {
        return app != null && Device.current(app) == Device.PHONE
                && app.getSharedPreferences("panel", 0)
                .getBoolean(MainActivity.AUDIO_EFFECTS, false);
    }

    /** The socket a system serves the speaker on, beside the device's root (--audio-socket). */
    static File socketPath(android.content.Context c) {
        return new File(Kernel.home(c), "audio.sock");
    }

    synchronized void start(android.content.Context app, File path) {
        if (!running || started || path == null) return;
        this.app = app == null ? null : app.getApplicationContext();
        this.path = path;
        started = true;
        thread = new Thread(this::run, "audio-link");
        thread.start();
    }

    synchronized void start(android.content.Context app, File path, AudioManager manager, int generation) {
        if (!running || started || path == null) return;
        if (manager != null) {
            outputs = manager;
            outputSelection = SESSION_OUTPUT.forBoot(generation);
            observeOutputs(manager);
        }
        start(app, path);
    }

    void stop() {
        HostSocket s;
        Thread t;
        synchronized (this) {
            running = false;
            s = socket;
            t = thread;
        }
        latencyMs = 0;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (t != null) t.interrupt();
    }

    private static void raiseAudioPriority() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        } catch (SecurityException | IllegalArgumentException e) {
            try {
                Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO);
            } catch (SecurityException | IllegalArgumentException ignored) {
            }
        }
    }

    private void run() {
        raiseAudioPriority();
        byte[] header = new byte[16];
        AudioTimestamp ts = new AudioTimestamp();
        int attempt = 0;
        while (running) {
            AudioTrack track = null;
            try (HostSocket s = HostSocket.connect(path)) {
                synchronized (this) {
                    if (!running) break;
                    socket = s;
                }
                DataInputStream in = new DataInputStream(s.getInputStream());
                in.readFully(header);
                ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
                int magic = h.getInt(), rate = h.getInt(), channels = h.getInt(), bits = h.getInt();
                if (magic != FORMAT || bits != 16 || channels < 1 || channels > 2 || rate < 8000 || rate > 192000)
                    throw new IOException("unexpected format");
                int frame = channels * 2;
                int mask = channels == 1 ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
                int minBytes = AudioTrack.getMinBufferSize(rate, mask, AudioFormat.ENCODING_PCM_16BIT);
                if (minBytes <= 0) throw new IOException("AudioTrack.getMinBufferSize: " + minBytes);
                int bufBytes = Math.max(minBytes, rate * BUFFER_MS / 1000 * frame);
                bufBytes += (frame - bufBytes % frame) % frame;
                track = openTrack(rate, mask, bufBytes);
                int bufFrames = Math.max(1, track.getBufferSizeInFrames());
                int target = startThreshold(track, rate, bufFrames);
                // Reset retry backoff only after format validation and AudioTrack init succeed.
                attempt = 0;
                int maxLagBytes = Math.max(bufBytes, rate * MAX_LAG_MS / 1000 * frame);
                int keepBytes = (target + rate * 15 / 1000) * frame;
                byte[] buf = new byte[Math.max(frame, rate / 100 * frame)];  // up to 10 ms per read
                byte[] cushion = new byte[target * frame];
                int carry = 0;
                float level = 0;
                long written = 0;
                long played = 0;
                int lastHead = 0;
                int playing = rate;
                boolean rateAdjustable = true;
                boolean trackActive = false;
                long drainDeadline = 0;
                int halLatencyMs = DEFAULT_HAL_MS;
                while (running) {
                    if (trackActive && carry == 0) {
                        int avail = in.available();
                        int head = track.getPlaybackHeadPosition();
                        int delta = head - lastHead;
                        if (delta > 0) {
                            played += delta;
                            lastHead = head;
                        }
                        long aheadFrames = written - played;
                        long totalLagBytes = Math.max(0L, aheadFrames) * frame + avail;
                        if (totalLagBytes > maxLagBytes && avail >= frame) {
                            long skip = Math.min(avail, totalLagBytes - keepBytes);
                            skip -= skip % frame;
                            while (skip > 0) {
                                int drop = (int) Math.min(skip, buf.length);
                                in.readFully(buf, 0, drop);
                                skip -= drop;
                            }
                        }
                    }
                    int n;
                    try {
                        n = in.read(buf, carry, buf.length - carry);
                    } catch (SocketTimeoutException e) {
                        n = 0;
                    }
                    // A fresh host track can negotiate a new route. Keep the guest
                    // playback and PCM connection alive across this brief transition.
                    if (n >= 0 && reprimeForOutput && takeOutputReprime()) {
                        synchronized (this) { routingTrack = null; }
                        track.release();
                        track = null;
                        track = openTrack(rate, mask, bufBytes);
                        bufFrames = Math.max(1, track.getBufferSizeInFrames());
                        target = startThreshold(track, rate, bufFrames);
                        keepBytes = (target + rate * 15 / 1000) * frame;
                        cushion = new byte[target * frame];
                        playing = rate;
                        rateAdjustable = true;
                        latencyMs = 0;
                        halLatencyMs = DEFAULT_HAL_MS;
                        trackActive = false;
                        drainDeadline = 0;
                        s.setSoTimeout(0);
                    }
                    // A clean speaker close can follow the final PCM write immediately.
                    // Drain on EOF too, before release discards the queued frames.
                    if (n <= 0) {
                        if (trackActive && running) {
                            // Older releases wait for a full buffer before starting. Finish
                            // priming short clips with silence so their first frames play.
                            if (Build.VERSION.SDK_INT < 31 && written < bufFrames) {
                                while (written < bufFrames) {
                                    int pad = (int) Math.min(target, bufFrames - written);
                                    writeFully(track, cushion, pad * frame);
                                    written += pad;
                                }
                            }
                            // Keep the track running until the tail has played. A new burst
                            // during this wait appends to the same stream. Bound the wait
                            // in case a route change stalls the playback head.
                            long now = android.os.SystemClock.uptimeMillis();
                            if (drainDeadline == 0) drainDeadline = now + MAX_SYNC_MS;
                            int delta = track.getPlaybackHeadPosition() - lastHead;
                            long remaining = written - played - Math.max(0, delta);
                            if (remaining > 0 && now < drainDeadline) {
                                int waitMs = (int) Math.min(IDLE_MS, (remaining * 1000 + rate - 1) / rate);
                                if (n < 0) {
                                    // EOF reads return immediately. Wait for the head instead.
                                    try {
                                        Thread.sleep(waitMs);
                                    } catch (InterruptedException stop) {
                                        return;
                                    }
                                } else {
                                    s.setSoTimeout(waitMs);
                                }
                                continue;
                            }
                            track.stop();
                            if (rateAdjustable && playing != rate) {
                                track.setPlaybackRate(rate);
                                playing = rate;
                            }
                            trackActive = false;
                            latencyMs = 0;
                            written = 0;
                            played = 0;
                            s.setSoTimeout(0);
                        }
                        if (n < 0) break;
                        continue;
                    }
                    if (drainDeadline != 0) {
                        drainDeadline = 0;
                        if (trackActive) s.setSoTimeout(IDLE_MS);
                    }
                    int total = carry + n;
                    int usable = total - (total % frame);
                    int rem = total - usable;
                    if (usable == 0) {
                        carry = rem;
                        continue;
                    }
                    if (!trackActive) {
                        lastHead = track.getPlaybackHeadPosition();
                        written = 0;
                        played = 0;
                        // Prime <= half the track buffer before play() so start never blocks
                        // and AudioFlinger sees data on its first mixer cycle (zero startup underrun).
                        int cw = writeFully(track, cushion, cushion.length);
                        written += cw / frame;
                        latencyMs = clampSyncMs(halLatencyMs + target * 1000 / rate);
                        track.play();
                        trackActive = true;
                        int w = writeFully(track, buf, usable);
                        written += w / frame;
                        level = target;
                        latencyMs = clampSyncMs(halLatencyMs + (int) (written * 1000L / rate));
                        s.setSoTimeout(IDLE_MS);
                    } else {
                        int head = track.getPlaybackHeadPosition();
                        int delta = head - lastHead;
                        if (delta > 0) {
                            played += delta;
                            lastHead = head;
                        }
                        long ahead = written - played;
                        if (ahead <= 0) {
                            // Underrun after a host stall: re-prime a short jitter cushion.
                            int cw = writeFully(track, cushion, cushion.length);
                            written += cw / frame;
                            ahead = cw / frame;
                            level = target;
                        }
                        // Clock drift compensation when AudioTrack allows playback-rate adjustment.
                        // FastMixer tracks run at fixed native rate and reject setPlaybackRate().
                        if (rateAdjustable) {
                            level += (ahead - level) / 50f;
                            float off = Math.max(-1f, Math.min(1f, (level - target) / target));
                            int now = rate + Math.round(off * 10) * rate / 2000;
                            if (now != playing) {
                                if (track.setPlaybackRate(now) == AudioTrack.SUCCESS) {
                                    playing = now;
                                } else {
                                    rateAdjustable = false;
                                    playing = rate;
                                }
                            }
                        }
                        int w = writeFully(track, buf, usable);
                        written += w / frame;
                        long queuedFrames = Math.max(0L, written - played);
                        int queuedMs = (int) (queuedFrames * 1000L / rate);
                        int measured = measureLatencyMs(track, ts, written, rate, queuedMs);
                        if (measured >= 0) {
                            halLatencyMs = Math.max(0, Math.min(MAX_SYNC_MS, measured - queuedMs));
                            latencyMs = clampSyncMs(measured);
                        } else {
                            latencyMs = clampSyncMs(halLatencyMs + queuedMs);
                        }
                    }
                    if (rem > 0) System.arraycopy(buf, usable, buf, 0, rem);
                    carry = rem;
                }
            } catch (IOException | RuntimeException e) {
                if (running) Log.d(TAG, "audio link reconnect", e);
            } finally {
                latencyMs = 0;
                synchronized (this) {
                    socket = null;
                    routingTrack = null;
                    reprimeForOutput = false;
                }
                if (track != null) track.release();
            }
            try {
                Thread.sleep(BootWait.retryDelayMs(attempt++, 500));
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private static int writeFully(AudioTrack track, byte[] samples, int length) throws IOException {
        int offset = 0;
        while (offset < length) {
            int n = track.write(samples, offset, length - offset);
            if (n <= 0) throw new IOException("AudioTrack write: " + n);
            offset += n;
        }
        return offset;
    }

    /**
     * Computes how long until the frame at `written` leaves the speaker, using AudioTrack's
     * presentation timestamp. Returns -1 when no valid timestamp is available yet.
     */
    private static int measureLatencyMs(AudioTrack track, AudioTimestamp ts, long written, int rate, int queuedMs) {
        if (!track.getTimestamp(ts)) return -1;
        if (ts.framePosition < 0 || ts.framePosition > written) return -1;
        long nowNs = System.nanoTime();
        long presentNs = ts.nanoTime + (written - ts.framePosition) * 1_000_000_000L / rate;
        long delayMs = (presentNs - nowNs) / 1_000_000L;
        if (delayMs < queuedMs - 20 || delayMs > MAX_SYNC_MS * 2L) return -1;
        return (int) Math.max(0L, delayMs);
    }

    private static int clampSyncMs(int ms) {
        return Math.max(0, Math.min(MAX_SYNC_MS, ms));
    }
}
