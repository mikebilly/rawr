#include "video_pipeline/VideoDemosaic.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "video_demosaic.h"
#include "video_demosaic_1x.h"
#include "video_demosaic_quad.h"
#include "video_downscale_h.h"
#include "video_downscale_v.h"
#include "video_resample_h.h"
#include "video_resample_v.h"
#include "video_pipeline/VideoCrop.h"

namespace rawrcam::video {
namespace {
constexpr VkDeviceSize kMaxLscBytes = 64 * 1024;

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

uint32_t memoryType(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    throw std::runtime_error("video demosaic host memory unavailable");
}

VkPipeline createComputePipeline(VkDevice device, VkPipelineLayout layout, const unsigned char* code, size_t size,
                                 const char* what) {
    VkShaderModuleCreateInfo shaderInfo{};
    shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderInfo.codeSize = size;
    shaderInfo.pCode = reinterpret_cast<const uint32_t*>(code);
    VkShaderModule shader = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device, &shaderInfo, nullptr, &shader), what);
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = shader;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    vkDestroyShaderModule(device, shader, nullptr);
    check(result, what);
    return pipeline;
}

struct Push {
    float black[4];
    float invRange[4];
    float wb[4];
    uint32_t width, height, outWidth, outHeight;
    uint32_t cropX, cropY, pattern, stridePixels;
    uint32_t bufferEnabled, reduceCfa, lscEnabled, lscWidth, lscHeight, monitorEnabled;
};
static_assert(sizeof(Push) == 104);
}  // namespace

