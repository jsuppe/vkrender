#pragma once
#include "vk_context.h"
#include <cstdint>
#include <vector>
namespace vkr {
// Control-API scene preview without a GPU wait in the render loop. The copy is
// recorded into the frame's own command buffer; the pixels are collected after
// that frame's fence has completed, which the render loop waits for anyway
// before reusing the slot. A preview is therefore kFramesInFlight frames old.
class ScenePreview {
public:
    void request() { requested_ = true; }
    // Records the copy when a preview was requested and this slot is free.
    void record(VkContext&, unsigned slot, VkCommandBuffer, VkImage, VkExtent2D, VkImageLayout);
    void submitted(unsigned slot) { auto& f = frames_[slot % 2]; f.pending = f.armed; f.armed = false; }
    // Only after the slot's frame fence has completed.
    void retire(unsigned slot);
    // Tightly packed 4-byte pixels in the swapchain's byte order, as before.
    bool take(std::vector<uint8_t>& pixels, uint32_t& width, uint32_t& height);
    void destroy(VkContext&);
private:
    struct Readback {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* data = nullptr;
        VkExtent2D extent{};
        bool coherent = true;
        bool armed = false, pending = false;
    } frames_[2];
    VkDevice device_ = VK_NULL_HANDLE;
    bool requested_ = false;
    bool loggedType_ = false;
    std::vector<uint8_t> pixels_;
    uint32_t width_ = 0, height_ = 0;
    static void freeFrame(VkContext&, Readback&);
};
}
