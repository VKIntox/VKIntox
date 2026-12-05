#include "input/wayland/mouse_input_wayland.hh"
#include "input/wayland/wayland_input_common.hh"
#include "input/wayland/wayland_interpose.hh"
#include "input/wayland/wayland_display.hh"
#include "util/logger.hh"

#include <wayland-client.h>

#include <chrono>
#include <cstring>

namespace VKIntox
{
    // Mouse-specific state (seat/queue come from wayland_input_common)
    static wl_pointer* wlPointer = nullptr;
    // which surface the pointer currently has focus on (motion carries no surface)
    static wl_surface* pointerFocusSurface = nullptr;

    // Mouse state
    static int pointerX = 0;
    static int pointerY = 0;
    static bool leftButton = false;
    static bool rightButton = false;
    static bool middleButton = false;
    // A press stays visible until the overlay has polled it once. Without
    // this, a click whose press and release both arrived between two overlay
    // frames left the state "up" at both polls, and ImGui never saw it. With
    // frame generation the overlay only updates on real frames (50 fps at x4,
    // fewer while an engine rebuilds), so quick clicks were routinely lost.
    static bool leftPressLatched = false;
    static bool rightPressLatched = false;
    static bool middlePressLatched = false;
    static float scrollAccumulator = 0.0f;

    // Per-frame flag: true when axis_discrete or axis_value120 fired for this
    // pointer frame, so we skip the continuous axis event to avoid double-counting.
    static bool discreteScrollReceived = false;

    // Stuck-button safety net. Button state is authoritative from
    // wl_pointer.button: the compositor delivers the release even when the
    // pointer leaves the surface under an implicit grab, so we do not
    // synthesise a release on leave. A very long press timeout remains in
    // case a compositor grab swallows the release entirely.
    using Clock = std::chrono::steady_clock;
    static Clock::time_point leftPressTime{};
    static Clock::time_point rightPressTime{};
    static Clock::time_point middlePressTime{};
    static constexpr int AUTO_RELEASE_HARD_TIMEOUT_MS = 30000;

    static bool mouseInitialized = false;

    // Pointer listener callbacks
    static void pointerEnter(void* /*data*/, wl_pointer* pointer,
                             uint32_t serial, wl_surface* surface,
                             wl_fixed_t sx, wl_fixed_t sy)
    {
        pointerFocusSurface = surface;
        // events on our capture surface are surface-local; shift them into the
        // game's framebuffer space, which is what ImGui draws in.
        const bool onInputSurface = (surface == getWaylandInputSurface());

        // over the overlay ImGui draws the pointer itself, so hide the system
        // cursor there: left alone the compositor shows its default arrow under
        // the drawn one. The game sets its own cursor again when it gets the
        // enter for its surface on the way back.
        if (onInputSurface && pointer)
        {
            wl_pointer_set_cursor(pointer, serial, nullptr, 0, 0);
            if (wl_display* display = getWaylandDisplay())
                wl_display_flush(display);
            VKIntox::setWaylandPointerHover(true);
        }
        else
            VKIntox::setWaylandPointerHover(false);

        if (!waylandPointerWrapped())
        {
            const int originX = onInputSurface ? static_cast<int>(getWaylandInputSurfaceX()) : 0;
            const int originY = onInputSurface ? static_cast<int>(getWaylandInputSurfaceY()) : 0;
            pointerX = wl_fixed_to_int(sx) + originX;
            pointerY = wl_fixed_to_int(sy) + originY;
        }

        // Do NOT clear button state here. Surface reconfigurations (swapchain
        // resize) cause rapid leave/enter cycles while the user is dragging.
        // Clearing buttons on enter breaks ImGui drag operations. Button state
        // is tracked purely from wl_pointer.button events. If a compositor grab
        // (Alt+drag) consumes a release, the next user click naturally clears it.

        Logger::trace("Wayland: pointer enter at " + std::to_string(pointerX) + "," + std::to_string(pointerY));
    }

