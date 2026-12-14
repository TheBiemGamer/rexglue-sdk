// App pixel shader overrides (pixel_shader_overrides.h) in the native command processor: choosing
// the override per draw, its replacement code, and the extra textures it binds.

#include <algorithm>
#include <cstring>

#include <rex/graphics/vulkan/glsl_to_spirv.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

#include "command_processor.h"

namespace rex::graphics::native {

NativeCommandProcessor::PixelOverrideState* NativeCommandProcessor::SelectPixelShaderOverride(
    uint64_t pixel_hash) {
  const uint64_t generation = PixelShaderOverrideGeneration();
  if (generation != pixel_override_generation_) {
    pixel_override_generation_ = generation;
    std::unordered_map<uint64_t, PixelOverrideState> next;
    for (auto& entry : GetPixelShaderOverrides()) {
      PixelOverrideState& state = next[entry->ucode_hash];
      auto old = pixel_overrides_.find(entry->ucode_hash);
      if (old != pixel_overrides_.end() && old->second.source == entry) {
        state = std::move(old->second);
      } else {
        state.source = std::move(entry);
      }
    }
    for (auto& [hash, state] : pixel_overrides_) RetirePixelOverrideTextures(state.textures);
    pixel_overrides_ = std::move(next);
  }
  if (pixel_overrides_.empty()) return nullptr;

  PixelOverrideState* selected = nullptr;
  for (auto& [hash, state] : pixel_overrides_) {
    const uint64_t trigger = state.source->after_ucode_hash;
    if (trigger == pixel_hash &&
        std::find(pixel_override_triggers_seen_.begin(), pixel_override_triggers_seen_.end(),
                  trigger) == pixel_override_triggers_seen_.end()) {
      pixel_override_triggers_seen_.push_back(trigger);
    }
    if (hash == pixel_hash) selected = &state;
  }
  if (!selected || selected->failed) return nullptr;
  const uint64_t trigger = selected->source->after_ucode_hash;
  if (trigger && std::find(pixel_override_triggers_seen_.begin(),
                           pixel_override_triggers_seen_.end(),
                           trigger) == pixel_override_triggers_seen_.end()) {
    return nullptr;
  }
  if (!selected->created && !CreatePixelOverrideTextures(*selected)) {
    selected->failed = true;
    RetirePixelOverrideTextures(selected->textures);
    REXGPU_WARN("Pixel shader override {:016X}: texture creation failed, drawing the original",
                pixel_hash);
    return nullptr;
  }
  return selected;
}

bool NativeCommandProcessor::CreatePixelOverrideTextures(PixelOverrideState& state) {
  const auto& vk = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  if (pixel_override_sampler_ == VK_NULL_HANDLE) {
    VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vk.vkCreateSampler(device, &sampler_info, nullptr, &pixel_override_sampler_) !=
        VK_SUCCESS) {
      pixel_override_sampler_ = VK_NULL_HANDLE;
      return false;
    }
  }
  for (uint32_t i = 0; i < state.source->textures.size(); ++i) {
    const PixelShaderOverrideTexture& texture = state.source->textures[i];
    const size_t size = size_t(texture.width) * texture.height * texture.depth * 4;
    if (!size || texture.rgba8.size() != size) return false;
    const bool is_3d = texture.depth > 1;
    PixelOverrideTexture& res = state.textures.emplace_back();
    res.source_index = i;
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {texture.width, texture.height, texture.depth};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device_, image_info, ui::vulkan::util::MemoryPurpose::kDeviceLocal, res.image,
            res.memory)) {
      return false;
    }
    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = res.image;
    view_info.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(device, &view_info, nullptr, &res.view) != VK_SUCCESS) {
      res.view = VK_NULL_HANDLE;
      return false;
    }
  }
  state.created = true;
  return true;
}

