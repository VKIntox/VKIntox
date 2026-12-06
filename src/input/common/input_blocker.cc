#include "input/common/input_blocker.hh"
#include "input/sdl/sdl_event_gate.hh"
#include "input/wayland/wayland_display.hh"
#include "input/wayland/wayland_interpose.hh"
#include "input/x11/x11_display.hh"
#include "util/logger.hh"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace VKIntox
{
    static std::atomic<bool> blockingEnabled{false};
    static std::atomic<bool> blocked{false};
    // a panic keeps the layer pass-through until restart
    static std::atomic<bool> disabledByPanic{false};

    // the interactive shell is up (toasts alone do not count): the blocker may
    // take the keyboard away from the game at all
    static std::atomic<bool> interactive{false};
    // a text field or popup is consuming keys right now
    static std::atomic<bool> wantsKeyboard{false};

    static std::atomic<bool> overlayOpen{false};
    static std::atomic<bool> overlayActive{false};

    static std::mutex rectMutex;
    static std::vector<InputRect> inputRects;

    // updated every frame by the overlay, so hitboxes apply without the game
    // having to tell us anything.
    static std::atomic<float> pointerX{-100000.0f};
    static std::atomic<float> pointerY{-100000.0f};

    // mirrors the wayland keyboard state so focus only flips on a crossing.
    static bool keyboardWithheld = false;

    // The interposer reports pointer hover straight from the capture surface's
    // enter/leave; the rect test stays as the fallback for unwrapped games.
    static std::atomic<bool> waylandHover{false};
    static std::atomic<bool> waylandHoverSeen{false};

    static bool pointInRects(float x, float y)
    {
        std::lock_guard<std::mutex> lock(rectMutex);
        for (const InputRect& r : inputRects)
            if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height)
                return true;
        return false;
    }

    static bool pointerInsideOverlay()
    {
        if (isWayland() && waylandHoverSeen.load(std::memory_order_acquire))
            return waylandHover.load(std::memory_order_acquire);
        return pointInRects(pointerX.load(std::memory_order_acquire), pointerY.load(std::memory_order_acquire));
    }

    static bool pointerOverOverlay()
    {
        return blocked.load(std::memory_order_acquire) && pointerInsideOverlay();
    }

    static bool overlayConsumingKeys()
    {
        return blocked.load(std::memory_order_acquire)
            && interactive.load(std::memory_order_acquire)
            && wantsKeyboard.load(std::memory_order_acquire);
    }

    // The interactive shell owns the keyboard for as long as it is up. This is
    // what keeps game keybinds from firing behind the overlay; wantsKeyboard
    // remains the narrower "a text field or popup is focused" signal.
    static bool overlayOwnsKeyboard()
    {
        return blocked.load(std::memory_order_acquire)
            && interactive.load(std::memory_order_acquire);
    }

    // set once the game's SDL queue is being filtered; blocking at the window
    // system level is then not only redundant but disruptive
    static std::atomic<bool> sdlGated{false};

    // the SDL queue gate is a Roseline workaround, not a general SDL3 rule;
    // setup marks the runner environment
    static bool sdlGateAllowed()
    {
        const char* marker = std::getenv("VKINTOX_ROSELINE");
        return marker && *marker && std::strcmp(marker, "0") != 0;
    }

    // keys belong to the interactive shell; the mouse only to its hitboxes
    static bool sdlInputOwnedByOverlay(SdlInputKind kind)
    {
        if (!blockingEnabled.load(std::memory_order_acquire))
            return false;
        if (kind == SdlInputKind::Keyboard)
            return pointerOverOverlay() || overlayOwnsKeyboard();
        return pointerOverOverlay();
    }

    static void updateSdlGate()
    {
        if (!sdlGateAllowed())
        {
            sdlGated.store(false, std::memory_order_release);
            return;
        }
        if (blockingEnabled.load(std::memory_order_acquire) && blocked.load(std::memory_order_acquire))
            sdlGated.store(sdlEventGateInstall(&sdlInputOwnedByOverlay), std::memory_order_release);
    }

    // X11: clicks and motion over the overlay are blocked by input-only shield
    // windows that follow the published hitboxes (see setInputRects) — no grab
    // on hover, so Wine never sees grab focus events from a pointer crossing.
    // The keyboard grab is reserved for the overlay actually consuming keys: a
    // grab transition makes Wine drop the game's cursor capture.
    static void applyX11Blocking()
    {
        // A modal overlay owns the keyboard; text-field focus is only the
        // narrower Wayland signal. Keeping the grab off let game keybinds fire
        // behind the shell.
        x11SetKeyboardGrabState(!sdlGated.load(std::memory_order_acquire)
            && blockingEnabled.load(std::memory_order_acquire) && overlayOwnsKeyboard());
    }

    // Wayland withholds on the game's own event stream, which costs it nothing
    // (no grabs, no focus churn), so there the keyboard is withheld for the
    // pointer crossing as well as while the overlay consumes keys.
    static void applyWaylandBlocking()
    {
        const bool enabled = blockingEnabled.load(std::memory_order_acquire);
        const bool withhold = !sdlGated.load(std::memory_order_acquire)
            && enabled && (pointerOverOverlay() || overlayOwnsKeyboard());

        if (withhold != keyboardWithheld)
        {
            // releases/re-presses the exact held keys; mouse is left alone.
            keyboardWithheld = withhold;
            withholdGameKeys(withhold);
        }
    }

    static void applyBlocking()
    {
        updateSdlGate();

        if (isX11())
        {
            applyX11Blocking();
            return;
        }

        if (isWayland())
            applyWaylandBlocking();
    }

    static void updateX11Shields()
    {
        if (!isX11())
            return;
        updateSdlGate();
        const bool active = !sdlGated.load(std::memory_order_acquire)
            && blockingEnabled.load(std::memory_order_acquire) && blocked.load(std::memory_order_acquire);
        x11SetOverlayFocus(active);

        std::vector<InputRect> rects;
        {
            std::lock_guard<std::mutex> lock(rectMutex);
            rects = inputRects;
        }
        x11UpdateInputShields(active ? rects.data() : nullptr,
                              active ? static_cast<int>(rects.size()) : 0, active);
    }

    void setInputRects(const InputRect* rects, int count)
    {
        {
            std::lock_guard<std::mutex> lock(rectMutex);
            inputRects.assign(rects, rects + (count > 0 ? count : 0));
        }
        updateX11Shields();
    }

    void setInputBlocked(bool onScreen)
    {
        blocked.store(onScreen, std::memory_order_release);
        updateX11Shields();
        applyBlocking();
    }

    void disableInputBlocking()
    {
        disabledByPanic.store(true, std::memory_order_release);
        blockingEnabled.store(false, std::memory_order_release);
        blocked.store(false, std::memory_order_release);
        interactive.store(false, std::memory_order_release);
        wantsKeyboard.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(rectMutex);
            inputRects.clear();
        }
        updateX11Shields();
        applyBlocking();
    }

    void setInputInteractive(bool value)
    {
        interactive.store(value, std::memory_order_release);
        applyBlocking();
    }

    void setOverlayOpen(bool open)
    {
        overlayOpen.store(open, std::memory_order_release);
    }

    void setOverlayActive(bool active)
    {
        overlayActive.store(active, std::memory_order_release);
    }

    bool isOverlayOpen()
    {
        return overlayOpen.load(std::memory_order_acquire);
    }

    bool isOverlayActive()
    {
        return overlayActive.load(std::memory_order_acquire);
    }

    bool isOverlayHovered()
    {
        return isOverlayActive() && pointerInsideOverlay();
    }

    void setOverlayWantsKeyboard(bool value)
    {
        wantsKeyboard.store(value, std::memory_order_release);
        applyBlocking();
    }

    bool isInputBlockedAt(float x, float y)
    {
        return blocked.load(std::memory_order_acquire) && pointInRects(x, y);
    }

    bool isInputBlocked()
    {
        return blocked.load(std::memory_order_acquire);
    }

    bool isOverlayConsumingKeys()
    {
        return overlayConsumingKeys();
    }

    bool isOverlayHoldingKeyboard()
    {
        return overlayOwnsKeyboard();
    }

    bool inputBlockingEnabled()
    {
        return blockingEnabled.load(std::memory_order_acquire);
    }

    bool inputGrabActive()
    {
        return isX11() && x11GrabActive();
    }

    bool inputKeyboardWithheld()
    {
        return keyboardWithheld;
    }

    bool inputPointerOverOverlay()
    {
        return pointerOverOverlay();
    }

    void updatePointerPosition(float x, float y)
    {
        pointerX.store(x, std::memory_order_release);
        pointerY.store(y, std::memory_order_release);
        applyBlocking();
    }

    void setWaylandPointerHover(bool hover)
    {
        waylandHoverSeen.store(true, std::memory_order_release);
        waylandHover.store(hover, std::memory_order_release);
        applyBlocking();
    }

    void initInputBlocker(bool enabled)
    {
        if (disabledByPanic.load(std::memory_order_acquire))
            enabled = false;
        blockingEnabled = enabled;
        updateX11Shields();

        if (isX11())
        {
            Logger::debug(std::string("Input blocking ") + (enabled ? "enabled (X11: shield windows)" : "disabled"));
            return;
        }

        if (isWayland())
        {
            Logger::debug(std::string("Input blocking ") + (enabled ? "enabled (Wayland: hitbox)" : "disabled"));
            return;
        }

        blocked.store(false, std::memory_order_release);
        Logger::debug(std::string("Input blocking ") + (enabled ? "disabled for unsupported surface" : "disabled"));
    }
} // namespace VKIntox
