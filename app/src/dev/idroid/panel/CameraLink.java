// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.camera2.*;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.display.DisplayManager;
import android.content.Context;
import android.view.Display;
import android.util.DisplayMetrics;
import android.util.Size;
import android.util.SizeF;
import android.media.Image;
import android.media.ImageReader;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;
import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import org.json.JSONObject;
import org.json.JSONException;

/** Foreground Android endpoint for the guest capture service's camera streams. */
final class CameraLink implements Closeable {
    static final String ENABLED = "iphone_camera_enabled";
    static final String HAS_WIDE = "camera_has_ultra_wide";
    static final String PREFER_WIDE = "iphone_prefer_ultra_wide";
    static final int REQUEST = 71;
    private final Activity activity;
    private final HandlerThread thread = new HandlerThread("camera-frames");
    private final Handler handler;
    private final HandlerThread socketThread = new HandlerThread("camera-socket");
    private final Handler sender;
    private static final class Client {
        final LocalSocket socket;
        final boolean front;
        /** The back camera at its widest zoom ratio, the guest's "Back Ultra Wide Camera". */
        final boolean wide;
        /** The back camera at its telephoto zoom ratio, the guest's "Back Telephoto Camera". */
        final boolean tele;
        // Camera handler only. Each shutter byte needs its own frame on a preview-only stream.
        int pendingPreviewShots;
        boolean asked; // UI thread only, once per guest connection
        // The guest reads the frame sizes once, at the start of its connection: what it was
        // told, as the streams deliver them (before rotation), for every camera opened after.
        Size sentPreview, sentStill;
        Client(LocalSocket socket, boolean front, boolean wide, boolean tele) {
            this.socket = socket;
            this.front = front;
            this.wide = wide;
            this.tele = tele;
        }
    }

    private final File path;
    private LocalSocket bound;
    private LocalServerSocket listener;
    private volatile Client current;
    private volatile boolean closed;
    private volatile boolean paused;
    private boolean requestingPermission; // UI thread only
    /** Android's camera went from under an open stream: open it again on the next resume. */
    private volatile boolean lost;
    private Client activeClient;
    /** Camera handler only. Counts the opens and releases: a callback of an earlier one is stale. */
    private int generation;
    /** Timed retries, and hardware errors, since the last frame or resume. */
    private volatile int retries, errors;
    private static final int LIMIT = 5;
    private final Runnable retry = this::recover;
    private final CameraManager.AvailabilityCallback availability = new CameraManager.AvailabilityCallback() {
        // Any camera: with no concurrent cameras, letting another one go frees ours too.
        @Override public void onCameraAvailable(String id) { recover(); }
        @Override public void onCameraAccessPrioritiesChanged() { recover(); }
    };
    private CameraDevice camera;
    private ImageReader reader;
    private ImageReader stillReader;
    private CameraCaptureSession session;
    private Integer cameraRotation;
    /** CONTROL_ZOOM_RATIO for every request of the open camera, or null for none. */
    private Float zoomRatio;
    /** The name the guest's ultrawide lens has in the capabilities and the D27 profile. */
    static final String ULTRA_WIDE = "Back Ultra Wide Camera";
    /** The name the guest's telephoto lens has in the capabilities and the D27 profile. */
    static final String TELEPHOTO = "Back Telephoto Camera";
    private int copyRotation;