bool NativeCommandProcessor::ApplyPixelShaderOverride(Shader::Translation& translation,
                                                      const PixelOverrideState& state) {
  auto& spirv_translation = static_cast<SpirvShader::SpirvTranslation&>(translation);
  using AppOverrideState = SpirvShader::SpirvTranslation::AppOverrideState;
  if (spirv_translation.app_override_state() != AppOverrideState::kNone) {
    return spirv_translation.app_override_state() == AppOverrideState::kApplied;
  }
  const uint64_t hash = state.source->ucode_hash;
  std::vector<uint32_t> spirv = state.source->spirv;
  if (spirv.empty()) {
    std::string source(PixelShaderOverrideGlslPrelude());
    source += state.source->glsl;
    std::string error;
    if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_FRAGMENT_BIT, source, spirv, error)) {
      REXGPU_WARN("Pixel shader override {:016X}: GLSL compile failed, drawing the original: {}",
                  hash, error);
      spirv_translation.MarkAppOverrideFailed();
      return false;
    }
  }
  std::vector<uint8_t> binary(spirv.size() * sizeof(uint32_t));
  std::memcpy(binary.data(), spirv.data(), binary.size());
  spirv_translation.SetAppOverrideBinary(std::move(binary));
  REXGPU_INFO("Pixel shader override {:016X}: replacement in use", hash);
  return true;
}

void NativeCommandProcessor::BindPixelOverrideTextures(const PixelOverrideState& state,
                                                       DrawInput& input) {
  // Set 3 order: the shader's textures, the override's textures, the shader's samplers, then one
  // sampler for the override's textures.
  for (const PixelOverrideTexture& res : state.textures) {
    input.texture_bindings.push_back(uint32_t(input.textures.size()));
    input.textures.emplace_back().fallback_view = res.view;
  }
  input.samplers.push_back(pixel_override_sampler_);
}

void NativeCommandProcessor::RecordPixelOverrideUploads() {
  const auto& vk = vulkan_device_->functions();
  for (auto& [hash, state] : pixel_overrides_) {
    for (PixelOverrideTexture& res : state.textures) {
      if (res.upload_recorded || res.view == VK_NULL_HANDLE) continue;
      const PixelShaderOverrideTexture& texture = state.source->textures[res.source_index];
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceSize offset = 0;
      uint8_t* dst =
          draw_uploads_->Request(clock_.next, texture.rgba8.size(), 16, buffer, offset);
      if (!dst) continue;
      std::memcpy(dst, texture.rgba8.data(), texture.rgba8.size());
      VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = res.image;
      barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vk.vkCmdPipelineBarrier(command_buffer_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                              &barrier);
      VkBufferImageCopy region{};
      region.bufferOffset = offset;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageExtent = {texture.width, texture.height, texture.depth};
      vk.vkCmdCopyBufferToImage(command_buffer_, buffer, res.image,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vk.vkCmdPipelineBarrier(command_buffer_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                              &barrier);
      res.upload_recorded = true;
    }
  }
}

void NativeCommandProcessor::RetirePixelOverrideTextures(
    std::vector<PixelOverrideTexture>& textures) {
  // Submissions up to the one being built may still sample them.
  for (const PixelOverrideTexture& res : textures) {
    pixel_override_retired_.emplace_back(clock_.next, res);
  }
  textures.clear();
}

void NativeCommandProcessor::DestroyPixelOverrideTextures(bool all) {
  const auto& vk = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  if (all) {
    for (auto& [hash, state] : pixel_overrides_) RetirePixelOverrideTextures(state.textures);
    pixel_overrides_.clear();
    pixel_override_generation_ = 0;
  }
  auto keep = std::remove_if(
      pixel_override_retired_.begin(), pixel_override_retired_.end(),
      [&](std::pair<uint64_t, PixelOverrideTexture>& entry) {
        if (!all && entry.first > clock_.retired) return false;
        PixelOverrideTexture& res = entry.second;
        if (res.view != VK_NULL_HANDLE) {
          view_purger_.PurgeImageViews(std::span(&res.view, 1));
          vk.vkDestroyImageView(device, res.view, nullptr);
        }
        if (res.image != VK_NULL_HANDLE) vk.vkDestroyImage(device, res.image, nullptr);
        if (res.memory != VK_NULL_HANDLE) vk.vkFreeMemory(device, res.memory, nullptr);
        return true;
      });
  pixel_override_retired_.erase(keep, pixel_override_retired_.end());
  if (all && pixel_override_sampler_ != VK_NULL_HANDLE) {
    view_purger_.PurgeSampler(pixel_override_sampler_);
    vk.vkDestroySampler(device, pixel_override_sampler_, nullptr);
    pixel_override_sampler_ = VK_NULL_HANDLE;
  }
}

}  // namespace rex::graphics::native
