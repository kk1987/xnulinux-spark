# Setup notes

This is how my machine is set up: an RTX Spark (N1X) laptop running Arch Linux ARM with `linux-omarchy` 7.3 and KDE Plasma 6 on Wayland. It's not an installer. Read the files before you copy them: paths, user names, CPU numbers and addresses are mine, and the places you have to change are marked `YOUR_USER`, `CHANGE_ME` or `YOUR-...`.

Words: the **host** is Linux, the **guest** is the macOS running inside `xnu.ko`.

## 1. Build xnulinux with the patches

1. Apply [`patches/`](../patches/README.md) to upstream xnulinux. I keep the tree at `/opt/xnulinux` in these examples, and the service runs the scripts from there as your user.
2. Build XNU and the kernel collection the way upstream's README says. The patches change `xnu-patches/` and `scripts/apple-kc/keep.txt`, so a kernel collection built from unpatched upstream won't do.
3. Make the first system disk on a Mac with upstream's `scripts/mk-macvm-disk.sh`. Patch 0033 changes that script. That disk has no A/B slots, so once it runs, use it to make a slot disk with `scripts/xnulinux-mkimage` and move onto that (section 8). After that the host needs no Mac.
4. GPU: build virglrenderer the way upstream's `tools/dgx-spark/gpu/build-virglrenderer.sh` does. I installed it to `/usr/local`, which is why `xnulinux.conf` exports `PKG_CONFIG_PATH`; without it, `xnudrmd` builds without the virglrenderer backend.

## 2. Kernel command line

| Parameter | Why |
|---|---|
| `kvm-arm.mode=nvhe` | **Required.** Linux has to run at EL1, or `fki.ko` refuses to load. KVM still works. |
| `movablecore=48G` | Room in `ZONE_MOVABLE` that guest DRAM is allocated from on demand (patch 0013). Linux keeps all its memory while macOS is stopped and gets it back when macOS stops. Make it at least `RAM_MB`, plus some slack. |
| `nokaslr` | Keeps the Linux kernel image from landing in the middle of `ZONE_MOVABLE` and splitting it. |
| `log_buf_len=128M` | The guest's kernel log is loud. |
| `mem_sleep_default=deep` | Optional. On my laptop s2idle never gets the SoC into its low-power state and draws 12-18 W; deep suspend draws about 1 W. macOS keeps running through either (patches 0018, 0069). |

Secure Boot is off and lockdown is `none` on my machine: `fki.ko` is unsigned, and it finds `kallsyms_lookup_name` through a kprobe.

A GRUB entry, as an `/etc/grub.d/09_xnulinux` that you run through `grub-mkconfig`:

```sh
#!/bin/sh
exec tail -n +3 $0
menuentry 'Linux (xnulinux)' --class gnu-linux --id xnulinux {
	load_video
	insmod part_gpt
	insmod btrfs
	search --no-floppy --fs-uuid --set=root YOUR-ROOT-FS-UUID
	linux /vmlinuz-linux root=UUID=YOUR-ROOT-FS-UUID rw kvm-arm.mode=nvhe movablecore=48G nokaslr log_buf_len=128M
	initrd /initramfs-linux.img
}
```

`xnulinux.service` starts only when the kernel command line has `kvm-arm.mode=nvhe`, so the same install can still boot normally from other entries.

## 3. `/etc/xnulinux.conf`

Start from [`host/etc/xnulinux.conf.example`](../host/etc/xnulinux.conf.example). `xnulinux-boot.sh` reads it. What I set:

