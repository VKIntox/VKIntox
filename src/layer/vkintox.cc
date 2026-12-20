#include "render/device/vulkan_include.hh"
#include "layer/internal.hh"

#include <mutex>
#include <map>
#include <set>
#include <chrono>
#include <thread>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <iostream>
#include <string>
#include <memory>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <sstream>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/stat.h>
#include <signal.h>
#include <setjmp.h>
#include <execinfo.h>
#include <ucontext.h>
#include <limits>

#include "util/util.hh"
#include "input/common/keyboard_input.hh"
#include "input/common/mouse_input.hh"
#include "input/wayland/keyboard_input_wayland.hh"
#include "input/wayland/mouse_input_wayland.hh"
#include "input/wayland/wayland_input_common.hh"
#include "input/common/input_blocker.hh"
#include "input/wayland/wayland_display.hh"

#include "render/device/logical_device.hh"
#include "render/device/vk_handle.hh"
#include "render/swapchain/logical_swapchain.hh"
#include "render/swapchain/swapchain_usage.hh"
#include "layer/pass_log.hh"
#include "layer/hud_protection.hh"

#include "render/command_buffer.hh"
#include "depth/depth_dump.hh"
#include "config/config.hh"
#include "config/config_serializer.hh"
#include "config/settings_manager.hh"
#include "framegen/present.hh"
#include "render/swapchain/fake_swapchain.hh"
#include "render/resources/format.hh"
#include "util/game_focus.hh"
#include "util/logger.hh"

#include "effects/runtime/effect.hh"
#include "effects/runtime/effect_reshade.hh"
#include "effects/runtime/effect_transfer.hh"
#include "overlay/shell/imgui_overlay.hh"
#include "effects/runtime/effect_registry.hh"

// Vulkan platform surface interception signatures used in this translation unit.
// Keep these after project headers to avoid X11 macro collisions in shared headers.
#define VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_XLIB_KHR
#define VK_USE_PLATFORM_XCB_KHR
#include <X11/Xlib.h>
#include <xcb/xcb.h>
#include <wayland-client.h>
#include "vulkan/vulkan_wayland.h"
#include "vulkan/vulkan_xlib.h"
#include "vulkan/vulkan_xcb.h"

#define VKINTOX_LAYER_NAME "VK_LAYER_VKINTOX_post_processing"

#if defined(__GNUC__) && __GNUC__ >= 4
#define VK_SHADE_EXPORT __attribute__((visibility("default")))
#else
#error "Unsupported platform!"
#endif

namespace VKIntox
{

    namespace
    {
        // latched at settings load
        bool g_depthCaptureLatched = false;
        bool g_depthCaptureLatchedValid = false;
    }

    static bool processIsPassthrough();

    // reads the persisted setting once
    void latchDepthCaptureSetting()
    {
        g_depthCaptureLatched = settingsManager.getDepthCapture();
        g_depthCaptureLatchedValid = true;
    }

    // what the hooks ask instead of the live setting; see the latch above
    bool depthCaptureActive()
    {
        if (processIsPassthrough())
            return false;
        if (!g_depthCaptureLatchedValid)
            latchDepthCaptureSetting();
        return g_depthCaptureLatched;
    }

    std::shared_ptr<Config> baseConfig = nullptr;  // Always VKIntox.conf
    std::shared_ptr<Config> config = nullptr;      // Current config (base + overlay)
    EffectRegistry effectRegistry;                   // Single source of truth for effect configs

    static std::once_flag initConfigsOnceFlag;

    // layer book-keeping information, to store dispatch tables by key
    std::unordered_map<void*, InstanceDispatch>                           instanceDispatchMap;
    std::unordered_map<void*, VkInstance>                                 instanceMap;
    std::unordered_map<void*, uint32_t>                                   instanceVersionMap;
    // Physical devices can be shared by instances through the loader; remember
    // which instance enumerated the handle so vkCreateDevice picks the right
    // dispatch table and primary/secondary decision.
    std::unordered_map<void*, void*>                                      physicalDeviceInstanceKey;
    std::unordered_map<void*, std::shared_ptr<LogicalDevice>>             deviceMap;
    std::unordered_map<VkSwapchainKHR, std::shared_ptr<LogicalSwapchain>> swapchainMap;

    // A swapchain whose FG presenter still has a generated frame parked in a
    // tabbed-out compositor cannot be freed: ~FgSwapchain would join a thread
    // stuck inside vkQueuePresentKHR. Keep the logical swapchain (and its real
    // handle) alive and retry at the next create/destroy instead.
    struct DeferredSwapchain
    {
        std::shared_ptr<LogicalSwapchain> swapchain;
        VkAllocationCallbacks allocator{};
        bool hasAllocator = false;
    };
    std::vector<DeferredSwapchain> deferredSwapchains;

    static void retryDeferredSwapchains(VkSwapchainKHR skip = VK_NULL_HANDLE)
    {
        for (auto it = deferredSwapchains.begin(); it != deferredSwapchains.end();)
        {
            LogicalSwapchain* sc = it->swapchain.get();
            if (!sc || !sc->logicalDevice)
            {
                it = deferredSwapchains.erase(it);
                continue;
            }
            // never retire a handle the app is about to pass as oldSwapchain
            if (skip != VK_NULL_HANDLE && sc->handle == skip)
            {
                ++it;
                continue;
            }
            if (!sc->destroy())
            {
                ++it;
                continue;
            }
            if (sc->handle != VK_NULL_HANDLE)
            {
                sc->logicalDevice->vkd.DestroySwapchainKHR(
                    sc->logicalDevice->device, sc->handle,
                    it->hasAllocator ? &it->allocator : nullptr);
                sc->handle = VK_NULL_HANDLE;
            }
            Logger::info("deferred swapchain destroy completed");
            it = deferredSwapchains.erase(it);
        }
    }

    static std::atomic<std::shared_ptr<const std::unordered_map<void*, std::shared_ptr<LogicalDevice>>>> deviceDirectorySnapshot;
    void republishDeviceDirectoryLocked()
    {
        auto fresh = std::make_shared<const std::unordered_map<void*, std::shared_ptr<LogicalDevice>>>(deviceMap);
        deviceDirectorySnapshot.store(std::move(fresh), std::memory_order_release);
    }
    std::shared_ptr<LogicalDevice> lookupLogicalDeviceFast(void* key)
    {
        if (const auto snapshot = deviceDirectorySnapshot.load(std::memory_order_acquire))
        {
            if (auto it = snapshot->find(key); it != snapshot->end() && it->second)
                return it->second;
            return nullptr;
        }        scoped_lock l(globalLock);
        auto it = deviceMap.find(key);
        if (it == deviceMap.end())
            return nullptr;
        return it->second;
    }

    // Cache: VkRenderPass → depth attachment's finalLayout.
    // Populated at CreateRenderPass time. Used by v3 deferred copy to
    // determine the correct source image layout for the copy barrier.

    std::mutex globalLock;
    using scoped_lock = std::lock_guard<std::mutex>;

    // DepthRetryState and depthRetryStates live in internal.hh, since
    // the depth subsystem is what arms and polls the retries.
    std::unordered_map<LogicalDevice*, DepthRetryState> depthRetryStates;

    static std::mutex deviceLossLock;
    static std::unordered_set<LogicalDevice*> deviceLostDevices;
    static void* primaryInstanceDispatchKey = nullptr;

    template<typename DispatchableType>
    void* GetKey(DispatchableType inst)
    {
        return *(void**) inst;
    }

    // Cached available effects data (to avoid re-parsing config every frame)
    struct CachedEffectsData
    {
        std::vector<std::string> currentConfigEffects;
        std::vector<std::string> defaultConfigEffects;
        std::map<std::string, std::string> effectPaths;
        std::string configPath;
        bool initialized = false;
    };
    CachedEffectsData cachedEffects;

    // Cached parameters (to avoid re-parsing config every frame)
    struct CachedParametersData
    {
        std::vector<std::unique_ptr<EffectParam>> parameters;
        std::vector<std::string> effectNames;  // Effects when params were collected
        std::string configPath;
        bool dirty = true;  // Set to true to force recollection
    };
    CachedParametersData cachedParams;

    static bool pNextChainContainsSType(const void* pNext, VkStructureType sType)
    {
        const VkBaseInStructure* base = reinterpret_cast<const VkBaseInStructure*>(pNext);
        while (base != nullptr)
        {
            if (base->sType == sType)
                return true;
            base = base->pNext;
        }
        return false;
    }

    std::string formatHexU64(uint64_t value)
    {
        std::ostringstream oss;
        oss << std::hex << value;
        return oss.str();
    }

    // Debounce for resize - delays effect reload until resize stops
    struct ResizeDebounceState
    {
        std::chrono::steady_clock::time_point lastResizeTime;
        bool pending = false;
    };
    ResizeDebounceState resizeDebounce;
    constexpr int64_t RESIZE_DEBOUNCE_MS = 200;

    // deferred startup REMOVED, caused race conditions :<
    struct DeferredStartupReload
    {
        bool   fired      = true;   // Always fired (disabled)
    };
    DeferredStartupReload deferredStartupReload;

    static bool parseBoolEnvValue(const std::string& value, bool defaultValue)
    {
        std::string s(value);
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (s == "1" || s == "true" || s == "yes" || s == "on")
            return true;
        if (s == "0" || s == "false" || s == "no" || s == "off")
            return false;
        return defaultValue;
    }

    static std::string currentProcessName()
    {
        char buf[4096];
        const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len <= 0)
            return {};
        buf[len] = '\0';
        const std::string path(buf);
        const size_t slash = path.rfind('/');
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    // Embedded webviews run their renderer in helper processes. VKIntox has no
    // game surface there, so effects, overlay and input would either do nothing
    // or fight the host. Stay out of those processes by default; a user can
    // extend the list with VKINTOX_SKIP_PROCESSES or force the layer back in
    // with VKINTOX_DISABLE_HELPER_SKIP=1.
    static bool processIsPassthrough()
    {
        static const bool passthrough = []() {
            if (const char* disable = std::getenv("VKINTOX_DISABLE_HELPER_SKIP");
                disable != nullptr && parseBoolEnvValue(disable, false))
                return false;

            const std::string process = currentProcessName();
            if (process.empty())
                return false;

            static constexpr const char* helpers[] = {
                "WebKitWebProcess",
                "WebKitNetworkProcess",
                "WebKitGPUProcess",
                "WebKitWebDriver",
            };
            for (const char* helper : helpers)
                if (process == helper)
                    return true;

            if (const char* extra = std::getenv("VKINTOX_SKIP_PROCESSES"); extra != nullptr)
            {
                std::string list(extra);
                size_t start = 0;
                while (start <= list.size())
                {
                    const size_t end = list.find_first_of(":,", start);
                    std::string name = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
                    if (!name.empty() && process == name)
                        return true;
                    if (end == std::string::npos)
                        break;
                    start = end + 1;
                }
            }
            return false;
        }();
        return passthrough;
    }

    static bool getMutableSwapchainEnvOverride(bool& hasOverride, bool defaultValue)
    {
        const char* value = std::getenv("VKINTOX_ENABLE_MUTABLE_SWAPCHAIN");
        if (value == nullptr)
        {
            hasOverride = false;
            return defaultValue;
        }

        hasOverride = true;
        return parseBoolEnvValue(value, defaultValue);
    }

    static bool isSwapchainDiagEnabled()
    {
        const char* value = std::getenv("VKINTOX_DIAG_SWAPCHAIN");
        if (value == nullptr)
            return false;
        return parseBoolEnvValue(value, false);
    }

    static bool isGpuCrashDiagEnabled()
    {
        const char* value = std::getenv("VKINTOX_GPU_CRASH_DIAGNOSTICS");
        if (value == nullptr)
            return false;
        return parseBoolEnvValue(value, false);
    }

    // Smoke-test hook: VKINTOX_SMOKE_DEPTH_REFRESH=<ms> drops the depth
    // selection on that interval, exactly what the Advanced tab's refresh does,
    // so a run covers the rebuild path while the queue is loaded. Off unless set.
    static void maybeForceSmokeDepthRefresh(LogicalDevice* logicalDevice)
    {
        static const int intervalMs = []
        {
            const char* value = std::getenv("VKINTOX_SMOKE_DEPTH_REFRESH");
            if (value == nullptr)
                return 0;
            try
            {
                return std::max(0, std::stoi(value));
            }
            catch (...)
            {
                return 0;
            }
        }();
        if (intervalMs <= 0 || logicalDevice == nullptr)
            return;

        static std::chrono::steady_clock::time_point lastFired{};
        const auto now = std::chrono::steady_clock::now();
        if (!lastFired.time_since_epoch().count())
        {
            lastFired = now;
            return;
        }
        if (now - lastFired < std::chrono::milliseconds(intervalMs))
            return;
        lastFired = now;

        scoped_lock l(globalLock);
        logicalDevice->activeDepthState      = DepthState{};
        logicalDevice->bestDepthCandidate    = LogicalDevice::DepthCandidateTrackingState{};
        logicalDevice->pinnedDepthImageView  = VK_NULL_HANDLE;
        logicalDevice->depthReallocPending   = true;
        Logger::debug("smoke hook: forced depth re-detect");
    }

#ifdef VKINTOX_DEBUG
    static bool isDepthCopyDumpEnabled()
    {
        const char* value = std::getenv("VKINTOX_DEBUG_DUMP_DEPTH_COPY");
        if (value == nullptr)
            return false;
        return parseBoolEnvValue(value, false);
    }

    static VkImageLayout getInternalDepthReadOnlyLayoutForDebug(VkFormat format)
    {
        return isStencilFormat(format) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                       : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
    }

    static VkImageLayout getDepthResolveReadOnlyLayoutForDebug(const LogicalSwapchain* logicalSwapchain)
    {
        if (!logicalSwapchain)
            return VK_IMAGE_LAYOUT_UNDEFINED;

        // the fused msaa pass leaves its raw intermediate in GENERAL
        if (logicalSwapchain->depthResolveMsaaTransform)
            return VK_IMAGE_LAYOUT_GENERAL;

        return logicalSwapchain->depthResolveUsesShader
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : getInternalDepthReadOnlyLayoutForDebug(logicalSwapchain->depthResolveFormat);
    }

    static VkImageAspectFlags getDepthResolveAspectMaskForDebug(const LogicalSwapchain* logicalSwapchain)
    {
        if (!logicalSwapchain)
            return VK_IMAGE_ASPECT_COLOR_BIT;

        return logicalSwapchain->depthResolveUsesShader ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    }

    // Developer-only debug helper: dumps the depth-resolve image to
    // /tmp/vkintox-depth-copy-<i>.f32 so we can inspect what the layer is
    // feeding into effects. Compiled out of release builds — it does a
    // synchronous QueueWaitIdle + MapMemory on the present path.
    static void maybeDumpDepthResolveImage(LogicalDevice* logicalDevice, LogicalSwapchain* logicalSwapchain, uint32_t imageIndex, VkQueue queue)
    {
        static bool dumped = false;
        if (dumped || !isDepthCopyDumpEnabled() || !logicalDevice || !logicalSwapchain)
            return;
        if (imageIndex >= logicalSwapchain->depthResolvePerImage.size())
            return;
        if (logicalSwapchain->depthResolveFormat != VK_FORMAT_D32_SFLOAT
            && logicalSwapchain->depthResolveFormat != VK_FORMAT_R32_SFLOAT)
        {
            Logger::warn("depth copy dump only supports VK_FORMAT_D32_SFLOAT or VK_FORMAT_R32_SFLOAT right now, got format="
                         + convertToString(logicalSwapchain->depthResolveFormat));
            dumped = true;
            return;
        }

        VkExtent3D extent = logicalSwapchain->depthResolveExtent;
        if (extent.width == 0 || extent.height == 0)
            return;

        dumped = true;

        // One-shot debug path: wait for prior work so the sampled backup image is stable.
        logicalDevice->vkd.QueueWaitIdle(queue);

        const VkDeviceSize dumpSize = static_cast<VkDeviceSize>(extent.width) * static_cast<VkDeviceSize>(extent.height) * sizeof(float);
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        createBuffer(logicalDevice,
                     dumpSize,
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     stagingBuffer,
                     stagingMemory);

        VkCommandBufferAllocateInfo allocInfo = {};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = logicalDevice->commandPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;

        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkResult vr = logicalDevice->vkd.AllocateCommandBuffers(logicalDevice->device, &allocInfo, &commandBuffer);
        ASSERT_VULKAN(vr);
        initializeDispatchTable(commandBuffer, logicalDevice->device);

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vr = logicalDevice->vkd.BeginCommandBuffer(commandBuffer, &beginInfo);
        ASSERT_VULKAN(vr);

        VkImageMemoryBarrier barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.image = logicalSwapchain->depthResolvePerImage[imageIndex].image;
        barrier.oldLayout = getDepthResolveReadOnlyLayoutForDebug(logicalSwapchain);
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange.aspectMask = getDepthResolveAspectMaskForDebug(logicalSwapchain);
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;

        logicalDevice->vkd.CmdPipelineBarrier(commandBuffer,
                                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               0,
                                               0,
                                               nullptr,
                                               0,
                                               nullptr,
                                               1,
                                               &barrier);

        VkBufferImageCopy region = {};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = getDepthResolveAspectMaskForDebug(logicalSwapchain);
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = extent.width;
        region.imageExtent.height = extent.height;
        region.imageExtent.depth = 1;

        logicalDevice->vkd.CmdCopyImageToBuffer(commandBuffer,
                                                 logicalSwapchain->depthResolvePerImage[imageIndex].image,
                                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                 stagingBuffer,
                                                 1,
                                                 &region);

        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = getDepthResolveReadOnlyLayoutForDebug(logicalSwapchain);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        logicalDevice->vkd.CmdPipelineBarrier(commandBuffer,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                               0,
                                               0,
                                               nullptr,
                                               0,
                                               nullptr,
                                               1,
                                               &barrier);

        vr = logicalDevice->vkd.EndCommandBuffer(commandBuffer);
        ASSERT_VULKAN(vr);

        VkSubmitInfo submitInfo = {};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commandBuffer;
        vr = submitToQueue(logicalDevice, queue, 1, &submitInfo, VK_NULL_HANDLE);
        ASSERT_VULKAN(vr);
        logicalDevice->vkd.QueueWaitIdle(queue);

        void* mapped = nullptr;
        vr = logicalDevice->vkd.MapMemory(logicalDevice->device, stagingMemory, 0, dumpSize, 0, &mapped);
        ASSERT_VULKAN(vr);

        const float* values = static_cast<const float*>(mapped);
        const size_t pixelCount = static_cast<size_t>(extent.width) * static_cast<size_t>(extent.height);
        float minValue = std::numeric_limits<float>::infinity();
        float maxValue = -std::numeric_limits<float>::infinity();
        size_t finiteCount = 0;
        size_t zeroishCount = 0;
        size_t oneishCount = 0;
        for (size_t i = 0; i < pixelCount; ++i)
        {
            const float v = values[i];
            if (!std::isfinite(v))
                continue;
            finiteCount++;
            minValue = std::min(minValue, v);
            maxValue = std::max(maxValue, v);
            if (std::abs(v) < 1e-6f)
                zeroishCount++;
            if (std::abs(v - 1.0f) < 1e-6f)
                oneishCount++;
        }

        auto sampleAt = [&](uint32_t x, uint32_t y) -> float {
            return values[static_cast<size_t>(y) * static_cast<size_t>(extent.width) + x];
        };

        const uint32_t centerX = extent.width / 2;
        const uint32_t centerY = extent.height / 2;
        Logger::warn("depth copy dump: imageIndex=" + std::to_string(imageIndex)
                     + " extent=" + std::to_string(extent.width) + "x" + std::to_string(extent.height)
                     + " finite=" + std::to_string(finiteCount)
                     + " min=" + std::to_string(minValue)
                     + " max=" + std::to_string(maxValue)
                     + " zeroish=" + std::to_string(zeroishCount)
                     + " oneish=" + std::to_string(oneishCount)
                     + " sample(0,0)=" + std::to_string(sampleAt(0, 0))
                     + " sample(center)=" + std::to_string(sampleAt(centerX, centerY))
                     + " sample(last,last)=" + std::to_string(sampleAt(extent.width - 1, extent.height - 1)));

        const std::string dumpPath = "/tmp/vkintox-depth-copy-" + std::to_string(imageIndex) + ".f32";
        {
            std::ofstream dump(dumpPath, std::ios::binary | std::ios::trunc);
            dump.write(reinterpret_cast<const char*>(values), static_cast<std::streamsize>(dumpSize));
        }
        Logger::warn("depth copy dump written to " + dumpPath);

        logicalDevice->vkd.UnmapMemory(logicalDevice->device, stagingMemory);
        logicalDevice->vkd.FreeCommandBuffers(logicalDevice->device, logicalDevice->commandPool, 1, &commandBuffer);
        logicalDevice->vkd.DestroyBuffer(logicalDevice->device, stagingBuffer, nullptr);
        logicalDevice->vkd.FreeMemory(logicalDevice->device, stagingMemory, nullptr);
    }
#else
    static inline void maybeDumpDepthResolveImage(LogicalDevice*, LogicalSwapchain*, uint32_t, VkQueue) {}
#endif

    static void logNvQueueCheckpointData(LogicalDevice* logicalDevice, VkQueue queue, const char* context)
    {
        if (!logicalDevice || !logicalDevice->supportsNvDiagnosticCheckpoints)
            return;

        if (logicalDevice->vkd.GetQueueCheckpointData2NV)
        {
            uint32_t checkpointCount = 0;
            logicalDevice->vkd.GetQueueCheckpointData2NV(queue, &checkpointCount, nullptr);
            if (checkpointCount == 0)
            {
                Logger::warn(std::string(context) + ": no VK_NV checkpoint data available");
                return;
            }

            std::vector<VkCheckpointData2NV> checkpoints(checkpointCount);
            for (auto& checkpoint : checkpoints)
            {
                checkpoint = {};
                checkpoint.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_2_NV;
            }
            logicalDevice->vkd.GetQueueCheckpointData2NV(queue, &checkpointCount, checkpoints.data());

            for (uint32_t i = 0; i < checkpointCount; ++i)
            {
                const auto& checkpoint = checkpoints[i];
                Logger::warn(
                    std::string(context) + ": checkpoint[" + std::to_string(i) +
                    "] stage=0x" + formatHexU64(static_cast<uint64_t>(checkpoint.stage)) +
                    " marker=0x" + formatHexU64(reinterpret_cast<uint64_t>(checkpoint.pCheckpointMarker)));
            }
            return;
        }

        if (logicalDevice->vkd.GetQueueCheckpointDataNV)
        {
            uint32_t checkpointCount = 0;
            logicalDevice->vkd.GetQueueCheckpointDataNV(queue, &checkpointCount, nullptr);
            if (checkpointCount == 0)
            {
                Logger::warn(std::string(context) + ": no VK_NV checkpoint data available");
                return;
            }

            std::vector<VkCheckpointDataNV> checkpoints(checkpointCount);
            for (auto& checkpoint : checkpoints)
            {
                checkpoint = {};
                checkpoint.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
            }
            logicalDevice->vkd.GetQueueCheckpointDataNV(queue, &checkpointCount, checkpoints.data());

            for (uint32_t i = 0; i < checkpointCount; ++i)
            {
                const auto& checkpoint = checkpoints[i];
                Logger::warn(
                    std::string(context) + ": checkpoint[" + std::to_string(i) +
                    "] stage=0x" + formatHexU64(static_cast<uint64_t>(checkpoint.stage)) +
                    " marker=0x" + formatHexU64(reinterpret_cast<uint64_t>(checkpoint.pCheckpointMarker)));
            }
        }
    }

