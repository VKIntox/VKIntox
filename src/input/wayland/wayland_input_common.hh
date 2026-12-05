#pragma once

#include <wayland-client.h>

#include "input/common/input_blocker.hh"

namespace VKIntox
{
    // Shared Wayland input state — single wl_seat and event queue used by both
    // keyboard and mouse input backends. Avoids binding two separate seats and
    // creating redundant event queues for the same display.
    //
    // The seat listener is managed here to avoid the wl_seat single-listener
    // constraint. Keyboard and mouse modules register their device listeners
    // via callbacks set before initialization.

    // Callbacks for device binding — set by keyboard/mouse modules before init
    using KeyboardBindCallback = void (*)(wl_seat* seat);
    using PointerBindCallback = void (*)(wl_seat* seat);

    void setKeyboardBindCallback(KeyboardBindCallback cb);
    void setPointerBindCallback(PointerBindCallback cb);

    // Initialize shared Wayland input resources (idempotent).
    // Returns true if the shared seat is ready.
    bool initWaylandInputCommon();

    // Clean up shared resources. Called from cleanupWaylandKeyboard/Mouse.
    void cleanupWaylandInputCommon();

    // Access the shared event queue (for dispatching events)
    wl_event_queue* getWaylandInputQueue();

    // Access the shared seat (for pointer constraints, etc.)
    wl_seat* getWaylandSeat();

    // Input-capture surface: a transparent wl_subsurface of the game's surface
    // whose input region is the overlay hitbox. The compositor routes pointer
    // events over the overlay to it, so the game's own surface never sees them
    // over the overlay — no symbol interposition required.
    wl_surface* getWaylandInputSurface();
    float getWaylandInputSurfaceX();
    float getWaylandInputSurfaceY();

    // Position/size the capture surface to cover every hitbox in the list and
    // set its input region to the union, so popups that stick out past the main
    // window are captured too. Pass nullptr/0 to disable it (empty region),
    // letting the pointer pass through to the game.
    void setWaylandInputSurfaceRects(const InputRect* rects, int count);

    // The game window's size in surface coordinates. When known, the capture
    // surface covers the whole window while the overlay is up instead of only
    // the published hitboxes; translated apps can scale or offset the game
    // window, and a full surface still takes the pointer focus.
    void setWaylandInputSurfaceExtent(int width, int height);

    // Call once at the start of each frame to allow a fresh dispatch.
    // Without this, dispatchWaylandInputEvents() deduplicates within a frame.
    void beginWaylandInputFrame();

    // Read and dispatch pending Wayland events (non-blocking).
    // Actively reads from the socket to ensure events like button release
    // are not stuck in the kernel buffer. Deduplicated per frame — only the
    // first call after beginWaylandInputFrame() does real work.
    void dispatchWaylandInputEvents();

} // namespace VKIntox
