<p align="center">
  <img src="assets/idroid-logo.svg" alt="iDroid" width="96" height="96">
</p>

<h1 align="center">iDroid</h1>

<p align="center">
  在普通 App 里，让未经修改的 iOS 原生跑在 Android 上。<br>
  不用刷机。不用 root。不做 CPU 模拟。
</p>

<p align="center">
  <a href="https://idroid.run/">官网</a> ·
  <a href="https://github.com/tiann/iDroid/releases/latest">下载 APK</a> ·
  <a href="https://youtube.com/shorts/Af5EwiU-crM">演示视频</a> ·
  <a href="KNOWN-ISSUES.md">已知问题</a> ·
  <a href="https://github.com/tiann/iDroid/discussions">讨论区</a>
</p>

> [English](README.md) · 简体中文

---

iDroid 让一套未经修改的 iOS 系统跑在 Android 上——一直进到主屏幕和应用——用的是你手机
arm64 CPU 的原生执行能力，装在一个普通 App 里，不需要 root，也不需要刷机。这里没有 CPU
模拟，也没有虚拟机监控器：一个叫 `ikernel` 的小程序代替了 Apple 的 XNU 内核。

> **仍在开发中。** 会有粗糙的地方，也会有缺失的功能。iDroid 本身不含任何 Apple 的软件：
> 固件是 App 直接从 Apple 的服务器下载到你设备上的。

## 演示

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">
    <img src="https://img.youtube.com/vi/Af5EwiU-crM/maxresdefault.jpg" alt="iOS 27.2 在 Android 上、在一个普通 App 里运行" width="600">
  </a>
</p>

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">在 YouTube Shorts 观看：iOS 27.2 在 Android 上、在一个普通 App 里运行</a>
  · 交互式预览：<a href="https://idroid.run/">idroid.run</a>
</p>

## 能做什么

- **普通 App，不刷机、不 root。** 你的 Android 系统和数据不受影响。切到别的 App，iOS
  仍在后台继续跑；强行停止或卸载 App，它会干净地关机。
- **原生速度。** iOS 的代码直接跑在手机的 CPU 上，没有指令翻译。首次准备完成之后，
  iOS 开机到主屏幕不到一分钟。
- **硬件加速绘图（最高 120 FPS）。** 在支持的 GPU 上，Metal 通过 Vulkan 跑在手机的 GPU
  上，最高可到屏幕刷新率；不支持时 iOS 回退到 CPU 绘图。
- **全屏触控、手势、按键和声音。** 画面延伸到摄像头开孔四周，支持 iOS 的边缘滑动手势
  （回主屏幕、控制中心）和 Android 的音量键，iOS 的声音直接从扬声器播放。
- **联网。** iOS 里的应用共用 Android 设备的外网连接，而内部监听的服务只留在 loopback
  里。
- **安装 `.ipa`。** 把 `.ipa` 文件分享给 iDroid，或者用「安装到 iOS」打开它，就能把
  未加密的构建装到主屏幕。（App Store 下载的包是加密的，跑不起来。）同一个安装器也接受
  IPA 格式的 `.tipa` 文件。要在 iOS 内下载，先在 iDroid 里的 Android 设置中安装
  **iDroid Assistant**，然后在「文件」里把文件分享给 iDroid，并在 iOS 里确认。这不会带来
  TrollStore 的权限。

## 它是怎么做到的

Android 手机和 iPhone 都是 arm64 架构，所以 iDroid 只替换内核：

- **`ikernel` 扮演 XNU。** iOS 发出的每一次系统调用都被 `seccomp` 截住，由 `ikernel`
  应答（BSD 调用、Mach IPC、IOKit 等）。
- **真实的进程。** 每个 iOS 进程都是 App 沙箱里的一个 Linux 进程，内核状态通过共享内存
  共用。
