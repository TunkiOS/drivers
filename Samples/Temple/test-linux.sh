#!/bin/bash
# Run on Linux with the fork's ABI 11 libmetal2vulkan.so in the loader path.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "${TKP_ROOT:?Set TKP_ROOT to tunki-platform}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for test in Tests/metal_tests.c "$here/check-library.c"; do
    cc -Iinclude "$test" Posix/tkp_{posix,midi_alsa,log}.c -ldl -lpthread -lm -o "$tmp/check"
    "$tmp/check" "${1:-$here/build/Temple.app/Contents/Resources/default.metallib}"
done
