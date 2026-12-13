#include "pipeline/PreviewLookController.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "diagnostics/logging/FrameAuditWriter.h"
#include "diagnostics/logging/NativeLog.h"
#include "diagnostics/timing/GpuTimingTracker.h"
#include "film_develop.h"
#include "film_diffusion.h"
#include "film_dir.h"
#include "film_exposure.h"
#include "film_grain.h"
#include "film_halation.h"
#include "film_input.h"
#include "film_output.h"
#include "film_output_half.h"
#include "film_printscan.h"
#include "film_scanner.h"
#include "imaging/FrameLimits.h"
#include "metadata/MetadataDiagnostics.h"
#include "raw_preview/RawPreview.hpp"
#include "tonemap.h"
#include "tonemap/ColorRenderProfile.h"
#include "tonemap/ImportedLutProfileStore.h"
#include "tonemap/TonemapEngine.h"
#include "vulkan/RawAhbImporter.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDispatch.h"
namespace rawrcam::pipeline {
namespace {
#define SESSION_LOGI(...) LOGI(__VA_ARGS__)
#define SESSION_LOGE(...) LOGE(__VA_ARGS__)
void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
}
}  // namespace
namespace {
// Quarter-res film arena, quantized up to a 16px grid: viewfinder geometry
// routinely flickers by a few px during startup/resume; without slack every
// flicker triggers a full ~800ms engine rebuild.
constexpr uint32_t kFilmArenaQuantum = 16u;
uint32_t filmArenaDim(uint32_t previewDim) noexcept {
    const uint32_t q = std::max(1u, previewDim / 2u);
    return ((q + kFilmArenaQuantum - 1u) / kFilmArenaQuantum) * kFilmArenaQuantum;
}
}  // namespace

PreviewLookController::PreviewLookController(vulkan::VulkanContext& context, std::mutex& transitionMutex,
                                             std::mutex& queueMutex, std::string filesDir, Diagnostic diagnostic,
                                             Publish publish,
                                             std::function<void(const tonemap::TonemapParams&)> publishTone,
                                             std::function<void(uint32_t)> publishDivisor)
    : vulkanContext_(context),
      transitionMutex_(transitionMutex),
      queueSubmitMutex_(queueMutex),
      filesDir_(std::move(filesDir)),
      diagnostic_(std::move(diagnostic)),
      publish_(std::move(publish)),
      publishTone_(std::move(publishTone)),
      publishDivisor_(std::move(publishDivisor)) {}
PreviewLookController::~PreviewLookController() {
    stop();
    clearFilmCache();
}
void PreviewLookController::start() {
    filmBuildThread_ = std::thread([this] { filmBuildLoop(); });
}
void PreviewLookController::stop() {
    filmBuildStop_.store(true);
    filmBuildCv_.notify_all();
    if (filmBuildThread_.joinable()) filmBuildThread_.join();
}
std::shared_ptr<spektrafilm_native::SpektraFilm> PreviewLookController::acquireFilm() const {
    std::lock_guard<std::mutex> lock(filmMutex_);
    return film_;
}
PreviewLookController::FilmCompare PreviewLookController::acquireCompare() const {
    std::lock_guard<std::mutex> lock(filmMutex_);
    if (!compareActive_ || !compare_.engine) return {};
    return {compare_.engine, compareLook_, compareMode_};
}

void PreviewLookController::installCompareFilm(PreparedFilm prepared) {
    PreparedFilm outgoing{};
    {
        std::lock_guard<std::mutex> lock(filmMutex_);
        outgoing = std::move(compare_);
        compare_ = std::move(prepared);
    }
    if (outgoing.engine) stashFilm(std::move(outgoing));
    SESSION_LOGI("FILM_COMPARE_READY film=%d paper=%d", compare_.look.film, compare_.look.paper);
}