VideoDemosaic::VideoDemosaic(const rawr::vk::GpuContext& context, uint32_t rawWidth, uint32_t rawHeight,
                             uint32_t outputWidth, uint32_t outputHeight, const VideoKeptArea& kept,
                             bool allowResample, float zoom)
    : context_(context),
      rawWidth_(rawWidth),
      rawHeight_(rawHeight),
      outputWidth_(outputWidth),
      outputHeight_(outputHeight) {
    if (!context_.device || rawWidth < 2 || rawHeight < 2 || outputWidth == 0 || outputHeight == 0 ||
        (outputWidth & 1u) != 0u || (outputHeight & 1u) != 0u)
        throw std::invalid_argument("video demosaic geometry/device invalid");
    // Crop rule shared with the idle preview crop (see VideoCrop.h); behavior
    // is unchanged, only the owner moved.
    // Rawr 17U fork, zoom while recording (zoom < 0): the whole record area demosaiced 1:1 and resampled, its images
    // sized for it; setLiveZoom picks each frame's window inside.
    live_ = zoom < 0.0f;
    base_ = videoSourceRect(rawWidth, rawHeight, outputWidth, outputHeight, kept, allowResample);
    // Rawr 17U fork: a lens switched in while recording with a RAW a little short of the frame resamples up.
    if (base_.width == 0) base_ = videoUnderfitRect(rawWidth, rawHeight, outputWidth, outputHeight, kept);
    VideoSourceRect sourceRect = live_ ? base_ : videoZoomRect(base_, zoom);
    if (sourceRect.width == 0 || sourceRect.height == 0)
        throw std::invalid_argument("video output exceeds RAW sensor area");
    if (live_) {
        sourceRect.reduceCfa = false;
        sourceRect.resample = true;
    }
    reduceCfa_ = sourceRect.reduceCfa;
    resample_ = sourceRect.resample;
    sourceWidth_ = sourceRect.width;
    sourceHeight_ = sourceRect.height;
    cropX_ = sourceRect.x;
    cropY_ = sourceRect.y;
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                        "VIDEO_RAW_STAGE input=%ux%u crop=%u,%u %ux%u output=%ux%u method=%s zoom=%.2f", rawWidth_,
                        rawHeight_, cropX_, cropY_, sourceRect.width, sourceRect.height, outputWidth_, outputHeight_,
                        method(), double(zoom));

    try {
        const VkDevice device = context_.device;
        std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
        bindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[4] = {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo setInfo{};
        setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        setInfo.bindingCount = bindings.size();
        setInfo.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &descriptorLayout_),
              "video demosaic descriptor layout");

        VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &descriptorLayout_;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout_), "video demosaic pipeline layout");

        // 1:1 recordings run the quad-per-thread shader; if the driver rejects it,
        // fall back to the tiled MHC build whose tile cache fits one sensor pixel
        // per output. 2x reduction (the box A/B path) needs the larger cache.
        if (!reduceCfa_) {
            try {
                pipeline_ = createComputePipeline(device, pipelineLayout_, video_demosaic_quad_spv,
                                                  video_demosaic_quad_spv_size, "video quad pipeline");
                quad_ = true;
            } catch (const std::exception& error) {
                __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo",
                                    "VIDEO_QUAD_PIPELINE rejected, using tiled MHC: %s", error.what());
            }
        }
        if (!pipeline_)
            pipeline_ = reduceCfa_ ? createComputePipeline(device, pipelineLayout_, video_demosaic_spv,
                                                           video_demosaic_spv_size, "video demosaic pipeline")
                                   : createComputePipeline(device, pipelineLayout_, video_demosaic_1x_spv,
                                                           video_demosaic_1x_spv_size, "video demosaic pipeline");
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_DEMOSAIC_METHOD method=%s", method());

        constexpr uint32_t slots = kFramesInFlight;
        std::array<VkDescriptorPoolSize, 2> sizes{
            {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, slots * 3u}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slots * 2u}}};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = slots;
        poolInfo.poolSizeCount = sizes.size();
        poolInfo.pPoolSizes = sizes.data();
        check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool_), "video demosaic descriptor pool");
        std::array<VkDescriptorSetLayout, slots> layouts{};
        layouts.fill(descriptorLayout_);
        VkDescriptorSetAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocate.descriptorPool = descriptorPool_;
        allocate.descriptorSetCount = slots;
        allocate.pSetLayouts = layouts.data();
        check(vkAllocateDescriptorSets(device, &allocate, descriptors_.data()), "video demosaic descriptor sets");

        dummyRaw_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, 1, 1, VK_FORMAT_R16_UINT,
                                                      VK_IMAGE_USAGE_STORAGE_BIT);
        for (uint32_t i = 0; i < slots; ++i) {
            outputs_[i] =
                rawr::vk::createOwnedImage(context_.physicalDevice, device, outputWidth_, outputHeight_,
                                                  VK_FORMAT_R16G16B16A16_SFLOAT,
                                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            clipStates_[i] =
                rawr::vk::createOwnedImage(context_.physicalDevice, device, outputWidth_ / 2u,
                                                  outputHeight_ / 2u, VK_FORMAT_R16_UINT,
                                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            lscBuffers_[i] = makeHostBuffer(kMaxLscBytes);
        }
        if (reduceCfa_) createDownscale();
        if (resample_) createResample();
    } catch (...) {
        destroy();
        throw;
    }
}

VideoDemosaic::~VideoDemosaic() { destroy(); }

void VideoDemosaic::setLiveZoom(float zoom) noexcept {
    if (!live_) return;
    // videoZoomRect gives the base area back at 1x; the window only ever shrinks inside it, so the images sized for
    // the base hold every frame. The resample's push constants carry the window's size and scale.
    // Below kBaseSnap the frame is the base area: a ring or lever rarely comes back to exactly 1.00x, and at 1x the
    // recording keeps the 17U fast path and the gyro stabilisation (measured: back at 1.01x neither returned).
    constexpr float kBaseSnap = 1.03f;
    if (zoom < kBaseSnap) zoom = 1.0f;
    const VideoSourceRect window = videoZoomRect(base_, std::clamp(zoom, 1.0f, 28.1f));
    if (window.width == 0 || window.height == 0 || window.width > base_.width || window.height > base_.height) return;
    liveZoomFactor_ = window.width == base_.width ? 1.0f : std::clamp(zoom, 1.0f, 28.1f);
    cropX_ = window.x;
    cropY_ = window.y;
    sourceWidth_ = window.width;
    sourceHeight_ = window.height;
}

void VideoDemosaic::selectDownscaleFilter() {
    char value[PROP_VALUE_MAX]{};
    const bool box = __system_property_get("debug.rawr.video_downscale", value) > 0 && std::strcmp(value, "box") == 0;
    setAntiAlias(!box);
    if (reduceCfa_)
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_DOWNSCALE_FILTER method=%s", method());
}

