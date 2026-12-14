// App pixel shader overrides (pixel_shader_overrides.h) in the Vulkan command processor: choosing
// the override per draw, and the extra textures it binds.

#include <algorithm>
#include <cstring>

#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::vulkan {

VulkanCommandProcessor::PixelOverrideState* VulkanCommandProcessor::SelectPixelShaderOverride(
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
    for (auto& [hash, state] : pixel_overrides_) ReleasePixelOverrideResources(state.textures);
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
  if (!selected || selected->upload_failed) return nullptr;
  const uint64_t trigger = selected->source->after_ucode_hash;
  if (trigger && std::find(pixel_override_triggers_seen_.begin(),
                           pixel_override_triggers_seen_.end(),
                           trigger) == pixel_override_triggers_seen_.end()) {
    return nullptr;
  }
  if (!selected->uploaded && !UploadPixelOverrideTextures(*selected)) {
    selected->upload_failed = true;
    REXGPU_ERROR("Pixel shader override {:016X}: texture upload failed, drawing the original",
                 pixel_hash);
    return nullptr;
  }
  return selected;
}

bool VulkanCommandProcessor::UploadPixelOverrideTextures(PixelOverrideState& state) {
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  if (pixel_override_sampler_ == VK_NULL_HANDLE) {
    VkSamplerCreateInfo sampler_info = {};
    sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.maxLod = 0.0f;
    if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &pixel_override_sampler_) !=
        VK_SUCCESS) {
      return false;
    }
  }

  ReleasePixelOverrideResources(state.textures);
  const VkImageSubresourceRange range = ui::vulkan::util::InitializeSubresourceRange();
  for (const PixelShaderOverrideTexture& texture : state.source->textures) {
    const VkDeviceSize size = VkDeviceSize(texture.width) * texture.height * texture.depth * 4;
    if (!size || texture.rgba8.size() != size) return false;
    PixelOverrideResource& res = state.textures.emplace_back();
    const bool is_3d = texture.depth > 1;

    VkImageCreateInfo image_info = {};
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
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
            vulkan_device, image_info, ui::vulkan::util::MemoryPurpose::kDeviceLocal, res.image,
            res.memory)) {
      return false;
    }
    VkImageViewCreateInfo view_info = {};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = res.image;
    view_info.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_info.subresourceRange = range;
    if (dfn.vkCreateImageView(device, &view_info, nullptr, &res.view) != VK_SUCCESS) return false;

    uint32_t memory_type;
    VkDeviceSize memory_size;
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            ui::vulkan::util::MemoryPurpose::kUpload, res.buffer, res.buffer_memory, &memory_type,
            &memory_size)) {
      return false;
    }
    void* mapping;
    if (dfn.vkMapMemory(device, res.buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) {
      return false;
    }
    std::memcpy(mapping, texture.rgba8.data(), size_t(size));
    ui::vulkan::util::FlushMappedMemoryRange(vulkan_device, res.buffer_memory, memory_type, 0,
                                             memory_size);
    dfn.vkUnmapMemory(device, res.buffer_memory);

    EndRenderPass();
    PushImageMemoryBarrier(res.image, range, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    SubmitBarriers(true);
    VkBufferImageCopy region = {};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = image_info.extent;
    deferred_command_buffer_.CmdVkCopyBufferToImage(
        res.buffer, res.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    PushImageMemoryBarrier(res.image, range, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  state.uploaded = true;
  return true;
}

void VulkanCommandProcessor::ReleasePixelOverrideResources(
    std::vector<PixelOverrideResource>& resources) {
  // The GPU may still read them in submissions up to the current one.
  for (const PixelOverrideResource& res : resources) {
    pixel_override_destroy_queue_.emplace_back(GetCurrentSubmission(), res);
  }
  resources.clear();
}

void VulkanCommandProcessor::DestroyPixelOverrideResources(bool all) {
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (all) {
    for (auto& [hash, state] : pixel_overrides_) ReleasePixelOverrideResources(state.textures);
    pixel_overrides_.clear();
    pixel_override_generation_ = 0;
  }
  const uint64_t completed = GetCompletedSubmission();
  auto keep = std::remove_if(
      pixel_override_destroy_queue_.begin(), pixel_override_destroy_queue_.end(),
      [&](std::pair<uint64_t, PixelOverrideResource>& entry) {
        if (!all && entry.first > completed) return false;
        PixelOverrideResource& res = entry.second;
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, res.view);
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, res.image);
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, res.memory);
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, res.buffer);
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, res.buffer_memory);
        return true;
      });
  pixel_override_destroy_queue_.erase(keep, pixel_override_destroy_queue_.end());
  if (all) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, pixel_override_sampler_);
  }
}

}  // namespace rex::graphics::vulkan
