# MSM8917 Metal provider

## The GPU

The MSM8917 has an Adreno 308. Linux's [a3xx catalog](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/adreno/a3xx_catalog.c) reports it through the msm uapi as chip ID 0x03000620 and GPU ID 308, with 128 KiB of GMEM and the a300 microcode. Mesa 26.1.6 has no entry named a308, but freedreno lists chip ID 0x03000620 as FD306A in src/freedreno/common/freedreno_devices.py. It reaches that entry by chip ID because its table entry carries no GPU ID. [Screen.c](Screen.c) opens render nodes only, requires the msm driver and that chip ID, and builds the screen with freedreno's own constructor. The device reports vendor 0x5143 and device 308.

## Which Mesa to build

TunkiOS pins PureDarwin at 2be95d0e314b83eced79e814d3359c0422aeae8a. At that revision [arm64.nix](https://github.com/PureDarwin/PureDarwin/blob/2be95d0e314b83eced79e814d3359c0422aeae8a/nix/arm64.nix#L392-L393) builds the msm Mesa with freedreno, and [the image](https://github.com/PureDarwin/PureDarwin/blob/2be95d0e314b83eced79e814d3359c0422aeae8a/nix/arm64.nix#L732-L739) copies its libraries into **/usr/lib/pd-msm-mesa**. The [Mesa derivation](https://github.com/PureDarwin/PureDarwin/blob/2be95d0e314b83eced79e814d3359c0422aeae8a/nix/pkgs/mesa/mesa.nix) is the same Mesa 26.1.6 the Intel provider uses. CMake looks for the runtime there, but builds from the matching source tree for the reasons given in the [Intel guide](../Intel/README.md).

## What the kernel still needs

The provider finds no device on the J2 Pro yet. Until it does, initialization fails and the PAL tries the Darwin executor. At the pinned revision:

- PDDRMmsm matches `qcom,adreno` and drives the Adreno 306 (MSM8916) and the Adreno 690 only. Its chip table in pd_msm_drv.c needs an Adreno 308 entry, reporting GPU ID 308 and chip ID 0x03000620 as Linux does, with the a3xx functions and a `qcom,adreno-308.0` compatible.
- PDDRMmsm registers clock and power providers for `qcom,gcc-msm8916` only. The MSM8917's global clock controller needs its own, covering the GPU's and its IOMMU's clocks and the oxili power domain.
- The J2 Pro device tree in [PureDarwin/PureDarwin#266](https://github.com/PureDarwin/PureDarwin/pull/266) has no GPU, GPU IOMMU or clock controller node.

These changes belong in the base tree. For TunkiOS, carry them as patches in patches/base.

## Building

Follow the Intel build, but configure BUILD_MSM8917_METAL for an arm64 target. One build directory produces one libTKPMetalNative, so configure Intel and MSM8917 separately.

```sh
cmake -S . -B .build/msm8917 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$DARWIN_TOOLCHAIN" -DMESA_CROSS_FILE="$MESA_CROSS_FILE" \
  -DMESA_SOURCE_DIR="$MESA_SOURCE_DIR" -DBUILD_MSM8917_METAL=ON
cmake --build .build/msm8917
DESTDIR="$PWD/.build/image" cmake --install .build/msm8917 --prefix /usr
```

The Darwin cross build has not been tried.

## Host checks

Mesa's freedreno no-op DRM shim knows the Adreno 306 but not the 308. With GALLIUM_TEST_SHIM, CMake writes a copy of the shim into the build directory with an Adreno 308 entry that reports Linux's values. The tests then compile and submit both Temple pipelines as an Adreno 308. They also check that the provider turns away the shim's Adreno 306. Use the host packages from the Intel guide.

```sh
export PATH="/usr/lib/llvm-19/bin:$PATH" CC=clang CXX=clang++
cmake -S . -B .build/test -G Ninja -DBUILD_MSM8917_METAL=ON \
  -DMESA_SOURCE_DIR="$MESA_SOURCE_DIR" -DTEMPLE_METALLIB="$TEMPLE_METALLIB" \
  -DTEXTURES_METALLIB="$TEXTURES_METALLIB" -DGALLIUM_TEST_SOFTPIPE=ON -DGALLIUM_TEST_SHIM=ON
cmake --build .build/test
ctest --test-dir .build/test -V
```

The following passed on arm64 Linux in a Debian trixie container with Clang and LLVM 19.

- Freedreno selected the copied shim's Adreno 308 as FD306A. Both Temple pipelines compiled through ir3 and were submitted. The shim cannot execute GPU work or establish pixel correctness.
- With the shim reporting an Adreno 306, the provider found no device.
- The softpipe provider passed the contract test. It rendered BGRA (0, 0, 188, 255) and (39, 0, 253, 250) both through shader buffers and when forced onto the constant buffer path that a3xx uses.
- Every pixel of the texture cases in [textures.metal](../Gallium/textures.metal) matched on softpipe on both paths. Through the shim, ir3 compiled each of them for the Adreno 308 except the gather, which the a3xx cannot do.

## Physical validation

After the kernel work, boot the J2 Pro and confirm that a render node reports the msm driver and chip ID 0x03000620. Then run `check-native /path/to/default.metallib` on the phone. It loads the provider directly, checks for vendor 0x5143 and device 308 and verifies both rendered colors. GALLIUM_TEST_HARDWARE registers the same check in CTest. Finally, run Temple with the replacement framework and check that frames are visible.

## Scope

The provider is the one the Intel path uses, with the same limits. See the [Intel scope](../Intel/README.md#scope). One difference applies here. The a3xx generation has no shader storage buffers, so where a stage reports none, the translator reads Metal buffers as constant buffers. That also covers a4xx and a5xx vertex shaders. Buffer index n is bound to constant buffer n + 1, so indices stop at 14. Offsets must be multiples of 64 bytes. On the Adreno 308 at most 64 KiB of each buffer is bound, and a shader that reads past that reads undefined data. Freedreno reports no texture gather before a4xx, so a function that gathers fails to compile on the Adreno 308.

Two Gallium details matter on freedreno. The provider holds a reference on Mesa's GLSL type table, which freedreno's a3xx context needs for its internal shaders and does not take itself. Screen.c calls freedreno's screen constructor directly, because the DRM entry point caches screens under the caller's descriptor, which the provider closes.