void PreviewLookController::setFilmCompare(const spektrafilm_native::FilmLook* look, int mode) {
    std::lock_guard<std::mutex> lock(transitionMutex_);
    ++compareGeneration_;
    if (!look) {
        PreparedFilm outgoing{};
        {
            std::lock_guard<std::mutex> filmLock(filmMutex_);
            compareActive_ = false;
            outgoing = std::move(compare_);
            compare_ = {};
        }
        // Kept alive by the cache (a frame in flight may still hold it); the next tap of that card swaps at once.
        if (outgoing.engine) stashFilm(std::move(outgoing));
        SESSION_LOGI("FILM_COMPARE_END");
        return;
    }
    if (!requestedFilmEnabled_ || videoSuppressed_ || !canPrepareFilm() || !film_) {
        SESSION_LOGI("FILM_COMPARE_SKIP film=%d enabled=%d video=%d canPrepare=%d engine=%d", look->film,
                     requestedFilmEnabled_ ? 1 : 0, videoSuppressed_ ? 1 : 0, canPrepareFilm() ? 1 : 0, film_ ? 1 : 0);
        return;
    }
    {
        std::lock_guard<std::mutex> filmLock(filmMutex_);
        compareLook_ = *look;
        compareActive_ = true;
        compareMode_ = mode;
    }
    SESSION_LOGI("FILM_COMPARE_BEGIN film=%d paper=%d mode=%d grain=%d/%.2f halation=%d/%.2f", look->film, look->paper,
                 mode, look->grainEnabled ? 1 : 0, look->grainAmount, look->halationEnabled ? 1 : 0,
                 look->halationAmount);
    if (compare_.engine && sameBakedFilm(compare_.look, *look) && preparedFilmFits(compare_)) return;
    if (auto cached = takeCachedFilm(*look)) {
        SESSION_LOGI("FILM_COMPARE_CACHE_HIT film=%d paper=%d", look->film, look->paper);
        installCompareFilm(std::move(*cached));
        return;
    }
    {
        std::lock_guard<std::mutex> buildLock(filmBuildMutex_);
        pendingCompareBuild_ = FilmBuildRequest{*look, previewWidth_, previewHeight_, compareGeneration_};
    }
    filmBuildCv_.notify_one();
}
void PreviewLookController::configureGeometry(uint32_t width, uint32_t height) {
    ++filmBuildGeneration_;
    previewWidth_ = width;
    previewHeight_ = height;
    if (filmEnabled_ && filmHaveLook_) {
        const uint32_t quarterW = filmArenaDim(previewWidth_);
        const uint32_t quarterH = filmArenaDim(previewHeight_);
        if (!film_ || quarterW > filmArenaW_ || quarterH > filmArenaH_) {
            try {
                SESSION_LOGI("FILM_SIM_RECREATE reason=%s arena=%ux%u->%ux%u", !film_ ? "missing" : "arena-growth",
                             filmArenaW_, filmArenaH_, quarterW, quarterH);
                createFilm();
                filmArenaW_ = quarterW;
                filmArenaH_ = quarterH;
            } catch (const std::exception& e) {
                filmEnabled_ = false;
                {
                    std::lock_guard<std::mutex> filmLock(filmMutex_);
                    film_.reset();
                }
                emit(std::string("FILM_SIM_CONFIGURE_FAILURE error=") + e.what());
            }
        }
    }
}
void PreviewLookController::clearProcessing(bool teardownFilm) {
    ++filmBuildGeneration_;
    tonemap_.reset();
    if (teardownFilm) {
        clearFilmCache();
        std::lock_guard<std::mutex> lock(filmMutex_);
        film_.reset();
        compare_ = {};
        compareActive_ = false;
        filmArenaW_ = filmArenaH_ = 0;
    }
}
bool PreviewLookController::selectProfile(tonemap_integration::ColorRenderProfile profile,
                                          std::string importedProfileId) {
    if (profile == colorRenderProfile_ && importedProfileId == importedLutProfileId_ &&
        profile == tonemap_integration::ColorRenderProfile::RawrBase)
        return true;
    colorRenderProfile_ = profile;
    tonemap_integration::applyRenderProfile(profile, tonemapParams_);
    publishTone_(tonemapParams_);
    importedLutProfileId_ = std::move(importedProfileId);
    if (!tonemap_ || !vulkanContext_.device()) return true;
    try {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        vkCheck(vkQueueWaitIdle(vulkanContext_.queue()), "vkQueueWaitIdle color render change");
        tonemap_.reset();
        createTone();
        return true;
    } catch (const std::exception& e) {
        emit(std::string("COLOR_RENDER_PROFILE_CHANGE_FAIL error=") + e.what());
        return false;
    }
}
void PreviewLookController::suppressForVideo(bool suppressed) {
    if (videoSuppressed_ == suppressed) return;
    videoSuppressed_ = suppressed;
    ++filmBuildGeneration_;
    if (suppressed) {
        publish_(false, filmLook_);
        applyFilmSimState(false, filmLook_);
        return;
    }
    if (requestedFilmEnabled_ && canPrepareFilm() && needsFilmRebuild(filmLook_)) {
        scheduleFilmBuildLocked();
        return;
    }
    publish_(requestedFilmEnabled_, filmLook_);
    applyFilmSimState(requestedFilmEnabled_, filmLook_);
}
void PreviewLookController::createTone() {
    auto renderLut =
        rawrcam::tonemap_integration::loadRenderTransformLut(colorRenderProfile_, filesDir_, importedLutProfileId_);
    tonemap::TonemapCreateInfo toneCreate{};
    toneCreate.context.physicalDevice = vulkanContext_.physicalDevice();
    toneCreate.context.device = vulkanContext_.device();
    toneCreate.shaderSpirv = reinterpret_cast<const uint32_t*>(tonemap_spv);
    toneCreate.shaderSpirvBytes = tonemap_spv_size;
    // tonemap.comp's default local size (no LOCAL_X/LOCAL_Y flags in the embed).
    toneCreate.workgroupSizeX = 8;
    toneCreate.workgroupSizeY = 16;
    // One pipeline per render path, built on its first use: the unused paths cost ~2x (Adreno 840).
    toneCreate.specializeRenderPath = true;
    toneCreate.maxFramesInFlight = rawrcam::imaging::kRealtimeFramesInFlight;
    toneCreate.lutChain = renderLut ? &*renderLut : nullptr;
    tonemap_ = std::make_unique<tonemap::TonemapEngine>(toneCreate);
    emit(std::string("PREVIEW_COLOR_RENDER_PROFILE profile=") +
         rawrcam::tonemap_integration::colorRenderProfileName(colorRenderProfile_) +
         " lutStages=" + std::to_string(renderLut ? renderLut->stages.size() : 0));
}