- **Metal 跑在你的 GPU 上。** 在支持的 GPU 上，Metal 经
  [reims-vgpu](https://github.com/steelbrain/reims-vgpu) 和 `metal2vulkan` 翻译成 Vulkan，
  不能时回退到 CPU 绘图。
- **硬件是"描述"出来的，不是模拟的。** 屏幕、触控、音量键、扬声器和运动传感器
  （加速度计、陀螺仪、磁力计，连同设备运动与手机朝向，所以屏幕会跟着转）都作为 iOS
  自己的设备直接暴露给它。

技术细节见 [docs/architecture.md](docs/architecture.md) 与
[gpu/README.md](gpu/README.md)。

## 要求

App 内的设置向导会自动检查你的设备。当前的机型与 GPU 兼容情况见
[KNOWN-ISSUES.md](KNOWN-ISSUES.md)。

| 项目 | 要求 |
| --- | --- |
| **处理器** | arm64，且支持 LSE 原子指令 |
| **内核** | Linux 4.19 或更新，且不带指针认证（PAC）。如果带 PAC，则需要 Linux 5.13 或更新，或者是把 PAC 密钥控制回移进内核的版本（例如 Android 5.10 GKI） |
| **内存** | iOS 要 6 GB，建议 8 GB。4 GB 为实验性支持，机型有内存扩展功能的请打开 |
| **可用存储** | 50 GB（用手机本地的 IPSW 文件时更少） |
| **GPU** | 可选。Vulkan 硬件渲染需要 Android 11 或更新、以及受支持的 GPU；否则 iOS 用 CPU 绘图 |
| **固件** | iPhone 14 用的 iOS 27.2.1，在准备过程中从 Apple 的服务器下载（属 Apple 的软件，按 Apple 的许可协议使用，是否遵守由你负责） |

## 上手

1. 从 [Releases](https://github.com/tiann/iDroid/releases/latest) 下载最新的
   `iDroid-*.apk`，安装并打开。每次改动都会自动构建、但没测试过的最新代码版本在
   [beta](https://github.com/tiann/iDroid/releases/tag/beta) 预发布里；在
   **设置 → Beta 版本** 中打开，就能在 App 里收到这些版本。
2. 跟着首次运行向导走：
   - **检查设备：** 检查处理器、内核、内存、存储和 GPU。
   - **允许进程：** 解除 Android 对子进程（"幽灵进程"）的数量限制（Android 13 及以上在
     开发者选项里，Android 12 用 ADB），并允许后台运行。
   - **获取固件：** 从 Apple 的服务器下载所需固件（约 11 GB，可续传），也可以直接选手机
     上已有的 IPSW 文件。
   - **准备：** 在手机上解包并准备固件（约两分钟）。
3. **启动 iOS。** 首次启动会在 Apple 标志停留几分钟，就像给一台刚恢复的 iPhone 做设置。
   以后启动不到一分钟，直接进主屏幕（没有锁屏，侧边键也不会锁屏）。

### 在 Docker 里运行

也可以在 arm64 的 Linux 主机（Linux 5.13+）或 Apple Silicon 的 Mac 上跑（用 OrbStack、
Docker Desktop 或 Colima），要求能分给 Docker 至少 8 GB 内存（macOS 上要给 Docker 虚拟
机分配至少 8 GB）和约 40 GB 空闲磁盘：

```sh
docker run --rm -it \
  --platform linux/arm64 \
  --security-opt seccomp=unconfined \
  -p 127.0.0.1:8080:8080 \
  -v idroid-data:/data \
  ghcr.io/tiann/idroid:latest
```

镜像里不含任何 Apple 固件：首次启动时它会从 Apple 的服务器把所需的 iOS 固件（约 11 GB）
下到 `idroid-data` 卷里并准备好 rootfs，之后再启动就复用这个卷。启动完成后打开
http://127.0.0.1:8080 就是网页版交互界面。想本地构建或挂载可选客体组件，见
[Dockerfile](Dockerfile) 与 [docker-compose.yml](docker-compose.yml)。

### 排错与报 bug

开 issue 之前先读 [KNOWN-ISSUES.md](KNOWN-ISSUES.md)。要附日志的话，在问题发生后马上
长按 iDroid 图标 → **设置** → **分享日志**（别先重开 App，每次启动都会覆盖日志），把 ZIP
附到 [bug report](https://github.com/tiann/iDroid/issues/new/choose) 里。

## 文档

想自己从源码编译、研究它怎么工作，或者参与贡献？

| 文档 | 内容 |
| --- | --- |
| [docs/building.md](docs/building.md) | 从源码编译、从电脑部署、在电脑侧准备固件 |
| [docs/development.md](docs/development.md) | 跑测试、`ikernel` 的参数、远程面板与音频工具、调试 |
| [docs/architecture.md](docs/architecture.md) | 系统内部结构、Android App 细节、主机链路、仓库结构 |
| [gpu/README.md](gpu/README.md) | 硬件渲染、GPU 构建、测试、帧率基准 |
| [docs/gpu/README.md](docs/gpu/README.md) | GPU 工程笔记与驱动变通做法 |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | 已知问题、机型要求、GPU 支持情况 |
| [CONTRIBUTING.md](CONTRIBUTING.md) | 许可规则、DCO 签署、净室实现政策 |

## 法律

iDroid 是一个独立项目，与 Apple、Google 无隶属关系，也未获其背书。iOS 与 iPhone 是
Apple Inc. 的商标；Android 是 Google LLC 的商标。

本仓库不含任何固件，也不含 Apple 的代码。`kernel/gen/` 里是从 Apple 开源的 XNU 表格中
取来的系统调用名与 MIG 例程名；`gpu/bundle/compat/` 按那些源码的写法声明了少量调用与
结构体，并为链接点出一个固件 IOGPU framework 的类名。

App 图标和开机画面里的 Android 机器人，取自 Google 创作并分享的作品，按
[Creative Commons 3.0 署名许可](https://creativecommons.org/licenses/by/3.0/)的条款使用，
可能经过修改。苹果图案是本项目自己画的。

## 许可

Copyright (C) 2026 the iDroid authors（git 历史中每个提交的作者）。

iDroid 是自由软件：你可以按自由软件基金会发布的 GNU 通用公共许可证第 3 版，或（由你
选择）任何更新版本，分发和/或修改它（[LICENSE](LICENSE)）。分发它是希望它有用，但不提供
任何担保，也不保证适销性或适用于特定用途。每个源文件的第一行都写着自己的许可证
（`SPDX-License-Identifier`）。

按 GPL 第 7(e) 节的允许，本许可证不授予「iDroid」这个名称和本项目图案的任何商标权：
修改过的版本要换自己的名字和图标（[TRADEMARKS.md](TRADEMARKS.md)）。

仓库里和 App 里别人的作品仍按各自的许可证：

- `gpu/patches/` 是对 `reims-vgpu` 与 `metal2vulkan` 的改动，版权属其作者，按 GNU GPL
  （第 2 版或更新）或 LGPL（第 3 版或更新）授权；这些补丁，以及 bundle 构建用到的
  `gpu/bundle/compat/`，都带该许可证（`GPL-2.0-or-later OR LGPL-3.0-or-later`）。App 里带
  的是按 `gpu/sources.lock` 钉住的提交、加上这些补丁构建出来的两个库。
- `tools/fwprep/aea/` 是 blacktop 的作品，MIT 许可
  （[其 LICENSE](tools/fwprep/aea/LICENSE)）。

贡献按所改文件的许可证授权，并按开发者原创声明（DCO）签署：
[CONTRIBUTING.md](CONTRIBUTING.md)。
