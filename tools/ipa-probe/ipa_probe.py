#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ipa_probe.py — 在把 .ipa 推进 iDroid 之前，先判断它到底能不能跑。

iDroid 装 IPA 的能力是内置的（idroid-installd + iDroidInbox），但加密包
（App Store 原包）装进去也起不来，而失败信息很隐晦（常见是
"Executable is missing when installing ipa"，上游 #540）。这个脚本只做三件事：

  1. 读 .ipa：解析 Payload/*.app/Info.plist 与主二进制的 Mach-O 头，
     读 LC_ENCRYPTION_INFO(_64) 的 cryptid，判定是否加密；
  2. --push：调用 iDroid 自带的 scripts/install-ipa.sh 推进收件箱；
  3. --log：把 ikernel.log 里与安装/启动/渲染相关的行归类，省掉人工翻。

用法:
    ipa_probe.py app.ipa                     # 只体检
    ipa_probe.py app.ipa --json              # 机器可读
    ipa_probe.py app.ipa --push --serial X   # 体检通过后推送
    ipa_probe.py --log ikernel.log           # 日志判读

退出码:
    0 可以装          1 不是合法 .ipa      2 加密（跑不起来）
    3 主二进制缺失    4 没有 arm64 切片   5 推送失败
"""

import argparse
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import zipfile

# ---- Mach-O 常量 -----------------------------------------------------------
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
FAT_MAGIC_64 = 0xCAFEBABF

LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2C
LC_CODE_SIGNATURE = 0x1D
LC_VERSION_MIN_IPHONEOS = 0x25
LC_BUILD_VERSION = 0x32

CPU_ARCH_ABI64 = 0x01000000
CPU_TYPE_ARM = 12
CPU_TYPE_ARM64 = CPU_TYPE_ARM | CPU_ARCH_ABI64

EXIT_OK, EXIT_BAD_IPA, EXIT_ENCRYPTED, EXIT_NO_EXEC, EXIT_NO_ARM64, EXIT_PUSH = range(6)


def decode_cputype(cputype, subtype=0):
    names = {
        7: "i386", 0x01000007: "x86_64",
        CPU_TYPE_ARM: "arm", CPU_TYPE_ARM64: "arm64",
    }
    name = names.get(cputype, "cpu0x%x" % cputype)
    if cputype == CPU_TYPE_ARM64 and (subtype & 0xFF) == 2:
        name = "arm64e"
    return name


def _parse_thin(buf, base=0):
    """解析单个 Mach-O 头，返回 dict；无法识别返回 None。"""
    magic = struct.unpack_from("<I", buf, base)[0]
    if magic == MH_MAGIC_64:
        endian = "<"
        is64 = True
    elif magic == MH_CIGAM_64:
        endian = ">"
        is64 = True
    else:
        magic32 = struct.unpack_from("<I", buf, base)[0]
        if magic32 == 0xFEEDFACE:
            endian, is64 = "<", False
        elif magic32 == 0xCEFAEDFE:
            endian, is64 = ">", False
        else:
            return None

    hdr = base + (32 if is64 else 28)
    cputype, cpusubtype, filetype, ncmds, sizeofcmds = struct.unpack_from(
        endian + "iiIII", buf, base + 4
    )

    info = {
        "cputype": cputype,
        "cpusubtype": cpusubtype,
        "arch": decode_cputype(cputype, cpusubtype),
        "cryptid": 0,
        "signed": False,
        "minos": None,
        "ncmds": ncmds,
    }

    off = hdr
    for _ in range(ncmds):
        if off + 8 > len(buf):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", buf, off)
        if cmdsize < 8:
            break
        if cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64) and off + 20 <= len(buf):
            # cmd, cmdsize, cryptoff, cryptsize, cryptid
            cryptid = struct.unpack_from(endian + "I", buf, off + 16)[0]
            info["cryptid"] = cryptid
        elif cmd == LC_CODE_SIGNATURE:
            info["signed"] = True
        elif cmd == LC_VERSION_MIN_IPHONEOS and off + 12 <= len(buf):
            v = struct.unpack_from(endian + "I", buf, off + 8)[0]
            info["minos"] = "%d.%d.%d" % ((v >> 16) & 0xFFFF, (v >> 8) & 0xFF, v & 0xFF)
        elif cmd == LC_BUILD_VERSION and off + 16 <= len(buf):
            v = struct.unpack_from(endian + "I", buf, off + 12)[0]
            info["minos"] = "%d.%d.%d" % ((v >> 16) & 0xFFFF, (v >> 8) & 0xFF, v & 0xFF)
        off += cmdsize
    return info


def parse_macho(buf):
    """支持 fat / thin，返回所有切片的 list。"""
    if len(buf) < 4:
        return []
    be32 = struct.unpack_from(">I", buf, 0)[0]
    if be32 in (FAT_MAGIC, FAT_MAGIC_64):
        nfat = struct.unpack_from(">I", buf, 4)[0]
        slices = []
        entry = 8
        for _ in range(min(nfat, 32)):
            if be32 == FAT_MAGIC_64:
                if entry + 32 > len(buf):
                    break
                cputype, cpusubtype, offset, size = struct.unpack_from(">iiQQ", buf, entry)
                entry += 32
            else:
                if entry + 20 > len(buf):
                    break
                cputype, cpusubtype, offset, size, _align = struct.unpack_from(
                    ">iiIII", buf, entry
                )
                entry += 20
            if offset + 4 <= len(buf):
                info = _parse_thin(buf, offset)
                if info:
                    slices.append(info)
        return slices
    info = _parse_thin(buf)
    return [info] if info else []


def inspect(ipa_path):
    report = {
        "ipa": os.path.abspath(ipa_path),
        "exists": os.path.exists(ipa_path),
        "size": 0,
        "app_bundle": None,
        "bundle_id": None,
        "version": None,
        "min_os": None,
        "archs": [],
        "encrypted": None,
        "encrypted_slices": [],
        "signed": None,
        "executable": None,
        "executable_found": False,
        "verdict": None,
        "code": EXIT_OK,
        "next_step": "",
    }
    if not report["exists"]:
        report["verdict"] = "文件不存在"
        report["code"] = EXIT_BAD_IPA
        return report

    report["size"] = os.path.getsize(ipa_path)
    if not zipfile.is_zipfile(ipa_path):
        report["verdict"] = "不是 ZIP/IPA 归档"
        report["code"] = EXIT_BAD_IPA
        report["next_step"] = "确认后缀与来源，这不是一个 .ipa 包"
        return report

    with zipfile.ZipFile(ipa_path) as zf:
        names = zf.namelist()
        apps = sorted({n.split("/")[1] for n in names
                       if n.startswith("Payload/") and n.count("/") >= 1
                       and n.split("/")[1].endswith(".app")})
        if not apps:
            report["verdict"] = "没有 Payload/*.app（不是标准 .ipa）"
            report["code"] = EXIT_BAD_IPA
            return report

        bundle = apps[0]
        report["app_bundle"] = bundle
        prefix = "Payload/%s/" % bundle

        # Info.plist（二进制/xml 都吃）
        plist = {}
        if prefix + "Info.plist" in names:
            try:
                plist = plistlib.loads(zf.read(prefix + "Info.plist"))
            except Exception as exc:  # noqa: BLE001
                report["verdict"] = "Info.plist 解析失败: %s" % exc
                report["code"] = EXIT_BAD_IPA
                return report
        report["bundle_id"] = plist.get("CFBundleIdentifier")
        report["version"] = (plist.get("CFBundleShortVersionString")
                             or plist.get("CFBundleVersion"))
        report["min_os"] = plist.get("MinimumOSVersion")

        exe = plist.get("CFBundleExecutable")
        report["executable"] = exe
        exec_path = prefix + exe if exe else None
        if exec_path and exec_path in names:
            report["executable_found"] = True
            slices = parse_macho(zf.read(exec_path))
            report["archs"] = [s["arch"] for s in slices]
            report["encrypted_slices"] = [s["arch"] for s in slices if s["cryptid"]]
            report["signed"] = any(s["signed"] for s in slices)
            if slices:
                report["min_os"] = report["min_os"] or next(
                    (s["minos"] for s in slices if s["minos"]), None
                )
                report["encrypted"] = all(s["cryptid"] != 0 for s in slices)
            else:
                report["encrypted"] = None

    # ---- 结论 -------------------------------------------------------------
    if not report["executable_found"]:
        report["verdict"] = "主二进制不存在（%s）" % (report["executable"] or "CFBundleExecutable 缺失")
        report["code"] = EXIT_NO_EXEC
        report["next_step"] = (
            "这类包通常来自「壳没脱干净」或打包错误；iDroid 侧对应报错 "
            "Executable is missing when installing ipa（上游 #540）"
        )
    elif report["encrypted"]:
        report["verdict"] = "加密的 IPA（cryptid≠0），装进去也起不来"
        report["code"] = EXIT_ENCRYPTED
        report["next_step"] = (
            "App Store 原包就是这种。iDroid 只跑未加密包；"
            "请换一个已解密的包，或自行用 Xcode 编译的开源 App 验证链路"
        )
    elif "arm64" not in report["archs"] and "arm64e" not in report["archs"]:
        report["verdict"] = "没有 arm64 切片（%s）" % (", ".join(report["archs"]) or "无")
        report["code"] = EXIT_NO_ARM64
        report["next_step"] = "iDroid 只接受 arm64 的 iOS App"
    else:
        report["verdict"] = "体检通过，可以推进 iDroid"
        report["code"] = EXIT_OK
        report["next_step"] = "用 --push 推进收件箱，或直接在手机上分享给 iDroid"
    return report


def human_report(r):
    def g(k, default="—"):
        v = r.get(k)
        return default if v in (None, "", []) else v

    size = r.get("size") or 0
    lines = [
        "文件      : %s" % r["ipa"],
        "大小      : %.1f MB" % (size / 1048576.0) if size else "大小      : —",
        "Bundle    : %s" % g("app_bundle"),
        "标识/版本 : %s / %s" % (g("bundle_id"), g("version")),
        "架构      : %s" % g("archs"),
        "最低 iOS  : %s" % g("min_os"),
        "签名      : %s" % ("有 LC_CODE_SIGNATURE" if r.get("signed") else "无/未检测到"),
        "加密      : %s" % (
            "是（cryptid≠0）" if r.get("encrypted")
            else ("否" if r.get("encrypted") is False else "未判定")
        ),
        "",
        "结论      : %s" % g("verdict"),
        "下一步    : %s" % g("next_step"),
    ]
    return "\n".join(lines)


def push(ipa_path, serial=None, script=None):
    script = script or shutil.which("scripts/install-ipa.sh")
    if not script or not os.path.exists(script):
        for cand in ("scripts/install-ipa.sh", "../scripts/install-ipa.sh",
                     "iDroid/scripts/install-ipa.sh"):
            if os.path.exists(cand):
                script = cand
                break
    if not script or not os.path.exists(script):
        print("找不到 iDroid 自带的 scripts/install-ipa.sh，用 --script 指定路径",
              file=sys.stderr)
        return EXIT_PUSH
    cmd = ["bash", script]
    if serial:
        cmd += ["--serial", serial]
    cmd.append(ipa_path)
    print("执行: %s" % " ".join(cmd))
    return subprocess.call(cmd)


LOG_PATTERNS = [
    ("安装/收件箱", r"installd|iDroidInbox|lakectl|appinstalld"),
    ("启动链", r"launchd|bootstrap_look_up|SpringBoard|backboardd"),
    ("渲染/GPU", r"WebKit\.GPU|TwoPlaneBlend|fixed_frag_lph_cph|metal2vulkan|reims|vkCreate"),
    ("网络/DNS", r"getaddrinfo|resolv|no DNS|NSURLErrorDomain|nw_"),
    ("进程崩溃", r"host fault|signal 1[01]|brk|abort\(\)|EXC_BAD"),
    ("音频/触觉", r"AudioTrack|audiomxd|haptic"),
]


def triage_log(path, top=6):
    import re
    with open(path, "r", errors="replace") as fh:
        lines = fh.readlines()
    print("日志: %s（%d 行）\n" % (path, len(lines)))
    print("%-12s %s" % ("类别", "命中行数"))
    for name, pat in LOG_PATTERNS:
        rx = re.compile(pat, re.I)
        hits = [ln.rstrip() for ln in lines if rx.search(ln)]
        print("%-12s %d" % (name, len(hits)))
        for ln in hits[:top]:
            print("    " + (ln[:200]))
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="在推进 iDroid 之前体检 .ipa，并可按需推送 / 判读日志")
    ap.add_argument("target", nargs="?", help="待体检的 .ipa")
    ap.add_argument("--json", action="store_true", help="输出 JSON")
    ap.add_argument("--push", action="store_true", help="体检通过后调用 install-ipa.sh")
    ap.add_argument("--serial", help="adb 设备序列号")
    ap.add_argument("--script", help="install-ipa.sh 路径（默认自动找）")
    ap.add_argument("--log", help="改为判读一个 ikernel.log")
    args = ap.parse_args()

    if args.log:
        return triage_log(args.log)
    if not args.target:
        ap.error("需要 .ipa 路径，或用 --log <ikernel.log>")

    report = inspect(args.target)
    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    else:
        print(human_report(report))

    if args.push:
        if report["code"] != EXIT_OK:
            print("\n体检未通过，已跳过推送。", file=sys.stderr)
            return report["code"]
        return push(args.target, args.serial, args.script) or report["code"]
    return report["code"]


if __name__ == "__main__":
    sys.exit(main())