bool PreviewLookController::canPrepareFilm() const noexcept {
    return assetManager_ && previewWidth_ && previewHeight_ && vulkanContext_.device();
}

bool PreviewLookController::sameBakedFilm(const spektrafilm_native::FilmLook& a,
                                          const spektrafilm_native::FilmLook& b) noexcept {
    return a.film == b.film && a.paper == b.paper && a.rgbToRawMethod == b.rgbToRawMethod &&
           a.inputColorSpace == b.inputColorSpace && a.outputColorSpace == b.outputColorSpace &&
           a.grainModel == b.grainModel && a.cameraUvFilterEnabled == b.cameraUvFilterEnabled &&
           a.cameraUvCutNm == b.cameraUvCutNm && a.cameraIrFilterEnabled == b.cameraIrFilterEnabled &&
           a.cameraIrCutNm == b.cameraIrCutNm;
}

bool PreviewLookController::needsFilmRebuild(const spektrafilm_native::FilmLook& look) const noexcept {
    return !film_ || !sameBakedFilm(look, filmLookBaked_) || filmArenaDim(previewWidth_) > filmArenaW_ ||
           filmArenaDim(previewHeight_) > filmArenaH_;
}

namespace {
// Rawr 17U fork: engines kept besides the one in use (each holds its quarter-res arena with every effect's
// scratch, so the cache stays small).
constexpr size_t kFilmCacheMax = 2;
}  // namespace

void PreviewLookController::stashFilm(PreparedFilm prepared) {
    if (!prepared.engine) return;
    std::lock_guard<std::mutex> lock(filmCacheMutex_);
    filmCache_.erase(std::remove_if(filmCache_.begin(), filmCache_.end(),
                                    [&](const PreparedFilm& p) { return sameBakedFilm(p.look, prepared.look); }),
                     filmCache_.end());
    filmCache_.insert(filmCache_.begin(), std::move(prepared));
    if (filmCache_.size() > kFilmCacheMax) filmCache_.resize(kFilmCacheMax);
}