namespace {
VkDescriptorSetLayout createLayout(VkDevice device, const std::vector<VkDescriptorType>& types, const char* what) {
    std::vector<VkDescriptorSetLayoutBinding> bindings(types.size());
    for (uint32_t i = 0; i < types.size(); ++i)
        bindings[i] = {i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = static_cast<uint32_t>(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    check(vkCreateDescriptorSetLayout(device, &info, nullptr, &layout), what);
    return layout;
}

VkPipelineLayout createPipelineLayout(VkDevice device, VkDescriptorSetLayout set, uint32_t pushBytes,
                                      const char* what) {
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &range;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    check(vkCreatePipelineLayout(device, &info, nullptr, &layout), what);
    return layout;
}

void allocateSets(VkDevice device, VkDescriptorSetLayout layout, const std::vector<VkDescriptorPoolSize>& sizes,
                  VkDescriptorPool* pool, VkDescriptorSet* sets, uint32_t count, const char* what) {
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = count;
    poolInfo.poolSizeCount = static_cast<uint32_t>(sizes.size());
    poolInfo.pPoolSizes = sizes.data();
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, pool), what);
    std::vector<VkDescriptorSetLayout> layouts(count, layout);
    VkDescriptorSetAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocate.descriptorPool = *pool;
    allocate.descriptorSetCount = count;
    allocate.pSetLayouts = layouts.data();
    check(vkAllocateDescriptorSets(device, &allocate, sets), what);
}

struct VerticalPush {
    uint32_t width, height, rowApron, inputHeight;
    float wbR, wbG, wbB;
};
}  // namespace

void VideoDemosaic::createDownscale() {
    const VkDevice device = context_.device;
    stripHeight_ = outputHeight_ * 2u + 2u * kRowApron;
    lumaChroma_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, outputWidth_, stripHeight_,
                                             VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    lumaHigh_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, outputWidth_, stripHeight_,
                                           VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    // Strip pass: the plain demosaic's bindings plus the luma upper bound.
    stripLayout_ = createLayout(device,
                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                "video strip set layout");
    stripPipelineLayout_ = createPipelineLayout(device, stripLayout_, sizeof(Push), "video strip layout");
    stripPipeline_ = createComputePipeline(device, stripPipelineLayout_, video_downscale_h_spv,
                                           video_downscale_h_spv_size, "video strip pipeline");
    allocateSets(device, stripLayout_,
                 {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kFramesInFlight * 4u},
                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight * 2u}},
                 &stripPool_, stripSets_.data(), kFramesInFlight, "video strip sets");

    verticalLayout_ = createLayout(device, std::vector<VkDescriptorType>(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                                   "video vertical set layout");
    verticalPipelineLayout_ =
        createPipelineLayout(device, verticalLayout_, sizeof(VerticalPush), "video vertical layout");
    verticalPipeline_ = createComputePipeline(device, verticalPipelineLayout_, video_downscale_v_spv,
                                              video_downscale_v_spv_size, "video vertical pipeline");
    allocateSets(device, verticalLayout_, {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kFramesInFlight * 3u}},
                 &verticalPool_, verticalSets_.data(), kFramesInFlight, "video vertical sets");
    // The vertical pass's images never change, so its sets are written once.
    for (uint32_t slot = 0; slot < kFramesInFlight; ++slot) {
        const std::array<VkImageView, 3> views{lumaChroma_.view, lumaHigh_.view, outputs_[slot].view};
        std::array<VkDescriptorImageInfo, 3> infos{};
        std::array<VkWriteDescriptorSet, 3> writes{};
        for (uint32_t i = 0; i < writes.size(); ++i) {
            infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = verticalSets_[slot];
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device, writes.size(), writes.data(), 0, nullptr);
    }
}

