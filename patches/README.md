# Patches to xnulinux

A `git format-patch` series against upstream [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux).

- **Base**: `1b3b8f8` ("ci(workflows): cancel superseded non-main CI runs (#202)"). This is what I build and run.
- The series also applies cleanly on `88decfe` (#203, upstream `main` as of 2026-12-12). I haven't built or run it there.

## Applying

```sh
git clone https://github.com/AFK-surf/xnulinux.git
cd xnulinux
git checkout -b spark 1b3b8f8
git am --whitespace=nowarn /path/to/xnulinux-spark/patches/*.patch
```

Use `--whitespace=nowarn`. Some patches add files under `xnu-patches/` that are themselves patches, and their context lines start with a space followed by a tab. With `apply.whitespace=fix` in your git config, `git am` "fixes" those lines and corrupts the nested patches.

Then build and boot as upstream's README describes. The `fki.ko` and `xnu.ko` modules and the kernel collection have to be rebuilt, because several patches change `xnu-patches/` (the XNU kernel itself) and `scripts/apple-kc/keep.txt` (which kexts go into the kernel collection).

## What each patch does

The subjects say what each patch does; the commit messages explain why. In groups:

| Patches | Area |
|---|---|
| 0001 | `fb_dump` opened from insmod's context, not a kernel thread, so it works after an initramfs `switch_root`. |
| 0002, 0006 | `/dev/xnu-fb` (`fki.ko` misc device exporting the guest framebuffer), `xnu-vnc` (libvncserver on top of it), `fb2png.py` reading it. |
| 0003 | Keeps the USB host stack in the kernel collection; `scripts/add-trustcache.py` for adding your own cdhashes. |
| 0004, 0031 | Less log noise: XnuDisplay statistics only when something is wrong; AppleVPCredentialManager asserts filtered. |
| 0005 | Platform binaries that load third-party code (coreaudiod's driver service, shells, perl) really run with their pointer-authentication keys off, so arm64 plug-ins load in them. |
| 0007-0013, 0017, 0019, 0021, 0022 | `xnu-sdl-viewer`: a native Wayland window on `/dev/xnu-fb`, with fullscreen, keyboard capture, Alt+Tab, Ctrl+Alt+Q to quit, IME disabled, and the host's scroll direction. |
| 0014 | Event-driven framebuffer and input (`poll()` on `/dev/xnu-fb`, an in-memory `/dev/xnu-input` ring), cursor export, hi-res scrolling, persistent keystore. |
| 0015 | More than 10 hosted CPUs: MPIDR Aff2 is folded into the CPU table. Aff0 is 3 bits, so a cluster can only use cores with Aff0 below 8. |
| 0016, 0024, 0025, 0029 | Disk: parallel I/O, UNMAP/TRIM, then QD32 async zero-copy scatter-gather. Network: batched event-driven RX/TX, MTU up to 9000. GPU bridge: 8 concurrent host-call slots, multi-threaded `xnudrmd`. NVRAM persisted to a host file. |
| 0018, 0023, 0026 | Apple Account / iCloud: keep FairPlayIOKit (kclink relocates its pointers with addends) and a Wi-Fi MAC in `/chosen` so Absinthe signs. |
| 0020, 0027 | Guest DRAM allocated on demand from `ZONE_MOVABLE` and returned to Linux on stop; the framebuffer is remapped when the guest restarts at a new address. |
| 0028, 0029, 0030 | Host s2idle suspend and resume without stopping XNU (`fki.ko` PM notifier, all XNU CPUs parked in freezable sleep). |
| 0032, 0033 | `tools/hosted/xnu-audio/`: an `XnuAudio.driver` HAL plug-in (speakers and microphone) talking UDP to `xnu-audio-sink` on the host, which plays and records through PipeWire. |
| 0034 | `mk-macvm-disk.sh`: no 60 s mobileactivationd wait and no 600 s two-factor wait when signing in to an Apple Account. |

## Credits

- 0007 starts from xxnuo's SDL2 viewer in upstream PR [#133](https://github.com/AFK-surf/xnulinux/pull/133), moved onto `fki.ko`'s `/dev/xnu-fb` and reworked by the later patches.
- Everything else is mine, written with AI coding assistants (the `Co-Authored-By` trailers say which).
- Some patches are cherry-picked from branches I also opened as upstream pull requests. Where upstream merges an equivalent change, the patch here will stop applying.

## License

Each patch is under the license of the upstream files it touches: see upstream's `LICENSE` and `LICENSES/`. The WTFPL in this repository's root does not apply to the patches.
