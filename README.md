# xnulinux-spark

> **TL;DR** [xnulinux](https://github.com/AFK-surf/xnulinux) 可以让 macOS 内核作为一个 Linux 内核模块启动并原生运行，双系统在运行时共存。本仓库是我自用的一套跑在 RTX Spark 笔记本上的 xnulinux 配置，包含大量功能和性能增强。主要有：
>
> - Metal、OpenGL 和视频编解码都用 NVIDIA GPU，能跑 3DMark、llama.cpp 和 MLX
> - 能登录 iCloud 和 App Store，画面 120 Hz
> - 触摸板、触屏、AirPods（含通话）、USB 设备都能在 macOS 里用
> - Parallels 里能跑 Windows 11，Docker 用的是宿主的，带 GPU
> - macOS 开着也能让笔记本睡眠，升级 macOS 不需要 Mac，失败会自动回滚
>
> 想试试？这个时代已经不需要写给人看的指南了，把仓库地址扔给你的 AI 就行。
>
> **TL;DR** [xnulinux](https://github.com/AFK-surf/xnulinux) boots macOS's kernel as a Linux kernel module and runs it natively, so the two systems live side by side at run time. This repository is the xnulinux setup I use myself on an RTX Spark laptop, with a lot of added features and performance work. Mainly:
>
> - Metal, OpenGL and video encoding and decoding on the NVIDIA GPU: 3DMark, llama.cpp and MLX run
> - iCloud and App Store sign-in, and a 120 Hz display
> - The touchpad, the touchscreen, AirPods (calls too) and USB devices work in macOS
> - Windows 11 in Parallels, and the host's Docker with its GPU
> - The laptop sleeps with macOS running, and macOS updates need no Mac and roll back if they fail
>
> Want to try it? Guides written for humans aren't needed anymore: just hand this repo's URL to your AI.

It has two parts: my patches to xnulinux, and the Linux and macOS setup around them.

**There is no support.** I'm sharing it as-is. I won't answer questions, review issues or take pull requests. If it breaks your machine, your disk image or your Apple Account, that's on you.

## What it adds

### Graphics and compute

- **Metal.** Apps draw and compute on the NVIDIA GPU through upstream's Metal driver and my patches to it. Geekbench 7 Metal passes all its workloads, 3DMark runs, and llama.cpp and MLX give the right results on the GPU. A 7B model (Q4_K_M) writes 36 tokens a second in llama.cpp, against 49 with CUDA on Linux and 20 on the CPU; reading prompts is slow, see below. OpenGL programs get the GPU too, through Apple's OpenGL on Metal.
- **Hardware video.** Apps that use VideoToolbox decode H.264, HEVC, VP9 and AV1, and encode H.264 and HEVC, on the NVIDIA GPU (NVDEC and NVENC).
- **A native window.** macOS in a Wayland window or fullscreen at 120 Hz, with no frame copying, in HiDPI modes up to 3840x2400 that you switch in System Settings.

### Apple services and the desktop

- **Apple Account.** App Store and iCloud sign-in work.
- **Clipboard and files.** Text and images copy both ways, and host directories you list are shared into macOS, over NFSv4 from the Linux kernel's own server or NFSv3 from a user-space one. ⌘⌫ in Finder moves shared files to the Linux Trash.
- **Sound.** Speakers and microphone go through PipeWire, with volume and mute in sync with Linux and drift kept in check. There are two versions: mine over UDP, which I use, and one on upstream's shared memory, about 9 ms quicker but polling while idle. A loopback test measures latency, jitter and dropouts.
- **Camera.** The laptop's webcam shows up in macOS as "xnulinux Camera" for Photo Booth and other apps, streamed from the host only while something captures. The camera extension needs an Apple developer signature.

### The laptop

- **Native touchpad.** The laptop's touchpad shows up in macOS as a Magic Trackpad 2, with multi-finger gestures, inertia, pinch, four-finger swipes for Mission Control and Spaces, and palm rejection. Opt-in.
- **Native touchscreen.** The laptop's touchscreen is macOS's own touchscreen: tap, scroll, pinch, the Dock, Mission Control and swiping between desktops all work by touch.
- **Keys.** The whole function-key row works (brightness, volume, mic mute, media, screenshot). F12 flips between macOS and the Linux desktop. Ctrl+Alt+arrows still reach KWin's Overview and desktop switching in fullscreen.
- **Brightness.** macOS's brightness sliders (Control Center, System Settings) and KDE's move the laptop's backlight and follow each other.
- **Battery and sensors.** The laptop's battery and charger show up in macOS's menu bar, Control Center, System Settings > Battery and `pmset`: percentage, charging, time left and USB-C PD watts. The host's temperatures and power show up too, for Stats and iStat Menus, and for apps that won't start without them (3DMark's launcher).
- **Bluetooth.** The laptop's Bluetooth controller is macOS's own, driven by macOS's Bluetooth stack: pairing, AirPods (they connect when worn) and other audio, keyboards and mice, Continuity's LE advertising. Calls work, with the headset's microphone and earpiece. xnulinux Toolbox switches Bluetooth between macOS and Linux on demand too.
- **Pausing.** Close the macOS window and macOS pauses half a minute later; open it and macOS goes on where it was, in a fraction of a second. Sleep in the Apple menu pauses it at once. While paused it uses no CPU.
- **USB passthrough.** USB devices plugged into the laptop are passed through over USB/IP to a user-mode USB host controller in macOS: iPhones and iPads for Xcode, USB disks and card readers, cameras, audio. A menu bar app in macOS, xnulinux Toolbox, sets, per device, always, never or the default, and the default can be to pass a device through when macOS has the focus as it's plugged in. Keyboards and mice stay with Linux then, and work in both.
- **xnulinux Toolbox.** A menu bar app for the switches above: USB devices, who has Bluetooth, ⌘⌫ to the Linux Trash, running on in the background. It also turns on Metal's performance HUD for the apps you open from then on.

### Containers and virtual machines

- **Docker.** `docker`, compose and buildx in macOS use the host's Docker, GPU included, with the same paths for bind mounts and published ports on the Mac's `localhost`.
- **Virtual machines.** Parallels Desktop (unmodified), QEMU and a re-signed copy of UTM run ARM64 VMs in macOS on the host's KVM, at the host's speed. In Parallels, Fedora 44 has OpenGL on the GPU, and Windows 11 installs and runs with Direct3D 11 and Coherence.

### The system

- **macOS updates without a Mac.** Two macOS installs on one disk (A/B slots): a new macOS build goes into the inactive slot from the running guest and boots on trial, with automatic rollback. New disks, factory reset and moving an install to another host work from Linux too. I run macOS 27.3.1, with 27.3 in the other slot.
- **More and lighter.** More than 10 CPUs (I run 14). Linux gives up RAM only while macOS runs. Disk, network and GPU are faster. The laptop can sleep with macOS running, in s2idle or deep suspend. Sign-ins and settings survive restarts.

### Not there yet

- AirDrop. Only the macOS side has its groundwork.
- Fast matrix products in Metal. They got two to four times faster after 2026.12.23, but are still far from what the GPU can do: that 7B model now reads its prompt at about 80 tokens a second on a 60 W charger, which holds the GPU at 40% of its clock. The CPU does about 120 and CUDA on Linux about 3000, both measured without that limit. Very small models are fine.
- Metal buffers over 1 GiB, so a model with a single tensor larger than that may not load on the GPU.

### Likely never

- FaceTime calls and iMessage. Apple's server refuses to register this Mac, and probably wants proof from a real Mac's Secure Enclave.
- Rosetta 2. Intel apps count on a memory ordering mode that Apple's cores have and the N1X doesn't, so programs with several threads would go wrong.
- Video with the strictest DRM, such as 4K streaming. I assume so and haven't tested it.
- macOS's own Software Update, which needs Apple's boot process. Keep it off; updates go through the A/B slots.

## Hardware

- **RTX Spark (N1X)**: tested on one laptop, an HP OmniBook X 14 (20 cores, 128 GB), running Arch Linux ARM with Omarchy's `linux-omarchy` 7.3 kernel and KDE Plasma 6 on Wayland.
- **DGX Spark (GB10)**: presumed to work. It's the same SoC family and upstream runs on it, but I haven't tried.
- Anything else: no idea. The touchpad, touchscreen and function keys are this laptop's.

## What's where

| Path | What |
|---|---|
| [`docs/setup.md`](docs/setup.md) | Start here: how the pieces fit together, the kernel command line, what to install where, known issues. |
| [`patches/`](patches/README.md) | 93 patches against upstream xnulinux, applied with `git am`. Most of the work is here. |
| [`host/`](host/) | The Linux side: systemd units, my `/etc/xnulinux.conf`, udev rules, the `mac-gui` launcher, pausing, clipboard and brightness sync, the file-sharing configuration, the Trash, Docker and virtual machine services, KDE gestures, a driver for the HP function keys. |
| [`guest/`](guest/) | The macOS side: launch daemons and agents, the clipboard and brightness agents, the USB/IP helper, the xnulinux Toolbox menu bar app, the shared-folder mounts. |
| [`third-party/sing-usbip/`](third-party/sing-usbip/) | 11 patches to [SagerNet/sing-usbip](https://github.com/SagerNet/sing-usbip) for the USB passthrough. |

There are no Apple binaries here. You need your own macOS IPSW, kernel collection and system disk, built with upstream's scripts.

## Versions

Versions are tags named by date, such as `2026.12.23`. **Use the latest tag.** Tags stay as they are, and each one's message says what changed, which upstream commit the patches are for and which macOS I tested. `main` after the latest tag is work in progress: it can be force-pushed at any time, and becomes one commit when I tag it.

The same tag in [my xnulinux fork](https://github.com/kk1987/xnulinux) is the source tree with that version's patches applied.

## Licenses

The WTFPL ([`LICENSE`](LICENSE)) covers what I wrote from scratch: `host/`, `guest/`, `docs/` and this README, except for two files:

- `host/hp-arm64-hotkeys/` is GPL-2.0-only, as a Linux kernel module has to be.
- `host/kde/inputactions-kwin/touchpoint-null.patch` is GPL-3.0-or-later, like the [InputActions](https://github.com/InputActions/kwin) code it patches. The `PKGBUILD` next to it only packages InputActions.

The patches change other people's code, so they keep its license:

- `patches/`: upstream xnulinux's per-directory licenses (GPL-2.0-only, GPL-2.0-or-later, APSL-2.0, BSD-2-Clause-Patent, MIT), as listed in upstream's `LICENSE`. Code from other people's pull requests is credited in [`patches/README.md`](patches/README.md).
- `third-party/sing-usbip/`: GPL-3.0-or-later, like sing-usbip.
