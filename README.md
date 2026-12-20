# Native Metal on PureDarwin

## What runs

The AppKit port of [Migrating OpenGL code to Metal](https://developer.apple.com/documentation/metal/migrating-opengl-code-to-metal) imports Metal and MetalKit. The build fetches Apple's archive 7eb52e0c29cd, checks SHA-256, and bundles its license, original meshes, textures and compiled shader library. Only the application shell changes. The renderer still uses indexed temple geometry, depth testing, a 512×512 reflection pass, a textured quad, dynamic buffers and completion callbacks.

On a Mac with Xcode and the Metal toolchain, run the following from this repository.

```sh
Samples/Temple/build.sh
open Samples/Temple/build/Temple.app
Samples/Temple/smoke.sh
```

The first build produces an arm64 and x86_64 application. The separate smoke build instruments the two submissions, requires a drawable and checks both completion statuses. This passed on Apple Silicon with stock macOS frameworks. It does not establish compatibility with the replacement frameworks.

For Linux, set TKP_ROOT to tunki-platform and put the fork's ABI 11 libmetal2vulkan.so in the loader path. Run `Samples/Temple/test-linux.sh` with the path to default.metallib as its optional argument. The test uses the POSIX PAL. It checks a 4096-byte blit, loads all four compiled functions, creates both graphics pipelines, draws the reflection quad with a red texture and identity projection, and checks its blue tint. On arm64 llvmpipe with the local fork at 942fba170c1dec6122726977d49c93374072e0e4 the center pixel was BGRA (39, 0, 253, 250). The runtime reported precision and sampling differences. This checks a small offscreen workload on software Vulkan. Full scene and pixel parity remain open.

## Darwin fallback

The PAL loads /usr/lib/libTKPMetalNative.dylib first and /usr/lib/libTKPMetalAirJITD.dylib on initialization failure. Keep unvalidated native drivers out of the search path. Once a device opens, failures stay on that provider. No Darwin path loads Metal2Vulkan.

[PureDarwin 5a6063e](https://github.com/PureDarwin/PureDarwin/tree/5a6063e44899297b280ae8909bf5971343e716db) builds an in-process airjitd executor with IndiumPD in [metal-pd.nix](https://github.com/PureDarwin/PureDarwin/blob/5a6063e44899297b280ae8909bf5971343e716db/nix/pkgs/gpu/metal-pd.nix). The adapter uses that archive. It provides a default device, buffers, metallib functions, queues, completion waits, fills, 2D texture transfers and the sample's single-target pipeline and draw operations. It has no direct daemon IPC. PureDarwin's executor can itself use Vulkan. The executor's arena initialization and exhaustion can abort the process, and its command interface lacks detailed asynchronous errors. Address these before production use.

Set INDIUM_ROOT to darlinghq/indium revision 8423a7d2f053167030d2bc4a227f96243c740667 and TKP_ROOT to the PAL checkout. `AirJITD/build.sh --compile-only` checks the adapter against those headers. For linking, set CXX and PD_METAL_ARCHIVE to the PureDarwin toolchain and libmetal-pd.a, then pass the LINK flags from metal-pd.nix to AirJITD/build.sh. Only compilation was verified here. Link, load, run the PAL checks and verify presentation on a PureDarwin installation before deploying. The replacement Swift framework and MetalKit still need integration there.

## Direct Intel path

[WhateverXe](https://github.com/NebbaGiveUp/WhateverXe-AlderLake) patches Apple's graphics stack via Lilu. Its device matching alone cannot provide a standalone Metal implementation. The independent route is technically plausible, with the largest open dependency being AIR-to-NIR translation and resource binding.

Both PCI IDs appear in the pinned [PDDRMi915 match table](https://github.com/PureDarwin/PureDarwin/blob/5a6063e44899297b280ae8909bf5971343e716db/src/Kernel/Extensions/PDDRMi915/Info.plist). Check the actual PCI ID and drmprobe output first. Test 8086:162b (Iris 6100) on the early-2015 13-inch MacBook Pro before 8086:46a6 (Alder Lake-P). The N4020 IdeaPad and GPD machines cannot establish those results.

```sh
cc -Wall -Wextra $(pkg-config --cflags libdrm) Intel/probe.c -o /tmp/intel-probe
/tmp/intel-probe /dev/dri/renderD128
```

Use the actual i915 node reported by the system. The probe restricts submission to those two IDs with coherent LLC and soft pinning. It uses GEM objects and a render-engine MI_STORE_DWORD_IMM batch, waits up to five seconds and compares the output word with a device-specific marker. No graphics API or CPU fallback participates. The probe compiled against Linux libdrm and rejected /dev/null. Neither hardware run nor PureDarwin ioctl compatibility has been verified. Successful readback proves submission only.

[PureDarwin pins Mesa 26.1.6](https://github.com/PureDarwin/PureDarwin/blob/5a6063e44899297b280ae8909bf5971343e716db/nix/pkgs/mesa/mesa.nix). Source review suggests building inside that Mesa tree with Gallium Iris. In src/gallium/drivers/iris/iris_screen.c, iris_screen_create needs a DRM fd, initialized DRI configuration and context isolation. Check softpin, batch-first, handle LUT and fence-array support. iris_program.c selects ELK for Gen8 and BRW for newer generations, so enable INTEL_USE_ELK for Broadwell. ISL handles layout, while Iris can own buffer placement, state emission and synchronization. Those interfaces are internal to Mesa. Pin the build and avoid GL and Vulkan entry points.

Next prove an Iris render-target clear and mapped readback on each device. Then lower the two vertex and two fragment functions to NIR, preserving resource indices, vertex fetch, interpolation, texture sampling, depth and sRGB conversion. Validate the same quad readback before exporting TKPMetalOpenDevice from a native provider. No native renderer is registered yet. Require backend kTKPMetalNative, both passes, a visible scene and repeated successful frames on each machine before claiming hardware support.

## CMake checks

Set TKP_ROOT and INDIUM_ROOT as above. With CMake 3.22+, a C++20 compiler and libdrm headers, use the following on Linux.

```sh
cmake -S . -B .build -DBUILD_AIRJITD=ON -DBUILD_I915_PROBE=ON -DBUILD_PAL_TESTS=ON
cmake --build .build
ctest --test-dir .build --output-on-failure
```

The tests check device selection and rejection of a non-DRM descriptor. The adapter compiles as an object until PD_METAL_ARCHIVE is supplied with a Darwin toolchain. On macOS, enable BUILD_TEMPLE to build the reference application under the build directory. To exercise a real device, run check-library with a path to default.metallib.
