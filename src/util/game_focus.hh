#pragma once

#include <atomic>

namespace VKIntox
{
    // Keyboard focus of the game's window, tracked by the Wayland input
    // interposition. Frame generation pauses while this is false: a tabbed-out
    // compositor can stop consuming presents, and generated frames then park
    // inside vkQueuePresentKHR holding swapchain images. Waiting for those
    // frames (flushPaced/stopPresenter) is what froze Sober on tab-out.
    //
    // Defaults to true so X11 and hosts we do not track keep the old behavior.
    inline std::atomic<bool>& gameWindowFocusFlag()
    {
        static std::atomic<bool> focused{true};
        return focused;
    }

    inline bool gameWindowFocused()
    {
        return gameWindowFocusFlag().load(std::memory_order_acquire);
    }

    inline void setGameWindowFocused(bool focused)
    {
        gameWindowFocusFlag().store(focused, std::memory_order_release);
    }
} // namespace VKIntox
