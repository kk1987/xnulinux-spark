# Virtual machines in the hosted macOS, on the host's KVM

macOS runs as a guest here, without Apple's hypervisor (`kern.hv_support` doesn't exist). `libhvkvm.dylib` takes a program's Hypervisor.framework calls and has `xnu-hvd` on the Linux host carry them out with KVM, on the program's own memory. ARM64 guests only. The bridge needs no kernel or kext changes; Parallels' window and 3D need patches 0075-0079.

## Install

- **Host**: `gcc -O2 -o xnu-hvd hvd.c -lpthread`, install it as `/usr/local/bin/xnu-hvd`, and enable [`xnu-hvd.service`](../etc/systemd/system/xnu-hvd.service). It listens on 192.168.77.1:3246, for the guest only and without authentication, and runs as root.
- **Guest**: `brew install qemu`, `sh build.sh`, and `qemu-hvf` in `/usr/local/bin`. `DYLD_INSERT_LIBRARIES=~/.local/lib/hvkvm/libhvkvm.dylib ~/.local/lib/hvkvm/hvtest` should end with `PASS`.
- **UTM**: `TEAM=<your team ID> sh build-utm.sh` makes a separate copy, `UTM KVM.app`, with VMs of its own. It needs an Apple developer certificate. Run it again after UTM updates.
- **Parallels Desktop**: the app stays as it is.
  - Copy `libhvkvm.dylib` to `/usr/local/lib/hvkvm/` as root. Add `exec-env=prl_vm_app:DYLD_INSERT_LIBRARIES=/usr/local/lib/hvkvm/libhvkvm.dylib` to `BOOTARGS` in the host's `/etc/xnulinux.conf`, next to `amfi_get_out_of_my_way=1`, and restart macOS. With a wrong path `prl_vm_app` just dies with SIGSYS.
  - Each VM needs `prlctl set <vm> --system-flags "devices.gic.hv_support=1"`, and `--3d-accelerate highest` for 3D. `tools/hosted/xnu-parallels/` in the patched tree (patch 0053) does both by itself for every VM. Leave nested virtualization off.

```
qemu-hvf -m 2048 -smp 4 -nographic -bios /opt/homebrew/share/qemu/edk2-aarch64-code.fd -cdrom alpine-virt-aarch64.iso
```

## What works

QEMU 11.1 and UTM 5.0.9 with Alpine: networking, reboot, shutdown, and `savevm`/`loadvm` from the command line; in UTM also the window, pause, and OpenGL and Vulkan on the host's GPU. Windows 11 ARM boots to its lock screen in UTM; I haven't tested further.

Parallels Desktop 27.1.0 (the trial version):

- Fedora 44: networking, Parallels Tools, pause, suspend and resume, live snapshots, reboot, shutdown. OpenGL 4.0 on the GPU: `glmark2-gbm --validate` has no failures, and its off-screen score is 3211 against llvmpipe's 594. Sound and shared folders are untested.
- Windows 11: the unattended installation with TPM and Secure Boot, networking, Parallels Tools, the desktop, Coherence, and Edge, Paint and Notepad on Direct3D 11. Games and suspend are untested.

Alpine, 4 CPUs, one run each:

| | QEMU in macOS | QEMU on the host |
|---|---|---|
| sha256 of 1 GB, one CPU | 3.14 s | 3.28 s |
| sha256 of 4 x 1 GB, 4 CPUs | 3.19 s | 3.50 s |
| 2000 x fork and exec | 0.32 s | 0.31 s |

## Limits

- At most 16 CPUs per VM, all on one kind of core. The VM's memory comes out of macOS's and stays wired.
- No nested virtualization, SVE/SME or debug breakpoints. Snapshots only load on this bridge, not on a real Mac.
- The library goes in with `DYLD_INSERT_LIBRARIES`, which reaches only what a program links at its start. UTM loads QEMU later, hence the rebuilt copy.
- UTM's Apple Virtualization backend doesn't go through this, and the copy has no vmnet entitlement: use Emulated VLAN.
