# iDroid：Apple 账号登入 / Safari 打不开网页 —— 取证与上报方案

> 结论先行：这两件事**不是一个问题**，能拿到的证据价值也完全不同。本文只讲「点测、点抓、点发」，照着做大约 15 分钟。

---

## 一、先把性质分清

### 1. Apple 账号登入不了 = 设计如此，不是 bug

`tools/fwprep/launchd.go` 里的 `launchdDisabledLabels` 会把下面这些 daemon **从 firmware 的 `launchd.plist` 里直接删掉**（不是禁用，是删，launchd 连 MachService 都不会注册）：

- `com.apple.akd`（AuthKit / GrandSlam，登录认证本体）
- `com.apple.appleaccountd`、`com.apple.appleidsetupd`
- `com.apple.cdpd`（iCloud 钥匙串 / 设备信任）
- `com.apple.apsd`（推送，两步验证验证码靠它）
- `com.apple.cloudd`、`com.apple.devicecheckd`、`com.apple.identityservicesd`、`com.apple.fairplayd.H2`

注释里写得明白：iCloud / Apple ID / Store / Wallet / Finance 这一组，属于「没有前台 App 依赖的非必要服务」。所以点「继续」没反应是**预期行为**——XPC 查不到 akd，请求发出去就消失了。

**推论：在这条上再抓日志，收益接近零。** 日志最多证明「akd 不存在」，而这一点上游从代码里就已经知道。更好的动作是：

- 去 #1454（`Feature request: experimental opt-in to enable Apple ID sign-in daemons`，14:42 已有人正式提出，引用位置完全一致）点 👍 并补充你的机型；
- 如果维护者放出 opt-in 构建，**那时**的日志才有价值——因为那时才第一次能看到「到底停在设备认证、密码步还是 2FA」。

> 附：v0.7 已经把 `amsaccountsd` / `appstored` 放回来了，所以 App Store 能开、能浏览，但登录仍然卡在 akd。这是「逐步放开」的路径，不是坏掉。

### 2. Safari 打不开网页 = 两种独立故障，日志非常有用

| 现象 | 签名 | 归类 | 对应上游 |
| --- | --- | --- | --- |
| 页面白屏 / 全黑，但 Safari 地址栏、按钮还能点 | `com.apple.WebKit.GPU` 在 `TwoPlaneBlend (fixed_frag_lph_cph)` 上 abort | **渲染** | #1378 #377 #530 |
| 一直转圈 / 报无法连接 / 首页能开搜索页不能 | `getaddrinfo` 失败、无 DNS、IPv6 被忽略 | **网络** | #210 #979 |
| 打开就整个 Safari 挂掉 | `WebContent` host fault signal 11 | **进程崩** | #738 |
| 开了 Android 的 VPN 才不行 | 网络路径被 VPN 拦 | **网络** | #1319 |

**关键前提（很容易踩）：** v0.7.1 发布于 14:10 UTC，而修复 v0.7 GPU 权限问题的 `#1438`（restore v0.7 Metal/bundle guest access）是 14:37 才合进 `main` 的——**v0.7.1 里没有它**。现在拿 0.7.1 测 Safari 渲染，很可能撞上「GPU 回落 CPU 渲染」这个已知问题，测出来的白屏是被污染的。

开测前先做 10 秒判定：**看 iOS 桌面有没有 Liquid Glass 毛玻璃效果、壁纸是不是黑**。

- 有毛玻璃、壁纸正常 → GPU 路径在，测出来的 Safari 问题是干净的；
- 壁纸黑 + 没毛玻璃 → GPU 已回落，**先别测渲染**，直接等带 #1438 的下一版。

---

## 二、测前准备（3 分钟）

1. 记下 4 个字段：机型、SoC、GPU、Android 版本；iDroid 版本（关于页）。
2. 读一遍 `KNOWN-ISSUES.md`，确认要报的现象不在「已修」列表里。
3. **每次启动 iOS 都会覆盖 `ikernel.log`**，所以顺序必须是：重启 iOS → 立刻复现 → 立刻抓日志，中间不要重开 App。
4. 抓日志两种方式：
   - **手机内**：长按 iDroid 图标 → Settings → **Share logs**，得到 ZIP（推荐）。
   - **adb**：`adb shell pm list packages | grep -i idroid` 拿到包名，然后
     `adb shell run-as <包名> cat files/ikernel.log > ikernel.log`
     项目自带整理脚本：`scripts/triage-log.sh ikernel.log`，会把崩溃按类型排成表，贴在 issue 里比原始日志更受欢迎。

