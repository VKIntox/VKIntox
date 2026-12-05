#ifndef LOGICAL_DEVICE_HPP_INCLUDED
#define LOGICAL_DEVICE_HPP_INCLUDED
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <memory>
#include <unordered_map>

#include "render/device/vulkan_include.hh"
#include "render/device/vkdispatch.hh"
#include "depth/depth_state.hh"
#include "depth/depth_copy_state.hh"
#include <chrono>
#include <mutex>
#include <utility>

namespace VKIntox
{
    struct LogicalSwapchain;  // Forward declaration

    // Global lock guarding all layer state (defined in vkintox.cpp). Shared with
    // the overlay so it can read LogicalDevice state for the Advanced tab.
    extern std::mutex globalLock;

    struct DepthSnapshotTarget
    {
        VkSwapchainKHR  swapchain = VK_NULL_HANDLE;
        LogicalSwapchain* logicalSwapchain = nullptr;
        uint32_t        imageIndex = 0;
    };

    // Persistent depth storage image — survives app depth image destruction.
    // Used by the v3 deferred copy mechanism.
    struct PersistentDepthStorage
    {
        VkImage        image = VK_NULL_HANDLE;
        VkImageView    view = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkExtent3D     extent = {0, 0, 1};
        VkFormat       format = VK_FORMAT_UNDEFINED;
        bool           valid = false;  // True when depth has been blitted this frame
    };

    // Host-visible readback target for the Diagnostics depth dump.
    struct DepthDumpStaging
    {
        VkBuffer       buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize   size = 0;
        VkFormat       format = VK_FORMAT_UNDEFINED;
        VkExtent3D     extent = {0, 0, 1};
        uint32_t       bytesPerTexel = 0;
    };

    struct DepthImageMetadata
    {
        VkImageUsageFlags     usage = 0;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        VkImageTiling         tiling = VK_IMAGE_TILING_OPTIMAL;
    };

    struct OverlayPersistentState;  // Forward declaration
    class ImGuiOverlay;  // Forward declaration

    struct LogicalDevice
    {
        struct DepthScopeTrackingState
        {
            bool     inRenderScope = false;
            DepthState depthState;
            DepthSnapshotTarget snapshotTarget;
            uint32_t  drawCount = 0;
            VkImageLayout depthFinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkRect2D renderArea = {};
        };

        struct CommandBufferDrawState
        {
            bool viewportValid = false;
            VkViewport viewport = {};
            bool scissorValid = false;
            VkRect2D scissor = {};
        };

        struct DepthCandidateTrackingState
        {
            bool     valid = false;
            DepthState depthState;
            bool     hasPresentableSnapshotTarget = false;
            bool     extentMatchesPresentableTarget = false;
            uint32_t  drawCount = 0;
        };

        DeviceDispatch           vkd;
        InstanceDispatch         vki;
        VkDevice                 device;
        VkPhysicalDevice         physicalDevice;
        VkInstance               instance;
        VkQueue                  queue;
        // All host submits to this device's queues are serialized through
        // submitToQueue(): Vulkan requires external synchronization, and the
        // bounded queue-idle helper injects an empty submit that must not race
        // the app's own vkQueueSubmit.
        std::mutex               queueSubmitMutex;
        // owned by the FG presenter thread; null when the family had no spare queue
        VkQueue                  fgPresentQueue = VK_NULL_HANDLE;
        // FG GPU work (upload, generated-frame copies). Kept off the game's
        // queue: those submits wait on the generator, and on the game's queue
        // they held the game's next frame until every generated frame was
        // done. Null when the family had no second spare queue.
        VkQueue                  fgWorkQueue = VK_NULL_HANDLE;
        std::mutex               fgWorkQueueMutex;
        uint32_t                 queueFamilyIndex;
        VkCommandPool            commandPool;
        // Shared driver pipeline cache. Rebuilt effects reuse compiled pipelines
        // instead of making the driver recompile them on every chain reload.
        VkPipelineCache          pipelineCache = VK_NULL_HANDLE;
        bool                     supportsMutableFormat;
        bool                     isNvidiaGpu;
        // Real identity of the device the game is actually running on. The
        // sysfs DRM scan can't tell hybrid GPUs apart, so the UI reports these
        // instead of guessing a vendor from card enumeration order.
        std::string              gpuName;
        std::string              gpuDriverInfo;
        std::string              gpuPciSlot;  // "0000:01:00.0", empty if none
        uint32_t                 gpuApiVersion = 0;
        uint32_t                 gpuVendorId = 0;
        bool                     gpuCrashDiagnosticsEnabled = false;
        bool                     supportsNvDiagnosticCheckpoints = false;
        bool                     supportsNvDiagnosticsConfig = false;
        bool                     supportsDeviceFaultExt = false;
        // Queried once at device init via VK_KHR_depth_resolve_mode / core 1.2.
        // OR of VK_RESOLVE_MODE_SAMPLE_ZERO_BIT / AVERAGE_BIT / MIN/MAX. Effects
        // the MSAA depth resolve path and the Advanced UI mode selector.
        VkResolveModeFlags       supportedDepthResolveModes = 0;
        // Optional manual override of the depth buffer promotion. When set to
        // a known tracked image view, the layer pins to it instead of using the
        // best-candidate heuristic. Set from the Advanced UI (empty = auto).
        VkImageView              pinnedDepthImageView = VK_NULL_HANDLE;
        std::vector<VkImage>     depthImages;
        std::vector<VkFormat>    depthFormats;
        std::vector<VkImageView> depthImageViews;
        std::unordered_map<VkImage, VkExtent3D> depthImageExtents;
        std::unordered_map<VkImage, DepthImageMetadata> depthImageMetadata;
        std::unordered_map<VkImageView, DepthState> depthViewStates;
        std::unordered_map<VkImageView, DepthSnapshotTarget> snapshotTargetViewStates;
        // render pass -> depth attachment final layout. Per device: an embedded
        // webview has its own render passes and can reuse the same handle value
        // in a different device.
        std::unordered_map<VkRenderPass, VkImageLayout> renderPassDepthFinalLayouts;
        std::unordered_map<VkFramebuffer, DepthState> framebufferDepthStates;
        std::unordered_map<VkFramebuffer, DepthSnapshotTarget> framebufferSnapshotTargets;
        // Fake swapchain images are handed to the application as if they were
        // the real swapchain. Keep them alive until the last app image view is
        // gone, even if the swapchain itself was destroyed first.
        std::unordered_map<VkImage, VkDeviceMemory> fakeImageMemory;
        std::unordered_map<VkImage, uint32_t> fakeImageViewCounts;
        std::unordered_map<VkImageView, VkImage> fakeImageViewImage;
        std::vector<std::pair<VkImage, VkDeviceMemory>> pendingFakeImageDestroy;
        std::unordered_map<VkCommandBuffer, DepthScopeTrackingState> commandBufferDepthStates;
        std::unordered_map<VkCommandBuffer, CommandBufferDrawState> commandBufferDrawStates;
        std::unordered_map<VkCommandBuffer, DepthScopeTrackingState> pendingTransferLinkedDepthScopes;
        std::unordered_map<VkCommandBuffer, uint32_t> commandBufferRecordedDrawCounts;
        DepthCandidateTrackingState  bestDepthCandidate;
        DepthState               activeDepthState;