std::optional<PreviewLookController::PreparedFilm> PreviewLookController::takeCachedFilm(
    const spektrafilm_native::FilmLook& look) {
    std::lock_guard<std::mutex> lock(filmCacheMutex_);
    for (auto it = filmCache_.begin(); it != filmCache_.end(); ++it) {
        if (sameBakedFilm(it->look, look) && preparedFilmFits(*it)) {
            PreparedFilm found = std::move(*it);
            filmCache_.erase(it);
            return found;
        }
    }
    return std::nullopt;
}

void PreviewLookController::clearFilmCache() {
    std::vector<PreparedFilm> dropped;
    {
        std::lock_guard<std::mutex> lock(filmCacheMutex_);
        dropped.swap(filmCache_);
    }
    if (dropped.empty() || !vulkanContext_.device()) return;
    // A cached engine was used by frames before it was swapped out; let the queue drain before freeing it.
    std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
    vkQueueWaitIdle(vulkanContext_.queue());
}

std::shared_ptr<spektrafilm_native::SpektraFilm> PreviewLookController::createVideoFilm(
    const spektrafilm_native::FilmLook& look, uint32_t width, uint32_t height) const {
    return prepareFilm(look, width, height, true).engine;
}

PreviewLookController::PreparedFilm PreviewLookController::prepareFilm(const spektrafilm_native::FilmLook& look,
                                                                       uint32_t width, uint32_t height,
                                                                       bool fullFrameArena) const {
    // Rawr 17U fork: a video engine's arena is the whole frame (16 px grid), the viewfinder's half the preview.
    const auto arenaDim = [fullFrameArena](uint32_t d) {
        return fullFrameArena ? ((std::max(1u, d) + kFilmArenaQuantum - 1u) / kFilmArenaQuantum) * kFilmArenaQuantum
                              : filmArenaDim(d);
    };
    SESSION_LOGI("FILM_CREATE_BEGIN arena=%ux%u", arenaDim(width), arenaDim(height));
    if (!assetManager_) {
        throw std::runtime_error("FilmSim: asset manager not set (call setAssetManager first)");
    }
    if (width == 0 || height == 0) {
        throw std::runtime_error("FilmSim: no preview geometry (configure camera first)");
    }
    // RGBA16F blit (half-res linear -> quarter-res film input) must be supported.
    VkFormatProperties linearProps{};
    vkGetPhysicalDeviceFormatProperties(vulkanContext_.physicalDevice(), VK_FORMAT_R16G16B16A16_SFLOAT, &linearProps);
    constexpr auto kBlitBits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((linearProps.optimalTilingFeatures & kBlitBits) != kBlitBits) {
        throw std::runtime_error("FilmSim: RGBA16F blit unsupported on this GPU");
    }
    const auto createT0 = std::chrono::steady_clock::now();
    using AssetPtr = std::unique_ptr<AAsset, decltype(&AAsset_close)>;
    AssetPtr hanatos(AAssetManager_open(assetManager_, "spektrafilm/SpektraHanatos2025Spectra.f32", AASSET_MODE_BUFFER),
                     AAsset_close);
    AssetPtr gamut(
        AAssetManager_open(assetManager_, "spektrafilm/SpektraOutputGamutCompression.f32", AASSET_MODE_BUFFER),
        AAsset_close);
    if (!hanatos || !gamut) {
        throw std::runtime_error("FilmSim: missing APK assets (spektra/*.f32, check noCompress)");
    }
    const auto createT1 = std::chrono::steady_clock::now();
    spektrafilm_native::SpektraFilmCreateInfo filmCreate{};
    filmCreate.context.physicalDevice = vulkanContext_.physicalDevice();
    filmCreate.context.device = vulkanContext_.device();
    filmCreate.queue = vulkanContext_.queue();
    filmCreate.queueFamilyIndex = vulkanContext_.queueFamily();
    filmCreate.maxFramesInFlight = rawrcam::imaging::kRealtimeFramesInFlight;
    filmCreate.maxWidth = arenaDim(width);
    filmCreate.maxHeight = arenaDim(height);
    // Bake with every effect enable forced on (real grain model kept): the
    // preview pre-holds all scratch so on/off toggles and sliders stay
    // instant with no rebuild. Only a grain-model flip reallocates (see
    // bakedChanged). Per-frame record() still honors the live look, running
    // only effects whose buffers exist.
    {
        spektrafilm_native::FilmLook allocLook = look;
        allocLook.grainEnabled = true;
        allocLook.halationEnabled = true;
        allocLook.cameraDiffusionEnabled = true;
        allocLook.printDiffusionEnabled = true;
        allocLook.scannerEnabled = true;
        if (allocLook.dirCouplersAmount <= 0.0f) allocLook.dirCouplersAmount = 0.5f;
        filmCreate.look = allocLook;
    }
    filmCreate.inputSpirv = reinterpret_cast<const uint32_t*>(film_input_spv);
    filmCreate.inputSpirvBytes = film_input_spv_size;
    filmCreate.exposureSpirv = reinterpret_cast<const uint32_t*>(film_exposure_spv);
    filmCreate.exposureSpirvBytes = film_exposure_spv_size;
    filmCreate.developSpirv = reinterpret_cast<const uint32_t*>(film_develop_spv);
    filmCreate.developSpirvBytes = film_develop_spv_size;
    filmCreate.grainSpirv = reinterpret_cast<const uint32_t*>(film_grain_spv);
    filmCreate.grainSpirvBytes = film_grain_spv_size;
    filmCreate.dirSpirv = reinterpret_cast<const uint32_t*>(film_dir_spv);
    filmCreate.dirSpirvBytes = film_dir_spv_size;
    filmCreate.halationSpirv = reinterpret_cast<const uint32_t*>(film_halation_spv);
    filmCreate.halationSpirvBytes = film_halation_spv_size;
    filmCreate.diffusionSpirv = reinterpret_cast<const uint32_t*>(film_diffusion_spv);
    filmCreate.diffusionSpirvBytes = film_diffusion_spv_size;
    filmCreate.scannerSpirv = reinterpret_cast<const uint32_t*>(film_scanner_spv);
    filmCreate.scannerSpirvBytes = film_scanner_spv_size;
    filmCreate.printScanSpirv = reinterpret_cast<const uint32_t*>(film_printscan_spv);
    filmCreate.printScanSpirvBytes = film_printscan_spv_size;
    filmCreate.outputSpirv = reinterpret_cast<const uint32_t*>(film_output_spv);
    filmCreate.outputSpirvBytes = film_output_spv_size;
    filmCreate.hdrOutputSpirv = reinterpret_cast<const uint32_t*>(film_output_half_spv);
    filmCreate.hdrOutputSpirvBytes = film_output_half_spv_size;
    filmCreate.hanatosSpectra = reinterpret_cast<const float*>(AAsset_getBuffer(hanatos.get()));
    filmCreate.hanatosSpectraFloats = (size_t)AAsset_getLength64(hanatos.get()) / sizeof(float);
    filmCreate.gamutCompression = reinterpret_cast<const float*>(AAsset_getBuffer(gamut.get()));
    filmCreate.gamutCompressionFloats = (size_t)AAsset_getLength64(gamut.get()) / sizeof(float);
    PreparedFilm prepared{std::make_shared<spektrafilm_native::SpektraFilm>(filmCreate), look, filmCreate.maxWidth,
                          filmCreate.maxHeight};
    const auto createT2 = std::chrono::steady_clock::now();
    SESSION_LOGI("FILM_SIM_CREATE_MS assets=%lld ctor=%lld total=%lld film=%d paper=%d method=%d arena=%ux%u",
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(createT1 - createT0).count(),
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(createT2 - createT1).count(),
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(createT2 - createT0).count(),
                 look.film, look.paper, look.rgbToRawMethod, prepared.arenaWidth, prepared.arenaHeight);
    return prepared;
}

