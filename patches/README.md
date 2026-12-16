# Patches to xnulinux

A `git format-patch` series against upstream [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux).

- **Base**: `1a2a246` ("fix(xnu-ko,xnu-patches): distinguish CPUs across Aff2 clusters (#118)"), upstream `main` as of 2026-12-16. This is what I build and run.

## Applying

```sh
git clone https://github.com/AFK-surf/xnulinux.git
cd xnulinux
git checkout -b spark 1a2a246
git am --whitespace=nowarn /path/to/xnulinux-spark/patches/*.patch
```

Use `--whitespace=nowarn`. Some patches add files under `xnu-patches/` that are themselves patches, and their context lines start with a space followed by a tab. With `apply.whitespace=fix` in your git config, `git am` "fixes" those lines and corrupts the nested patches.

Then build and boot as upstream's README describes. The `fki.ko` and `xnu.ko` modules and the kernel collection have to be rebuilt, because several patches change `xnu-patches/` (the XNU kernel itself), the kexts and `scripts/apple-kc/keep.txt` (which kexts go into the kernel collection).

## What each patch does

The subjects say what each patch does; the commit messages explain why. In groups:

| Patches | Area |
|---|---|
| 0001 | `fb_dump` opened from insmod's context, not a kernel thread, so it works after an initramfs `switch_root`. |
| 0002, 0006 | `/dev/xnu-fb` (`fki.ko` misc device exporting the guest framebuffer), `xnu-vnc` (libvncserver on top of it), `fb2png.py` reading it. |
| 0003 | Keeps the USB host stack in the kernel collection; `scripts/add-trustcache.py` for adding your own cdhashes. |
| 0004, 0019 | Less log noise: XnuDisplay statistics only when something is wrong; AppleVPCredentialManager asserts filtered. |
| 0005 | Platform binaries that load third-party code (coreaudiod's driver service, shells, perl) really run with their pointer-authentication keys off, so arm64 plug-ins load in them. |
| 0007, 0008, 0013, 0014 | `xnu-sdl-viewer`: a native Wayland window on `/dev/xnu-fb`, with fullscreen, keyboard capture, Alt+Tab, Ctrl+Alt+Q to quit, IME disabled, and the host's scroll direction. |
| 0009 | Event-driven framebuffer and input (`poll()` on `/dev/xnu-fb`, an in-memory `/dev/xnu-input` ring), cursor export, hi-res scrolling, persistent keystore. |
| 0010 | Disk: QD32 async zero-copy scatter-gather I/O with UNMAP/TRIM. Network: batched event-driven RX/TX, MTU up to 9000. GPU bridge: 8 concurrent host-call slots, multi-threaded `xnudrmd`. NVRAM persisted to a host file. |
| 0011, 0015 | Apple Account / iCloud: keep FairPlayIOKit (kclink relocates its pointers with addends) and a Wi-Fi MAC in `/chosen` so Absinthe signs. |
| 0012, 0016 | Guest DRAM allocated on demand from `ZONE_MOVABLE` and returned to Linux on stop; the framebuffer is remapped when the guest restarts at a new address. |
| 0017, 0018 | Host suspend and resume (s2idle; deep with 0067) without stopping XNU (`fki.ko` PM notifier, all XNU CPUs parked in freezable sleep); a test of the `fki.ko` reload that waits for the viewer. |
| 0020, 0027 | The laptop's touchpad passed through to macOS as a Magic Trackpad 2 (multi-finger gestures, inertia), opt-in; KDE's view of the touchpad resynced after the viewer lets it go. |
| 0021, 0029 | `fki.ko`: host calls stay on the CPU they entered on, debug and SError exceptions are unmasked only on a Linux stack, a nested call runs in place; KVM tests for these and for the framebuffer slots (`fki-ko/test/vm/`). |
| 0022 | Zero-copy display on upstream's display control words (#212): while a viewer counts `present_beat` (a `/dev/xnu-fb` ioctl, no root needed), XnuDisplay names WindowServer's surfaces and `/dev/xnu-fb` maps them, so no frame is copied. It falls back to copying while another program maps the framebuffer. |
| 0030, 0031 | More HiDPI modes: XnuDisplay also publishes the larger timings of the screen's aspect that fit the room `xnu.ko` reserves (`fb_max_width`/`fb_max_height`), and System Settings switches between them in place. Scaled modes (1504x940, 1600x1000, 1680x1050 points) are shown whole, from their own surfaces. |
| 0023, 0028 | Keys in the fullscreen viewer: Ctrl+Alt+arrows run KWin's Overview, Grid View and desktop switching; the HP function-key row (brightness, mute, mic mute, media keys through a Consumer Control HID device). |
| 0024, 0025, 0026 | `tools/hosted/xnu-audio/`: an `XnuAudio.driver` HAL plug-in (speakers and microphone) talking UDP to `xnu-audio-sink` on the host, which plays and records through PipeWire, with volume and mute kept in sync both ways. |
| 0032 | `mk-macvm-disk.sh`: no 60 s mobileactivationd wait and no 600 s two-factor wait when signing in to an Apple Account. |
| 0033 | Host events (network, input, disk) reach XNU only once their driver has called in. Before, one left over from the last run crashed the first start after a stop in `sched_startup` (`SIGPdisabled`), and the automatic restart came up. |
| 0034 | Battery: the host's battery and charger (percentage, charging, time left, USB-C PD watts) show up in macOS's menu bar, Control Center, System Settings > Battery and `pmset` (`fki_power.c`, kext `XnuBattery`). |
| 0035 | Palm rejection for the passed-through touchpad, which libinput no longer sees while the viewer holds the grab: contacts the touchpad itself reports as palms (`MT_TOOL_PALM`), new touches within 300 ms of typing, and touches landing in the left/right 8% strips are held back from macOS until they lift or move into the middle. A click with no other finger down lets only the newest held-back touch through, so a resting palm doesn't turn it into a secondary click. `XNU_TOUCHPAD_PALM`, `XNU_TOUCHPAD_DWT_MS`, `XNU_TOUCHPAD_EDGE_PCT`. |
| 0036 | Extended attributes on file systems without native ones (NFSv3, FAT, exFAT) answer "no such attribute" like real macOS, through AppleDouble `._` files, instead of "not supported": `fileproviderd` no longer reloads its domain at 130% CPU while `~/Documents` is on the NFS share. |
| 0037, 0038, 0039 | Sensors: the host's hwmon temperatures and powers as Apple silicon HID sensor services (kext `XnuSensors`), so apps that look for them (3DMark's launcher traps without them) start. |
| 0040, 0041 | The CPU Metal plug-in presents `CAMetalLayer` drawables from a command buffer, and implements the pipeline-state entry points it fell through on (WindowServer aborted in GameOverlay's `compute_average_luma`). |
| 0042 | XnuDisplay refuses to scan out a fullscreen app's surface in a format it cannot copy (10-bit `l10r`), so WindowServer composites instead of the screen freezing. |
| 0043 | `xnu-sdl-viewer --screenshot FILE` saves the frame the running viewer shows, over a Unix socket, for automated tests. |
| 0044 | Drops the viewer's Shift+brightness 1% step: this keyboard's firmware turns any modifier plus F1-F12 into plain F-keys, so the branch was unreachable. |
| 0045 | Brightness in macOS: a virtual HID Monitor Control device paired with the display, so Control Center and System Settings show brightness sliders. The kext only records the level macOS sets and announces changes; `host/bin/xnu-brightnessd.py` and `guest/src/xnu-brightness-agent.m` keep it in step with the host's backlight (`docs/setup.md`). |
| 0046 | Pipeline reflection answered from metal2vulkan, so engines that compile shaders at run time bind their arguments (3DMark Steel Nomad drew a black screen). |
| 0047, 0050 | The viewer takes the touchpad only once the pointer is really in its window, and never while a KWin overlay such as Overview is up (it asks KWin over D-Bus), so a gesture in Overview no longer ends up in macOS. |
| 0048, 0052 | metal2vulkan's guest isolation is off by default, which takes Steel Nomad from about 230 to 145 ms of GPU time a frame; `XNU_CPU_METAL_ISOLATION=1` turns it back on, `XNU_CPU_METAL_UNCONTAINED=1` drops buffer containment as well. |
| 0049, 0051 | metal2vulkan: LLVM integer intrinsics on odd widths (Wild Life Extreme's `llvm.bitreverse.i4`), and handle tables probed at the id before a binary search. |
| 0053, 0054, 0055 | Shader debugging, off by default: `METAL2VULKAN_REPLACE_SPIRV` swaps in a hand-edited SPIR-V module, `XCM_DUMP_METALLIB` saves the Metal libraries a process makes. |
| 0056 | `xnu.ko`'s console line buffer is serialized across CPUs, so concurrent console output no longer interleaves or overruns. |
| 0057 | kclink rebinds a kept kext's pointers by symbol name instead of a build-specific address, so `rebind.txt` holds across macOS builds. |
| 0058 | `xnulinux-boot.sh` uses the modules already built for the running kernel when a kernel update has replaced its build tree before the reboot. |
| 0059 | A/B slots: two macOS installs on one disk as APFS root snapshots, each with its own cryptex volume, kernel collection and trust cache; `scripts/xnulinux-slot` switches, runs trial boots and rolls back. |
| 0060 | A second disk for the guest, `disk2=`, shown to macOS as an external disk. |
| 0061 | `tools/hosted/xnu-nfsd`: the user-space NFSv3 server that shares host directories with the guest. Stable file handles, host files shown as the first macOS user's, optional case-insensitive lookups. |
| 0062, 0064 | `scripts/xnulinux-upgrade` installs another macOS build into the inactive slot from the running guest, fetching only the parts of the IPSW it needs and keeping setuid bits (0064); `scripts/xnulinux-mkimage` makes a new disk from an IPSW without a Mac. |
| 0063 | `scripts/xnulinux-powerwash` resets the install to a clean one of the same version; `scripts/xnulinux-export` packs an install for another host. |
| 0065 | XnuDisplay on both macOS 27.2 and 27.3, whose framebuffer object's layouts differ: upstream knows 27.3's only; here the field offsets of both are a table chosen at start, and an unknown layout is refused. |
| 0066 | `xnu-nfsd` serves every export under its `/`, so the guest mounts once and links `~/<name>` into that mount, and Finder shows no eject buttons on the shares. `vm-net-up.sh` NATs on any interface but `xnu0`: at boot the Wi-Fi uplink can come up after it runs, and then the guest had no NAT at all. |
| 0067 | Deep suspend (`mem_sleep=deep`, PSCI `SYSTEM_SUSPEND`) with macOS running: the parked XNU threads drop their `migrate_disable()` pin while asleep, so Linux can take their CPUs down instead of hanging on the first one. The system counter keeps running through deep, so macOS's clock stays right. |
| 0068 | Battery: AC state comes from the mains supply when the host has one. The laptop's USB-C port stayed online at 20 V after the charger was pulled, so macOS kept showing AC power. |
| 0069, 0070, 0072 | CPU Metal plug-in fixes for Core Image, Photo Booth and FaceTime: `MTLCompileOptions`' private compiler arguments are passed on (CIKL kernels compile again), an IOSurface's seed moves when the GPU writes it in place (camera previews no longer freeze on their first frame), function signatures are reflected from the metallib and drawables are marked. |
| 0071 | `tools/hosted/xnu-camera`: the host's webcam in macOS. `xnu-camera-source` streams the V4L2 camera over TCP only while the guest captures, and a CoreMediaIO camera extension offers it as "xnulinux Camera". The extension needs a development signature; its README covers building and signing. |
| 0073, 0074, 0075, 0077 | A native touchscreen: the laptop's touchscreen is macOS's built-in direct-touch screen (BackBoard's main display digitizer), with taps, scrolling, pinch, the Dock, Mission Control and swipes between desktops, mapped onto the desktop in any display mode. On whenever the host has a touchscreen (0077), `XNU_TOUCHSCREEN=0` turns it off; in fullscreen the viewer grabs the touchscreen so KWin's touch gestures leave the swipes to macOS. |
| 0076 | `vm-xnu-rebuild.sh` stops when a kext fails to build, instead of making a kernel collection without it (one without XnuDisplay boots with no screen). `KEXT_LENIENT=1` keeps the old behavior. |
| 0078 | `xnu.ko` parameters `mlb`, `model_number` and `region_info` (`MLB`, `MODEL_NUMBER`, `REGION_INFO` in the boot script) put the board serial, order number and region in the device tree, as a real Mac has them. Unset, nothing changes. |
| 0079, 0080 | `xnu-sdl-viewer` tells the USB passthrough policy whether its window has the focus, for the policy's `auto` default (see `third-party/sing-usbip/` and `docs/setup.md`). |
| 0081, 0082, 0084, 0085 | More of Apple's kexts kept in the kernel collection, all of which start only when a device appears or something uses them: USB mass storage and SCSI block drivers (USB disks, card readers), UVC cameras and USB audio, USB keyboards, mice and game controllers, optical drives, CoreStorage and RAID, USB Ethernet, cd9660, PPP/L2TP, `IO80211Family`, `IOUserEthernet`. EndpointSecurity is left out because the guest stops at boot with it, and Bluetooth HID for room (0085). |
| 0083 | kclink leaves build metadata (`BuildMachineOSBuild`, the `DT*` keys and the like) out of the kept kexts' prelink info, which otherwise outgrows its room below the kernel's `__DATA`. |

## Credits

- 0007 starts from xxnuo's SDL2 viewer in upstream PR [#133](https://github.com/AFK-surf/xnulinux/pull/133), moved onto `fki.ko`'s `/dev/xnu-fb` and reworked by the later patches.
- Everything else is mine, written with AI coding assistants (the `Co-Authored-By` trailers say which).
- Some patches are cherry-picked from branches I also opened as upstream pull requests. Where upstream merges an equivalent change, the patch here will stop applying. Earlier versions of this series had their own patches for more than 10 CPUs and for macOS 27.3's AMFI; upstream has both now (#118 and `4c58c38`), so they are gone.

## License

Each patch is under the license of the upstream files it touches: see upstream's `LICENSE` and `LICENSES/`. The WTFPL in this repository's root does not apply to the patches.
