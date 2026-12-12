#pragma once

// Rawr 17U fork: RAW video's lossless JPEG (LJ92) on the GPU (shaders/raw_video_lj92_*.comp), on the viewfinder's
// Vulkan device (vulkan/SharedComputeDevice.h). A frame's tiles are coded in three passes: bits per block of samples,
// block offsets per tile, then every sample's code OR-ed into the tile's bitstream. The host adds each tile's header
// and the 0x00 after each 0xFF byte (rawr::lj92::writeHeader / appendBits): the result is the CPU encoder's, bit for
// bit (host emulation of the passes; the writer decodes a recording's first frame back to check).

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "vulkan/SharedComputeDevice.h"

namespace rawrcam::video {

class RawVideoGpu final {
   public:
    struct TileResult {
        const uint32_t* words = nullptr;  // big-endian bit words (valid until release)
        uint64_t bits = 0;
    };
    struct FrameResult {
        std::vector<TileResult> tiles;
        std::vector<std::array<uint32_t, 17>> freq;  // per tile: SSSS counts (the next frame's tables)
        uint32_t maxValue = 0;                       // >= 32768: the GPU path does not apply, code it on the CPU
        double gpuMs = 0;
        int context = -1;  // hold until release(context)
    };

    ~RawVideoGpu();
    /** Builds the pipelines and [contexts] frames' buffers for frames of [width] x [rows] (16-bit samples) in tiles of
     *  [tileRows]. False (and a reason) when the device is missing or refuses. */
    bool init(const vulkan::ComputeDevice& device, uint32_t width, uint32_t rows, uint32_t tileRows, int contexts,
              int inputs, std::string& why, int maxInputs = -1);
    /** [inputs] frame buffers in GPU-visible memory (the recorder's queue copies the camera's frames straight into them).
     *  Rawr 17U fork: init makes [inputs] of them and room for [maxInputs]; addInput makes the rest one at a time while
     *  recording (2 GB at once held the start of a RAW recording up by 3.2 s, rawstart1). */
    [[nodiscard]] int inputCount() const { return inputCount_.load(std::memory_order_acquire); }
    /** One more input buffer, up to init's maxInputs. Safe while frames are encoded: the new buffer is only used once it
     *  is counted (and the vector never reallocates: it is sized at init). False when full or refused. */
    bool addInput(std::string& why);
    [[nodiscard]] uint8_t* input(int i) const { return static_cast<uint8_t*>(inputs_[size_t(i)].mapped); }
    [[nodiscard]] size_t inputBytes() const { return size_t(width_) * rows_ * 2; }
    [[nodiscard]] bool ready() const { return ready_; }
    [[nodiscard]] uint32_t width() const { return width_; }
    [[nodiscard]] uint32_t rows() const { return rows_; }
    [[nodiscard]] uint32_t tileRows() const { return tileRows_; }
    /** Codes one frame (16-bit samples, rows back to back) with one table per tile (gpuTable layout). Blocks until the
     *  GPU is done; nullopt on a Vulkan error. Call release(result.context) once the tiles are copied out. */
    std::optional<FrameResult> encode(const uint16_t* samples, const std::vector<std::array<uint32_t, 34>>& tables,
                                      std::string& why);
    /** The same for a frame already in input buffer [input] (no copy). */
    std::optional<FrameResult> encodeInput(int input, const std::vector<std::array<uint32_t, 34>>& tables,
                                           std::string& why);
    void release(int context);
    /** Frees every Vulkan object (waits for frames in flight). */
    void destroy();

   private:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize bytes = 0;
        bool coherent = true;
    };
    struct Context {
        Buffer src, tables, blocks, tileBits, freq, bits;
        VkDescriptorSet set = VK_NULL_HANDLE;
        // Its own pool: the workers record their frames at the same time, and a pool (with its buffers) may only be
        // used by one thread at a time (Vulkan external synchronisation; a shared pool crashed in vkResetCommandBuffer).
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool busy = false;
    };
    bool makeBuffer(Buffer& b, VkDeviceSize bytes, bool hostRead, std::string& why);
    int acquireContext();
    std::optional<FrameResult> run(int index, VkBuffer src, const std::vector<std::array<uint32_t, 34>>& tables,
                                   std::string& why);
    void destroyBuffer(Buffer& b);
    VkPipeline makePipeline(const unsigned char* spv, size_t size, std::string& why);

    vulkan::ComputeDevice dev_{};
    bool ready_ = false;
    uint32_t width_ = 0, rows_ = 0, tileRows_ = 0, tileCount_ = 0, blocksPerTile_ = 0, wordsPerTile_ = 0;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline count_ = VK_NULL_HANDLE, scan_ = VK_NULL_HANDLE, emit_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<Context> contexts_;
    std::vector<Buffer> inputs_;
    std::atomic<int> inputCount_{0};
    std::mutex mutex_;
    std::condition_variable freeCv_;
};

}  // namespace rawrcam::video
