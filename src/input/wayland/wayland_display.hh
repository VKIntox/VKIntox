#pragma once

#include <cstdint>

struct wl_display;
struct wl_surface;

namespace VKIntox
{
    // Which graphics WSI the game handed us. The layer processes Wayland and
    // X11; anything else passes straight through.
    enum class SurfaceKind
    {
        Unknown = 0,
        Wayland,
        X11,
    };

    SurfaceKind getSurfaceKind();

    // True once the game created a Wayland Vulkan surface.
    bool isWayland();

    // True once the game created an Xlib/Xcb Vulkan surface.
    bool isX11();

    // Called from vkCreateWaylandSurfaceKHR to capture the game's wl_display.
    void setWaylandDisplay(wl_display* display);

    // Returns the captured wl_display, or nullptr if not on Wayland.
    wl_display* getWaylandDisplay();

    // Called after vkCreateWaylandSurfaceKHR succeeds to capture the game's
    // wl_surface. Returns true when the captured surface changed; false when
    // this is a secondary instance or a duplicate surface.
    bool setWaylandSurface(uint64_t vkSurface, wl_surface* surface);

    // Clear the capture only if this exact VkSurfaceKHR is still current.
    // Returns true when it was.
    bool clearWaylandSurface(uint64_t vkSurface);

    // Returns the captured wl_surface, or nullptr if not on Wayland.
    wl_surface* getWaylandSurface();

    // Called after vkCreateXlib/XcbSurfaceKHR succeeds to capture the game's
    // XID. Xlib's `None` and the rest of X11/X.h stay out of this header on
    // purpose: they collide with symbols the codebase already defines, so the
    // X11 headers live only in the isolated input translation units.
    bool setX11Window(uint64_t vkSurface, unsigned long window);

    // Clear the capture only if this exact VkSurfaceKHR is still current.
    bool clearX11Window(uint64_t vkSurface);

    // Returns the captured XID, or 0 if not on X11.
    unsigned long getX11Window();
} // namespace VKIntox