bool PreviewLookController::preparedFilmFits(const PreparedFilm& prepared) const noexcept {
    return prepared.arenaWidth >= filmArenaDim(previewWidth_) && prepared.arenaHeight >= filmArenaDim(previewHeight_);
}

void PreviewLookController::installPreparedFilm(PreparedFilm prepared) {
    // The old engine's buffers may still be in flight after record() returns.
    // Constructing the replacement happened off the frame lock; wait only
    // for the final handoff, then publish the new shared engine.
    {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        vkCheck(vkQueueWaitIdle(vulkanContext_.queue()), "vkQueueWaitIdle film handoff");
    }
    PreparedFilm outgoing{};
    {
        std::lock_guard<std::mutex> filmLock(filmMutex_);
        outgoing.engine = std::move(film_);
        film_ = std::move(prepared.engine);
    }
    // Rawr 17U fork: the engine going out is kept for a quick way back (stashFilm).
    if (outgoing.engine && filmArenaW_ && filmArenaH_) {
        outgoing.look = filmLookBaked_;
        outgoing.arenaWidth = filmArenaW_;
        outgoing.arenaHeight = filmArenaH_;
        stashFilm(std::move(outgoing));
    }
    filmLookBaked_ = prepared.look;
    filmArenaW_ = prepared.arenaWidth;
    filmArenaH_ = prepared.arenaHeight;
    emit("FILM_SIM_CREATED film=" + std::to_string(filmLookBaked_.film) +
         " paper=" + std::to_string(filmLookBaked_.paper));
    SESSION_LOGI("FILM_SIM_CREATED film=%d paper=%d method=%d", filmLookBaked_.film, filmLookBaked_.paper,
                 filmLookBaked_.rgbToRawMethod);
}

