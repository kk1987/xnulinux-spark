# Patches to sing-usbip

Against [SagerNet/sing-usbip](https://github.com/SagerNet/sing-usbip) `9b98aa2` ("Fix canceled USB transfers reported as stalls on Windows"). GPL-3.0-or-later, like sing-usbip.

| Patch | What |
|---|---|
| 0001 | `USBCI_TRACE=1` traces endpoint commands, doorbells and completions. |
| 0002 | Exports `SingUsbipMain` for a `-buildmode=c-shared` build, which `guest/usb/usbci-host.c` loads with `dlopen`. |
| 0003 | When the session ends, the device is unplugged from the root port before the controller closes. Its commit message blames a guest panic on the old behaviour. That's wrong: the panic was an xnulinux bug, fixed upstream since (SIMD registers not saved across deferred kernel page faults). The change just makes unplugging cleaner. |
| 0004 | A runtime device filter for the server: devices can be passed through and taken back without restarting it, which would drop every other import. Linux only. |
| 0005 | `run --policy FILE`: which devices are passed through, per device (`always`, `never`) or by a default (`on`, `off`, or `auto`: only while a viewer reports macOS in front when the device is plugged in). Hubs never are, devices on internal ports only when `allow`ed. A control socket (Unix and optionally TCP) takes `list`, `attach`, `detach`, `rule`, `allow`, `default` and `viewer`, one command per line with a JSON status line back; `sing-usbip ctl` sends one from the shell. |
| 0006 | USB disks behind UAS bridges: UAS needs bulk streams, which USB/IP can't carry, so the macOS client hides UAS alternate settings and macOS uses Bulk-Only instead. |
| 0007 | A port reset from macOS reaches the device (Linux `usbip-host` turns it into `usb_reset_device`). A SATA bridge last driven over UAS ignores Bulk-Only commands until it is reset. |

The fixes the old 0001 carried (waiting for the in-flight transfer on an endpoint command, the USB/IP `interval`) are in upstream `main` now.

`docs/setup.md` ("USB passthrough") shows how the pieces connect.
