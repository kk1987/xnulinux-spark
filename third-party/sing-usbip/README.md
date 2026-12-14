# Patches to sing-usbip

Against [SagerNet/sing-usbip](https://github.com/SagerNet/sing-usbip) `28bd426` ("Support loading drivers from the executable directory"). GPL-3.0-or-later, like sing-usbip.

| Patch | What |
|---|---|
| 0001 | Fixes the macOS client against the Linux `usbip-host` server. On an endpoint command it first lets the in-flight transfer finish (up to 200 ms) instead of cancelling it, and it fills the USB/IP `interval` from the endpoint's `bInterval`, which `usbip-host` needs for interrupt and isochronous URBs. Both halves are in upstream `main` now: the in-flight wait as SagerNet/sing-usbip#7 (merged 2026-12-13, `a33fc94`), the interval in upstream's own version (`acdb278`). On a base that has them you don't need 0001. |
| 0002 | `USBCI_TRACE=1` traces endpoint commands, doorbells and completions. |
| 0003 | Exports `SingUsbipMain` for a `-buildmode=c-shared` build, which `guest/usb/usbci-host.c` loads with `dlopen`. |
| 0004 | When the session ends, the device is unplugged from the root port before the controller closes. Its commit message blames a guest panic on the old behaviour. That's wrong: the panic was an xnulinux bug, fixed upstream since (SIMD registers not saved across deferred kernel page faults). The change just makes unplugging cleaner. |

`docs/setup.md` ("USB passthrough") shows how the pieces connect.
