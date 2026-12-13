# Triage index: 417 open issues clustered into 12 root causes

I read every open issue in this repo (titles of all 417, full text of the most-discussed ones)
and clustered them. Below is the index, so the list can be navigated without opening each
report. Numbers come straight from the API; the clustering is mine.

**Snapshot (2026-12-13):** 417 open / 295 closed (712 total) · 198 of the open issues were
opened today · 357 since Dec 12 · 60 before Dec 11. Open issues+PRs: 542.

| Cluster | Symptoms | Representative issues |
| --- | --- | --- |
| v0.7 / 0.7.1 rendering regression | GPU path falls back to CPU, black wallpaper, no Liquid Glass, SpringBoard reload, "worse than 0.6" | #1384 #1394 #1403 #1423 #1428 #1434 #1435 #1448 #1456 |
| Boot failure | Apple logo, `/sbin/launchd` status 0x5/0x6, guest breakpoint, `abort()` | #885 #1193 #1008 #813 #816 #1141 #1272 #1300 #1407 |
| Host kernel panic / whole-phone reboot | Android reboots when iOS starts, `ERROR_DEVICE_LOST` | #1089 #1298 #1026 #1303 #1197 #1257 #1104 #1162 |
| Network | Wi-Fi shown off, no DNS, IPv6 ignored, VPN kills it, App Store / Apple ID | #210 #789 #979 #1319 #1042 #1418 #958 |
| Wallpaper / PosterBoard / clock | wallpaper never loads, cannot save, editor flashing, notification-centre clock gone | #691 #1137 #1105 #1343 #1205 #1152 #1034 |
| Performance | 10–20 fps, input lag, dropped frames at 120 Hz | #671 #864 #534 #1072 #1199 #612 #1059 |
| Camera / recording / video | colour swap in Photos, recording refuses to start, playback fails | #481 #717 #1154 #975 #1155 #1368 |
| Safari / WebKit | blank search results, black pages, iframe white page, downloads not saved | #1378 #760 #738 #377 #530 #1327 |
| Third-party apps | Telegram / Instagram crash after login, Unity black screen, osu! / GarageBand | #697 #742 #1079 #694 #998 #572 #1121 #461 |
| Install / firmware / persistence | firmware download stalls, false "low space", IPA refused, deleted apps return | #200 #1123 #602 #157 #786 #540 #403 |
| Input / audio / layout | edge gestures never reach iOS, keyboard crash, haptics ahead of ringtone, letterboxing | #87 #673 #741 #429 #1097 #1108 |
| Low-information reports | title is `k`, `read`, a username or an e-mail | #1340 #956 #1342 #1411 |

**Two things stand out.**

1. The v0.7 wave is one bug, not 150. The reports span Adreno 750/830/840, Mali-G615/G610/G720
   and Exynos, and all of them say "0.6 was fine" — that reads as a default branch of the
   render path changing, not a per-GPU incompatibility. Per-device fixing will not converge;
   rolling back that default, or gating it per GPU family, would collapse most of the list.
2. The host **kernel panic** class (#1089 traces it to ADPF `threadIds` overflow in
   `createSession` / `setThreads`) is the only category that damages the user's own device, so
   it probably outranks any rendering defect.

**Process suggestions that would shrink this list faster than bug fixes** — make the log ZIP
mandatory in the bug form (KNOWN-ISSUES already closes reports without logs after a week);
auto-tag titles under ~15 characters with `needs-info`; route GPU-support requests to
Discussions at the first screen of the form; and split multi-bug reports (#400, #703, #836,
#1017) — they cannot be closed or verified as written.

I have not modified anything; this is an index only. Happy to turn any cluster into a
per-cluster page with device matrix if that is useful.
