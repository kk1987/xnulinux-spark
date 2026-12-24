#!/bin/sh
# Build "xnulinux Toolbox.app" on the macOS guest and install it in /Applications (asks for sudo there).
# Run from anywhere: sh build.sh
# SIGN_ID: a codesign identity, such as "Apple Development". Without one the signature is ad-hoc, and macOS wants the
# app's permissions (for Cmd-Delete on shared files) granted again after every rebuild.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
app="$out/xnulinux Toolbox.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$out/AppIcon.iconset"
cp "$src/Info.plist" "$app/Contents/"
cp -R "$src/zh-Hans.lproj" "$app/Contents/Resources/"
mkdir -p "$app/Contents/Resources/en.lproj"
clang -O2 -Wall -Wextra -fobjc-arc -framework AppKit -framework Carbon "$src/main.m" "$src/trash.m" -o "$app/Contents/MacOS/xnulinux Toolbox"
clang -O2 -fobjc-arc -framework AppKit "$src/make-icon.m" -o "$out/make-icon"
"$out/make-icon" "$out/icon.png"
for s in 16 32 128 256 512; do
	sips -z $s $s "$out/icon.png" --out "$out/AppIcon.iconset/icon_${s}x${s}.png" >/dev/null
	sips -z $((s * 2)) $((s * 2)) "$out/icon.png" --out "$out/AppIcon.iconset/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$out/AppIcon.iconset" -o "$app/Contents/Resources/AppIcon.icns"
codesign -s "${SIGN_ID:--}" --force "$app"
sudo rm -rf "/Applications/xnulinux Toolbox.app" "/Applications/Linux Host.app" # its name until 2026-12-23
sudo ditto "$app" "/Applications/xnulinux Toolbox.app"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "/Applications/xnulinux Toolbox.app"
rm -rf "$out"
echo "installed /Applications/xnulinux Toolbox.app"
