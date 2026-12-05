#pragma once

// FG frame insertion in the layer's present path. Mirrors the frame generation engine's own
// swapchain wrapper: the composited frame is copied into the engine's source
// image, the engine generates the intermediate frames, and each one is blitted
// into an extra swapchain image and presented ahead of the real frame, which
// stays in the application's image. Pacing comes from FIFO (forced while FG is
// on); a CPU sleep only stands in when the swapchain could not be made FIFO.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <array>
#include <thread>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

#include <vulkan/vulkan.h>

#include "framegen/engine.hh"

namespace VKIntox
{
    struct LogicalDevice;
    struct LogicalSwapchain;

    namespace FrameGen
    {
        // Settings snapshot the present path reads without touching config locks
        struct FgProfile
        {
            bool enabled = false;
            uint32_t multiplier = 2;
            float flowScale = 1.0f;
            bool performanceMode = false;
            bool halfPrecision = false;
            // force FIFO while generating: under MAILBOX/IMMEDIATE the real
            // frame replaces the generated one before it is ever scanned out
            bool forceVsync = true;
            // Optional Lossless Scaling DLL used when no external MAKO model
            // package is available.
            std::string dllPath;
        };

        // Highest multiplier the live swapchain's image pool can deliver, or 0
        // before frame generation has presented. The pool is fixed for the
        // game session, so x3/x4 need FG switched on before the game starts.
        uint32_t sessionMultiplierCap();

        // True for present modes that show every queued image in order, which
        // is what lets the presentation engine pace the inserted frames.
        bool presentModeQueuesEveryFrame(VkPresentModeKHR mode);

        // Patches a VK_EXT_swapchain_maintenance1 per-present mode switch in
        // the chain back to FIFO, so the app cannot leave vsync mid-session.
        void forceFifoInPresentChain(const VkPresentInfoKHR* presentInfo);

        // Swapchain creation: widen usage and grow the image pool so the
        // inserted frames have somewhere to land. Returns true when the info
        // was modified (FG enabled and usable).
        bool modifySwapchainCreateInfo(LogicalDevice* logicalDevice,
                                       VkSwapchainCreateInfoKHR& info,
                                       const FgProfile& profile);

        // Per-swapchain frame generation state. Created lazily on the first
        // present with FG enabled; destroyed with the swapchain.
        class FgSwapchain
        {
        public:
            static bool active(LogicalDevice* logicalDevice, const FgProfile& profile);

            FgSwapchain(LogicalDevice* logicalDevice, LogicalSwapchain* swapchain, const FgProfile& profile);
            ~FgSwapchain();
            FgSwapchain(const FgSwapchain&) = delete;
            FgSwapchain& operator=(const FgSwapchain&) = delete;
            // Runs the full insert sequence for one present: copies the
            // composited image into a source image, hands the pair to the
            // host, presents the generated frames, then the real one.
            // waitSemaphore is the layer's overlay-finished signal for this
            // image. Returns the result of the last real QueuePresentKHR.
            VkResult present(LogicalDevice* logicalDevice,
                             LogicalSwapchain* swapchain,
                             uint32_t index,
                             VkQueue queue,
                             VkSemaphore waitSemaphore,
                             VkImage sourceImage,
                             VkImageLayout sourceLayout,
                             bool sourceReady,
                             bool replayOverlay,
                             const VkPresentInfoKHR* originalPresentInfo);

            // The recorded command buffer that copies the app's composited
            // image into its private pre-overlay image. It must be submitted
            // after the effect pass and before the overlay draw.
            VkCommandBuffer copySourceCommand(uint32_t index) const
            {
                return m_ready.load() && index < m_frameCopyCmdbufs.size()
                    ? m_frameCopyCmdbufs[index] : VK_NULL_HANDLE;
            }

            uint32_t multiplier() const { return m_multiplier; }

            VkImage frameSourceImage(uint32_t index) const
            {
                return index < m_frameSourceImages.size() ? m_frameSourceImages[index] : VK_NULL_HANDLE;
            }

            // Issues every queued paced present now. Called before this
            // engine is retired, so its frames never interleave with presents
            // from the next one.
            void drainPresents() noexcept { flushPaced(250); }

            bool warmupFailed() const { return m_warmupFailed.load(); }
            bool hostLost() const;

            // False when a generated frame is still queued or inside
            // vkQueuePresentKHR (a tabbed-out compositor can park it there).
            // Runtime teardown retains the swapchain instead of destroying it.
            bool waitPresenterIdle(uint32_t timeoutMs);

        private:
            struct LossReleaseState
            {
                std::atomic<bool> lost{false};
                VkDevice device = VK_NULL_HANDLE;
                VkSemaphore semaphore = VK_NULL_HANDLE;
                PFN_vkSignalSemaphoreKHR signal = nullptr;
            };

            struct InnerSyncPass
            {
                VkCommandBuffer copyCmdbuf = VK_NULL_HANDLE;
                VkCommandBuffer releaseCmdbuf = VK_NULL_HANDLE;
                VkSemaphore acquireSemaphore = VK_NULL_HANDLE;
                VkSemaphore copySemaphore = VK_NULL_HANDLE;
                VkSemaphore releaseSemaphore = VK_NULL_HANDLE;
            };
            struct SyncPass
            {
                VkCommandBuffer uploadCmdbuf = VK_NULL_HANDLE;
                // Signaled by the same upload that advances the timeline.
                VkSemaphore presentSemaphore = VK_NULL_HANDLE;
                std::vector<InnerSyncPass> innerSyncPasses;
            };

            void destroy() noexcept;