        // When a depth candidate is promoted during CmdEndRenderPass, we MUST NOT
        // free/reallocate effect command buffers immediately — the GPU may still
        // be executing the old ones submitted by the previous QueuePresentKHR.
        // Instead, set this flag and handle the reallocation in QueuePresentKHR
        // where we can safely QueueWaitIdle first.
        bool depthReallocPending = false;
        // when the pending rebuild was first armed, so a burst coalesces into one
        std::chrono::steady_clock::time_point depthReallocFirstArmed{};

        // set on every swapchain create and on destroying the active depth
        // image/view; while set, getDepthState reports nothing and no copies
        // are published until a scope from the new generation promotes
        bool depthTransitionHold = false;

        // Persistent depth storage — layer-internal depth image that outlives
        // app depth image destruction. NOT stored in the parallel
        // depthImages/depthFormats/depthImageViews vectors.
        PersistentDepthStorage depthCaptureStorage;
        bool persistentStorageTracked = false;

        // Diagnostics depth dump readback target; only non-null between the
        // frame the user asked for and the file being written.
        DepthDumpStaging depthDumpStaging;

        // v3 deferred copy: depth that needs blitting at QueueSubmit time.
        // Owns its own mutex; see DepthCopyState for the lock-order contract.
        DepthCopyState depthCopy;

        // ring of the last submitted batches (layer and app) so a queue that
        // stops completing can be traced to the submission that wedged it
        struct SubmitJournalEntry
        {
            uint64_t    seq             = 0;
            const char* kind            = nullptr;
            uint32_t    imageIndex      = 0;
            uint32_t    tid             = 0;
            VkSemaphore waitSemaphore   = VK_NULL_HANDLE;
            VkSemaphore signalSemaphore = VK_NULL_HANDLE;
            VkFence     fence           = VK_NULL_HANDLE;
        };
        static constexpr uint32_t kSubmitJournalSize = 32;
        SubmitJournalEntry    submitJournal[kSubmitJournalSize];
        std::atomic<uint64_t> submitJournalSeq{0};

        // Optional queue watchdog (debug log level or VKINTOX_QUEUE_WATCHDOG=1):
        // dumps the submit journal when submits/presents stop for a few seconds.
        // This is how a tab-out freeze reports the semaphore chain it is stuck on.
        std::thread           queueWatchdog;
        std::atomic<bool>     queueWatchdogStop{false};
        std::atomic<uint64_t> lastQueueActivityMs{0};
        std::atomic<uint64_t> lastQueuePresentMs{0};
        std::atomic<uint32_t> lastQueueSubmitTid{0};
        std::atomic<uint32_t> lastQueuePresentTid{0};

        ~LogicalDevice();

        // A chain reload requested by the UI, deferred until every swapchain's
        // in-flight effect submissions have completed. Replaces the global
        // QueueWaitIdle that used to stall the present thread on every toggle.
        bool pendingChainReload = false;
        std::vector<std::string> pendingChainEffects;
        bool uniformSwapArmed = false;
        bool uniformSwapToLive = false;
        std::vector<std::string> uniformSwapEffects;

        // Persistent overlay state that survives swapchain recreation
        std::unique_ptr<OverlayPersistentState> overlayPersistentState;

        // ImGui overlay - lives at device level to survive swapchain recreation
        std::unique_ptr<ImGuiOverlay> imguiOverlay;

        // Set by panicLayer() when the layer hits a fatal error. While true,
        // interceptors take the pass-through fast path: the swapchain keeps
        // presenting, the toast stays visible, but no effect work is done.
        // Cleared only by DestroyDevice — the user must restart the game to
        // re-enable effects after a panic.
        std::atomic<bool> softDisabled{false};
        bool primaryInstance = true;
        // Secondary instances (webviews, helper renderers) must not have their
        // depth images, render passes or command buffers touched at all. The
        // swapchain passthrough alone is not enough: depth instrumentation runs
        // during recording and was still mutating webview state.
        bool effectsEnabled = true;
    };
} // namespace VKIntox

#endif // LOGICAL_DEVICE_HPP_INCLUDED