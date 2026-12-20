#!/bin/bash
# Use the C++ toolchain and search paths from PureDarwin's metal-pd.nix.
set -euo pipefail
cd "$(dirname "$0")"
: "${TKP_ROOT:?Set TKP_ROOT to tunki-platform}"
: "${INDIUM_ROOT:?Set INDIUM_ROOT to the pinned Indium source}"
mkdir -p build
"${CXX:-clang++}" -std=c++20 -I"$TKP_ROOT/include" -I"$INDIUM_ROOT/include" \
    -c Provider.cpp -o build/Provider.o
if [[ ${1:-} == --compile-only ]]; then exit 0; fi
: "${PD_METAL_ARCHIVE:?Set PD_METAL_ARCHIVE to PureDarwin libmetal-pd.a}"
"${CXX:-clang++}" -dynamiclib build/Provider.o "$PD_METAL_ARCHIVE" "$@" \
    -lEGL -lGL -lspirv-cross-c-shared -lglfw -lLLVM-21 -lvulkan -framework IOKit \
    -lCoreFoundation -lc++ -lc++abi -lSystem \
    -Wl,-install_name,/usr/lib/libTKPMetalAirJITD.dylib -o build/libTKPMetalAirJITD.dylib