    CameraLink(Activity activity) throws IOException {
        this.activity = activity;
        path = new File(Kernel.home(activity), "camera.sock");  // beside the root: where ikernel looks
        path.delete();
        bound = new LocalSocket(LocalSocket.SOCKET_STREAM);
        bound.bind(new LocalSocketAddress(path.toString(), LocalSocketAddress.Namespace.FILESYSTEM));
        listener = new LocalServerSocket(bound.getFileDescriptor());
        thread.start();
        handler = new Handler(thread.getLooper());
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager != null) manager.registerAvailabilityCallback(availability, handler);
        socketThread.start();
        sender = new Handler(socketThread.getLooper());
        new Thread(this::serve, "camera-link").start();
    }

    private void serve() {
        while (!closed) {
            try {
                LocalSocket peer = listener.accept();
                if (closed) {
                    try { peer.close(); } catch (IOException ignored) {}
                    break;
                }
                new Thread(() -> handleClient(peer), "camera-peer").start();
            } catch (IOException e) {
                if (!closed) Log.w("iDroidCamera", "Capture listener closed", e);
            }
        }
    }

    private void handleClient(LocalSocket peer) {
        Client client = null;
        try (LocalSocket socket = peer) {
            if (socket.getPeerCredentials().getUid() != android.os.Process.myUid()) return;
            socket.setSoTimeout(5000);
            int mode = socket.getInputStream().read();
            if (mode != 5 && mode != 6 && mode != 7 && mode != 8) return;
            socket.setSoTimeout(0);
            client = new Client(socket, mode == 7, mode == 6, mode == 8);
            Client previous;
            synchronized (this) {
                if (closed) return;
                previous = current;
                current = client;
            }
            if (previous != null) {
                // The replacement may leave before open() releases the old camera.
                handler.post(() -> releaseCameraIf(previous));
                disconnect(previous.socket);
            }
            Client active = client;
            activity.runOnUiThread(() -> startWhenAllowed(active));
            while (socket.getInputStream().read() == 1)
                handler.post(() -> captureStill(active));
        } catch (IOException e) {
            if (!closed) Log.w("iDroidCamera", "Capture connection closed", e);
        } finally {
            if (client != null) {
                Client finishing = client;
                boolean wasCurrent;
                synchronized (this) {
                    wasCurrent = (current == finishing);
                    if (wasCurrent) current = null;
                }
                if (wasCurrent) Log.i("iDroidCamera", "stream ended" + (paused ? " while away" : ""));
                if (wasCurrent) handler.post(() -> releaseCameraIf(finishing));
            }
        }
    }

    private void startWhenAllowed(Client client) {
        if (closed || paused || current != client || requestingPermission) return;
        if (granted()) handler.post(() -> open(client));
        else if (!client.asked) {
            client.asked = requestingPermission = true;
            activity.requestPermissions(new String[]{Manifest.permission.CAMERA}, REQUEST);
        }
    }

    private boolean granted() {
        return activity.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED;
    }

    void permissionResult(boolean allowed) {
        requestingPermission = false;
        Client client = current;
        if (closed || client == null) return;
        client.asked = true;
        if (allowed) handler.post(() -> open(client));
        // A denial must not cut the guest socket. The user can grant access in Android
        // settings and return to the same preview without relaunching Camera.
        else if (!paused) android.widget.Toast.makeText(activity, R.string.camera_permission_off,
                android.widget.Toast.LENGTH_LONG).show();
    }

    private void open(Client client) {
        if (closed || paused || current != client || !granted()) return;
        releaseCamera();
        lost = false;
        handler.removeCallbacks(retry);
        final int opened = generation;
        activeClient = client;
        Log.i("iDroidCamera", "open client front=" + client.front + " wide=" + client.wide + " tele=" + client.tele);
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager == null) { disconnect(client.socket); return; }
        try {
            int facing = client.front ? CameraCharacteristics.LENS_FACING_FRONT : CameraCharacteristics.LENS_FACING_BACK;
            // The telephoto is opened by its physical camera id directly where that works
            // (the logical camera that contains it is not exposed to third-party apps on
            // Xiaomi); a physical-only id that refuses a direct open falls through to the
            // next candidate instead of crashing the app.
            java.util.List<String> teleCandidates = client.tele
                    ? (teleAdvertised != null ? teleAdvertised : telephotoCandidates(manager, true)) : null;
            Log.i("iDroidCamera", "tele open candidates=" + teleCandidates + " facing=" + facing);
            if (client.tele && teleCandidates.isEmpty()) { disconnect(client.socket); return; }
            // Only the advertised lens itself: no fallback to another verified id, so the
            // stream is always what the inventory promised.
            Iterable<String> candidates = client.tele ? java.util.Collections.singletonList(teleCandidates.get(0))
                    : java.util.Arrays.asList(manager.getCameraIdList());
            for (String id : candidates) {
                CameraCharacteristics info = manager.getCameraCharacteristics(id);
                if (!Integer.valueOf(facing).equals(info.get(CameraCharacteristics.LENS_FACING))) continue;
                Size[] sizes = yuvSizes(info);
                if (sizes == null || stillSize(activity, info, sizes) == null) continue;
                // Some guests offer only 1x and 2x even when the profile has both lenses.
                // Use the same logical camera for preview and stills. A stale preference
                // must never prevent the ordinary back stream from opening.
                boolean preferWide = !client.front && Device.current(activity) == Device.PHONE
                        && activity.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(PREFER_WIDE, false);
                Float zoom = client.tele ? telephotoCropZoom(manager, info)
                        : client.wide || preferWide ? widestZoom(info) : null;
                if (client.wide && zoom == null) continue;
                Integer mount = info.get(CameraCharacteristics.SENSOR_ORIENTATION);
                int degrees = mount == null ? 0 : (mount + 270) % 360;
                Integer rotation = scalerRotation(info, degrees);
                int softwareRotation = rotation != null && rotation != CaptureRequest.SCALER_ROTATE_AND_CROP_NONE
                        ? 0 : degrees;
                try {
                    manager.openCamera(id, new CameraDevice.StateCallback() {
                    @Override public void onOpened(CameraDevice device) {
                        if (opened != generation || current != client || closed || paused) {
                            device.close();
                            return;
                        }
                        Log.i("iDroidCamera", "opened camera " + device.getId() + " current=" + (current == client));
                        camera = device;
                        cameraRotation = rotation;
                        zoomRatio = zoom;
                        copyRotation = softwareRotation;
                        startPreview(client, sizes, info);
                    }
                    @Override public void onDisconnected(CameraDevice device) {
                        if (opened != generation) { device.close(); return; }
                        Log.w("iDroidCamera", "camera disconnected " + device.getId());
                        if (camera == device) releaseCamera();
                        else device.close();
                        Log.w("iDroidCamera", "Android took the camera away");
                        lose();  // the guest stays: iOS does not reconnect a cut stream
                    }
                    @Override public void onError(CameraDevice device, int error) {
                        if (opened != generation) { device.close(); return; }
                        Log.w("iDroidCamera", "camera error " + device.getId() + " error=" + error);
                        if (camera == device) releaseCamera();
                        else device.close();
                        if (error == ERROR_CAMERA_DEVICE || error == ERROR_CAMERA_SERVICE) errors++;
                        lose();
                    }
                    }, handler);
                    return;
                } catch (IllegalArgumentException e) {
                    // A physical-only id that Camera2 does not let third-party apps open
                    // directly: not this telephoto candidate, try the next one.
                    Log.w("iDroidCamera", "camera " + id + " cannot be opened directly", e);
                }
            }
        } catch (CameraAccessException | SecurityException e) {
            Log.w("iDroidCamera", "Cannot open requested camera", e);
            if (e instanceof CameraAccessException) {  // in use elsewhere, for now
                lose();
                return;
            }
        }
        disconnect(client.socket);
    }

    private static Size[] yuvSizes(CameraCharacteristics info) {
        StreamConfigurationMap map = info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        return map == null ? null : map.getOutputSizes(ImageFormat.YUV_420_888);
    }

    private static Size previewSize(Context context, Size[] sizes) {
        int w = 0, h = 0;
        DisplayManager dm = context.getSystemService(DisplayManager.class);
        Display display = dm == null ? null : dm.getDisplay(Display.DEFAULT_DISPLAY);
        if (display != null) {
            Display.Mode mode = display.getMode();
            w = mode.getPhysicalWidth();
            h = mode.getPhysicalHeight();
        }
        if (w <= 0 || h <= 0) {
            DisplayMetrics metrics = context.getResources().getDisplayMetrics();
            w = metrics.widthPixels;
            h = metrics.heightPixels;
        }
        if (w <= 0 || h <= 0) {
            w = 1920;
            h = 1080;
        }
        // Camera2 PREVIEW is bounded by the display and 1080p when paired with maximum YUV.
        return selectSize(sizes, Math.min(1920, Math.max(w, h)),
                          Math.min(1080, Math.min(w, h)));
    }

    private static boolean constrainedMemory(Context context) {
        ActivityManager am = context.getSystemService(ActivityManager.class);
        if (am == null) return false;
        ActivityManager.MemoryInfo info = new ActivityManager.MemoryInfo();
        am.getMemoryInfo(info);
        // 8 GB phones expose ~7.3–7.8 GiB totalMem; 12 GB+ phones expose >10.5 GiB.
        return info.totalMem > 0 && info.totalMem <= 9L * 1024 * 1024 * 1024;
    }

    private static Size stillSize(Context context, CameraCharacteristics info, Size[] sizes) {
        // On 8 GB devices, pairing a 12 MP YUV_420_888 burst stream with preview causes
        // Android's camera HAL (DMA-BUF/ISP rings), ImageReader, and guest pixel-buffer
        // pools to spike hundreds of megabytes and trigger Android LMK seconds after
        // opening Camera. Reuse the preview stream for stills on 8 GB phones, falling
        // back to the smallest valid YUV size if no preview size fits the display.
        if (constrainedMemory(context)) {
            Size preview = previewSize(context, sizes);
            if (preview != null) return preview;
            return selectSmallestSize(sizes, 4096, 3072);
        }
        int[] caps = info.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
        if (caps != null) {
            for (int cap : caps)
                if (cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE)
                    return selectSize(sizes, 4096, 3072);
        }
        return previewSize(context, sizes);
    }

    static Size selectSmallestSize(Size[] sizes, int maxLongSide, int maxShortSide) {
        Size best = null;
        long bestArea = Long.MAX_VALUE;
        for (Size size : sizes) {
            int w = size.getWidth(), h = size.getHeight();
            long longSide = Math.max(w, h), shortSide = Math.min(w, h);
            if (((w | h) & 1) != 0 || longSide > maxLongSide || shortSide > maxShortSide) continue;
            long area = (long) w * h;
            if (area < bestArea) {
                best = size;
                bestArea = area;
            }
        }
        return best;
    }

    // Prefer pixels that survive the guest sensor's 4:3 crop within the stream's budget.
    static Size selectSize(Size[] sizes, int maxLongSide, int maxShortSide) {
        Size best = null;
        long bestUsable = 0, bestArea = Long.MAX_VALUE;
        for (Size size : sizes) {
            int w = size.getWidth(), h = size.getHeight();
            long area = (long) w * h;
            long longSide = Math.max(w, h), shortSide = Math.min(w, h);
            if (((w | h) & 1) != 0 || longSide > maxLongSide || shortSide > maxShortSide) continue;
            long usable = Math.min(longSide, shortSide * 4 / 3) * Math.min(shortSide, longSide * 3 / 4);
            if (usable > bestUsable || (usable == bestUsable && area < bestArea)) {
                best = size;
                bestUsable = usable;
                bestArea = area;
            }
        }
        return best;
    }

    /**
     * The lowest CONTROL_ZOOM_RATIO of a camera whose range goes below 1x (a logical camera that
     * switches to its ultrawide lens there, as the S24 Ultra's back camera does at 0.6x), or null.
     */
    /** Diagonal of a sensor, millimetres. */
    private static double sensorDiagonal(SizeF sensor) {
        return Math.hypot(sensor.getWidth(), sensor.getHeight());
    }

    /** The first back camera with a focal length and sensor size: the wide reference (1x). */
    private static CameraCharacteristics wideReference(CameraManager manager) throws CameraAccessException {
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics c = manager.getCameraCharacteristics(id);
            Integer facing = c.get(CameraCharacteristics.LENS_FACING);
            if (facing == null || facing != CameraCharacteristics.LENS_FACING_BACK) continue;
            float[] f = c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
            SizeF s = c.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
            if (f != null && f.length > 0 && f[0] > 0 && s != null && s.getWidth() > 0 && s.getHeight() > 0)
                return c;
        }
        return null;
    }

    /**
     * How many times narrower the telephoto lens's field of view is than the wide camera's, as
     * optics give it: focal length over sensor diagonal for each, or 0 where not readable.
     */
    private static double telephotoOpticalZoom(CameraManager manager, CameraCharacteristics tele)
            throws CameraAccessException {
        float[] tf = tele.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        SizeF ts = tele.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        if (tf == null || tf.length == 0 || tf[0] <= 0 || ts == null || ts.getWidth() <= 0 || ts.getHeight() <= 0)
            return 0;
        CameraCharacteristics wide = wideReference(manager);
        if (wide == null) return 0;
        float[] wf = wide.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        SizeF ws = wide.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        if (wf == null || wf.length == 0 || wf[0] <= 0 || ws == null || ws.getWidth() <= 0 || ws.getHeight() <= 0)
            return 0;
        return (tf[0] / sensorDiagonal(ts)) / (wf[0] / sensorDiagonal(ws));
    }

    /** The vendor's 35mm-equivalent focal length (a private tag, e.g. com.xiaomi.sensor.info.focalLength35mm). */
    @SuppressWarnings({"unchecked", "rawtypes"})
    private static Float focalLength35mm(CameraCharacteristics info) {
        for (CameraCharacteristics.Key<?> key : info.getKeys()) {
            String name;
            try {
                name = key.getName();
            } catch (RuntimeException e) {
                continue;
            }
            if (name == null || !name.endsWith("sensor.info.focalLength35mm")) continue;
            try {
                Object v = info.get((CameraCharacteristics.Key) key);
                if (v instanceof float[] && ((float[]) v).length > 0) return ((float[]) v)[0];
                if (v instanceof Float) return (Float) v;
            } catch (RuntimeException e) {
                // not readable: keep looking
            }
        }
        // Vendor tags are not always listed by getKeys(); ask for the known 35mm-equivalent
        // key by name. Why this fallback exists: on the Xiaomi 14 Pro the standard metadata
        // (focal length over sensor diagonal, against the wide's) puts the telephoto at
        // 2.835x, while Xiaomi's private 35 mm-equivalent tags report 75 mm against the
        // wide's 23 mm — the 3.2x step Xiaomi's own camera shows. The guest's zoom step
        // follows that vendor figure and the stream is cropped to match (telephotoCropZoom);
        // without the tag the step and the image would disagree.
        for (String name : new String[] {"com.xiaomi.sensor.info.focalLength35mm"}) {
            try {
                CameraCharacteristics.Key<float[]> key = new CameraCharacteristics.Key<>(name, float[].class);
                float[] v = info.get(key);
                if (v != null && v.length > 0 && v[0] > 0) return v[0];
            } catch (RuntimeException e) {
                // not this vendor's tag: next
            }
        }
        return null;
    }

    /**
     * The continuous (preview/repeating) dimensions, as opposed to the still burst's: video
     * formats are advertised from these, never from the still size, so UHD is offered only
     * where the repeating stream really carries those pixels.
     */
    private static void putVideoSize(Context context, JSONObject lens, Size[] sizes) throws JSONException {
        Size video = previewSize(context, sizes);
        if (video != null) lens.put("videoWidth", video.getWidth()).put("videoHeight", video.getHeight());
    }

    /**
     * The zoom step the Camera app shows for the telephoto, relative to the wide camera: the
     * vendor's 35mm-equivalent ratio where it reports one (rounded down to 0.1, as the vendor's
     * own camera shows it), else the optical zoom. The tele step can then be a crop of the
     * lens's native image (see {@link #telephotoCropZoom}).
     */
    private static double telephotoDisplayZoom(CameraManager manager, CameraCharacteristics tele)
            throws CameraAccessException {
        double optical = telephotoOpticalZoom(manager, tele);
        double base = optical;
        Float tf35 = focalLength35mm(tele);
        CameraCharacteristics wide = wideReference(manager);
        Float wf35 = wide != null ? focalLength35mm(wide) : null;
        if (tf35 != null && wf35 != null && tf35 > 0 && wf35 > 0) base = tf35.doubleValue() / wf35.doubleValue();
        else if (optical <= 0) return 0;
        return Math.floor(base * 10 + 1e-4) / 10;
    }

    /**
     * The zoom ratio for the telephoto so its image covers the display step above: the ratio of
     * that step to the lens's native optical zoom, or null where the lens already covers it.
     */
    private static Float telephotoCropZoom(CameraManager manager, CameraCharacteristics tele)
            throws CameraAccessException {
        double optical = telephotoOpticalZoom(manager, tele);
        double display = telephotoDisplayZoom(manager, tele);
        if (optical <= 0 || display <= 0) return null;
        float crop = (float) (display / optical);
        return crop > 1.001f && crop <= 10f ? crop : null;
    }

    static Float widestZoom(CameraCharacteristics info) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return null;
        android.util.Range<Float> range = info.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        if (range == null || range.getLower() == null || range.getLower() >= 0.95f) return null;
        return range.getLower();
    }

    static JSONObject capabilities(Context context) throws CameraAccessException, JSONException {
        return capabilities(context, false);
    }

    /**
     * The lenses the guest's D27 profile is prepared for: the first front and back cameras, and,
     * unless {@code noUltraWide}, the back camera again at its widest zoom ratio as "Back Ultra
     * Wide Camera" where that ratio is below 1x ({@link #widestZoom}).
     */
    static JSONObject capabilities(Context context, boolean noUltraWide) throws CameraAccessException, JSONException {
        CameraManager manager = context.getSystemService(CameraManager.class);
        JSONObject lenses = new JSONObject();
        if (manager == null) return lenses;
        if (teleAdvertised == null) {
            // The last verified lens survives restarts and an inconclusive rediscovery.
            String saved = context.getSharedPreferences("panel", Context.MODE_PRIVATE).getString("telephoto_ids", "");
            String rejected = context.getSharedPreferences("panel", Context.MODE_PRIVATE).getString("telephoto_rejected", "");
            if (!rejected.isEmpty()) teleRejected.addAll(java.util.Arrays.asList(rejected.split(",")));
            if (!saved.isEmpty()) {
                // A saved id can be stale (another build, a ROM change, an id reassigned
                // to a wide lens): only what is still a telephoto is kept.
                java.util.List<String> valid = new java.util.ArrayList<>();
                for (String id : saved.split(",")) {
                    if (teleRejected.contains(id)) continue; // a definite refusal is final
                    try {
                        CameraCharacteristics c = manager.getCameraCharacteristics(id);
                        Integer f = c.get(CameraCharacteristics.LENS_FACING);
                        if (f != null && f == CameraCharacteristics.LENS_FACING_BACK && yuvSizes(c) != null
                                && telephotoOpticalZoom(manager, c) > 1.4)
                            valid.add(id);
                    } catch (CameraAccessException | IllegalArgumentException e) {
                        // stale: dropped
                    }
                }
                if (!valid.isEmpty()) teleVerifiedSaved = valid;
            }
        }
        JSONObject telephoto = null;
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics info = manager.getCameraCharacteristics(id);
            Integer facing = info.get(CameraCharacteristics.LENS_FACING);
            if (facing == null || (facing != CameraCharacteristics.LENS_FACING_FRONT &&
                                  facing != CameraCharacteristics.LENS_FACING_BACK)) continue;
            // The telephoto physical camera is not necessarily part of the first back camera's
            // logical group: every back camera is a candidate, even ones whose own lens is taken.
            if (facing == CameraCharacteristics.LENS_FACING_BACK && telephoto == null)
                telephoto = telephotoLens(context, manager);
            String name = facing == CameraCharacteristics.LENS_FACING_FRONT ? "Front Camera" : "Back Camera";
            if (lenses.has(name)) continue;
            Size[] sizes = yuvSizes(info);
            if (sizes == null) continue;
            Size still = stillSize(context, info, sizes);
            if (still == null) continue;
            JSONObject lens = new JSONObject();
            lens.put("width", still.getWidth()).put("height", still.getHeight());
            putVideoSize(context, lens, sizes);
            float[] focal = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
            float[] apertures = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
            SizeF physical = info.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
            Size pixels = info.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
            if (physical != null && pixels != null && pixels.getWidth() > 0)
                lens.put("PixelSize", 1000.0 * physical.getWidth() / pixels.getWidth());
            if (focal != null && focal.length > 0) lens.put("FocalLength", focal[0]);
            if (apertures != null && apertures.length > 0) lens.put("LensFNumber", apertures[0]);
            Float focus = info.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
            if (focus != null) lens.put("hasAutoFocus", focus > 0);
            if (facing == CameraCharacteristics.LENS_FACING_BACK) lens.put("DisplayZoom", 1.0);
            lenses.put(name, lens);
            Float zoom = facing == CameraCharacteristics.LENS_FACING_BACK && !noUltraWide ? widestZoom(info) : null;
            if (zoom != null && !lenses.has(ULTRA_WIDE)) {
                // The logical camera's stream at its widest zoom: its size, and a focal length
                // scaled by the ratio. Aperture, pixel size and focus are the ultra wide sensor's
                // own where Camera2 names it (the widest of the physical cameras), else left out
                // rather than taken from the wide lens.
                JSONObject wide = new JSONObject();
                wide.put("width", still.getWidth()).put("height", still.getHeight());
                putVideoSize(context, wide, sizes);
                if (focal != null && focal.length > 0) wide.put("FocalLength", focal[0] * zoom);
                wide.put("DisplayZoom", zoom);
                CameraCharacteristics ultra = widestPhysical(manager, info);
                if (ultra != null) {
                    float[] uApertures = ultra.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
                    SizeF uPhysical = ultra.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
                    Size uPixels = ultra.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
                    Float uFocus = ultra.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                    if (uPhysical != null && uPixels != null && uPixels.getWidth() > 0)
                        wide.put("PixelSize", 1000.0 * uPhysical.getWidth() / uPixels.getWidth());
                    if (uApertures != null && uApertures.length > 0) wide.put("LensFNumber", uApertures[0]);
                    if (uFocus != null) wide.put("hasAutoFocus", uFocus > 0);
                }
                lenses.put(ULTRA_WIDE, wide);
            }
        }
        if (telephoto != null) lenses.put(TELEPHOTO, telephoto);
        if (teleVerifiedSaved != null) {
            context.getSharedPreferences("panel", Context.MODE_PRIVATE).edit()
                    .putString("telephoto_ids", String.join(",", teleVerifiedSaved))
                    .putString("telephoto_rejected", String.join(",", teleRejected)).apply();
        }
        return lenses;
    }

    /**
     * The phone's telephoto candidates, narrowest field of view first. Every enumerated back
     * camera is a candidate (it can be opened directly), plus every logical camera's physical
     * ids on API 28+ (a physical-only id may still open directly, as on Xiaomi, where the
     * logical camera containing the telephoto is not exposed to third-party apps; where it
     * cannot, the next candidate is tried). Ranking uses the sensor-normalized optical zoom,
     * never a raw millimetre cutoff: the same focal length means different fields of view on
     * different sensor sizes.
     */
    private static java.util.List<String> telephotoCandidates(CameraManager manager) throws CameraAccessException {
        return telephotoCandidates(manager, false);
    }

    private static java.util.List<String> telephotoCandidates(CameraManager manager, boolean probe) throws CameraAccessException {
        java.util.Set<String> candidates = new java.util.LinkedHashSet<>();
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics info = manager.getCameraCharacteristics(id);
            Integer facing = info.get(CameraCharacteristics.LENS_FACING);
            if (facing == null || facing != CameraCharacteristics.LENS_FACING_BACK) continue;
            candidates.add(id);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P)
                candidates.addAll(info.getPhysicalCameraIds());
        }
        // On Xiaomi the logical camera holding the telephoto is not exposed to third-party
        // apps, and getPhysicalCameraIds can be empty there too: probe the small numeric
        // ids as well. A candidate that is not readable or not a telephoto drops out below.
        for (int i = 0; i <= 9; i++) candidates.add(String.valueOf(i));
        java.util.List<String> ranked = new java.util.ArrayList<>();
        java.util.Map<String, Double> zooms = new java.util.HashMap<>();
        for (String id : candidates) {
            try {
                CameraCharacteristics c = manager.getCameraCharacteristics(id);
                Integer facing = c.get(CameraCharacteristics.LENS_FACING);
                if (facing == null || facing != CameraCharacteristics.LENS_FACING_BACK) continue;
                if (yuvSizes(c) == null) continue;
                double zoom = telephotoOpticalZoom(manager, c);
                if (zoom > 1.4 && !teleRejected.contains(id)) {
                    zooms.put(id, zoom);
                    ranked.add(id);
                }
            } catch (CameraAccessException | IllegalArgumentException e) {
                // not readable: not this one
            }
        }
        ranked.sort((a, b) -> Double.compare(zooms.get(b), zooms.get(a)));
        if (probe) {
            // A physical-only id may be readable yet impossible to open directly. The
            // inventory advertises only sources a direct open proved (or enumerated
            // cameras, always openable); a probe that cannot answer (no permission yet,
            // a busy camera, a timeout) keeps the candidate for opening later without
            // advertising it, so contention never costs the lens for good.
            java.util.Set<String> enumerated = new java.util.HashSet<>(java.util.Arrays.asList(manager.getCameraIdList()));
            java.util.List<String> verified = new java.util.ArrayList<>();
            probePermissionDenied = false;
            for (String id : ranked) {
                if (teleRejected.contains(id)) continue;
                if (enumerated.contains(id)) {
                    verified.add(id);
                    continue;
                }
                Boolean usable = probeOpenable(manager, id);
                if (usable == Boolean.FALSE) {
                    teleRejected.add(id);
                    if (teleVerifiedSaved != null)
                        teleVerifiedSaved = new java.util.ArrayList<>(teleVerifiedSaved);
                    if (teleAdvertised != null)
                        teleAdvertised = new java.util.ArrayList<>(teleAdvertised);
                    if (teleVerifiedSaved != null) teleVerifiedSaved.remove(id);
                    if (teleAdvertised != null) teleAdvertised.remove(id);
                    Log.i("iDroidCamera", "telephoto candidate " + id + " cannot be opened directly; left out");
                    continue;
                }
                if (usable == Boolean.TRUE) verified.add(id);
            }
            // Only verified ids are advertised or persisted. Permission still pending
            // means the lens is not in this boot's inventory; a later discovery
            // verifies it. Temporary contention keeps the last verified list. A
            // definite refusal is remembered, so a rejected id never comes back.
            if (!verified.isEmpty() || teleVerifiedSaved == null) teleVerifiedSaved = verified;
            teleAdvertised = verified;
            if (teleAdvertised.isEmpty()) teleAdvertised = teleVerifiedSaved;
            return teleAdvertised;
        }
        return ranked;
    }

    /** The candidates the last discovery verified by a direct open; opening the guest's
     * camera uses this list without probing again (probing would contend with the guest). */
    private static volatile java.util.List<String> teleAdvertised;
    /** Only the verified subset is persisted, never a tentative one. */
    private static volatile java.util.List<String> teleVerifiedSaved;
    private static final java.util.Set<String> teleRejected = new java.util.HashSet<>();

    /** Whether Camera2 lets this app open the camera directly, or null where it cannot be
     * told (no permission yet, a busy camera, a timed-out probe). */
    private static Boolean probeOpenable(CameraManager manager, String id) {
        final java.util.concurrent.CountDownLatch done = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.atomic.AtomicBoolean opened = new java.util.concurrent.atomic.AtomicBoolean(false);
        final CameraDevice[] openedDevice = new CameraDevice[1];
        try {
            manager.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    openedDevice[0] = device;
                    opened.set(true);
                    device.close();
                    done.countDown();
                }
                @Override public void onDisconnected(CameraDevice device) { device.close(); done.countDown(); }
                @Override public void onError(CameraDevice device, int error) {
                    openedDevice[0] = device;
                    device.close();
                    done.countDown();
                }
            }, probeHandler());
            if (!done.await(2, java.util.concurrent.TimeUnit.SECONDS)) return null;
            if (opened.get()) return true;
            // Any Camera2 error is temporary (in use, disabled, a service restart):
            // none of them proves the id cannot open, so none is a rejection.
            return null;
        } catch (IllegalArgumentException e) {
            return false; // the platform itself refuses a direct open: definitive
        } catch (SecurityException e) {
            probePermissionDenied = true;
            return null; // no camera permission yet: not a refusal
        } catch (CameraAccessException e) {
            return null; // busy or otherwise undecided: try again at the next discovery
        } catch (InterruptedException e) {
            return null;
        } finally {
            if (openedDevice[0] != null) openedDevice[0].close(); // a late open must not leak
        }
    }

    /** One looper for every probe, for the process's lifetime: a timed-out probe never
     * shuts down the thread a late open's callback still needs. */
    private static HandlerThread probeThread;
    private static volatile boolean probePermissionDenied;

    private static synchronized Handler probeHandler() {
        if (probeThread == null) {
            probeThread = new HandlerThread("iDroidCameraProbe");
            probeThread.start();
        }
        return new Handler(probeThread.getLooper());
    }

    private static String telephotoPhysicalId(CameraManager manager) throws CameraAccessException {
        java.util.List<String> candidates = telephotoCandidates(manager, true);
        return candidates.isEmpty() ? null : candidates.get(0);
    }

    /**
     * The "Back Telephoto Camera" lens from the telephoto physical camera's own characteristics,
     * or null where the phone has none. Opened by physical id, no zoom ratio is involved.
     */
    private static JSONObject telephotoLens(Context context, CameraManager manager)
            throws CameraAccessException, JSONException {
        String id = telephotoPhysicalId(manager);
        Log.i("iDroidCamera", "telephotoLens physical id=" + id);
        if (id == null) return null;
        CameraCharacteristics info = manager.getCameraCharacteristics(id);
        Size[] sizes = yuvSizes(info);
        if (sizes == null) return null;
        Size still = stillSize(context, info, sizes);
        if (still == null) return null;
        JSONObject lens = new JSONObject();
        lens.put("width", still.getWidth()).put("height", still.getHeight());
        putVideoSize(context, lens, sizes);
        float[] focal = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        float[] apertures = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
        SizeF physical = info.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        Size pixels = info.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
        Float focus = info.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
        if (focal != null && focal.length > 0) lens.put("FocalLength", focal[0]);
        if (apertures != null && apertures.length > 0) lens.put("LensFNumber", apertures[0]);
        if (physical != null && pixels != null && pixels.getWidth() > 0)
            lens.put("PixelSize", 1000.0 * physical.getWidth() / pixels.getWidth());
        if (focus != null) lens.put("hasAutoFocus", focus > 0);
        double display = telephotoDisplayZoom(manager, info);
        if (display > 0) lens.put("DisplayZoom", display);
        double optical = telephotoOpticalZoom(manager, info);
        if (optical > 0) lens.put("OpticalZoom", optical);
        return lens;
    }

    /**
     * The physical camera behind a logical one with the shortest focal length, shorter than the
     * logical camera's own: its ultra wide sensor. Null where Camera2 names none (API < 28, a
     * camera that is not logical, or no physical camera wider than the logical one).
     */
    private static CameraCharacteristics widestPhysical(CameraManager manager, CameraCharacteristics logical) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return null;
        float[] own = logical.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        float best = own != null && own.length > 0 ? own[0] : Float.MAX_VALUE;
        CameraCharacteristics widest = null;
        for (String id : logical.getPhysicalCameraIds()) {
            try {
                CameraCharacteristics c = manager.getCameraCharacteristics(id);
                float[] f = c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
                if (f != null && f.length > 0 && f[0] < best) {
                    best = f[0];
                    widest = c;
                }
            } catch (CameraAccessException | IllegalArgumentException e) {
                // not readable: not this one
            }
        }
        return widest;
    }

    private static Integer scalerRotation(CameraCharacteristics info, int degrees) {
        if (degrees == 0 || Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return null;
        int[] modes = info.get(CameraCharacteristics.SCALER_AVAILABLE_ROTATE_AND_CROP_MODES);
        if (modes == null) return null;
        int wanted = degrees == 90 ? CaptureRequest.SCALER_ROTATE_AND_CROP_90
                : degrees == 180 ? CaptureRequest.SCALER_ROTATE_AND_CROP_180 : CaptureRequest.SCALER_ROTATE_AND_CROP_270;
        for (int mode : modes) if (mode == wanted) return mode;
        return CaptureRequest.SCALER_ROTATE_AND_CROP_NONE;
    }

    private CaptureRequest request(int template, Surface target) throws CameraAccessException {
        CaptureRequest.Builder builder = camera.createCaptureRequest(template);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && cameraRotation != null)
            builder.set(CaptureRequest.SCALER_ROTATE_AND_CROP, cameraRotation);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && zoomRatio != null)
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoomRatio);
        builder.addTarget(target);
        return builder.build();
    }

    private void startPreview(Client client, Size[] sizes, CameraCharacteristics info) {
        try {
            OutputStream out = client.socket.getOutputStream();
            // A display mode that changed meanwhile would choose other sizes than the guest has.
            Size still = client.sentStill != null ? client.sentStill : stillSize(activity, info, sizes);
            Size preview = client.sentPreview != null ? client.sentPreview : previewSize(activity, sizes);
            if (preview == null) preview = still;
            reader = makeReader(client, out, preview, 0);
            if (!still.equals(preview))
                stillReader = makeReader(client, out, still, 1);
            try { configureSession(client); }
            catch (IllegalArgumentException e) { retryPreviewOnly(client); }
        } catch (IOException | CameraAccessException | IllegalStateException | IllegalArgumentException e) {
            Log.w("iDroidCamera", "Preview configuration failed", e);
            // The camera went while it was being set up, or the guest's end failed.
            if (e instanceof CameraAccessException || e instanceof IllegalStateException) lose();
            else disconnect(client.socket);
        }
    }

    private void configureSession(Client client) throws CameraAccessException {
        List<Surface> targets = new ArrayList<>();
        targets.add(reader.getSurface());
        if (stillReader != null) targets.add(stillReader.getSurface());
        CaptureRequest preview = request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface());
        final int opened = generation;
        camera.createCaptureSession(targets, new CameraCaptureSession.StateCallback() {
            @Override public void onConfigured(CameraCaptureSession configured) {
                if (opened != generation || current != client || closed || paused) {
                    configured.close();
                    return;
                }
                session = configured;
                try {
                    ImageReader still = stillReader != null ? stillReader : reader;
                    boolean swap = copyRotation == 90 || copyRotation == 270;
                    ByteBuffer dimensions = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
                    for (ImageReader src : new ImageReader[]{reader, still})
                        dimensions.putInt(swap ? src.getHeight() : src.getWidth()).putInt(swap ? src.getWidth() : src.getHeight());
                    if (client.sentPreview == null) {
                        client.socket.getOutputStream().write(dimensions.array());
                        client.sentPreview = new Size(reader.getWidth(), reader.getHeight());
                        client.sentStill = new Size(still.getWidth(), still.getHeight());
                    }
                    Log.i("iDroidCamera", "Camera2 " + camera.getId() + " preview " + reader.getWidth() + "x" +
                          reader.getHeight() + " still " + still.getWidth() + "x" + still.getHeight() + " copy rotation " + copyRotation
                          + (zoomRatio == null ? "" : " zoom " + zoomRatio));
                    configured.setRepeatingRequest(preview, null, handler);
                } catch (CameraAccessException | IllegalStateException e) { lose(); }
                catch (IOException e) { disconnect(client.socket); }
            }
            @Override public void onConfigureFailed(CameraCaptureSession failed) {
                if (opened != generation || current != client || closed || paused) return;
                try { retryPreviewOnly(client); }
                catch (CameraAccessException | IllegalStateException | IllegalArgumentException e) { disconnect(client.socket); }
            }
        }, handler);
    }

    private void retryPreviewOnly(Client client) throws CameraAccessException {
        // A guest told of a larger still stream cannot take stills from the preview's.
        if (stillReader == null || (client.sentStill != null && !client.sentStill.equals(client.sentPreview))) {
            disconnect(client.socket);
            return;
        }
        stillReader.close();
        stillReader = null;
        configureSession(client);
    }

    private ImageReader makeReader(Client client, OutputStream out, Size size, int tag) {
        int width = size.getWidth(), height = size.getHeight(), rotation = copyRotation;
        int payload = 1 + Long.BYTES;
        byte[] frame = new byte[payload + width * height * 3 / 2];
        CameraYuv yuv = new CameraYuv(width, height, rotation);
        frame[0] = (byte) tag;
        ByteBuffer header = ByteBuffer.wrap(frame).order(ByteOrder.LITTLE_ENDIAN);
        // Still capture serializes one frame in flight (sending && tag == 1 returns), so
        // 2 buffers suffice for the still reader while preview keeps 3 for smooth draining.
        int maxImages = tag == 1 ? 2 : 3;
        ImageReader images = ImageReader.newInstance(width, height, ImageFormat.YUV_420_888, maxImages);
        images.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            private boolean sending;

            @Override public void onImageAvailable(ImageReader source) {
                if (current != client || (source != reader && source != stillReader)) return;
                if (sending && tag == 1) return;
                try (Image image = tag == 1 ? source.acquireNextImage() : source.acquireLatestImage()) {
                    // Always drain preview buffers, even while the guest is busy consuming the last frame.
                    if (image == null || sending) return;
                    retries = errors = 0;
                    header.putLong(1, image.getTimestamp());
                    Image.Plane[] planes = image.getPlanes();
                    Image.Plane y = planes[0], u = planes[1], v = planes[2];
                    yuv.copy(frame, payload,
                            y.getBuffer(), y.getRowStride(), y.getPixelStride(),
                            u.getBuffer(), u.getRowStride(), u.getPixelStride(),
                            v.getBuffer(), v.getRowStride(), v.getPixelStride());
                    if (tag == 0) {
                        frame[0] = 0;
                        if (client.pendingPreviewShots > 0) {
                            frame[0] = 1;
                            client.pendingPreviewShots--;
                        }
                    }
                }
                sending = true;
                sender.post(() -> {
                    try { out.write(frame); }
                    catch (IOException e) { disconnect(client.socket); }
                    handler.post(() -> {
                        sending = false;
                        if (tag == 1) onImageAvailable(source);
                    });
                });
            }
        }, handler);
        return images;
    }

    private void captureStill(Client client) {
        if (current != client || activeClient != client || session == null) return;
        if (stillReader == null) { client.pendingPreviewShots++; return; }
        try {
            CaptureRequest shot = request(CameraDevice.TEMPLATE_STILL_CAPTURE, stillReader.getSurface());
            session.capture(shot, new CameraCaptureSession.CaptureCallback() {
                @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest req,
                                                      CaptureFailure failure) {
                    if (!paused && !lost) disconnect(client.socket);
                }
            }, handler);
        } catch (CameraAccessException | IllegalStateException e) { lose(); }
    }

    /** Camera handler only. The camera is gone or was not to be had: ask again shortly, and
     *  whenever Android says it is free. */
    private void lose() {
        lost = true;
        handler.removeCallbacks(retry);
        if (retries < LIMIT) handler.postDelayed(retry, 500L << retries++);
    }

    private void recover() {
        Client client = current;
        if (lost && !paused && !closed && client != null && errors < LIMIT) open(client);
    }

    private void releaseCameraIf(Client owner) {
        if (activeClient == owner) releaseCamera();
    }

    private void releaseCamera() {
        generation++;
        activeClient = null;
        if (session != null) { session.close(); session = null; }
        if (camera != null) { camera.close(); camera = null; }
        if (reader != null) { reader.close(); reader = null; }
        if (stillReader != null) { stillReader.close(); stillReader = null; }
    }

    private static void disconnect(LocalSocket peer) {
        try { peer.shutdownInput(); } catch (IOException ignored) {}
        try { peer.shutdownOutput(); } catch (IOException ignored) {}
    }

    /** The activity is out of sight: let Android's camera go, but keep the guest's connection.
     *  iOS does not reconnect a stream that is cut, and its preview stayed frozen. */
    void pause() {
        paused = true;
        Log.i("iDroidCamera", "paused, " + (current != null ? "iOS connected" : "no stream"));
        releaseNow();
    }

    void resume() {
        if (!paused && !lost) return;
        paused = false;
        lost = false;
        retries = errors = 0;
        Client client = current;
        Log.i("iDroidCamera", "resumed, " + (client != null ? "iOS connected" : "no stream"));
        if (client != null) startWhenAllowed(client);
    }

    private void releaseNow() {
        if (Thread.currentThread() == thread) {
            releaseCamera();
        } else {
            CountDownLatch released = new CountDownLatch(1);
            if (handler.post(() -> {
                try { releaseCamera(); }
                finally { released.countDown(); }
            })) {
                try { released.await(1, TimeUnit.SECONDS); }
                catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
        }
    }

    @Override public void close() {
        Client peer;
        synchronized (this) {
            closed = true;
            peer = current;
            current = null;
        }
        if (peer != null) disconnect(peer.socket);
        try { listener.close(); } catch (IOException ignored) {}
        try { bound.close(); } catch (IOException ignored) {}
        path.delete();
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager != null) manager.unregisterAvailabilityCallback(availability);
        releaseNow();
        thread.quitSafely();
        socketThread.quitSafely();
    }
}
