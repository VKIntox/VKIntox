#include "render/device/vk_handle.hh"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "util/logger.hh"
#include "render/device/logical_device.hh"
#include "util/util.hh"

namespace VKIntox
{
    uint32_t currentThreadId()
    {
        return static_cast<uint32_t>(syscall(SYS_gettid));
    }

    static uint64_t queueActivityMs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    DeferredDestroyQueue& DeferredDestroyQueue::instance()
    {
        // Intentionally leaked. deviceMap is a namespace-scope static whose
        // destructor runs after a function-local queue would have been destroyed;
        // ImGuiOverlay::~ImGuiOverlay still pushes releases from there, which
        // corrupts the heap. The queue must outlive every static destructor.
        static DeferredDestroyQueue* queue = new DeferredDestroyQueue();
        return *queue;
    }

    void DeferredDestroyQueue::push(DestroyPhase phase, std::function<void()> release, LogicalDevice* owner)
    {
        if (!release)
            return;
        std::lock_guard<std::mutex> lock(pendingMutex);
        pendingReleases.push_back({phase, nextSequence++, std::move(release), owner});
    }

    void DeferredDestroyQueue::flush(LogicalDevice* owner)
    {
        std::vector<DeferredRelease> batch;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            if (pendingReleases.empty())
                return;

            // Keep releases belonging to other devices in the queue. A webview
            // device teardown must not free the game's still-pending resources.
            std::vector<DeferredRelease> keep;
            keep.reserve(pendingReleases.size());
            for (auto& release : pendingReleases)
            {
                if (owner == nullptr || release.owner == owner)
                    batch.push_back(std::move(release));
                else
                    keep.push_back(std::move(release));
            }
            pendingReleases.swap(keep);

            if (batch.empty())
                return;

            // Ascending phase, because the phase number is the release order: a
            // framebuffer goes before the render pass it was built from, and device
            // memory goes last of all.
            //
            // Within a phase, reverse registration. A view registered after the image
            // it was made from must therefore be released first, and reverse order
            // gives that without every call site having to know it. stable_sort keeps
            // that exact reverse rather than letting the comparator shuffle equal
            // phases, which is why the tie-break is on sequence alone.
            std::stable_sort(
                batch.begin(),
                batch.end(),
                [](const DeferredRelease& a, const DeferredRelease& b) {
                    if (a.phase != b.phase)
                        return static_cast<int>(a.phase) < static_cast<int>(b.phase);
                    return a.sequence > b.sequence;
                });
        }

        // logged because "the queue drained" is the difference between deferring
        // and leaking. a run that grows pending without ever dropping it back to
        // zero is silently losing driver objects, and that is invisible from the
        // outside without this line.
        Logger::debug(std::string("[vk-handle] flushing ") + std::to_string(batch.size())
                      + (owner ? " deferred release(s) for one device" : " deferred release(s)"));

