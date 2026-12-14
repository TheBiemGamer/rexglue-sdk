// Lets game code replace the host code of a specific guest pixel shader, identified by the XXH3
// hash of its microcode (Shader::ucode_data_hash(), as in dump_shaders file names), and bind extra
// textures to the replacement. Used for per-game graphics improvements such as colour grading or
// new lighting. Only the Vulkan backend implements it; D3D12 logs once and draws the original.
//
// The replacement runs with the original shader's interface: the same interpolators, constants and
// guest textures. Write it against the original translation (dump_shaders writes it as
// shader_<hash>_<modification>.vk.bin.frag). Descriptor set 3 then holds, in binding order:
//   - the original shader's textures (bindings 0 .. T-1),
//   - the override's extra textures (bindings T .. T+E-1, texture2D or texture3D, RGBA8 UNORM),
//   - the original shader's samplers (bindings T+E .. T+E+S-1),
//   - one linear clamp-to-edge sampler for the extra textures (binding T+E+S).
// GLSL replacements get PixelShaderOverrideGlslPrelude() prepended: it declares the system, float
// and fetch constants (sets 1) and helpers for the translator's texture signs and colour output.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace rex::graphics {

struct PixelShaderOverrideTexture {
  uint32_t width = 0;
  uint32_t height = 0;
  // More than 1 makes a 3D texture.
  uint32_t depth = 1;
  // width * height * depth texels, 4 bytes each, rows tightly packed.
  std::vector<uint8_t> rgba8;
};

struct PixelShaderOverride {
  uint64_t ucode_hash = 0;
  // When not 0, the override only applies to draws that come after a draw with this pixel shader
  // in the same frame (for shaders the game also uses elsewhere).
  uint64_t after_ucode_hash = 0;
  // Vulkan code: SPIR-V words, or GLSL 450 source when spirv is empty. Must stay the same for a
  // hash once a draw used it; only the textures may change later.
  std::vector<uint32_t> spirv;
  std::string glsl;
  std::vector<PixelShaderOverrideTexture> textures;
};

// Adds the override, or replaces the one registered for the same hash.
void SetPixelShaderOverride(PixelShaderOverride override_desc);
void RemovePixelShaderOverride(uint64_t ucode_hash);

// Backend side. The generation changes whenever the set of overrides changes.
uint64_t PixelShaderOverrideGeneration();
bool AnyPixelShaderOverrides();
std::vector<std::shared_ptr<const PixelShaderOverride>> GetPixelShaderOverrides();
std::string_view PixelShaderOverrideGlslPrelude();

}  // namespace rex::graphics