- `FKI_ARGS="carve_base=0 carve_mb=0 cpu_list=..."`: with no carve-out, guest DRAM comes from `ZONE_MOVABLE`. `cpu_list` is the Linux CPUs the guest's CPUs run on, in order, and the last one is for `xnu.ko`'s monitor thread. Mine is 8 X925 cores, then 6 A725 cores, then the monitor. The CPU numbers depend on how your kernel enumerates the cores (`lscpu -e`). Patch 0010 explains which cores a cluster can use. Changing it needs `rmmod fki`.
- `CPUS=14`, plus `ecpus=0x3f00` in `XNU_ARGS`, which marks guest CPUs 8-13 as efficiency cores.
- `RAM_MB=24576`: change it and `systemctl restart xnulinux`, no reboot needed.
- `XNU_ARGS="vm16k=1 fb_width=2880 fb_height=1800 ..."`: 16 KB VM pages, and the guest screen size (the panel's own). `fb_max_width=3840 fb_max_height=2400` reserves room for the larger HiDPI modes (patch 0031), 37 MB.
- `GPU=auto`, plus `SOC_NAME` and `GPU_MODEL` for the names System Information shows.
- `DISK`, `MAC_CONF`, `KEYSTORE`, `NVRAM`: I keep them in their own btrfs subvolume, `/var/lib/xnulinux`. The keystore and NVRAM files are what make sign-ins and settings survive a restart (patches 0009 and 0011).
- `SLOTS_CONF`: the A/B slot file (section 8). The booted slot supplies the kernel collection and the static trust cache, so `IMAGE` and `TRUSTCACHE` aren't set. Your own platform binaries (`xnu-apfs`, `usbci-host`) go in `/etc/xnulinux/local-cdhashes.txt`, one cdhash per line, and every slot the tools install gets them.
- `GUEST_SSH`, `IPSW_CACHE`, and optionally `BUILD_IMAGE`/`BUILD_HOME`: for the update and disk tools (section 8).

## 4. Host services and files

| File | Install to | What |
|---|---|---|
| `host/etc/systemd/system/xnulinux.service` | `/etc/systemd/system/` | Starts the guest at boot (`xnulinux-boot.sh --wait`) and stops it cleanly at shutdown: it runs `sync` in the guest, then stops it. Restarts after a panic. Set `User=` and the paths. |
| `host/etc/systemd/system/xnulinux.service.d/` | same, `.d/` | Optional drop-ins: `lan-route.conf` runs `host/sbin/xnulinux-lan-route` (lets your LAN reach the guest, and keeps the LAN away from the host's guest-only services on 192.168.77.1); `snapshot.conf` runs `host/sbin/xnulinux-snapshot` (a read-only btrfs snapshot of `/var/lib/xnulinux` after each clean stop). Scripts go to `/usr/local/sbin/`. |
| `host/etc/systemd/system/xnu-vnc.service` | `/etc/systemd/system/` | Optional: VNC on 127.0.0.1:5900, straight from the guest framebuffer (patch 0002). The password goes in `/etc/xnulinux/vnc-password`. |
| `host/etc/systemd/system/xnu-usbip.service` | `/etc/systemd/system/` | Optional: USB/IP server for iPhones and iPads (section 7). |
| `host/etc/udev/rules.d/70-xnu-fb.rules` | `/etc/udev/rules.d/` | Lets the user at the seat open `/dev/xnu-fb` and `/dev/xnu-input`, so the viewer doesn't need root. |
| `host/etc/udev/rules.d/70-xnulinux-touchscreen.rules` | `/etc/udev/rules.d/` | Lets the viewer grab the built-in touchscreen in fullscreen, so KWin's touch gestures don't take macOS's swipes (patch 0077). The IDs are this laptop's ELAN panel (`04f3:4664`). |
| `host/etc/udev/rules.d/70-xnulinux-touchpad.rules` | `/etc/udev/rules.d/` | Optional: lets the viewer grab the built-in touchpad for the Magic Trackpad passthrough. The vendor and product IDs are this laptop's Synaptics clickpad (`06cb:cfc5`); check yours with `libinput list-devices`. |
| `host/etc/NetworkManager/conf.d/99-xnulinux.conf` | `/etc/NetworkManager/conf.d/` | Keeps NetworkManager off `xnu0`. |
| `host/system-sleep/50-xnulinux.sh` | `/usr/lib/systemd/system-sleep/` | Suspend (s2idle or deep): the guest stays running (patches 0018, 0069), and deep cpuidle states are allowed only while asleep. Hibernate: the guest is stopped first, so its memory goes back to Linux, and started again afterwards. |

The guest's network is `xnu0` on the host: the host is 192.168.77.1 and the guest is set to 192.168.77.77. Several files assume those addresses.

## 5. The desktop

- `host/bin/mac-gui`: starts the service if needed, waits for `/dev/xnu-fb`, then runs `xnu-sdl-viewer --swap-alt-cmd --fullscreen` (patches 0007 onwards). Ctrl+Alt+F leaves fullscreen and Ctrl+Alt+Q quits. `MAC_GUI_VNC=1` uses TigerVNC on `xnu-vnc` instead. Put it on your `PATH`, along with `host/applications/mac-gui.desktop`.
- `host/kde/kwinrulesrc.example`: a KWin rule that opens the viewer on a given virtual desktop. Fill in your desktop's UUID.
- `host/kde/inputactions/`: with the [InputActions](https://github.com/InputActions/kwin) KWin plugin (`host/kde/inputactions-kwin/PKGBUILD` builds it for aarch64), four-finger swipes in the macOS window become Mission Control, App Exposé and Space switching, sent with `host/bin/mac-key.c` (`cc -O2 -o ~/.local/bin/mac-key mac-key.c`). Three-finger swipes stay Plasma's.
- `host/bin/xnu-clipd.py` (as `~/.local/bin/xnu-clipd`, with `host/systemd-user/xnu-clipd.service`) and `guest/src/xnu-clip-agent.m` (built in the guest, run by `guest/LaunchAgents/local.xnulinux.xnu-clipboard.plist`): a two-way clipboard for text and PNG images, over TCP on 192.168.77.1:19877.
- `xnu-nfsd` (`tools/hosted/xnu-nfsd/` in the patched tree, patch 0063; build and install it as its README says) and `guest/bin/xnu-mount-host-shares` (run by `guest/LaunchDaemons/local.xnulinux.host-shares-mount.plist`; set `U` in it to your macOS user): shares host directories with the guest over NFSv3 on 192.168.77.1:12049. List them in `~/.config/xnu-nfsd/exports` ([`host/xnu-nfsd/exports.example`](../host/xnu-nfsd/exports.example)); the guest mounts the server's `/`, which holds every export as a subdirectory, once at `/private/var/xnu-host-shares` (`nobrowse`, patch 0068), and links `/Users/<you>/<name>` to each export in it. One mount with links instead of a mount per export, because Finder puts an eject button on the root of every mounted volume, `nobrowse` or not. The script turns an empty directory left by the old per-export layout into the link and leaves a non-empty one alone. `nocase` after an entry looks names up ignoring case, as a Mac volume does; I use it for `~/Documents`, which macOS apps expect. After changing the list, restart `xnu-nfsd` and run `sudo xnu-mount-host-shares` in the guest. Files the host user owns show up as the guest's first user, 501:20, so git in the guest doesn't complain about dubious ownership, and file handles survive a restart of `xnu-nfsd`. There's no authentication, so it relies on that address being reachable only from the guest (see `xnulinux-lan-route`). The update and disk tools (section 8) also need `xnu-nfsd` in `PATH`.
- `host/bin/xnu-brightnessd.py` (as `~/.local/bin/xnu-brightnessd`, with `host/systemd-user/xnu-brightnessd.service`; needs PyGObject) and `guest/src/xnu-brightness-agent.m` (built in the guest as the comment at its top says, run by `guest/LaunchAgents/local.xnulinux.xnu-brightness.plist`): keeps macOS's brightness and KDE's in sync both ways, over UDP on 192.168.77.1:47131. macOS's slider comes from patch 0046; the host side goes through PowerDevil's `org.kde.ScreenBrightness` D-Bus interface, so it needs Plasma 6.
- `host/bin/mac-gui.env`: copy to `~/.config/xnulinux/mac-gui.env`. Settings the viewer reads when it starts: `XNU_TOUCHPAD_PASSTHROUGH=1` passes the touchpad through as a Magic Trackpad 2 (patch 0021; turn on natural scrolling in macOS then), with palm rejection tuned by `XNU_TOUCHPAD_PALM`, `XNU_TOUCHPAD_DWT_MS` and `XNU_TOUCHPAD_EDGE_PCT` (patch 0036), `XNU_TOUCHSCREEN=0` stops passing the touchscreen through as macOS's native touchscreen (on by default, patches 0075-0079), `XNU_FB_ZEROCOPY=0` makes the guest copy every frame again (for comparisons).
- Display modes: System Settings > Displays offers "looks like" 800x600 up to 1920x1200 at 2x (patches 0031, 0032). The switch happens in place.
- `host/hp-arm64-hotkeys/`: the HP OmniBook X 14's F11 (mic mute) and F12 keys come through ACPI WMI, and `linux-omarchy` is built without `CONFIG_ACPI_WMI`; this driver turns them into `KEY_MICMUTE` and `KEY_PROG2`. Install it with DKMS (`sudo cp -r host/hp-arm64-hotkeys /usr/src/hp-arm64-hotkeys-1.0 && sudo dkms install hp-arm64-hotkeys/1.0`). I bind F12 ("Launch (2)" in KDE's shortcuts) to `mac-gui`, which switches to the macOS desktop and back. In the fullscreen viewer the whole function-key row works (patch 0029).
- Sound: `tools/hosted/xnu-audio/` in the patched tree (patches 0025 to 0027) has its own README.

## 6. Inside the guest

- **Apple Account**: patch 0033 sets this up when it makes the disk. On a disk made without it, install `guest/LaunchDaemons/local.xnulinux.bootout-mobileactivation.plist` and set `AKDisablePiggy`: `sudo defaults write /Library/Preferences/.GlobalPreferences AKDisablePiggy -bool true`.
- **Password**: `passwd` and `dscl -passwd` fail, because the guest has no Secure Enclave. `host/bin/mac-passwd USER` writes the password hash over SSH instead, and updates `/etc/kcpassword` for auto-login.
- **Scroll direction**: if the host already applies natural scrolling, `defaults write -g com.apple.swipescrolldirection -bool false` in the guest stops it being reversed twice. Patch 0015 deals with this in the viewer.
- **Locale**: the disk skips Setup Assistant and ends up with `en_001`. Fix it with `defaults write -g AppleLanguages -array en-US` and `defaults write -g AppleLocale -string en_US`.

## 7. USB passthrough

```
iPhone --USB--> host: usbip-host <- sing-usbip server (xnu-usbip.service, 192.168.77.1:3240)
                                       | TCP over xnu0
guest: usbci-host -> libsingusbip.dylib (sing-usbip client) -> AppleUSBUserHCI -> usbmuxd / Xcode
```

1. Build sing-usbip with [`third-party/sing-usbip/`](../third-party/sing-usbip/README.md): the server for the host (`/usr/local/bin/sing-usbip`), and the client in the guest as `-buildmode=c-shared` (`/usr/local/lib/libsingusbip.dylib`).
2. In the guest, build `guest/usb/usbci-host.c`, sign it ad hoc with `guest/usb/entitlements.plist`, and install it as `/usr/local/libexec/usbci-host`, with `guest/usb/local.xnulinux.usbci-host.plist` in `/Library/LaunchDaemons/`.
3. Add `usbci-host`'s cdhash (`codesign -dvvv`) to `/etc/xnulinux/local-cdhashes.txt` and to the booted slot's trust cache with `scripts/add-trustcache.py` (on a disk without slots: a trust cache of your own, set as `TRUSTCACHE=`), and restart the guest. The USB host-controller entitlement is only honoured for platform code. That's why `usbci-host` is a tiny fixed binary that loads the client with `dlopen`: the client can be rebuilt without another trust cache.

While `xnu-usbip.service` runs, the devices it lists with `-d VID:PID` are taken away from Linux as soon as they're plugged in. Charging still works. As shipped it lists Apple's iPhone and iPad IDs (normal, recovery and DFU mode). The passthrough itself isn't Apple-specific: add a `-d` for another device and the guest imports it too. Whether it then works depends on macOS having a driver for it. Of the in-kernel USB drivers, the kernel collection keeps only the host stack, Apple's iOS-device driver and the CDC network drivers (patch 0003); DriverKit drivers can load too. I tried the laptop's UVC camera: it attaches with all six interfaces and its HID interface gets a DriverKit driver, but nothing takes the camera interface, and I haven't looked into why. For the camera, use `tools/hosted/xnu-camera` (patch 0073) instead: it streams the host's V4L2 camera to a macOS camera extension and leaves the device with Linux.

## 8. macOS updates, new disks, factory reset

Patches 0061 to 0066 add A/B slots and the host tools around them (0059 and 0067 add macOS 27.3); `docs/ab-upgrade.md` in the patched tree is the manual. In short:

- A slot disk holds two macOS installs (slots A and B) as APFS root snapshots of the System volume, each with its own cryptex volume and its own kernel collection and trust cache in `/lib/firmware/xnu/slots/<SLOT>/`. The Data volume is shared. `scripts/xnulinux-slot` switches slots, runs trial boots (`switch B --try 2`) and rolls back to the good slot after failed ones.
- `scripts/xnulinux-upgrade --version 27.3` installs another macOS build into the inactive slot from the running guest and boots it on trial; `xnulinux-slot mark-good` keeps it.
- `scripts/xnulinux-mkimage` makes a new disk from an IPSW, on a second disk the running guest gets (`disk2=`, patch 0062). `scripts/xnulinux-powerwash` replaces the install with a clean one of the same version; `scripts/xnulinux-export` packs an install for another host.

They need `xnu-apfs` built in the guest and its cdhash trusted, blacktop's [`ipsw`](https://github.com/blacktop/ipsw), and `xnu-nfsd` on the host. My disk has macOS 27.2.1 in slot A and 27.3 in slot B, which is the one I run. XnuDisplay knows the framebuffer layout of these two versions only (patch 0067) and refuses to start on any other.

## Known issues

- Keep macOS's own Software Update off. It would revert the System volume or delete the slot snapshots (patch 0061 refuses those calls); update with `xnulinux-upgrade` instead.
- Without `kvm-arm.mode=nvhe`, `fki.ko` won't load and the service skips itself.
- Stop the guest (`systemctl stop xnulinux`) before rebooting the host by hand. Killing it is like pulling the power on the guest's disk.
- Video in Safari: upstream (#213) composites protected video into the frame. Other separate video layers are still refused, so WindowServer composites those into the desktop itself.
- `xnu-nfsd`, `xnu-clipd`, `xnu-brightnessd`, the audio sink and USB/IP have no authentication. They bind 192.168.77.1 and rely on the firewall rules in `xnulinux-lan-route`.
