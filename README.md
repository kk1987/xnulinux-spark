# xnulinux-spark

> **TL;DR** 这是我自用的一套 macOS，和 Linux 共存，跑在 RTX Spark 笔记本上：声音、休眠、文件和剪贴板共享、原生触屏、原生触摸板等都已调通。想试试？这个时代已经不需要写给人看的指南了，把仓库地址扔给你的 AI 就行。
>
> **TL;DR** My own macOS, running alongside Linux on an RTX Spark laptop, with sound, sleep, file and clipboard sharing, a native touchscreen and a native touchpad all working. Want to try it? Guides written for humans aren't needed anymore: just hand this repo's URL to your AI.

macOS as a daily desktop on an NVIDIA RTX Spark laptop, using [xnulinux](https://github.com/AFK-surf/xnulinux) (macOS's XNU kernel running as a Linux kernel module). This repository is my patch set for xnulinux plus the Linux and macOS setup around it.

**There is no support.** I'm sharing it as-is. I won't answer questions, review issues or take pull requests. If it breaks your machine, your disk image or your Apple Account, that's on you.

## What it adds

- **A native window.** macOS in a Wayland window or fullscreen at 120 Hz, with no frame copying, in HiDPI modes up to 3840x2400 that you switch in System Settings.
- **Apple Account.** App Store and iCloud sign-in work.
- **Sound.** Speakers and microphone go through PipeWire over upstream's shared memory, with volume and mute in sync with Linux and drift kept in check; a loopback test measures latency, jitter and dropouts. My older UDP version installs next to it for comparison.
- **Native touchpad.** The laptop's touchpad shows up in macOS as a Magic Trackpad 2, with multi-finger gestures, inertia, pinch and palm rejection. Opt-in.
- **Native touchscreen.** The laptop's touchscreen is macOS's own touchscreen: tap, scroll, pinch, the Dock, Mission Control and swiping between desktops all work by touch.
- **Brightness.** macOS's brightness sliders (Control Center, System Settings) and KDE's move the laptop's backlight and follow each other.
- **Keys.** The whole function-key row works (brightness, volume, mic mute, media, screenshot). F12 flips between macOS and the Linux desktop. Ctrl+Alt+arrows still reach KWin's Overview and desktop switching in fullscreen. Four-finger swipes do Mission Control and Spaces.
- **Battery.** The laptop's battery and charger show up in macOS's menu bar, Control Center, System Settings > Battery and `pmset`: percentage, charging, time left and USB-C PD watts. The host's temperature and power sensors show up as Apple silicon's HID sensors, which some apps (3DMark's launcher) refuse to start without.
- **USB passthrough.** USB devices plugged into the laptop are passed through over USB/IP to a user-mode USB host controller in macOS: iPhones and iPads for Xcode, USB disks and card readers, cameras, audio. A menu bar item in macOS sets, per device, always, never or the default, and the default can be to pass a device through when macOS has the focus as it's plugged in.
- **Camera.** The laptop's webcam shows up in macOS as "xnulinux Camera" for FaceTime and Photo Booth, streamed from the host only while something captures. The camera extension needs an Apple developer signature.
- **macOS updates without a Mac.** Two macOS installs on one disk (A/B slots): a new macOS build goes into the inactive slot from the running guest and boots on trial, with automatic rollback. New disks, factory reset and moving an install to another host work from Linux too. I run macOS 27.3; 27.2.1 still works.
- **Clipboard and files.** Text and images copy both ways, and host directories you list are shared into macOS.
- **More and lighter.** More than 10 CPUs (I run 14). Linux gives up RAM only while macOS runs. Disk, network and GPU are faster. The laptop can sleep with macOS running, in s2idle or deep suspend. Sign-ins and settings survive restarts.

## Hardware

- **RTX Spark (N1X)**: tested on one laptop, an HP OmniBook X 14 (20 cores, 128 GB), running Arch Linux ARM with Omarchy's `linux-omarchy` 7.3 kernel and KDE Plasma 6 on Wayland.
- **DGX Spark (GB10)**: presumed to work. It's the same SoC family and upstream runs on it, but I haven't tried.
- Anything else: no idea. The touchpad, touchscreen and function keys are this laptop's.

## What's where

| Path | What |
|---|---|
| [`docs/setup.md`](docs/setup.md) | Start here: how the pieces fit together, the kernel command line, what to install where, known issues. |
| [`patches/`](patches/README.md) | 41 patches against upstream xnulinux, applied with `git am`. Most of the work is here. |
| [`host/`](host/) | The Linux side: systemd units, my `/etc/xnulinux.conf`, udev rules, the `mac-gui` launcher, clipboard and brightness sync, the file-sharing exports, KDE gestures, a driver for the HP function keys. |
| [`guest/`](guest/) | The macOS side: launch daemons and agents, the clipboard and brightness agents, the USB/IP helper and its menu bar item. |
| [`third-party/sing-usbip/`](third-party/sing-usbip/) | 7 patches to [SagerNet/sing-usbip](https://github.com/SagerNet/sing-usbip) for the USB passthrough. |

There are no Apple binaries here. You need your own macOS IPSW, kernel collection and system disk, built with upstream's scripts.

## Licenses

The WTFPL ([`LICENSE`](LICENSE)) covers what I wrote from scratch: `host/`, `guest/`, `docs/` and this README, except for two files:

- `host/hp-arm64-hotkeys/` is GPL-2.0-only, as a Linux kernel module has to be.
- `host/kde/inputactions-kwin/touchpoint-null.patch` is GPL-3.0-or-later, like the [InputActions](https://github.com/InputActions/kwin) code it patches. The `PKGBUILD` next to it only packages InputActions.

The patches change other people's code, so they keep its license:

- `patches/`: upstream xnulinux's per-directory licenses (GPL-2.0-only, GPL-2.0-or-later, APSL-2.0, BSD-2-Clause-Patent, MIT), as listed in upstream's `LICENSE`. Code from other people's pull requests is credited in [`patches/README.md`](patches/README.md).
- `third-party/sing-usbip/`: GPL-3.0-or-later, like sing-usbip.