    static void pointerLeave(void* /*data*/, wl_pointer* /*pointer*/,
                             uint32_t /*serial*/, wl_surface* surface)
    {
        (void)surface;   // keep the last focus: motion carries no surface, and
                         // clearing it here mistranslates the next one.
        if (surface == getWaylandInputSurface())
            VKIntox::setWaylandPointerHover(false);
        Logger::trace("Wayland: pointer leave");
    }

    static void pointerMotion(void* /*data*/, wl_pointer* /*pointer*/,
                              uint32_t /*time*/, wl_fixed_t sx, wl_fixed_t sy)
    {
        if (waylandPointerWrapped())
            return;
        const bool onInputSurface =
            getWaylandInputSurface() != nullptr && pointerFocusSurface == getWaylandInputSurface();
        const int originX = onInputSurface ? static_cast<int>(getWaylandInputSurfaceX()) : 0;
        const int originY = onInputSurface ? static_cast<int>(getWaylandInputSurfaceY()) : 0;
        pointerX = wl_fixed_to_int(sx) + originX;
        pointerY = wl_fixed_to_int(sy) + originY;
    }

    static void pointerButton(void* /*data*/, wl_pointer* /*pointer*/,
                              uint32_t /*serial*/, uint32_t /*time*/,
                              uint32_t button, uint32_t state)
    {
        bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
        Logger::trace("Wayland: pointer button " + std::to_string(button) + " " + (pressed ? "pressed" : "released"));

        // Linux evdev button codes: BTN_LEFT=0x110, BTN_RIGHT=0x111, BTN_MIDDLE=0x112
        auto now = Clock::now();
        switch (button)
        {
            case 0x110:
                leftButton = pressed;
                if (pressed) { leftPressTime = now; leftPressLatched = true; }
                break;
            case 0x111:
                rightButton = pressed;
                if (pressed) { rightPressTime = now; rightPressLatched = true; }
                break;
            case 0x112:
                middleButton = pressed;
                if (pressed) { middlePressTime = now; middlePressLatched = true; }
                break;
        }
    }

    static void pointerAxis(void* /*data*/, wl_pointer* /*pointer*/,
                            uint32_t /*time*/, uint32_t axis, wl_fixed_t value)
    {
        if (waylandPointerWrapped())
            return;
        mirrorScrollAxis(axis, wl_fixed_to_double(value));
    }

    static void pointerFrame(void* /*data*/, wl_pointer* /*pointer*/)
    {
        // Reset per-frame discrete flag at the end of each pointer frame
        discreteScrollReceived = false;
    }

    static void pointerAxisSource(void* /*data*/, wl_pointer* /*pointer*/, uint32_t /*source*/)
    {
    }

    static void pointerAxisStop(void* /*data*/, wl_pointer* /*pointer*/,
                                uint32_t /*time*/, uint32_t /*axis*/)
    {
    }

    static void pointerAxisDiscrete(void* /*data*/, wl_pointer* /*pointer*/,
                                    uint32_t axis, int32_t discrete)
    {
        if (waylandPointerWrapped())
            return;
        mirrorScrollDiscrete(axis, discrete);
    }

    static void pointerAxisValue120(void* /*data*/, wl_pointer* /*pointer*/,
                                    uint32_t axis, int32_t value120)
    {
        if (waylandPointerWrapped())
            return;
        mirrorScrollValue120(axis, value120);
    }

    static const wl_pointer_listener pointerListener = {
        .enter = pointerEnter,
        .leave = pointerLeave,
        .motion = pointerMotion,
        .button = pointerButton,
        .axis = pointerAxis,
        .frame = pointerFrame,
        .axis_source = pointerAxisSource,
        .axis_stop = pointerAxisStop,
        .axis_discrete = pointerAxisDiscrete,
        .axis_value120 = pointerAxisValue120,
        // .axis_relative_direction removed in newer wayland-protocols
    };

    // Called by shared seat listener when pointer capability is available
    static void bindPointer(wl_seat* seat)
    {
        if (wlPointer)
            return;

        wlPointer = wl_seat_get_pointer(seat);
        // Register as overlay proxy BEFORE add_listener so the interposition
        // layer passes this through without wrapping
        registerOverlayProxy((wl_proxy*)wlPointer);
        wl_pointer_add_listener(wlPointer, &pointerListener, nullptr);
        Logger::debug("Wayland: pointer bound from shared seat");
    }