void PreviewLookController::createFilm() {
    installPreparedFilm(prepareFilm(filmLookBaked_, previewWidth_, previewHeight_));
}

bool PreviewLookController::applyFilmSimState(bool enabled, const spektrafilm_native::FilmLook& bakedLook,
                                              bool isLookUpdate) {
    try {
        const bool bakedChanged = needsFilmRebuild(bakedLook);
        filmEnabled_ = enabled;
        if (isLookUpdate) filmHaveLook_ = true;
        // The enable call carries a complete look (engine-stored): latch it
        // so a pre-device enable still builds at session configure.
        if (enabled) filmHaveLook_ = true;
        // Pre-configure latch (the initial settings sync now lands here via
        // the start-gate, before any geometry exists): keep the latched
        // state and let configure create the engine. Must NOT clear
        // filmEnabled_ here — treating it as failure would leave film
        // silently off for the whole session.
        if (previewWidth_ == 0 || previewHeight_ == 0 || !vulkanContext_.device()) {
            if (!film_) filmLookBaked_ = bakedLook;
            return true;
        }
        if (!enabled) {
            // FrameSubmitCoordinator switches to tonemap on the next frame.
            // Keep the prepared engine and its arena for a later enable;
            // retiring them here stalls the queue and makes every toggle
            // rebuild all tables, pipelines and scratch images.
            emit("FILM_SIM_DISABLED");
            SESSION_LOGI("FILM_SIM_DISABLED");
            return true;
        }
        // An enable call carries the engine's current look (always complete),
        // so it must not depend on filmHaveLook_: a look that arrived before
        // the first enable was dropped by the engine gate, and requiring the
        // latch here would no-op the enable forever (startup race).
        if ((filmHaveLook_ || enabled) && bakedChanged && vulkanContext_.device()) {
            SESSION_LOGI("FILM_SIM_RECREATE reason=%s film=%d paper=%d", film_ ? "baked-change" : "missing",
                         bakedLook.film, bakedLook.paper);
            installPreparedFilm(prepareFilm(bakedLook, previewWidth_, previewHeight_));
        }
        return true;
    } catch (const std::exception& e) {
        filmEnabled_ = false;
        {
            std::lock_guard<std::mutex> filmLock(filmMutex_);
            film_.reset();
        }
        filmArenaW_ = 0;
        filmArenaH_ = 0;
        emit(std::string("FILM_SIM_FAILURE error=") + e.what());
        SESSION_LOGE("FILM_SIM_FAILURE error=%s", e.what());
        return false;
    }
}

std::optional<tonemap::lut::LutChain> PreviewLookController::videoRenderLut() const {
    return rawrcam::tonemap_integration::loadRenderTransformLut(colorRenderProfile_, filesDir_, importedLutProfileId_);
}

