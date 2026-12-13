#!/bin/sh
# Builds the 4096-tile EDRAM variants of the Vulkan resolve shaders into
# src/graphics/shaders/vulkan_spirv/*_4096_cs.h. Needs glslangValidator and spirv-opt.
set -e
root="$(cd "$(dirname "$0")/.." && pwd)"
xesl="$root/src/graphics/shaders/xesl"
out="$root/src/graphics/shaders/vulkan_spirv"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
count=0
for src in "$xesl"/resolve_fast_*.cs.xesl "$xesl"/resolve_full_*.cs.xesl; do
  name="$(basename "$src" .cs.xesl)_4096_cs"
  {
    echo '#version 460'
    echo '#extension GL_EXT_control_flow_attributes : require'
    echo '#extension GL_EXT_samplerless_texture_functions : require'
    echo '#extension GL_GOOGLE_include_directive : require'
    echo '#define SHADING_LANGUAGE_GLSL_XE 1'
    echo '#define XE_EDRAM_TILE_COUNT 4096'
    echo '#define XE_EDRAM_BASE_TILES_BITS 12'
    echo "#include \"$(basename "$src")\""
  } > "$tmp/s.comp"
  glslangValidator -V --target-env vulkan1.0 -I"$xesl" -o "$tmp/a.spv" "$tmp/s.comp" > "$tmp/log" 2>&1 || { cat "$tmp/log"; exit 1; }
  spirv-opt -O "$tmp/a.spv" -o "$tmp/b.spv"
  {
    echo '// Generated with tools/build_vulkan_edram_shaders.sh.'
    echo "const uint32_t ${name}[] = {"
    od -An -v -tx4 -w32 "$tmp/b.spv" | sed 's/ \([0-9a-f]\{8\}\)/0x\1, /g; s/^/   /; s/, $/,/'
    echo '};'
  } > "$out/$name.h"
  count=$((count + 1))
done
echo "built $count shaders"
