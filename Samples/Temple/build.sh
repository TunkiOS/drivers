#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
out=${BUILD_DIR:-"$PWD/build"}
app="$out/Temple.app/Contents"
mkdir -p "$app"/{Resources,MacOS} "$out/source"
zip="$out/sample.zip"
if [[ ! -f "$zip" ]]; then
    curl -fLsS https://docs-assets.developer.apple.com/published/7eb52e0c29cd/MigratingOpenGLCodeToMetal.zip -o "$zip"
fi
echo "a937e9e5479a41b2d463d6e6cded939de24ee724de3fb213cb231c125c0c304d  $zip" | shasum -a 256 -c -
unzip -qo "$zip" -d "$out/source"
src="$out/source"
cp -R "$src/Common/Meshes" "$src/LICENSE.txt" "$app/Resources/"
cp Info.plist "$app/"
xcrun -sdk macosx metal -I"$src/Common" -c "$src/Metal/AAPLShaders.metal" -o "$out/Temple.air"
xcrun -sdk macosx metallib "$out/Temple.air" -o "$app/Resources/default.metallib"
renderer="$src/Metal/AAPLMetalRenderer.m"
if [[ ${1:-} == --smoke ]]; then
    # Instrument a build copy only. Require an actual drawable, not an empty submission.
    sed -e '/\[commandBuffer presentDrawable:view.currentDrawable\];/a\
        if (view.currentDrawable) fputs("drawable acquired\\n", stderr);
' -e '/\[commandBuffer commit\];/a\
    [commandBuffer waitUntilCompleted];\
    if (commandBuffer.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@", commandBuffer.error); exit(1); }\
    NSLog(@"completed %@", commandBuffer.label);
' "$renderer" > "$out/Smoke.m"
    renderer="$out/Smoke.m"
fi
xcrun -sdk macosx clang++ -arch arm64 -arch x86_64 -fmodules -fobjc-arc -I"$src/Common" -I"$src/Metal" \
    main.m "$renderer" "$src/Common/AAPLMathUtilities.m" \
    "$src/Common/AAPLMeshData.mm" -framework AppKit -framework Metal -framework MetalKit \
    -o "$app/MacOS/Temple"
codesign -s - --force "$out/Temple.app"
