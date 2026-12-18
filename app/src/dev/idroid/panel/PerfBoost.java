// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.InterruptedIOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * A dynamic CPU and GPU boost while iOS is being touched, where the user gave iDroid root: the
 * phone's own boost floors go up at a touch and come down HOLD_S seconds after the last one, and
 * when the panel leaves the screen. Nothing is held while iOS only shows something (a video, an
 * idle Home Screen).
 *
 * <p>Why: iOS's frame work (SpringBoard, backboardd, the widget renderer, the host's GPU
 * threads) is bursty, and phones whose power HAL has no performance hint sessions let the
 * governors sit at idle clocks between frames: the GPU at its lowest step, the big cores well
 * under 1 GHz. Android boosts its own apps from the power HAL (on app launches, expensive
 * rendering), but iOS's launches and animations are not Android's and get none of it. On a
 * OnePlus 12 (SM8650) a 50% floor and 500 MHz took the frames that missed their refresh from
 * about 16% to 7% in a swipe test.
 *
 * <p>Only with touches: held throughout, the top-app floor kept every thread of the app in
 * front clocked up through videos and idle screens, and the same phone reached its skin
 * temperature's severe throttling (50 C), which caps the big cores at half speed and the GPU at
 * 680 MHz: worse than no floor. A touch is where the bursts start (a swipe, a scroll's fling,
 * an app's launch): the root loop waits on a FIFO the panel writes on touches, at most every
 * TOUCH_MS, so the floors go up at once.
 *
 * <p>What: the phone's own. Where the power HAL is libperfmgr (Pixels, and many ROMs: LineageOS,
 * YAAP), /vendor/etc/powerhint.json gives the floors it sets for its own heavy frames
 * (EXPENSIVE_RENDERING, else INTERACTION): the GPU's and the CPU clusters' minimum clocks, the
 * top-app and foreground uclamp.min, the cache and memory bus. Those, tuned for the hardware by
 * the ROM, are what a touch raises. Elsewhere: Adreno's GPU minimum at the lowest step at or
 * above 500 MHz, and the top-app uclamp.min at 50.
 *
 * <p>Only where the power HAL has no performance hint sessions ({@link #possible}), and then
 * whenever the privileged bridge in Settings can reach root (Auto or Direct Root on a
 * rooted phone, {@link HostPrivilege#hasRootCapability}). Shizuku over adb runs as the shell
 * user, which may not write these files.
 */
final class PerfBoost {
    private static final String TAG = "iDroid";
    private static final ExecutorService worker = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "perf-boost");
        t.setDaemon(true);
        return t;
    });
    private static final String DIR = "/data/local/tmp/";
    /**
     * "path floor values rest" per line: the floors a touch raises. values: the power HAL's
     * values for the node, comma-separated in its order, and rest the index of the one it holds
     * with no hint on; restore() puts back the one the HAL has chosen now, else that one. "- -"
     * where no HAL keeps the node.
     */
    private static final String FLOORS = DIR + "idroid-perf-boost.floors";
    /** "path value" per line: what to put back where no HAL keeps a node. Present only while raised. */
    private static final String SAVED = DIR + "idroid-perf-boost.saved";
    private static final String LOOP = DIR + "idroid-perf-boost.sh";
    private static final String LOOP_PID = DIR + "idroid-perf-boost.pid";
    private static final String POWERHINT = "/vendor/etc/powerhint.json";
    private static final String HAL = "android.hardware.power.IPower/default";
    private static final String PACKAGE = "dev.idroid.panel";
    private static final String KGSL = "/sys/class/kgsl/kgsl-3d0/devfreq/";
    private static final String TOP_APP_UCLAMP = "/dev/cpuctl/top-app/cpu.uclamp.min";
    private static final long GPU_MIN_HZ = 500_000_000L;
    private static final int HOLD_S = 3;
    private static final long TOUCH_MS = 200;

    /**
     * "sh LOOP run FLOORS SAVED PID FIFO": while the app runs, raises the floors for HOLD_S
     * seconds after a touch (and at its start: the panel coming up animates), re-applying them
     * each second meanwhile. "sh LOOP restore FLOORS SAVED": puts back a raise an ended loop
     * left.
     *
     * <p>What is put back: for a node the power HAL keeps, the value the HAL has chosen for it
     * now (its dump's node index into the node's values), not the value seen before the raise.
     * Other boosters write these files for a moment too (an app launch's): a value seen and put
     * back would keep their boost for good, the CPU clusters' minimums near their maximums.
     * For a node no HAL keeps, the value seen before the raise, or written by another while it
     * held. A value read with a fraction ("40.00") matches its integer.
     */
    private static final String LOOP_SCRIPT = String.join("\n",
            "M=$1; C=$2; S=$3; P=$4; F=$5",
            "set -A p; set -A v; set -A r; set -A z; set -A s",
            "n=0; while read a b c d; do p[n]=$a; v[n]=$b; r[n]=$c; z[n]=$d; n=$((n+1)); done < $C",
            "if [ -f $S ]; then while read a b; do i=0; while [ $i -lt $n ]; do [ \"${p[i]}\" = \"$a\" ] && s[i]=$b; i=$((i+1)); done; done < $S; fi",
            "restore() {",
            "  h=$(dumpsys " + HAL + " 2>/dev/null)",
            "  i=0",
            "  while [ $i -lt $n ]; do",
            "    x=${s[i]}",
            "    if [ \"${r[i]}\" != - ]; then",
            "      set -A w -- $(echo ${r[i]} | tr , ' ')",
            "      k=$(echo \"$h\" | awk -F '\\t' -v q=\"${p[i]}\" '$2 == q { print $3; exit }')",
            "      case \"$k\" in ''|*[!0-9]*) k=${z[i]};; esac",
            "      x=${w[k]}",
            "    fi",
            "    [ -n \"$x\" ] && echo $x > ${p[i]} 2>/dev/null",
            "    i=$((i+1))",
            "  done",
            "  rm -f $S",
            "}",
            "if [ $M = restore ]; then [ -f $S ] && restore; exit 0; fi",
            "echo $$ > $P",
            "exec 3<> $F",
            "b=0; last=$SECONDS",
            "while pidof " + PACKAGE + " >/dev/null; do",
            "  if [ $((SECONDS - last)) -lt " + HOLD_S + " ]; then",
            "    ch=0; i=0",
            "    while [ $i -lt $n ]; do",
            "      c=$(cat ${p[i]} 2>/dev/null)",
            "      if [ \"${c%%.*}\" != \"${v[i]}\" ]; then",
            "        s[i]=$c; ch=1; echo ${v[i]} > ${p[i]} 2>/dev/null",
            "      elif [ $b = 0 ]; then s[i]=$c; ch=1; fi",
            "      i=$((i+1))",
            "    done",
            "    b=1",
            "    if [ $ch = 1 ]; then",
            "      i=0; : > $S.t; while [ $i -lt $n ]; do echo \"${p[i]} ${s[i]}\" >> $S.t; i=$((i+1)); done; mv $S.t $S",
            "    fi",
            "  elif [ $b = 1 ]; then restore; b=0; fi",
            "  if [ ! -p $F ]; then last=$SECONDS; sleep 1",  // no FIFO: held throughout
            "  elif read -t 1 -u3 x; then last=$SECONDS; while read -t 0.01 -u3 x; do :; done; fi",
            "done",
            "[ $b = 1 ] && restore",
            "rm -f $P",
            "");

    /** A raise an ended loop left, put back; an earlier version's leftovers, dropped. */
    private static final String RESTORE_SAVED =
            "[ -f " + LOOP + " ] && [ -f " + FLOORS + " ] && grep -q '^M=' " + LOOP + " && sh " + LOOP
                    + " restore " + FLOORS + " " + SAVED + "; rm -f " + SAVED + "; ";
    private static final String STOP_LOOP =
            "[ -f " + LOOP_PID + " ] && kill $(cat " + LOOP_PID + ") 2>/dev/null; rm -f " + LOOP_PID + "; ";

    private static volatile boolean on;
    private static volatile String fifo;
    private static FileDescriptor touchFd;  // UI thread
    private static long lastTouch;  // UI thread, uptime ms

    private PerfBoost() {}

    /**
     * Whether the boost is wanted and can run: the phone's power HAL has no performance hint
     * sessions (where it has them, gpu/host/frame_hint.hpp's session over the host's frame
     * threads boosts them the way Android boosts a game's), and the bridge can reach root.
     */
    static boolean possible(Context ctx) {
        if (hintSessions(ctx)) return false;
        HostPrivilege.getMode(ctx);
        return HostPrivilege.hasRootCapability() && HostPrivilege.hasSuBinary();
    }

    private static Boolean sessions;

    /** Whether the power HAL takes performance hint sessions (a preferred update rate of 0 or more). */
    private static boolean hintSessions(Context ctx) {
        if (sessions == null) {
            boolean has = false;
            if (android.os.Build.VERSION.SDK_INT >= 31) {
                android.os.PerformanceHintManager m = ctx.getSystemService(android.os.PerformanceHintManager.class);
                has = m != null && m.getPreferredUpdateRateNanos() >= 0;
            }
            sessions = has;
            if (has) Log.i(TAG, "perf boost: off, the power HAL takes hint sessions");
        }
        return sessions;
    }

    static void enter(Context ctx) {
        if (on || !possible(ctx)) return;
        on = true;
        File f = new File(ctx.getFilesDir(), "perf-boost.fifo");
        try {
            if (!f.exists()) Os.mkfifo(f.getPath(), 0600);
            fifo = f.getPath();
        } catch (ErrnoException e) {
            fifo = null;
            Log.w(TAG, "perf boost: no touch FIFO", e);
        }
        String fifoArg = fifo == null ? "/dev/null" : fifo;
        worker.execute(() -> {
            if (!on) return;
            List<String[]> floors = halFloors(su("cat " + POWERHINT + " 2>/dev/null"));
            StringBuilder lines = new StringBuilder();
            for (String[] fl : floors) lines.append(fl[0]).append(' ').append(fl[1]).append(' ').append(fl[2]).append(' ').append(fl[3]).append('\n');
            String source = floors.isEmpty() ? "default" : "power HAL";
            String defaults = floors.isEmpty()
                    ? "G=$(for f in $(cat " + KGSL + "available_frequencies 2>/dev/null); do [ $f -ge "
                    + GPU_MIN_HZ + " ] && echo $f; done | sort -n | head -1); "
                    + ": > " + FLOORS + "; [ -n \"$G\" ] && echo \"" + KGSL + "min_freq $G - -\" >> " + FLOORS + "; "
                    + "[ -f " + TOP_APP_UCLAMP + " ] && echo \"" + TOP_APP_UCLAMP + " 50 - -\" >> " + FLOORS + "; "
                    : "cat > " + FLOORS + " <<'EOF'\n" + lines + "EOF\n";
            String out = su(STOP_LOOP + RESTORE_SAVED + defaults
                    + "cat > " + LOOP + " <<'EOF'\n" + LOOP_SCRIPT + "EOF\n"
                    + "setsid sh " + LOOP + " run " + FLOORS + " " + SAVED + " " + LOOP_PID + " " + fifoArg
                    + " </dev/null >/dev/null 2>&1 & "
                    + "sleep 0.3; echo floors:; cat " + FLOORS + "; echo now:; "
                    + "while read a b c d; do echo \"$a $(cat $a 2>/dev/null)\"; done < " + FLOORS);
            Log.i(TAG, "perf boost on (" + source + "): " + (out == null ? "no root" : out.replace('\n', ' ')));
        });
    }

    static void exit() {
        if (!on) return;
        on = false;
        closeTouch();
        worker.execute(() -> {
            String out = su(STOP_LOOP + RESTORE_SAVED + "echo now:; while read a b c d; do echo \"$a $(cat $a 2>/dev/null)\"; "
                    + "done < " + FLOORS);
            Log.i(TAG, "perf boost off: " + (out == null ? "no root" : out.replace('\n', ' ')));
        });
    }

    /** A touch on the panel (UI thread): the floors hold for HOLD_S seconds more. */
    static void touched() {
        if (!on || fifo == null) return;
        long now = SystemClock.uptimeMillis();
        if (now - lastTouch < TOUCH_MS) return;
        lastTouch = now;
        try {
            if (touchFd == null)  // ENXIO until the loop has it open
                touchFd = Os.open(fifo, OsConstants.O_WRONLY | OsConstants.O_NONBLOCK | OsConstants.O_CLOEXEC, 0);
            Os.write(touchFd, new byte[]{'\n'}, 0, 1);
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.EAGAIN) closeTouch();  // no reader (yet, or any more)
        } catch (InterruptedIOException e) {
            closeTouch();
        }
    }

    private static void closeTouch() {
        if (touchFd == null) return;
        try { Os.close(touchFd); } catch (ErrnoException ignored) { }
        touchFd = null;
    }

    /**
     * The file floors of libperfmgr's heavy-frame hint, EXPENSIVE_RENDERING (else INTERACTION):
     * {path, value, the node's values comma-separated, the index of its value with no hint on
     * (DefaultIndex, else the last)} for each of its actions on a file node.
     * Empty: no such file, hint or node.
     */
    static List<String[]> halFloors(String json) {
        List<String[]> floors = new ArrayList<>();
        if (json == null || json.trim().isEmpty()) return floors;
        try {
            JSONObject root = new JSONObject(json);
            Map<String, String[]> nodes = new HashMap<>();
            JSONArray all = root.getJSONArray("Nodes");
            for (int i = 0; i < all.length(); i++) {
                JSONObject n = all.getJSONObject(i);
                String path = n.optString("Path", "");
                JSONArray values = n.optJSONArray("Values");
                // Property nodes (a system property, not a file) are left to the HAL.
                if (!path.startsWith("/") || "Property".equals(n.optString("Type")) || values == null
                        || values.length() == 0) continue;
                StringBuilder list = new StringBuilder();
                for (int j = 0; j < values.length(); j++) {
                    String v = values.getString(j);
                    if (!v.matches("[0-9]+")) { list = null; break; }
                    if (j > 0) list.append(',');
                    list.append(v);
                }
                int rest = n.optInt("DefaultIndex", values.length() - 1);
                if (rest < 0 || rest >= values.length()) rest = values.length() - 1;
                if (list != null)
                    nodes.put(n.getString("Name"), new String[]{path, list.toString(), Integer.toString(rest)});
            }
            JSONArray actions = root.getJSONArray("Actions");
            for (String hint : new String[]{"EXPENSIVE_RENDERING", "INTERACTION"}) {
                for (int i = 0; i < actions.length(); i++) {
                    JSONObject a = actions.getJSONObject(i);
                    if (!hint.equals(a.optString("PowerHint")) || a.has("Type")) continue;  // Type: DoHint/EndHint/MaskHint
                    String[] node = nodes.get(a.optString("Node"));
                    String value = a.optString("Value", "");
                    if (node != null && value.matches("[0-9]+")) floors.add(new String[]{node[0], value, node[1], node[2]});
                }
                if (!floors.isEmpty()) break;
            }
        } catch (Exception e) {
            Log.w(TAG, "perf boost: cannot read " + POWERHINT, e);
            floors.clear();
        }
        return floors;
    }

    /** The output of a root shell script, or null without root. */
    private static String su(String script) {
        try {
            Process p = new ProcessBuilder("su", "-c", script).redirectErrorStream(true).start();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[512];
            for (int n; (n = p.getInputStream().read(buf)) > 0; ) out.write(buf, 0, n);
            p.waitFor();
            return out.toString().trim();
        } catch (Throwable t) {
            return null;
        }
    }
}
