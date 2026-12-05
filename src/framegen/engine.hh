#pragma once

// Frame generation through the MAKO backend (vendored under vendor/mako). The
// open-weight MAKO FG model runs in mako-fg-host, a separate program shipped
// beside the layer (src/framegen/mako-fg); frames cross between the game's
// device and the host's as exported Vulkan images.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace VKIntox
{
    struct LogicalDevice;

    namespace FrameGen
    {
        // Diagnostics for the FG tab: which stage failed, if any.
        std::string engineStatus();

        // True once the backend is ready to open contexts.
        bool engineAvailable();

        // Model package directory shipped beside the layer, empty if missing.
        std::string modelPackagePath();

        // File descriptors the caller exports and hands to openContext.
        struct FileDescriptors
        {
            int sourceA = -1;
            int sourceB = -1;
            int sync = -1;
            std::vector<int> destinations;
        };

        // Owns exported descriptors until openContext takes them. The backend
        // consumes the complete set on entry, including construction failures.
        class FileDescriptorScope
        {
        public:
            ~FileDescriptorScope();
            FileDescriptorScope() = default;
            FileDescriptorScope(const FileDescriptorScope&) = delete;
            FileDescriptorScope& operator=(const FileDescriptorScope&) = delete;

            void setSourceA(int fd);
            void setSourceB(int fd);
            void setSync(int fd);
            void addDestination(int fd);
            FileDescriptors release() noexcept;

        private:
            FileDescriptors m_descriptors;
        };

        // Lazily created per device; the backend matches the game's GPU and
        // spawns the host program for it.
        class EngineInstance
        {
        public:
            explicit EngineInstance(LogicalDevice* logicalDevice,
                                    bool halfPrecision = false,
                                    const std::string& dllPath = {});
            ~EngineInstance();
            EngineInstance(const EngineInstance&) = delete;
            EngineInstance& operator=(const EngineInstance&) = delete;

            void* handle() const { return m_object.get(); }

            // Serializes calls into this backend. One per backend rather
            // than process-wide: a new backend can take seconds to open its
            // first context (half precision compiles its pipelines), and that
            // must not block closing contexts on the previous one.
            std::mutex& apiMutex() const { return m_apiMutex; }

        private:
            mutable std::mutex m_apiMutex;
            struct ObjectDeleter { void operator()(void* p) const; };
            std::unique_ptr<void, ObjectDeleter> m_object;
        };

        // One backend per device, shared by every swapchain and reused across
        // settings changes. Building one spawns the host program and briefly
        // rewrites process environment variables, which is not safe to repeat
        // while the game's threads run, so mode switches must not do it.
        // Only a different precision or DLL path replaces it.
        std::shared_ptr<EngineInstance> sharedEngineInstance(LogicalDevice* logicalDevice,
                                                             bool halfPrecision,
                                                             const std::string& dllPath);

        // Drops the device's cached backend; called from device teardown.
        void releaseEngineInstance(LogicalDevice* logicalDevice);

        // One context per swapchain extent; owns nothing, the caller keeps the
        // images alive for its lifetime.
        class EngineContext
        {
        public:
            EngineContext(std::shared_ptr<EngineInstance> instance,
                          FileDescriptorScope& descriptors,
                          uint32_t width, uint32_t height,
                          bool highPrecision,
                          uint32_t flowScale, bool performanceMode);
            ~EngineContext();
            EngineContext(const EngineContext&) = delete;
            EngineContext& operator=(const EngineContext&) = delete;

            // Schedules the standard fixed schedule for the opened capacity.
            // False means the host is lost or rejected the schedule.
            bool scheduleFrames() noexcept;

            // Schedules exactly `count` generated frames at the given
            // normalized positions between the previous and current real
            // frame. The host signals trigger+1 .. trigger+count, so the next
            // trigger is trigger+count+1. realIntervalNs is the time between
            // the two real frames (0 when unknown).
            bool scheduleFrames(const float* timestamps, uint32_t count,
                                uint64_t realIntervalNs) noexcept;

            // Advances the model's history with the new source and generates
            // nothing. The host signals nothing past the trigger.
            bool scheduleHistory(uint64_t realIntervalNs) noexcept;

            // Waits until the host finished the batch's GPU work. False means
            // the host stayed busy past the bounded wait. Never throws.
            bool waitForIdle(uint64_t timeoutNs = 0) noexcept;

            // Host-side loss checks do not perform IPC and never throw.
            bool contextLost() const noexcept;

            // The callback runs on the backend watcher when the host dies.
            bool setLossHandler(std::function<void()> handler) noexcept;

        private:
            struct ObjectDeleter { void operator()(void* p) const; };
            // keeps the backend (and its host program) alive past the owner
            // swapchain's own reference, until this context is closed
            std::shared_ptr<EngineInstance> m_owner;
            void* m_instance = nullptr;
            std::unique_ptr<void, ObjectDeleter> m_object;
        };
    } // namespace FrameGen
} // namespace VKIntox
