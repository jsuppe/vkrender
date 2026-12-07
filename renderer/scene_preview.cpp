#include "scene_preview.h"
#include "log.h"
#include <cstring>
namespace vkr {
void ScenePreview::freeFrame(VkContext& vk, Readback& f) {
    if (f.data) vkUnmapMemory(vk.device, f.memory);
    if (f.buffer) vkDestroyBuffer(vk.device, f.buffer, nullptr);
    if (f.memory) vkFreeMemory(vk.device, f.memory, nullptr);
    f = {};
}

void ScenePreview::record(VkContext& vk, unsigned slot, VkCommandBuffer cmd, VkImage image,
                          VkExtent2D extent, VkImageLayout layout) {
    if (!requested_ || !extent.width || !extent.height) return;
    auto& f = frames_[slot % 2];
    if (f.pending) return; // retire runs first, so this is not expected
    if (f.extent.width != extent.width || f.extent.height != extent.height) freeFrame(vk, f);
    if (!f.buffer) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = (VkDeviceSize)extent.width * extent.height * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(vk.device, &bi, nullptr, &f.buffer) != VK_SUCCESS) { f = {}; return; }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(vk.device, f.buffer, &req);
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(vk.phys, &props);
        // The CPU reads every byte, so cached memory comes first: reading
        // uncached (write-combined) memory took about 33 ms per 1080p frame
        // on an RTX 5090, the same stall the old queue-idle wait showed.
        uint32_t type = UINT32_MAX;
        const VkMemoryPropertyFlags prefs[] = {
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        for (VkMemoryPropertyFlags want : prefs) {
            for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i)
                if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) type = i;
            if (type != UINT32_MAX) break;
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (type == UINT32_MAX ||
            vkAllocateMemory(vk.device, &ai, nullptr, &f.memory) != VK_SUCCESS ||
            vkBindBufferMemory(vk.device, f.buffer, f.memory, 0) != VK_SUCCESS ||
            vkMapMemory(vk.device, f.memory, 0, VK_WHOLE_SIZE, 0, &f.data) != VK_SUCCESS) {
            VKR_WARN("scene preview: no host-visible readback buffer");
            freeFrame(vk, f);
            return;
        }
        const VkMemoryPropertyFlags flags = props.memoryTypes[type].propertyFlags;
        f.coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        if (!loggedType_) {
            loggedType_ = true;
            VKR_LOG("scene preview: readback in %s%s host memory",
                    (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "cached" : "uncached",
                    f.coherent ? "" : " non-coherent");
        }
        f.extent = extent;
    }
    device_ = vk.device;
    auto imageBarrier = [&](VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.image = image;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.imageMemoryBarrierCount = 1;
        d.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &d);
    };
    imageBarrier(layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {extent.width, extent.height, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.buffer, 1, &copy);
    // Make the transfer write available to the host read after the fence.
    VkBufferMemoryBarrier2 host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = f.buffer;
    host.size = VK_WHOLE_SIZE;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.bufferMemoryBarrierCount = 1;
    d.pBufferMemoryBarriers = &host;
    vkCmdPipelineBarrier2(cmd, &d);
    imageBarrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
    f.armed = true;
    requested_ = false;
}

void ScenePreview::retire(unsigned slot) {
    auto& f = frames_[slot % 2];
    if (!f.pending) return;
    f.pending = false;
    if (!f.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = f.memory;
        range.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(device_, 1, &range);
    }
    const size_t bytes = (size_t)f.extent.width * f.extent.height * 4;
    pixels_.resize(bytes);
    std::memcpy(pixels_.data(), f.data, bytes);
    width_ = f.extent.width;
    height_ = f.extent.height;
}

bool ScenePreview::take(std::vector<uint8_t>& pixels, uint32_t& width, uint32_t& height) {
    if (pixels_.empty()) return false;
    pixels.swap(pixels_);
    pixels_.clear();
    width = width_;
    height = height_;
    return true;
}

void ScenePreview::destroy(VkContext& vk) {
    for (auto& f : frames_) freeFrame(vk, f);
    pixels_.clear();
    requested_ = false;
}
}