void VideoDemosaic::recordVertical(VkCommandBuffer command, uint32_t frameSlot, const Frame& frame) {
    std::array<VkImageMemoryBarrier, 2> written{};
    for (uint32_t i = 0; i < written.size(); ++i) {
        written[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        written[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        written[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        written[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        written[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        written[i].image = i == 0 ? lumaChroma_.image : lumaHigh_.image;
        written[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, written.size(), written.data());
    // Undo the strip pass's white balance: the post stage expects camera RGB.
    const VerticalPush push{outputWidth_,
                            outputHeight_,
                            kRowApron,
                            stripHeight_,
                            std::max(frame.wb[0], 1e-3f),
                            std::max(0.5f * (frame.wb[1] + frame.wb[2]), 1e-3f),
                            std::max(frame.wb[3], 1e-3f)};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, verticalPipeline_);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, verticalPipelineLayout_, 0, 1,
                            &verticalSets_[frameSlot], 0, nullptr);
    vkCmdPushConstants(command, verticalPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    // 16x16 workgroups; see TILE in video_downscale_v.comp.
    vkCmdDispatch(command, (outputWidth_ + 15u) / 16u, (outputHeight_ + 15u) / 16u, 1);
}

namespace {
struct ResamplePush {
    uint32_t srcWidth, srcHeight, dstWidth, dstHeight;
    float scaleX, scaleY;
    uint32_t clipWidth, clipHeight;
};
static_assert(sizeof(ResamplePush) == 32);

VkImageMemoryBarrier imageBarrier(VkImage image, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = src;
    barrier.dstAccessMask = dst;
    barrier.oldLayout = from;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return barrier;
}

void writeImages(VkDevice device, VkDescriptorSet set, const std::vector<VkImageView>& views) {
    std::vector<VkDescriptorImageInfo> infos(views.size());
    std::vector<VkWriteDescriptorSet> writes(views.size());
    for (uint32_t i = 0; i < views.size(); ++i) {
        infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
}
}  // namespace

void VideoDemosaic::createResample() {
    const VkDevice device = context_.device;
    fullRgb_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, sourceWidth_, sourceHeight_,
                                          VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    fullClip_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, sourceWidth_ / 2u, sourceHeight_ / 2u,
                                           VK_FORMAT_R16_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
    columnsRgb_ = rawr::vk::createOwnedImage(context_.physicalDevice, device, outputWidth_, sourceHeight_,
                                             VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);

    resampleHLayout_ = createLayout(device, std::vector<VkDescriptorType>(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                                    "video resample h set layout");
    resampleHPipelineLayout_ =
        createPipelineLayout(device, resampleHLayout_, sizeof(ResamplePush), "video resample h layout");
    resampleHPipeline_ = createComputePipeline(device, resampleHPipelineLayout_, video_resample_h_spv,
                                               video_resample_h_spv_size, "video resample h pipeline");
    allocateSets(device, resampleHLayout_, {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u}}, &resampleHPool_,
                 &resampleHSet_, 1u, "video resample h set");
    writeImages(device, resampleHSet_, {fullRgb_.view, columnsRgb_.view});

    resampleVLayout_ = createLayout(device, std::vector<VkDescriptorType>(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                                    "video resample v set layout");
    resampleVPipelineLayout_ =
        createPipelineLayout(device, resampleVLayout_, sizeof(ResamplePush), "video resample v layout");
    resampleVPipeline_ = createComputePipeline(device, resampleVPipelineLayout_, video_resample_v_spv,
                                               video_resample_v_spv_size, "video resample v pipeline");
    allocateSets(device, resampleVLayout_, {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kFramesInFlight * 4u}},
                 &resampleVPool_, resampleVSets_.data(), kFramesInFlight, "video resample v sets");
    for (uint32_t slot = 0; slot < kFramesInFlight; ++slot)
        writeImages(device, resampleVSets_[slot],
                    {columnsRgb_.view, fullClip_.view, outputs_[slot].view, clipStates_[slot].view});
}

void VideoDemosaic::recordResample(VkCommandBuffer command, uint32_t frameSlot) {
    const ResamplePush push{sourceWidth_,
                            sourceHeight_,
                            outputWidth_,
                            outputHeight_,
                            float(sourceWidth_) / float(outputWidth_),
                            float(sourceHeight_) / float(outputHeight_),
                            sourceWidth_ / 2u,
                            sourceHeight_ / 2u};
    // The 1:1 demosaic's RGB is read by the column pass.
    const VkImageMemoryBarrier rgbWritten =
        imageBarrier(fullRgb_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &rgbWritten);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, resampleHPipeline_);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, resampleHPipelineLayout_, 0, 1, &resampleHSet_,
                            0, nullptr);
    vkCmdPushConstants(command, resampleHPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (outputWidth_ + 15u) / 16u, (sourceHeight_ + 15u) / 16u, 1);
    // The row pass reads the column pass's output and the 1:1 clip state.
    const std::array<VkImageMemoryBarrier, 2> written{
        imageBarrier(columnsRgb_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(fullClip_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_IMAGE_LAYOUT_GENERAL)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, written.size(), written.data());
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, resampleVPipeline_);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, resampleVPipelineLayout_, 0, 1,
                            &resampleVSets_[frameSlot], 0, nullptr);
    vkCmdPushConstants(command, resampleVPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (outputWidth_ + 15u) / 16u, (outputHeight_ + 15u) / 16u, 1);
}

VideoDemosaic::HostBuffer VideoDemosaic::makeHostBuffer(VkDeviceSize bytes) {
    HostBuffer out{};
    const VkDevice device = context_.device;
    try {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = bytes;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(device, &info, nullptr, &out.buffer), "video LSC buffer");
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, out.buffer, &requirements);
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex =
            memoryType(context_.physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkAllocateMemory(device, &allocation, nullptr, &out.memory), "video LSC memory");
        check(vkBindBufferMemory(device, out.buffer, out.memory, 0), "video LSC bind");
        check(vkMapMemory(device, out.memory, 0, bytes, 0, &out.mapped), "video LSC map");
        return out;
    } catch (...) {
        destroyHostBuffer(out);
        throw;
    }
}

void VideoDemosaic::destroyHostBuffer(HostBuffer& buffer) noexcept {
    const VkDevice device = context_.device;
    if (buffer.mapped) vkUnmapMemory(device, buffer.memory);
    if (buffer.buffer) vkDestroyBuffer(device, buffer.buffer, nullptr);
    if (buffer.memory) vkFreeMemory(device, buffer.memory, nullptr);
    buffer = {};
}

void VideoDemosaic::destroy() noexcept {
    const VkDevice device = context_.device;
    if (!device) return;
    for (auto& buffer : lscBuffers_) destroyHostBuffer(buffer);
    for (auto& output : outputs_) rawr::vk::destroyOwnedImage(device, output);
    for (auto& clip : clipStates_) rawr::vk::destroyOwnedImage(device, clip);
    rawr::vk::destroyOwnedImage(device, dummyRaw_);
    rawr::vk::destroyOwnedImage(device, lumaChroma_);
    rawr::vk::destroyOwnedImage(device, lumaHigh_);
    rawr::vk::destroyOwnedImage(device, fullRgb_);
    rawr::vk::destroyOwnedImage(device, fullClip_);
    rawr::vk::destroyOwnedImage(device, columnsRgb_);
    for (VkDescriptorPool* pool : {&stripPool_, &verticalPool_, &resampleHPool_, &resampleVPool_}) {
        if (*pool) vkDestroyDescriptorPool(device, *pool, nullptr);
        *pool = VK_NULL_HANDLE;
    }
    for (VkPipeline* pipeline : {&stripPipeline_, &verticalPipeline_, &resampleHPipeline_, &resampleVPipeline_}) {
        if (*pipeline) vkDestroyPipeline(device, *pipeline, nullptr);
        *pipeline = VK_NULL_HANDLE;
    }
    for (VkPipelineLayout* layout :
         {&stripPipelineLayout_, &verticalPipelineLayout_, &resampleHPipelineLayout_, &resampleVPipelineLayout_}) {
        if (*layout) vkDestroyPipelineLayout(device, *layout, nullptr);
        *layout = VK_NULL_HANDLE;
    }
    for (VkDescriptorSetLayout* layout : {&stripLayout_, &verticalLayout_, &resampleHLayout_, &resampleVLayout_}) {
        if (*layout) vkDestroyDescriptorSetLayout(device, *layout, nullptr);
        *layout = VK_NULL_HANDLE;
    }
    if (descriptorPool_) vkDestroyDescriptorPool(device, descriptorPool_, nullptr);
    if (pipeline_) vkDestroyPipeline(device, pipeline_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device, descriptorLayout_, nullptr);
    descriptorPool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
}

void VideoDemosaic::record(VkCommandBuffer command, uint32_t frameSlot, const Frame& frame, int32_t cropShiftX,
                           int32_t cropShiftY) {
    if (frameSlot >= outputs_.size() || (!frame.rawBuffer && !frame.rawView) || frame.cfa > 3u || frame.white <= 0.0f)
        throw std::invalid_argument("video demosaic frame invalid");
    const VkDevice device = context_.device;
    const bool useBuffer = frame.rawBuffer != VK_NULL_HANDLE && frame.rawStridePixels >= rawWidth_;
    if (!useBuffer && !frame.rawView) throw std::invalid_argument("video demosaic RAW image missing");
    const bool useLsc = frame.lensShading && frame.lensShadingWidth >= 2 && frame.lensShadingHeight >= 2 &&
                        frame.lensShadingCount == size_t(frame.lensShadingWidth) * frame.lensShadingHeight * 4u &&
                        frame.lensShadingCount * sizeof(float) <= kMaxLscBytes;
    if (useLsc) std::memcpy(lscBuffers_[frameSlot].mapped, frame.lensShading, frame.lensShadingCount * sizeof(float));

    VkDescriptorImageInfo rawImage{};
    rawImage.imageView = useBuffer ? dummyRaw_.view : frame.rawView;
    rawImage.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorBufferInfo rawBuffer{useBuffer ? frame.rawBuffer : lscBuffers_[frameSlot].buffer, 0, VK_WHOLE_SIZE};
    // The anti-aliased 2x path's strip pass writes the shared luma/chroma
    // images; recordVertical then fills this slot's output.
    const bool antiAlias = reduceCfa_ && antiAlias_;
    // The fractional reduction demosaics into the shared 1:1 images; recordResample then fills this slot's output.
    VkDescriptorImageInfo output{};
    output.imageView = antiAlias ? lumaChroma_.view : resample_ ? fullRgb_.view : outputs_[frameSlot].view;
    output.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorBufferInfo lsc{lscBuffers_[frameSlot].buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo clip{VK_NULL_HANDLE, resample_ ? fullClip_.view : clipStates_[frameSlot].view,
                               VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo high{VK_NULL_HANDLE, lumaHigh_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 6> writes{};
    const uint32_t writeCount = antiAlias ? 6u : 5u;
    for (uint32_t i = 0; i < writes.size(); ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = antiAlias ? stripSets_[frameSlot] : descriptors_[frameSlot];
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].pImageInfo = &rawImage;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &rawBuffer;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[2].pImageInfo = &output;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[3].pBufferInfo = &lsc;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[4].pImageInfo = &clip;
    writes[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[5].pImageInfo = &high;
    vkUpdateDescriptorSets(device, writeCount, writes.data(), 0, nullptr);

    std::array<VkImageMemoryBarrier, 6> starts{};
    uint32_t count = 0;
    if (!dummyInitialized_) {
        auto& barrier = starts[count++];
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.image = dummyRaw_.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        dummyInitialized_ = true;
    }
    auto& outputStart = starts[count++];
    outputStart.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    outputStart.oldLayout = initialized_[frameSlot] ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    outputStart.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    outputStart.srcAccessMask = initialized_[frameSlot] ? VK_ACCESS_SHADER_READ_BIT : 0u;
    outputStart.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    outputStart.image = outputs_[frameSlot].image;
    outputStart.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    auto& clipStart = starts[count++];
    clipStart.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    clipStart.oldLayout = initialized_[frameSlot] ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    clipStart.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    clipStart.srcAccessMask = initialized_[frameSlot] ? VK_ACCESS_SHADER_READ_BIT : 0u;
    clipStart.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    clipStart.image = clipStates_[frameSlot].image;
    clipStart.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (antiAlias) {
        // The previous frame's vertical pass may still read the shared images.
        for (VkImage image : {lumaChroma_.image, lumaHigh_.image}) {
            auto& stripStart = starts[count++];
            stripStart.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            stripStart.oldLayout = stripImagesInitialized_ ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            stripStart.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            stripStart.srcAccessMask = stripImagesInitialized_ ? VK_ACCESS_SHADER_READ_BIT : 0u;
            stripStart.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            stripStart.image = image;
            stripStart.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        stripImagesInitialized_ = true;
    }
    if (resample_) {
        // The previous frame's resample passes may still read the shared images.
        const VkImageLayout from = resampleImagesInitialized_ ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        const VkAccessFlags read = resampleImagesInitialized_ ? VK_ACCESS_SHADER_READ_BIT : 0u;
        for (VkImage image : {fullRgb_.image, fullClip_.image, columnsRgb_.image})
            starts[count++] = imageBarrier(image, read, VK_ACCESS_SHADER_WRITE_BIT, from);
        resampleImagesInitialized_ = true;
    }
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, count, starts.data());
    initialized_[frameSlot] = true;

    if (useBuffer) {
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.buffer = frame.rawBuffer;
        barrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 1, &barrier, 0, nullptr);
    }

    Push push{};
    for (size_t i = 0; i < 4; ++i) {
        push.black[i] = frame.black[i];
        push.invRange[i] = 1.0f / std::max(frame.white - frame.black[i], 1.0f);
        push.wb[i] = frame.wb[i];
    }
    push.width = rawWidth_;
    push.height = rawHeight_;
    // The fractional reduction demosaics the whole record area 1:1.
    push.outWidth = resample_ ? sourceWidth_ : outputWidth_;
    push.outHeight = resample_ ? sourceHeight_ : outputHeight_;
    // Even-aligned shift inside [0, rawExtent - sourceExtent] keeps the CFA phase intact.
    const int32_t maxCropX = std::max(0, int32_t(rawWidth_) - int32_t(sourceWidth_)) & ~1;
    const int32_t maxCropY = std::max(0, int32_t(rawHeight_) - int32_t(sourceHeight_)) & ~1;
    const uint32_t shiftedCropX = uint32_t(std::clamp(int32_t(cropX_) + (cropShiftX & ~1), 0, maxCropX));
    const uint32_t shiftedCropY = uint32_t(std::clamp(int32_t(cropY_) + (cropShiftY & ~1), 0, maxCropY));
    push.cropX = shiftedCropX;
    push.cropY = shiftedCropY;
    push.pattern = frame.cfa;
    push.stridePixels = frame.rawStridePixels;
    push.bufferEnabled = useBuffer ? 1u : 0u;
    push.reduceCfa = reduceCfa_ ? 1u : 0u;
    push.lscEnabled = useLsc ? 1u : 0u;
    push.lscWidth = frame.lensShadingWidth;
    push.lscHeight = frame.lensShadingHeight;
    if (antiAlias) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, stripPipeline_);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, stripPipelineLayout_, 0, 1,
                                &stripSets_[frameSlot], 0, nullptr);
        vkCmdPushConstants(command, stripPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        // One workgroup per kStripColumns output columns x kStripRows input rows;
        // see OUT_COLUMNS, ROWS and ROW_APRON in video_downscale_h.comp.
        vkCmdDispatch(command, (outputWidth_ + kStripColumns - 1u) / kStripColumns,
                      (stripHeight_ + kStripRows - 1u) / kStripRows, 1);
        recordVertical(command, frameSlot, frame);
    } else {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1,
                                &descriptors_[frameSlot], 0, nullptr);
        vkCmdPushConstants(command, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        // Quad shader: 16x16 threads cover 32x32 output pixels (VIDEO_QT in
        // video_demosaic_quad.comp); otherwise 16x16 workgroups (VIDEO_TILE in video_demosaic.comp).
        const uint32_t tile = quad_ ? 32u : 16u;
        vkCmdDispatch(command, (push.outWidth + tile - 1u) / tile, (push.outHeight + tile - 1u) / tile, 1);
        if (resample_) recordResample(command, frameSlot);
    }

    std::array<VkImageMemoryBarrier, 2> ready{};
    for (uint32_t i = 0; i < ready.size(); ++i) {
        ready[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ready[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ready[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ready[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        ready[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ready[i].image = i == 0 ? outputs_[frameSlot].image : clipStates_[frameSlot].image;
        ready[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, ready.size(), ready.data());
}
}  // namespace rawrcam::video
