// Stable, entitled host process for a USB/IP client in the hosted macOS.
//
// AppleUSBUserHCI only opens for a process holding the restricted entitlement
// com.apple.developer.usb.host-controller-interface, and AMFI only honours
// that entitlement for platform code (a cdhash in the static trust cache).
// Adding a cdhash means a guest restart, so this tiny binary is what goes in
// the trust cache; the client itself (sing-usbip built with
// -buildmode=c-shared) is loaded with dlopen and can be rebuilt freely.
//
//   usbci-host LIBRARY [ARGS...]   runs LIBRARY's SingUsbipMain(ARGS)
#include <dlfcn.h>
#include <stdio.h>

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s LIBRARY [ARGS...]\n", argv[0]);
		return 2;
	}
	void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		fprintf(stderr, "dlopen %s: %s\n", argv[1], dlerror());
		return 1;
	}
	int (*entry)(int, char **) = (int (*)(int, char **))dlsym(lib, "SingUsbipMain");
	if (!entry) {
		fprintf(stderr, "%s: no SingUsbipMain: %s\n", argv[1], dlerror());
		return 1;
	}
	return entry(argc - 1, argv + 1);
}
