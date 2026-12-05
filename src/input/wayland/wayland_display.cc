#include "input/wayland/wayland_display.hh"

#include "util/logger.hh"

#include <atomic>
#include <string>

namespace VKIntox
{
    static std::atomic<int> surfaceKind{static_cast<int>(SurfaceKind::Unknown)};
    static std::atomic<wl_display*> waylandDisplay{nullptr};
    static std::atomic<wl_surface*> waylandSurface{nullptr};
    static std::atomic<uint64_t> waylandVkSurface{0};
    static std::atomic<unsigned long> x11Window{0};
    static std::atomic<uint64_t> x11VkSurface{0};

    // first surface wins: an app drives one WSI, and a late second kind must not
    // steal the capture from the one it actually presents with.
    static bool claimKind(SurfaceKind kind)
    {
        int current = surfaceKind.load(std::memory_order_acquire);
        if (current == static_cast<int>(SurfaceKind::Unknown))
            return surfaceKind.compare_exchange_strong(current, static_cast<int>(kind),
                                                       std::memory_order_acq_rel);
        return current == static_cast<int>(kind);
    }

    SurfaceKind getSurfaceKind()
    {
        return static_cast<SurfaceKind>(surfaceKind.load(std::memory_order_acquire));
    }

    bool isWayland()
    {
        return getSurfaceKind() == SurfaceKind::Wayland;
    }

    bool isX11()
    {
        return getSurfaceKind() == SurfaceKind::X11;
    }

    void setWaylandDisplay(wl_display* display)
    {
        if (!display || !claimKind(SurfaceKind::Wayland))
            return;
        waylandDisplay.store(display, std::memory_order_release);
        Logger::info("captured Wayland display from vkCreateWaylandSurfaceKHR");
    }

    wl_display* getWaylandDisplay()
    {
        return waylandDisplay.load(std::memory_order_acquire);
    }

    bool setWaylandSurface(uint64_t vkSurface, wl_surface* surface)
    {
        if (vkSurface == 0 || !surface || !claimKind(SurfaceKind::Wayland))
            return false;

        const uint64_t previousVkSurface = waylandVkSurface.exchange(vkSurface, std::memory_order_acq_rel);
        wl_surface* previousSurface = waylandSurface.exchange(surface, std::memory_order_acq_rel);
        const bool changed = previousVkSurface != vkSurface || previousSurface != surface;
        if (changed)
            Logger::info("captured Wayland surface from vkCreateWaylandSurfaceKHR");
        return changed;
    }

    bool clearWaylandSurface(uint64_t vkSurface)
    {
        if (vkSurface == 0)
            return false;
        uint64_t expected = vkSurface;
        if (!waylandVkSurface.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return false;
        waylandSurface.store(nullptr, std::memory_order_release);
        Logger::info("released captured Wayland surface in vkDestroySurfaceKHR");
        return true;
    }

    wl_surface* getWaylandSurface()
    {
        return waylandSurface.load(std::memory_order_acquire);
    }

    bool setX11Window(uint64_t vkSurface, unsigned long window)
    {
        if (vkSurface == 0 || !window || !claimKind(SurfaceKind::X11))
            return false;

        const uint64_t previousVkSurface = x11VkSurface.exchange(vkSurface, std::memory_order_acq_rel);
        const unsigned long previousWindow = x11Window.exchange(window, std::memory_order_acq_rel);
        const bool changed = previousVkSurface != vkSurface || previousWindow != window;
        if (changed)
            Logger::info("captured X11 window from a Vulkan surface; processing X11 surface");
        return changed;
    }

    bool clearX11Window(uint64_t vkSurface)
    {
        if (vkSurface == 0)
            return false;
        uint64_t expected = vkSurface;
        if (!x11VkSurface.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return false;
        x11Window.store(0, std::memory_order_release);
        Logger::info("released captured X11 window in vkDestroySurfaceKHR");
        return true;
    }

    unsigned long getX11Window()
    {
        return x11Window.load(std::memory_order_acquire);
    }
} // namespace VKIntox