---

## 三、Apple 账号：只做「确认性」测试（3 分钟，可选）

1. 重启 iOS → 设置 → 顶部头像 / Apple 账号 → 输入任意邮箱 → 点继续。
2. 观察 10 秒，截图「无反应 / 无报错」的那一屏。
3. 立刻 Share logs，命名 `appleid-v<版本>-<机型>.zip`。
4. 在日志里过滤确认签名：
   ```sh
   grep -Ei 'akd|appleaccountd|appleidsetupd|cdpd|apsd|bootstrap_look_up|GrandSlam' ikernel.log
   ```
   - 全是 `bootstrap_look_up ... failed` → 就是 daemon 缺失，与 #1454 一致；
   - 出现 `GrandSlam` 请求或 `AuthenticationServices` 报错 → **这才是有价值的新信息**，值得单独附到 #1454。

5. 发法：**不要新开 issue**，在 #1454 下评论：机型 + 版本 + 现象 + grep 结果（或整包 ZIP）。

---

## 四、Safari：一组对照实验（8 分钟）

一次只改一个变量，四轮独立重启：

| 轮次 | 操作 | 想排除的变量 |
| --- | --- | --- |
| A | 只测 `https://example.com` | 最干净的基线 |
| B | 测 `https://www.apple.com` | 是否只有重型站点（大量 TwoPlaneBlend）才崩 |
| C | 在 iOS 里开一个已装第三方 App（如 Telegram）联网 | 区分「全网断」还是「只有 WebKit 崩」 |
| D | Android 开 VPN → 再测 A | 对应 #1319 |

每轮记录：站点、现象（白屏/黑屏/转圈/崩/报错原文）、耗时、截图或录屏、**时间戳**。

抓日志后按签名分流：

```sh
grep -Ei 'WebKit.GPU|TwoPlaneBlend|fixed_frag_lph_cph' ikernel.log   # 渲染类
grep -Ei 'getaddrinfo|resolv|no DNS|NSURLErrorDomain'   ikernel.log   # 网络类
grep -Ei 'WebContent|host fault|signal 11'               ikernel.log   # 进程崩
```

- 命中第一行 → 归到 #1378 / #377 / #530，附日志 + GPU 型号；
- 命中第二行 → 归到 #210（正文写清「Safari 内表现为 X，第三方 App 表现为 Y」）；
- 命中第三行 → 归到 #738；
- **都没命中、且日志里出现别人没报过的 pc 或断言** → 这才值得新开 issue。

---

## 五、真要新开 issue 时，用这个模板（填三个空）

```markdown
### App version
v0.7.1 / <填>

### Phone, processor, Android version
<机型> / <SoC> / <GPU> / Android <版本>

### Where it goes wrong
Safari: <example.com 白屏 / apple.com 黑屏 / 转圈超时；第三方 App 可联网 / 不可>

### What happens
<一句话现象 + 时间戳>
日志签名：<grep 命中的那一行原文>
与 #1378 / #377 / #530 / #210 的区别：<没区别就说明是重复，别新开>

### Logs
<ZIP；已用 scripts/triage-log.sh 整理>
```

重点是 **App version / 机型四件套 / 日志签名原文 / 与已有 issue 的差异**——缺最后一项，这条 issue 大概率会被并掉。

---

## 六、一句话总结

- **Apple 账号**：代码里把 akd 那一串删了，登不上是设计，日志证明不了新东西 → 去 #1454 表态，等 opt-in 构建再抓日志。
- **Safari 打不开**：先确认 GPU 没回落（看 Liquid Glass / 壁纸），再做 A/B/C/D 四轮对照，用三条 grep 把「渲染 / 网络 / 进程崩」分开，按签名贴到已有 issue。
- **时机**：等带 #1438 的下一版出来再测渲染，否则测到的白屏可能是 GPU 权限那个已知 bug，报了也是重复。
