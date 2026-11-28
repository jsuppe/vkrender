#pragma once
#include "vk_context.h"
#include <memory>
#include <string>
#include <vector>
namespace vkr {
// GPU-only output. Where the device exports SYNC_FD semaphores, each frame is
// published right after its queue submit with a ready fence the consumer waits
// on; otherwise publication follows the caller's existing frame fence. No CPU
// pixel mapping/conversion and no extra queue/device idle wait.
class GpuOutput {
public:
  GpuOutput();
  ~GpuOutput();
  void configure(const std::vector<std::string> &);
  // Binary semaphore the caller adds to this slot's queue submit (signal), or
  // VK_NULL_HANDLE when nothing is armed or SYNC_FD export is unavailable.
  VkSemaphore readySemaphore(unsigned slot);
  void submitted(unsigned slot);
  void retire(VkContext &, unsigned);
  void record(VkContext &, unsigned, VkCommandBuffer, VkImage, VkExtent2D,
              VkFormat, VkImageLayout, int64_t);
  void destroy(VkContext &);

private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};
} // namespace vkr
