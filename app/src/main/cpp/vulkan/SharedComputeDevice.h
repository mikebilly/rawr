#pragma once
// Rawr 17U fork: the viewfinder's Vulkan device, lent to work outside the render pipeline (RAW video's lossless JPEG
// encoder). VulkanContext publishes it once the device exists and withdraws it before destroying it; withdrawing calls
// the borrower's release callback first, so the borrower frees its objects while the device still exists.

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

namespace rawrcam::vulkan {

struct ComputeDevice {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    std::mutex* queueMutex = nullptr;  // every submit to [queue] holds it
};

class SharedComputeDevice final {
   public:
    static SharedComputeDevice& instance() {
        static SharedComputeDevice shared;
        return shared;
    }
    void publish(const ComputeDevice& device) {
        std::lock_guard<std::mutex> lock(mutex_);
        device_ = device;
    }
    void withdraw(VkDevice device) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!device_ || device_->device != device) return;
        if (release_) release_();
        device_.reset();
    }
    std::optional<ComputeDevice> get() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return device_;
    }
    /** The borrower's callback (run under this lock when the device goes); empty clears it. */
    void setRelease(std::function<void()> release) {
        std::lock_guard<std::mutex> lock(mutex_);
        release_ = std::move(release);
    }

   private:
    mutable std::mutex mutex_;
    std::optional<ComputeDevice> device_;
    std::function<void()> release_;
};

}  // namespace rawrcam::vulkan
