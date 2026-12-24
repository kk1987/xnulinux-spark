#!/bin/sh
# In the hosted macOS, as the user: a copy of UTM.app whose qemu runs on the Linux host's KVM. The original stays as it is.
# UTM starts qemu in QEMULauncher, which dlopens it; dyld interposes only for libraries there at launch, so the copy gets a
# QEMULauncher of the same source, linked with libhvkvm.dylib. Signed with your developer certificate and UTM's own entitlements
# for builds without a provisioning profile. Another bundle id: its VMs are in a container of its own.
set -e
cd "$(dirname "$0")"
SRC=${SRC:-/Applications/UTM.app}
APP=${APP:-/Applications/UTM KVM.app}
LIB=${LIB:-$HOME/.local/lib/hvkvm/libhvkvm.dylib}
SIGN_ID=${SIGN_ID:-Apple Development}	# a codesign identity in an unlocked keychain
TEAM=${TEAM:?the team ID of that certificate, 10 characters}
ID=com.utmapp.UTM.kvm
GROUP=$TEAM.com.utmapp.UTM	# at most 28 characters: the render server puts it in a shared memory name
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
V=$(defaults read "$SRC/Contents/Info" CFBundleShortVersionString)
raw=https://raw.githubusercontent.com/utmapp/UTM/v$V
for f in QEMULauncher/main.c QEMULauncher/Bootstrap.c QEMULauncher/Bootstrap.h Platform/macOS/macOS-unsigned.entitlements \
    QEMUHelper/QEMUHelper-unsigned.entitlements QEMULauncher/QEMULauncher-unsigned.entitlements \
    QEMURenderServer/QEMURenderServer-unsigned.entitlements utmctl/utmctl-unsigned.entitlements; do
	curl -sfL -m 30 -o "$T/$(basename $f)" "$raw/$f"
done
rm -rf "$T/app"; cp -Rc "$SRC" "$T/app"
C=$T/app/Contents
H=$C/XPCServices/QEMUHelper.xpc/Contents
pb() { /usr/libexec/PlistBuddy -c "$1" "$2"; }
pb "Set :CFBundleIdentifier $ID" "$C/Info.plist"
pb "Set :CFBundleName UTM KVM" "$C/Info.plist"
pb "Set :AppGroupIdentifier $GROUP" "$C/Info.plist"
for e in macOS QEMUHelper; do pb "Set :com.apple.security.application-groups:0 $GROUP" "$T/$e-unsigned.entitlements"; done
sed -i '' "s/\$(PRODUCT_BUNDLE_PREFIX:default=com.utmapp).UTM/$ID/g" "$T/utmctl-unsigned.entitlements"
find "$C" -name embedded.provisionprofile -delete
cp "$LIB" "$C/Frameworks/libhvkvm.dylib"
clang -O2 -arch arm64 -mmacosx-version-min=12.0 -o "$H/MacOS/QEMULauncher.app/Contents/MacOS/QEMULauncher" "$T/main.c" "$T/Bootstrap.c" \
    -Wl,-needed_library,"$C/Frameworks/libhvkvm.dylib" -Wl,-rpath,@executable_path/../../../../../../../Frameworks
sign() { codesign -s "$SIGN_ID" --timestamp=none --force "$@" 2>&1 | grep -v "replacing existing" || true; }
sign "$C"/Frameworks/*.framework "$C/Frameworks/libhvkvm.dylib"
sign --options runtime --entitlements "$T/QEMULauncher-unsigned.entitlements" "$H/MacOS/QEMULauncher.app"
sign --options runtime --entitlements "$T/QEMURenderServer-unsigned.entitlements" "$H/MacOS/QEMURenderServer.app"
sign --options runtime --entitlements "$T/QEMUHelper-unsigned.entitlements" "$C/XPCServices/QEMUHelper.xpc"
sign --options runtime --entitlements "$T/utmctl-unsigned.entitlements" "$C/MacOS/utmctl"
sign --options runtime --entitlements "$T/macOS-unsigned.entitlements" "$T/app"
codesign --verify --deep --strict "$T/app"
rm -rf "$APP"; mv "$T/app" "$APP"
echo "$APP"
