// GLSL 450 to SPIR-V 1.0 compilation with glslang, shared by the Vulkan GPU plugins.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::graphics::vulkan {

bool CompileGlslToSpirv(VkShaderStageFlagBits stage, std::string_view source,
                        std::vector<uint32_t>& spirv_out, std::string& error_out);

}  // namespace rex::graphics::vulkan