void PreviewLookController::setFilmSimEnabled(bool enabled) {
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "FILM_SIM_SET enabled=%d", (int)enabled);
    std::lock_guard<std::mutex> lock(transitionMutex_);
    requestedFilmEnabled_ = enabled;
    ++filmBuildGeneration_;
    if (videoSuppressed_) {
        emit("FILM_SIM_DEFERRED_DURING_VIDEO");
        return;
    }
    if (enabled && canPrepareFilm() && needsFilmRebuild(filmLook_)) {
        // Keep tonemap running until the first engine is prepared. A prepared
        // engine from a previous on/off cycle takes the immediate path below.
        publish_(false, filmLook_);
        applyFilmSimState(false, filmLook_);
        scheduleFilmBuildLocked();
        return;
    }
    publish_(enabled, filmLook_);
    if (!applyFilmSimState(enabled, filmLook_)) {
        emit("FILM_SIM enable rejected (see FILM_SIM_FAILURE)");
    }
}

void PreviewLookController::setViewfinderDivisor(uint32_t divisor) {
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "VIEWFINDER_DIVISOR divisor=%u", divisor);
    std::lock_guard<std::mutex> lock(transitionMutex_);
    publishDivisor_(divisor);
}

void PreviewLookController::setFilmSimLook(const spektrafilm_native::FilmLook& look) {
    std::lock_guard<std::mutex> lock(transitionMutex_);
    filmLook_ = look;
    ++filmBuildGeneration_;
    if (videoSuppressed_) return;
    if (requestedFilmEnabled_ && canPrepareFilm() && needsFilmRebuild(look)) {
        // Rawr 17U fork: a recently used engine for this stock swaps in at once.
        if (film_ && filmArenaDim(previewWidth_) <= filmArenaW_ && filmArenaDim(previewHeight_) <= filmArenaH_) {
            if (auto cached = takeCachedFilm(look)) {
                try {
                    installPreparedFilm(std::move(*cached));
                    SESSION_LOGI("FILM_SIM_CACHE_HIT film=%d paper=%d", look.film, look.paper);
                    publish_(true, look);
                    if (!applyFilmSimState(true, look, /*isLookUpdate=*/true))
                        emit("FILM_SIM look rejected (see FILM_SIM_FAILURE)");
                    return;
                } catch (const std::exception& e) {
                    emit(std::string("FILM_SIM_CACHE_FAILURE error=") + e.what());
                }
            }
        }
        // The recorder retains the last compatible look and engine while a
        // new baked stock/paper/method is prepared on the film worker.
        scheduleFilmBuildLocked();
        return;
    }
    publish_(requestedFilmEnabled_, look);
    if (requestedFilmEnabled_ && !applyFilmSimState(true, look, /*isLookUpdate=*/true)) {
        emit("FILM_SIM look rejected (see FILM_SIM_FAILURE)");
    }
}

void PreviewLookController::scheduleFilmBuildLocked() {
    if (filmBuildStop_.load() || !canPrepareFilm()) return;
    {
        std::lock_guard<std::mutex> lock(filmBuildMutex_);
        pendingFilmBuild_ = FilmBuildRequest{filmLook_, previewWidth_, previewHeight_, filmBuildGeneration_};
    }
    filmBuildCv_.notify_one();
}

void PreviewLookController::filmBuildLoop() {
    for (;;) {
        FilmBuildRequest request{};
        bool compareBuild = false;
        {
            std::unique_lock<std::mutex> lock(filmBuildMutex_);
            filmBuildCv_.wait(lock, [this] {
                return filmBuildStop_.load() || pendingFilmBuild_.has_value() || pendingCompareBuild_.has_value();
            });
            if (filmBuildStop_.load()) return;
            // The look in use first; then the held card's compare engine (Rawr 17U fork).
            if (pendingFilmBuild_) {
                request = *pendingFilmBuild_;
                pendingFilmBuild_.reset();
            } else {
                request = *pendingCompareBuild_;
                pendingCompareBuild_.reset();
                compareBuild = true;
            }
        }
        if (compareBuild) {
            try {
                auto prepared = prepareFilm(request.look, request.width, request.height);
                std::lock_guard<std::mutex> lock(transitionMutex_);
                if (filmBuildStop_.load()) continue;
                if (request.generation == compareGeneration_ && compareActive_ && preparedFilmFits(prepared)) {
                    installCompareFilm(std::move(prepared));
                } else if (film_ && preparedFilmFits(prepared)) {
                    stashFilm(std::move(prepared));  // let go before it was ready: kept for the next tap
                }
            } catch (const std::exception& e) {
                emit(std::string("FILM_COMPARE_PREPARE_FAILURE error=") + e.what());
            }
            continue;
        }
        try {
            auto prepared = prepareFilm(request.look, request.width, request.height);
            std::lock_guard<std::mutex> lock(transitionMutex_);
            if (filmBuildStop_.load()) continue;
            if (request.generation != filmBuildGeneration_) {
                // Rawr 17U fork: overtaken by a newer look, but kept - the user may come back to it.
                // Only while a film engine is installed (not after the camera resources were torn down).
                if (film_ && preparedFilmFits(prepared)) stashFilm(std::move(prepared));
                continue;
            }
            if (!preparedFilmFits(prepared)) {
                scheduleFilmBuildLocked();
                continue;
            }
            installPreparedFilm(std::move(prepared));
            if (!applyFilmSimState(requestedFilmEnabled_, filmLook_)) {
                publish_(false, filmLook_);
                emit("FILM_SIM prepared look rejected (see FILM_SIM_FAILURE)");
                continue;
            }
            publish_(requestedFilmEnabled_, filmLook_);
        } catch (const std::exception& e) {
            emit(std::string("FILM_SIM_PREPARE_FAILURE error=") + e.what());
        }
    }
}