    static void logDeviceFaultInfo(LogicalDevice* logicalDevice, const char* context)
    {
        if (!logicalDevice || !logicalDevice->supportsDeviceFaultExt || !logicalDevice->vkd.GetDeviceFaultInfoEXT)
            return;

        VkDeviceFaultCountsEXT faultCounts = {};
        faultCounts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
        VkResult countsResult = logicalDevice->vkd.GetDeviceFaultInfoEXT(logicalDevice->device, &faultCounts, nullptr);
        if (countsResult != VK_SUCCESS && countsResult != VK_INCOMPLETE)
        {
            Logger::warn(std::string(context) + ": vkGetDeviceFaultInfoEXT(counts) failed: " + std::to_string(countsResult));
            return;
        }

        std::vector<VkDeviceFaultAddressInfoEXT> addressInfos(faultCounts.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vendorInfos(faultCounts.vendorInfoCount);
        std::vector<uint8_t> vendorBinary(faultCounts.vendorBinarySize);

        VkDeviceFaultInfoEXT faultInfo = {};
        faultInfo.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
        faultInfo.pAddressInfos = addressInfos.empty() ? nullptr : addressInfos.data();
        faultInfo.pVendorInfos = vendorInfos.empty() ? nullptr : vendorInfos.data();
        faultInfo.pVendorBinaryData = vendorBinary.empty() ? nullptr : vendorBinary.data();

        VkResult infoResult = logicalDevice->vkd.GetDeviceFaultInfoEXT(logicalDevice->device, &faultCounts, &faultInfo);
        if (infoResult != VK_SUCCESS && infoResult != VK_INCOMPLETE)
        {
            Logger::warn(std::string(context) + ": vkGetDeviceFaultInfoEXT(info) failed: " + std::to_string(infoResult));
            return;
        }

        Logger::err(
            std::string(context) + ": device fault description=\"" + faultInfo.description +
            "\", addresses=" + std::to_string(faultCounts.addressInfoCount) +
            ", vendorInfos=" + std::to_string(faultCounts.vendorInfoCount) +
            ", vendorBinaryBytes=" + std::to_string(faultCounts.vendorBinarySize));

        for (uint32_t i = 0; i < faultCounts.addressInfoCount; ++i)
        {
            const auto& address = addressInfos[i];
            Logger::warn(
                std::string(context) + ": faultAddress[" + std::to_string(i) +
                "] type=" + std::to_string(address.addressType) +
                " reported=0x" + formatHexU64(address.reportedAddress) +
                " precision=0x" + formatHexU64(address.addressPrecision));
        }
    }

    void reportDeviceLostDiagnostics(LogicalDevice* logicalDevice, VkQueue queue, const char* context, VkResult result)
    {
        if (result != VK_ERROR_DEVICE_LOST || !logicalDevice || !logicalDevice->gpuCrashDiagnosticsEnabled)
            return;

        Logger::err(std::string(context) + ": VK_ERROR_DEVICE_LOST (gathering diagnostics)");
        logNvQueueCheckpointData(logicalDevice, queue, context);
        logDeviceFaultInfo(logicalDevice, context);
    }

    // Signal-safe crash recovery for SIGFPE/SIGABRT/SIGSEGV from the embedded
    // reshadefx compiler. C++ try/catch cannot catch these, so we install a
    // siglongjmp trampoline that the compiler path arms.
    //
    // The trampoline is thread-local: only the thread that armed it can be
    // recovered. Outside that guard, preserve the application's signal
    // handling: emulators such as FEX use SIGSEGV for normal execution.
    static thread_local sigjmp_buf signalJmpBuf;
    static thread_local volatile sig_atomic_t signalJmpActive = 0;
    static thread_local volatile sig_atomic_t caughtSignal = 0;
    static struct sigaction previousCrashActions[NSIG] = {};
    static volatile sig_atomic_t previousCrashActionConsumed[NSIG] = {};

    static void writeSignalBytes(const void* data, size_t size)
    {
        const char* bytes = static_cast<const char*>(data);
        while (size > 0)
        {
            const ssize_t written = write(2, bytes, size);
            if (written <= 0)
                return;
            bytes += written;
            size -= static_cast<size_t>(written);
        }
    }

    static void writeSignalText(const char* text)
    {
        writeSignalBytes(text, strlen(text));
    }

    static void writeSignalHex(uintptr_t value)
    {
        static constexpr char digits[] = "0123456789abcdef";
        char buffer[2 + sizeof(uintptr_t) * 2];
        buffer[0] = '0';
        buffer[1] = 'x';
        for (size_t i = 0; i < sizeof(uintptr_t) * 2; ++i)
            buffer[2 + i] = digits[(value >> ((sizeof(uintptr_t) * 2 - 1 - i) * 4)) & 0xf];
        writeSignalBytes(buffer, sizeof(buffer));
    }

    static void crashSignalHandler(int sig, siginfo_t* info, void* context)
    {
        if (signalJmpActive)
        {
            caughtSignal = sig;
            siglongjmp(signalJmpBuf, 1);
        }
        const auto& previous = previousCrashActions[sig];
        if (!previousCrashActionConsumed[sig])
        {
            if (previous.sa_handler == SIG_IGN)
                return;
            if (previous.sa_handler != SIG_DFL)
            {
                // Implement the previous handler's one-shot disposition without
                // resetting our compiler guard on every handled JIT fault.
                if (previous.sa_flags & SA_RESETHAND)
                    previousCrashActionConsumed[sig] = 1;
                if (previous.sa_flags & SA_SIGINFO)
                    previous.sa_sigaction(sig, info, context);
                else
                    previous.sa_handler(sig);
                return;
            }
        }
        // Async-signal-safe backtrace dump, then default disposition.
        const char* sigName = (sig == SIGFPE) ? "SIGFPE"
                            : (sig == SIGABRT) ? "SIGABRT"
                            : (sig == SIGSEGV) ? "SIGSEGV" : "SIGNAL";
        writeSignalText("\nVKIntox: caught ");
        writeSignalText(sigName);
        writeSignalText(" addr=");
        writeSignalHex(reinterpret_cast<uintptr_t>(info ? info->si_addr : nullptr));
#if defined(__x86_64__)
        if (context)
        {
            const auto* uc = static_cast<const ucontext_t*>(context);
            writeSignalText(" rip=");
            writeSignalHex(static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]));
        }
#endif
        writeSignalText(" — backtrace:\n");
        void* frames[32];
        int count = backtrace(frames, 32);
        backtrace_symbols_fd(frames, count, 2);
        writeSignalBytes("\n", 1);
        // Restore default handler and re-raise so the process dies cleanly
        // (and produces a core dump if the user has cores enabled).
        struct sigaction sa = {};
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sigaction(sig, &sa, nullptr);
        raise(sig);
    }

    static std::once_flag g_crashHandlerOnce;
    static void installCrashHandlers()
    {
        std::call_once(g_crashHandlerOnce, []() {
            for (int sig : {SIGFPE, SIGABRT, SIGSEGV})
            {
                auto& previous = previousCrashActions[sig];
                if (sigaction(sig, nullptr, &previous) != 0)
                    continue;
                struct sigaction sa = {};
                sa.sa_sigaction = crashSignalHandler;
                sa.sa_mask = previous.sa_mask;
                sa.sa_flags = SA_SIGINFO | (previous.sa_flags &
                    (SA_ONSTACK | SA_NODEFER | SA_RESTART));
                sigaction(sig, &sa, nullptr);
            }
        });
    }

    // Push a fatal-error toast onto the device's overlay and switch the layer
    // into pass-through mode. The game keeps rendering; effects are disabled
    // until the device is destroyed (i.e. until the user restarts the game).
    void panicLayer(LogicalDevice* logicalDevice, const std::string& reason)
    {
        Logger::err("VKIntox panic: " + reason);

        // soft-disabling must not leave the game without input
        disableInputBlocking();
        setWaylandInputSurfaceRects(nullptr, 0);

        if (logicalDevice)
        {
            // A panic means we are about to stop touching Vulkan, so anything still
            // queued has to go now. The queue may never be flushed again on this
            // path, and leaving driver objects alive after a device-lost is both a
            // leak and, on some drivers, a fault of its own.
            DeferredDestroyQueue::instance().flush(logicalDevice);

            if (reason.find("Device lost") != std::string::npos
                || reason.find("device lost") != std::string::npos
                || reason.find("VK_ERROR_DEVICE_LOST") != std::string::npos)
            {
                std::lock_guard<std::mutex> lossLock(deviceLossLock);
                deviceLostDevices.insert(logicalDevice);
            }

            logicalDevice->softDisabled.store(true, std::memory_order_release);
            if (logicalDevice->imguiOverlay)
                logicalDevice->imguiOverlay->pushToast(
                    LogLevel::Error,
                    "VKIntox disabled itself to keep the game alive.\nReason: " + reason +
                    "\nEffects are off until you restart the game.");
        }
    }

    // Helper for key press with debounce - returns true on key-down edge

    // Detected game info (set once at init, used by overlay for profiles)
    static std::string detectedGameName;

    // Rosemary/Roseline and Sober recreate their whole drawable ring on
    // SUBOPTIMAL, and that rebuild is what starves next_drawable. SUBOPTIMAL is
    // advisory: keep presenting the still-valid swapchain and let a real
    // OUT_OF_DATE drive the recreate.
    static bool isTranslationLayerHost()
    {
        return detectedGameName == "rosemary" || detectedGameName == "Rosemary"
            || detectedGameName == "Roseline" || detectedGameName == "roseline"
            || detectedGameName == "sober" || detectedGameName == "Sober";
    }

    static std::string activeProfileName;
    static std::string activeProfilePath;
    static std::string activeShaderProfilePath;

    void applyShaderProfile(Config* config, const std::string& path)
    {
        if (!config)
            return;
        if (!path.empty())
        {
            const auto profile = ConfigSerializer::loadShaderProfileData(path);
            const auto sidecar = ConfigSerializer::loadShaderProfileData(
                ConfigSerializer::getShaderProfileSidecarPath(path));

            auto join = [](const std::vector<std::string>& values) {
                std::string result;
                for (const auto& value : values)
                {
                    if (!result.empty()) result += ':';
                    result += value;
                }
                return result;
            };

            // an owned profile's sidecar is the complete stack: register any
            // definitions it misses before they are collected, so the game
            // config's stale effect list never merges in and a shader the
            // config forgot resolves by filename via the include paths
            if (sidecar.owned)
                for (const auto& instance : sidecar.instances)
                    if (!config->hasOption(instance.name))
                        config->setOption(instance.name, instance.type);

            auto definitions = config->getEffectDefinitions();
            if (baseConfig)
            {
                const auto baseDefinitions = baseConfig->getEffectDefinitions();
                for (const auto& [name, effectPath] : baseDefinitions)
                    definitions.emplace(name, effectPath);
            }
            std::map<std::string, std::vector<std::string>> namesByFile;
            for (const auto& [name, effectPath] : definitions)
            {
                std::string filename = std::filesystem::path(effectPath).filename().string();
                std::transform(filename.begin(), filename.end(), filename.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                namesByFile[filename].push_back(name);
            }
            for (auto& [filename, names] : namesByFile)
                std::sort(names.begin(), names.end());
            auto applyParams = [&](const std::vector<ConfigParam>& params) {
            for (const auto& param : params)
            {
                std::vector<std::string> effectNames;
                std::string section = param.effectName;
                std::transform(section.begin(), section.end(), section.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                auto it = namesByFile.find(section);
                if (it == namesByFile.end())
                    it = namesByFile.find(std::filesystem::path(section).stem().string());
                if (it != namesByFile.end())
                    effectNames = it->second;
                else if (!param.effectName.empty())
                {
                    const std::filesystem::path sectionPath(param.effectName);
                    effectNames.push_back(sectionPath.extension() == ".fx"
                                              ? sectionPath.stem().string()
                                              : param.effectName);
                }
                if (!param.paramName.empty() && param.paramName.front() == '@')
                {
                    const std::string macroName = param.paramName.substr(1);
                    if (effectNames.empty())
                    {
                        for (const auto& [name, effectPath] : definitions)
                            config->setOption(name + "@" + macroName, param.value);
                    }
                    else
                    {
                        for (const auto& effectName : effectNames)
                            config->setOption(effectName + "@" + macroName, param.value);
                    }
                    continue;
                }
                for (const auto& effectName : effectNames)
                    config->setOption(effectName + "." + param.paramName, param.value);
            }
            };
            applyParams(profile.params);
            if (sidecar.owned || (!profile.hasEffectList && profile.hasTechniques))
                applyParams(sidecar.params);

            if (sidecar.owned)
            {
                const size_t maxEffects = static_cast<size_t>(settingsManager.getMaxEffects());
                std::vector<std::string> effects, disabled;
                for (const auto& instance : sidecar.instances)
                {
                    if (effects.size() >= maxEffects)
                        break;
                    // skip the removed built-ins: they have no .fx, so a legacy
                    // reference drops here and auto-save rewrites it away. an
                    // installed shader of the same name still resolves.
                    if (EffectRegistry::resolveEffectPath(instance.name, config).empty())
                        continue;
                    effects.push_back(instance.name);
                    if (!instance.enabled)
                        disabled.push_back(instance.name);
                }
                config->setOption("effects", join(effects));
                config->setOption("disabledEffects", join(disabled));
            }
            else if (profile.hasEffectList)
            {
                std::vector<std::string> effects, disabled;
                std::set<std::string> disabledSet(profile.disabledEffects.begin(), profile.disabledEffects.end());
                for (const auto& name : profile.effects)
                {
                    if (EffectRegistry::resolveEffectPath(name, config).empty())
                        continue;
                    effects.push_back(name);
                    if (disabledSet.count(name))
                        disabled.push_back(name);
                }
                config->setOption("effects", join(effects));
                config->setOption("disabledEffects", join(disabled));
            }
            else if (!profile.techniques.empty() || !profile.techniqueSorting.empty())
            {
                // TechniqueSorting is an ordering hint for all techniques in a
                // preset. Techniques is the actual enabled list. Expanding the
                // sorting list (or matching only by filename) imports every
                // technique from a shader pack and can create hundreds of
                // disabled instances that make the overlay unusable.
                std::vector<std::string> effects, disabled;
                const auto& sortedTechniques = profile.techniqueSorting.empty()
                    ? profile.techniques
                    : profile.techniqueSorting;
                std::set<std::string> enabledTechniques;
                for (const auto& technique : profile.techniques)
                {
                    enabledTechniques.insert(technique);
                }
                const bool hasExplicitEnabledTechniques = profile.hasTechniques;
                std::set<std::string> addedEffects;
                std::set<std::string> matchedConfiguredEffects;
                const size_t maxEffects = static_cast<size_t>(settingsManager.getMaxEffects());
                for (const auto& technique : sortedTechniques)
                {
                    if (effects.size() >= maxEffects)
                        break;
                    // TechniqueSorting lists every technique a preset knows;
                    // Techniques is the enabled set. expanding sorting imports
                    // hundreds of disabled instances and buries the UI.
                    if (hasExplicitEnabledTechniques && !enabledTechniques.count(technique))
                        continue;
                    const size_t separator = technique.rfind('@');
                    if (separator == std::string::npos || separator + 1 >= technique.size())
                        continue;

                    const std::string filename = technique.substr(separator + 1);
                    const std::string techniqueName = technique.substr(0, separator);
                    std::string normalizedFilename = filename;
                    std::transform(normalizedFilename.begin(), normalizedFilename.end(), normalizedFilename.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    auto configuredNames = namesByFile.find(normalizedFilename);
                    if (configuredNames == namesByFile.end())
                        configuredNames = namesByFile.find(std::filesystem::path(normalizedFilename).stem().string());
                    std::string effectName;

                    // Resolve imported preset techniques to an existing
                    // VKIntox instance by exact technique name. Fall back to
                    // the configured shader filename only when the preset
                    // uses a name that does not correspond to a configured
                    // instance; never expand one file to every instance.
                    if (config->hasOption(techniqueName))
                        effectName = techniqueName;
                    else if (configuredNames != namesByFile.end())
                    {
                        const auto candidate = std::find_if(configuredNames->second.begin(), configuredNames->second.end(),
                            [&](const std::string& name) {
                                return !matchedConfiguredEffects.count(name) && name == techniqueName;
                            });
                        if (candidate != configuredNames->second.end())
                            effectName = *candidate;
                        else if (configuredNames->second.size() == 1 &&
                                 !matchedConfiguredEffects.count(configuredNames->second.front()))
                            effectName = configuredNames->second.front();
                    }
                    // not a configured instance: create one for the installed
                    // shader, so importing isn't limited to effects the game
                    // config already listed. never fall back to the bare
                    // technique name, which resolves to nothing and ghosts.
                    if (effectName.empty())
                    {
                        const std::string stem = std::filesystem::path(filename).stem().string();
                        const std::string resolved = EffectRegistry::resolveEffectPath(stem, config);
                        if (!resolved.empty())
                        {
                            effectName = stem;
                            config->setOption(stem, resolved);
                        }
                    }
                    if (effectName.empty())
                    {
                        Logger::debug("preset technique '" + techniqueName + "' from " + filename
                                      + " matches no installed effect; skipping");
                        continue;
                    }

                    if (!addedEffects.insert(effectName).second)
                        continue;
                    matchedConfiguredEffects.insert(effectName);
                    effects.push_back(effectName);
                }

                config->setOption("effects", join(effects));
                config->setOption("disabledEffects", join(disabled));
            }
        }
        activeShaderProfilePath = path;
    }

    // Initialize configs: base (VKIntox.conf) + current (from game profile / env / default)
    void initConfigs()
    {
        std::call_once(initConfigsOnceFlag, []()
        {
            if (processIsPassthrough())
            {
                Logger::info("helper process: VKIntox is passing through");
                return;
            }

            // debug runs get a backtrace even if no ReShade shader is compiled
            if (Logger::logLevel() <= LogLevel::Debug)
                installCrashHandlers();

            // Ensure config directory exists for later saves
            {
                std::string baseDir = ConfigSerializer::getBaseConfigDir();
                if (!baseDir.empty())
                    mkdir(baseDir.c_str(), 0755);
            }

            // keep the config dir's version file in step with the built library
            ConfigSerializer::ensureVersionFile();

            // move shaders out of the old reshade/packages/ tree before anything
            // scans for them
            ConfigSerializer::migrateLegacyReshadePackages();

            // Initialize settings manager (single source of truth for settings)
            settingsManager.initialize();

            // latch depth capture for the process: the hooks run inside the game's
            // command recording, so a mid-frame re-arm is off the table
            latchDepthCaptureSetting();

            // Load base config (VKIntox.conf) - used for paths, effect definitions
            baseConfig = std::make_shared<Config>();

            // Detect the game executable
            detectedGameName = ConfigSerializer::detectGameName();

            // Determine current config path (priority order):
            // 1. VKINTOX_CONFIG_FILE env var (explicit override)
            // 2. Per-game profile (auto-created if needed)
            // 3. Legacy default_config file
            // 4. Base VKIntox.conf
            std::string currentConfigPath;

            const char* envConfig = std::getenv("VKINTOX_CONFIG_FILE");
            if (envConfig && *envConfig)
            {
                currentConfigPath = envConfig;
                Logger::info("config from env: " + currentConfigPath);
            }
            else if (!detectedGameName.empty())
            {
                // Auto-create profile for this game if needed, then load it
                activeProfileName = "default";
                activeProfilePath = ConfigSerializer::getProfilePath(detectedGameName);

                // Ensure the profile file exists
                struct stat st;
                if (stat(activeProfilePath.c_str(), &st) != 0)
                {
                    // Profile doesn't exist yet — create it
                    activeProfilePath = ConfigSerializer::ensureGameProfile(detectedGameName);
                }

                if (!activeProfilePath.empty())
                {
                    if (ConfigSerializer::listShaderProfilesForGame(detectedGameName).empty())
                        ConfigSerializer::createShaderProfile(detectedGameName, "default");
                    const auto shaderProfiles = ConfigSerializer::listShaderProfilesForGame(detectedGameName);
                    std::string lastShaderProfile = ConfigSerializer::getLastShaderProfile(detectedGameName);
                    if (std::find(shaderProfiles.begin(), shaderProfiles.end(), lastShaderProfile) == shaderProfiles.end())
                        lastShaderProfile = "default";
                    activeShaderProfilePath = ConfigSerializer::getShaderProfilePath(detectedGameName, lastShaderProfile);
                    currentConfigPath = activeProfilePath;
                    Logger::info("game: " + detectedGameName + " | config: " + activeProfilePath);
                }
            }

            // Fallback: legacy default_config
            if (currentConfigPath.empty())
            {
                std::string defaultName = ConfigSerializer::getDefaultConfig();
                if (!defaultName.empty())
                    currentConfigPath = ConfigSerializer::getConfigsDir() + "/" + defaultName + ".conf";
            }

            // Load current config if specified, otherwise use base
            if (!currentConfigPath.empty())
            {
                std::ifstream file(currentConfigPath);
                if (file.good())
                {
                    config = std::make_shared<Config>(currentConfigPath);
                    config->setFallback(baseConfig.get());
                    if (!detectedGameName.empty())
                    {
                        applyShaderProfile(config.get(), activeShaderProfilePath);
                    }
                    Logger::info("current config: " + currentConfigPath);
                }
                else
                {
                    config = baseConfig;
                }
            }
            else
            {
                config = baseConfig;
            }

            // Initialize effect registry with current config
            effectRegistry.initialize(config.get());
        });
    }

    void refreshDepthBuffers(LogicalDevice* logicalDevice)
    {
        if (!logicalDevice)
            return;
        logicalDevice->activeDepthState = DepthState{};
        logicalDevice->bestDepthCandidate = LogicalDevice::DepthCandidateTrackingState{};
        logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
        logicalDevice->depthReallocPending = true;
        Logger::debug("preset switch: refreshing depth buffers and command buffers");
    }

    // Switch to a new config (called from overlay)
    void switchConfig(const std::string& configPath, const std::string& shaderPath = "")
    {
        Logger::info("switching to config: " + configPath);

        // Create new config from file (starts with no overrides)
        config = std::make_shared<Config>(configPath);
        config->setFallback(baseConfig.get());
        applyShaderProfile(config.get(), shaderPath);

        // Also clear any overrides on the base config to avoid stale values
        if (baseConfig)
            baseConfig->clearOverrides();

        // Re-initialize registry with new config
        effectRegistry.initialize(config.get());
        cachedParams.dirty = true;

        Logger::info("switched to config: " + configPath);
    }

    // Helper function to get available effects separated by source (uses cache)
    void getAvailableEffects(Config* config,
                             std::vector<std::string>& currentConfigEffects,
                             std::vector<std::string>& defaultConfigEffects,
                             std::map<std::string, std::string>& effectPaths)
    {
        // Use cache if available and config hasn't changed
        if (cachedEffects.initialized && cachedEffects.configPath == config->getConfigFilePath())
        {
            currentConfigEffects = cachedEffects.currentConfigEffects;
            defaultConfigEffects = cachedEffects.defaultConfigEffects;
            effectPaths = cachedEffects.effectPaths;
            return;
        }

        currentConfigEffects.clear();
        defaultConfigEffects.clear();
        effectPaths.clear();

        // Collect all known effect names (to avoid duplicates)
        std::set<std::string> knownEffects;

        // Get effect definitions from current config
        auto configEffects = config->getEffectDefinitions();
        for (const auto& [name, path] : configEffects)
        {
            currentConfigEffects.push_back(name);
            effectPaths[name] = path;
            knownEffects.insert(name);
        }

        // Also load effect definitions from the base config file (VKIntox.conf)
        if (baseConfig && baseConfig->getConfigFilePath() != config->getConfigFilePath())
        {
            auto defaultEffects = baseConfig->getEffectDefinitions();
            for (const auto& [name, path] : defaultEffects)
            {
                if (knownEffects.find(name) == knownEffects.end())
                {
                    defaultConfigEffects.push_back(name);
                    effectPaths[name] = path;
                    knownEffects.insert(name);
                }
            }
        }

        // Helper: scan a list of directories for .fx files and add discovered effects
        auto scanDirsForFx = [&](const std::vector<std::string>& dirs)
        {
            for (const auto& dir : dirs)
            {
                try
                {
                    for (const auto& entry : std::filesystem::recursive_directory_iterator(
                             dir, std::filesystem::directory_options::skip_permission_denied))
                    {
                        if (!entry.is_regular_file())
                            continue;

                        std::string ext = entry.path().extension().string();
                        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                        if (ext != ".fx")
                            continue;

                        std::string effectName = entry.path().stem().string();

                        if (knownEffects.find(effectName) != knownEffects.end())
                        {
                            // config-sourced effects only carry their filename, so
                            // record the resolved path the package view needs
                            auto pathIt = effectPaths.find(effectName);
                            if (pathIt != effectPaths.end() &&
                                pathIt->second.find('/') == std::string::npos &&
                                pathIt->second.find('\\') == std::string::npos)
                                pathIt->second = entry.path().string();
                            continue;
                        }

                        defaultConfigEffects.push_back(effectName);
                        effectPaths[effectName] = entry.path().string();
                        knownEffects.insert(effectName);
                    }
                }
                catch (const std::filesystem::filesystem_error& e)
                {
                    Logger::warn("failed to scan shader path " + dir + ": " + std::string(e.what()));
                }
            }
        };

        // Collect ALL directories to scan for .fx files
        std::set<std::string> allScanDirs;  // deduplicate

        // 1. reshadeIncludePath from config (colon-separated)
        //    This is the most common way users configure shader paths,
        //    but getAvailableEffects was previously not scanning it at all.
        std::string includePath = config->getOption<std::string>("reshadeIncludePath", "");
        if (!includePath.empty())
        {
            std::stringstream ss(includePath);
            std::string dir;
            while (std::getline(ss, dir, ':'))
            {
                if (!dir.empty())
                    allScanDirs.insert(dir);
            }
        }
        // Also check the base config's reshadeIncludePath (via fallback)
        if (baseConfig && baseConfig->getConfigFilePath() != config->getConfigFilePath())
        {
            std::string baseInclude = baseConfig->getOption<std::string>("reshadeIncludePath", "");
            if (!baseInclude.empty())
            {
                std::stringstream ss(baseInclude);
                std::string dir;
                while (std::getline(ss, dir, ':'))
                {
                    if (!dir.empty())
                        allScanDirs.insert(dir);
                }
            }
        }

        // 2. Shader manager paths
        ShaderManagerConfig shaderMgrConfig = ConfigSerializer::loadShaderManagerConfig();

        // 2a. Discovered shader paths (previously the only source scanned)
        for (const auto& p : shaderMgrConfig.discoveredShaderPaths)
            allScanDirs.insert(p);

        // 2b. Parent directories — re-scan for Shaders/ subdirectories
        //     (they may have been added after the last shader_manager.conf save,
        //      or the initial scan may have missed them)
        for (const auto& parentDir : shaderMgrConfig.parentDirectories)
        {
            try
            {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(
                         parentDir, std::filesystem::directory_options::skip_permission_denied))
                {
                    if (!entry.is_directory())
                        continue;

                    std::string dirName = entry.path().filename().string();
                    // Case-insensitive comparison for "Shaders"
                    std::transform(dirName.begin(), dirName.end(), dirName.begin(), ::tolower);
                    if (dirName == "shaders")
                        allScanDirs.insert(entry.path().string());
                }
            }
            catch (const std::filesystem::filesystem_error&) {}

            // Also scan the parent dir itself — users often place .fx files
            // directly in the parent directory without a Shaders/ subdirectory.
            allScanDirs.insert(parentDir);
        }

        // Scan all collected directories for .fx files
        scanDirsForFx({allScanDirs.begin(), allScanDirs.end()});

        // Sort discovered effects alphabetically
        std::sort(defaultConfigEffects.begin(), defaultConfigEffects.end());

        // Update cache
        cachedEffects.currentConfigEffects = currentConfigEffects;
        cachedEffects.defaultConfigEffects = defaultConfigEffects;
        cachedEffects.effectPaths = effectPaths;
        cachedEffects.configPath = config->getConfigFilePath();
        cachedEffects.initialized = true;
    }

    // one warning per effect backoff, not one per reload
    static std::mutex effectMemoryToastMutex;
    static std::set<std::string> effectMemoryToastKeys;

    static void pushEffectMemoryToast(LogicalDevice* logicalDevice, const std::string& key,
                                      const std::string& message)
    {
        {
            std::lock_guard<std::mutex> lock(effectMemoryToastMutex);
            if (!effectMemoryToastKeys.insert(key).second)
                return;
        }
        Logger::warn(message);
        if (logicalDevice && logicalDevice->imguiOverlay)
            logicalDevice->imguiOverlay->pushToast(LogLevel::Warn, message);
    }

    static std::string formatEffectScale(float value)
    {
        std::ostringstream out;
        out << value;
        return out.str();
    }

    // Helper function to create effects for a swapchain
    // This centralizes the effect creation logic used by both initial swapchain setup and hot-reload
    void createEffectsForSwapchain(
        LogicalSwapchain* logicalSwapchain,
        LogicalDevice* logicalDevice,
        Config* config,
        const std::vector<std::string>& effectStrings,
        bool checkEnabledState = true)
    {
        const bool useMutableFormat = logicalSwapchain->useMutableFormat;
        const bool hudCompose = logicalSwapchain->hud.initialized;
        const bool writeToSwapchain = useMutableFormat && !hudCompose;

        if (logicalSwapchain->imageCount == 0)
        {
            Logger::err("Cannot create effects for swapchain with imageCount=0");
            return;
        }

        logicalSwapchain->activeChainSlots = 0;

        std::vector<std::string> activeEffects;
        activeEffects.reserve(effectStrings.size());
        for (const auto& name : effectStrings)
        {
            const bool failed = effectRegistry.hasEffectFailed(name);
            const bool disabled = checkEnabledState && !effectRegistry.isEffectEnabled(name);
            if (!failed && !disabled)
                activeEffects.push_back(name);
        }

        if (activeEffects.empty())
        {
            if (!hudCompose)
            {
                std::vector<VkImage> firstImages(logicalSwapchain->fakeImages.begin(),
                                                 logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount);
                logicalSwapchain->effects.push_back(std::make_shared<TransferEffect>(
                    logicalDevice, logicalSwapchain->format, logicalSwapchain->imageExtent,
                    firstImages, logicalSwapchain->images, config));
            }
            return;
        }

        const size_t requiredSlots = activeEffects.size() + 1;
        const size_t requiredFakeImages = static_cast<size_t>(logicalSwapchain->imageCount) * requiredSlots;
        if (logicalSwapchain->fakeImages.size() < requiredFakeImages)
        {
            Logger::err("Insufficient fake images for effect chain: have "
                        + std::to_string(logicalSwapchain->fakeImages.size()) + ", need "
                        + std::to_string(requiredFakeImages));
            return;
        }

        auto slotImages = [&](size_t slot) {
            return std::vector<VkImage>(logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount * slot,
                                        logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount * (slot + 1));
        };

        for (uint32_t i = 0; i < activeEffects.size(); i++)
        {
            Logger::debug("creating effect " + std::to_string(i) + ": " + activeEffects[i]);

            std::vector<VkImage> firstImages = slotImages(i);
            std::vector<VkImage> secondImages;
            if (i == activeEffects.size() - 1)
                secondImages = writeToSwapchain ? logicalSwapchain->images : slotImages(activeEffects.size());
            else
                secondImages = slotImages(i + 1);

            const std::string& effectName = activeEffects[i];

            // reshadefx can signal on bad input; scaled targets can exhaust
            // vram. retry a signal once, back the scale off on oom.
            std::string effectPath = effectRegistry.getEffectFilePath(effectName);
            auto customDefs = effectRegistry.getPreprocessorDefs(effectName);

            bool effectCreated = false;
            bool compilerSignalRetried = false;
            bool memoryBackedOff = false;
            float scaleOverride = 0.0f;
            std::string effectFailure;

            while (!effectCreated)
            {
                installCrashHandlers();
                if (sigsetjmp(signalJmpBuf, 1) != 0)
                {
                    signalJmpActive = 0;
                    const std::string sigName = (caughtSignal == SIGFPE) ? "SIGFPE"
                        : (caughtSignal == SIGABRT) ? "SIGABRT"
                        : (caughtSignal == SIGSEGV) ? "SIGSEGV" : "SIGNAL";
                    effectFailure = sigName + " during shader compilation";
                    if (!compilerSignalRetried)
                    {
                        compilerSignalRetried = true;
                        Logger::warn("Caught " + sigName + " creating ReshadeEffect " + effectName
                                     + "; retrying once");
                        continue;
                    }
                    Logger::err("Caught " + sigName + " creating ReshadeEffect " + effectName
                                + " again; disabling this effect");
                    break;
                }

                signalJmpActive = 1;
                try
                {
                    auto reshadeEffect = std::make_shared<ReshadeEffect>(
                        logicalDevice, logicalSwapchain->format,
                        logicalSwapchain->swapchainCreateInfo.imageColorSpace,
                        logicalSwapchain->imageExtent,
                        firstImages, secondImages, &effectRegistry, effectName, effectPath, customDefs,
                        effectRegistry.effectUniformsBaked(effectName), scaleOverride);
                    logicalSwapchain->effects.push_back(reshadeEffect);
                    if (reshadeEffect->getOutputWrites() == 0)
                    {
                        Logger::debug("deterministic forwarding for zero-output-write effect: " + effectName);
                        logicalSwapchain->effects.push_back(std::make_shared<TransferEffect>(logicalDevice, logicalSwapchain->format, logicalSwapchain->imageExtent,
                                               firstImages, secondImages, config));
                    }
                    effectCreated = true;
                }
                catch (const EffectOutOfMemory& e)
                {
                    signalJmpActive = 0;
                    effectFailure = e.what();
                    if (e.attemptedScale > 1.0f && !memoryBackedOff)
                    {
                        memoryBackedOff = true;
                        scaleOverride = 1.0f;
                        pushEffectMemoryToast(
                            logicalDevice, effectName + ":scale",
                            effectName + " requested render scale " + formatEffectScale(e.attemptedScale)
                                + ", but there's not enough memory. Backing off to 1.");
                        // drain the failed attempt before using less memory
                        if (waitQueueIdleBounded(logicalDevice, "effect memory retry", 250))
                            DeferredDestroyQueue::instance().flush(logicalDevice);
                        continue;
                    }

                    pushEffectMemoryToast(logicalDevice, effectName + ":disabled",
                                          "Not enough memory for " + effectName + ". Backing off.");
                    if (waitQueueIdleBounded(logicalDevice, "effect memory disable", 250))
                        DeferredDestroyQueue::instance().flush(logicalDevice);
                    break;
                }
                catch (const std::exception& e)
                {
                    signalJmpActive = 0;
                    effectFailure = e.what();
                    Logger::err("Failed to create ReshadeEffect " + effectName + ": " + e.what());
                    break;
                }
                signalJmpActive = 0;
            }

            if (!effectCreated)
            {
                if (!effectFailure.empty())
                    effectRegistry.setEffectError(effectName, effectFailure);
                logicalSwapchain->effects.push_back(std::make_shared<TransferEffect>(
                    logicalDevice, logicalSwapchain->format, logicalSwapchain->imageExtent,
                    firstImages, secondImages, config));
            }
        }

        logicalSwapchain->activeChainSlots = activeEffects.size();

        if (!writeToSwapchain && !hudCompose)
        {
            logicalSwapchain->effects.push_back(std::make_shared<TransferEffect>(
                logicalDevice, logicalSwapchain->format, logicalSwapchain->imageExtent,
                slotImages(activeEffects.size()), logicalSwapchain->images, config));
        }
    }

    // Helper function to reload effects for a swapchain (for hot-reload)
    void reloadEffectsForSwapchain(LogicalSwapchain* logicalSwapchain, Config* config,
                                   const std::vector<std::string>& activeEffects = {})
    {
        LogicalDevice* logicalDevice = logicalSwapchain->logicalDevice;

        // a reload destroys the old effects and frees their command buffers;
        // both can still be executing, so take the idle before touching either.
        if (!waitQueueIdleBounded(logicalDevice, "effect reload", 2000))
        {
            Logger::warn("reloadEffectsForSwapchain: queue busy; keeping existing effects");
            return;
        }

        // Clear effects (command buffers will be freed by reallocateCommandBuffers)
        logicalSwapchain->effects.clear();
        logicalSwapchain->defaultTransfer.reset();

        // free the old generation before allocating the new one
        DeferredDestroyQueue::instance().flush(logicalDevice);

        // Use provided active effects list directly - no fallback to config
        // Registry is the single source of truth (initialized at first swapchain creation)
        std::vector<std::string> effectStrings = activeEffects;

        // Check if we have enough fake images for the effects
        // Fake images are allocated at swapchain creation based on maxEffectSlots
        if (effectStrings.size() > logicalSwapchain->maxEffectSlots)
        {
            Logger::warn("Cannot add more effects than maxEffectSlots (" +
                        std::to_string(effectStrings.size()) + " > " + std::to_string(logicalSwapchain->maxEffectSlots) +
                        "). Increase maxEffects in config.");
            effectStrings.resize(logicalSwapchain->maxEffectSlots);
        }

        Logger::info("reloading " + std::to_string(effectStrings.size()) + " effects");

        // Create effects using centralized helper
        createEffectsForSwapchain(logicalSwapchain, logicalDevice, config, effectStrings, true);
        Hud::refresh(logicalSwapchain, logicalSwapchain->activeChainSlots);

        // Create default transfer effect (needed for no-effect command buffers)
        logicalSwapchain->defaultTransfer = std::make_shared<TransferEffect>(
            logicalDevice,
            logicalSwapchain->format,
            logicalSwapchain->imageExtent,
            std::vector<VkImage>(logicalSwapchain->fakeImages.begin(), logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount),
            logicalSwapchain->images,
            config);

        // Free old command buffers and allocate/write new ones
        DepthState depth = getDepthState(logicalDevice);
        if (!reallocateCommandBuffers(logicalDevice, logicalSwapchain, depth, 2000))
        {
            // The old effect buffers still reference the effects cleared and
            // flushed above; submitting them is a use-after-free (device lost
            // or a driver crash). The no-effect buffers only copy between
            // swapchain-owned images, so present those, and let the deferred
            // depth rebuild retry the reallocation on later presents.
            logicalSwapchain->depthReallocPending = true;
            Logger::err("reloadEffectsForSwapchain: command buffers were not rebuilt; "
                        "presenting without effects until the rebuild succeeds");
        }
        else
            Logger::info("effects reloaded successfully");
    }

    // Reload effects for all swapchains belonging to a device
    void reloadAllSwapchains(LogicalDevice* logicalDevice, const std::vector<std::string>& activeEffects)
    {
        bool reloaded = false;
        for (auto& [_, logicalSwapchain] : swapchainMap)
        {
            if (!logicalSwapchain->fakeImages.empty()
                && (!logicalDevice || logicalSwapchain->logicalDevice == logicalDevice))
            {
                reloadEffectsForSwapchain(logicalSwapchain.get(), config.get(), activeEffects);
                reloaded = true;
            }
        }

        // Every reload handed the retired effects' handles to the deferred queue.
        // The caller's fence gate proved the effect submissions finished, but the
        // queue is global and this is a free of device memory, not a command
        // buffer: idle the queue first so nothing the GPU still reads is
        // destroyed. Without this, a reload orphans a whole effect's images until
        // the next swapchain teardown (a VRAM leak); draining without the idle is
        // a device loss.
        if (reloaded && logicalDevice)
        {
            // only flush once the idle completed; a stuck queue means the
            // releases have to wait for a later safe point, never run now
            if (waitQueueIdleBounded(logicalDevice, "effect reload flush"))
                DeferredDestroyQueue::instance().flush(logicalDevice);
        }
    }
    void updateArmedUniformSwaps(LogicalDevice* logicalDevice, ImGuiOverlay* overlay)
    {
        if (!logicalDevice || !overlay || !logicalDevice->imguiOverlay)
            return;

        bool liveActivity = overlay->hasLiveEditActivity();
        bool blocked = logicalDevice->pendingChainReload || logicalDevice->depthTransitionHold
            || logicalDevice->depthReallocPending;

        if (!logicalDevice->uniformSwapArmed && !blocked)
        {
            const std::set<std::string>& edited = overlay->getEditedEffectNames();

            if (liveActivity)
            {
                bool needLive = false;
                for (const auto& iter_swap : swapchainMap)
                {
                    const std::shared_ptr<LogicalSwapchain>& sc = iter_swap.second;
                    if (!sc || sc->logicalDevice != logicalDevice || sc->passthrough)
                        continue;
                    for (auto& effect : sc->effects)
                        if (auto* reshade = dynamic_cast<ReshadeEffect*>(effect.get());
                            reshade && reshade->isUniformCodegenBaked() && reshade->hasBakeableUniformValues()
                            && edited.count(reshade->getEffectName()))
                        {
                            needLive = true;
                            break;
                        }
                    if (needLive)
                        break;
                }
                if (needLive)
                {
                    logicalDevice->uniformSwapArmed = true;
                    logicalDevice->uniformSwapToLive = true;
                    logicalDevice->uniformSwapEffects.assign(edited.begin(), edited.end());
                }
            }
            else if (!edited.empty())
            {
                bool needBake = false;
                for (const auto& iter_swap : swapchainMap)
                {
                    const std::shared_ptr<LogicalSwapchain>& sc = iter_swap.second;
                    if (!sc || sc->logicalDevice != logicalDevice || sc->passthrough)
                        continue;
                    for (auto& effect : sc->effects)
                        if (auto* reshade = dynamic_cast<ReshadeEffect*>(effect.get());
                            reshade && !reshade->isUniformCodegenBaked() && reshade->hasBakeableUniformValues()
                            && edited.count(reshade->getEffectName()))
                        {
                            needBake = true;
                            break;
                        }
                    if (needBake)
                        break;
                }
                if (needBake)
                {
                    logicalDevice->uniformSwapArmed = true;
                    logicalDevice->uniformSwapToLive = false;
                    logicalDevice->uniformSwapEffects.assign(edited.begin(), edited.end());
                }
                else
                {
                    overlay->clearEditedEffectNames();
                }
            }
            return;
        }

        if (!logicalDevice->uniformSwapArmed)
            return;
        for (const auto& iter_swap : swapchainMap)
        {
            const std::shared_ptr<LogicalSwapchain>& sc = iter_swap.second;
            if (sc && sc->logicalDevice == logicalDevice && !sc->fakeImages.empty()
                && !depthRebuildFencesReady(logicalDevice, sc.get()))
                return;
        }

        const bool toLive = logicalDevice->uniformSwapToLive;
        bool rebuiltSomething = false;
        std::string rebuiltNames;
        for (const auto& iter_swap : swapchainMap)
        {
            const std::shared_ptr<LogicalSwapchain>& sc = iter_swap.second;
            if (!sc || sc->logicalDevice != logicalDevice || sc->passthrough || sc->fakeImages.empty())
                continue;
            LogicalSwapchain* swap = sc.get();

            bool replacedAny = false;
            for (size_t i = 0; i < swap->effects.size(); ++i)
            {
                const std::shared_ptr<Effect>& effect = swap->effects[i];
                ReshadeEffect* reshade = dynamic_cast<ReshadeEffect*>(effect.get());
                if (!reshade || !reshade->hasBakeableUniformValues())
                    continue;
                if (reshade->isUniformCodegenBaked() == toLive)
                    continue;
                if (std::find(logicalDevice->uniformSwapEffects.begin(), logicalDevice->uniformSwapEffects.end(),
                              reshade->getEffectName()) == logicalDevice->uniformSwapEffects.end())
                    continue;
                effectRegistry.setEffectUniformsBaked(reshade->getEffectName(), toLive);

                installCrashHandlers();
                if (sigsetjmp(signalJmpBuf, 1) != 0)
                {
                    signalJmpActive = 0;
                    Logger::err("compiler signal while rebuilding uniform binding for "
                                + reshade->getEffectName());
                    effectRegistry.setEffectError(reshade->getEffectName(), "signal during rebuild");
                    continue;
                }
                signalJmpActive = 1;
                try
                {
                    const std::string effectName = reshade->getEffectName();
                    auto rebuilt = std::make_shared<ReshadeEffect>(
                        logicalDevice,
                        swap->format,
                        swap->swapchainCreateInfo.imageColorSpace,
                        swap->imageExtent,
                        reshade->chainInputImages(),
                        reshade->chainOutputImages(),
                        &effectRegistry,
                        effectName,
                        effectRegistry.getEffectFilePath(effectName),
                        effectRegistry.getPreprocessorDefs(effectName),
                        toLive);
                    swap->effects[i] = rebuilt;
                    replacedAny = true;
                    if (!rebuiltNames.empty())
                        rebuiltNames += ", ";
                    rebuiltNames += effectName;
                }
                catch (const std::exception& e)
                {
                    Logger::err("uniform swap rebuild failed for " + reshade->getEffectName() + ": " + e.what());
                    effectRegistry.setEffectError(reshade->getEffectName(), e.what());
                }
                catch (...)
                {
                    Logger::err("uniform swap rebuild failed for " + reshade->getEffectName());
                    effectRegistry.setEffectError(reshade->getEffectName(), "unknown error during rebuild");
                }
                signalJmpActive = 0;
            }

            if (!replacedAny)
                continue;

            rebuiltSomething = true;
            DepthState depth = getDepthState(logicalDevice);
            if (!reallocateCommandBuffers(logicalDevice, swap, depth, 2000))
            {
                // the replaced effects are already gone from the chain, so the
                // old effect buffers must not be submitted again, and a retry
                // of this swap would find nothing left to replace and never
                // rebuild them. Hand the rebuild to the deferred depth path,
                // which presents the no-effect buffers until it succeeds.
                swap->depthReallocPending = true;
                Logger::warn("uniform swap: command buffers busy; rebuilding on a later present");
                continue;
            }
            Logger::info("uniform swap " + std::string(toLive ? "-> live" : "-> baked") + ": " + rebuiltNames);
        }

        logicalDevice->uniformSwapArmed = false;
        logicalDevice->uniformSwapEffects.clear();

        if (!toLive)
            overlay->clearEditedEffectNames();

        if (rebuiltSomething)
            if (waitQueueIdleBounded(logicalDevice, "uniform swap release", 50))
                DeferredDestroyQueue::instance().flush(logicalDevice);
    }

    // Build and update overlay state for rendering
    void updateOverlayState(LogicalDevice* logicalDevice, bool effectsEnabled)
    {
        if (!logicalDevice->imguiOverlay || !logicalDevice->imguiOverlay->isVisible())
            return;

        OverlayState overlayState;

        // No fallback to config - registry is the single source of truth
        // (initialized from config at first swapchain creation)

        getAvailableEffects(config.get(), overlayState.currentConfigEffects,
                            overlayState.defaultConfigEffects, overlayState.effectPaths);
        overlayState.configPath = config->getConfigFilePath();

        // Cache the filename extraction — config path rarely changes
        static std::string cachedConfigPath;
        static std::string cachedConfigName;
        if (overlayState.configPath != cachedConfigPath)
        {
            cachedConfigPath = overlayState.configPath;
            cachedConfigName = std::filesystem::path(cachedConfigPath).filename().string();
        }
        overlayState.configName = cachedConfigName;
        overlayState.effectsEnabled = effectsEnabled;

        // Ensure all selected effects are in the registry
        for (const auto& effectName : logicalDevice->imguiOverlay->getSelectedEffects())
        {
            if (effectRegistry.hasEffect(effectName))
                continue;
            auto pathIt = overlayState.effectPaths.find(effectName);
            std::string effectPath = (pathIt != overlayState.effectPaths.end()) ? pathIt->second : "";
            effectRegistry.ensureEffect(effectName, effectPath);
        }

        // Parameters now read directly from EffectRegistry, no need to pass via state
        logicalDevice->imguiOverlay->updateState(std::move(overlayState));
    }

    // Submit the pre-overlay capture (if asked) and the overlay command buffer,
    // in that order. returns semaphore to wait on
    VkResult submitOverlayFrame(LogicalDevice* logicalDevice, LogicalSwapchain* swapchain,
                                uint32_t index, VkCommandBuffer preCommand, VkSemaphore& outSemaphore)
    {
        // Nothing is drawn: the frame the caller gets back still waits on
        // whatever produced the image it is about to present.
        outSemaphore = swapchain->semaphores[index];

        VkCommandBuffer overlayCmd = VK_NULL_HANDLE;
        if (logicalDevice->imguiOverlay)
            overlayCmd = logicalDevice->imguiOverlay->recordFrame(
                index, swapchain->images[index], swapchain->imageViews[index],
                swapchain->imageExtent.width, swapchain->imageExtent.height);

        VkCommandBuffer commandBuffers[2];
        uint32_t commandCount = 0;
        if (preCommand != VK_NULL_HANDLE)
            commandBuffers[commandCount++] = preCommand;
        if (overlayCmd != VK_NULL_HANDLE)
            commandBuffers[commandCount++] = overlayCmd;
        if (commandCount == 0)
            return VK_SUCCESS;

        // The wait must cover the capture blit's TRANSFER stage as well as the
        // overlay's colour output, or the blit could read the swapchain image
        // before the effect pass that produced it has finished writing.
        VkPipelineStageFlags overlayWaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo overlaySubmit = {};
        overlaySubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        overlaySubmit.waitSemaphoreCount = 1;
        overlaySubmit.pWaitSemaphores = &swapchain->semaphores[index];
        overlaySubmit.pWaitDstStageMask = &overlayWaitStage;
        overlaySubmit.commandBufferCount = commandCount;
        overlaySubmit.pCommandBuffers = commandBuffers;
        overlaySubmit.signalSemaphoreCount = 1;
        overlaySubmit.pSignalSemaphores = &swapchain->overlaySemaphores[index];

        // Use fence to track the overlay command buffer's completion (prevents
        // reuse while in flight); the capture buffer is recorded once and is
        // safe to submit again as its previous use has completed by now.
        VkFence overlayFence = overlayCmd != VK_NULL_HANDLE && logicalDevice->imguiOverlay
            ? logicalDevice->imguiOverlay->getCommandBufferFence(index) : VK_NULL_HANDLE;
        recordSubmittedBatch(logicalDevice, "overlay", index,
                             swapchain->semaphores[index], swapchain->overlaySemaphores[index], overlayFence);
        VkResult vr = submitToQueue(logicalDevice, logicalDevice->queue, 1, &overlaySubmit, overlayFence);
        if (vr == VK_SUCCESS)
            outSemaphore = swapchain->overlaySemaphores[index];

        return vr;
    }

    VkResult VKAPI_CALL VKIntox_CreateInstance(const VkInstanceCreateInfo*  pCreateInfo,
                                                const VkAllocationCallbacks* pAllocator,
                                                VkInstance*                  pInstance)
    {
        VkLayerInstanceCreateInfo* layerCreateInfo = (VkLayerInstanceCreateInfo*) pCreateInfo->pNext;

        // step through the chain of pNext until we get to the link info
        while (layerCreateInfo
               && (layerCreateInfo->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || layerCreateInfo->function != VK_LAYER_LINK_INFO))
        {
            layerCreateInfo = (VkLayerInstanceCreateInfo*) layerCreateInfo->pNext;
        }

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateInstance"; });
        if (layerCreateInfo == nullptr)
        {
            // No loader instance create info
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        PFN_vkGetInstanceProcAddr gpa = layerCreateInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
        // move chain on for next layer
        layerCreateInfo->u.pLayerInfo = layerCreateInfo->u.pLayerInfo->pNext;

        PFN_vkCreateInstance createFunc = (PFN_vkCreateInstance) gpa(VK_NULL_HANDLE, "vkCreateInstance");

        VkInstanceCreateInfo modifiedCreateInfo = *pCreateInfo;
        VkApplicationInfo    appInfo;
        if (modifiedCreateInfo.pApplicationInfo)
        {
            appInfo = *(modifiedCreateInfo.pApplicationInfo);
            if (appInfo.apiVersion < VK_API_VERSION_1_1)
            {
                appInfo.apiVersion = VK_API_VERSION_1_1;
            }
        }
        else
        {
            appInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            appInfo.pNext              = nullptr;
            appInfo.pApplicationName   = nullptr;
            appInfo.applicationVersion = 0;
            appInfo.pEngineName        = nullptr;
            appInfo.engineVersion      = 0;
            appInfo.apiVersion         = VK_API_VERSION_1_1;
        }

        modifiedCreateInfo.pApplicationInfo = &appInfo;
        VkResult ret                        = createFunc(&modifiedCreateInfo, pAllocator, pInstance);

        if (ret != VK_SUCCESS)
        {
            // *pInstance is only valid on VK_SUCCESS, and the maps key on the handle
            Logger::err("vkCreateInstance failed: " + std::to_string(ret));
            return ret;
        }

        // fetch our own dispatch table for the functions we need, into the next layer
        InstanceDispatch dispatchTable;
        fillDispatchTableInstance(*pInstance, gpa, &dispatchTable);

        // store the table by key
        {
            scoped_lock l(globalLock);
            void* instanceKey = GetKey(*pInstance);
            instanceDispatchMap[instanceKey] = dispatchTable;
            instanceMap[instanceKey]         = *pInstance;
            instanceVersionMap[instanceKey]  = modifiedCreateInfo.pApplicationInfo->apiVersion;
            if (primaryInstanceDispatchKey == nullptr)
                primaryInstanceDispatchKey = const_cast<void*>(instanceKey);
        }

        return ret;
    }

    void VKAPI_CALL VKIntox_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator)
    {
        if (!instance)
            return;

        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroyInstance"; });
        auto it = instanceDispatchMap.find(GetKey(instance));
        if (it == instanceDispatchMap.end())
        {
            // Not created through this layer; nothing we can safely do
            VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroyInstance: instance not tracked by this layer, skipping"; });
            return;
        }

        InstanceDispatch dispatchTable = it->second;

        dispatchTable.DestroyInstance(instance, pAllocator);

        if (primaryInstanceDispatchKey && primaryInstanceDispatchKey == GetKey(instance))
            primaryInstanceDispatchKey = nullptr;
        instanceDispatchMap.erase(GetKey(instance));
        instanceMap.erase(GetKey(instance));
        instanceVersionMap.erase(GetKey(instance));
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_EnumeratePhysicalDevices(VkInstance instance,
                                                                    uint32_t* pPhysicalDeviceCount,
                                                                    VkPhysicalDevice* pPhysicalDevices)
    {
        scoped_lock l(globalLock);

        auto it = instanceDispatchMap.find(GetKey(instance));
        if (it == instanceDispatchMap.end() || !it->second.EnumeratePhysicalDevices)
            return VK_ERROR_INITIALIZATION_FAILED;

        const VkResult result =
            it->second.EnumeratePhysicalDevices(instance, pPhysicalDeviceCount, pPhysicalDevices);
        if ((result == VK_SUCCESS || result == VK_INCOMPLETE)
            && pPhysicalDevices != nullptr && pPhysicalDeviceCount != nullptr)
        {
            for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i)
                if (pPhysicalDevices[i] != VK_NULL_HANDLE)
                    physicalDeviceInstanceKey[GetKey(pPhysicalDevices[i])] = GetKey(instance);
        }
        return result;
    }

    VkResult VKAPI_CALL VKIntox_CreateDevice(VkPhysicalDevice             physicalDevice,
                                              const VkDeviceCreateInfo*    pCreateInfo,
                                              const VkAllocationCallbacks* pAllocator,
                                              VkDevice*                    pDevice)
    {
        scoped_lock l(globalLock);
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateDevice"; });
        VkLayerDeviceCreateInfo* layerCreateInfo = (VkLayerDeviceCreateInfo*) pCreateInfo->pNext;

        // step through the chain of pNext until we get to the link info
        while (layerCreateInfo
               && (layerCreateInfo->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || layerCreateInfo->function != VK_LAYER_LINK_INFO))
        {
            layerCreateInfo = (VkLayerDeviceCreateInfo*) layerCreateInfo->pNext;
        }

        if (layerCreateInfo == nullptr)
        {
            // No loader instance create info
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        void* instanceKey = GetKey(physicalDevice);
        if (auto mapping = physicalDeviceInstanceKey.find(instanceKey);
            mapping != physicalDeviceInstanceKey.end())
            instanceKey = mapping->second;

        auto instanceIt = instanceDispatchMap.find(instanceKey);
        if (instanceIt == instanceDispatchMap.end())
        {
            Logger::err("vkCreateDevice: physical device has no tracked instance");
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const InstanceDispatch instanceDispatch = instanceIt->second;

        PFN_vkGetInstanceProcAddr gipa = layerCreateInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
        PFN_vkGetDeviceProcAddr   gdpa = layerCreateInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
        // move chain on for next layer
        layerCreateInfo->u.pLayerInfo = layerCreateInfo->u.pLayerInfo->pNext;

        PFN_vkCreateDevice createFunc = (PFN_vkCreateDevice) gipa(VK_NULL_HANDLE, "vkCreateDevice");

        // check and activate extentions
        uint32_t extensionCount = 0;

        std::vector<VkExtensionProperties> extensionProperties;

        {
            auto it = instanceDispatchMap.find(GetKey(physicalDevice));
            if (it != instanceDispatchMap.end())
            {
                VkResult res = it->second.EnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr);
                if (res != VK_SUCCESS || extensionCount == 0)
                {
                    Logger::warn("EnumerateDeviceExtensionProperties failed or no extensions");
                }
                else
                {
                    extensionProperties.resize(extensionCount);
                    res = it->second.EnumerateDeviceExtensionProperties(
                        physicalDevice, nullptr, &extensionCount, extensionProperties.data());
                    if (res != VK_SUCCESS)
                        Logger::warn("EnumerateDeviceExtensionProperties second call failed");
                }
            }
        }

        auto hasDeviceExtension = [&](const char* extensionName) {
            for (const VkExtensionProperties& properties : extensionProperties)
            {
                if (std::strcmp(properties.extensionName, extensionName) == 0)
                    return true;
            }
            return false;
        };

        const bool supportsMutableFormat = hasDeviceExtension("VK_KHR_swapchain_mutable_format");
        const bool supportsNvCheckpointExt = hasDeviceExtension(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        const bool supportsNvDiagnosticsConfigExt = hasDeviceExtension(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
        const bool supportsDeviceFaultExt = hasDeviceExtension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        const bool gpuCrashDiagnosticsRequested = isGpuCrashDiagEnabled();
        if (supportsMutableFormat)
            Logger::debug("device supports VK_KHR_swapchain_mutable_format");

        bool hasMutableEnvOverride = false;
        bool mutableRequested = getMutableSwapchainEnvOverride(hasMutableEnvOverride, true);

        VkPhysicalDeviceProperties deviceProps;
        instanceDispatch.GetPhysicalDeviceProperties(physicalDevice, &deviceProps);

        VkDeviceCreateInfo       modifiedCreateInfo = *pCreateInfo;
        std::vector<const char*> enabledExtensionNames;
        if (modifiedCreateInfo.enabledExtensionCount)
        {
            enabledExtensionNames = std::vector<const char*>(modifiedCreateInfo.ppEnabledExtensionNames,
                                                             modifiedCreateInfo.ppEnabledExtensionNames + modifiedCreateInfo.enabledExtensionCount);
        }

        if (supportsMutableFormat && mutableRequested)
        {
            Logger::debug("activating mutable_format");
            addUniqueCString(enabledExtensionNames, "VK_KHR_swapchain_mutable_format");
        }
        else if (hasMutableEnvOverride)
        {
            Logger::info(std::string("Mutable swapchain device extension set via VKINTOX_ENABLE_MUTABLE_SWAPCHAIN=") + (mutableRequested ? "1" : "0"));
        }
        if (deviceProps.apiVersion < VK_API_VERSION_1_2 || instanceVersionMap[instanceKey] < VK_API_VERSION_1_2)
        {
            addUniqueCString(enabledExtensionNames, "VK_KHR_image_format_list");
        }

        bool enableNvCheckpoints = false;
        bool enableNvDiagnosticsConfig = false;
        bool enableDeviceFault = false;
        bool enableDeviceFaultFeature = false;
        VkPhysicalDeviceFaultFeaturesEXT faultFeatureEnable = {};
        VkDeviceDiagnosticsConfigCreateInfoNV diagnosticsConfigInfo = {};
        if (gpuCrashDiagnosticsRequested)
        {
            if (supportsNvCheckpointExt)
            {
                addUniqueCString(enabledExtensionNames, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
                enableNvCheckpoints = true;
            }
            else
            {
                Logger::warn("VKINTOX_GPU_CRASH_DIAGNOSTICS=1 but VK_NV_device_diagnostic_checkpoints is not supported by this device");
            }

            if (supportsNvDiagnosticsConfigExt)
            {
                addUniqueCString(enabledExtensionNames, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
                enableNvDiagnosticsConfig = true;
            }
            else
            {
                Logger::warn("VKINTOX_GPU_CRASH_DIAGNOSTICS=1 but VK_NV_device_diagnostics_config is not supported by this device");
            }

            if (supportsDeviceFaultExt)
            {
                addUniqueCString(enabledExtensionNames, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
                enableDeviceFault = true;
            }
            else
            {
                Logger::warn("VKINTOX_GPU_CRASH_DIAGNOSTICS=1 but VK_EXT_device_fault is not supported by this device");
            }
        }
        // FG frame generation moves frames across two Vulkan devices through
        // exported fds. Extension names and the optional timeline feature are
        // queried separately; Vulkan 1.2 does not imply that the KHR extension
        // name is advertised.
        const bool fgExternalMemoryOk = hasDeviceExtension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)
            && hasDeviceExtension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
        const bool fgTimelineExtOk = hasDeviceExtension(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        bool fgTimelineFeatureSupported = false;

        modifiedCreateInfo.ppEnabledExtensionNames = enabledExtensionNames.data();
        modifiedCreateInfo.enabledExtensionCount   = enabledExtensionNames.size();

        // Active needed Features
        //
        // These are requested on top of whatever the application asked for, but
        // only when the physical device actually supports them. Intel's Gen9
        // iGPUs (UHD 620/630, Comet Lake GT2) report
        // shaderStorageImageReadWithoutFormat as false, and forcing it on made
        // vkCreateDevice fail with VK_ERROR_FEATURE_NOT_PRESENT. The application
        // then carried on with an invalid device handle and crashed inside
        // vkGetDeviceQueue.
        VkPhysicalDeviceFeatures supportedFeatures = {};
        if (instanceDispatch.GetPhysicalDeviceFeatures2)
        {
            VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timelineQuery{};
            timelineQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR;
            VkPhysicalDeviceFeatures2 features2 = {};
            features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            if (fgTimelineExtOk || deviceProps.apiVersion >= VK_API_VERSION_1_2)
                features2.pNext = &timelineQuery;
            instanceDispatch.GetPhysicalDeviceFeatures2(physicalDevice, &features2);
            supportedFeatures = features2.features;
            fgTimelineFeatureSupported = timelineQuery.timelineSemaphore == VK_TRUE;
        }

        if (fgExternalMemoryOk && fgTimelineFeatureSupported)
        {
            addUniqueCString(enabledExtensionNames, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
            addUniqueCString(enabledExtensionNames, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
            if (fgTimelineExtOk)
                addUniqueCString(enabledExtensionNames, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        }
        else if (settingsManager.getFgEnabled())
        {
            Logger::warn("FG is enabled but this device lacks supported external-memory or timeline-semaphore functionality");
        }
        modifiedCreateInfo.ppEnabledExtensionNames = enabledExtensionNames.data();
        modifiedCreateInfo.enabledExtensionCount   = enabledExtensionNames.size();

        VkPhysicalDeviceFeatures deviceFeatures = {};
        if (modifiedCreateInfo.pEnabledFeatures)
        {
            deviceFeatures = *(modifiedCreateInfo.pEnabledFeatures);
        }
        deviceFeatures.shaderImageGatherExtended =
            deviceFeatures.shaderImageGatherExtended || supportedFeatures.shaderImageGatherExtended;
        deviceFeatures.shaderStorageImageReadWithoutFormat =
            deviceFeatures.shaderStorageImageReadWithoutFormat || supportedFeatures.shaderStorageImageReadWithoutFormat;
        deviceFeatures.shaderStorageImageWriteWithoutFormat =
            deviceFeatures.shaderStorageImageWriteWithoutFormat || supportedFeatures.shaderStorageImageWriteWithoutFormat;
        modifiedCreateInfo.pEnabledFeatures      = &deviceFeatures;

        if (!supportedFeatures.shaderImageGatherExtended)
            Logger::warn("device does not support shaderImageGatherExtended; effects that need it will fail to compile");
        if (!supportedFeatures.shaderStorageImageReadWithoutFormat)
            Logger::warn("device does not support shaderStorageImageReadWithoutFormat; effects that need it will fail to compile");
        if (!supportedFeatures.shaderStorageImageWriteWithoutFormat)
            Logger::warn("device does not support shaderStorageImageWriteWithoutFormat; effects that need it will fail to compile");

        void* extendedDevicePNext = const_cast<void*>(modifiedCreateInfo.pNext);

        if (enableDeviceFault && !pNextChainContainsSType(modifiedCreateInfo.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT))
        {
            VkPhysicalDeviceFaultFeaturesEXT faultFeatureQuery = {};
            faultFeatureQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
            VkPhysicalDeviceFeatures2 featureQuery = {};
            featureQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            featureQuery.pNext = &faultFeatureQuery;
            if (instanceDispatch.GetPhysicalDeviceFeatures2)
            {
                instanceDispatch.GetPhysicalDeviceFeatures2(physicalDevice, &featureQuery);
                if (faultFeatureQuery.deviceFault == VK_TRUE)
                {
                    faultFeatureEnable = {};
                    faultFeatureEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
                    faultFeatureEnable.deviceFault = VK_TRUE;
                    faultFeatureEnable.pNext = extendedDevicePNext;
                    extendedDevicePNext = &faultFeatureEnable;
                    enableDeviceFaultFeature = true;
                }
                else
                {
                    Logger::warn("VK_EXT_device_fault is present but deviceFault feature is not supported");
                }
            }
            else
            {
                Logger::warn("Cannot query VkPhysicalDeviceFaultFeaturesEXT (vkGetPhysicalDeviceFeatures2 unavailable)");
            }
        }
        else if (enableDeviceFault)
        {
            enableDeviceFaultFeature = true;
        }

        if (enableNvDiagnosticsConfig && !pNextChainContainsSType(modifiedCreateInfo.pNext, VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV))
        {
            diagnosticsConfigInfo = {};
            diagnosticsConfigInfo.sType = VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV;
            diagnosticsConfigInfo.flags =
                VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_AUTOMATIC_CHECKPOINTS_BIT_NV
                | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_SHADER_ERROR_REPORTING_BIT_NV;
            diagnosticsConfigInfo.pNext = extendedDevicePNext;
            extendedDevicePNext = &diagnosticsConfigInfo;
        }

        // FG timeline semaphore feature for the engine's pacing signal
        VkPhysicalDeviceTimelineSemaphoreFeaturesKHR fgTimelineFeature{};
        if (fgExternalMemoryOk && fgTimelineFeatureSupported &&
            !pNextChainContainsSType(extendedDevicePNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR)
            && !pNextChainContainsSType(extendedDevicePNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES))
        {
            fgTimelineFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR;
            fgTimelineFeature.timelineSemaphore = VK_TRUE;
            fgTimelineFeature.pNext = extendedDevicePNext;
            extendedDevicePNext = &fgTimelineFeature;
        }

        modifiedCreateInfo.pNext = extendedDevicePNext;

        // One extra queue in the layer's graphics family, owned by the FG
        // presenter thread. Presenting generated frames on a schedule needs a
        // second thread, and that thread must not share a queue with the
        // game's own submits (queues are externally synchronized).
        std::vector<VkDeviceQueueCreateInfo> fgQueueInfos;
        std::vector<float> fgQueuePriorities;
        int fgPresentFamily = -1;
        uint32_t fgPresentIndex = 0;
        bool fgWorkQueueRequested = false;
        if (FrameGen::engineAvailable() && pCreateInfo->queueCreateInfoCount > 0)
        {
            uint32_t familyCount = 0;
            instanceDispatchMap[GetKey(physicalDevice)].GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
            std::vector<VkQueueFamilyProperties> families(familyCount);
            instanceDispatchMap[GetKey(physicalDevice)].GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
            fgQueueInfos.assign(pCreateInfo->pQueueCreateInfos, pCreateInfo->pQueueCreateInfos + pCreateInfo->queueCreateInfoCount);
            for (auto& info : fgQueueInfos)
            {
                if (info.queueFamilyIndex >= familyCount
                    || !(families[info.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    continue;
                if (info.queueCount < families[info.queueFamilyIndex].queueCount && info.flags == 0)
                {
                    // one queue for paced presents, and a second for FG GPU
                    // work when the family has room
                    fgWorkQueueRequested = info.queueCount + 2 <= families[info.queueFamilyIndex].queueCount;
                    fgQueuePriorities.assign(info.pQueuePriorities, info.pQueuePriorities + info.queueCount);
                    fgQueuePriorities.push_back(1.0f);
                    if (fgWorkQueueRequested)
                        fgQueuePriorities.push_back(1.0f);
                    fgPresentFamily = static_cast<int>(info.queueFamilyIndex);
                    fgPresentIndex = info.queueCount;
                    info.queueCount += fgWorkQueueRequested ? 2 : 1;
                    info.pQueuePriorities = fgQueuePriorities.data();
                    modifiedCreateInfo.pQueueCreateInfos = fgQueueInfos.data();
                }
                break;  // the layer works on the first graphics family only
            }
        }

        VkResult ret = createFunc(physicalDevice, &modifiedCreateInfo, pAllocator, pDevice);

        if (ret != VK_SUCCESS)
            return ret;

        auto logicalDevice = std::make_shared<LogicalDevice>();
        logicalDevice->vki                   = instanceDispatch;
        logicalDevice->device                = *pDevice;
        logicalDevice->physicalDevice        = physicalDevice;
        logicalDevice->instance              = instanceMap[instanceKey];
        logicalDevice->queue                 = VK_NULL_HANDLE;
        logicalDevice->queueFamilyIndex      = 0;
        logicalDevice->commandPool           = VK_NULL_HANDLE;
        logicalDevice->supportsMutableFormat = supportsMutableFormat && mutableRequested;
        logicalDevice->isNvidiaGpu           = (deviceProps.vendorID == 0x10DE);
        logicalDevice->gpuCrashDiagnosticsEnabled = gpuCrashDiagnosticsRequested;
        logicalDevice->supportsNvDiagnosticCheckpoints = enableNvCheckpoints;
        logicalDevice->supportsNvDiagnosticsConfig = enableNvDiagnosticsConfig;
        logicalDevice->supportsDeviceFaultExt = enableDeviceFault && enableDeviceFaultFeature;

        fillDispatchTableDevice(*pDevice, gdpa, &logicalDevice->vkd);

        // Query supported depth resolve modes once (VK_KHR_depth_resolve_mode,
        // core since 1.2). Drives the MSAA depth resolve path selection and the
        // Advanced UI mode selector. Every implementation must support at least
        // SAMPLE_ZERO, so this never stays 0 on a conformant driver.
        {
            VkPhysicalDeviceDepthStencilResolveProperties resolveProps = {};
            resolveProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES;
            // the core PCIE struct is missing from our vulkan headers; VK_EXT_pci_bus_info
            // has the same layout and sType
            VkPhysicalDevicePCIBusInfoPropertiesEXT pcieProps = {};
            pcieProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
            VkPhysicalDeviceDriverProperties driverProps = {};
            driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
            VkPhysicalDeviceProperties2 props2 = {};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &resolveProps;
            resolveProps.pNext = &pcieProps;
            pcieProps.pNext = &driverProps;
            if (instanceDispatch.GetPhysicalDeviceProperties2)
            {
                instanceDispatch.GetPhysicalDeviceProperties2(physicalDevice, &props2);
                logicalDevice->supportedDepthResolveModes = resolveProps.supportedDepthResolveModes;
                if (logicalDevice->supportedDepthResolveModes == 0)
                    logicalDevice->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;

                // identity + driver string, for the Diagnostics GPU card
                logicalDevice->gpuName      = props2.properties.deviceName;
                logicalDevice->gpuApiVersion = props2.properties.apiVersion;
                logicalDevice->gpuVendorId   = props2.properties.vendorID;
                if (driverProps.driverName[0] || driverProps.driverInfo[0])
                {
                    std::string info = driverProps.driverName;
                    if (driverProps.driverInfo[0])
                    {
                        if (!info.empty()) info += " ";
                        info += driverProps.driverInfo;
                    }
                    logicalDevice->gpuDriverInfo = info;
                }
                if (pcieProps.pciDomain != 0 || pcieProps.pciBus != 0 || pcieProps.pciDevice != 0 || pcieProps.pciFunction != 0)
                {
                    char slot[32] = {};
                    snprintf(slot, sizeof(slot), "%04x:%02x:%02x.%x",
                             pcieProps.pciDomain, pcieProps.pciBus, pcieProps.pciDevice, pcieProps.pciFunction);
                    logicalDevice->gpuPciSlot = slot;
                }
            }
            else
            {
                Logger::warn("vkGetPhysicalDeviceProperties2 unavailable; assuming SAMPLE_ZERO depth resolve only");
                logicalDevice->supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            }
            Logger::debug("supported depth resolve modes: " + std::to_string(logicalDevice->supportedDepthResolveModes));
        }

        if (logicalDevice->gpuCrashDiagnosticsEnabled)
        {
            if (logicalDevice->supportsNvDiagnosticCheckpoints
                && !(logicalDevice->vkd.GetQueueCheckpointDataNV || logicalDevice->vkd.GetQueueCheckpointData2NV))
            {
                Logger::warn("VK_NV_device_diagnostic_checkpoints enabled but checkpoint query entry points are unavailable");
                logicalDevice->supportsNvDiagnosticCheckpoints = false;
            }

            if (logicalDevice->supportsDeviceFaultExt && !logicalDevice->vkd.GetDeviceFaultInfoEXT)
            {
                Logger::warn("VK_EXT_device_fault enabled but vkGetDeviceFaultInfoEXT entry point is unavailable");
                logicalDevice->supportsDeviceFaultExt = false;
            }

            Logger::info(
                std::string("GPU crash diagnostics enabled (NV checkpoints=")
                + (logicalDevice->supportsNvDiagnosticCheckpoints ? "on" : "off")
                + ", NV diagnostics config=" + (logicalDevice->supportsNvDiagnosticsConfig ? "on" : "off")
                + ", device fault=" + (logicalDevice->supportsDeviceFaultExt ? "on" : "off") + ")");
        }

        uint32_t count;

        logicalDevice->vki.GetPhysicalDeviceQueueFamilyProperties(logicalDevice->physicalDevice, &count, nullptr);

        std::vector<VkQueueFamilyProperties> queueProperties(count);

        logicalDevice->vki.GetPhysicalDeviceQueueFamilyProperties(logicalDevice->physicalDevice, &count, queueProperties.data());
        for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++)
        {
            auto& queueInfo = pCreateInfo->pQueueCreateInfos[i];
            if (queueInfo.queueFamilyIndex < queueProperties.size()
                && (queueProperties[queueInfo.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            {
                logicalDevice->vkd.GetDeviceQueue(logicalDevice->device, queueInfo.queueFamilyIndex, 0, &logicalDevice->queue);

                VkCommandPoolCreateInfo commandPoolCreateInfo;
                commandPoolCreateInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                commandPoolCreateInfo.pNext            = nullptr;
                commandPoolCreateInfo.flags            = 0;
                commandPoolCreateInfo.queueFamilyIndex = queueInfo.queueFamilyIndex;

                Logger::debug("Found graphics capable queue");
                VkResult poolRes = logicalDevice->vkd.CreateCommandPool(logicalDevice->device, &commandPoolCreateInfo, nullptr, &logicalDevice->commandPool);
                if (poolRes != VK_SUCCESS)
                {
                    Logger::err("CreateCommandPool failed: " + std::to_string(poolRes));
                }
                logicalDevice->queueFamilyIndex = queueInfo.queueFamilyIndex;

                initializeDispatchTable(logicalDevice->queue, logicalDevice->device);

                if (fgPresentFamily == static_cast<int>(queueInfo.queueFamilyIndex))
                {
                    logicalDevice->vkd.GetDeviceQueue(logicalDevice->device, queueInfo.queueFamilyIndex,
                                                      fgPresentIndex, &logicalDevice->fgPresentQueue);
                    if (logicalDevice->fgPresentQueue != VK_NULL_HANDLE)
                    {
                        initializeDispatchTable(logicalDevice->fgPresentQueue, logicalDevice->device);
                        Logger::info("FG: dedicated present queue " + std::to_string(fgPresentIndex)
                                     + " in family " + std::to_string(queueInfo.queueFamilyIndex));
                    }
                    if (fgWorkQueueRequested)
                    {
                        logicalDevice->vkd.GetDeviceQueue(logicalDevice->device, queueInfo.queueFamilyIndex,
                                                          fgPresentIndex + 1, &logicalDevice->fgWorkQueue);
                        if (logicalDevice->fgWorkQueue != VK_NULL_HANDLE)
                        {
                            initializeDispatchTable(logicalDevice->fgWorkQueue, logicalDevice->device);
                            Logger::info("FG: dedicated work queue " + std::to_string(fgPresentIndex + 1));
                        }
                    }
                }

                break;
            }
        }

        if (!logicalDevice->queue)
        {
            Logger::err("Did not find a graphics queue! VKIntox requires a graphics-capable queue.");
            // Still register the device so destruction works, but effects won't function
        }
        // Compare the instance key, not the physical-device key. The loader can
        // reuse a physical-device dispatch pointer across instances, which made
        // a webview's device look primary and let it build an effect chain on
        // top of the game.
        logicalDevice->primaryInstance = primaryInstanceDispatchKey == nullptr
            || primaryInstanceDispatchKey == instanceKey;
        logicalDevice->effectsEnabled = logicalDevice->primaryInstance && !processIsPassthrough();
        deviceMap[GetKey(*pDevice)] = logicalDevice;
        republishDeviceDirectoryLocked();
        startQueueWatchdog(logicalDevice.get());

        return VK_SUCCESS;
    }

    LogicalDevice::~LogicalDevice()
    {
        queueWatchdogStop.store(true, std::memory_order_release);
        if (queueWatchdog.joinable())
            queueWatchdog.join();
    }

    void VKAPI_CALL VKIntox_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator)
    {
        if (!device)
            return;

        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroyDevice"; });

        auto devIt = deviceMap.find(GetKey(device));
        if (devIt == deviceMap.end() || !devIt->second)
        {
            // Not created through this layer; nothing to clean up
            return;
        }
        LogicalDevice* logicalDevice = devIt->second.get();
        stopQueueWatchdog(logicalDevice);

        // Last chance to release anything still queued: once the device below is
        // destroyed, calling Vulkan against it is undefined behaviour, so the
        // queue is drained while the handle is still valid. Swapchain destruction
        // will normally have flushed already; this covers the paths that destroy
        // the device without a swapchain teardown, such as a lost device.
        DeferredDestroyQueue::instance().flush(logicalDevice);

        // Destroy all swapchains belonging to this device first. A parked FG
        // present can make one fail to idle; the bounded presenter teardown
        // keeps that from hanging the device destroy.
        for (auto swapIt = swapchainMap.begin(); swapIt != swapchainMap.end(); )
        {
            if (swapIt->second && swapIt->second->logicalDevice == logicalDevice)
            {
                if (!swapIt->second->destroy())
                    Logger::warn("vkDestroyDevice: a swapchain still had a parked FG present");
                swapIt = swapchainMap.erase(swapIt);
            }
            else
            {
                ++swapIt;
            }
        }
        for (auto it = deferredSwapchains.begin(); it != deferredSwapchains.end(); )
        {
            LogicalSwapchain* sc = it->swapchain.get();
            if (!sc || !sc->logicalDevice || sc->logicalDevice == logicalDevice)
            {
                if (sc && sc->logicalDevice && sc->handle != VK_NULL_HANDLE)
                {
                    if (sc->destroy())
                    {
                        sc->logicalDevice->vkd.DestroySwapchainKHR(
                            sc->logicalDevice->device, sc->handle,
                            it->hasAllocator ? &it->allocator : nullptr);
                        sc->handle = VK_NULL_HANDLE;
                    }
                    else
                    {
                        Logger::warn("vkDestroyDevice: a deferred swapchain still had a parked FG present");
                    }
                }
                it = deferredSwapchains.erase(it);
            }
            else
            {
                ++it;
            }
        }

        // the swapchains held the device's shared FG backend; drop the cache's
        // reference too so the host program ends with the device
        FrameGen::releaseEngineInstance(logicalDevice);

        // Destroy ImGui overlay before device (it uses device resources)
        logicalDevice->imguiOverlay.reset();

        // Destroy persistent depth storage
        destroyPersistentDepthStorage(logicalDevice);
        DepthDump::destroyStaging(logicalDevice);

        // Destroy depth copy ring buffer pool and its fences. The teardown takes
        // the ring's own lock so it cannot race a QueueSubmit mid-copy; lock
        // order here is globalLock -> depthCopy, as DepthCopyState documents.
        logicalDevice->depthCopy.withRing([&](DepthCopyState::RingAccess& ring) {
            VkCommandPool pool = VK_NULL_HANDLE;
            std::vector<VkFence> fences;
            ring.detach(pool, fences);

            if (pool == VK_NULL_HANDLE && fences.empty())
                return;

            Logger::debug("DestroyCommandPool (depth copy ring buffer)");
            // Destroy fences first (they're independent of the pool)
            for (VkFence f : fences)
            {
                if (f != VK_NULL_HANDLE)
                    logicalDevice->vkd.DestroyFence(device, f, nullptr);
            }
            if (pool != VK_NULL_HANDLE)
                logicalDevice->vkd.DestroyCommandPool(device, pool, pAllocator);
        });

        // Clean up Wayland input resources only when the last tracked device of
        // the process is destroyed: a secondary device tearing down (an
        // embedded page closing) must not kill the input the game still uses.
        // The current device is still in the map at this point.
        if (deviceMap.size() <= 1)
        {
            cleanupWaylandKeyboard();
            cleanupWaylandMouse();
        }

        if (logicalDevice->commandPool != VK_NULL_HANDLE)
        {
            Logger::debug("DestroyCommandPool");
            logicalDevice->vkd.DestroyCommandPool(device, logicalDevice->commandPool, pAllocator);
        }

        // second drain: imguiOverlay.reset() queues the overlay's handles just before
        // the device dies, and there's no later flush to pick them up.
        DeferredDestroyQueue::instance().flush(logicalDevice);

        if (logicalDevice->pipelineCache != VK_NULL_HANDLE)
        {
            logicalDevice->vkd.DestroyPipelineCache(device, logicalDevice->pipelineCache, pAllocator);
            logicalDevice->pipelineCache = VK_NULL_HANDLE;
        }

        logicalDevice->vkd.DestroyDevice(device, pAllocator);

        // Anything still queued points at handles of a dead device; running it
        // would call into the driver with stale objects. Leak it instead.
        DeferredDestroyQueue::instance().discard(logicalDevice);

        depthRetryStates.erase(logicalDevice);
        {
            std::lock_guard<std::mutex> lossLock(deviceLossLock);
            deviceLostDevices.erase(logicalDevice);
        }
        deviceMap.erase(GetKey(device));
        republishDeviceDirectoryLocked();
    }

    // Extent of a live, non-passthrough swapchain for this device, i.e. the
    // window size the layer is actually presenting to. Used by the overlay to
    // default a fresh manual depth pin to the matching buffer; callers must
    // hold globalLock.
    VkExtent2D currentSwapchainExtentLocked(LogicalDevice* logicalDevice)
    {
        for (const auto& [_, sc] : swapchainMap)
            if (sc && sc->logicalDevice == logicalDevice && !sc->passthrough && sc->imageCount > 0)
                return sc->imageExtent;
        return VkExtent2D{0, 0};
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateSwapchainKHR(VkDevice                        device,
                                                               const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                               const VkAllocationCallbacks*    pAllocator,
                                                               VkSwapchainKHR*                 swapchain)
    {
        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateSwapchainKHR"; });
        retryDeferredSwapchains(pCreateInfo ? pCreateInfo->oldSwapchain : VK_NULL_HANDLE);
        auto devIt = deviceMap.find(GetKey(device));
        if (devIt == deviceMap.end() || !devIt->second)
            return VK_ERROR_DEVICE_LOST;
        LogicalDevice* logicalDevice = devIt->second.get();

        const SwapchainUsagePlan usagePlan = planSwapchainUsage(*pCreateInfo);
        if (!logicalDevice->primaryInstance || usagePlan.passthrough || processIsPassthrough())
        {
            VkSwapchainCreateInfoKHR forwardCreateInfo = *pCreateInfo;
            VkResult result = logicalDevice->vkd.CreateSwapchainKHR(device, &forwardCreateInfo, pAllocator, swapchain);
            if (result != VK_SUCCESS || swapchain == nullptr || *swapchain == VK_NULL_HANDLE)
                return result;

            auto logicalSwapchain = std::make_shared<LogicalSwapchain>();
            logicalSwapchain->logicalDevice       = logicalDevice;
            logicalSwapchain->swapchainCreateInfo = forwardCreateInfo;
            logicalSwapchain->handle              = *swapchain;
            logicalSwapchain->passthrough         = true;
            logicalSwapchain->format              = forwardCreateInfo.imageFormat;
            logicalSwapchain->imageExtent         = forwardCreateInfo.imageExtent;
            logicalSwapchain->imageCount          = 0;
            logicalSwapchain->useMutableFormat    = false;
            swapchainMap[*swapchain] = logicalSwapchain;

            if (!logicalDevice->primaryInstance)
                Logger::info("swapchain of a secondary-instance device: served real images, presents pass through");
            else
                Logger::info("swapchain uses protected/shared/extended usage: serving real images, presents pass through");
            return result;
        }

        VkSwapchainCreateInfoKHR modifiedCreateInfo = *pCreateInfo;
        modifiedCreateInfo.imageUsage = usagePlan.imageUsage;

        VkFormat format = modifiedCreateInfo.imageFormat;

        VkFormat srgbFormat  = isSRGB(format) ? format : convertToSRGB(format);
        VkFormat unormFormat = isSRGB(format) ? convertToUNORM(format) : format;
        Logger::debug(std::to_string(srgbFormat) + " " + std::to_string(unormFormat));

        VkFormat formats[] = {unormFormat, srgbFormat};

        VkImageFormatListCreateInfoKHR imageFormatListCreateInfo;
        bool hasMutableEnvOverride = false;
        bool useMutableFormat = getMutableSwapchainEnvOverride(hasMutableEnvOverride, logicalDevice->supportsMutableFormat);
        if (useMutableFormat && !logicalDevice->supportsMutableFormat)
        {
            Logger::warn("Mutable swapchain forced on via VKINTOX_ENABLE_MUTABLE_SWAPCHAIN, but device does not support it. Falling back to disabled.");
            useMutableFormat = false;
        }
        else if (useMutableFormat &&
                 pNextChainContainsSType(modifiedCreateInfo.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO))
        {
            Logger::warn("Application already provides VkImageFormatListCreateInfo in swapchain pNext; disabling mutable override for compatibility.");
            useMutableFormat = false;
        }
        else if (hasMutableEnvOverride)
        {
            Logger::info(std::string("Mutable swapchain explicitly set via VKINTOX_ENABLE_MUTABLE_SWAPCHAIN=") + (useMutableFormat ? "1" : "0"));
        }

        if (useMutableFormat)
        {
            // Keep application-requested usage bits and add the ones VKIntox needs.
            modifiedCreateInfo.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                             ; // mutable path renders final pass directly into swapchain
            modifiedCreateInfo.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
            // TODO what if the application already uses multiple formats for the swapchain?

            imageFormatListCreateInfo.sType           = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR;
            imageFormatListCreateInfo.pNext           = modifiedCreateInfo.pNext;
            imageFormatListCreateInfo.viewFormatCount = (srgbFormat == unormFormat) ? 1 : 2;
            imageFormatListCreateInfo.pViewFormats    = formats;

            modifiedCreateInfo.pNext = &imageFormatListCreateInfo;
        }

        // The overlay's backdrop capture blits out of the real swapchain image, so
        // it must be usable as a transfer source. This is a strict widening of the
        // app's requested usage and is valid on both swapchain paths.
        modifiedCreateInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        // FG frame generation: grow the image pool so the inserted frames
        // have somewhere to land, and allow blitting into the extra images.
        FrameGen::FgProfile fgProfile;
        fgProfile.enabled   = settingsManager.getFgEnabled();
        fgProfile.forceVsync = true;
        fgProfile.multiplier = static_cast<uint32_t>(settingsManager.getFgMultiplier());
        fgProfile.flowScale = settingsManager.getFgFlowScale();
        fgProfile.performanceMode = settingsManager.getFgPerformanceMode();
        fgProfile.halfPrecision = settingsManager.getFgHalfPrecision();
        fgProfile.dllPath   = settingsManager.getFgModelPath();
        const bool fgCreateApplied = FrameGen::modifySwapchainCreateInfo(logicalDevice, modifiedCreateInfo, fgProfile);

        // Keep application-provided usage bits unchanged on the non-mutable path.
        // Some drivers/apps are sensitive to swapchain usage mutation.

        if (isSwapchainDiagEnabled())
        {
            std::fprintf(stderr,
                         "VKIntox diag: CreateSwapchainKHR mutable=%d reqUsage=0x%x finalUsage=0x%x reqFlags=0x%x finalFlags=0x%x format=%u extent=%ux%u minImages=%u\n",
                         useMutableFormat ? 1 : 0,
                         static_cast<unsigned int>(pCreateInfo->imageUsage),
                         static_cast<unsigned int>(modifiedCreateInfo.imageUsage),
                         static_cast<unsigned int>(pCreateInfo->flags),
                         static_cast<unsigned int>(modifiedCreateInfo.flags),
                         static_cast<unsigned int>(modifiedCreateInfo.imageFormat),
                         static_cast<unsigned int>(modifiedCreateInfo.imageExtent.width),
                         static_cast<unsigned int>(modifiedCreateInfo.imageExtent.height),
                         static_cast<unsigned int>(modifiedCreateInfo.minImageCount));
        }

        Logger::debug("format " + std::to_string(modifiedCreateInfo.imageFormat));
        
        // Recreation (same handle) is detected AFTER vkCreateSwapchainKHR returns,
        // since *swapchain is uninitialized until then.
        auto logicalSwapchain = std::make_shared<LogicalSwapchain>();
        logicalSwapchain->logicalDevice      = logicalDevice;
        logicalSwapchain->swapchainCreateInfo = *pCreateInfo;
        logicalSwapchain->handle             = VK_NULL_HANDLE;  // set once creation succeeds
        logicalSwapchain->imageExtent         = modifiedCreateInfo.imageExtent;
        logicalSwapchain->format              = modifiedCreateInfo.imageFormat;
        logicalSwapchain->imageCount          = 0;
        logicalSwapchain->useMutableFormat    = useMutableFormat;
        logicalSwapchain->presentMode         = modifiedCreateInfo.presentMode;
        if (fgCreateApplied)
            logicalSwapchain->fgCreateProfile = fgProfile;
        logicalSwapchain->fgCapable = fgCreateApplied;
        // FIFO is reachable through a recreation unless the app's own list
        // of switchable present modes leaves it out
        logicalSwapchain->fgFifoReachable = true;
        for (auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT)
                continue;
            const auto* modes = reinterpret_cast<const VkSwapchainPresentModesCreateInfoEXT*>(next);
            bool listed = false;
            for (uint32_t i = 0; i < modes->presentModeCount; ++i)
                listed |= modes->pPresentModes[i] == VK_PRESENT_MODE_FIFO_KHR;
            logicalSwapchain->fgFifoReachable = listed;
        }

        // Creating a swapchain retires oldSwapchain, and the driver may free
        // its unacquired images right away. An FG engine still being built
        // for it records copies of exactly those images, so finish and drop
        // it first; a retired swapchain never needs one.
        if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE)
        {
            auto retiredIt = swapchainMap.find(pCreateInfo->oldSwapchain);
            if (retiredIt != swapchainMap.end() && retiredIt->second && retiredIt->second->fgBuild)
            {
                Logger::debug("CreateSwapchainKHR: finishing the FG build of the retiring swapchain");
                retiredIt->second->fgBuild.reset();
            }
        }

        VkResult result = logicalDevice->vkd.CreateSwapchainKHR(device, &modifiedCreateInfo, pAllocator, swapchain);
        if (result == VK_SUCCESS && swapchain != nullptr && *swapchain != VK_NULL_HANDLE)
        {
            logicalSwapchain->handle = *swapchain;
            // NOW check if this handle already existed (recreation scenario)
            uint64_t handle = (uint64_t)(uintptr_t)*swapchain;
            auto oldIt = swapchainMap.find((VkSwapchainKHR)handle); // Cast back or use proper key type
            
            // Since swapchain handles are opaque, we use the map key directly
            // If an entry with this key exists, we're recreating
            if (oldIt != swapchainMap.end() && oldIt->second)
            {
                Logger::warn("CreateSwapchainKHR: Recreating swapchain, destroying stale resources");

                // destroy the retired entry before dropping our last reference. overwriting
                // it leaked and raced every in-flight resource on each resize,
                // which is how rapid rebuild churn turned into device-lost.
                if (oldIt->second.get() != logicalSwapchain.get()
                    && !oldIt->second->destroy())
                {
                    // This branch only happens when the driver hands back a
                    // handle the map already holds, so the old wrapper must
                    // share it with the new one and cannot be deferred.
                    Logger::warn("CreateSwapchainKHR: stale swapchain still had a parked FG present");
                }

                // Replace the old entry
                swapchainMap[(VkSwapchainKHR)handle] = logicalSwapchain;
            }
            else
            {
                swapchainMap[(VkSwapchainKHR)handle] = logicalSwapchain;
            }
            
            // clear depth state so nothing stale survives into the new swapchain
            logicalSwapchain->depthResolveSourceView = VK_NULL_HANDLE;
            logicalSwapchain->depthReallocPending = true;
            
            logicalSwapchain->depthResolvePerImage.resize(modifiedCreateInfo.minImageCount);
            for (auto& perImg : logicalSwapchain->depthResolvePerImage) perImg.image = VK_NULL_HANDLE;
            logicalSwapchain->depthResolveTransformedPerImage.resize(modifiedCreateInfo.minImageCount);
            for (auto& perImg : logicalSwapchain->depthResolveTransformedPerImage) perImg.image = VK_NULL_HANDLE;
            
            // Also clear device-level depth state when swapchain is recreated (Roblox OTA scenario)
            logicalDevice->activeDepthState = {};
            logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
            logicalDevice->depthReallocPending = false;
            // The previous generation's depth resources die with the old
            // swapchain: hold the depth path off until the app has re-created
            // and re-rendered its depth, so no deferred copy or resolve build
            // ever executes against a dying image (that was the NVRM Xid 109
            // context-switch timeout at resize).
            // the old generation's depth resources die with the swapchain;
            // without the hold the GPU executed against a freed image
            armDepthTransitionHoldLocked(logicalDevice, "swapchain rebuilt");
            depthRetryStates.erase(logicalDevice);
            Logger::debug("CreateSwapchainKHR: cleared device depth state for fresh detection");
        }
        else
        {
            Logger::err("vkCreateSwapchainKHR failed: " + std::to_string(result));
        }

        VKINTOX_LOG_TRACE([&](std::string& s) {
            s = "vkCreateSwapchainKHR result=" + std::to_string(result)
                      + " handle=" + convertToString(swapchain ? *swapchain : VK_NULL_HANDLE);
        });
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_GetSwapchainImagesKHR(VkDevice       device,
                                                                  VkSwapchainKHR swapchain,
                                                                  uint32_t*      pCount,
                                                                  VkImage*       swapchainImages)
    {
        scoped_lock l(globalLock);
        if (pCount == nullptr)
            return VK_ERROR_INITIALIZATION_FAILED;
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkGetSwapchainImagesKHR " + std::to_string(*pCount); });

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;

        if (swapchainImages == nullptr)
        {
            return logicalDevice->vkd.GetSwapchainImagesKHR(device, swapchain, pCount, swapchainImages);
        }

        auto swapchainIt = swapchainMap.find(swapchain);
        if (swapchainIt == swapchainMap.end() || !swapchainIt->second)
            return logicalDevice->vkd.GetSwapchainImagesKHR(device, swapchain, pCount, swapchainImages);
        LogicalSwapchain* logicalSwapchain = swapchainIt->second.get();

        // If the images got already requested once, return them again instead of creating new images
        if (logicalSwapchain->fakeImages.size())
        {
            if (logicalSwapchain->fakeImages.size() < logicalSwapchain->imageCount)
            {
                Logger::err("fake image cache is smaller than imageCount");
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            *pCount = std::min<uint32_t>(*pCount, logicalSwapchain->imageCount);
            std::memcpy(swapchainImages, logicalSwapchain->fakeImages.data(), sizeof(VkImage) * (*pCount));
            return *pCount < logicalSwapchain->imageCount ? VK_INCOMPLETE : VK_SUCCESS;
        }

        const uint32_t requestedImageCapacity = *pCount;
        uint32_t realImageCount = 0;
        VkResult getCountResult = logicalDevice->vkd.GetSwapchainImagesKHR(device, swapchain, &realImageCount, nullptr);
        if (isSwapchainDiagEnabled())
        {
            std::fprintf(stderr,
                         "VKIntox diag: GetSwapchainImagesKHR count-query result=%d count=%u\n",
                         static_cast<int>(getCountResult),
                         static_cast<unsigned int>(realImageCount));
        }
        if (getCountResult != VK_SUCCESS && getCountResult != VK_INCOMPLETE)
        {
            Logger::err("vkGetSwapchainImagesKHR(count) failed: " + std::to_string(getCountResult));
            return getCountResult;
        }
        if (realImageCount == 0)
        {
            Logger::err("vkGetSwapchainImagesKHR returned zero images");
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        std::vector<VkImage> realImages(realImageCount);
        uint32_t fetchedImageCount = realImageCount;
        VkResult getImagesResult = logicalDevice->vkd.GetSwapchainImagesKHR(device, swapchain, &fetchedImageCount, realImages.data());
        if (isSwapchainDiagEnabled())
        {
            std::fprintf(stderr,
                         "VKIntox diag: GetSwapchainImagesKHR fetch result=%d fetched=%u\n",
                         static_cast<int>(getImagesResult),
                         static_cast<unsigned int>(fetchedImageCount));
        }
        if (getImagesResult != VK_SUCCESS && getImagesResult != VK_INCOMPLETE)
        {
            Logger::err("vkGetSwapchainImagesKHR(images) failed: " + std::to_string(getImagesResult));
            return getImagesResult;
        }
        if (fetchedImageCount == 0)
        {
            Logger::err("vkGetSwapchainImagesKHR fetched zero images");
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        realImages.resize(fetchedImageCount);
        logicalSwapchain->imageCount = fetchedImageCount;
        logicalSwapchain->images = std::move(realImages);

        // Swapchains the fake-image scheme cannot represent: zero-sized ones
        // (created transiently while a window or drawable is being rebuilt) and
        // layered ones. Serve the real images and pass presents through instead
        // of failing a fetch the game is not prepared to recover from.
        const bool zeroExtent = logicalSwapchain->imageExtent.width == 0 || logicalSwapchain->imageExtent.height == 0;
        const bool layered = logicalSwapchain->swapchainCreateInfo.imageArrayLayers > 1;
        if (zeroExtent || layered)
        {
            Logger::warn(std::string("swapchain is unusable for effects (")
                         + (zeroExtent ? "zero extent" : "multi-layer")
                         + "), serving real images and passing presents through");
            logicalSwapchain->passthrough = true;
        }

        // a surface neither backend processes gets the real images so it still
        // presents. wayland and x11 both get the fakes below; the present path
        // copies them into the real swapchain.
        if (logicalSwapchain->passthrough || (!isWayland() && !isX11()))
        {
            *pCount = std::min<uint32_t>(*pCount, logicalSwapchain->imageCount);
            std::memcpy(swapchainImages, logicalSwapchain->images.data(), sizeof(VkImage) * (*pCount));
            return *pCount < logicalSwapchain->imageCount ? VK_INCOMPLETE : VK_SUCCESS;
        }

        // Per-swapchain command pool, created before anything else so a driver
        // that refuses it degrades to passthrough before any state exists.
        {
            VkCommandPoolCreateInfo poolCI = {};
            poolCI.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            poolCI.flags            = 0;
            poolCI.queueFamilyIndex = logicalDevice->queueFamilyIndex;
            VkResult poolResult = logicalDevice->vkd.CreateCommandPool(
                logicalDevice->device, &poolCI, nullptr, &logicalSwapchain->commandPool);
            if (poolResult != VK_SUCCESS || logicalSwapchain->commandPool == VK_NULL_HANDLE)
            {
                Logger::err("Failed to create per-swapchain command pool (" + std::to_string(poolResult)
                            + "), serving real images and passing presents through");
                logicalSwapchain->commandPool = VK_NULL_HANDLE;
                logicalSwapchain->passthrough = true;
                *pCount = std::min<uint32_t>(*pCount, logicalSwapchain->imageCount);
                std::memcpy(swapchainImages, logicalSwapchain->images.data(), sizeof(VkImage) * (*pCount));
                return *pCount < logicalSwapchain->imageCount ? VK_INCOMPLETE : VK_SUCCESS;
            }
        }

        // Create image views for overlay rendering
        logicalSwapchain->imageViews.resize(logicalSwapchain->imageCount);
        for (uint32_t i = 0; i < logicalSwapchain->imageCount; i++)
        {
            VkImageViewCreateInfo viewInfo = {};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = logicalSwapchain->images[i];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = logicalSwapchain->format;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VkResult viewResult = logicalDevice->vkd.CreateImageView(logicalDevice->device, &viewInfo, nullptr, &logicalSwapchain->imageViews[i]);
            if (viewResult != VK_SUCCESS)
                Logger::err("Failed to create swapchain image view " + std::to_string(i) + ": " + std::to_string(viewResult));
        }

        // Initialize registry from config on first run (before calculating effect slots)
        bool isFirstRun = !effectRegistry.isInitializedFromConfig();
        if (isFirstRun)
            effectRegistry.initializeSelectedEffectsFromConfig();

        const auto& selectedEffects = effectRegistry.getSelectedEffects();

        // Allow dynamic effect loading by allocating for more effects than configured.
        // Clamp maxEffects to a safe range to avoid pathological allocations.
        int32_t maxEffects = std::clamp(settingsManager.getMaxEffects(), 1, 200);
        size_t effectSlots = std::max(selectedEffects.size(), static_cast<size_t>(maxEffects));
        logicalSwapchain->maxEffectSlots = effectSlots;

        // one spare slot: the final transfer needs it when the swapchain cannot
        // be written directly, and the HUD composite needs a stable last slot
        const uint64_t slotCount = static_cast<uint64_t>(effectSlots) + 1u;
        const uint64_t fakeImageCount64 = static_cast<uint64_t>(logicalSwapchain->imageCount) * slotCount;
        if (fakeImageCount64 == 0 || fakeImageCount64 > std::numeric_limits<uint32_t>::max())
        {
            Logger::err("Invalid fake image count computed: " + std::to_string(fakeImageCount64));
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        uint32_t fakeImageCount = static_cast<uint32_t>(fakeImageCount64);

        logicalSwapchain->fakeImages =
            createFakeSwapchainImages(logicalDevice, logicalSwapchain->swapchainCreateInfo, fakeImageCount, logicalSwapchain->fakeImageMemories);
        if (logicalSwapchain->fakeImages.empty())
        {
            // Do not fail the fetch: the game gets its real images and keeps
            // presenting, the layer simply chains no effects on this swapchain.
            Logger::err("Failed to create fake swapchain images; serving real images and passing presents through");
            logicalSwapchain->passthrough = true;
            *pCount = std::min<uint32_t>(*pCount, logicalSwapchain->imageCount);
            std::memcpy(swapchainImages, logicalSwapchain->images.data(), sizeof(VkImage) * (*pCount));
            return *pCount < logicalSwapchain->imageCount ? VK_INCOMPLETE : VK_SUCCESS;
        }
        Logger::debug("created fake swapchain images");

        Hud::init(logicalSwapchain);

        if (!isFirstRun && !selectedEffects.empty())
        {
            // Resize with effects - use pass-through and debounce for smooth resize
            Logger::debug("using pass-through during resize, will restore effects after debounce");
            if (!logicalSwapchain->hud.initialized)
            {
                std::vector<VkImage> firstImages(logicalSwapchain->fakeImages.begin(),
                                                 logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount);
                logicalSwapchain->effects.push_back(std::make_shared<TransferEffect>(
                    logicalDevice, logicalSwapchain->format, logicalSwapchain->imageExtent,
                    firstImages, logicalSwapchain->images, config.get()));
            }
            logicalSwapchain->activeChainSlots = 0;

            resizeDebounce.pending = true;
            resizeDebounce.lastResizeTime = std::chrono::steady_clock::now();
        }
        else
        {
            // First run OR empty effects - create effects from registry
            createEffectsForSwapchain(logicalSwapchain, logicalDevice, config.get(), selectedEffects, true);
        }

        DepthState depth = getDepthState(logicalDevice);

        Logger::debug("selected effect count: " + std::to_string(selectedEffects.size()));
        Logger::debug("effect count: " + std::to_string(logicalSwapchain->effects.size()));
        Hud::refresh(logicalSwapchain, logicalSwapchain->activeChainSlots);

        logicalSwapchain->commandBuffersEffect = allocateCommandBuffer(logicalDevice, logicalSwapchain->imageCount, logicalSwapchain->commandPool);
        Logger::debug("allocated ComandBuffers " + std::to_string(logicalSwapchain->commandBuffersEffect.size()) + " for swapchain "
                      + convertToString(swapchain));

        ensureDepthResolveResources(logicalSwapchain, depth);
        writeCommandBuffers(logicalDevice,
                            logicalSwapchain,
                            Hud::composeEffects(logicalSwapchain, logicalSwapchain->effects),
                            logicalSwapchain->commandBuffersEffect,
                            depth);
        Logger::debug("wrote CommandBuffers");

        logicalSwapchain->semaphores = createSemaphores(logicalDevice, logicalSwapchain->imageCount);
        logicalSwapchain->overlaySemaphores = createSemaphores(logicalDevice, logicalSwapchain->imageCount);

        // Create per-image fences for effect CB submission tracking.
        // These ensure we don't update descriptor sets or free CBs while
        // the GPU is still using them (which causes VK_ERROR_DEVICE_LOST).
        logicalSwapchain->effectSubmitFences.resize(logicalSwapchain->imageCount, VK_NULL_HANDLE);
        logicalSwapchain->effectSubmitFenceUsed.resize(logicalSwapchain->imageCount, false);
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        for (uint32_t i = 0; i < logicalSwapchain->imageCount; ++i)
        {
            VkResult fr = logicalDevice->vkd.CreateFence(logicalDevice->device, &fci, nullptr, &logicalSwapchain->effectSubmitFences[i]);
            if (fr != VK_SUCCESS)
            {
                Logger::err("Failed to create effect submit fence for image " + std::to_string(i) + ": " + std::to_string(fr));
                logicalSwapchain->effectSubmitFences[i] = VK_NULL_HANDLE;
            }
        }

        Logger::debug("created semaphores + fences");
        for (unsigned int i = 0; i < logicalSwapchain->imageCount; i++)
        {
            Logger::debug(std::to_string(i) + " written commandbuffer " + convertToString(logicalSwapchain->commandBuffersEffect[i]));
        }
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkGetSwapchainImagesKHR"; });
        logicalSwapchain->defaultTransfer = std::make_shared<TransferEffect>(
            logicalDevice,
            logicalSwapchain->format,
            logicalSwapchain->imageExtent,
            std::vector<VkImage>(logicalSwapchain->fakeImages.begin(), logicalSwapchain->fakeImages.begin() + logicalSwapchain->imageCount),
            logicalSwapchain->images,
            config.get());

        logicalSwapchain->commandBuffersNoEffect = allocateCommandBuffer(logicalDevice, logicalSwapchain->imageCount, logicalSwapchain->commandPool);

        writeCommandBuffers(logicalDevice,
                            logicalSwapchain,
                            {logicalSwapchain->defaultTransfer},
                            logicalSwapchain->commandBuffersNoEffect,
                            depth,
                            false);

        for (unsigned int i = 0; i < logicalSwapchain->imageCount; i++)
        {
            Logger::debug(std::to_string(i) + " written commandbuffer " + convertToString(logicalSwapchain->commandBuffersNoEffect[i]));
        }

        // Create ImGui overlay at device level (if not already created)
        // This survives swapchain recreation during resize
        if (!logicalDevice->imguiOverlay)
        {
            if (!logicalDevice->overlayPersistentState)
                logicalDevice->overlayPersistentState = std::make_unique<OverlayPersistentState>();
            logicalDevice->imguiOverlay = std::make_unique<ImGuiOverlay>(
                logicalDevice, logicalSwapchain->format, logicalSwapchain->imageCount,
                logicalDevice->overlayPersistentState.get());
            // Set the effect registry pointer (single source of truth for enabled states)
            logicalDevice->imguiOverlay->setEffectRegistry(&effectRegistry);

            // Set game/profile info for auto-save
            logicalDevice->imguiOverlay->setGameProfile(detectedGameName, activeProfileName, activeProfilePath);

            // Initialize input blocking (grabs all input when overlay is visible)
            static bool inputBlockerInited = false;
            if (!inputBlockerInited)
            {
                initInputBlocker(settingsManager.getOverlayBlockInput());
                if (logicalDevice->imguiOverlay)
                    setInputBlocked(logicalDevice->imguiOverlay->isVisible());
                inputBlockerInited = true;
            }
        }

        if (logicalSwapchain->fakeImages.size() < logicalSwapchain->imageCount)
        {
            Logger::err("fake image vector too small for swapchain copy");
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        *pCount = std::min<uint32_t>(requestedImageCapacity, logicalSwapchain->imageCount);
        std::memcpy(swapchainImages, logicalSwapchain->fakeImages.data(), sizeof(VkImage) * (*pCount));
        return requestedImageCapacity < logicalSwapchain->imageCount ? VK_INCOMPLETE : VK_SUCCESS;
    }

    // --- v3 Deferred Depth Copy: QueueSubmit interception ---
    // When depthCaptureMethod == 1 or 2, we intercept QueueSubmit to inject a
    // depth copy command buffer into the last submit. The copy is recorded
    // into a ring-buffered CB from a dedicated transient pool, using the
    // correct source layout obtained from the render pass's depth attachment
    // finalLayout at CmdBeginRenderPass time.
    //
    // The pending copy and the ring live in DepthCopyState and are guarded by
    // its own mutex, not globalLock: panicLayer() below flushes the deferred
    // destroy queue, which must never happen with globalLock held. The lock
    // order is globalLock -> depthCopy, so nothing in withRing() touches
    // globalLock-backed state; storage is prepared before and published after.
    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_QueueSubmit(VkQueue queue,
                                                       uint32_t submitCount,
                                                       const VkSubmitInfo* pSubmits,
                                                       VkFence fence)
    {
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkQueueSubmit tid=" + std::to_string(currentThreadId())
                      + " queue=" + convertToString(queue)
                      + " submits=" + std::to_string(submitCount)
                      + " fence=" + convertToString(fence); });
        if (pSubmits && Logger::isLevelEnabled(LogLevel::Trace))
        {
            for (uint32_t i = 0; i < submitCount; ++i)
            {
                const VkSubmitInfo& submit = pSubmits[i];
                std::string details = "  submit[" + std::to_string(i) + "] waits=" + std::to_string(submit.waitSemaphoreCount)
                          + " signals=" + std::to_string(submit.signalSemaphoreCount)
                          + " commandBuffers=" + std::to_string(submit.commandBufferCount)
                          + (submit.commandBufferCount && submit.pCommandBuffers
                                 ? " firstCB=" + convertToString(submit.pCommandBuffers[0]) : "");
                Logger::trace(details);
            }
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(queue));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && submitCount > 0 && pSubmits)
        {
            // journal the app's batch so a stuck queue can be traced past it
            VkSemaphore appWait = VK_NULL_HANDLE;
            if (pSubmits[0].waitSemaphoreCount > 0 && pSubmits[0].pWaitSemaphores)
                appWait = pSubmits[0].pWaitSemaphores[0];
            VkSemaphore appSignal = VK_NULL_HANDLE;
            const VkSubmitInfo& lastSubmit = pSubmits[submitCount - 1];
            if (lastSubmit.signalSemaphoreCount > 0 && lastSubmit.pSignalSemaphores)
                appSignal = lastSubmit.pSignalSemaphores[lastSubmit.signalSemaphoreCount - 1];
            recordSubmittedBatch(logicalDevice, "app", UINT32_MAX, appWait, appSignal, fence);
        }

        const int method = settingsManager.getDepthCaptureMethod();
        if (!logicalDevice || method < 1 || method > 2
            || !depthCaptureActive()
            || !logicalDevice->effectsEnabled
            || logicalDevice->depthTransitionHold
            || logicalDevice->softDisabled.load(std::memory_order_acquire)
            || submitCount == 0 || !pSubmits)
        {
            if (logicalDevice)
            {
                VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
                reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough)", passthroughResult);
                if (passthroughResult == VK_ERROR_DEVICE_LOST)
                    panicLayer(logicalDevice, "Vulkan device lost during QueueSubmit passthrough");
                return passthroughResult;
            }
            return reinterpret_cast<PFN_vkQueueSubmit>(dlsym(RTLD_NEXT, "vkQueueSubmit"))(queue, submitCount, pSubmits, fence);
        }

        // Claim the pending copy. Clearing the flag is unconditional and happens
        // under the depth-copy lock, so a copy can be published mid-read without
        // tearing the DepthState and without two submits racing for it.
        DepthState captureDepth;
        VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!logicalDevice->depthCopy.consume(captureDepth, sourceLayout))
        {
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during QueueSubmit passthrough");
            return passthroughResult;
        }
        if (captureDepth.samples != VK_SAMPLE_COUNT_1_BIT
            && settingsManager.getDepthCaptureMethod() >= 1
            && settingsManager.getDepthResolveMode() == 1)
        {
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(sample-zero msaa passthrough)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during sample-zero msaa passthrough");
            return passthroughResult;
        }

        // Validate the tracked maps under globalLock, but drop it before any
        // panic: panicLayer() -> flush() is not allowed under globalLock.
        bool depthValid = false;
        {
            scoped_lock l(globalLock);
            depthValid = hasDepthState(captureDepth) && validateDepthStateForResolve(logicalDevice, captureDepth);
        }
        if (!depthValid)
        {
            Logger::debug("QueueSubmit v3: skipping invalid/stale depth state");
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough-invalid-depth)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during invalid-depth passthrough");
            return passthroughResult;
        }

        // Prepare the storage under globalLock and snapshot what the recording
        // needs into locals, so the ring section below holds only depthCopy.
        const VkFormat storageFormat = (sourceLayout == VK_IMAGE_LAYOUT_GENERAL)
            ? VK_FORMAT_R32_SFLOAT
            : captureDepth.format;

        VkImage storageImage = VK_NULL_HANDLE;
        VkImageView storageImageView = VK_NULL_HANDLE;
        bool storageWasValid = false;
        {
            scoped_lock l(globalLock);
            ensurePersistentDepthStorage(logicalDevice, storageFormat, captureDepth.extent);
            const auto& storage = logicalDevice->depthCaptureStorage;
            storageImage = storage.image;
            storageImageView = storage.view;
            storageWasValid = storage.valid;
        }

        if (storageImage == VK_NULL_HANDLE)
        {
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough-no-depth-storage)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during no-depth-storage passthrough");
            return passthroughResult;
        }

        // --- ring section: init, reserve, fence, record, submit ---
        bool ringBusy = false;            // slot in flight or ring unavailable: skip the copy
        VkResult slotFenceError = VK_SUCCESS;
        VkResult submitResult = VK_SUCCESS;

        logicalDevice->depthCopy.withRing([&](DepthCopyState::RingAccess& ring) {
            if (!ring.ready())
            {
                VkCommandPoolCreateInfo poolCI = {};
                poolCI.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                poolCI.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                poolCI.queueFamilyIndex = logicalDevice->queueFamilyIndex;

                VkCommandPool pool = VK_NULL_HANDLE;
                VkResult poolResult = logicalDevice->vkd.CreateCommandPool(logicalDevice->device, &poolCI, nullptr, &pool);
                if (poolResult != VK_SUCCESS || pool == VK_NULL_HANDLE)
                {
                    Logger::err("QueueSubmit v3: could not create depth copy pool (" + std::to_string(poolResult) + ")");
                    ringBusy = true;
                    return;
                }

                std::vector<VkCommandBuffer> buffers(DepthCopyState::RING_SIZE, VK_NULL_HANDLE);
                VkCommandBufferAllocateInfo cbai = {};
                cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                cbai.commandPool = pool;
                cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cbai.commandBufferCount = DepthCopyState::RING_SIZE;
                VkResult cbResult = logicalDevice->vkd.AllocateCommandBuffers(logicalDevice->device, &cbai, buffers.data());
                if (cbResult != VK_SUCCESS)
                {
                    Logger::err("QueueSubmit v3: could not allocate depth copy command buffers (" + std::to_string(cbResult) + ")");
                    logicalDevice->vkd.DestroyCommandPool(logicalDevice->device, pool, nullptr);
                    ringBusy = true;
                    return;
                }

                for (auto cb : buffers)
                    initializeDispatchTable(cb, logicalDevice->device);

                std::vector<VkFence> fences(DepthCopyState::RING_SIZE, VK_NULL_HANDLE);
                VkFenceCreateInfo fci = {};
                fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                bool fencesOk = true;
                for (uint32_t i = 0; i < DepthCopyState::RING_SIZE; ++i)
                {
                    VkResult fr = logicalDevice->vkd.CreateFence(logicalDevice->device, &fci, nullptr, &fences[i]);
                    if (fr != VK_SUCCESS)
                    {
                        Logger::err("QueueSubmit v3: failed to create depth copy fence for slot " + std::to_string(i) + " (" + std::to_string(fr) + ")");
                        fencesOk = false;
                        break;
                    }
                }
                if (!fencesOk)
                {
                    for (VkFence f : fences)
                        if (f != VK_NULL_HANDLE)
                            logicalDevice->vkd.DestroyFence(logicalDevice->device, f, nullptr);
                    logicalDevice->vkd.DestroyCommandPool(logicalDevice->device, pool, nullptr);
                    ringBusy = true;
                    return;
                }

                ring.install(pool, std::move(buffers), std::move(fences));
                Logger::debug("depth copy ring buffer initialized: " + std::to_string(DepthCopyState::RING_SIZE) + " CBs + fences");
            }

            const uint32_t slotIndex = ring.reserveSlot();
            VkCommandBuffer copyCB = ring.buffer(slotIndex);
            VkFence slotFence = ring.fence(slotIndex);

            // never block on a ring slot. an unsignaled fence means the old buffer is still
            // in flight: skip the optional copy and let the app's submit proceed, or a
            // stalled GPU becomes a multi-second present-thread freeze.
            if (slotFence != VK_NULL_HANDLE)
            {
                auto getFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(
                    logicalDevice->vkd.GetDeviceProcAddr(logicalDevice->device, "vkGetFenceStatus"));
                VkResult fenceStatus = getFenceStatus(logicalDevice->device, slotFence);
                if (fenceStatus == VK_NOT_READY)
                {
                    Logger::debug("QueueSubmit v3: depth copy ring slot "
                                  + std::to_string(slotIndex) + " still in flight; skipping optional depth copy");
                    ringBusy = true;
                    return;
                }
                if (fenceStatus != VK_SUCCESS)
                {
                    slotFenceError = fenceStatus;
                    return;
                }
                logicalDevice->vkd.ResetFences(logicalDevice->device, 1, &slotFence);
            }

            logicalDevice->vkd.ResetCommandBuffer(copyCB, 0);

            const bool isMsaa = captureDepth.samples != VK_SAMPLE_COUNT_1_BIT;
            const VkImageAspectFlags depthAspect = isStencilFormat(captureDepth.format)
                ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                : VK_IMAGE_ASPECT_DEPTH_BIT;

            // Record the copy
            VkCommandBufferBeginInfo cbbi = {};
            cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            logicalDevice->vkd.BeginCommandBuffer(copyCB, &cbbi);

            // Barrier: source from KNOWN sourceLayout → TRANSFER_SRC
            VkImageMemoryBarrier barriers[2] = {};
            barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barriers[0].image = captureDepth.image;
            barriers[0].oldLayout = (sourceLayout != VK_IMAGE_LAYOUT_UNDEFINED) ? sourceLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].srcAccessMask = (sourceLayout == VK_IMAGE_LAYOUT_GENERAL)
                ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)
                : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[0].subresourceRange = {depthAspect, 0, 1, 0, 1};

            // Barrier: storage → TRANSFER_DST
            barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barriers[1].image = storageImage;
            barriers[1].oldLayout = storageWasValid ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].srcAccessMask = storageWasValid ? VK_ACCESS_SHADER_READ_BIT : 0;
            barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};

            VkPipelineStageFlags srcStages = (sourceLayout == VK_IMAGE_LAYOUT_GENERAL)
                ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                : (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);

            logicalDevice->vkd.CmdPipelineBarrier(copyCB, srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);

            if (isMsaa)
            {
                VkImageResolve resolveRegion = {};
                resolveRegion.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                resolveRegion.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                resolveRegion.extent = {captureDepth.extent.width, captureDepth.extent.height, 1};
                logicalDevice->vkd.CmdResolveImage(copyCB, captureDepth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, storageImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &resolveRegion);
            }
            else
            {
                VkImageCopy copyRegion = {};
                copyRegion.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                copyRegion.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                copyRegion.extent = {captureDepth.extent.width, captureDepth.extent.height, 1};
                logicalDevice->vkd.CmdCopyImage(copyCB, captureDepth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, storageImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
            }

            // Barrier: storage → SHADER_READ_ONLY
            VkImageMemoryBarrier readOnlyBarrier = {};
            readOnlyBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            readOnlyBarrier.image = storageImage;
            readOnlyBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            readOnlyBarrier.newLayout = isStencilFormat(storageFormat) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
            readOnlyBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            readOnlyBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            readOnlyBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            readOnlyBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            readOnlyBarrier.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            logicalDevice->vkd.CmdPipelineBarrier(copyCB, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &readOnlyBarrier);

            // Restore the source to the layout the layer observed: the shader
            // resolve barriers from that layout, so leaving it in TRANSFER_SRC
            // here makes the two disagree and faults the GPU.
            if (captureDepth.image != storageImage)
            {
                const VkImageLayout restoreLayout = (sourceLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                    ? sourceLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                VkImageMemoryBarrier restoreBarrier = {};
                restoreBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                restoreBarrier.image = captureDepth.image;
                restoreBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                restoreBarrier.newLayout = restoreLayout;
                restoreBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                restoreBarrier.dstAccessMask = (restoreLayout == VK_IMAGE_LAYOUT_GENERAL)
                    ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)
                    : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                restoreBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                restoreBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                restoreBarrier.subresourceRange = {depthAspect, 0, 1, 0, 1};
                const VkPipelineStageFlags restoreDstStages = (restoreLayout == VK_IMAGE_LAYOUT_GENERAL)
                    ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                    : (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                logicalDevice->vkd.CmdPipelineBarrier(copyCB, VK_PIPELINE_STAGE_TRANSFER_BIT, restoreDstStages,
                                                      0, 0, nullptr, 0, nullptr, 1, &restoreBarrier);
            }

            logicalDevice->vkd.EndCommandBuffer(copyCB);

            Logger::debug("QueueSubmit v3: depth copy via ring CB index=" + std::to_string(slotIndex)
                          + " " + std::to_string(captureDepth.extent.width) + "x" + std::to_string(captureDepth.extent.height)
                          + " fmt=" + std::to_string(storageFormat)
                          + " srcLayout=" + std::to_string(static_cast<uint32_t>(sourceLayout))
                          + (isMsaa ? " [MSAA resolve]" : " [copy]"));

            // app submits go through untouched, fence included. the copy rides
            // its own submit so an app-side fence wait can never be starved,
            // and its barriers still order it after the frame's depth writes.
            submitResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            if (submitResult == VK_SUCCESS)
            {
                VkSubmitInfo copySubmitInfo = {};
                copySubmitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                copySubmitInfo.commandBufferCount = 1;
                copySubmitInfo.pCommandBuffers = &copyCB;
                submitResult = submitToQueue(logicalDevice, queue, 1, &copySubmitInfo, slotFence);

            }
        });

        if (ringBusy)
        {
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough-ring-busy)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during QueueSubmit passthrough");
            return passthroughResult;
        }

        if (slotFenceError != VK_SUCCESS)
        {
            if (slotFenceError == VK_ERROR_DEVICE_LOST)
            {
                reportDeviceLostDiagnostics(logicalDevice, queue, "QueueSubmit v3 depth-copy fence status", slotFenceError);
                panicLayer(logicalDevice, "Device lost during depth-copy ring fence status");
                return slotFenceError;
            }
            Logger::warn("QueueSubmit v3: depth copy ring fence status failed (" + std::to_string(slotFenceError) + ")");
            VkResult passthroughResult = submitToQueue(logicalDevice, queue, submitCount, pSubmits, fence);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(passthrough-ring-status)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during QueueSubmit passthrough");
            return passthroughResult;
        }

        // The copy went out; publish the storage as the deepest state and let the
        // barrier in the next copy treat its contents as valid. If the submit
        // failed the storage is left marked invalid so the next copy starts from
        // UNDEFINED rather than assuming contents that never landed.
        if (submitResult == VK_SUCCESS)
        {
            scoped_lock l(globalLock);
            logicalDevice->depthCaptureStorage.valid = true;
            DepthState storageState = captureDepth;
            storageState.image = storageImage;
            storageState.imageView = storageImageView;
            storageState.format = storageFormat;
            storageState.samples = VK_SAMPLE_COUNT_1_BIT;
            storageState.transient = false;
            storageState.observedLayout = isStencilFormat(storageFormat)
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
            updateDeviceDepthStateLocked(logicalDevice, storageState, "QueueSubmit v3");
        }

        reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueueSubmit(depth-copy)", submitResult);
        if (submitResult == VK_ERROR_DEVICE_LOST)
            panicLayer(logicalDevice, "Vulkan device lost during depth-copy submit");
        return submitResult;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
    {
        if (pPresentInfo && Logger::isLevelEnabled(LogLevel::Trace))
        {
            Logger::trace("vkQueuePresentKHR tid=" + std::to_string(currentThreadId())
                          + " queue=" + convertToString(queue)
                          + " swapchains=" + std::to_string(pPresentInfo->swapchainCount)
                          + " waits=" + std::to_string(pPresentInfo->waitSemaphoreCount));
            for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i)
            {
                Logger::trace("  present[" + std::to_string(i) + "] swapchain="
                              + convertToString(pPresentInfo->pSwapchains[i])
                              + " image=" + std::to_string(pPresentInfo->pImageIndices[i]));
            }
        }

        if (pPresentInfo)
            beginMouseInputFrame();

        // Soft-disable fast path: panicLayer() has flipped this bit. The layer
        // is no longer trusted to touch the GPU, so we pass straight through
        // to the driver — except we still submit an overlay-only frame so any
        // pending toast notification stays visible. The overlay's render pass
        // only writes to the swapchain image, so the present must wait on the
        // overlay's signal semaphore.
        {
            std::shared_ptr<LogicalDevice> passThroughDevice;
            bool softDisabled = false;
            bool hasToasts = false;
            {
                scoped_lock l(globalLock);
                auto devIt = deviceMap.find(GetKey(queue));
                if (devIt == deviceMap.end() || !devIt->second)
                    return VK_ERROR_DEVICE_LOST;
                passThroughDevice = devIt->second;
                softDisabled = passThroughDevice->softDisabled.load(std::memory_order_acquire);
                bool deviceLost = false;
                {
                    std::lock_guard<std::mutex> lossLock(deviceLossLock);
                    deviceLost = deviceLostDevices.find(passThroughDevice.get()) != deviceLostDevices.end();
                }
                if (softDisabled && deviceLost)
                    hasToasts = false;
                if (softDisabled && passThroughDevice->imguiOverlay && !deviceLost)
                    hasToasts = passThroughDevice->imguiOverlay->hasPendingToasts();
            }

            if (softDisabled)
            {
                if (!hasToasts || !passThroughDevice->imguiOverlay || pPresentInfo->swapchainCount == 0)
                {
                    VkResult vr = presentToQueue(passThroughDevice.get(), queue, pPresentInfo);
                    reportDeviceLostDiagnostics(passThroughDevice.get(), queue, "vkQueuePresentKHR(soft-disabled)", vr);
                    if (vr == VK_ERROR_DEVICE_LOST)
                        panicLayer(passThroughDevice.get(), "Vulkan device lost during soft-disabled present");
                    return vr;
                }

                // Submit an overlay-only frame for each swapchain, chained onto
                // the original wait semaphores so the present stays ordered.
                static thread_local std::vector<VkSemaphore> presentWaitSems;
                presentWaitSems.clear();
                presentWaitSems.reserve(pPresentInfo->swapchainCount);

                VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                for (unsigned int i = 0; i < pPresentInfo->swapchainCount; i++)
                {
                    auto swapIt = swapchainMap.find(pPresentInfo->pSwapchains[i]);
                    if (swapIt == swapchainMap.end() || !swapIt->second)
                    {
                        presentWaitSems.push_back(
                            i < pPresentInfo->waitSemaphoreCount ? pPresentInfo->pWaitSemaphores[i] : VK_NULL_HANDLE);
                        continue;
                    }
                    LogicalSwapchain* swap = swapIt->second.get();
                    uint32_t index = pPresentInfo->pImageIndices[i];
                    if (index >= swap->imageCount || index >= swap->overlaySemaphores.size())
                    {
                        presentWaitSems.push_back(VK_NULL_HANDLE);
                        continue;
                    }

                    VkCommandBuffer overlayCmd = passThroughDevice->imguiOverlay->recordFrame(
                        index, swap->images[index], swap->imageViews[index],
                        swap->imageExtent.width, swap->imageExtent.height);

                    if (overlayCmd == VK_NULL_HANDLE)
                    {
                        // No overlay work this frame — fall back to waiting on the
                        // original semaphore (or none if there isn't one).
                        presentWaitSems.push_back(
                            i < pPresentInfo->waitSemaphoreCount ? pPresentInfo->pWaitSemaphores[i] : VK_NULL_HANDLE);
                        continue;
                    }

                    VkSubmitInfo oi = {};
                    oi.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    oi.pWaitDstStageMask = &waitStage;
                    if (i < pPresentInfo->waitSemaphoreCount && pPresentInfo->pWaitSemaphores[i] != VK_NULL_HANDLE)
                    {
                        oi.waitSemaphoreCount = 1;
                        oi.pWaitSemaphores = &pPresentInfo->pWaitSemaphores[i];
                    }
                    oi.commandBufferCount = 1;
                    oi.pCommandBuffers = &overlayCmd;
                    oi.signalSemaphoreCount = 1;
                    oi.pSignalSemaphores = &swap->overlaySemaphores[index];

                    VkFence overlayFence = passThroughDevice->imguiOverlay->getCommandBufferFence(index);
                    VkResult vr = submitToQueue(passThroughDevice.get(), passThroughDevice->queue, 1, &oi, overlayFence);
                    if (vr != VK_SUCCESS)
                    {
                        Logger::err("Toast-only overlay submit failed: " + std::to_string(vr));
                        if (vr == VK_ERROR_DEVICE_LOST)
                            panicLayer(passThroughDevice.get(), "Vulkan device lost during toast-only overlay submit");
                        VkResult passthroughResult = presentToQueue(passThroughDevice.get(), queue, pPresentInfo);
                        reportDeviceLostDiagnostics(passThroughDevice.get(), queue, "vkQueuePresentKHR(toast fallback)", passthroughResult);
                        if (passthroughResult == VK_ERROR_DEVICE_LOST)
                            panicLayer(passThroughDevice.get(), "Vulkan device lost during toast fallback present");
                        return passthroughResult;
                    }
                    presentWaitSems.push_back(swap->overlaySemaphores[index]);
                }

                VkPresentInfoKHR pi = *pPresentInfo;
                pi.waitSemaphoreCount = static_cast<uint32_t>(presentWaitSems.size());
                pi.pWaitSemaphores = presentWaitSems.data();
                VkResult vr = presentToQueue(passThroughDevice.get(), queue, &pi);
                reportDeviceLostDiagnostics(passThroughDevice.get(), queue, "vkQueuePresentKHR(toast overlay)", vr);
                if (vr == VK_ERROR_DEVICE_LOST)
                    panicLayer(passThroughDevice.get(), "Vulkan device lost during toast overlay present");
                return vr;
            }
        }

        if (!isWayland() && !isX11())
        {
            std::shared_ptr<LogicalDevice> passThroughDevice;

            {
                scoped_lock l(globalLock);

                auto devIt = deviceMap.find(GetKey(queue));
                if (devIt == deviceMap.end() || !devIt->second)
                    return VK_ERROR_DEVICE_LOST;
                if (!devIt->second->queue)
                {
                    VkResult vr = presentToQueue(devIt->second.get(), queue, pPresentInfo);
                    reportDeviceLostDiagnostics(devIt->second.get(), queue, "vkQueuePresentKHR(unsupported-surface direct)", vr);
                    if (vr == VK_ERROR_DEVICE_LOST)
                        panicLayer(devIt->second.get(), "Vulkan device lost during unsupported-surface direct present");
                    return vr;
                }

                passThroughDevice = devIt->second;
            }

            VkResult vr = presentToQueue(passThroughDevice.get(), queue, pPresentInfo);
            reportDeviceLostDiagnostics(passThroughDevice.get(), queue, "vkQueuePresentKHR(unsupported-surface passthrough)", vr);
            if (vr == VK_ERROR_DEVICE_LOST)
                panicLayer(passThroughDevice.get(), "Vulkan device lost during unsupported-surface passthrough present");
            return vr;
        }

        // Mark new input frame so dispatch deduplication resets
        if (isWayland())
            beginWaylandInputFrame();
        beginKeyboardInputFrame();

        // Diagnostics depth dump. It rides present rather than submit (the
        // layer does not intercept vkQueueSubmit2), and writes the scene and
        // the depth of the same frame into one packed PNG.
        if (DepthDump::wanted() && pPresentInfo && pPresentInfo->swapchainCount > 0)
        {
            std::shared_ptr<LogicalDevice> dumpDevice;
            DepthState dumpSource = {};
            VkImage backbuffer = VK_NULL_HANDLE;
            VkFormat backbufferFormat = VK_FORMAT_UNDEFINED;
            VkExtent2D backbufferExtent = {0, 0};
            bool transformed = false;
            {
                scoped_lock l(globalLock);
                auto devIt = deviceMap.find(GetKey(queue));
                if (devIt != deviceMap.end() && devIt->second)
                {
                    dumpDevice = devIt->second;
                    const DepthState& active = dumpDevice->activeDepthState;
                    if (hasDepthState(active) && !dumpDevice->depthTransitionHold)
                        dumpSource = active;
                }

                auto scIt = swapchainMap.find(pPresentInfo->pSwapchains[0]);
                if (scIt != swapchainMap.end() && scIt->second)
                {
                    LogicalSwapchain* sc = scIt->second.get();
                    const uint32_t index = pPresentInfo->pImageIndices[0];
                    if (index < sc->images.size())
                    {
                        backbuffer = sc->images[index];
                        backbufferFormat = sc->format;
                        backbufferExtent = sc->imageExtent;
                    }

                    if (!hasDepthState(dumpSource) && index < sc->depthResolvePerImage.size()
                        && sc->depthResolveFormat != VK_FORMAT_UNDEFINED)
                    {
                        const bool msaaTransform = sc->depthResolveMsaaTransform;
                        const DepthResolvePerImage& target = (msaaTransform
                                && index < sc->depthResolveTransformedPerImage.size())
                            ? sc->depthResolveTransformedPerImage[index]
                            : sc->depthResolvePerImage[index];
                        if (target.image != VK_NULL_HANDLE)
                        {
                            dumpSource.image = target.image;
                            dumpSource.imageView = target.imageView;
                            dumpSource.format = msaaTransform ? VK_FORMAT_R32_SFLOAT : sc->depthResolveFormat;
                            dumpSource.extent = sc->depthResolveExtent;
                            dumpSource.samples = VK_SAMPLE_COUNT_1_BIT;
                            dumpSource.observedLayout = (sc->depthResolveUsesShader || msaaTransform)
                                ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                : (isStencilFormat(sc->depthResolveFormat)
                                    ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                    : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
                            transformed = (sc->depthResolveUsesShader || msaaTransform);
                        }
                    }
                }
            }
            if (dumpDevice && hasDepthState(dumpSource))
                DepthDump::readBackAtPresent(dumpDevice.get(), queue, dumpSource, transformed,
                                             backbuffer, backbufferFormat, backbufferExtent);
        }

        // Keybindings - read from settingsManager (can be updated when settings are saved)
        static uint32_t keySymbol = convertToKeySym(settingsManager.getToggleKey());
        static uint32_t reloadKeySymbol = convertToKeySym(settingsManager.getReloadKey());
        static uint32_t overlayKeySymbol = convertToKeySym(settingsManager.getOverlayKey());
        static bool initLogged = false;

        static bool pressed       = false;
        static bool presentEffect = settingsManager.getEnableOnLaunch();
        static bool reloadPressed = false;
        static bool overlayPressed = false;

        std::shared_ptr<LogicalDevice> logicalDeviceShared;
        bool presentEffectSnapshot = false;
        std::vector<std::shared_ptr<LogicalSwapchain>> presentSwapchains;
        std::vector<uint32_t> presentIndices;
        bool presentHasPassthrough = false;
        bool rebuiltThisPresent = false;

        // REMOVED: No longer need rawDeviceForRealloc/queueForRealloc since we removed QueueWaitIdle

        {
            scoped_lock l(globalLock);

            // Guard: if no device for this queue, pass through
            auto devIt = deviceMap.find(GetKey(queue));
            if (devIt == deviceMap.end() || !devIt->second)
                return VK_ERROR_DEVICE_LOST;
            if (!devIt->second->queue)
                return presentToQueue(devIt->second.get(), queue, pPresentInfo);

            LogicalDevice* deviceForSettings = devIt->second.get();
            PassLog::present(pPresentInfo);

            // Check if settings were saved (re-read from settingsManager which is already updated by UI)
            if (deviceForSettings && deviceForSettings->imguiOverlay && deviceForSettings->imguiOverlay->hasSettingsSaved())
            {
                // settingsManager is already updated by the UI, just re-read the values
                keySymbol = convertToKeySym(settingsManager.getToggleKey());
                reloadKeySymbol = convertToKeySym(settingsManager.getReloadKey());
                overlayKeySymbol = convertToKeySym(settingsManager.getOverlayKey());
                initInputBlocker(settingsManager.getOverlayBlockInput());
                if (deviceForSettings->imguiOverlay)
                    setInputBlocked(deviceForSettings->imguiOverlay->isVisible());
                deviceForSettings->imguiOverlay->clearSettingsSaved();
                Logger::info("Settings reloaded from SettingsManager");
            }

            // Check if shader paths were changed (refresh available effects list)
            if (deviceForSettings && deviceForSettings->imguiOverlay && deviceForSettings->imguiOverlay->hasShaderPathsChanged())
            {
                cachedEffects.initialized = false;  // Force re-scan of available effects
                deviceForSettings->imguiOverlay->clearShaderPathsChanged();
                Logger::info("Shader paths changed, effect list refreshed");
            }

            // Deferred chain reload. A rebuild must not free command buffers or
            // destroy effect resources while the GPU still executes them, but a
            // global QueueWaitIdle stalls the present thread. So the reload is
            // armed and run on the first present where every swapchain's
            // in-flight effect submissions have completed.
            if (deviceForSettings && deviceForSettings->pendingChainReload)
            {
                // Wait for the in-flight effect submissions instead of polling
                // for a present where they all happen to be finished: a busy
                // GPU still runs the previous frame when the next present
                // arrives, so the poll kept failing and an effect toggle took
                // up to five seconds to show. The wait is bounded; on timeout
                // the next present tries again.
                std::vector<VkFence> inFlight;
                for (auto& [_, sc] : swapchainMap)
                {
                    if (!sc || sc->logicalDevice != deviceForSettings || sc->fakeImages.empty())
                        continue;
                    for (size_t i = 0; i < sc->effectSubmitFences.size(); ++i)
                    {
                        if (i < sc->effectSubmitFenceUsed.size() && sc->effectSubmitFenceUsed[i]
                            && sc->effectSubmitFences[i] != VK_NULL_HANDLE)
                            inFlight.push_back(sc->effectSubmitFences[i]);
                    }
                }
                bool gpuDone = true;
                if (!inFlight.empty())
                {
                    const VkResult waitResult = deviceForSettings->vkd.WaitForFences(
                        deviceForSettings->device, static_cast<uint32_t>(inFlight.size()), inFlight.data(),
                        VK_TRUE, 100'000'000ull);
                    if (waitResult == VK_ERROR_DEVICE_LOST)
                        panicLayer(deviceForSettings, "Device lost while waiting to reload effects");
                    gpuDone = waitResult == VK_SUCCESS;
                }

                if (gpuDone)
                {
                    reloadAllSwapchains(deviceForSettings, deviceForSettings->pendingChainEffects);
                    deviceForSettings->depthReallocPending = false;
                    deviceForSettings->pendingChainReload = false;
                    deviceForSettings->pendingChainEffects.clear();
                }
            }
            updateArmedUniformSwaps(deviceForSettings, deviceForSettings->imguiOverlay.get());
            if (!initLogged)
            {
                Logger::info("hot-reload initialized, config: " + config->getConfigFilePath());
                initLogged = true;
            }

            // REMOVED: Deferred startup reload was causing race conditions during graphics quality switches

            // Toggle effect on/off (keyboard)
            if (handleKeyPress(keySymbol, pressed))
                presentEffect = !presentEffect;

            // Hot-reload: check for key press or config file change
            bool shouldReload = false;
            bool reloadFromDisk = false;
            if (handleKeyPress(reloadKeySymbol, reloadPressed))
            {
                Logger::debug("reload key pressed");
                shouldReload = true;
                reloadFromDisk = true;
            }
            if (config->hasConfigChanged())
            {
                Logger::debug("config file changed detected");
                shouldReload = true;
                reloadFromDisk = true;
            }

            // Toggle overlay on/off
            if (handleKeyPress(overlayKeySymbol, overlayPressed))
            {
                if (deviceForSettings->imguiOverlay)
                    deviceForSettings->imguiOverlay->toggle();
            }

            // Check for Apply button press in overlay (overlay is at device level)
            LogicalDevice* logicalDevice = deviceForSettings;

            // Toggle effects on/off via overlay checkbox
            if (logicalDevice->imguiOverlay && logicalDevice->imguiOverlay->hasToggleEffectsRequest())
            {
                presentEffect = !presentEffect;
                logicalDevice->imguiOverlay->clearToggleEffectsRequest();
            }

            // only the resolve path needs rebuilding, which the deferred realloc
            // below does per swapchain under its own fence gate. the full chain
            // reload this used to trigger recompiles every shader and re-records
            // every command buffer for a change that does not touch the chain.
            if (logicalDevice->imguiOverlay && logicalDevice->imguiOverlay->hasDepthPinChanged())
            {
                logicalDevice->imguiOverlay->clearDepthPinChanged();
                logicalDevice->depthReallocPending = true;
            }

            if (logicalDevice->imguiOverlay && logicalDevice->imguiOverlay->hasModifiedParams())
            {
                // Modified parameters live in EffectRegistry — effects pick
                // them up at reload time, so all we need to do here is clear
                // the request and trigger a reload.
                logicalDevice->imguiOverlay->clearApplyRequest();
                shouldReload = true;
            }

            if (shouldReload)
            {
                if (logicalDevice->imguiOverlay)
                    logicalDevice->imguiOverlay->refreshShaderProfiles();
                Logger::info("hot-reloading config and effects...");
                auto reloadSelectedEffects = [&]() {
                    cachedEffects.initialized = false;
                    cachedParams.dirty = true;
                    logicalDevice->pendingChainEffects = logicalDevice->imguiOverlay
                        ? logicalDevice->imguiOverlay->getActiveEffects()
                        : config->getOption<std::vector<std::string>>("effects", {});
                    logicalDevice->pendingChainReload = true;
                };

                // the overlay owns the active profile; the static is only for
                // early calls before it exists.
                std::string overlayShaderPath = logicalDevice->imguiOverlay
                    ? logicalDevice->imguiOverlay->getActiveShaderProfilePath()
                    : std::string();
                if (overlayShaderPath.empty())
                    overlayShaderPath = activeShaderProfilePath;

                // Check if overlay wants to load a different config
                if (logicalDevice->imguiOverlay && logicalDevice->imguiOverlay->hasPendingConfig())
                {
                    std::string newConfigPath = logicalDevice->imguiOverlay->getPendingConfigPath();
                    switchConfig(newConfigPath, overlayShaderPath);
                    refreshDepthBuffers(logicalDevice);
                    // Update overlay with effects from the new config
                    std::vector<std::string> newEffects = config->getOption<std::vector<std::string>>("effects", {});
                    std::vector<std::string> disabledEffects = config->getOption<std::vector<std::string>>("disabledEffects", {});
                    logicalDevice->imguiOverlay->setSelectedEffects(newEffects, disabledEffects);
                    logicalDevice->imguiOverlay->clearPendingConfig();
                    reloadSelectedEffects();
                }
                else if (logicalDevice->imguiOverlay && logicalDevice->imguiOverlay->hasPendingShaderProfile())
                {
                    const std::string shaderPath = logicalDevice->imguiOverlay->getPendingShaderProfilePath();
                    if (!shaderPath.empty())
                    {
                        switchConfig(config->getConfigFilePath(), shaderPath);
                        refreshDepthBuffers(logicalDevice);
                        std::vector<std::string> newEffects = config->getOption<std::vector<std::string>>("effects", {});
                        std::vector<std::string> disabledEffects = config->getOption<std::vector<std::string>>("disabledEffects", {});
                        logicalDevice->imguiOverlay->setSelectedEffects(newEffects, disabledEffects);
                    }
                    else
                    {
                        switchConfig(config->getConfigFilePath(), "");
                        refreshDepthBuffers(logicalDevice);
                        const std::vector<std::string> newEffects = config->getOption<std::vector<std::string>>("effects", {});
                        const std::vector<std::string> disabledEffects = config->getOption<std::vector<std::string>>("disabledEffects", {});
                        logicalDevice->imguiOverlay->setSelectedEffects(newEffects, disabledEffects);
                    }
                    logicalDevice->imguiOverlay->clearPendingShaderProfile();
                    reloadSelectedEffects();
                }
                else
                {
                    // only the reload key or an external file change re-reads the
                    // config and re-applies the profile; a UI apply rebuilds the
                    // chain from the registry, which is already the truth
                    if (reloadFromDisk)
                    {
                        config->reload();
                        applyShaderProfile(config.get(), overlayShaderPath);
                        effectRegistry.initializeSelectedEffectsFromConfig();
                        refreshDepthBuffers(logicalDevice);
                    }
                    reloadSelectedEffects();
                }
            }

            // Check for debounced resize reload (separate from config reload)
            // Only call steady_clock::now() when a resize is actually pending
            if (resizeDebounce.pending)
            {
                auto resizeElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - resizeDebounce.lastResizeTime).count();

                if (resizeElapsed >= RESIZE_DEBOUNCE_MS)
                {
                    Logger::info("debounced resize reload after " + std::to_string(resizeElapsed) + "ms");
                    resizeDebounce.pending = false;

                    // Get selected effects from registry (single source of truth)
                    // and arm the fence-gated rebuild instead of rebuilding here.
                    logicalDevice->pendingChainEffects = effectRegistry.getSelectedEffects();
                    logicalDevice->pendingChainReload = true;
                }
            }

            // Keep lock scope small: snapshot pointers and immutable per-present state,
            // then do command submission and present outside the global mutex.
            updateOverlayState(logicalDevice, presentEffect);
            presentEffectSnapshot = presentEffect;
            logicalDeviceShared = devIt->second;

            presentSwapchains.reserve(pPresentInfo->swapchainCount);
            presentIndices.reserve(pPresentInfo->swapchainCount);
            for (unsigned int i = 0; i < pPresentInfo->swapchainCount; i++)
            {
                auto swapIt = swapchainMap.find(pPresentInfo->pSwapchains[i]);
                if (swapIt == swapchainMap.end() || !swapIt->second)
                {
                    Logger::err("present references unknown swapchain");
                    return VK_ERROR_OUT_OF_DATE_KHR;
                }

                LogicalSwapchain* logicalSwapchain = swapIt->second.get();
                uint32_t index = pPresentInfo->pImageIndices[i];
                if (logicalSwapchain->passthrough)
                {
                    // Real images were served for this swapchain; only the real
                    // image list bounds the index, and the whole present goes
                    // straight through below.
                    if (index >= logicalSwapchain->images.size())
                    {
                        Logger::err("present image index out of bounds for passthrough swapchain");
                        return VK_ERROR_OUT_OF_DATE_KHR;
                    }
                    presentHasPassthrough = true;
                }
                else if (index >= logicalSwapchain->imageCount
                    || index >= logicalSwapchain->semaphores.size()
                    || index >= logicalSwapchain->overlaySemaphores.size()
                    || index >= logicalSwapchain->imageViews.size())
                {
                    Logger::err("present image index out of bounds for swapchain");
                    return VK_ERROR_OUT_OF_DATE_KHR;
                }

                const auto& commandBuffers = presentEffectSnapshot
                    ? logicalSwapchain->commandBuffersEffect
                    : logicalSwapchain->commandBuffersNoEffect;
                if (!logicalSwapchain->passthrough && index >= commandBuffers.size())
                {
                    Logger::err("present command buffer index out of bounds");
                    return VK_ERROR_OUT_OF_DATE_KHR;
                }

                presentSwapchains.push_back(swapIt->second);
                presentIndices.push_back(index);
            }
        }

        LogicalDevice* logicalDevice = logicalDeviceShared.get();
        if (!logicalDevice)
            return VK_ERROR_DEVICE_LOST;

        if (presentHasPassthrough)
        {
            // this swapchain was never faked, so submit no layer buffers for
            // it; the app's own present is the only safe one
            VkResult passthroughResult = presentToQueue(logicalDevice, queue, pPresentInfo);
            reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueuePresentKHR(passthrough swapchain)", passthroughResult);
            if (passthroughResult == VK_ERROR_DEVICE_LOST)
                panicLayer(logicalDevice, "Vulkan device lost during passthrough present");
            return passthroughResult;
        }

        // Test hook, see maybeForceSmokeDepthRefresh. Rebuilds the depth path
        // while the app keeps presenting.
        maybeForceSmokeDepthRefresh(logicalDevice);

        // Depth recovery is intentionally non-blocking.  If the currently
        // selected depth image does not exactly match the present swapchain,
        // do not submit our existing effect command buffer: it may reference
        // a depth image that the game has just resized/destroyed.  Pass the
        // application's present straight through while depth is disabled.
        bool bypassDepthForPresent = false;
        {
            scoped_lock depthLock(globalLock);

            // Depth promotion and pin changes happen while the application is
            // recording/submitting its render work. Rebuild our command
            // buffers here, at the next present boundary, after every affected
            // swapchain's previous effect submissions have completed. Without
            // consuming this flag, newly discovered depth is captured but the
            // effects keep using command buffers recorded without depth until
            // a full config reload (F10/Delete) occurs.
            if (logicalDevice->depthReallocPending && !logicalDevice->depthTransitionHold)
            {
                // let the input settle: a burst of transform clicks used to arm a
                // rebuild per frame, each freeing and re-recording the whole chain
                const auto now = std::chrono::steady_clock::now();
                if (!logicalDevice->depthReallocFirstArmed.time_since_epoch().count())
                    logicalDevice->depthReallocFirstArmed = now;

                constexpr auto kDepthRebuildSettle = std::chrono::milliseconds(150);
                if (now - logicalDevice->depthReallocFirstArmed < kDepthRebuildSettle)
                {
                    // stay armed; the recorded buffers are still valid and just carry
                    // the previous transform for another frame or two
                }
                else
                {
                    // Safe mode (the default) idles the queue before the rebuild
                    // below frees command buffers and tears down resolve targets.
                    // The per-image fences only cover the layer's own submissions;
                    // the app's command buffers reference the same resolve
                    // framebuffers and images through the injected resolve subpass,
                    // so freeing them mid-flight hangs the GPU (device lost). The
                    // old full-reload path idled the queue here too; fast mode is
                    // the opt-in for skipping it. This idle is bounded: a stuck
                    // queue must not park the present thread under globalLock.
                    // Keep this very short: this runs on the present thread under
                    // globalLock, and a several-second wait can deadlock the app's
                    // render thread during a swapchain/quality rebuild. If the
                    // queue is still busy, bypass this frame and retry on the next.
                    const bool idleOk = settingsManager.getDepthRebuildMode() != 0
                        || waitQueueIdleBounded(logicalDevice, "safe depth rebuild", 50);

                    if (idleOk)
                    {
                        for (const auto& [_, sc] : swapchainMap)
                            if (sc && sc->logicalDevice == logicalDevice)
                                sc->depthReallocPending = true;
                        logicalDevice->depthReallocPending = false;
                        logicalDevice->depthReallocFirstArmed = {};
                    }
                    else
                    {
                        // everything stays armed; back the retry off so one bad
                        // queue is not a stall every frame
                        logicalDevice->depthReallocFirstArmed = now + std::chrono::seconds(2);
                        bypassDepthForPresent = true;
                    }
                }
            }

            DepthState effectiveDepth = getDepthState(logicalDevice);
            if (hasDepthState(effectiveDepth) &&
                !validateDepthStateForResolve(logicalDevice, effectiveDepth))
                effectiveDepth = {};

            for (const auto& scPtr : presentSwapchains)
            {
                LogicalSwapchain* sc = scPtr.get();
                if (!sc || sc->logicalDevice != logicalDevice || !sc->depthReallocPending
                    || sc->commandBuffersEffect.empty() || logicalDevice->depthTransitionHold)
                    continue;

                if (!depthRebuildFencesReady(logicalDevice, sc))
                {
                    // Keep the request armed and pass through until the last
                    // submission using this swapchain's buffers has completed.
                    bypassDepthForPresent = true;
                    continue;
                }

                DepthState swapchainDepth{};
                if (depthMatchesSwapchainExtent(effectiveDepth, sc))
                    swapchainDepth = effectiveDepth;
                else if (logicalDevice->pinnedDepthImageView == VK_NULL_HANDLE)
                    selectDepthCandidateForSwapchainLocked(logicalDevice, sc, swapchainDepth);

                if (!hasDepthState(effectiveDepth) && hasDepthState(swapchainDepth))
                {
                    effectiveDepth = swapchainDepth;
                    logicalDevice->activeDepthState = swapchainDepth;
                }

                if (!reallocateCommandBuffers(logicalDevice, sc, swapchainDepth))
                {
                    // old buffers stay intact; keep the request armed and use
                    // the depth-free transfer buffers this frame
                    bypassDepthForPresent = true;
                    continue;
                }
                sc->depthReallocPending = false;
                rebuiltThisPresent = true;
                Logger::debug(std::string("deferred depth change rebuilt presented swapchain")
                              + (hasDepthState(swapchainDepth) ? " with depth " : " without depth ")
                              + std::to_string(swapchainDepth.extent.width) + "x"
                              + std::to_string(swapchainDepth.extent.height));
            }

            for (size_t presentIndex = 0; presentIndex < presentSwapchains.size(); ++presentIndex)
            {
                LogicalSwapchain* sc = presentSwapchains[presentIndex].get();
                if (!sc || sc->logicalDevice != logicalDevice)
                    continue;

                // An in-flight fence for this image means its command buffer may
                // still be executing. Submitting the next one unfenced would
                // leave that work untracked, and the rebuild gate can only see
                // fenced submissions, so skip our submit for this frame the way
                // the depth-copy ring skips a busy slot.
                const uint32_t presentImage = presentIndices[presentIndex];
                if (presentImage < sc->effectSubmitFences.size()
                    && presentImage < sc->effectSubmitFenceUsed.size()
                    && sc->effectSubmitFenceUsed[presentImage]
                    && sc->effectSubmitFences[presentImage] != VK_NULL_HANDLE
                    && logicalDevice->vkd.GetFenceStatus(
                           logicalDevice->device, sc->effectSubmitFences[presentImage]) != VK_SUCCESS)
                {
                    bypassDepthForPresent = true;
                    break;
                }

                DepthState currentDepth = getDepthState(logicalDevice);
                const bool currentValid = !hasDepthState(currentDepth)
                    || validateDepthStateForResolve(logicalDevice, currentDepth);
                const bool exactMatch = currentValid
                    && depthMatchesSwapchainExtent(currentDepth, sc);

                auto retryIt = depthRetryStates.find(logicalDevice);
                const bool retryDisabled = retryIt != depthRetryStates.end() && retryIt->second.disabled;

                if (hasDepthState(currentDepth) && (!currentValid || !exactMatch))
                {
                    armDepthRetryLocked(logicalDevice, sc,
                                        currentValid ? "depth extent does not match swapchain"
                                                     : "depth image is no longer valid");
                    bypassDepthForPresent = true;
                    break;
                }

                if (retryDisabled)
                {
                    bypassDepthForPresent = true;

                    if (depthRetryDueLocked(logicalDevice))
                    {
                        DepthState candidate{};
                        if (!selectDepthCandidateForSwapchainLocked(logicalDevice, sc, candidate))
                            candidate = getDepthState(logicalDevice);
                        if (depthMatchesSwapchainExtent(candidate, sc)
                            && validateDepthStateForResolve(logicalDevice, candidate))
                        {
                            if (depthRebuildFencesReady(logicalDevice, sc))
                            {
                                if (!reallocateCommandBuffers(logicalDevice, sc, candidate))
                                {
                                    scheduleDepthRetryLocked(logicalDevice, true);
                                    break;
                                }
                                logicalDevice->activeDepthState = candidate;
                                logicalDevice->depthReallocPending = false;
                                for (auto& [_, swapchain] : swapchainMap)
                                    if (swapchain && swapchain->logicalDevice == logicalDevice
                                        && swapchain.get() != sc)
                                        swapchain->depthReallocPending = true;
                                auto& retry = depthRetryStates[logicalDevice];
                                retry.disabled = false;
                                retry.retryPending = false;
                                retry.retryAt = {};
                                bypassDepthForPresent = false;
                            }
                            else
                                scheduleDepthRetryLocked(logicalDevice, true);
                        }
                        else
                        {
                            Logger::debug("depth retry: no swapchain-sized depth buffer yet (exact or chrome-inset)");
                            scheduleDepthRetryLocked(logicalDevice, false);
                        }
                    }
                    break;
                }
            }

        }

        if (bypassDepthForPresent)
        {
            // The layer serves fake images to the app, so the app's present
            // alone cannot be passed through: the real swapchain image has not
            // been written yet. Fall back to the no-effect transfer command
            // buffers, which copy fake -> real without touching depth. Only
            // use the direct path if those buffers are unavailable.
            bool canUseNoEffect = true;
            for (size_t i = 0; i < presentSwapchains.size(); ++i)
            {
                LogicalSwapchain* sc = presentSwapchains[i].get();
                if (!sc || sc->passthrough)
                    continue;
                if (presentIndices[i] >= sc->commandBuffersNoEffect.size())
                    canUseNoEffect = false;
            }

            if (canUseNoEffect)
            {
                Logger::debug("present: depth unavailable; using no-effect command buffers");
                presentEffectSnapshot = false;
                bypassDepthForPresent = false;
            }
            else
            {
                // The layer only serves fake images when this swapchain is
                // active, so passing the app's present through would present an
                // unwritten real image. This should be unreachable: every
                // active swapchain records no-effect buffers. Force the app to
                // recreate instead of violating the swapchain contract.
                Logger::err("present: no no-effect command buffers; asking the app to recreate the swapchain");
                return VK_ERROR_OUT_OF_DATE_KHR;
            }
        }

        // Reuse static buffers to avoid per-frame heap allocations
        static thread_local std::vector<VkSemaphore> presentSemaphores;
        static thread_local std::vector<VkPipelineStageFlags> waitStages;
        presentSemaphores.clear();
        presentSemaphores.reserve(pPresentInfo->swapchainCount);
        waitStages.assign(pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

        VkImage fgSourceImage = VK_NULL_HANDLE;
        VkImageLayout fgSourceLayout = VK_IMAGE_LAYOUT_GENERAL;
        bool fgSourceReady = false;
        bool fgReplayOverlay = false;
        for (unsigned int i = 0; i < pPresentInfo->swapchainCount; i++)
        {
            LogicalSwapchain* logicalSwapchain = presentSwapchains[i].get();
            uint32_t index = presentIndices[i];

            if (rebuiltThisPresent)
            {
                Logger::debug("present after depth rebuild: submitting image " + std::to_string(index)
                              + " swapchain=" + convertToString(pPresentInfo->pSwapchains[i])
                              + " effects=" + std::to_string(logicalSwapchain->effects.size()));
            }

            // Update effect uniforms only when effects are active (saves CPU+GPU when off).
            // Wrapped in try/catch so a misbehaving effect's per-frame update can
            // never escape into vkQueuePresentKHR (which is noexcept from the
            // app's perspective).
            if (presentEffectSnapshot)
            {
                try
                {
                    for (auto& effect : logicalSwapchain->effects)
                        effect->updateEffect();
                }
                catch (const std::exception& e)
                {
                    panicLayer(logicalDevice,
                        std::string("Effect update threw: ") + e.what());
                    return presentToQueue(logicalDevice, queue, pPresentInfo);
                }
                catch (...)
                {
                    panicLayer(logicalDevice, "Effect update threw unknown exception");
                    return presentToQueue(logicalDevice, queue, pPresentInfo);
                }
            }

            // Submit effect command buffer
            VkSubmitInfo submitInfo = {};
            submitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submitInfo.waitSemaphoreCount = i == 0 ? pPresentInfo->waitSemaphoreCount : 0;
            submitInfo.pWaitSemaphores    = i == 0 ? pPresentInfo->pWaitSemaphores : nullptr;
            submitInfo.pWaitDstStageMask  = i == 0 ? waitStages.data() : nullptr;
            submitInfo.commandBufferCount = 1;
            submitInfo.pCommandBuffers    = nullptr;
            submitInfo.signalSemaphoreCount = 1;
            submitInfo.pSignalSemaphores    = &logicalSwapchain->semaphores[index];

            VkResult vr = VK_SUCCESS;
            {
                // serialized with the destroy hooks and the drain: between this
                // check and the submit the render thread must not be able to
                // retire the generation these buffers reference
                scoped_lock submitLock(globalLock);

                // a depth-generation change leaves the effect buffers pointing
                // at dying resources, but the no-effect transfer buffers do not
                // touch depth. switch to them instead of presenting an unwritten
                // real swapchain image.
                if (logicalDevice->depthTransitionHold || logicalDevice->depthReallocPending
                    || logicalSwapchain->depthReallocPending)
                {
                    Logger::debug("present: depth rebuild pending; using no-effect command buffers (devicePending="
                                  + std::to_string(logicalDevice->depthReallocPending)
                                  + " swapchainPending=" + std::to_string(logicalSwapchain->depthReallocPending)
                                  + " hold=" + std::to_string(logicalDevice->depthTransitionHold) + ")");
                    presentEffectSnapshot = false;
                }

                const auto& submitCommandBuffers = presentEffectSnapshot
                    ? logicalSwapchain->commandBuffersEffect
                    : logicalSwapchain->commandBuffersNoEffect;
                if (index >= submitCommandBuffers.size())
                {
                    Logger::warn("present: command buffer index out of range; skipping layer submit");
                    bypassDepthForPresent = true;
                    break;
                }
                submitInfo.pCommandBuffers = &submitCommandBuffers[index];

                // Signal this image's fence so we can safely update its
                // descriptor sets and rebuild its command buffer in future frames.
                //
                // The fence must be unsignaled to submit with it, and the rebuild
                // gate reads "signaled" as "this image's last submission finished".
                // So the reset belongs here, once that is already true. An
                // in-flight fence is left alone and this submit goes unfenced: the
                // next present re-arms it. (Resetting it early would let the old
                // submission's signal track the new work and disarm the gate.)
                VkFence effectFence = (index < logicalSwapchain->effectSubmitFences.size())
                    ? logicalSwapchain->effectSubmitFences[index] : VK_NULL_HANDLE;
                if (effectFence != VK_NULL_HANDLE
                    && index < logicalSwapchain->effectSubmitFenceUsed.size()
                    && logicalSwapchain->effectSubmitFenceUsed[index])
                {
                    VkResult fenceStatus = logicalDevice->vkd.GetFenceStatus(logicalDevice->device, effectFence);
                    if (fenceStatus == VK_SUCCESS)
                        logicalDevice->vkd.ResetFences(logicalDevice->device, 1, &effectFence);
                    else
                    {
                        if (fenceStatus != VK_NOT_READY)
                            Logger::warn("effect submit fence status returned " + std::to_string(fenceStatus));
                        effectFence = VK_NULL_HANDLE;
                    }
                }
                recordSubmittedBatch(logicalDevice, "effect", index,
                                     submitInfo.waitSemaphoreCount > 0 ? submitInfo.pWaitSemaphores[0] : VK_NULL_HANDLE,
                                     logicalSwapchain->semaphores[index], effectFence);
                vr = submitToQueue(logicalDevice, logicalDevice->queue, 1, &submitInfo, effectFence);
                if (vr == VK_SUCCESS && index < logicalSwapchain->effectSubmitFenceUsed.size())
                    logicalSwapchain->effectSubmitFenceUsed[index] = true;
            }
            if (vr != VK_SUCCESS)
            {
                reportDeviceLostDiagnostics(logicalDevice, logicalDevice->queue, "vkQueueSubmit(effect)", vr);
                if (vr == VK_ERROR_DEVICE_LOST)
                    panicLayer(logicalDevice, "Vulkan device lost during effect submit");
                return vr;
            }

            if (rebuiltThisPresent)
                Logger::debug("present after depth rebuild: effect submit done for image " + std::to_string(index));

            maybeDumpDepthResolveImage(logicalDevice, logicalSwapchain, index, logicalDevice->queue);

            // The generator interpolates the app's frame as it looks before
            // the VKIntox overlay: game HUD and effects stay in, the overlay
            // stays out. It is replayed onto every generated frame below, so
            // the game HUD never drops to half rate and the overlay never
            // reaches the model.
            fgSourceReady = false;
            fgReplayOverlay = false;
            VkCommandBuffer fgSourceCopy = VK_NULL_HANDLE;
            if (logicalSwapchain->fg && settingsManager.getFgEnabled()
                && !logicalSwapchain->fgStale && !logicalSwapchain->fgRecreateRequested)
            {
                fgSourceCopy = logicalSwapchain->fg->copySourceCommand(index);
                if (pPresentInfo->swapchainCount == 1 && fgSourceCopy != VK_NULL_HANDLE)
                {
                    fgSourceImage = logicalSwapchain->fg->frameSourceImage(index);
                    fgSourceLayout = VK_IMAGE_LAYOUT_GENERAL;
                    fgSourceReady = true;
                    fgReplayOverlay = true;
                }
            }
            VkSemaphore finalSemaphore;
            try
            {
                vr = submitOverlayFrame(logicalDevice, logicalSwapchain, index,
                                        fgSourceCopy, finalSemaphore);
            }
            catch (const std::exception& e)
            {
                panicLayer(logicalDevice, std::string("Overlay submit threw: ") + e.what());
                return presentToQueue(logicalDevice, queue, pPresentInfo);
            }
            catch (...)
            {
                panicLayer(logicalDevice, "Overlay submit threw unknown exception");
                return presentToQueue(logicalDevice, queue, pPresentInfo);
            }
            if (vr != VK_SUCCESS)
            {
                reportDeviceLostDiagnostics(logicalDevice, logicalDevice->queue, "submitOverlayFrame", vr);
                if (vr == VK_ERROR_DEVICE_LOST)
                    panicLayer(logicalDevice, "Vulkan device lost during overlay submit");
                return vr;
            }

            if (rebuiltThisPresent)
                Logger::debug("present after depth rebuild: overlay submit done for image " + std::to_string(index));

            presentSemaphores.push_back(finalSemaphore);
        }

        if (bypassDepthForPresent)
        {
            // Reached only if a swapchain is missing its no-effect command
            // buffers. Presenting the app's image directly would be invalid
            // because the app rendered into fake images, so force a recreate.
            Logger::err("present: layer command buffers unavailable; asking the app to recreate the swapchain");
            return VK_ERROR_OUT_OF_DATE_KHR;
        }

        bool fgNeedsRecreate = false;
        // FG frame insertion: the composited frame just finished on
        // presentSemaphores.back(); the engine generates the intermediate
        // frames and presents them ahead of this one. Single swapchain only —
        // inserted frames must own the compositor's FIFO ordering.
        if (pPresentInfo->swapchainCount == 1 && !presentSemaphores.empty())
        {
            const auto logicalSwapchain = presentSwapchains[0];
            if (logicalSwapchain && !logicalSwapchain->passthrough && logicalDevice->effectsEnabled)
            {
                logicalSwapchain->fgPresentCount++;
                FrameGen::FgProfile profile;
                profile.enabled         = settingsManager.getFgEnabled();
                profile.forceVsync      = true;
                static thread_local VkSwapchainKHR fgLoggedSwapchain = VK_NULL_HANDLE;
                if (pPresentInfo->pSwapchains[0] != fgLoggedSwapchain
                    || (logicalSwapchain->fgPresentCount % 300) == 0)
                {
                    fgLoggedSwapchain = pPresentInfo->pSwapchains[0];
                    Logger::debug("FG: present sc=" + convertToString(pPresentInfo->pSwapchains[0])
                        + " images=" + std::to_string(logicalSwapchain->imageCount)
                        + " extent=" + std::to_string(logicalSwapchain->imageExtent.width) + "x"
                        + std::to_string(logicalSwapchain->imageExtent.height)
                        + " fg=" + (logicalSwapchain->fg ? "1" : "0")
                        + " presents=" + std::to_string(logicalSwapchain->fgPresentCount)
                        + " enabled=" + (profile.enabled ? "1" : "0"));
                }
                profile.multiplier      = static_cast<uint32_t>(settingsManager.getFgMultiplier());
                profile.flowScale       = settingsManager.getFgFlowScale();
                profile.performanceMode = settingsManager.getFgPerformanceMode();
                profile.halfPrecision   = settingsManager.getFgHalfPrecision();
                profile.dllPath         = settingsManager.getFgModelPath();

                const auto sameEngineProfile = [](const FrameGen::FgProfile& a, const FrameGen::FgProfile& b)
                {
                    return a.multiplier == b.multiplier
                        && a.flowScale == b.flowScale
                        && a.performanceMode == b.performanceMode
                        && a.halfPrecision == b.halfPrecision
                        && a.dllPath == b.dllPath;
                };
                // an engine finished building in the background: adopt it, and
                // let the checks below retire it if settings moved on meanwhile
                if (logicalSwapchain->fgBuild
                    && logicalSwapchain->fgBuild->done.load(std::memory_order_acquire))
                {
                    auto build = std::move(logicalSwapchain->fgBuild);
                    if (build->thread.joinable())
                        build->thread.join();
                    logicalSwapchain->fgProfile = build->profile;
                    if (build->result)
                    {
                        logicalSwapchain->fg = std::move(build->result);
                        logicalSwapchain->fgStale = false;
                    }
                    else
                    {
                        Logger::err("FG: init failed, frame generation stays off until the next settings change: "
                                    + build->error);
                        logicalSwapchain->fgInitFailed = true;
                    }
                }

                const bool sameEngine = logicalSwapchain->fg
                    && logicalSwapchain->fgProfile.enabled
                    && sameEngineProfile(logicalSwapchain->fgProfile, profile);
                // the create hook prepared this swapchain for FG (usage bit and
                // the session's fixed image count), whether FG was on or not
                const bool createEnabled = logicalSwapchain->fgCapable;
                const auto requestRecreate = [&] {
                    if (!logicalSwapchain->fgRecreateRequested)
                        logicalSwapchain->fgRecreateRequestedAt = logicalSwapchain->fgPresentCount;
                    logicalSwapchain->fgRecreateRequested = true;
                    fgNeedsRecreate = true;
                };

                // Engines replaced in place below are destroyed once every
                // image has been acquired again since (their queued generated
                // frames are then off the display) and the queue has drained.
                if (!logicalSwapchain->fgRetired.empty())
                {
                    const uint32_t settle = logicalSwapchain->imageCount * 3 + 8;
                    auto& retired = logicalSwapchain->fgRetired;
                    const bool due = std::any_of(retired.begin(), retired.end(), [&](const auto& r) {
                        return logicalSwapchain->fgPresentCount - r.retiredAtPresent >= settle;
                    });
                    // a retired presenter parked in a tabbed-out compositor
                    // must not be freed under its own thread
                    const bool dueBusy = std::any_of(retired.begin(), retired.end(), [&](const auto& r) {
                        return logicalSwapchain->fgPresentCount - r.retiredAtPresent >= settle
                            && r.fg && !r.fg->waitPresenterIdle(0);
                    });
                    if (due && !dueBusy && waitQueueIdleBounded(logicalDevice, "FG engine retire", 250))
                    {
                        retired.erase(std::remove_if(retired.begin(), retired.end(), [&](const auto& r) {
                            return logicalSwapchain->fgPresentCount - r.retiredAtPresent >= settle;
                        }), retired.end());
                    }
                }

                // Swaps the live engine out without touching the swapchain;
                // the next block builds a fresh one for the current profile.
                const auto retireEngine = [&] {
                    if (logicalSwapchain->fg)
                    {
                        // its paced frames go out before the next engine's
                        logicalSwapchain->fg->drainPresents();
                        logicalSwapchain->fgRetired.push_back(
                            {std::move(logicalSwapchain->fg), logicalSwapchain->fgPresentCount});
                    }
                    logicalSwapchain->fgStale = false;
                    logicalSwapchain->fgInitFailed = false;
                    logicalSwapchain->fgChangeLogged = false;
                    logicalSwapchain->fgRecreateRequested = false;
                };

                const bool windowFocused = gameWindowFocused();
                if (windowFocused && logicalSwapchain->fgPausedByFocus)
                {
                    logicalSwapchain->fgPausedByFocus = false;
                    Logger::info("FG: window focused again; rebuilding the engine paused by the tab-out");
                    if (logicalSwapchain->fg)
                        retireEngine();
                    logicalSwapchain->fgStale = false;
                    logicalSwapchain->fgInitFailed = false;
                    logicalSwapchain->fgChangeLogged = false;
                }

                // FIFO is what lets generated frames reach the screen. A
                // swapchain created with FG off keeps the app's mode; switching
                // FG on asks the app once to recreate (same image count, so it
                // is no different from a resize). If the app ignores that,
                // FG runs anyway on CPU pacing rather than staying off.
                const bool swapchainFifo = FrameGen::presentModeQueuesEveryFrame(logicalSwapchain->presentMode);
                // Translation-layer hosts never see the SUBOPTIMAL (it is
                // hidden from them), so asking would only keep FG off.
                if (profile.enabled && !swapchainFifo && !logicalSwapchain->fgFifoGaveUp
                    && (!logicalSwapchain->fgFifoReachable || isTranslationLayerHost()))
                {
                    logicalSwapchain->fgFifoGaveUp = true;
                    Logger::warn("FG: this swapchain cannot be switched to FIFO; generating with CPU pacing");
                }
                // give the app a bounded number of presents to act on the
                // request, then run on CPU pacing rather than staying off
                if (profile.enabled && !swapchainFifo && !logicalSwapchain->fgFifoGaveUp
                    && logicalSwapchain->fgRecreateRequested
                    && logicalSwapchain->fgPresentCount - logicalSwapchain->fgRecreateRequestedAt > 120)
                {
                    logicalSwapchain->fgFifoGaveUp = true;
                    logicalSwapchain->fgRecreateRequested = false;
                    Logger::warn("FG: the app did not recreate its swapchain for FIFO; generating with CPU pacing");
                }
                const bool waitingForFifo = profile.enabled && createEnabled && !swapchainFifo
                    && !logicalSwapchain->fgFifoGaveUp;

                if (!profile.enabled)
                {
                    // Switching off never recreates the swapchain: the image
                    // count and present mode stay as they are until the app
                    // recreates for its own reasons. A recreation here was
                    // what crashed Rosemary. The engine is retired in place.
                    if (logicalSwapchain->fg)
                    {
                        Logger::info("FG: switched off; retiring the engine in place");
                        retireEngine();
                    }
                    logicalSwapchain->fgStale = false;
                    logicalSwapchain->fgRecreateRequested = false;
                    // a failure is retried the next time FG is switched on
                    logicalSwapchain->fgInitFailed = false;
                }
                else if (!FrameGen::FgSwapchain::active(logicalDevice, profile))
                {
                    logicalSwapchain->fgInitFailed = true;
                }
                else if (!createEnabled)
                {
                    // created before the engine was usable: only a recreation
                    // through the create hook can add the usage bit
                    requestRecreate();
                }
                else if (waitingForFifo)
                {
                    if (logicalSwapchain->fg)
                        retireEngine();
                    if (!logicalSwapchain->fgRecreateRequested)
                        Logger::info("FG: asking the app to recreate its swapchain with FIFO");
                    requestRecreate();
                }
                else if (logicalSwapchain->fg
                         && (!sameEngine || (logicalSwapchain->fgStale && !logicalSwapchain->fgInitFailed)))
                {
                    // Multiplier, flow scale, performance mode or precision
                    // changed, or FG came back on before the app recreated:
                    // none of it depends on the swapchain, so the engine is
                    // rebuilt in place. Relying on the app to recreate on
                    // SUBOPTIMAL left FG off for good in games that ignore it.
                    Logger::info("FG: settings changed; rebuilding the engine in place");
                    retireEngine();
                }
                else if (logicalSwapchain->fg
                         && (logicalSwapchain->fg->hostLost() || logicalSwapchain->fg->warmupFailed()))
                {
                    if (!windowFocused)
                    {
                        // A tabbed-out compositor can make the host look dead:
                        // scheduleFrames times out on unconsumed frames. Keep
                        // the engine so focus regain can rebuild it.
                        logicalSwapchain->fgPausedByFocus = true;
                        if (!logicalSwapchain->fgChangeLogged)
                        {
                            logicalSwapchain->fgChangeLogged = true;
                            Logger::info("FG: host is unresponsive while the window is unfocused; will retry on focus");
                        }
                    }
                    else
                    {
                        logicalSwapchain->fgStale = true;
                        logicalSwapchain->fgInitFailed = true;
                        if (!logicalSwapchain->fgChangeLogged)
                        {
                            logicalSwapchain->fgChangeLogged = true;
                            Logger::err("FG: host lost or warmup failed; frame generation is disabled until settings change");
                        }
                    }
                }
                else if (!logicalSwapchain->fg && logicalSwapchain->fgInitFailed
                         && !sameEngineProfile(logicalSwapchain->fgProfile, profile))
                {
                    // the last attempt failed with other settings: retry
                    logicalSwapchain->fgInitFailed = false;
                }

                if (profile.enabled && createEnabled && !waitingForFifo
                    && logicalSwapchain->fgRecreateRequested)
                {
                    // the app did not recreate: stop asking and run on CPU
                    // pacing instead of leaving FG off
                    Logger::warn("FG: the app did not recreate its swapchain; generating without vsync pacing");
                    logicalSwapchain->fgRecreateRequested = false;
                }

                if (profile.enabled && createEnabled && !waitingForFifo
                    && !logicalSwapchain->fg && !logicalSwapchain->fgBuild && !logicalSwapchain->fgInitFailed
                    && (logicalSwapchain->fgPresentCount >= 30
                        || (logicalSwapchain->imageExtent.width >= 640
                            && logicalSwapchain->imageExtent.height >= 360))
                    && FrameGen::FgSwapchain::active(logicalDevice, profile))
                {
                    auto build = std::make_unique<LogicalSwapchain::FgBuild>();
                    build->profile = profile;
                    LogicalSwapchain::FgBuild* state = build.get();
                    LogicalSwapchain* target = logicalSwapchain.get();
                    try
                    {
                        build->thread = std::thread([state, logicalDevice, target] {
                            try
                            {
                                state->result = std::make_unique<FrameGen::FgSwapchain>(
                                    logicalDevice, target, state->profile);
                            }
                            catch (const std::exception& e)
                            {
                                state->error = e.what();
                            }
                            catch (...)
                            {
                                state->error = "unknown error";
                            }
                            state->done.store(true, std::memory_order_release);
                        });
                        logicalSwapchain->fgBuild = std::move(build);
                    }
                    catch (const std::exception& e)
                    {
                        Logger::err(std::string("FG: could not start the engine build: ") + e.what());
                        logicalSwapchain->fgInitFailed = true;
                        logicalSwapchain->fgProfile = profile;
                    }
                }

                if (logicalSwapchain->fg && profile.enabled
                    && !logicalSwapchain->fgStale && !logicalSwapchain->fgRecreateRequested)
                {
                    // FIFO swapchains are paced by vsync; keep an app's
                    // per-present mode switch (swapchain_maintenance1) from
                    // leaving it, or the generated frames are dropped again.
                    if (swapchainFifo)
                        FrameGen::forceFifoInPresentChain(pPresentInfo);
                    const VkResult fgResult = logicalSwapchain->fg->present(
                        logicalDevice, logicalSwapchain.get(),
                        pPresentInfo->pImageIndices[0],
                        queue, presentSemaphores.back(), fgSourceImage, fgSourceLayout, fgSourceReady,
                        fgReplayOverlay, pPresentInfo);
                    if (fgResult == VK_SUBOPTIMAL_KHR && isTranslationLayerHost())
                        return VK_SUCCESS;
                    return fgResult;
                }
                fgNeedsRecreate = logicalSwapchain->fgRecreateRequested;
            }
        }

        VkPresentInfoKHR presentInfo   = *pPresentInfo;
        presentInfo.waitSemaphoreCount = presentSemaphores.size();
        presentInfo.pWaitSemaphores    = presentSemaphores.data();

        if (rebuiltThisPresent)
            Logger::debug("present after depth rebuild: final QueuePresentKHR with "
                          + std::to_string(presentSemaphores.size()) + " semaphore(s)");

        VkResult presentResult = presentToQueue(logicalDevice, queue, &presentInfo);
        reportDeviceLostDiagnostics(logicalDevice, queue, "vkQueuePresentKHR(final)", presentResult);
        if (presentResult == VK_ERROR_DEVICE_LOST)
            panicLayer(logicalDevice, "Vulkan device lost during final present");
        
        const bool hideSuboptimal = presentResult == VK_SUBOPTIMAL_KHR && isTranslationLayerHost();

        // OUT_OF_DATE / SUBOPTIMAL: flag the affected swapchains for reset.
        if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR)
        {
            Logger::warn("QueuePresentKHR returned " + std::string(presentResult == VK_ERROR_OUT_OF_DATE_KHR ? "OUT_OF_DATE" : "SUBOPTIMAL") + ", flagging swapchains for reset");
            scoped_lock l(globalLock);
            for (unsigned int i = 0; i < pPresentInfo->swapchainCount; i++)
            {
                auto swapIt = swapchainMap.find(pPresentInfo->pSwapchains[i]);
                if (swapIt != swapchainMap.end() && swapIt->second)
                {
                    LogicalSwapchain* sc = swapIt->second.get();
                    // Reset the source view so the next rebuild tears the old
                    // resolve images down and frees them. Nulling the image
                    // handles here instead made destroyDepthResolveResources skip
                    // them, leaking a set of full-res images per present.
                    sc->depthResolveSourceView = VK_NULL_HANDLE;
                    // Flag for reload on next valid frame
                    sc->rebuildEffectsOnNextPresent = true;
                }
            }
            // returning SUCCESS here hid OUT_OF_DATE from the application,
            // which is the standard recreate-now signal; its present path then
            // waited forever on frames the compositor would never take.
            // SUBOPTIMAL is different: the swapchain still presents, and
            // Rosemary's recreate path is the one that starves its drawables.
            if (hideSuboptimal)
            {
                Logger::warn("QueuePresentKHR: reporting SUCCESS for SUBOPTIMAL on a translation-layer host");
                return VK_SUCCESS;
            }
            return presentResult;
        }
        
        if (fgNeedsRecreate && presentResult == VK_SUCCESS)
        {
            Logger::info("FG: requesting swapchain recreation to apply frame-generation settings");
            // Translation-layer hosts rebuild their drawable ring on
            // SUBOPTIMAL. Never leave the request armed when we hide it, or
            // every present repeats the request and the overlay/effects
            // flicker. Clear it and let FG run with the session's pool.
            if (isTranslationLayerHost())
            {
                for (const auto& sc : presentSwapchains)
                    if (sc)
                        sc->fgRecreateRequested = false;
                Logger::warn("FG: suppressing the swapchain recreation request on a translation-layer host");
                return VK_SUCCESS;
            }
            return VK_SUBOPTIMAL_KHR;
        }
        return presentResult;
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
    {
        if (!swapchain)
            return;

        scoped_lock l(globalLock);
        // we need to delete the infos of the oldswapchain

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroySwapchainKHR " + convertToString(swapchain); });
        // A destroy for a swapchain the layer already deferred: retry its
        // presenter, but never call the driver twice or while it is parked.
        for (auto deferredIt = deferredSwapchains.begin(); deferredIt != deferredSwapchains.end(); ++deferredIt)
        {
            LogicalSwapchain* sc = deferredIt->swapchain.get();
            if (!sc || !sc->logicalDevice || sc->handle != swapchain)
                continue;
            if (sc->destroy())
            {
                sc->logicalDevice->vkd.DestroySwapchainKHR(
                    sc->logicalDevice->device, swapchain,
                    deferredIt->hasAllocator ? &deferredIt->allocator : nullptr);
                sc->handle = VK_NULL_HANDLE;
                deferredSwapchains.erase(deferredIt);
            }
            else
            {
                Logger::info("vkDestroySwapchainKHR: swapchain is already deferred; still waiting for its parked FG present");
            }
            return;
        }
        retryDeferredSwapchains(swapchain);
        auto devIt = deviceMap.find(GetKey(device));
        bool layerTeardownIdled = true;
        {
            auto it = swapchainMap.find(swapchain);
            if (it != swapchainMap.end() && it->second)
            {
                std::shared_ptr<LogicalSwapchain> logicalSwapchain = it->second;
                swapchainMap.erase(it);
                layerTeardownIdled = logicalSwapchain->destroy();
                if (!layerTeardownIdled)
                {
                    DeferredSwapchain deferred;
                    deferred.swapchain = std::move(logicalSwapchain);
                    if (pAllocator)
                    {
                        deferred.allocator = *pAllocator;
                        deferred.hasAllocator = true;
                    }
                    deferredSwapchains.push_back(std::move(deferred));
                    Logger::warn("vkDestroySwapchainKHR: deferring the logical swapchain until its parked FG present leaves the compositor");
                }
            }
        }
        if (devIt != deviceMap.end() && devIt->second)
        {
            if (layerTeardownIdled)
                devIt->second->vkd.DestroySwapchainKHR(device, swapchain, pAllocator);
            else
                Logger::warn("vkDestroySwapchainKHR: deferring real swapchain destroy; layer teardown could not idle the queue");
        }
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroySwapchainKHR done " + convertToString(swapchain); });
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateRenderPass(VkDevice device,
                                                            const VkRenderPassCreateInfo* pCreateInfo,
                                                            const VkAllocationCallbacks* pAllocator,
                                                            VkRenderPass* pRenderPass)
    {
        scoped_lock l(globalLock);
        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        VkResult vr;
        if (!logicalDevice->effectsEnabled || !VKIntox::depthCaptureActive()
            || !pCreateInfo || pCreateInfo->attachmentCount == 0)
        {
            vr = logicalDevice->vkd.CreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        std::vector<VkAttachmentDescription> attachments(
            pCreateInfo->pAttachments,
            pCreateInfo->pAttachments + pCreateInfo->attachmentCount);

        bool changed = false;
        for (auto& attachment : attachments)
            changed = forceDepthAttachmentStoreOp(attachment) || changed;

        if (!changed)
        {
            vr = logicalDevice->vkd.CreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        VkRenderPassCreateInfo createInfo = *pCreateInfo;
        createInfo.pAttachments = attachments.data();
        Logger::debug("forcing depth attachment storeOp=STORE for VkRenderPassCreateInfo with attachmentCount="
                      + std::to_string(createInfo.attachmentCount));
        vr = logicalDevice->vkd.CreateRenderPass(device, &createInfo, pAllocator, pRenderPass);
        if (vr == VK_SUCCESS && pRenderPass)
        {
            for (uint32_t ai = 0; ai < createInfo.attachmentCount; ai++)
            {
                if (isDepthFormat(createInfo.pAttachments[ai].format))
                {
                    logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = createInfo.pAttachments[ai].finalLayout;
                    break;
                }
            }
            PassLog::renderPassCreated(*pRenderPass, &createInfo);
        }
        return vr;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateRenderPass2(VkDevice device,
                                                             const VkRenderPassCreateInfo2* pCreateInfo,
                                                             const VkAllocationCallbacks* pAllocator,
                                                             VkRenderPass* pRenderPass)
    {
        scoped_lock l(globalLock);
        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        VkResult vr;
        if (!logicalDevice->effectsEnabled || !VKIntox::depthCaptureActive()
            || !pCreateInfo || pCreateInfo->attachmentCount == 0)
        {
            vr = logicalDevice->vkd.CreateRenderPass2(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        std::vector<VkAttachmentDescription2> attachments(
            pCreateInfo->pAttachments,
            pCreateInfo->pAttachments + pCreateInfo->attachmentCount);

        bool changed = false;
        for (auto& attachment : attachments)
            changed = forceDepthAttachmentStoreOp(attachment) || changed;

        if (!changed)
        {
            vr = logicalDevice->vkd.CreateRenderPass2(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        VkRenderPassCreateInfo2 createInfo = *pCreateInfo;
        createInfo.pAttachments = attachments.data();
        Logger::debug("forcing depth attachment storeOp=STORE for VkRenderPassCreateInfo2 with attachmentCount="
                      + std::to_string(createInfo.attachmentCount));
        vr = logicalDevice->vkd.CreateRenderPass2(device, &createInfo, pAllocator, pRenderPass);
        if (vr == VK_SUCCESS && pRenderPass)
        {
            for (uint32_t ai = 0; ai < createInfo.attachmentCount; ai++)
            {
                if (isDepthFormat(createInfo.pAttachments[ai].format))
                {
                    logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = createInfo.pAttachments[ai].finalLayout;
                    break;
                }
            }
            PassLog::renderPassCreated(*pRenderPass, &createInfo);
        }
        return vr;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateRenderPass2KHR(VkDevice device,
                                                                const VkRenderPassCreateInfo2* pCreateInfo,
                                                                const VkAllocationCallbacks* pAllocator,
                                                                VkRenderPass* pRenderPass)
    {
        scoped_lock l(globalLock);
        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        VkResult vr;
        if (!logicalDevice->effectsEnabled || !VKIntox::depthCaptureActive()
            || !pCreateInfo || pCreateInfo->attachmentCount == 0)
        {
            vr = logicalDevice->vkd.CreateRenderPass2KHR(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        std::vector<VkAttachmentDescription2> attachments(
            pCreateInfo->pAttachments,
            pCreateInfo->pAttachments + pCreateInfo->attachmentCount);

        bool changed = false;
        for (auto& attachment : attachments)
            changed = forceDepthAttachmentStoreOp(attachment) || changed;

        if (!changed)
        {
            vr = logicalDevice->vkd.CreateRenderPass2KHR(device, pCreateInfo, pAllocator, pRenderPass);
            if (vr == VK_SUCCESS && pRenderPass)
            {
                for (uint32_t ai = 0; ai < pCreateInfo->attachmentCount; ai++)
                {
                    if (isDepthFormat(pCreateInfo->pAttachments[ai].format))
                    {
                        logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = pCreateInfo->pAttachments[ai].finalLayout;
                        break;
                    }
                }
                PassLog::renderPassCreated(*pRenderPass, pCreateInfo);
            }
            return vr;
        }

        VkRenderPassCreateInfo2 createInfo = *pCreateInfo;
        createInfo.pAttachments = attachments.data();
        Logger::debug("forcing depth attachment storeOp=STORE for VkRenderPassCreateInfo2KHR with attachmentCount="
                      + std::to_string(createInfo.attachmentCount));
        vr = logicalDevice->vkd.CreateRenderPass2KHR(device, &createInfo, pAllocator, pRenderPass);
        if (vr == VK_SUCCESS && pRenderPass)
        {
            for (uint32_t ai = 0; ai < createInfo.attachmentCount; ai++)
            {
                if (isDepthFormat(createInfo.pAttachments[ai].format))
                {
                    logicalDevice->renderPassDepthFinalLayouts[*pRenderPass] = createInfo.pAttachments[ai].finalLayout;
                    break;
                }
            }
            PassLog::renderPassCreated(*pRenderPass, &createInfo);
        }
        return vr;
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroyRenderPass(VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator)
    {
        scoped_lock l(globalLock);
        PassLog::renderPassDestroyed(renderPass);
        if (!device)
            return;
        auto devIt = deviceMap.find(GetKey(device));
        if (devIt != deviceMap.end() && devIt->second)
        {
            devIt->second->renderPassDepthFinalLayouts.erase(renderPass);
            Hud::renderPassDestroyed(devIt->second.get(), renderPass);
            devIt->second->vkd.DestroyRenderPass(device, renderPass, pAllocator);
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateImage(VkDevice                     device,
                                                       const VkImageCreateInfo*     pCreateInfo,
                                                       const VkAllocationCallbacks* pAllocator,
                                                       VkImage*                     pImage)
    {
        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return VK_ERROR_DEVICE_LOST;
            return logicalDevice->vkd.CreateImage(device, pCreateInfo, pAllocator, pImage);
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        if (!logicalDevice->effectsEnabled)
            return logicalDevice->vkd.CreateImage(device, pCreateInfo, pAllocator, pImage);
        if (isDepthFormat(pCreateInfo->format)
            && ((pCreateInfo->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        {
            Logger::debug("detected depth image with format: " + convertToString(pCreateInfo->format));
            Logger::debug(std::to_string(pCreateInfo->extent.width) + "x" + std::to_string(pCreateInfo->extent.height));
            Logger::debug("samples: " + convertToString(pCreateInfo->samples));
            Logger::debug(
                std::to_string((pCreateInfo->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));

            VkImageCreateInfo modifiedCreateInfo = *pCreateInfo;
            // resolve needs TRANSFER_SRC, the shader fallback needs SAMPLED.
            //
            // TRANSIENT can't coexist with either (VUID-VkImageCreateInfo-usage-00963).
            // mobile apps set it for lazy allocation, and on tiled renderers the
            // image then has no backing outside the app's pass — sampling it gives
            // garbage. that's why depth was blank in roblox while colour postproc
            // worked. strip it so the image is sampleable.
            if (modifiedCreateInfo.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
            {
                modifiedCreateInfo.usage &= ~VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
                Logger::info("stripped VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT from depth image "
                             "(format=" + convertToString(pCreateInfo->format)
                             + ", samples=" + convertToString(pCreateInfo->samples)
                             + ") — required for layer-side sampling/resolve");
            }
            modifiedCreateInfo.usage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

            // Metadata reflects the *actual* usage flags passed to the driver
            // (post-modification), so downstream code can correctly reason about
            // what the image can do.
            DepthImageMetadata metadata = {
                modifiedCreateInfo.usage,
                pCreateInfo->samples,
                pCreateInfo->tiling,
            };

            VkResult result = logicalDevice->vkd.CreateImage(device, &modifiedCreateInfo, pAllocator, pImage);
            if (result != VK_SUCCESS)
                return result;

            logicalDevice->depthImages.push_back(*pImage);
            logicalDevice->depthFormats.push_back(pCreateInfo->format);
            logicalDevice->depthImageExtents[*pImage] = pCreateInfo->extent;
            logicalDevice->depthImageMetadata[*pImage] = metadata;
            Logger::debug("tracked depth image metadata: image=" + convertToString(*pImage)
                          + " usage=0x" + formatHexU64(static_cast<uint64_t>(metadata.usage))
                          + " samples=" + convertToString(metadata.samples)
                          + " tiling=" + convertToString(metadata.tiling)
                          + " transient=" + std::string((metadata.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0 ? "true" : "false"));

            return result;
        }
        else
        {
            return logicalDevice->vkd.CreateImage(device, pCreateInfo, pAllocator, pImage);
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_BindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize memoryOffset)
    {
        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return VK_ERROR_DEVICE_LOST;
            return logicalDevice->vkd.BindImageMemory(device, image, memory, memoryOffset);
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        // No layer bookkeeping needed here — depth image metadata is populated
        // at CreateImage time and used at CmdBeginRenderPass time. The previous
        // implementation did a std::find and then returned `result` either way.
        return logicalDevice->vkd.BindImageMemory(device, image, memory, memoryOffset);
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateImageView(VkDevice device,
                                                           const VkImageViewCreateInfo* pCreateInfo,
                                                           const VkAllocationCallbacks* pAllocator,
                                                           VkImageView* view)
    {
        if (pCreateInfo && Logger::isLevelEnabled(LogLevel::Trace))
        {
            Logger::trace("vkCreateImageView image=" + convertToString(pCreateInfo->image)
                          + " format=" + convertToString(pCreateInfo->format)
                          + " type=" + convertToString(pCreateInfo->viewType));
        }
        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return VK_ERROR_DEVICE_LOST;
            VkResult result = logicalDevice->vkd.CreateImageView(device, pCreateInfo, pAllocator, view);
            if (result == VK_SUCCESS && view)
                PassLog::imageViewCreated(*view, pCreateInfo->image);
            return result;
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        VkResult result = logicalDevice->vkd.CreateImageView(device, pCreateInfo, pAllocator, view);
        if (result != VK_SUCCESS)
            return result;
        if (view)
            PassLog::imageViewCreated(*view, pCreateInfo->image);
        if (!logicalDevice->effectsEnabled)
            return result;

        DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromImage(logicalDevice, pCreateInfo->image);
        if (snapshotTarget.swapchain != VK_NULL_HANDLE)
        {
            Logger::debug("tracked snapshot target image view: appView=" + convertToString(*view)
                          + " image=" + convertToString(pCreateInfo->image)
                          + " swapchain=" + convertToString(snapshotTarget.swapchain)
                          + " imageIndex=" + std::to_string(snapshotTarget.imageIndex));
            logicalDevice->snapshotTargetViewStates[*view] = snapshotTarget;
        }

        if ((pCreateInfo->subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0)
            return result;

        auto imageIt = std::find(logicalDevice->depthImages.begin(), logicalDevice->depthImages.end(), pCreateInfo->image);
        if (imageIt == logicalDevice->depthImages.end())
            return result;

        size_t i = std::distance(logicalDevice->depthImages.begin(), imageIt);
        // Bounds-check the parallel vectors before indexing.
        if (i >= logicalDevice->depthFormats.size())
        {
            Logger::warn("CreateImageView: depth image index " + std::to_string(i)
                         + " out of depthFormats range (" + std::to_string(logicalDevice->depthFormats.size())
                         + "); skipping depth view tracking for image="
                         + convertToString(pCreateInfo->image));
            return result;
        }
        VkImageView sampledView = getOrCreateTrackedDepthSampleViewLocked(logicalDevice, pCreateInfo->image, logicalDevice->depthFormats[i]);
        Logger::debug("tracked depth image view created: appView=" + convertToString(*view)
                      + " sampledView=" + convertToString(sampledView)
                      + " image=" + convertToString(pCreateInfo->image)
                      + " aspect=" + convertToString(pCreateInfo->subresourceRange.aspectMask));
        DepthState depth;
        depth.image = pCreateInfo->image;
        depth.imageView = sampledView;
        depth.format = logicalDevice->depthFormats[i];
        auto extentIt = logicalDevice->depthImageExtents.find(depth.image);
        if (extentIt != logicalDevice->depthImageExtents.end())
            depth.extent = extentIt->second;
        auto metadataIt = logicalDevice->depthImageMetadata.find(depth.image);
        if (metadataIt != logicalDevice->depthImageMetadata.end())
        {
            depth.samples = metadataIt->second.samples;
            depth.transient = (metadataIt->second.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0;
        }
        logicalDevice->depthViewStates[*view] = depth;

        return result;
    }

    // In-flight layer submissions can still be reading a depth handle the app
    // is destroying; destroy-while-read is the freeze at target recreation.
    // Give them a bounded window, then let the app's teardown proceed.
    static void drainLayerSubmissionsForDestroyLocked(LogicalDevice* logicalDevice, uint32_t timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        bool pending = true;
        while (pending && std::chrono::steady_clock::now() < deadline)
        {
            pending = false;
            for (auto& [handle, sc] : swapchainMap)
            {
                if (!sc || sc->logicalDevice != logicalDevice)
                    continue;
                for (size_t i = 0; i < sc->effectSubmitFences.size() && i < sc->effectSubmitFenceUsed.size(); i++)
                {
                    if (!sc->effectSubmitFenceUsed[i] || sc->effectSubmitFences[i] == VK_NULL_HANDLE)
                        continue;
                    if (logicalDevice->vkd.GetFenceStatus(logicalDevice->device, sc->effectSubmitFences[i]) != VK_SUCCESS)
                        pending = true;
                }
            }
            if (pending)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (pending)
            Logger::warn("depth destroy sync: layer submissions were still in flight after "
                         + std::to_string(timeoutMs) + "ms; destroying depth handles anyway");
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroyImageView(VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator)
    {
        if (!imageView)
            return;
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroyImageView view=" + convertToString(imageView); });

        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return;
            PassLog::imageViewDestroyed(imageView);
            logicalDevice->vkd.DestroyImageView(device, imageView, pAllocator);
            return;
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return;
        // a view the layer baked into its own framebuffers may still be read by
        // in-flight submissions; drain them before letting it die
        const bool viewTrackedByLayer = logicalDevice->snapshotTargetViewStates.count(imageView) != 0
            || logicalDevice->depthViewStates.count(imageView) != 0;
        logicalDevice->snapshotTargetViewStates.erase(imageView);
        logicalDevice->depthViewStates.erase(imageView);
        PassLog::imageViewDestroyed(imageView);
        clearTrackedDepthScopesLocked(logicalDevice, [imageView](const DepthState& state) { return state.imageView == imageView; });

        for (auto it = logicalDevice->framebufferDepthStates.begin(); it != logicalDevice->framebufferDepthStates.end();)
        {
            if (it->second.imageView == imageView)
                it = logicalDevice->framebufferDepthStates.erase(it);
            else
                ++it;
        }

        if (logicalDevice->activeDepthState.imageView == imageView)
        {
            logicalDevice->activeDepthState = {};
            // Clear stale pin: the pinned view was just destroyed, so
            // getDepthState() would fall back to the (now-empty) active state.
            logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
            // roblox re-creates its scene targets mid-generation; nothing ours
            // may keep referencing the old image
            armDepthTransitionHoldLocked(logicalDevice, "active depth view destroyed");
            DepthState depth = getDepthState(logicalDevice);
            updateDeviceDepthStateLocked(logicalDevice, depth, "DestroyImageView");
        }
        else if (logicalDevice->pinnedDepthImageView == imageView)
        {
            // Pinned view destroyed but it wasn't the active depth — just
            // clear the pin so we fall back to auto-promotion.
            Logger::debug("DestroyImageView: clearing stale pinned depth view");
            logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
        }

        if (viewTrackedByLayer)
            drainLayerSubmissionsForDestroyLocked(logicalDevice, 2000);

        logicalDevice->vkd.DestroyImageView(device, imageView, pAllocator);
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateFramebuffer(VkDevice device,
                                                             const VkFramebufferCreateInfo* pCreateInfo,
                                                             const VkAllocationCallbacks* pAllocator,
                                                             VkFramebuffer* pFramebuffer)
    {
        if (pCreateInfo && Logger::isLevelEnabled(LogLevel::Trace))
        {
            Logger::trace("vkCreateFramebuffer renderPass=" + convertToString(pCreateInfo->renderPass)
                          + " attachments=" + std::to_string(pCreateInfo->attachmentCount)
                          + " extent=" + std::to_string(pCreateInfo->width) + "x" + std::to_string(pCreateInfo->height));
        }
        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return VK_ERROR_DEVICE_LOST;
            VkResult result = logicalDevice->vkd.CreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
            if (result == VK_SUCCESS && pFramebuffer)
                PassLog::framebufferCreated(*pFramebuffer, pCreateInfo);
            return result;
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return VK_ERROR_DEVICE_LOST;
        VkResult result = logicalDevice->vkd.CreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
        if (result != VK_SUCCESS)
            return result;
        if (pFramebuffer)
            PassLog::framebufferCreated(*pFramebuffer, pCreateInfo);
        if (!logicalDevice->effectsEnabled)
            return result;

        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++)
        {
            auto it = logicalDevice->depthViewStates.find(pCreateInfo->pAttachments[i]);
            if (it != logicalDevice->depthViewStates.end())
            {
                Logger::debug("tracked depth framebuffer attachment: framebuffer=" + convertToString(*pFramebuffer)
                              + " attachmentView=" + convertToString(pCreateInfo->pAttachments[i])
                              + " sampledView=" + convertToString(it->second.imageView)
                              + " image=" + convertToString(it->second.image));
                logicalDevice->framebufferDepthStates[*pFramebuffer] = it->second;
                break;
            }
        }

        DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromImageViews(
            logicalDevice, pCreateInfo->pAttachments, pCreateInfo->attachmentCount);
        if (snapshotTarget.swapchain != VK_NULL_HANDLE)
        {
            Logger::debug("tracked framebuffer snapshot target: framebuffer=" + convertToString(*pFramebuffer)
                          + " swapchain=" + convertToString(snapshotTarget.swapchain)
                          + " imageIndex=" + std::to_string(snapshotTarget.imageIndex));
            logicalDevice->framebufferSnapshotTargets[*pFramebuffer] = snapshotTarget;
        }
        else
        {
            Logger::debug("framebuffer has no snapshot target: framebuffer=" + convertToString(*pFramebuffer)
                          + " attachments=" + std::to_string(pCreateInfo->attachmentCount));
        }

        return result;
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator)
    {
        if (!framebuffer)
            return;
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroyFramebuffer framebuffer=" + convertToString(framebuffer); });

        if (!VKIntox::depthCaptureActive())
        {
            scoped_lock l(globalLock);
            LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
            if (logicalDevice == nullptr)
                return;
            PassLog::framebufferDestroyed(framebuffer);
            logicalDevice->vkd.DestroyFramebuffer(device, framebuffer, pAllocator);
            return;
        }

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return;
        logicalDevice->framebufferDepthStates.erase(framebuffer);
        logicalDevice->framebufferSnapshotTargets.erase(framebuffer);
        PassLog::framebufferDestroyed(framebuffer);
        logicalDevice->vkd.DestroyFramebuffer(device, framebuffer, pAllocator);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBeginRenderPass(VkCommandBuffer commandBuffer,
                                                          const VkRenderPassBeginInfo* pRenderPassBegin,
                                                          VkSubpassContents contents)
    {
        if (pRenderPassBegin && Logger::isLevelEnabled(LogLevel::Trace))
        {
            Logger::trace("vkCmdBeginRenderPass cb=" + convertToString(commandBuffer)
                          + " renderPass=" + convertToString(pRenderPassBegin->renderPass)
                          + " framebuffer=" + convertToString(pRenderPassBegin->framebuffer));
        }
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                VkImageLayout rpDepthFinalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                auto rpLayoutIt = logicalDevice->renderPassDepthFinalLayouts.find(pRenderPassBegin->renderPass);
                if (rpLayoutIt != logicalDevice->renderPassDepthFinalLayouts.end())
                    rpDepthFinalLayout = rpLayoutIt->second;
                // Secondary instances (webviews, helper renderers) keep their own
                // render passes and depth images; tracking them here mixes state
                // into the game's capture and forces depth instrumentation on a
                // device that never asked for effects.
                if (logicalDevice->effectsEnabled)
                {
                    DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromRenderPassBegin(logicalDevice, pRenderPassBegin);
                    beginTrackedDepthScope(logicalDevice,
                                           commandBuffer,
                                           selectDepthStateFromRenderPassBegin(logicalDevice, pRenderPassBegin),
                                           snapshotTarget,
                                           rpDepthFinalLayout,
                                           pRenderPassBegin->renderArea);
                    PassLog::begin(commandBuffer, pRenderPassBegin->renderPass, pRenderPassBegin->framebuffer,
                                   pRenderPassBegin->renderArea, snapshotTarget);
                    Hud::beginRenderPass(logicalDevice, commandBuffer, pRenderPassBegin);
                }
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBeginRenderPass2(VkCommandBuffer commandBuffer,
                                                           const VkRenderPassBeginInfo* pRenderPassBegin,
                                                           const VkSubpassBeginInfo* pSubpassBeginInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBeginRenderPass2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                VkImageLayout rpDepthFinalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                auto rpLayoutIt = logicalDevice->renderPassDepthFinalLayouts.find(pRenderPassBegin->renderPass);
                if (rpLayoutIt != logicalDevice->renderPassDepthFinalLayouts.end())
                    rpDepthFinalLayout = rpLayoutIt->second;
                // Secondary instances (webviews, helper renderers) keep their own
                // render passes and depth images; tracking them here mixes state
                // into the game's capture and forces depth instrumentation on a
                // device that never asked for effects.
                if (logicalDevice->effectsEnabled)
                {
                    DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromRenderPassBegin(logicalDevice, pRenderPassBegin);
                    beginTrackedDepthScope(logicalDevice,
                                           commandBuffer,
                                           selectDepthStateFromRenderPassBegin(logicalDevice, pRenderPassBegin),
                                           snapshotTarget,
                                           rpDepthFinalLayout,
                                           pRenderPassBegin->renderArea);
                    PassLog::begin(commandBuffer, pRenderPassBegin->renderPass, pRenderPassBegin->framebuffer,
                                   pRenderPassBegin->renderArea, snapshotTarget);
                    Hud::beginRenderPass(logicalDevice, commandBuffer, pRenderPassBegin);
                }
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdBeginRenderPass2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBeginRenderPass2KHR(VkCommandBuffer commandBuffer,
                                                              const VkRenderPassBeginInfo* pRenderPassBegin,
                                                              const VkSubpassBeginInfo* pSubpassBeginInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBeginRenderPass2KHR(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                VkImageLayout rpDepthFinalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                auto rpLayoutIt = logicalDevice->renderPassDepthFinalLayouts.find(pRenderPassBegin->renderPass);
                if (rpLayoutIt != logicalDevice->renderPassDepthFinalLayouts.end())
                    rpDepthFinalLayout = rpLayoutIt->second;
                // Secondary instances (webviews, helper renderers) keep their own
                // render passes and depth images; tracking them here mixes state
                // into the game's capture and forces depth instrumentation on a
                // device that never asked for effects.
                if (logicalDevice->effectsEnabled)
                {
                    DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromRenderPassBegin(logicalDevice, pRenderPassBegin);
                    beginTrackedDepthScope(logicalDevice,
                                           commandBuffer,
                                           selectDepthStateFromRenderPassBegin(logicalDevice, pRenderPassBegin),
                                           snapshotTarget,
                                           rpDepthFinalLayout,
                                           pRenderPassBegin->renderArea);
                    PassLog::begin(commandBuffer, pRenderPassBegin->renderPass, pRenderPassBegin->framebuffer,
                                   pRenderPassBegin->renderArea, snapshotTarget);
                    Hud::beginRenderPass(logicalDevice, commandBuffer, pRenderPassBegin);
                }
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdBeginRenderPass2KHR(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
    }

    void seedTrackedDepthScopeFromRenderingInfo(LogicalDevice* logicalDevice,
                                                VkCommandBuffer commandBuffer,
                                                const VkRenderingInfo* pRenderingInfo)
    {
        VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (pRenderingInfo && pRenderingInfo->pDepthAttachment)
            depthFinalLayout = pRenderingInfo->pDepthAttachment->imageLayout;

        DepthSnapshotTarget snapshotTarget = selectDepthSnapshotTargetFromRenderingInfo(logicalDevice, pRenderingInfo);
        beginTrackedDepthScope(logicalDevice,
                               commandBuffer,
                               selectDepthStateFromRenderingInfo(logicalDevice, pRenderingInfo),
                               snapshotTarget,
                               depthFinalLayout,
                               pRenderingInfo ? pRenderingInfo->renderArea : VkRect2D{});
        PassLog::beginDynamic(commandBuffer, pRenderingInfo, snapshotTarget);
        Hud::beginRendering(logicalDevice, commandBuffer, pRenderingInfo);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBeginRendering(commandBuffer, pRenderingInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                if (logicalDevice->effectsEnabled)
                    seedTrackedDepthScopeFromRenderingInfo(logicalDevice, commandBuffer, pRenderingInfo);
            }
        }

        if (logicalDevice)
        {
            if (pRenderingInfo && logicalDevice->effectsEnabled)
            {
                VkRenderingInfo renderingInfo = *pRenderingInfo;
                VkRenderingAttachmentInfo depthAttachment = {};
                VkRenderingAttachmentInfo stencilAttachment = {};
                bool changed = false;

                if (pRenderingInfo->pDepthAttachment)
                {
                    depthAttachment = *pRenderingInfo->pDepthAttachment;
                    changed = forceDepthAttachmentStoreOp(depthAttachment, false) || changed;
                    renderingInfo.pDepthAttachment = &depthAttachment;
                }

                if (pRenderingInfo->pStencilAttachment)
                {
                    stencilAttachment = *pRenderingInfo->pStencilAttachment;
                    changed = forceDepthAttachmentStoreOp(stencilAttachment, true) || changed;
                    renderingInfo.pStencilAttachment = &stencilAttachment;
                }

                if (changed)
                {
                    Logger::debug("forcing depth attachment storeOp=STORE for VkRenderingInfo on commandBuffer="
                                  + convertToString(commandBuffer));
                    logicalDevice->vkd.CmdBeginRendering(commandBuffer, &renderingInfo);
                    return;
                }
            }

            logicalDevice->vkd.CmdBeginRendering(commandBuffer, pRenderingInfo);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBeginRenderingKHR(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBeginRenderingKHR(commandBuffer, pRenderingInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                if (logicalDevice->effectsEnabled)
                    seedTrackedDepthScopeFromRenderingInfo(logicalDevice, commandBuffer, pRenderingInfo);
            }
        }

        if (logicalDevice)
        {
            if (pRenderingInfo && logicalDevice->effectsEnabled)
            {
                VkRenderingInfo renderingInfo = *pRenderingInfo;
                VkRenderingAttachmentInfo depthAttachment = {};
                VkRenderingAttachmentInfo stencilAttachment = {};
                bool changed = false;

                if (pRenderingInfo->pDepthAttachment)
                {
                    depthAttachment = *pRenderingInfo->pDepthAttachment;
                    changed = forceDepthAttachmentStoreOp(depthAttachment, false) || changed;
                    renderingInfo.pDepthAttachment = &depthAttachment;
                }

                if (pRenderingInfo->pStencilAttachment)
                {
                    stencilAttachment = *pRenderingInfo->pStencilAttachment;
                    changed = forceDepthAttachmentStoreOp(stencilAttachment, true) || changed;
                    renderingInfo.pStencilAttachment = &stencilAttachment;
                }

                if (changed)
                {
                    Logger::debug("forcing depth attachment storeOp=STORE for VkRenderingInfoKHR on commandBuffer="
                                  + convertToString(commandBuffer));
                    logicalDevice->vkd.CmdBeginRenderingKHR(commandBuffer, &renderingInfo);
                    return;
                }
            }

            logicalDevice->vkd.CmdBeginRenderingKHR(commandBuffer, pRenderingInfo);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdEndRenderPass(VkCommandBuffer commandBuffer)
    {
        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCmdEndRenderPass cb=" + convertToString(commandBuffer); });
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdEndRenderPass(commandBuffer);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && !logicalDevice->effectsEnabled)
        {
            logicalDevice->vkd.CmdEndRenderPass(commandBuffer);
            return;
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdEndRenderPass(commandBuffer);

            // v3: evaluate candidate and set pending copy. NO command recording.
            const int method = settingsManager.getDepthCaptureMethod();
            if (method == 1 || method == 2)
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass",
                                     &promoted, &snapTarget, &depthFinalLayout);
                DepthState currentActive = logicalDevice->activeDepthState;

                if (hasDepthState(promoted) && (snapTarget.swapchain != VK_NULL_HANDLE || sameDepthState(currentActive, promoted)))
                {
                    VkImageLayout sourceLayout = (depthFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                        ? depthFinalLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    // the promoted depth may belong to the generation being torn down
                    if (!logicalDevice->depthTransitionHold)
                        logicalDevice->depthCopy.publish(promoted, sourceLayout);
                }
            }
            else
            {
                // Method 0: just end the scope normally (no capture)
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass", &promoted, &snapTarget);
            }
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdEndRenderPass2(VkCommandBuffer commandBuffer, const VkSubpassEndInfo* pSubpassEndInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdEndRenderPass2(commandBuffer, pSubpassEndInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && !logicalDevice->effectsEnabled)
        {
            logicalDevice->vkd.CmdEndRenderPass2(commandBuffer, pSubpassEndInfo);
            return;
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdEndRenderPass2(commandBuffer, pSubpassEndInfo);

            const int method = settingsManager.getDepthCaptureMethod();
            if (method == 1 || method == 2)
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass2",
                                     &promoted, &snapTarget, &depthFinalLayout);
                DepthState currentActive = logicalDevice->activeDepthState;

                if (hasDepthState(promoted) && (snapTarget.swapchain != VK_NULL_HANDLE || sameDepthState(currentActive, promoted)))
                {
                    VkImageLayout sourceLayout = (depthFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                        ? depthFinalLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    // the promoted depth may belong to the generation being torn down
                    if (!logicalDevice->depthTransitionHold)
                        logicalDevice->depthCopy.publish(promoted, sourceLayout);
                }
            }
            else
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass2", &promoted, &snapTarget);
            }
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdEndRenderPass2KHR(VkCommandBuffer commandBuffer, const VkSubpassEndInfo* pSubpassEndInfo)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdEndRenderPass2KHR(commandBuffer, pSubpassEndInfo);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && !logicalDevice->effectsEnabled)
        {
            logicalDevice->vkd.CmdEndRenderPass2KHR(commandBuffer, pSubpassEndInfo);
            return;
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdEndRenderPass2KHR(commandBuffer, pSubpassEndInfo);

            const int method = settingsManager.getDepthCaptureMethod();
            if (method == 1 || method == 2)
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass2KHR",
                                     &promoted, &snapTarget, &depthFinalLayout);
                DepthState currentActive = logicalDevice->activeDepthState;

                if (hasDepthState(promoted) && (snapTarget.swapchain != VK_NULL_HANDLE || sameDepthState(currentActive, promoted)))
                {
                    VkImageLayout sourceLayout = (depthFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                        ? depthFinalLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    // the promoted depth may belong to the generation being torn down
                    if (!logicalDevice->depthTransitionHold)
                        logicalDevice->depthCopy.publish(promoted, sourceLayout);
                }
            }
            else
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderPass2KHR", &promoted, &snapTarget);
            }
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdEndRendering(VkCommandBuffer commandBuffer)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdEndRendering(commandBuffer);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && !logicalDevice->effectsEnabled)
        {
            logicalDevice->vkd.CmdEndRendering(commandBuffer);
            return;
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdEndRendering(commandBuffer);

            const int method = settingsManager.getDepthCaptureMethod();
            if (method == 1 || method == 2)
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRendering",
                                     &promoted, &snapTarget, &depthFinalLayout);
                DepthState currentActive = logicalDevice->activeDepthState;

                if (hasDepthState(promoted) && (snapTarget.swapchain != VK_NULL_HANDLE || sameDepthState(currentActive, promoted)))
                {
                    VkImageLayout sourceLayout = (depthFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                        ? depthFinalLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    // the promoted depth may belong to the generation being torn down
                    if (!logicalDevice->depthTransitionHold)
                        logicalDevice->depthCopy.publish(promoted, sourceLayout);
                }
            }
            else
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRendering", &promoted, &snapTarget);
            }
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdEndRenderingKHR(VkCommandBuffer commandBuffer)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdEndRenderingKHR(commandBuffer);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice && !logicalDevice->effectsEnabled)
        {
            logicalDevice->vkd.CmdEndRenderingKHR(commandBuffer);
            return;
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdEndRenderingKHR(commandBuffer);

            const int method = settingsManager.getDepthCaptureMethod();
            if (method == 1 || method == 2)
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderingKHR",
                                     &promoted, &snapTarget, &depthFinalLayout);
                DepthState currentActive = logicalDevice->activeDepthState;

                if (hasDepthState(promoted) && (snapTarget.swapchain != VK_NULL_HANDLE || sameDepthState(currentActive, promoted)))
                {
                    VkImageLayout sourceLayout = (depthFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED)
                        ? depthFinalLayout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    // the promoted depth may belong to the generation being torn down
                    if (!logicalDevice->depthTransitionHold)
                        logicalDevice->depthCopy.publish(promoted, sourceLayout);
                }
            }
            else
            {
                scoped_lock l(globalLock);
                DepthState promoted = {};
                DepthSnapshotTarget snapTarget = {};
                endTrackedDepthScope(logicalDevice, commandBuffer, "CmdEndRenderingKHR", &promoted, &snapTarget);
            }
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdCopyImage(VkCommandBuffer commandBuffer,
                                                    VkImage srcImage,
                                                    VkImageLayout srcImageLayout,
                                                    VkImage dstImage,
                                                    VkImageLayout dstImageLayout,
                                                    uint32_t regionCount,
                                                    const VkImageCopy* pRegions)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdCopyImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdCopyImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
            scoped_lock l(globalLock);
            PassLog::copyImage(commandBuffer, srcImage, dstImage, pRegions, regionCount);
            Hud::copyImage(logicalDevice, commandBuffer, srcImage, dstImage);
            tryActivatePendingTransferLinkedDepthScope(logicalDevice, commandBuffer, dstImage, "CmdCopyImage");
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdExecuteCommands(VkCommandBuffer commandBuffer,
                                                          uint32_t commandBufferCount,
                                                          const VkCommandBuffer* pCommandBuffers)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                accumulateExecutedCommandBufferDraws(logicalDevice, commandBuffer, pCommandBuffers, commandBufferCount);
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdBlitImage(VkCommandBuffer commandBuffer,
                                                    VkImage srcImage,
                                                    VkImageLayout srcImageLayout,
                                                    VkImage dstImage,
                                                    VkImageLayout dstImageLayout,
                                                    uint32_t regionCount,
                                                    const VkImageBlit* pRegions,
                                                    VkFilter filter)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdBlitImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
                logicalDevice = devIt->second.get();
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdBlitImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
            scoped_lock l(globalLock);
            PassLog::blitImage(commandBuffer, srcImage, dstImage, pRegions, regionCount, filter);
            Hud::blitImage(logicalDevice, commandBuffer, srcImage, dstImage);
            tryActivatePendingTransferLinkedDepthScope(logicalDevice, commandBuffer, dstImage, "CmdBlitImage");
        }
    }

    // ReShade-style depth preservation: when the app clears the depth attachment
    // mid-render-pass (vkCmdClearAttachments), record a depth snapshot BEFORE
    // the clear is issued. This captures the pre-clear depth so effects can use
    // it even if the app clears depth at the end of the frame (which Roblox and
    // many deferred renderers do). Without this, the end-of-render-pass snapshot
    // would capture the cleared (empty) depth.
    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdClearAttachments(VkCommandBuffer commandBuffer,
                                                           uint32_t attachmentCount,
                                                           const VkClearAttachment* pAttachments,
                                                           uint32_t rectCount,
                                                           const VkClearRect* pRects)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdClearAttachments(commandBuffer, attachmentCount, pAttachments, rectCount, pRects);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        DepthState depthToPreserve = {};
        DepthSnapshotTarget snapshotTarget = {};
        bool hasDepthClear = false;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();

                // Check if this clear includes the depth attachment we're tracking.
                auto scopeIt = logicalDevice->commandBufferDepthStates.find(commandBuffer);
                if (scopeIt != logicalDevice->commandBufferDepthStates.end()
                    && scopeIt->second.inRenderScope
                    && hasDepthState(scopeIt->second.depthState))
                {
                    for (uint32_t i = 0; i < attachmentCount; i++)
                    {
                        if (pAttachments[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
                        {
                            depthToPreserve = scopeIt->second.depthState;
                            snapshotTarget = scopeIt->second.snapshotTarget;
                            hasDepthClear = true;
                            break;
                        }
                    }
                }
            }
        }

        // Record a snapshot BEFORE the clear captures the pre-clear depth.
        // This is the key ReShade technique for preserving depth in deferred
        // renderers that clear depth between passes.
        if (logicalDevice && hasDepthClear && hasDepthState(depthToPreserve))
        {
            if (hasPresentableSnapshotTarget(snapshotTarget))
                recordDepthResolveSnapshotForCommandBuffer(logicalDevice, commandBuffer, depthToPreserve, &snapshotTarget);
            else
                recordDepthResolveSnapshotForAllSwapchains(logicalDevice, commandBuffer, depthToPreserve);
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdClearAttachments(commandBuffer, attachmentCount, pAttachments, rectCount, pRects);
    }

    // ReShade-style depth preservation for out-of-render-pass depth clears.
    // If the app calls vkCmdClearDepthStencilImage on a tracked depth image,
    // record a snapshot BEFORE the clear.
    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdClearDepthStencilImage(VkCommandBuffer commandBuffer,
                                                                 VkImage image,
                                                                 VkImageLayout imageLayout,
                                                                 const VkClearDepthStencilValue* pDepthStencil,
                                                                 uint32_t rangeCount,
                                                                 const VkImageSubresourceRange* pRanges)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdClearDepthStencilImage(commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        DepthState depthToPreserve = {};
        bool shouldPreserve = false;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();

                // If this image is the currently-active depth source, preserve it.
                if (logicalDevice->activeDepthState.image == image && hasDepthState(logicalDevice->activeDepthState))
                {
                    depthToPreserve = logicalDevice->activeDepthState;
                    shouldPreserve = true;
                }
            }
        }

        if (logicalDevice && shouldPreserve)
        {
            Logger::debug("CmdClearDepthStencilImage: preserving depth before clear of active depth image="
                          + convertToString(image));
            recordDepthResolveSnapshotForAllSwapchains(logicalDevice, commandBuffer, depthToPreserve);
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdClearDepthStencilImage(commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDraw(VkCommandBuffer commandBuffer,
                                               uint32_t vertexCount,
                                               uint32_t instanceCount,
                                               uint32_t firstVertex,
                                               uint32_t firstInstance)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDraw(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, 1, vertexCount, false);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDraw(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
            Hud::draw(logicalDevice, commandBuffer, true, vertexCount, instanceCount);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndexed(VkCommandBuffer commandBuffer,
                                                      uint32_t indexCount,
                                                      uint32_t instanceCount,
                                                      uint32_t firstIndex,
                                                      int32_t vertexOffset,
                                                      uint32_t firstInstance)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, 1, indexCount, true);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndirect(VkCommandBuffer commandBuffer,
                                                       VkBuffer buffer,
                                                       VkDeviceSize offset,
                                                       uint32_t drawCount,
                                                       uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndirect(commandBuffer, buffer, offset, drawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, drawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndirect(commandBuffer, buffer, offset, drawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer,
                                                              VkBuffer buffer,
                                                              VkDeviceSize offset,
                                                              uint32_t drawCount,
                                                              uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndexedIndirect(commandBuffer, buffer, offset, drawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, drawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndexedIndirect(commandBuffer, buffer, offset, drawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndirectCount(VkCommandBuffer commandBuffer,
                                                            VkBuffer buffer,
                                                            VkDeviceSize offset,
                                                            VkBuffer countBuffer,
                                                            VkDeviceSize countBufferOffset,
                                                            uint32_t maxDrawCount,
                                                            uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, maxDrawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndirectCountKHR(VkCommandBuffer commandBuffer,
                                                               VkBuffer buffer,
                                                               VkDeviceSize offset,
                                                               VkBuffer countBuffer,
                                                               VkDeviceSize countBufferOffset,
                                                               uint32_t maxDrawCount,
                                                               uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, maxDrawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer,
                                                                   VkBuffer buffer,
                                                                   VkDeviceSize offset,
                                                                   VkBuffer countBuffer,
                                                                   VkDeviceSize countBufferOffset,
                                                                   uint32_t maxDrawCount,
                                                                   uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndexedIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, maxDrawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndexedIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdDrawIndexedIndirectCountKHR(VkCommandBuffer commandBuffer,
                                                                      VkBuffer buffer,
                                                                      VkDeviceSize offset,
                                                                      VkBuffer countBuffer,
                                                                      VkDeviceSize countBufferOffset,
                                                                      uint32_t maxDrawCount,
                                                                      uint32_t stride)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdDrawIndexedIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                countTrackedDepthDraw(logicalDevice, commandBuffer, maxDrawCount);
            }
        }

        if (logicalDevice)
        {
            logicalDevice->vkd.CmdDrawIndexedIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
            Hud::draw(logicalDevice, commandBuffer, false, 0, 0);
        }
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdSetViewport(VkCommandBuffer commandBuffer,
                                                      uint32_t firstViewport,
                                                      uint32_t viewportCount,
                                                      const VkViewport* pViewports)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                if (firstViewport == 0 && viewportCount > 0 && pViewports)
                {
                    auto& drawState = logicalDevice->commandBufferDrawStates[commandBuffer];
                    drawState.viewport = pViewports[0];
                    drawState.viewportValid = true;
                }
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_CmdSetScissor(VkCommandBuffer commandBuffer,
                                                     uint32_t firstScissor,
                                                     uint32_t scissorCount,
                                                     const VkRect2D* pScissors)
    {
        if (!VKIntox::depthCaptureActive())
        {
            if (std::shared_ptr<LogicalDevice> logicalDevice = lookupLogicalDeviceFast(GetKey(commandBuffer)))
                logicalDevice->vkd.CmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
            return;
        }

        LogicalDevice* logicalDevice = nullptr;
        {
            scoped_lock l(globalLock);
            auto devIt = deviceMap.find(GetKey(commandBuffer));
            if (devIt != deviceMap.end())
            {
                logicalDevice = devIt->second.get();
                if (firstScissor == 0 && scissorCount > 0 && pScissors)
                {
                    auto& drawState = logicalDevice->commandBufferDrawStates[commandBuffer];
                    drawState.scissor = pScissors[0];
                    drawState.scissorValid = true;
                }
            }
        }

        if (logicalDevice)
            logicalDevice->vkd.CmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
    }

    // The WithCount setters (core 1.3 and EXT) replace the whole viewport state.
    // Missing them leaves the depth area tracking whatever an earlier pass set,
    // and the depth buffer gets stretched by the wrong factor.
    static LogicalDevice* trackDynamicState(VkCommandBuffer commandBuffer, const VkViewport* viewport,
                                            const VkRect2D* scissor)
    {
        scoped_lock l(globalLock);
        auto devIt = deviceMap.find(GetKey(commandBuffer));
        if (devIt == deviceMap.end())
            return nullptr;
        LogicalDevice* logicalDevice = devIt->second.get();
        if (VKIntox::depthCaptureActive() && (viewport || scissor))
        {
            auto& drawState = logicalDevice->commandBufferDrawStates[commandBuffer];
            if (viewport)
            {
                drawState.viewport = *viewport;
                drawState.viewportValid = true;
            }
            if (scissor)
            {
                drawState.scissor = *scissor;
                drawState.scissorValid = true;
            }
        }
        return logicalDevice;
    }

#define VKINTOX_WITH_COUNT_HOOK(name, type, viewportArg, scissorArg, primary, fallback) \
    VKAPI_ATTR void VKAPI_CALL VKIntox_##name(VkCommandBuffer commandBuffer, uint32_t count, const type* values) \
    { \
        const type* first = count > 0 ? values : nullptr; \
        if (LogicalDevice* device = trackDynamicState(commandBuffer, viewportArg, scissorArg)) \
        { \
            const auto next = device->vkd.primary ? device->vkd.primary : device->vkd.fallback; \
            if (next) \
                next(commandBuffer, count, values); \
        } \
    }

    VKINTOX_WITH_COUNT_HOOK(CmdSetViewportWithCount, VkViewport, first, nullptr,
                            CmdSetViewportWithCount, CmdSetViewportWithCountEXT)
    VKINTOX_WITH_COUNT_HOOK(CmdSetViewportWithCountEXT, VkViewport, first, nullptr,
                            CmdSetViewportWithCountEXT, CmdSetViewportWithCount)
    VKINTOX_WITH_COUNT_HOOK(CmdSetScissorWithCount, VkRect2D, nullptr, first,
                            CmdSetScissorWithCount, CmdSetScissorWithCountEXT)
    VKINTOX_WITH_COUNT_HOOK(CmdSetScissorWithCountEXT, VkRect2D, nullptr, first,
                            CmdSetScissorWithCountEXT, CmdSetScissorWithCount)
#undef VKINTOX_WITH_COUNT_HOOK

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_BeginCommandBuffer(VkCommandBuffer commandBuffer,
                                                              const VkCommandBufferBeginInfo* pBeginInfo)
    {
        scoped_lock l(globalLock);

        auto devIt = deviceMap.find(GetKey(commandBuffer));
        if (devIt == deviceMap.end() || !devIt->second)
        {
            // Not our device — pass through.  Returning an error here would break
            // applications that use multiple VkDevices (only one goes through us).
            // Fall through to the loader's dispatch table.
            // Since we don't have the real dispatch table, the loader will retry.
            // The safest correct action is to return NOT_READY so the loader
            // falls back to the next layer.  However, since we intercepted this
            // call, the dispatch table is already set by the loader to point to
            // our function — so we cannot pass through here.  Return success
            // and let the actual BeginCommandBuffer happen through the normal
            // dispatch path (the command buffer's first pointer routes to the
            // real driver's implementation, not back to us).
            //
            // In practice, this code path is extremely rare because
            // VKIntox_GetDeviceProcAddr only returns our interceptors for
            // devices we created (via the deviceMap lookup at line 4744-4748).
            return VK_SUCCESS;
        }

        LogicalDevice* logicalDevice = devIt->second.get();
        logicalDevice->commandBufferRecordedDrawCounts[commandBuffer] = 0;
        logicalDevice->commandBufferDepthStates.erase(commandBuffer);
        logicalDevice->commandBufferDrawStates.erase(commandBuffer);
        logicalDevice->pendingTransferLinkedDepthScopes.erase(commandBuffer);
        PassLog::commandBufferBegan(commandBuffer);
        Hud::commandBufferBegan(commandBuffer);

        return logicalDevice->vkd.BeginCommandBuffer(commandBuffer, pBeginInfo);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_FreeCommandBuffers(VkDevice device,
                                                          VkCommandPool commandPool,
                                                          uint32_t commandBufferCount,
                                                          const VkCommandBuffer* pCommandBuffers)
    {
        scoped_lock l(globalLock);

        auto devIt = deviceMap.find(GetKey(device));
        if (devIt == deviceMap.end() || !devIt->second)
            return;  // Not our device — nothing to clean up

        LogicalDevice* logicalDevice = devIt->second.get();
        if (pCommandBuffers)
        {
            for (uint32_t i = 0; i < commandBufferCount; ++i)
            {
                logicalDevice->commandBufferRecordedDrawCounts.erase(pCommandBuffers[i]);
                logicalDevice->commandBufferDepthStates.erase(pCommandBuffers[i]);
                logicalDevice->commandBufferDrawStates.erase(pCommandBuffers[i]);
                logicalDevice->pendingTransferLinkedDepthScopes.erase(pCommandBuffers[i]);
                PassLog::commandBufferFreed(pCommandBuffers[i]);
                Hud::commandBufferFreed(pCommandBuffers[i]);
            }
        }

        logicalDevice->vkd.FreeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator)
    {
        if (!image)
            return;

        scoped_lock l(globalLock);

        LogicalDevice* logicalDevice = deviceMap[GetKey(device)].get();
        if (logicalDevice == nullptr)
            return;

        // Check if this is a tracked depth image
        auto it = std::find(logicalDevice->depthImages.begin(), logicalDevice->depthImages.end(), image);
        if (it != logicalDevice->depthImages.end())
        {
            // before any of this branch's destroys: the layer's own sampled view
            // and the app's image can both still be read by in-flight work
            drainLayerSubmissionsForDestroyLocked(logicalDevice, 2000);
            size_t i = std::distance(logicalDevice->depthImages.begin(), it);

            // Remove from tracking lists
            logicalDevice->depthImageExtents.erase(image);
            logicalDevice->depthImageMetadata.erase(image);
            logicalDevice->depthImages.erase(it);
            // TODO what if an image gets destroyed before binding memory?
            if (i < logicalDevice->depthImageViews.size())
            {
                logicalDevice->vkd.DestroyImageView(logicalDevice->device, logicalDevice->depthImageViews[i], nullptr);
                logicalDevice->depthImageViews.erase(logicalDevice->depthImageViews.begin() + i);
            }
            if (i < logicalDevice->depthFormats.size())
                logicalDevice->depthFormats.erase(logicalDevice->depthFormats.begin() + i);

            for (auto viewIt = logicalDevice->depthViewStates.begin(); viewIt != logicalDevice->depthViewStates.end();)
            {
                if (viewIt->second.image == image)
                    viewIt = logicalDevice->depthViewStates.erase(viewIt);
                else
                    ++viewIt;
            }
            for (auto fbIt = logicalDevice->framebufferDepthStates.begin(); fbIt != logicalDevice->framebufferDepthStates.end();)
            {
                if (fbIt->second.image == image)
                    fbIt = logicalDevice->framebufferDepthStates.erase(fbIt);
                else
                    ++fbIt;
            }

            clearTrackedDepthScopesLocked(logicalDevice, [image](const DepthState& state) { return state.image == image; });

            if (logicalDevice->activeDepthState.image == image)
            {
                logicalDevice->activeDepthState = {};
                // Also clear the pin if it references a view of this image
                if (logicalDevice->pinnedDepthImageView != VK_NULL_HANDLE)
                {
                    auto pinIt = logicalDevice->depthViewStates.find(logicalDevice->pinnedDepthImageView);
                    if (pinIt == logicalDevice->depthViewStates.end() || pinIt->second.image == image)
                        logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
                }
                // same as the view path: resolve targets and copies still
                // reference the image being recreated
                armDepthTransitionHoldLocked(logicalDevice, "active depth image destroyed");
                DepthState depth = getDepthState(logicalDevice);
                updateDeviceDepthStateLocked(logicalDevice, depth, "DestroyImage");
            }
            else
            {
                // Image wasn't active, but clear pin if it referenced this image
                if (logicalDevice->pinnedDepthImageView != VK_NULL_HANDLE)
                {
                    auto pinIt = logicalDevice->depthViewStates.find(logicalDevice->pinnedDepthImageView);
                    if (pinIt != logicalDevice->depthViewStates.end() && pinIt->second.image == image)
                    {
                        Logger::debug("DestroyImage: clearing stale pinned depth view (image destroyed)");
                        logicalDevice->pinnedDepthImageView = VK_NULL_HANDLE;
                    }
                }
            }
        }

        logicalDevice->vkd.DestroyImage(logicalDevice->device, image, pAllocator);
    }

    ///////////////////////////////////////////////////////////////////////////////////////////
    // Wayland surface interception — capture wl_display for input

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateWaylandSurfaceKHR(
        VkInstance                              instance,
        const VkWaylandSurfaceCreateInfoKHR*    pCreateInfo,
        const VkAllocationCallbacks*            pAllocator,
        VkSurfaceKHR*                           pSurface)
    {
        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateWaylandSurfaceKHR"; });
        if (primaryInstanceDispatchKey && primaryInstanceDispatchKey == GetKey(instance)
            && pCreateInfo && pCreateInfo->display)
            setWaylandDisplay(pCreateInfo->display);

        // Forward to the real implementation via the next layer
        auto nextFunc = (PFN_vkCreateWaylandSurfaceKHR)
            instanceDispatchMap[GetKey(instance)].GetInstanceProcAddr(
                instanceMap[GetKey(instance)], "vkCreateWaylandSurfaceKHR");
        if (!nextFunc)
            return VK_ERROR_EXTENSION_NOT_PRESENT;

        const VkResult result = nextFunc(instance, pCreateInfo, pAllocator, pSurface);
        if (result == VK_SUCCESS && pSurface && *pSurface != VK_NULL_HANDLE
            && primaryInstanceDispatchKey && primaryInstanceDispatchKey == GetKey(instance)
            && pCreateInfo && pCreateInfo->surface)
        {
            // Capture only after the handle exists: destroy needs the same key.
            setWaylandSurface(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(*pSurface)),
                              pCreateInfo->surface);
        }
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateXlibSurfaceKHR(
        VkInstance                           instance,
        const VkXlibSurfaceCreateInfoKHR*    pCreateInfo,
        const VkAllocationCallbacks*         pAllocator,
        VkSurfaceKHR*                        pSurface)
    {
        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateXlibSurfaceKHR"; });
        auto nextFunc = (PFN_vkCreateXlibSurfaceKHR)
            instanceDispatchMap[GetKey(instance)].GetInstanceProcAddr(
                instanceMap[GetKey(instance)], "vkCreateXlibSurfaceKHR");
        if (!nextFunc)
            return VK_ERROR_EXTENSION_NOT_PRESENT;

        const VkResult result = nextFunc(instance, pCreateInfo, pAllocator, pSurface);
        if (result == VK_SUCCESS && pSurface && *pSurface != VK_NULL_HANDLE
            && primaryInstanceDispatchKey && primaryInstanceDispatchKey == GetKey(instance)
            && pCreateInfo && pCreateInfo->window)
        {
            setX11Window(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(*pSurface)),
                         (unsigned long)pCreateInfo->window);
        }
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL VKIntox_CreateXcbSurfaceKHR(
        VkInstance                          instance,
        const VkXcbSurfaceCreateInfoKHR*    pCreateInfo,
        const VkAllocationCallbacks*        pAllocator,
        VkSurfaceKHR*                       pSurface)
    {
        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkCreateXcbSurfaceKHR"; });
        auto nextFunc = (PFN_vkCreateXcbSurfaceKHR)
            instanceDispatchMap[GetKey(instance)].GetInstanceProcAddr(
                instanceMap[GetKey(instance)], "vkCreateXcbSurfaceKHR");
        if (!nextFunc)
            return VK_ERROR_EXTENSION_NOT_PRESENT;

        const VkResult result = nextFunc(instance, pCreateInfo, pAllocator, pSurface);
        if (result == VK_SUCCESS && pSurface && *pSurface != VK_NULL_HANDLE
            && primaryInstanceDispatchKey && primaryInstanceDispatchKey == GetKey(instance)
            && pCreateInfo && pCreateInfo->window)
        {
            setX11Window(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(*pSurface)),
                         (unsigned long)pCreateInfo->window);
        }
        return result;
    }

    VKAPI_ATTR void VKAPI_CALL VKIntox_DestroySurfaceKHR(VkInstance instance,
                                                          VkSurfaceKHR surface,
                                                          const VkAllocationCallbacks* pAllocator)
    {
        scoped_lock l(globalLock);

        VKINTOX_LOG_TRACE([&](std::string& s) { s = "vkDestroySurfaceKHR " + convertToString(surface); });
        const uint64_t surfaceKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surface));
        clearWaylandSurface(surfaceKey);
        clearX11Window(surfaceKey);

        auto it = instanceDispatchMap.find(GetKey(instance));
        if (it == instanceDispatchMap.end())
            return;

        if (it->second.DestroySurfaceKHR)
        {
            it->second.DestroySurfaceKHR(instance, surface, pAllocator);
            return;
        }

        auto nextFunc = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
            it->second.GetInstanceProcAddr(instanceMap[GetKey(instance)], "vkDestroySurfaceKHR"));
        if (nextFunc)
            nextFunc(instance, surface, pAllocator);
    }

    ///////////////////////////////////////////////////////////////////////////////////////////
    // Enumeration function

    VkResult VKAPI_CALL VKIntox_EnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties)
    {
        if (pPropertyCount)
            *pPropertyCount = 1;

        if (pProperties)
        {
            std::strcpy(pProperties->layerName, VKINTOX_LAYER_NAME);
            std::strcpy(pProperties->description, "a post processing layer");
            pProperties->implementationVersion = 1;
            pProperties->specVersion           = VK_MAKE_VERSION(1, 2, 0);
        }

        return VK_SUCCESS;
    }

    VkResult VKAPI_CALL VKIntox_EnumerateDeviceLayerProperties(VkPhysicalDevice   /* physicalDevice */,
                                                                uint32_t*          pPropertyCount,
                                                                VkLayerProperties* pProperties)
    {
        return VKIntox_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
    }

    VkResult VKAPI_CALL VKIntox_EnumerateInstanceExtensionProperties(const char*            pLayerName,
                                                                      uint32_t*              pPropertyCount,
                                                                      VkExtensionProperties* /* pProperties */)
    {
        if (pLayerName == NULL || std::strcmp(pLayerName, VKINTOX_LAYER_NAME))
        {
            return VK_ERROR_LAYER_NOT_PRESENT;
        }

        // don't expose any extensions
        if (pPropertyCount)
        {
            *pPropertyCount = 0;
        }
        return VK_SUCCESS;
    }

    VkResult VKAPI_CALL VKIntox_EnumerateDeviceExtensionProperties(VkPhysicalDevice       physicalDevice,
                                                                    const char*            pLayerName,
                                                                    uint32_t*              pPropertyCount,
                                                                    VkExtensionProperties* pProperties)
    {
        // pass through any queries that aren't to us
        if (pLayerName == NULL || std::strcmp(pLayerName, VKINTOX_LAYER_NAME))
        {
            if (physicalDevice == VK_NULL_HANDLE)
            {
                return VK_SUCCESS;
            }

            scoped_lock l(globalLock);
            auto it = instanceDispatchMap.find(GetKey(physicalDevice));
            if (it == instanceDispatchMap.end() || !it->second.EnumerateDeviceExtensionProperties)
                return VK_ERROR_INITIALIZATION_FAILED;
            return it->second.EnumerateDeviceExtensionProperties(
                physicalDevice, pLayerName, pPropertyCount, pProperties);
        }

        // don't expose any extensions
        if (pPropertyCount)
        {
            *pPropertyCount = 0;
        }
        return VK_SUCCESS;
    }
} // namespace VKIntox

extern "C"
{ // these are the entry points for the layer, so they need to be c-linkeable

    VK_SHADE_EXPORT PFN_vkVoidFunction VKAPI_CALL VKIntox_GetDeviceProcAddr(VkDevice device, const char* pName);
    VK_SHADE_EXPORT PFN_vkVoidFunction VKAPI_CALL VKIntox_GetInstanceProcAddr(VkInstance instance, const char* pName);

    static PFN_vkGetInstanceProcAddr getNextInstanceProcAddr()
    {
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(RTLD_NEXT, "vkGetInstanceProcAddr"));
    }

    static PFN_vkGetDeviceProcAddr getNextDeviceProcAddr()
    {
        return reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(RTLD_NEXT, "vkGetDeviceProcAddr"));
    }

#define GETPROCADDR(func) \
    if (!std::strcmp(pName, "vk" #func)) \
        return (PFN_vkVoidFunction) &VKIntox::VKIntox_##func;
    /*
    Return our funktions for the funktions we want to intercept
    the macro takes the name and returns our VKIntox_##func, if the name is equal
    */

    // vkGetDeviceProcAddr needs to behave like vkGetInstanceProcAddr thanks to some games
#define INTERCEPT_CALLS \
    /* instance chain functions we intercept */ \
    if (!std::strcmp(pName, "vkGetInstanceProcAddr")) \
        return (PFN_vkVoidFunction) &VKIntox_GetInstanceProcAddr; \
    GETPROCADDR(EnumerateInstanceLayerProperties); \
    GETPROCADDR(EnumerateInstanceExtensionProperties); \
    GETPROCADDR(CreateInstance); \
    GETPROCADDR(DestroyInstance); \
    GETPROCADDR(EnumeratePhysicalDevices); \
    GETPROCADDR(CreateWaylandSurfaceKHR); \
    GETPROCADDR(CreateXlibSurfaceKHR); \
    GETPROCADDR(CreateXcbSurfaceKHR); \
    GETPROCADDR(DestroySurfaceKHR); \
\
    /* device chain functions we intercept*/ \
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) \
        return (PFN_vkVoidFunction) &VKIntox_GetDeviceProcAddr; \
    GETPROCADDR(EnumerateDeviceLayerProperties); \
    GETPROCADDR(EnumerateDeviceExtensionProperties); \
    GETPROCADDR(CreateDevice); \
    GETPROCADDR(DestroyDevice); \
    GETPROCADDR(CreateSwapchainKHR); \
    GETPROCADDR(GetSwapchainImagesKHR); \
    GETPROCADDR(QueuePresentKHR); \
    GETPROCADDR(QueueSubmit); \
    GETPROCADDR(DestroySwapchainKHR); \
\
    GETPROCADDR(CreateImage); \
    GETPROCADDR(DestroyImage); \
    GETPROCADDR(BindImageMemory); \
    GETPROCADDR(CreateImageView); \
    GETPROCADDR(DestroyImageView); \
    GETPROCADDR(CreateRenderPass); \
    GETPROCADDR(CreateRenderPass2); \
    GETPROCADDR(CreateRenderPass2KHR); \
    GETPROCADDR(DestroyRenderPass); \
    GETPROCADDR(CreateFramebuffer); \
    GETPROCADDR(DestroyFramebuffer); \
    GETPROCADDR(BeginCommandBuffer); \
    GETPROCADDR(FreeCommandBuffers); \
    GETPROCADDR(CmdBeginRenderPass); \
    GETPROCADDR(CmdBeginRenderPass2); \
    GETPROCADDR(CmdBeginRenderPass2KHR); \
    GETPROCADDR(CmdBeginRendering); \
    GETPROCADDR(CmdBeginRenderingKHR); \
    GETPROCADDR(CmdEndRenderPass); \
    GETPROCADDR(CmdEndRenderPass2); \
    GETPROCADDR(CmdEndRenderPass2KHR); \
    GETPROCADDR(CmdEndRendering); \
    GETPROCADDR(CmdEndRenderingKHR); \
    GETPROCADDR(CmdBlitImage); \
    GETPROCADDR(CmdClearAttachments); \
    GETPROCADDR(CmdClearDepthStencilImage); \
    GETPROCADDR(CmdCopyImage); \
    GETPROCADDR(CmdExecuteCommands); \
    GETPROCADDR(CmdDraw); \
    GETPROCADDR(CmdDrawIndexed); \
    GETPROCADDR(CmdDrawIndirect); \
    GETPROCADDR(CmdDrawIndexedIndirect); \
    GETPROCADDR(CmdDrawIndirectCount); \
    GETPROCADDR(CmdDrawIndirectCountKHR); \
    GETPROCADDR(CmdDrawIndexedIndirectCount); \
    GETPROCADDR(CmdDrawIndexedIndirectCountKHR); \
    GETPROCADDR(CmdSetViewport); \
    GETPROCADDR(CmdSetScissor); \
    GETPROCADDR(CmdSetViewportWithCount); \
    GETPROCADDR(CmdSetViewportWithCountEXT); \
    GETPROCADDR(CmdSetScissorWithCount); \
    GETPROCADDR(CmdSetScissorWithCountEXT); \

    VK_SHADE_EXPORT PFN_vkVoidFunction VKAPI_CALL VKIntox_GetDeviceProcAddr(VkDevice device, const char* pName)
    {
        VKIntox::initConfigs();

        // never advertise a WithCount setter the device does not have: engines
        // probe these pointers to decide which path to take
        if (device != VK_NULL_HANDLE
            && (!std::strncmp(pName, "vkCmdSetViewportWithCount", 25)
                || !std::strncmp(pName, "vkCmdSetScissorWithCount", 24)))
        {
            VKIntox::scoped_lock l(VKIntox::globalLock);
            auto it = VKIntox::deviceMap.find(VKIntox::GetKey(device));
            if (it != VKIntox::deviceMap.end() && it->second && it->second->vkd.GetDeviceProcAddr
                && !it->second->vkd.GetDeviceProcAddr(device, pName))
                return nullptr;
        }

        INTERCEPT_CALLS

        if (device == VK_NULL_HANDLE)
        {
            PFN_vkGetDeviceProcAddr next = getNextDeviceProcAddr();
            return next ? next(device, pName) : nullptr;
        }

        {
            VKIntox::scoped_lock l(VKIntox::globalLock);
            auto it = VKIntox::deviceMap.find(VKIntox::GetKey(device));
            if (it != VKIntox::deviceMap.end() && it->second && it->second->vkd.GetDeviceProcAddr)
                return it->second->vkd.GetDeviceProcAddr(device, pName);
        }

        PFN_vkGetDeviceProcAddr next = getNextDeviceProcAddr();
        return next ? next(device, pName) : nullptr;
    }

    VK_SHADE_EXPORT PFN_vkVoidFunction VKAPI_CALL VKIntox_GetInstanceProcAddr(VkInstance instance, const char* pName)
    {
        VKIntox::initConfigs();

        INTERCEPT_CALLS

        if (instance == VK_NULL_HANDLE)
        {
            PFN_vkGetInstanceProcAddr next = getNextInstanceProcAddr();
            return next ? next(instance, pName) : nullptr;
        }

        {
            VKIntox::scoped_lock l(VKIntox::globalLock);
            auto it = VKIntox::instanceDispatchMap.find(VKIntox::GetKey(instance));
            if (it != VKIntox::instanceDispatchMap.end() && it->second.GetInstanceProcAddr)
                return it->second.GetInstanceProcAddr(instance, pName);
        }

        PFN_vkGetInstanceProcAddr next = getNextInstanceProcAddr();
        return next ? next(instance, pName) : nullptr;
    }

} // extern "C"
