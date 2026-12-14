#include <rex/graphics/pixel_shader_overrides.h>

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace rex::graphics {
namespace {

std::mutex g_mutex;
std::unordered_map<uint64_t, std::shared_ptr<const PixelShaderOverride>> g_overrides;
std::atomic<uint64_t> g_generation{1};
std::atomic<bool> g_any{false};

// Mirrors SpirvShaderTranslator's XeSystemConstants offsets and its texture and colour output code.
constexpr const char kPrelude[] = R"(#version 450
layout(set = 1, binding = 0, std140) uniform XeSystemConstants {
  layout(offset = 0) uint xe_flags;
  layout(offset = 176) uvec4 xe_texture_swizzled_signs[2];
  layout(offset = 288) vec4 xe_color_exp_bias;
};
// Float constants the original shader reads, packed in ascending register order.
layout(set = 1, binding = 2, std140) uniform XeFloatConstants { vec4 xe_float_constants[256]; };
layout(set = 1, binding = 4, std140) uniform XeFetchConstants { uvec4 xe_fetch_constants[48]; };

uint xe_fetch_dword(uint fetch_constant, uint dword) {
  uint d = fetch_constant * 6u + dword;
  return xe_fetch_constants[d >> 2u][d & 3u];
}

float xe_gamma_to_linear_8(float c) {
  c = clamp(c, 0.0, 1.0);
  bool hi = c >= 0.376470596;
  float s = hi ? (c >= 0.752941191 ? 0.0078125 : 0.00390625)
               : (c >= 0.250980407 ? 0.001953125 : 0.0009765625);
  float o = hi ? (c >= 0.752941191 ? -1024.0 : -256.0) : (c >= 0.250980407 ? -64.0 : 0.0);
  float t = c * 261120.0 * s + o;
  return (t + trunc(t * s)) * 0.000977517106;
}

// The result of a guest texture fetch from the unsigned (u) and signed (s) views of one texture:
// per-component signedness and the fetch constant's exponent bias, as the translator applies them.
vec4 xe_texture_result(uint fetch_constant, vec4 u, vec4 s) {
  uint signs = (xe_texture_swizzled_signs[fetch_constant >> 4u][(fetch_constant >> 2u) & 3u] >>
                ((fetch_constant & 3u) * 8u)) & 0xFFu;
  vec4 r;
  for (int i = 0; i < 4; ++i) {
    uint sign = (signs >> (2u * uint(i))) & 3u;
    r[i] = sign == 1u ? s[i]
         : sign == 2u ? u[i] * 2.0 - 1.0
         : sign == 3u ? xe_gamma_to_linear_8(u[i]) : u[i];
  }
  int exp_adjust = bitfieldExtract(int(xe_fetch_dword(fetch_constant, 4u)), 13, 6);
  return r * ldexp(1.0, exp_adjust);
}

// Final colour for render target 0: the guest's colour exponent bias, then the piecewise-linear
// gamma encoding when the target is a gamma format.
vec4 xe_color_output0(vec4 c) {
  c *= xe_color_exp_bias.x;
  if ((xe_flags & (1u << 19u)) != 0u) {
    vec3 v = clamp(c.rgb, 0.0, 1.0);
    bvec3 m = greaterThanEqual(v, vec3(0.12512219));
    bvec3 b = greaterThanEqual(v, vec3(0.500488758));
    bvec3 a = greaterThanEqual(v, vec3(0.0625610948));
    vec3 scale = mix(mix(vec3(1023.0), vec3(511.5), a), mix(vec3(255.75), vec3(127.875), b), m);
    vec3 offset = mix(mix(vec3(0.0), vec3(0.125490203), a),
                      mix(vec3(0.250980407), vec3(0.501960814), b), m);
    c.rgb = trunc(v * scale) * 0.00392156886 + offset;
  }
  return c;
}
)";

}  // namespace

void SetPixelShaderOverride(PixelShaderOverride override_desc) {
  auto entry = std::make_shared<const PixelShaderOverride>(std::move(override_desc));
  std::lock_guard lock(g_mutex);
  g_overrides[entry->ucode_hash] = std::move(entry);
  g_any.store(true);
  g_generation.fetch_add(1);
}

void RemovePixelShaderOverride(uint64_t ucode_hash) {
  std::lock_guard lock(g_mutex);
  if (!g_overrides.erase(ucode_hash)) return;
  g_any.store(!g_overrides.empty());
  g_generation.fetch_add(1);
}

uint64_t PixelShaderOverrideGeneration() { return g_generation.load(); }

bool AnyPixelShaderOverrides() { return g_any.load(std::memory_order_relaxed); }

std::vector<std::shared_ptr<const PixelShaderOverride>> GetPixelShaderOverrides() {
  std::lock_guard lock(g_mutex);
  std::vector<std::shared_ptr<const PixelShaderOverride>> out;
  out.reserve(g_overrides.size());
  for (const auto& [hash, entry] : g_overrides) out.push_back(entry);
  return out;
}

std::string_view PixelShaderOverrideGlslPrelude() { return kPrelude; }

}  // namespace rex::graphics
