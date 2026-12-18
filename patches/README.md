# Patches to xnulinux

A `git format-patch` series against upstream [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux).

- **Base**: `e5dd545` ("fix(xnu-patches): NECP matches a signing identifier in a policy that names no application"), upstream `main` as of 2026-12-17, which has the shared-memory sound (#217). This is what I build and run.

## Applying

```sh
git clone https://github.com/AFK-surf/xnulinux.git
cd xnulinux
git checkout -b spark e5dd545
git am --whitespace=nowarn /path/to/xnulinux-spark/patches/*.patch
```

Use `--whitespace=nowarn`. Some patches add files under `xnu-patches/` that are themselves patches, and their context lines start with a space followed by a tab. With `apply.whitespace=fix` in your git config, `git am` "fixes" those lines and corrupts the nested patches.

Then build and boot as upstream's README describes. The `fki.ko` and `xnu.ko` modules and the kernel collection have to be rebuilt, because several patches change `xnu-patches/` (the XNU kernel itself), the kexts and `scripts/apple-kc/keep.txt` (which kexts go into the kernel collection).

## What each patch does

Related commits are squashed into one patch per topic; each patch's message keeps the messages of the commits it was made from. In groups:

| Patches | Area |
|---|---|
| 0001 | `/dev/xnu-fb` (`fki.ko` misc device exporting the guest framebuffer), `xnu-vnc` (libvncserver on top of it) and `fb2png.py` reading it; `fb_dump` opened from insmod's context so it works after an initramfs `switch_root`; XnuDisplay logs its statistics only when something is wrong. |
| 0002 | Platform binaries that load third-party code (coreaudiod's driver service, shells, perl) really run with their pointer-authentication keys off, so arm64 plug-ins load in them. |
| 0003, 0008 | `xnu-sdl-viewer`: a native Wayland window on `/dev/xnu-fb`, with fullscreen, keyboard capture, Alt+Tab, Ctrl+Alt+Q to quit, IME disabled, and the host's scroll direction. |
| 0004 | Event-driven framebuffer and input (`poll()` on `/dev/xnu-fb`, an in-memory `/dev/xnu-input` ring), cursor export, hi-res scrolling, persistent keystore. |
| 0005 | Disk: QD32 async zero-copy scatter-gather I/O with UNMAP/TRIM. Network: batched event-driven RX/TX, MTU up to 9000. GPU bridge: 8 concurrent host-call slots, multi-threaded `xnudrmd`. NVRAM persisted to a host file. |
| 0006 | The kernel collection and kclink. Apple's USB host stack is kept, and `scripts/add-trustcache.py` adds your own cdhashes. For Apple Account / iCloud, FairPlayIOKit is kept (kclink relocates its pointers with addends) and a Wi-Fi MAC goes in `/chosen` so Absinthe signs. kclink rebinds a kept kext's pointers by symbol name, so `rebind.txt` holds across macOS builds, and leaves build metadata out of the prelink info, which otherwise outgrows its room. More of Apple's kexts are kept, all of which start only when a device appears or something uses them: USB mass storage and SCSI block drivers, UVC cameras and USB audio, USB keyboards, mice and game controllers, optical drives, CoreStorage and RAID, USB Ethernet, cd9660, PPP/L2TP, `IO80211Family`, `IOUserEthernet`. EndpointSecurity is left out because the guest stops at boot with it, and Bluetooth HID for room. |
| 0007, 0009 | Guest DRAM allocated on demand from `ZONE_MOVABLE` and returned to Linux on stop; the framebuffer is remapped when the guest restarts at a new address. |
| 0010 | Host suspend and resume without stopping XNU (`fki.ko` PM notifier, all XNU CPUs parked in freezable sleep), with a test of the `fki.ko` reload that waits for the viewer. Deep suspend too (`mem_sleep=deep`, PSCI `SYSTEM_SUSPEND`): the parked XNU threads drop their `migrate_disable()` pin while asleep, so Linux can take their CPUs down. The system counter keeps running through deep, so macOS's clock stays right. |
| 0011 | AppleVPCredentialManager asserts filtered out of the console. |
| 0012, 0015 | The laptop's touchpad passed through to macOS as a Magic Trackpad 2 (multi-finger gestures, inertia), opt-in. |
| 0013 | `fki.ko`: host calls stay on the CPU they entered on, debug and SError exceptions are unmasked only on a Linux stack, a nested call runs in place; KVM tests for these and for the framebuffer slots (`fki-ko/test/vm/`). |
| 0014 | Zero-copy display on upstream's display control words (#212): while a viewer counts `present_beat` (a `/dev/xnu-fb` ioctl, no root needed), XnuDisplay names WindowServer's surfaces and `/dev/xnu-fb` maps them, so no frame is copied. It falls back to copying while another program maps the framebuffer. |
| 0015 | The viewer in fullscreen. Ctrl+Alt+arrows run KWin's Overview, Grid View and desktop switching, and the HP function-key row works (brightness, mute, mic mute, media keys through a Consumer Control HID device). For the touchpad passthrough: KDE's view of the touchpad is resynced after the viewer lets it go, and the viewer takes the touchpad only once the pointer is really in its window and never while a KWin overlay such as Overview is up. Palm rejection, because libinput no longer sees the touchpad while the viewer holds it: contacts the touchpad reports as palms, new touches within 300 ms of typing, and touches landing in the left/right 8% strips are held back until they lift or move into the middle (`XNU_TOUCHPAD_PALM`, `XNU_TOUCHPAD_DWT_MS`, `XNU_TOUCHPAD_EDGE_PCT`). Also `--screenshot FILE`, which saves the frame the running viewer shows for automated tests. |
| 0016 | `tools/hosted/xnu-audio/`: my earlier sound, an `XnuAudioUDP.driver` HAL plug-in (speakers and microphone) talking UDP to `xnu-audio-sink` on the host. Its devices are named "(UDP)" and it installs next to 0038's, for comparison. |
| 0017 | XnuDisplay. More HiDPI modes: it also publishes the larger timings of the screen's aspect that fit the room `xnu.ko` reserves (`fb_max_width`/`fb_max_height`), System Settings switches between them in place, and scaled modes are shown whole from their own surfaces. It refuses to scan out a fullscreen app's surface in a format it cannot copy (10-bit `l10r`), so WindowServer composites instead of the screen freezing. Brightness: a virtual HID Monitor Control device paired with the display gives Control Center and System Settings their sliders; `host/bin/xnu-brightnessd.py` and `guest/src/xnu-brightness-agent.m` keep it in step with the host's backlight (`docs/setup.md`). macOS 27.2 and 27.3, whose framebuffer object's layouts differ, are both known and an unknown layout is refused. The desktop's size is published next to the native format. |
| 0018 | `mk-macvm-disk.sh`: no 60 s mobileactivationd wait and no 600 s two-factor wait when signing in to an Apple Account. |
| 0019 | Host events (network, input, disk) reach XNU only once their driver has called in. Before, one left over from the last run crashed the first start after a stop in `sched_startup` (`SIGPdisabled`). |
| 0020 | Battery: the host's battery and charger (percentage, charging, time left, USB-C PD watts) show up in macOS's menu bar, Control Center, System Settings > Battery and `pmset` (`fki_power.c`, kext `XnuBattery`). AC state comes from the mains supply when the host has one. |
| 0021 | Extended attributes on file systems without native ones (NFSv3, FAT, exFAT) answer "no such attribute" like real macOS, through AppleDouble `._` files, instead of "not supported": `fileproviderd` no longer reloads its domain at 130% CPU while `~/Documents` is on the NFS share. |
| 0022 | Sensors: the host's hwmon temperatures and powers as Apple silicon HID sensor services (kext `XnuSensors`), so apps that look for them (3DMark's launcher traps without them) start. |
| 0023, 0025 | The CPU Metal plug-in: it presents `CAMetalLayer` drawables from a command buffer, implements the pipeline-state entry points it fell through on, answers pipeline reflection from metal2vulkan (3DMark Steel Nomad drew a black screen) and reflects function signatures from the metallib. For Core Image, Photo Booth and FaceTime, `MTLCompileOptions`' private compiler arguments are passed on and an IOSurface's seed moves when the GPU writes it in place. `XCM_DUMP_METALLIB` saves the Metal libraries a process makes. |
| 0024 | metal2vulkan: guest isolation is off by default, which takes Steel Nomad from about 230 to 145 ms of GPU time a frame (`XNU_CPU_METAL_ISOLATION=1` turns it back on, `XNU_CPU_METAL_UNCONTAINED=1` drops buffer containment as well); LLVM integer intrinsics on odd widths; handle tables probed at the id first; `METAL2VULKAN_REPLACE_SPIRV` swaps in a hand-edited SPIR-V module. |
| 0026 | `xnu.ko`'s console line buffer is serialized across CPUs, so concurrent console output no longer interleaves or overruns. |
| 0027 | A/B slots: two macOS installs on one disk as APFS root snapshots, each with its own cryptex volume, kernel collection and trust cache; `scripts/xnulinux-slot` switches, runs trial boots and rolls back. `xnulinux-boot.sh` uses the modules already built for the running kernel when a kernel update has replaced its build tree. |
| 0028 | A second disk for the guest, `disk2=`, shown to macOS as an external disk. |
| 0029 | `tools/hosted/xnu-nfsd`: the user-space NFSv3 server that shares host directories with the guest. Stable file handles, host files shown as the first macOS user's, optional case-insensitive lookups, every export under its `/` so the guest mounts once and Finder shows no eject buttons. `vm-net-up.sh` NATs on any interface but `xnu0`. |
| 0030 | `scripts/xnulinux-upgrade` installs another macOS build into the inactive slot from the running guest, fetching only the parts of the IPSW it needs; `scripts/xnulinux-mkimage` makes a new disk from an IPSW without a Mac; `scripts/xnulinux-powerwash` resets the install; `scripts/xnulinux-export` packs it for another host. `vm-xnu-rebuild.sh` stops when a kext fails to build (`KEXT_LENIENT=1` keeps the old behavior), `build-slot.sh` passes `XNU_ASSERTIONS` on, and `xnulinux-boot.sh` waits for `xnu.ko`'s DRAM before deciding to retry. |
| 0031 | `tools/hosted/xnu-camera`: the host's webcam in macOS. `xnu-camera-source` streams the V4L2 camera over TCP only while the guest captures, and a CoreMediaIO camera extension offers it as "xnulinux Camera". The extension needs a development signature; its README covers building and signing. |
| 0032 | A native touchscreen: the laptop's touchscreen is macOS's built-in direct-touch screen, with taps, scrolling, pinch, the Dock, Mission Control and swipes between desktops, mapped onto the desktop in any display mode. On whenever the host has a touchscreen, `XNU_TOUCHSCREEN=0` turns it off; in fullscreen the viewer grabs the touchscreen so KWin's touch gestures leave the swipes to macOS. |
| 0033 | `xnu.ko` parameters `mlb`, `model_number` and `region_info` (`MLB`, `MODEL_NUMBER`, `REGION_INFO` in the boot script) put the board serial, order number and region in the device tree, as a real Mac has them. Unset, nothing changes. |
| 0034 | `xnu-sdl-viewer` tells the USB passthrough policy whether its window has the focus, for the policy's `auto` default (see `third-party/sing-usbip/` and `docs/setup.md`). |
| 0035 | CPU features the host cores have: cache sizes read right on FEAT_CCIDX cores (they read as 256 bytes), and the AES, PMULL and SHA extensions read from `ID_AA64ISAR0_EL1` (Geekbench's Highway ran its fallback). |
| 0036 | `XnuSMC`, an SMC that tools such as Stats and iStat Menus find, answering their keys from the host's sensors and battery, including the N1X SoC's power page (SoC and system power, junction and GPU temperature). |
| 0037 | A shorter return to user space: ASTs taken only when pending, the user's registers stored once, no ISB before the ERET. |
| 0038 | `tools/hosted/xnu-sound`, upstream's shared-memory sound, with a microphone, volume and mute kept in sync with PipeWire both ways, latency reporting, and drift control in `xnu-sound-sink`. `test/loopback.py` measures it end to end (latency, jitter, wow, drift, dropouts) by looping the sink's output into its input while macOS plays and records. `docs/sound.md` covers installing and measuring it. |
| 0039 | Upstream's shared-memory XNU patch with its context redone to apply after 0004's fb-cursor patch. |
| 0040 | Files without a creation time (all of NFSv3) get their modification time, so Finder no longer shows them as created on 1 January 2001. |
| 0041 | macOS 27's work interval instance start is accepted, so apps built against an SDK before 26 no longer crash on their first two-finger scroll. |

## Credits

- 0003 starts from xxnuo's SDL2 viewer in upstream PR [#133](https://github.com/AFK-surf/xnulinux/pull/133), moved onto `fki.ko`'s `/dev/xnu-fb` and reworked by the later patches.
- Everything else is mine, written with AI coding assistants (the `Co-Authored-By` trailers say which).
- Some patches are cherry-picked from branches I also opened as upstream pull requests. Where upstream merges an equivalent change, the patch here will stop applying. Earlier versions of this series had their own patches for more than 10 CPUs and for macOS 27.3's AMFI; upstream has both now (#118 and `4c58c38`), so they are gone.

## License

Each patch is under the license of the upstream files it touches: see upstream's `LICENSE` and `LICENSES/`. The WTFPL in this repository's root does not apply to the patches.