    bool initWaylandMouse()
    {
        if (mouseInitialized)
            return wlPointer != nullptr;

        // Register our callback before initializing shared resources
        setPointerBindCallback(bindPointer);

        // Initialize shared seat/queue/registry (triggers seat capability callbacks)
        if (!initWaylandInputCommon())
            return false;

        if (wlPointer)
        {
            mouseInitialized = true;
            Logger::info("Wayland mouse input initialized");
        }
        else
            Logger::warn("Wayland: no pointer found on seat");

        return wlPointer != nullptr;
    }

    void cleanupWaylandMouse()
    {
        if (wlPointer)
        {
            unregisterOverlayProxy((wl_proxy*)wlPointer);
            wl_pointer_destroy(wlPointer);
            wlPointer = nullptr;
        }

        mouseInitialized = false;

        // Clean up shared resources (idempotent)
        cleanupWaylandInputCommon();
    }

    void mirrorButtonState(uint32_t button, bool pressed)
    {
        auto now = Clock::now();
        switch (button)
        {
            case 0x110:
                leftButton = pressed;
                if (pressed) { leftPressTime = now; leftPressLatched = true; }
                break;
            case 0x111:
                rightButton = pressed;
                if (pressed) { rightPressTime = now; rightPressLatched = true; }
                break;
            case 0x112:
                middleButton = pressed;
                if (pressed) { middlePressTime = now; middlePressLatched = true; }
                break;
        }
    }

    // Feeds from the game's wrapped pointer. The interposer translates capture
    // surface coordinates before calling these, so everything here is in
    // game-framebuffer space.
    void mirrorPointerPosition(double x, double y)
    {
        pointerX = static_cast<int>(x);
        pointerY = static_cast<int>(y);
    }

    void mirrorScrollAxis(uint32_t axis, double continuous)
    {
        if (axis != 0 || discreteScrollReceived)
            return;
        scrollAccumulator -= static_cast<float>(continuous) / 10.0f;
    }

    void mirrorScrollDiscrete(uint32_t axis, int32_t discrete)
    {
        if (axis != 0)
            return;
        discreteScrollReceived = true;
        scrollAccumulator -= static_cast<float>(discrete);
    }

    void mirrorScrollValue120(uint32_t axis, int32_t value120)
    {
        if (axis != 0)
            return;
        discreteScrollReceived = true;
        scrollAccumulator -= static_cast<float>(value120) / 120.0f;
    }

    void resetScrollFrame()
    {
        discreteScrollReceived = false;
    }

    MouseState getMouseStateWayland()
    {
        MouseState state;

        if (!initWaylandMouse())
            return state;

        dispatchWaylandInputEvents();

        // Stuck-button safety net only: a normal press holds as long as the
        // compositor says so. The old leave-based release fired whenever a
        // compositor dropped pointer focus mid-press (a transient leave on a
        // subsurface is common), which cleared `held` and snapped the button
        // morph back before the user released.
        auto now = Clock::now();
        if (leftButton || rightButton || middleButton)
        {
            auto leftMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - leftPressTime).count();
            auto rightMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - rightPressTime).count();
            auto middleMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - middlePressTime).count();

            if (leftButton && leftMs > AUTO_RELEASE_HARD_TIMEOUT_MS)
                leftButton = false;
            if (rightButton && rightMs > AUTO_RELEASE_HARD_TIMEOUT_MS)
                rightButton = false;
            if (middleButton && middleMs > AUTO_RELEASE_HARD_TIMEOUT_MS)
                middleButton = false;
        }

        state.x = pointerX;
        state.y = pointerY;
        state.leftButton = leftButton || leftPressLatched;
        state.rightButton = rightButton || rightPressLatched;
        state.middleButton = middleButton || middlePressLatched;
        leftPressLatched = rightPressLatched = middlePressLatched = false;
        state.scrollDelta = scrollAccumulator;
        scrollAccumulator = 0.0f;

        return state;
    }
} // namespace VKIntox
