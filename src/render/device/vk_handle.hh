#ifndef VK_HANDLE_HPP_INCLUDED
#define VK_HANDLE_HPP_INCLUDED

#include "render/device/vulkan_include.hh"

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace VKIntox
{
    // Destruction order for owned handles, earliest first.
    //
    // The number IS the order: a handle is released before any handle with a
    // higher number. That reads backwards from a "priority" enum, so it is worth
    // being blunt about it, because getting it inverted releases device memory
    // first and turns every resource above it into a use-after-free.
    //
    // Vulkan lets you destroy a render pass while framebuffers that reference it
    // are still alive; the spec only forbids destroying an object that something
    // *in use* still depends on. Drivers vary in how forgiving they are about it,
    // and the ReshadeEffect teardown comment in effect_reshade.cc records that
    // some NVIDIA versions crash when a shader module is destroyed while the
    // driver still has tracking records for it. Ordering therefore cannot be
    // incidental: it has to be stated, and enforced in one place, rather than
    // being whatever order a particular destructor happened to use.
    enum class DestroyPhase : uint8_t
    {
        // swapped-in and attached. nothing depends on these, so they go first
        // while the device is otherwise idle.
        Swapchain = 0,

        // command pools and their buffers, plus fences and semaphases. these
        // must go before anything a recorded command buffer refers to.
        Sync = 1,

        // the compute/graphics pipeline. a pipeline holds internal references to
        // its layout, descriptor sets and shader stages, so it goes before all
        // three. its own VkPipelineLayout is NOT here -- see Layout.
        Pipeline = 2,

        // render passes and the framebuffers built from them. framebuffers
        // reference the render pass, so framebuffers are registered one phase
        // earlier and land here first.
        RenderPass = 3,

        // descriptor pools implicitly free the sets allocated from them, so a
        // pool has to outlive any code still holding one of its sets. the sets
        // themselves need no destroy call, which is why there is no phase here.
        Descriptor = 4,

        // descriptor set layouts and the pipeline layout. a pipeline layout
        // references the descriptor set layouts it names, so it shares this
        // phase rather than Pipeline: two handles where one depends on the other
        // must not share a phase, because within a phase the order is
        // reverse-registration and that would put the layout first.
        Layout = 5,

        // images, buffers, image views, samplers and shader modules. views
        // reference the images they were made from, and stages reference the
        // module, so the queue releases within a phase in reverse registration
        // order, which puts the dependent object first.
        Resource = 6,

        // device memory last: it backs everything above, and freeing it early is
        // the classic use-after-free in a Vulkan layer.
        Memory = 7,
    };

    // One deferred destruction. The function closes over whatever it needs, so
    // the queue stays ignorant of handle types entirely -- adding a new kind of
    // resource to defer costs nothing here.
    struct LogicalDevice;

    struct DeferredRelease
    {
        DestroyPhase           phase;
        uint64_t               sequence;  // registration order, so ties are FIFO
        std::function<void()> release;
        // Releases are stamped with the device that owns the handles. A webview
        // or second instance can tear down while the game is still presenting;
        // flushing every device's releases from that teardown is a use-after-free.
        LogicalDevice*         owner = nullptr;
    };

    // Resources are handed to the queue on scope exit and actually destroyed at a
    // point the caller has established is safe. The reason this exists rather
    // than a scope-bound deleter: Vulkan forbids destroying anything the GPU is
    // still using, and the moment a handle goes out of scope is almost never
    // that moment. Frames are in flight, command buffers are recorded, and the
    // driver holds internal references. The safe points are queue idle and
    // swapchain recreation, and the queue is what turns "scoped handle" into
    // "destroyed when it is actually legal to".
    class DeferredDestroyQueue
    {
    public:
        static DeferredDestroyQueue& instance();

        // Registers a destruction, to run at or before the next flush. owner is
        // the device whose handles are being released; null is a process-wide
        // release that only a global flush should run.
        void push(DestroyPhase phase, std::function<void()> release, LogicalDevice* owner = nullptr);

        // A push handle bound to one device. Device-owned releases must carry
        // their owner: flush(device) only runs releases stamped with it, so an
        // unstamped one is never run until process exit. Effects pushed without
        // an owner leaked every retired generation's VRAM on each effect
        // settings change until allocations failed and the game crashed.
        class OwnerScope
        {
        public:
            OwnerScope(DeferredDestroyQueue& queue, LogicalDevice* owner) : queue(queue), owner(owner) {}
            void push(DestroyPhase phase, std::function<void()> release)
            {
                queue.push(phase, std::move(release), owner);
            }
            size_t pending() const { return queue.pending(owner); }

        private:
            DeferredDestroyQueue& queue;
            LogicalDevice* owner;
        };
        OwnerScope forOwner(LogicalDevice* owner) { return OwnerScope(*this, owner); }

        // Runs every pending release when owner is null. With an owner, runs
        // only that device's releases, highest phase first, and within a phase
        // in reverse registration order so a dependent object goes before the
        // thing it depends on. Safe to call when nothing is pending.
        void flush(LogicalDevice* owner = nullptr);

        // Number of releases still waiting. Tests assert this reaches zero after a
        // teardown, which is the only way to catch a double-free or a leak of
        // driver objects that the layer silently forgot about.
        size_t pending(LogicalDevice* owner = nullptr) const
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            if (owner == nullptr)
                return pendingReleases.size();
            size_t count = 0;
            for (const DeferredRelease& release : pendingReleases)
                if (release.owner == owner)
                    ++count;
            return count;
        }

        // Drops pending releases without running them. Only for the case where
        // the device is already gone, so calling Vulkan would be undefined; a
        // leak at that point is preferable to a crash during teardown.
        void discard(LogicalDevice* owner = nullptr);

    private:
        DeferredDestroyQueue() = default;

        // push runs on the present thread while flush also runs from the submit
        // thread and swapchain teardown, so the container needs its own lock
        mutable std::mutex           pendingMutex;
        std::vector<DeferredRelease> pendingReleases;
        uint64_t                     nextSequence = 0;
    };

    struct LogicalDevice;

    // bounded queue-idle budget: long enough for a real hitch, short enough
    // that a stuck queue cannot look like a freeze
    inline constexpr uint32_t kQueueIdleTimeoutMs = 4000;

    // vkQueueWaitIdle cannot time out, and a single submission that never
    // completes would park the caller forever; false means the wait ran out.
    bool waitQueueIdleBounded(LogicalDevice* logicalDevice, const char* reason,
                              uint32_t timeoutMs = kQueueIdleTimeoutMs);

    // Calls QueueSubmit under the device's submit mutex. Every layer-side and
    // intercepted application submission goes through here, so the bounded
    // queue-idle probe cannot race the app on the same VkQueue.
    VkResult submitToQueue(LogicalDevice* logicalDevice, VkQueue queue, uint32_t submitCount,
                           const VkSubmitInfo* pSubmits, VkFence fence);

    // Presents share the submit mutex: Vulkan's external-synchronization rule
    // covers every host access to a VkQueue, including framegen's internal
    // presents racing the app's render submits.
    VkResult presentToQueue(LogicalDevice* logicalDevice, VkQueue queue,
                            const VkPresentInfoKHR* pPresentInfo);

    // records one submitted batch in the device's small submit journal; the
    // image index is a label for the dump, not a real image when unknown
    void recordSubmittedBatch(LogicalDevice* logicalDevice, const char* kind, uint32_t imageIndex,
                              VkSemaphore waitSemaphore, VkSemaphore signalSemaphore, VkFence fence);

    // Linux thread id of the calling thread, for correlating logs and /proc.
    uint32_t currentThreadId();

    // Dumps the last submitted batches (app, effect, overlay) with their wait
    // and signal semaphores, so a queue that stops completing can be traced to
    // the handoff that never arrives.
    void dumpSubmitJournal(LogicalDevice* logicalDevice, const char* reason);

    // Debug-level queue watchdog: dumps the journal when presents stop for a
    // few seconds while the process was recently active. Started per device at
    // debug log level or with VKINTOX_QUEUE_WATCHDOG=1.
    void startQueueWatchdog(LogicalDevice* logicalDevice);
    void stopQueueWatchdog(LogicalDevice* logicalDevice);

} // namespace VKIntox

#endif // VK_HANDLE_HPP_INCLUDED
