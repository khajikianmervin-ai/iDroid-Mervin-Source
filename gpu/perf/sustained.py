#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure SurfaceFlinger presents throughout one framebench gesture, or replay its JSON."""

import argparse
from bisect import bisect_right
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shlex
import statistics
import subprocess
import time


def summary(record, hz):
    start, end = record["start_ns"], record["end_ns"]
    frames = record["timestamps_ns"]
    capture_complete = record.get("capture_gaps") == []
    if (end <= start or (frames and (frames[0] < start or frames[-1] > end))
            or (len(frames) < 2 and not capture_complete)
            or any(b <= a for a, b in zip(frames, frames[1:]))):
        raise ValueError("incomplete or unordered display timestamps")
    intervals = [(b - a) / 1e6 for a, b in zip(frames, frames[1:])]
    longest_interval = max(intervals, default=None)
    quantiles = (statistics.quantiles(intervals, n=1000, method="inclusive")
                 if len(intervals) > 1 else [intervals[0] if intervals else None] * 999)
    def ms_or_none(value):
        return round(value, 2) if value is not None else None
    period = 1000 / hz
    # Only compare refresh misses for a complete capture with a matching fixed display period.
    periods = record.get("refresh_periods_ns", [])
    fixed = (bool(intervals) and capture_complete and len(periods) == 1
             and abs(periods[0] - 1e9 / hz) <= 0.02 * 1e9 / hz)
    missed = [max(0, int(ms / period + 0.5) - 1) for ms in intervals] if fixed else []
    single_miss = missed.count(1)
    on_time = missed.count(0)
    seconds = (end - start) / 1e9
    per_second = [0] * ((end - start) // 1_000_000_000)
    for t in frames:
        index = (t - start) // 1_000_000_000
        if index < len(per_second):
            per_second[index] += 1
    after_down = (frames[0] - start) / 1e6 if frames else None
    before_up = (end - frames[-1]) / 1e6 if frames else None
    result = dict(seconds=round(seconds, 3), frames=len(frames), moves=record.get("moves"),
                fps=round(len(frames) / seconds, 2), median_ms=ms_or_none(statistics.median(intervals) if intervals else None),
                p95_ms=ms_or_none(quantiles[949]), p99_ms=ms_or_none(quantiles[989]),
                p99_9_ms=ms_or_none(quantiles[998]), max_ms=ms_or_none(longest_interval),
                estimated_missed_refreshes=sum(missed) if fixed else None, gaps_over_100ms=sum(ms > 100 for ms in intervals),
                worst_full_second_frames=min(per_second, default=None),
                first_present_after_down_ms=ms_or_none(after_down),
                last_present_before_up_ms=ms_or_none(before_up),
                battery_c=record.get("battery_c"), capture_gaps=record.get("capture_gaps"),
                target_hz=hz, refresh_periods_ns=periods, inset_percent=record.get("inset_percent", 0))
    if "start_screen" in record:
        result["start_screen"] = record["start_screen"]
    if capture_complete:
        # A stalled guest may not present any picture during the entire gesture.
        spans = [(after_down, "after_down"), (before_up, "before_up")] if frames else [
            ((end - start) / 1e6, "entire_gesture")
        ]
        if longest_interval is not None:
            spans.insert(1, (longest_interval, "between_presents"))
        duration, location = max(spans, key=lambda span: span[0])
        result["longest_without_new_present"] = {"ms": round(duration, 2), "location": location}
    cadence = dict(no_estimated_miss=on_time, missed_one_refresh=single_miss,
                   missed_multiple_refreshes=len(missed) - on_time - single_miss)
    result["present_intervals"] = cadence if fixed else None
    if "ready_ns" in record:
        ready = record["ready_ns"]
        if len(ready) != len(frames):
            raise ValueError("ready times do not match the presented frame records")
        paired = late_ready = 0
        for i, slots in enumerate(missed):
            if not slots:
                continue
            a, b = ready[i], ready[i + 1]
            if a is None or b is None or not (0 < a <= frames[i] and a <= b <= frames[i + 1]):
                continue
            paired += 1
            # Use the same nearest-refresh cutoff for both stages. Readiness
            # and presentation can each vary within a refresh period.
            if (b - a) * hz >= 1_500_000_000:
                late_ready += 1
        if fixed:
            cadence.update(missed_with_ready_pair=paired, ready_gap_at_least_1_5_periods=late_ready)
        ages = [(present - t) / 1e6 for present, t in zip(frames, ready) if t is not None and 0 < t <= present]
        result["ready_to_present_ms"] = {"frames": len(ages)}
        if ages:
            p95 = statistics.quantiles(ages, n=100, method="inclusive")[94] if len(ages) > 1 else ages[0]
            result["ready_to_present_ms"].update(median=round(statistics.median(ages), 2),
                                                 p95=round(p95, 2), maximum=round(max(ages), 2))
    return result


def parse_latency(output, ready_times=None):
    lines = output.splitlines()
    period = int(lines[0]) if lines and lines[0].strip().isdigit() else 0
    if not period:
        raise ValueError("SurfaceFlinger returned no refresh period for the selected layer")
    frames = set()
    for line in lines[1:]:
        fields = line.split()
        if len(fields) == 3:
            present = int(fields[1])
            if 0 < present < (1 << 63) - 1:
                frames.add(present)
                ready = int(fields[2])
                if ready_times is not None and 0 < ready <= present:
                    # Different buffers can share one actual present timestamp.
                    # Keep the display sample while omitting an ambiguous ready time.
                    if ready_times.setdefault(present, ready) != ready:
                        ready_times[present] = None
    return period, frames


def check_start_screen(reference, screenshot):
    from PIL import Image, ImageChops, ImageStat

    def thumbnail(data):
        with Image.open(io.BytesIO(data)) as image:
            w, h = image.size
            # Compare the page content without the status bar or bottom gesture area.
            crop = image.crop((w // 24, h // 12, w - w // 24, h - h // 12))
            return w / h, crop.convert("RGB").resize((64, 96), Image.Resampling.BOX)

    expected_aspect, expected = thumbnail(reference)
    aspect, actual = thumbnail(screenshot)
    if abs(aspect / expected_aspect - 1) > 0.01:
        raise ValueError("starting display aspect ratio differs from the reference")
    delta = statistics.mean(ImageStat.Stat(ImageChops.difference(expected, actual)).mean)
    if delta > 12:
        raise ValueError(f"starting screen differs from the reference (mean RGB difference {delta:.2f}/255)")
    return dict(reference_sha256=hashlib.sha256(reference).hexdigest(), mean_rgb_delta=round(delta, 3))


def capture(args):
    adb = [args.adb] + (["-s", args.serial] if args.serial else [])

    def shell(command):
        return subprocess.check_output([*adb, "shell", command], text=True, timeout=12)

    def check_focus():
        windows = shell("dumpsys window displays")
        if "mCurrentFocus=" not in windows:
            windows = shell("dumpsys window")
        if not any("mCurrentFocus=" in line and args.package + "/" in line for line in windows.splitlines()):
            raise ValueError(f"{args.package} lost foreground focus")

    def temperature():
        match = re.search(r"temperature:\s*(-?\d+)", shell("dumpsys battery"))
        return int(match[1]) / 10 if match else None

    check_focus()
    layers = re.findall(r"^(?:RequestedLayerState\{)?(iDroid panel#\d+)(?: [^}\n]*\})?\s*$",
                        shell("dumpsys SurfaceFlinger --list"), re.MULTILINE)
    if len(layers) != 1:
        raise ValueError(f"expected one iDroid panel, found {layers}")
    layer = layers[0]
    sizes = re.findall(r"(?:Physical|Override) size:\s*(\d+)x(\d+)", shell("wm size"))
    if not sizes:
        raise ValueError("unable to read Android display size")
    width, height = sizes[-1]
    timestamps, gaps, periods = set(), [], set()
    ready_times = {}
    last = None
    sampled = False

    def sample():
        nonlocal last, sampled
        period, current = parse_latency(shell("dumpsys SurfaceFlinger --latency " + shlex.quote(layer)), ready_times)
        periods.add(period)
        if current:
            if sampled and last is None and len(current) >= 127:
                gaps.append([0, min(current)])
            elif last is not None and max(current) > last and current.isdisjoint(timestamps):
                gaps.append([last, min(t for t in current if t > last)])
            elif last is not None and max(current) < last:
                raise ValueError("display latency history moved backwards")
            last = max(current)
            timestamps.update(current)
        sampled = True

    start_screen = None
    if args.start_screen:
        display = ["-d", str(args.screen_id)] if args.screen_id is not None else []
        reference = args.start_screen.read_bytes()
        screenshot = subprocess.check_output([*adb, "exec-out", "screencap", *display, "-p"], timeout=12)
        start_screen = check_start_screen(reference, screenshot)
        check_focus()
    before = temperature()
    sample()
    command = (f"am instrument -w -r -e seconds {args.seconds} -e axis {args.axis} -e insetPercent {args.inset_percent} "
               f"-e width {width} -e height {height} dev.idroid.framebench/.Drag")
    proc = subprocess.Popen([*adb, "shell", command], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    began = time.monotonic()
    next_focus = began + 2
    try:
        while proc.poll() is None:
            now = time.monotonic()
            if now > began + args.seconds + 20:
                raise TimeoutError("input instrumentation did not finish")
            if now >= next_focus:
                check_focus()
                next_focus = now + 2
            sample()
            time.sleep(0.15)
        sample()
        check_focus()
    finally:
        if proc.poll() is None:
            try:
                shell("am force-stop dev.idroid.framebench")
            finally:
                proc.kill()
                proc.wait()
    output = proc.communicate()[0]
    fields = dict(re.findall(r"INSTRUMENTATION_RESULT: (startNs|endNs|moves|downEventNs|upEventNs|insetPercent)=(\d+)", output))
    if proc.returncode or not {"startNs", "endNs", "moves"} <= fields.keys() or "INSTRUMENTATION_CODE: -1" not in output:
        raise ValueError("input instrumentation failed: " + output[-500:])
    if int(fields.get("insetPercent", "0")) != args.inset_percent:
        raise ValueError("installed framebench did not apply the requested inset")
    start, end = int(fields["startNs"]), int(fields["endNs"])
    frames = sorted(t for t in timestamps if start <= t <= end)
    record = dict(start_ns=start, end_ns=end, moves=int(fields["moves"]), axis=args.axis, layer=layer,
                  down_event_ns=int(fields["downEventNs"]) if "downEventNs" in fields else None,
                  up_event_ns=int(fields["upEventNs"]) if "upEventNs" in fields else None,
                  display_size=[int(width), int(height)], inset_percent=args.inset_percent, battery_c=[before, temperature()],
                  refresh_periods_ns=sorted(periods), timestamps_ns=frames, ready_ns=[ready_times.get(t) for t in frames],
                  capture_gaps=[g for g in gaps if g[1] >= start and g[0] <= end])
    if start_screen is not None:
        record["start_screen"] = start_screen
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--replay", type=Path)
    mode.add_argument("--output", type=Path, help="save the timestamps of a new gesture")
    parser.add_argument("--seconds", type=int, default=120)
    parser.add_argument("--axis", choices=["horizontal", "vertical"], default="horizontal")
    parser.add_argument("--inset-percent", type=int, default=0,
                        help="lead in by this percentage of the screen before oscillating (0-20)")
    parser.add_argument("--hz", type=int, default=120)
    parser.add_argument("--package", default="dev.idroid.panel")
    parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL"))
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--start-screen", type=Path, help="compare the visible page with this reference PNG before injecting input (requires Pillow)")
    parser.add_argument("--screen-id", type=int, help="physical display ID for the starting screenshot on a multi-display device")
    args = parser.parse_args()
    if args.seconds < 1 or args.hz < 1:
        parser.error("duration and target refresh must be positive")
    if not 0 <= args.inset_percent <= 20:
        parser.error("inset must be between 0 and 20 percent")
    if args.replay and args.start_screen:
        parser.error("--start-screen requires a new capture")
    if args.screen_id is not None and not args.start_screen:
        parser.error("--screen-id requires --start-screen")
    record = json.loads(args.replay.read_text()) if args.replay else capture(args)
    if args.output:
        args.output.write_text(json.dumps(record))
    result = summary(record, args.hz)
    print(json.dumps(result, indent=2))
    if record.get("capture_gaps"):
        raise SystemExit("latency ring lost overlap during the gesture; repeat the capture")


if __name__ == "__main__":
    main()