        for (auto& release : batch)
        {
            // traced per release rather than just counted: when a driver faults
            // inside one of these, the last line in the log is the only thing that
            // says which destroy call did it.
            Logger::debug("[vk-handle] release phase=" + std::to_string(static_cast<int>(release.phase)));
            if (release.release)
                release.release();
        }
    }

    void DeferredDestroyQueue::discard(LogicalDevice* owner)
    {
        std::lock_guard<std::mutex> lock(pendingMutex);
        if (owner == nullptr)
        {
            pendingReleases.clear();
            return;
        }

        pendingReleases.erase(
            std::remove_if(pendingReleases.begin(), pendingReleases.end(),
                           [owner](const DeferredRelease& release) { return release.owner == owner; }),
            pendingReleases.end());
    }

    void recordSubmittedBatch(LogicalDevice* logicalDevice, const char* kind, uint32_t imageIndex,
                              VkSemaphore waitSemaphore, VkSemaphore signalSemaphore, VkFence fence)
    {
        if (!logicalDevice)
            return;

        std::lock_guard<std::mutex> lock(logicalDevice->queueSubmitMutex);
        const uint64_t seq = logicalDevice->submitJournalSeq.fetch_add(1, std::memory_order_relaxed);
        auto& entry = logicalDevice->submitJournal[seq % LogicalDevice::kSubmitJournalSize];
        entry.seq             = seq;
        entry.kind            = kind;
        entry.imageIndex      = imageIndex;
        entry.tid             = currentThreadId();
        entry.waitSemaphore   = waitSemaphore;
        entry.signalSemaphore = signalSemaphore;
        entry.fence           = fence;
    }

    VkResult submitToQueue(LogicalDevice* logicalDevice, VkQueue queue, uint32_t submitCount,
                           const VkSubmitInfo* pSubmits, VkFence fence)
    {
        if (!logicalDevice)
            return VK_ERROR_DEVICE_LOST;

        logicalDevice->lastQueueActivityMs.store(queueActivityMs(), std::memory_order_relaxed);
        logicalDevice->lastQueueSubmitTid.store(currentThreadId(), std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(logicalDevice->queueSubmitMutex);
        return logicalDevice->vkd.QueueSubmit(queue, submitCount, pSubmits, fence);
    }

    VkResult presentToQueue(LogicalDevice* logicalDevice, VkQueue queue,
                            const VkPresentInfoKHR* pPresentInfo)
    {
        if (!logicalDevice)
            return VK_ERROR_DEVICE_LOST;

        logicalDevice->lastQueueActivityMs.store(queueActivityMs(), std::memory_order_relaxed);
        logicalDevice->lastQueuePresentMs.store(queueActivityMs(), std::memory_order_relaxed);
        logicalDevice->lastQueuePresentTid.store(currentThreadId(), std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(logicalDevice->queueSubmitMutex);
        return logicalDevice->vkd.QueuePresentKHR(queue, pPresentInfo);
    }

    void dumpSubmitJournal(LogicalDevice* logicalDevice, const char* reason)
    {
        if (!logicalDevice)
            return;

        LogicalDevice::SubmitJournalEntry entries[LogicalDevice::kSubmitJournalSize];
        uint32_t count = 0;
        {
            std::lock_guard<std::mutex> lock(logicalDevice->queueSubmitMutex);
            const uint64_t journalSeq = logicalDevice->submitJournalSeq.load(std::memory_order_relaxed);
            count = journalSeq < LogicalDevice::kSubmitJournalSize
                ? static_cast<uint32_t>(journalSeq) : LogicalDevice::kSubmitJournalSize;
            for (uint32_t i = 0; i < count; i++)
                entries[i] = logicalDevice->submitJournal[(journalSeq - count + i) % LogicalDevice::kSubmitJournalSize];
        }

        Logger::warn("submit journal (" + std::string(reason ? reason : "unspecified")
                     + "), newest last (" + std::to_string(count) + " entries):");
        for (uint32_t i = 0; i < count; i++)
        {
            const auto& entry = entries[i];
            Logger::warn("  #" + std::to_string(entry.seq)
                         + " " + std::string(entry.kind ? entry.kind : "?")
                         + " tid=" + std::to_string(entry.tid)
                         + " img=" + std::to_string(entry.imageIndex)
                         + " wait=" + convertToString(entry.waitSemaphore)
                         + " signal=" + convertToString(entry.signalSemaphore)
                         + " fence=" + convertToString(entry.fence));
        }
    }

    void startQueueWatchdog(LogicalDevice* logicalDevice)
    {
        if (!logicalDevice || logicalDevice->queueWatchdog.joinable())
            return;
        if (!std::getenv("VKINTOX_QUEUE_WATCHDOG") && !Logger::isLevelEnabled(LogLevel::Debug))
            return;

        logicalDevice->queueWatchdog = std::thread([logicalDevice] {
            pthread_setname_np(pthread_self(), "VKIntoxWatch");
            bool dumped = false;
            while (!logicalDevice->queueWatchdogStop.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const uint64_t now = queueActivityMs();
                const uint64_t activity = logicalDevice->lastQueueActivityMs.load(std::memory_order_relaxed);
                const uint64_t present = logicalDevice->lastQueuePresentMs.load(std::memory_order_relaxed);
                if (activity == 0 || present == 0)
                    continue;
                if (now - activity < 3000)
                {
                    dumped = false;
                    continue;
                }
                // An idle menu is not a freeze: only report while the process
                // was presenting recently.
                if (now - present > 15000 || dumped)
                    continue;
                dumped = true;
                Logger::warn("queue watchdog: no submit or present for " + std::to_string(now - activity)
                             + "ms (last submit tid=" + std::to_string(logicalDevice->lastQueueSubmitTid.load(std::memory_order_relaxed))
                             + ", last present tid=" + std::to_string(logicalDevice->lastQueuePresentTid.load(std::memory_order_relaxed)) + ")");
                dumpSubmitJournal(logicalDevice, "queue watchdog");
            }
        });
    }

    void stopQueueWatchdog(LogicalDevice* logicalDevice)
    {
        if (!logicalDevice || !logicalDevice->queueWatchdog.joinable())
            return;
        logicalDevice->queueWatchdogStop.store(true, std::memory_order_release);
        logicalDevice->queueWatchdog.join();
    }

    bool waitQueueIdleBounded(LogicalDevice* logicalDevice, const char* reason, uint32_t timeoutMs)
    {
        if (!logicalDevice || logicalDevice->queue == VK_NULL_HANDLE)
            return true;

        // vkQueueWaitIdle has no timeout, so it is replaced with an empty
        // submit of our own and a fence we are allowed to walk away from.
        VkFence fence = VK_NULL_HANDLE;
        VkFenceCreateInfo fenceInfo = {};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (logicalDevice->vkd.CreateFence(logicalDevice->device, &fenceInfo, nullptr, &fence) != VK_SUCCESS
            || fence == VK_NULL_HANDLE)
        {
            // nothing to time out on; behave exactly as before
            return logicalDevice->vkd.QueueWaitIdle(logicalDevice->queue) == VK_SUCCESS;
        }

        VkSubmitInfo emptySubmit = {};
        emptySubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        VkResult result = submitToQueue(logicalDevice, logicalDevice->queue, 1, &emptySubmit, fence);
        if (result == VK_SUCCESS)
        {
            result = logicalDevice->vkd.WaitForFences(logicalDevice->device, 1, &fence, VK_TRUE,
                                                      static_cast<uint64_t>(timeoutMs) * 1000000ull);
            if (result == VK_SUCCESS)
            {
                logicalDevice->vkd.DestroyFence(logicalDevice->device, fence, nullptr);
                // FG copies and the overlay replay onto generated frames run on
                // the FG work queue, so the overlay's handles can still be in use
                // there. Callers flush the deferred queue after this returns true,
                // so that queue has to be idle too. On timeout, report busy: the
                // caller then keeps the releases queued instead of running them.
                if (logicalDevice->fgWorkQueue == VK_NULL_HANDLE
                    || logicalDevice->fgWorkQueue == logicalDevice->queue)
                    return true;
                VkFence fgFence = VK_NULL_HANDLE;
                if (logicalDevice->vkd.CreateFence(logicalDevice->device, &fenceInfo, nullptr, &fgFence) != VK_SUCCESS
                    || fgFence == VK_NULL_HANDLE)
                    return false;
                VkResult fgResult;
                {
                    std::lock_guard<std::mutex> lock(logicalDevice->fgWorkQueueMutex);
                    fgResult = logicalDevice->vkd.QueueSubmit(logicalDevice->fgWorkQueue, 0, nullptr, fgFence);
                }
                if (fgResult == VK_SUCCESS)
                    fgResult = logicalDevice->vkd.WaitForFences(logicalDevice->device, 1, &fgFence, VK_TRUE,
                                                                static_cast<uint64_t>(timeoutMs) * 1000000ull);
                if (fgResult == VK_SUCCESS)
                {
                    logicalDevice->vkd.DestroyFence(logicalDevice->device, fgFence, nullptr);
                    return true;
                }
                VkDevice fgDevice = logicalDevice->device;
                auto fgVkd = logicalDevice->vkd;
                DeferredDestroyQueue::instance().push(DestroyPhase::Resource,
                                                      [fgVkd, fgDevice, fgFence] { fgVkd.DestroyFence(fgDevice, fgFence, nullptr); },
                                                      logicalDevice);
                Logger::warn(std::string("bounded FG work queue idle timed out: ") + (reason ? reason : "unspecified"));
                return false;
            }
        }

        // the submission this fence tracks is still pending, so the fence has to
        // outlive this call; the deferred queue is the only release point that
        // can wait for it
        VkDevice device = logicalDevice->device;
        auto vkd = logicalDevice->vkd;
        DeferredDestroyQueue::instance().push(DestroyPhase::Resource,
                                              [vkd, device, fence] { vkd.DestroyFence(device, fence, nullptr); },
                                              logicalDevice);

        Logger::warn(std::string("bounded queue idle timed out (vkWaitForFences=") + std::to_string(result) + "): "
                     + (reason ? reason : "unspecified")
                     + "; a submission that never completes is holding the queue");

        dumpSubmitJournal(logicalDevice, reason);
        return false;
    }

} // namespace VKIntox
