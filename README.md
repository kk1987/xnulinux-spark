# xnulinux-spark

My local changes to [xnulinux](https://github.com/AFK-surf/xnulinux) (macOS's XNU kernel running as a Linux kernel module), plus the host and guest glue I use to run the hosted macOS as a daily desktop on an NVIDIA RTX Spark (N1X) laptop.

I'm sharing this as-is, in case it's useful to someone with the same hardware. **There is no support.** I won't answer questions, review issues or take pull requests. If it breaks your machine, your disk image or your Apple Account, that's on you.

## Hardware

- **RTX Spark (N1X)**: tested. One laptop (20 cores, 128 GB), Arch Linux ARM with Omarchy's `linux-omarchy` 7.3 kernel, KDE Plasma 6 on Wayland.
- **DGX Spark (GB10)**: presumed to work, since it's the same SoC family and upstream xnulinux runs on it. I haven't tested any of this on one.
- Anything else: no idea. Some patches assume this SoC's CPU topology (see patch 0015).

## What's in here

| Path | What |
|---|---|
| [`patches/`](patches/) | 34 patches against upstream xnulinux, applied with `git am`. Most of the work is here. See [`patches/README.md`](patches/README.md). |
| [`third-party/sing-usbip/`](third-party/sing-usbip/) | 4 patches to [SagerNet/sing-usbip](https://github.com/SagerNet/sing-usbip) for passing an iPhone through to the guest over USB/IP. |
| [`host/`](host/) | Linux-side files: systemd units, the `/etc/xnulinux.conf` I use, udev rules, a sleep hook, the `mac-gui` launcher, clipboard and NFS bridges, KDE gesture config. |
| [`guest/`](guest/) | macOS-side files: launch daemons and agents, the clipboard agent, the USB/IP host process. |
| [`docs/setup.md`](docs/setup.md) | How it all fits together, the kernel command line and the known issues. |

Highlights of the patch set:

- **More CPUs and memory**: more than 10 hosted CPUs across both clusters. Guest RAM is allocated on demand from `ZONE_MOVABLE` and handed back to Linux when macOS stops, so there's no static carve-out.
- **Faster I/O**: async zero-copy scatter-gather disk I/O (QD32) with UNMAP/TRIM, batched event-driven networking (MTU up to 9000), 8 concurrent GPU bridge slots and a multi-threaded `xnudrmd`.
- **Display and input**: `/dev/xnu-fb` with poll() frame notification and cursor export, an event-driven in-memory input ring, `xnu-vnc` (a VNC server that reads the guest framebuffer directly), and a native Wayland viewer `xnu-sdl-viewer` (from upstream PR #133 by xxnuo, reworked).
- **Host sleep**: s2idle suspend/resume with macOS kept running. Its CPUs park in freezable sleep and resume where they were.
- **Persistence**: NVRAM and the keystore survive restarts.
- **Sound**: two-way audio between the guest and PipeWire, with a playback device and an on-demand microphone.
- **Apple Account**: App Store and iCloud sign-in work. This uses FairPlayIOKit, a Wi-Fi MAC in `/chosen` for Absinthe, and removes the 60 s mobileactivation wait and the 600 s two-factor wait.
- **USB**: the USB host stack is kept in the kernel collection, and a trust-cache tool makes a small host process platform code, which loads the USB/IP client, so Xcode can talk to an iPhone.

## Licenses

The WTFPL ([`LICENSE`](LICENSE)) covers only what I wrote from scratch: everything under `host/`, `guest/` and `docs/`, and this README.

It can't cover the patches. They modify code that isn't mine, so each patch keeps the license of the files it touches:

- `patches/`: upstream xnulinux's per-directory licenses (GPL-2.0-only, GPL-2.0-or-later, APSL-2.0, BSD-2-Clause-Patent, MIT), as listed in upstream's `LICENSE`. Code in them from other people's upstream pull requests is credited in [`patches/README.md`](patches/README.md).
- `third-party/sing-usbip/`: GPL-3.0-or-later, like sing-usbip.

`host/kde/inputactions-kwin/PKGBUILD` only packages [InputActions](https://github.com/InputActions/kwin) (GPL-3.0-or-later); nothing of it is included.

There are no Apple binaries in this repository. You need your own macOS IPSW, kernel collection and system disk, built with upstream's scripts.