            // Paced presentation. The game's present only records and
            // submits; generated frames and the real one are handed to this
            // thread with target times spread over one real-frame interval,
            // and it presents them on the layer's own queue. Presenting them
            // back to back let the compositor keep only the last (real) one,
            // so the counter rose while the screen looked exactly the same.
            struct PacedPresent
            {
                VkSwapchainKHR swapchain = VK_NULL_HANDLE;
                uint32_t imageIndex = 0;
                VkSemaphore wait = VK_NULL_HANDLE;
                // slot position, measured from when the batch's first frame
                // is ready on the GPU (not from when the game submitted it)
                std::chrono::steady_clock::duration offset{};
                std::chrono::steady_clock::duration step{};
                // m_syncSemaphore value that means the frame is rendered
                uint64_t readyValue = 0;
                uint64_t batch = 0;
                // the app's present chain, carried by the real frame only
                bool hasPresentId = false;
                uint64_t presentId = 0;
                bool hasPresentId2 = false;
                uint64_t presentId2 = 0;
                VkFence presentFence = VK_NULL_HANDLE;
                bool hasPresentMode = false;
                VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
            };
            void presenterLoop();
            void stopPresenter() noexcept;
            // waits (bounded) until every queued paced present has been issued,
            // so a present from the game thread can never overtake them. False
            // when the compositor has parked the presenter; never wait forever.
            bool flushPaced(uint32_t timeoutMs = 250) noexcept;
            bool waitReady(uint64_t value) const;
            // FG GPU work goes to the device's FG work queue (the game's queue
            // when there is none), so waits on the generator never hold the game
            VkResult submitWork(uint32_t count, const VkSubmitInfo* submits, VkFence fence);
            std::thread m_presenter;
            std::mutex m_pacedMutex;
            std::condition_variable m_pacedCv;
            std::condition_variable m_pacedDoneCv;
            std::deque<PacedPresent> m_paced;
            bool m_presenterStop = false;
            bool m_presenterBusy = false;
            // generation is bypassed while the game window is unfocused
            bool m_paused = false;
            bool m_flushPaced = false;
            uint64_t m_pacedBatch = 0;
            std::atomic<int> m_pacedError{VK_SUCCESS};
            VkQueue m_presenterQueue = VK_NULL_HANDLE;
            bool m_loggedPresentMode = false;
            bool createEngineObjects(LogicalDevice* logicalDevice, LogicalSwapchain* swapchain, const FgProfile& profile);
            bool startWarmup(LogicalDevice* logicalDevice);

            LogicalDevice* m_logicalDevice = nullptr;
            uint32_t m_multiplier = 2;
            std::vector<VkImage> m_frameSourceImages;
            std::vector<VkDeviceMemory> m_frameSourceMemories;
            std::vector<VkCommandBuffer> m_frameCopyCmdbufs;
            VkExtent2D m_extent = {0, 0};
            // FIFO: the presentation engine shows one queued image per
            // refresh, so it paces the generated frames by itself
            bool m_fifo = false;
            // exchange image the next real frame is copied into; the host
            // swaps the pair on every trigger
            uint32_t m_sourceIndex = 0;
            // the first real frame fills both sources so the host's first
            // generated batch is not interpolated against the blank one
            bool m_firstSourceUpload = true;
            std::atomic<bool> m_ready{false};
            std::atomic<bool> m_warmupStarted{false};
            std::atomic<bool> m_warmupFailed{false};
            std::atomic<bool> m_stopWarmup{false};
            uint32_t m_passThroughPresents = 0;
            std::thread m_warmupThread;
            uint64_t m_syncValue = 0;
            // frames to pass through after an acquire failed, so the display
            // can hand images back before the next attempt
            uint32_t m_probeCooldown = 0;
            uint32_t m_shortBatches = 0;
            std::chrono::steady_clock::time_point m_lastShortLog{};
            // last real present and the gap before it; the gap spaces the
            // commits when the swapchain could not be made FIFO
            std::chrono::steady_clock::time_point m_lastPresentTime{};
            uint64_t m_passIntervalUs = 0;
            // real presents passed through after creation before generating
            uint32_t m_warmupFrames = 20;

            // Fill-to-target pacing. The game's own frame cost is the time it
            // spends outside our present call, so waiting on vsync for the
            // generated frames never reads as the game being slower and the
            // insert rate cannot spiral. Inserts per real frame are the
            // fractional (target / game fps - 1), carried as a credit, so
            // 165 fps on a 200 Hz display gets ~35 generated frames a second
            // instead of halving the game to 100.
            std::chrono::steady_clock::time_point m_lastPresentReturn{};
            double m_gameFrameUs = 0.0;
            // display refresh learned from the output rate while the
            // presentation engine is pushing back (acquire or present blocks)
            double m_refreshFps = 0.0;
            std::chrono::steady_clock::time_point m_rateWindowStart{};
            uint32_t m_rateWindowOutputs = 0;
            uint32_t m_rateWindowBlocked = 0;
            uint32_t m_rateWindowFrames = 0;
            std::chrono::steady_clock::time_point m_lastBatchStart{};
            std::chrono::steady_clock::time_point m_nextRefreshProbe{};

            // caller-owned exchange images, exported to the host
            VkImage m_sourceImages[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
            VkDeviceMemory m_sourceMemories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
            std::vector<VkImage> m_destinationImages;
            std::vector<VkDeviceMemory> m_destinationMemories;
            VkSemaphore m_syncSemaphore = VK_NULL_HANDLE;
            VkCommandPool m_commandPool = VK_NULL_HANDLE;
            std::vector<SyncPass> m_syncPasses;

            std::shared_ptr<LossReleaseState> m_lossState;
            std::shared_ptr<EngineInstance> m_engineInstance;
            std::unique_ptr<EngineContext> m_engineContext;
        };
    } // namespace FrameGen
} // namespace VKIntox
