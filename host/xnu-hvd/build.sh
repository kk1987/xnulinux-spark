#!/bin/sh
# In the hosted macOS, as the user: libhvkvm.dylib and hvtest, into OUT.
# SIGN_ID: a codesign identity, such as "Apple Development". Without one the signature is ad-hoc, which is enough for
# Homebrew's qemu.
set -e
cd "$(dirname "$0")"
OUT=${OUT:-$HOME/.local/lib/hvkvm}
mkdir -p "$OUT"
clang -O2 -Wall -Wextra -dynamiclib -install_name @rpath/libhvkvm.dylib -framework Hypervisor -framework IOKit -framework CoreFoundation -o "$OUT/libhvkvm.dylib" hvkvm.c
clang -O2 -Wall -Wextra -framework Hypervisor -o "$OUT/hvtest" hvtest.c
for f in libhvkvm.dylib hvtest; do codesign -s "${SIGN_ID:--}" --timestamp=none --force "$OUT/$f"; done
