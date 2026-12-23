#include <android/hardware_buffer.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <sstream>
#include <stdexcept>

#include "diagnostics/logging/NativeLog.h"
#include "imaging/FrameLimits.h"
#include "session/SessionEngine.h"
#include "vulkan/RawAhbImporter.h"
#include "vulkan/VulkanDispatch.h"
namespace rawrcam::session {
namespace {
#define SESSION_LOGI(...) LOGI(__VA_ARGS__)
#define SESSION_LOGE(...) LOGE(__VA_ARGS__)
void vkCheck(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(result));
}
}  // namespace
bool SessionEngine::setPresentationSurface(JNIEnv* env, jobject surfaceObj, int displayRotationDegrees) {
    realtime_.setDisplayRotationDegrees(displayRotationDegrees);
    realtime_.coordinator().setDisplayRotationDegrees(realtime_.displayRotationDegrees());
    swapchainRenderer_.resetLogging();
    try {
        if (surfaceObj == nullptr) {
            // Still acquisition may outlive the activity surface. Stop feeding
            // the old swapchain immediately, even when resource detach must
            // wait for the claimed still to finish.
            realtime_.coordinator().setPresentationPaused(true);
            if (hqStillDetachedWorkActive()) {
                deferredSurfaceDetach_ = true;
                appendDiagnostic("STILL_BACKGROUND_SURFACE_DETACH_DEFERRED reason=hq_still_in_flight");
                return true;
            }
            detachPresentationSurface();
            return true;
        }

        if (!vulkanContext_.instance()) vulkanContext_.createInstance();

        realtime_.coordinator().setPresentationPaused(true);
        // A replacement Surface supersedes any previously deferred detach. HQ
        // still work owns independent resources and must survive foregrounding.
        deferredSurfaceDetach_ = false;
        if (vulkanContext_.device()) {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            vkCheck(vkQueueWaitIdle(vulkanContext_.queue()), "vkQueueWaitIdle surface replace");
        }

        swapchainRenderer_.destroySwapchain();
        presentationSurface_.replace(vulkanContext_.instance(), env, surfaceObj);

        if (!vulkanContext_.device()) {
            vulkanContext_.createDeviceForSurface(presentationSurface_.handle());
            realtime_.initializeDevice();
            swapchainRenderer_.initialize(vulkanContext_);

            SESSION_LOGI(
                "Vulkan GPU=%s driver=%s backend=%s R16_UINT storage=yes timestampPeriod=%.3fns ahbBufFeatures=0x%x "
                "ahbBufImportable=%s",
                vulkanContext_.gpuName().c_str(), vulkanContext_.driverName().c_str(),
                rawrcam::vulkan::dispatch::backendDescription().c_str(), vulkanContext_.timestampPeriod(),
                vulkanContext_.ahbExternalBufferFeatures(),
                (vulkanContext_.ahbExternalBufferFeatures() & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ? "yes"
                                                                                                         : "no");
            std::ostringstream out;
            out << "VULKAN_DEVICE gpu=" << vulkanContext_.gpuName() << " vendorId=0x" << std::hex
                << vulkanContext_.vendorId() << " deviceId=0x" << vulkanContext_.deviceId() << std::dec
                << " driverName=" << (vulkanContext_.driverName().empty() ? "unknown" : vulkanContext_.driverName())
                << " driverInfo=" << (vulkanContext_.driverInfo().empty() ? "unknown" : vulkanContext_.driverInfo())
                << " backend=" << rawrcam::vulkan::dispatch::backendDescription()
                << " R16_UINT_storage=yes timestampPeriodNs=" << vulkanContext_.timestampPeriod()
                << " ahbBufFeatures=0x" << std::hex << vulkanContext_.ahbExternalBufferFeatures() << std::dec
                << " ahbBufImportable="
                << ((vulkanContext_.ahbExternalBufferFeatures() & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ? "yes"
                                                                                                             : "no");
            appendDiagnostic(out.str());
        }

        swapchainRenderer_.createSwapchain(presentationSurface_.handle(), presentationSurface_.window());
        realtime_.coordinator().setPresentationPaused(false);
        return true;
    } catch (const std::exception& e) {
        realtime_.coordinator().setPresentationPaused(true);
        SESSION_LOGE("setSurface failed: %s", e.what());
        appendDiagnostic(std::string("SET_SURFACE_FAILURE ") + e.what());
        return false;
    }
}
ANativeWindow* SessionEngine::createRawReader(uint64_t generation, uint32_t width, uint32_t height,
                                              rawrcam::geometry::RawPixelFormat format, uint64_t usage) {
    // Small readers get the deeper realtime reader and ingress queue (imaging/FrameLimits.h); the queue follows the
    // reader, so a reader of the usual 6 keeps the usual single waiting frame.
    std::size_t maxImages =
        imaging::realtimeRawReaderMaxImages(profileMaxImages_, std::uint64_t(width) * height * 2u);
    // Rawr 17U fork, for an A/B on the 17U: `adb shell setprop debug.rawr.deep_ingress 0` keeps the usual reader
    // (6 images, one waiting frame) where Ed's #149 would deepen it. Read when the reader is created (lens switch or
    // app start). A lens profile's own buffer count still wins.
    char deep[PROP_VALUE_MAX] = {};
    if (!profileMaxImages_ && __system_property_get("debug.rawr.deep_ingress", deep) > 0 && deep[0] == '0')
        maxImages = imaging::kRawReaderMaxImages;
    std::size_t ingressImages = imaging::ingressImageCapacity(maxImages);
    // Rawr 17U fork: the LOFIC lens's pairer keeps 3 images waiting for their late results (FrameSubmitCoordinator
    // trimPairer) instead of 1; the ingress queue gives up the 2 extra so the reader keeps its lease of headroom.
    if (realtime_.coordinator().packed14() && !profileMaxImages_) {
        const std::size_t reserved = imaging::kRealtimeFramesInFlight + 3u + 1u;
        ingressImages = maxImages > reserved ? std::max<std::size_t>(1u, maxImages - reserved) : 1u;
        SESSION_LOGI("RAW_READER_LOFIC_PAIRING maxImages=%zu ingress=%zu pairer=3", maxImages, ingressImages);
    }
    ingressQueue_.setMaxImages(ingressImages);
    slotIngressImages_[activeIngressSlot_] = ingressImages;
    return rawFrameIngress().create(generation, width, height, format, usage, uint32_t(maxImages));
}

// Whether the allocator takes a RAW buffer of this size with the given usage plus what the camera adds.
static bool rawReaderUsageSupported(uint32_t width, uint32_t height, rawrcam::geometry::RawPixelFormat format,
                                    uint64_t usage) {
    constexpr uint32_t kHalPixelFormatRaw16 = 0x20;
    constexpr uint32_t kHalPixelFormatRaw10 = 0x25;
    constexpr uint64_t kCameraWrite = 1ull << 17;  // GRALLOC_USAGE_HW_CAMERA_WRITE
    AHardwareBuffer_Desc desc{};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = format == rawrcam::geometry::RawPixelFormat::Raw10 ? kHalPixelFormatRaw10 : kHalPixelFormatRaw16;
    desc.usage = usage | kCameraWrite;
    return AHardwareBuffer_isSupported(&desc) != 0;
}

ANativeWindow* SessionEngine::createRawInputWindow(uint64_t generation, uint32_t width, uint32_t height,
                                                   rawrcam::geometry::RawPixelFormat format) {
    try {
        destroyRawInputInternal();
        if (!realtime_.configured() || generation != realtime_.generation() || width != realtime_.rawWidth() ||
            height != realtime_.rawHeight()) {
            throw std::runtime_error("RAW input window geometry/generation mismatch");
        }

        if (!realtime_.importer()) {
            throw std::runtime_error("RAW AHB importer is unavailable");
        }

        // The lens profile fixes the reader usage (vivo full-size modes configure
        // only with GPU_DATA_BUFFER or no usage): the GPU reads the camera buffer
        // through the buffer import, never the R16 image import.
        if (profileReaderUsage_) {
            realtime_.coordinator().latchRaw16BufferIngress();
            std::ostringstream out;
            out << "RAW_READER_PROFILE_USAGE format=" << rawrcam::geometry::rawPixelFormatName(format) << " usage=0x"
                << std::hex << *profileReaderUsage_;
            SESSION_LOGI("%s", out.str().c_str());
            appendDiagnostic(out.str());
            uint64_t usage = *profileReaderUsage_;
            // A fixed usage the lens allows to give way: a silent reader already demoted the ladder, or the
            // allocator will not take the usage at all.
            const char* fallbackReason = nullptr;
            if (profileReaderDemote_ && rawReaderUsage_.cpuOnly()) fallbackReason = "demoted";
            else if (profileReaderProbe_ && !rawReaderUsageSupported(width, height, format, usage))
                fallbackReason = "unsupported";
            if (fallbackReason) {
                usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
                const std::string line = std::string("RAW_READER_PROFILE_USAGE_FALLBACK reason=") + fallbackReason +
                                         " usage=0x3";
                SESSION_LOGI("%s", line.c_str());
                appendDiagnostic(line);
            }
            return createRawReader(generation, width, height, format, usage);
        }

        // A GPU-usage reader never delivered a frame on this HAL: request CPU
        // read only. The GPU then reads the camera buffer through the buffer
        // import (copy/unpack), never the R16 image import that needs GPU usage.
        if (rawReaderUsage_.cpuOnly() && realtime_.coordinator().diagnosticMode() == 0u) {
            realtime_.coordinator().latchRaw16BufferIngress();
            const std::string line = std::string("RAW_READER_CPU_ONLY_USAGE format=") +
                                     rawrcam::geometry::rawPixelFormatName(format) + " reason=gpu_usage_starved";
            SESSION_LOGI("%s", line.c_str());
            appendDiagnostic(line);
            return createRawReader(generation, width, height, format, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
        }

        // RAW10 can't be imported as R16 and a latched CPU ingress never imports
        // at all: request a plain CPU-readable buffer so the HAL doesn't pick a
        // GPU-private (compressed) layout the CPU copy can't read.
        if (format == rawrcam::geometry::RawPixelFormat::Raw10 || realtime_.coordinator().cpuIngressRequired()) {
            std::ostringstream out;
            out << "RAW_READER_CPU_INGRESS format=" << rawrcam::geometry::rawPixelFormatName(format)
                << " latched=" << (realtime_.coordinator().cpuIngressRequired() ? "true" : "false");
            SESSION_LOGI("%s", out.str().c_str());
            appendDiagnostic(out.str());
            // RAW10 normally goes through the GPU unpack, which reads the AHB
            // as a storage buffer: ask for GPU buffer access too, or the
            // allocation is CPU-only and the GPU sees incoherent data. CPU
            // read stays for the fallback upload.
            uint64_t usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
            if (format == rawrcam::geometry::RawPixelFormat::Raw10 &&
                (!realtime_.coordinator().cpuIngressRequired() || realtime_.coordinator().raw10GlesBridgeWanted())) {
                // The RAW10 GPU unpack imports the AHB as a storage buffer, and so does the GLES bridge that
                // takes over when that import is refused: either way the allocation needs GPU buffer access,
                // or it is CPU-only and the GPU sees incoherent data. CPU read stays for the fallback.
                // Grallocs before 4.1 refuse GPU_DATA_BUFFER on RAW10 too (Galaxy S23 Ultra,
                // SM8550: "non-BLOB pixel format with GPU_DATA_BUFFER usage is not supported prior to gralloc
                // 4.1"). Every request then fails and the ladder demotes ~1 s later with a session restart, on
                // every app launch. Ask the allocator up front, as for RAW16 below, and start CPU-only.
                constexpr uint32_t kHalPixelFormatRaw10 = 0x25;
                constexpr uint64_t kCameraWrite = 1ull << 17;  // GRALLOC_USAGE_HW_CAMERA_WRITE
                AHardwareBuffer_Desc desc{};
                desc.width = width;
                desc.height = height;
                desc.layers = 1;
                desc.format = kHalPixelFormatRaw10;
                desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | kCameraWrite;
                if (realtime_.coordinator().diagnosticMode() == 0u && AHardwareBuffer_isSupported(&desc) == 0) {
                    rawReaderUsage_.demote();
                    realtime_.coordinator().latchRaw16BufferIngress();
                    std::ostringstream probe;
                    probe << "RAW_READER_CPU_ONLY_USAGE format=RAW10 reason=gpu_usage_unallocatable usage=0x" << std::hex
                          << desc.usage;
                    SESSION_LOGI("%s", probe.str().c_str());
                    appendDiagnostic(probe.str());
                    return createRawReader(generation, width, height, format, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
                }
                usage |= AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
            }
            // Rawr 17U fork: the LOFIC lens's packed RAW14 Long is unpacked on the GPU from the camera buffer
            // (FrameSubmitCoordinator, Raw10Unpacker bits 14), which needs GPU buffer access; CPU read stays for the
            // photo's Long (RawFrameIngress) and the CPU fallback.
            if (realtime_.coordinator().packed14() && realtime_.coordinator().diagnosticMode() == 0u) {
                constexpr uint32_t kHalPixelFormatRaw16 = 0x20;
                constexpr uint64_t kCameraWrite = 1ull << 17;  // GRALLOC_USAGE_HW_CAMERA_WRITE
                AHardwareBuffer_Desc desc{};
                desc.width = width;
                desc.height = height;
                desc.layers = 1;
                desc.format = kHalPixelFormatRaw16;
                desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | kCameraWrite;
                if (AHardwareBuffer_isSupported(&desc) != 0) usage |= AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
                SESSION_LOGI("RAW_READER_LOFIC usage=0x%llx", static_cast<unsigned long long>(usage));
            }
            return createRawReader(generation, width, height, format, usage);
        }

        // RAW16 whose image import this driver rejected goes through the GPU
        // buffer copy: request buffer access, plus CPU read for the fallback.
        if (realtime_.coordinator().raw16BufferIngressRequired() && realtime_.coordinator().diagnosticMode() == 0u) {
            // Grallocs before 4.1 (SM8150 / Adreno 640) refuse GPU_DATA_BUFFER on
            // non-BLOB formats: the reader configures, then every request fails.
            constexpr uint32_t kHalPixelFormatRaw16 = 0x20;
            constexpr uint64_t kCameraWrite = 1ull << 17;  // GRALLOC_USAGE_HW_CAMERA_WRITE
            AHardwareBuffer_Desc desc{};
            desc.width = width;
            desc.height = height;
            desc.layers = 1;
            desc.format = kHalPixelFormatRaw16;
            desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | kCameraWrite;
            if (AHardwareBuffer_isSupported(&desc) == 0) {
                rawReaderUsage_.demote();
                std::ostringstream out;
                out << "RAW_READER_CPU_ONLY_USAGE format=RAW16 reason=buffer_usage_unallocatable usage=0x" << std::hex
                    << desc.usage;
                SESSION_LOGI("%s", out.str().c_str());
                appendDiagnostic(out.str());
                return createRawReader(generation, width, height, format, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
            }
            const std::string line = "RAW_READER_GPU_BUFFER_INGRESS format=RAW16";
            SESSION_LOGI("%s", line.c_str());
            appendDiagnostic(line);
            try {
                return createRawReader(generation, width, height, format,
                                               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                                   AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER);
            } catch (const std::exception& e) {
                // The buffer copy then fails per frame and the CPU upload takes over.
                appendDiagnostic(std::string("RAW_READER_GPU_BUFFER_INGRESS_FALLBACK reason=") + e.what());
                return createRawReader(generation, width, height, format,
                                               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
            }
        }

        const uint32_t diagnosticMode = realtime_.coordinator().diagnosticMode();
        const VkImageUsageFlags importedVkUsage = realtime_.coordinator().importedRawUsage();
        uint64_t baselineReaderUsage = realtime_.importer()->requiredHardwareBufferUsage(importedVkUsage);
        // fix53a: COMPUTE sweep modes use a second, TRANSFER_SRC-only import of
        // the same AHB as the full-frame oracle. The reader must therefore be
        // allocated with the union of the AHB usage required by BOTH legal
        // VkImage import contracts. The candidate VkImage remains pure
        // STORAGE|SAMPLED; this only makes the independent oracle import legal.
        if (diagnosticMode == 13u || diagnosticMode == 14u) {
            baselineReaderUsage |= realtime_.importer()->requiredHardwareBufferUsage(VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        }
        const bool zeroCopySweep = diagnosticMode >= 11u && diagnosticMode <= 15u;

        // Some grallocs (MT6878 / Mali-G615) refuse RAW16 with the GPU usage
        // Vulkan asks for: the session runs but every request fails. Ask the
        // allocator up front with the bits the camera adds, and go straight to
        // the CPU-read reader the ladder would otherwise reach seconds later.
        if (diagnosticMode == 0u && format == rawrcam::geometry::RawPixelFormat::Raw16) {
            constexpr uint32_t kHalPixelFormatRaw16 = 0x20;
            constexpr uint64_t kCameraWrite = 1ull << 17;  // GRALLOC_USAGE_HW_CAMERA_WRITE
            AHardwareBuffer_Desc desc{};
            desc.width = width;
            desc.height = height;
            desc.layers = 1;
            desc.format = kHalPixelFormatRaw16;
            desc.usage = baselineReaderUsage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | kCameraWrite;
            if (AHardwareBuffer_isSupported(&desc) == 0) {
                rawReaderUsage_.demote();
                realtime_.coordinator().latchRaw16BufferIngress();
                std::ostringstream out;
                out << "RAW_READER_CPU_ONLY_USAGE format=RAW16 reason=gpu_usage_unallocatable usage=0x" << std::hex
                    << desc.usage;
                SESSION_LOGI("%s", out.str().c_str());
                appendDiagnostic(out.str());
                return createRawReader(generation, width, height, format, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
            }
        }
        const bool sweepCpuReader = diagnosticMode == 11u || diagnosticMode == 13u || diagnosticMode == 15u;
        const bool cpuReadableRawRequested =
            zeroCopySweep ? sweepCpuReader : (capture_.single().rawSnapshotConfigured() || rawCpuCopyProbe_.enabled());

        if (zeroCopySweep) {
            std::ostringstream out;
            out << "RAW_ZERO_COPY_SWEEP_CONFIG mode=" << diagnosticMode
                << " readerCpu=" << (sweepCpuReader ? "yes" : "no") << " importedVkUsage="
                << ((diagnosticMode == 11u || diagnosticMode == 12u || diagnosticMode == 15u) ? "MIXED" : "COMPUTE");
            appendDiagnostic(out.str());
        }

        if (cpuReadableRawRequested) {
            const uint64_t cpuReaderUsage = baselineReaderUsage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
            {
                std::ostringstream out;
                out << "RAW_STILL_CAPTURE_READER_USAGE baseline=0x" << std::hex << baselineReaderUsage
                    << " requested=0x" << cpuReaderUsage
                    << " reason=" << (zeroCopySweep ? "zero_copy_sweep_cpu_reader" : "one_shot_cpu_snapshot");
                appendDiagnostic(out.str());
            }
            try {
                return createRawReader(generation, width, height, format, cpuReaderUsage);
            } catch (const std::exception& e) {
                if (zeroCopySweep) {
                    appendDiagnostic(std::string("RAW_ZERO_COPY_SWEEP_READER_FAILURE reason=") + e.what());
                    throw;
                }
                appendDiagnostic(std::string("RAW_STILL_CAPTURE_READER_USAGE_FALLBACK reason=") + e.what());
                capture_.single().disableRawSnapshot("cpu_readable_reader_configuration_failed");
                rawCpuCopyProbe_.disable("cpu_readable_reader_configuration_failed");
                return createRawReader(generation, width, height, format, baselineReaderUsage);
            }
        }

        return createRawReader(generation, width, height, format, baselineReaderUsage);
    } catch (const std::exception& e) {
        SESSION_LOGE("createRawInputWindow failed: %s", e.what());
        appendDiagnostic(std::string("RAW_READER_FAILURE ") + e.what());
        destroyRawInputInternal();
        return nullptr;
    }
}
void SessionEngine::destroyRawInput() {
    capture_.single().cancelPendingDngBeforeIngressDestroy();

    const bool preserveDetachedStill = hqStillDetachedWorkActive();
    if (!preserveDetachedStill) {
        capture_.single().resetHqProcessing();
        if (vulkanContext_.device()) vulkanContext_.waitIdle();
        realtime_.coordinator().releaseCompletedSlots(true);
    } else {
        appendDiagnostic("STILL_BACKGROUND_CAMERA_INGRESS_RELEASED hqStillPreserved=true");
        realtime_.coordinator().releaseCompletedSlots(false);
    }
    destroyRawInputInternal();
}
void SessionEngine::destroyRawInputInternal() noexcept {
    realtime_.coordinator().clearPairing();
    rawFrameIngress().destroy();
}
bool SessionEngine::hqStillDetachedWorkActive() const noexcept { return capture_.detachedWorkActive(); }
void SessionEngine::detachPresentationSurface() noexcept {
    if (vulkanContext_.device()) {
        vulkanContext_.waitIdle();
    }
    swapchainRenderer_.destroySwapchain();
    // Surface retirement already follows Camera2 retirement and the GPU idle
    // wait above. A detached still defers this entire function until done.
    // Keep multiframe lifecycle outside this single-frame optimization.
    if (!hqStillDetachedWorkActive() && !capture_.multiframe().experimentalMultiframeEnabled()) {
        try {
            realtime_.coordinator().releaseCompletedSlots(true);
            realtime_.releaseIdlePreviewResources();
            ingressQueue_.setLowPowerIdle(true);
            appendDiagnostic("PREVIEW_BACKGROUND_RESOURCES_RELEASED");
        } catch (const std::exception& error) {
            // Detachment is noexcept. Device loss must not turn this optional
            // memory release into an exception escaping the lifecycle path.
            SESSION_LOGE("Background preview release deferred: %s", error.what());
        }
    }
    presentationSurface_.reset();
    deferredSurfaceDetach_ = false;
}
void SessionEngine::finalizeDeferredSurfaceDetach() {
    if (!deferredSurfaceDetach_ || hqStillDetachedWorkActive()) return;
    appendDiagnostic("STILL_BACKGROUND_SURFACE_DETACH_FINALIZED hq_still_complete=true");
    detachPresentationSurface();
}
void SessionEngine::recreateSwapchainAfterOutOfDate() {
    if (!presentationSurface_.handle() || !presentationSurface_.window()) return;
    // Swapchain recovery is presentation-only. Never cancel independent
    // Demosaic/render/JPEG work to make presentation resources reusable.
    if (vulkanContext_.device()) {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        vkCheck(vkQueueWaitIdle(vulkanContext_.queue()), "vkQueueWaitIdle swapchain recovery");
    }
    swapchainRenderer_.createSwapchain(presentationSurface_.handle(), presentationSurface_.window());
}
}  // namespace rawrcam::session
