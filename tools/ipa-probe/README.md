# ipa-probe — 把 IPA 推进 iDroid 之前先体检

`iDroid` 本身**就能装 IPA**：`idroid-installd` + `iDroidInbox`，官方也带了
`scripts/install-ipa.sh`。所以不需要另造一套安装机制。

真正的问题是**失败信息不指向原因**：加密的包（App Store 原包）装进去起不来，
提示往往只是 `Executable is missing when installing ipa`（上游 #540），
看起来像安装器坏了，其实是包不能用。

这个小工具只做三件事：

1. **体检**：读 `.ipa` 的 `Info.plist` 与主二进制 Mach-O 头，读
   `LC_ENCRYPTION_INFO(_64)` 的 `cryptid`，判定「能不能跑」；
2. **推送**：体检通过后调用 iDroid 自带的 `scripts/install-ipa.sh`；
3. **判读**：把 `ikernel.log` 按「安装 / 启动链 / 渲染 / 网络 / 进程崩 / 音频」归类。

## 用法

```sh
python3 ipa_probe.py app.ipa                  # 只体检
python3 ipa_probe.py app.ipa --json           # 机器可读，方便接 CI
python3 ipa_probe.py app.ipa --push --serial <adb序列号>
python3 ipa_probe.py --log ikernel.log        # 日志判读
```

`--push` 默认在 `scripts/install-ipa.sh`、`../scripts/install-ipa.sh` 里找，
找不到就用 `--script` 指定。

## 退出码

| 码 | 含义 | 处理 |
| --- | --- | --- |
| 0 | 体检通过 | 可以 `--push`，或手机内分享给 iDroid |
| 1 | 不是合法 `.ipa` | 不是 ZIP，或缺 `Payload/*.app` |
| 2 | **加密的 IPA** | App Store 原包就是这种，跑不起来 |
| 3 | 主二进制缺失 | 壳没脱干净 / 打包错误（#540） |
| 4 | 没有 arm64 切片 | iDroid 只接受 arm64 |
| 5 | 推送失败 | 看 install-ipa.sh 输出（run-as / su / root 未初始化） |

## 判定依据

- `cryptid != 0` → 该切片仍被 FairPlay 加密，iDroid 无法执行；`fat` 包里只要
  有切片未加密就通过了检测（iDroid 只用 arm64 那份）。
- `CFBundleExecutable` 指向的文件不在包里 → 直接判 3，不必等安装器报错。
- `LC_CODE_SIGNATURE` 只作信息展示：iDroid 会给未签名 App 补 team 签名
  （#891），没有签名**不是**问题。

## 实测记录

在 Linux + Python 3.12 上对 6 个自制样本跑过：
`arm64+cryptid=0` → 0；`cryptid=1`（含 fat 封装）→ 2；`arm32` → 4；
`缺主二进制` → 3；`xml plist` → 0；`非 ZIP` → 1。

## 这个工具不做什么

- 不提供、也不生成解密后的 IPA：商业 App 的未加密包涉及版权；
- 不 patch iDroid 本体。按项目的 `TRADEMARKS.md`，改过的版本要换名换图标，
  所以这里是**同仓库的独立辅助脚本**，不碰 `ikernel` 与 App 逻辑。

## 许可证

GPL-3.0-or-later，与上游仓库一致。
