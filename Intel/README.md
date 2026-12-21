# Broadwell and Alder Lake Metal provider

## Which Mesa to build

PureDarwin revision f233c8e2dcc0c082424716fa4a7d78df055fccee builds **Mesa 26.1.6**. Its [i915 image recipe](https://github.com/PureDarwin/PureDarwin/blob/f233c8e2dcc0c082424716fa4a7d78df055fccee/nix/system/gpu-images.nix#L199-L214) copies the Intel build's libgallium, EGL, GL and GLES dylibs into **/usr/lib/pd-i915-mesa**. The [Mesa derivation](https://github.com/PureDarwin/PureDarwin/blob/f233c8e2dcc0c082424716fa4a7d78df055fccee/nix/pkgs/mesa/mesa.nix) selects Iris alongside Crocus on the Intel configuration. Check the booted image with `ls -l /usr/lib/pd-i915-mesa/libgallium*` and `pd-gfxinfo`. The path is specific to that image configuration.

CMake looks for the runtime under that directory and in the target sysroot. The installed runtime lacks a public NIR and Gallium driver development interface. Use the matching Mesa source and generated headers to avoid depending on private dynamic symbols. CMake creates a private Meson source overlay in its build directory, using the shared provider in [Gallium](../Gallium) and the i915 probe in [Screen.c](Screen.c). Mesa supplies the Iris winsys, ELK for Gen8, BRW for newer Intel GPUs, ISL, NIR and Gallium. The native target disables the GL, EGL and Vulkan frontends. The shipped provider contains no software fallback. Initialization failure lets the PAL try the Darwin executor.

## Building

Set TKP_ROOT to the Platform checkout containing TKPMetal.h. Use a clean build directory for each architecture. For PureDarwin, run in the Mesa derivation's toolchain environment after its patch phase. Set MESA_SOURCE_DIR to its patched source directory and pass the generated Meson cross file as MESA_CROSS_FILE. Supply the corresponding CMake toolchain file, native mesa-clc, target LLVM development files and libdrm headers. Use an x86_64 target for the MacBook.

```sh
cmake -S . -B .build/iris -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$DARWIN_TOOLCHAIN" -DMESA_CROSS_FILE="$MESA_CROSS_FILE" \
  -DMESA_SOURCE_DIR="$MESA_SOURCE_DIR" -DBUILD_INTEL_METAL=ON -DBUILD_I915_PROBE=ON
cmake --build .build/iris
DESTDIR="$PWD/.build/image" cmake --install .build/iris --prefix /usr
```

Stage libTKPMetalNative.dylib under /usr/lib in the test image. Check the staged dependencies with otool before boot. The source overlay uses Mesa's build configuration. Additional Meson arguments can be supplied as a semicolon-separated MESA_EXTRA_OPTIONS value. The Darwin cross build still needs validation.

## Host checks

Use Clang and LLVM 19 on Debian trixie, Meson 1.4 or newer, Ninja and CMake. The [workflow](../.github/workflows/gallium.yml) lists packages and the archive digest. Compile the sample on macOS with Samples/Temple/build.sh and supply its Contents/Resources/default.metallib. Compile the texture cases on macOS too, and supply the result as TEXTURES_METALLIB. For a native Linux build use the unpacked upstream 26.1.6 sources.

```sh
xcrun -sdk macosx metal -c Gallium/textures.metal -o textures.air
xcrun -sdk macosx metallib textures.air -o textures.metallib
```

```sh
export PATH="/usr/lib/llvm-19/bin:$PATH" CC=clang CXX=clang++
cmake -S . -B .build/test -G Ninja -DBUILD_INTEL_METAL=ON \
  -DMESA_SOURCE_DIR="$MESA_SOURCE_DIR" -DTEMPLE_METALLIB="$TEMPLE_METALLIB" \
  -DTEXTURES_METALLIB="$TEXTURES_METALLIB" -DGALLIUM_TEST_SOFTPIPE=ON -DGALLIUM_TEST_SHIM=ON
cmake --build .build/test
ctest --test-dir .build/test -V
```

The following passed on arm64 Linux.

- The test-only softpipe provider checked bad libraries, ranges, clear and readback, resource retention, error handling and duplicate submission. Only the native library is installed.
- Both Temple pipelines rendered through the same AIR translator on softpipe. The indexed lighting test returned BGRA (0, 0, 188, 255) and the reflection quad returned (39, 0, 253, 250).
- [textures.c](../Gallium/textures.c) drew each function in [textures.metal](../Gallium/textures.metal) over a 16×16 target on softpipe, and every pixel matched, both through shader buffers and on the constant buffer path. The functions sample through a bound sampler and through constant samplers with repeat and border addressing, at an explicit level, with a bias and with gradients. They also read texels, compare and sample a depth texture, query the size and level count, sample in the vertex stage and gather.
- Mesa's no-op DRM shim selected Iris 6100 (8086:162b) and Alder Lake-P (8086:46a6). These tests create and submit both Temple pipelines and every texture pipeline except the gather. The shim cannot execute GPU work or establish pixel correctness.
- A separate production-only build installed libTKPMetalNative.so and rejected a machine with no compatible render node.

## Physical validation

First boot the early-2015 13-inch MacBook Pro. Record its device ID and the output of pd-gfxinfo, drmprobe and i915-probe. Require the marker readback described in the [repository guide](../README.md). Run `check-native /path/to/default.metallib` on the target without the DRM shim. It loads the native provider directly, checks the vendor and device and verifies both rendered colors. GALLIUM_TEST_HARDWARE registers the same test in CTest when running on the device. Check the PAL selects kTKPMetalNative and run Temple with the replacement framework and a compatible MetalKit. Verify multiple visible frames and resizing. Repeat on Alder Lake-P separately. Both hardware runs are pending.

## Scope

This implementation targets the migration workload. It handles single-block graphics functions, float vector arithmetic and conversion, shared buffers, 2D RGBA/BGRA textures, depth32, one color target and non-instanced triangles. Both stages can sample, read and query 2D colour and depth textures of float or half lanes, through bound or constant samplers. Sampling covers implicit and explicit levels, bias, gradients, constant texel offsets, depth comparison and gather where the GPU has it. Sampler state covers Metal's filters, address modes, border colours, pixel coordinates, anisotropy and level clamps. Clamping a sample's level in the shader, mirror clamp to edge on a GPU without it, and textures written by a shader are refused. It stages shared buffers on submission and serializes work on one Gallium context per device. It does not provide general MSL compilation, compute kernels, arbitrary control flow, texture types beyond 2D, full Metal format coverage, or asynchronous command scheduling. Unsupported operations may fail after initialization. A failed command never triggers a device switch.