void PreviewLookController::setQuickToneNativeValue(int target, float value) {
    if (!std::isfinite(value)) return;
    std::lock_guard<std::mutex> lock(transitionMutex_);
    if (target == 0 && value >= -100.0f && value <= 100.0f)
        tonemapParams_.shadowLiftEV = value;
    else if (target == 1 && value >= -100.0f && value <= 100.0f)
        tonemapParams_.highlightBiasEV = value;
    publishTone_(tonemapParams_);
}

void PreviewLookController::setTonemapParameters(float exposureEV, float blackPointEV, float shadowLiftEV,
                                                 float midtoneLiftEV, float contrast, float whitePointEV,
                                                 float highlightBiasEV, float saturation, float vibrance) {
    const bool finite = std::isfinite(exposureEV) && std::isfinite(blackPointEV) && std::isfinite(shadowLiftEV) &&
                        std::isfinite(midtoneLiftEV) && std::isfinite(contrast) && std::isfinite(whitePointEV) &&
                        std::isfinite(highlightBiasEV) && std::isfinite(saturation) && std::isfinite(vibrance);
    const bool inUiContract = exposureEV >= -5.0f && exposureEV <= 5.0f && blackPointEV >= -100.0f &&
                              blackPointEV <= 100.0f && shadowLiftEV >= -100.0f && shadowLiftEV <= 100.0f &&
                              midtoneLiftEV >= -100.0f && midtoneLiftEV <= 100.0f && contrast >= -100.0f &&
                              contrast <= 100.0f && whitePointEV >= -100.0f && whitePointEV <= 100.0f &&
                              highlightBiasEV >= -100.0f && highlightBiasEV <= 100.0f && saturation >= -100.0f &&
                              saturation <= 100.0f && vibrance >= -100.0f && vibrance <= 100.0f;
    if (!finite || !inUiContract) {
        LOGW("Rejected invalid tonemap control update");
        return;
    }
    std::lock_guard<std::mutex> lock(transitionMutex_);
    tonemapParams_.exposureEV = exposureEV;
    tonemapParams_.blackPointEV = blackPointEV;
    tonemapParams_.shadowLiftEV = shadowLiftEV;
    tonemapParams_.midtoneLiftEV = midtoneLiftEV;
    tonemapParams_.contrast = contrast;
    tonemapParams_.whitePointEV = whitePointEV;
    tonemapParams_.highlightBiasEV = highlightBiasEV;
    tonemapParams_.saturation = saturation;
    tonemapParams_.vibrance = vibrance;
    publishTone_(tonemapParams_);
}

void PreviewLookController::setAgxParameters(const float* values) {
    tonemap::AgxParams agx{};
    if (!tonemap_integration::agxFromControls(values, &agx)) {
        LOGW("Rejected invalid AgX control update");
        return;
    }
    std::lock_guard<std::mutex> lock(transitionMutex_);
    tonemapParams_.agx = agx;
    publishTone_(tonemapParams_);
}
}  // namespace rawrcam::pipeline
