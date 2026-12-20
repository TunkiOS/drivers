#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
export BUILD_DIR="$PWD/build/smoke"
mkdir -p "$BUILD_DIR"
if [[ -f build/sample.zip ]]; then cp build/sample.zip "$BUILD_DIR/"; fi
./build.sh --smoke
log="$BUILD_DIR/results.log"
"$BUILD_DIR/Temple.app/Contents/MacOS/Temple" --smoke >"$log" 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
for ((i = 0; i < 150; i++)); do
    if grep -q 'drawable acquired' "$log" && grep -q 'completed Reflections Command Buffer' "$log" &&
        grep -q 'completed Drawable Command Buffer' "$log"; then
        head -10 "$log"
        exit 0
    fi
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
done
tail -15 "$log"
exit 1
