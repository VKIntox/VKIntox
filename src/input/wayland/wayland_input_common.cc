#include "input/wayland/wayland_input_common.hh"
#include "input/wayland/wayland_display.hh"
#include "input/common/input_blocker.hh"
#include "util/logger.hh"

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <poll.h>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace VKIntox
{
    static wl_display* displayWrapper = nullptr;
    static wl_event_queue* queue = nullptr;
    static wl_registry* registry = nullptr;
    static wl_seat* seat = nullptr;
    static bool commonInitialized = false;

    // Input-capture surface: a transparent wl_subsurface of the game's surface
    // whose input region is the overlay hitbox.
    static wl_compositor* compositor = nullptr;
    static wl_subcompositor* subcompositor = nullptr;
    static wl_shm* shm = nullptr;
    static wl_surface* inputSurface = nullptr;
    static wl_subsurface* inputSubsurface = nullptr;
    static wl_region* inputRegion = nullptr;
    static wl_buffer* inputBuffer = nullptr;
    static wl_buffer* attachedInputBuffer = nullptr;
    static wl_shm_pool* inputPool = nullptr;
    static void* inputBufferData = nullptr;
    static size_t inputBufferSize = 0;
    static int inputShmFd = -1;
    static std::atomic<int64_t> windowOperationUntilMs{0};

    static int inputBufferWidth = 0;
    static int inputBufferHeight = 0;
    static float inputSurfaceX = 0.0f;
    static float inputSurfaceY = 0.0f;
    // last published rect set, so an unchanged overlay doesn't churn the
    // compositor every frame
    static std::vector<InputRect> inputSurfaceRects;

    // Frame-level dispatch deduplication — tracks a monotonic counter so
    // multiple callers (getMouseState, getKeyboardState, isKeyPressed×N)
    // within the same frame only do one real dispatch.
    static std::atomic<uint64_t> dispatchFrameId{0};
    static std::atomic<uint64_t> lastDispatchedFrame{0};

    // Device bind callbacks — set by keyboard/mouse modules before init
    static KeyboardBindCallback keyboardBind = nullptr;
    static PointerBindCallback pointerBind = nullptr;

    void setKeyboardBindCallback(KeyboardBindCallback cb)
    {
        keyboardBind = cb;
        // If seat already bound, invoke callback immediately for late registration
        if (seat && cb)
            cb(seat);
    }

    void setPointerBindCallback(PointerBindCallback cb)
    {
        pointerBind = cb;
        // If seat already bound, invoke callback immediately for late registration
        if (seat && cb)
            cb(seat);
    }

    // Single seat listener that handles both keyboard and pointer capabilities
    static void seatCapabilities(void* /*data*/, wl_seat* s, uint32_t caps)
    {
        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboardBind)
            keyboardBind(s);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && pointerBind)
            pointerBind(s);
    }

    static void seatName(void* /*data*/, wl_seat* /*seat*/, const char* /*name*/)
    {
    }

    static const wl_seat_listener sharedSeatListener = {
        .capabilities = seatCapabilities,
        .name = seatName,
    };

    static void registryGlobal(void* /*data*/, wl_registry* reg,
                               uint32_t name, const char* interface, uint32_t version)
    {
        if (strcmp(interface, wl_seat_interface.name) == 0)
        {
            if (seat)
                return;
            seat = (wl_seat*)wl_registry_bind(reg, name, &wl_seat_interface,
                                                version < 5 ? version : 5);
            wl_seat_add_listener(seat, &sharedSeatListener, nullptr);
            Logger::debug("Wayland: shared seat bound");
        }
        else if (strcmp(interface, wl_compositor_interface.name) == 0)
        {
            if (!compositor)
                compositor = (wl_compositor*)wl_registry_bind(reg, name, &wl_compositor_interface,
                                                              version < 4 ? version : 4);
        }
        else if (strcmp(interface, wl_subcompositor_interface.name) == 0)
        {
            if (!subcompositor)
                subcompositor = (wl_subcompositor*)wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
        }
        else if (strcmp(interface, wl_shm_interface.name) == 0)
        {
            if (!shm)
                shm = (wl_shm*)wl_registry_bind(reg, name, &wl_shm_interface, 1);
        }
    }

    static void registryGlobalRemove(void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/)
    {
    }

    static const wl_registry_listener registryListener = {
        .global = registryGlobal,
        .global_remove = registryGlobalRemove,
    };

    // ── Input-capture surface ────────────────────────────────────────────────

    static void destroyInputBuffer()
    {
        if (inputBuffer)
        {
            if (attachedInputBuffer == inputBuffer)
                attachedInputBuffer = nullptr;
            wl_buffer_destroy(inputBuffer);
            inputBuffer = nullptr;
        }
        if (inputPool)
        {
            wl_shm_pool_destroy(inputPool);
            inputPool = nullptr;
        }
        if (inputBufferData)
        {
            munmap(inputBufferData, inputBufferSize);
            inputBufferData = nullptr;
        }
        if (inputShmFd >= 0)
        {
            close(inputShmFd);
            inputShmFd = -1;
        }
        inputBufferSize = 0;
        inputBufferWidth = 0;
        inputBufferHeight = 0;
    }

    // A fully transparent ARGB buffer, sized to the hitbox. It exists only so
    // the surface is mapped (an unmapped surface receives no input); nothing is
    // ever drawn into it.
    static bool ensureInputBuffer(int width, int height)
    {
        if (inputBuffer && inputBufferWidth == width && inputBufferHeight == height)
            return true;

        const size_t size = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;

        char name[64];
        std::snprintf(name, sizeof(name), "/vkintox-input-%d", static_cast<int>(getpid()));
        const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0)
        {
            Logger::warn("Wayland: shm_open failed for the input buffer");
            return false;
        }
        shm_unlink(name);

        if (ftruncate(fd, static_cast<off_t>(size)) != 0)
        {
            close(fd);
            return false;
        }

        void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED)
        {
            close(fd);
            return false;
        }
        memset(data, 0, size);

        wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(size));
        wl_buffer* buffer = pool
            ? wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888)
            : nullptr;
        if (!buffer)
        {
            if (pool)
                wl_shm_pool_destroy(pool);
            munmap(data, size);
            close(fd);
            return false;
        }

        // swap only once the replacement is complete: tearing the old buffer
        // down first would leave the surface unmapped for an instant, and an
        // unmapped surface loses the pointer focus, which reads as a frozen
        // cursor until the user moves again.
        destroyInputBuffer();

        inputBuffer = buffer;
        inputPool = pool;
        inputBufferData = data;
        inputBufferSize = size;
        inputShmFd = fd;
        inputBufferWidth = width;
        inputBufferHeight = height;
        return true;
    }

    static void createInputSurface()
    {
        if (inputSurface || !compositor || !subcompositor || !shm)
            return;

        wl_surface* parent = getWaylandSurface();
        if (!parent)
            return;

        inputSurface = wl_compositor_create_surface(compositor);
        if (!inputSurface)
            return;

        inputSubsurface = wl_subcompositor_get_subsurface(subcompositor, inputSurface, parent);
        if (!inputSubsurface)
            return;

        // apply our commits on their own rather than waiting on the parent's
        wl_subsurface_set_desync(inputSubsurface);

        // start with an empty region: everything passes through until the
        // overlay publishes a hitbox.
        inputRegion = wl_compositor_create_region(compositor);
        wl_surface_set_input_region(inputSurface, inputRegion);
        wl_surface_commit(inputSurface);
        if (wl_display* display = getWaylandDisplay())
            wl_display_flush(display);

        Logger::info("Wayland: input capture surface created");
    }

    wl_surface* getWaylandInputSurface()
    {
        return inputSurface;
    }

    float getWaylandInputSurfaceX()
    {
        return inputSurfaceX;
    }

    float getWaylandInputSurfaceY()
    {
        return inputSurfaceY;
    }

    static int64_t steadyNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void noteWaylandWindowOperation()
    {
        // The release may be grabbed by the compositor and never reach us, so
        // this is a generous fallback rather than the primary end signal.
        windowOperationUntilMs.store(steadyNowMs() + 5000, std::memory_order_release);
    }

    void noteWaylandWindowOperationEnd()
    {
        windowOperationUntilMs.store(0, std::memory_order_release);
    }

    bool waylandWindowOperationActive()
    {
        const int64_t until = windowOperationUntilMs.load(std::memory_order_acquire);
        return until != 0 && steadyNowMs() < until;
    }

    void setWaylandInputSurfaceRects(const InputRect* rects, int count)
    {
        if (!inputSurface)
            return;

        if (waylandWindowOperationActive())
        {
            // A compositor move/resize owns the pointer. Empty the region so
            // the capture surface cannot take focus out of the drag.
            if (!inputSurfaceRects.empty())
            {
                inputSurfaceRects.clear();
                inputSurfaceX = 0.0f;
                inputSurfaceY = 0.0f;
                if (inputRegion)
                {
                    wl_region_destroy(inputRegion);
                    inputRegion = wl_compositor_create_region(compositor);
                }
                if (inputRegion)
                    wl_surface_set_input_region(inputSurface, inputRegion);
                wl_surface_commit(inputSurface);
                if (wl_display* display = getWaylandDisplay())
                    wl_display_flush(display);
            }
            return;
        }

        if (!inputBlockingEnabled())
        {
            // Blocking is off (or unsupported in this translation layer). Drop
            // the capture surface's region and buffer instead of leaving a
            // live subsurface over the game; that is what freezes/lags the
            // cursor on Sober.
            if (!inputSurfaceRects.empty() || inputBuffer)
            {
                inputSurfaceRects.clear();
                inputSurfaceX = 0.0f;
                inputSurfaceY = 0.0f;
                if (inputRegion)
                {
                    wl_region_destroy(inputRegion);
                    inputRegion = wl_compositor_create_region(compositor);
                }
                if (inputRegion)
                    wl_surface_set_input_region(inputSurface, inputRegion);
                wl_surface_attach(inputSurface, nullptr, 0, 0);
                attachedInputBuffer = nullptr;
                wl_surface_commit(inputSurface);
                if (wl_display* display = getWaylandDisplay())
                    wl_display_flush(display);
                destroyInputBuffer();
            }
            return;
        }

        std::vector<InputRect> valid;
        valid.reserve(count > 0 ? static_cast<size_t>(count) : 0);
        for (int i = 0; i < count; ++i)
        {
            if (rects[i].width > 0.0f && rects[i].height > 0.0f)
                valid.push_back(rects[i]);
        }

        // With no hitboxes there is nothing to block. Keeping the transparent
        // buffer attached leaves a live subsurface over the game, which stalls
        // Sober's WSI: the compositor stops sending frame callbacks and the
        // render thread parks in the driver on tab-out. Detach it until the
        // overlay comes back.
        if (valid.empty())
        {
            inputSurfaceX = 0.0f;
            inputSurfaceY = 0.0f;
            if (!inputSurfaceRects.empty() || attachedInputBuffer)
            {
                inputSurfaceRects.clear();
                if (inputRegion)
                {
                    wl_region_destroy(inputRegion);
                    inputRegion = wl_compositor_create_region(compositor);
                }
                if (inputRegion)
                    wl_surface_set_input_region(inputSurface, inputRegion);
                if (attachedInputBuffer)
                {
                    wl_surface_attach(inputSurface, nullptr, 0, 0);
                    attachedInputBuffer = nullptr;
                    Logger::debug("Wayland: capture surface detached (no overlay hitboxes)");
                }
                wl_surface_commit(inputSurface);
                if (wl_display* display = getWaylandDisplay())
                    wl_display_flush(display);
                destroyInputBuffer();
            }
            return;
        }

        // the overlay calls this every frame; only churn the compositor when the
        // hitbox set actually changes.
        if (valid == inputSurfaceRects)
            return;
        inputSurfaceRects = valid;

        // a region is immutable once handed to set_input_region, so rebuild it.
        if (inputRegion)
            wl_region_destroy(inputRegion);
        inputRegion = wl_compositor_create_region(compositor);
        if (!inputRegion)
            return;

        // the capture surface is one rectangle, so cover the bounding box of
        // every hitbox and add each one to the region. popups stick out past the
        // main window, and this is what keeps them from leaking to the game.
        float minX = valid[0].x, minY = valid[0].y;
        float maxX = valid[0].x + valid[0].width, maxY = valid[0].y + valid[0].height;
        for (const InputRect& r : valid)
        {
            minX = std::min(minX, r.x);
            minY = std::min(minY, r.y);
            maxX = std::max(maxX, r.x + r.width);
            maxY = std::max(maxY, r.y + r.height);
        }

        const int w = static_cast<int>(maxX - minX);
        const int h = static_cast<int>(maxY - minY);
        if (w <= 0 || h <= 0 || !ensureInputBuffer(w, h))
            return;

        const bool moved = inputSurfaceX != minX || inputSurfaceY != minY;
        inputSurfaceX = minX;
        inputSurfaceY = minY;

        for (const InputRect& r : valid)
        {
            wl_region_add(inputRegion,
                          static_cast<int>(r.x - minX), static_cast<int>(r.y - minY),
                          static_cast<int>(r.width), static_cast<int>(r.height));
        }
        if (moved)
            wl_subsurface_set_position(inputSubsurface, static_cast<int>(minX), static_cast<int>(minY));
        wl_surface_set_input_region(inputSurface, inputRegion);
        if (attachedInputBuffer != inputBuffer)
        {
            wl_surface_attach(inputSurface, inputBuffer, 0, 0);
            attachedInputBuffer = inputBuffer;
        }
        wl_surface_commit(inputSurface);
        if (wl_display* display = getWaylandDisplay())
            wl_display_flush(display);
    }

    wl_event_queue* getWaylandInputQueue()
    {
        return queue;
    }

    wl_seat* getWaylandSeat()
    {
        return seat;
    }

    bool initWaylandInputCommon()
    {
        if (commonInitialized)
            return seat != nullptr;

        wl_display* display = getWaylandDisplay();
        if (!display)
            return false;

        displayWrapper = (wl_display*)wl_proxy_create_wrapper(display);
        if (!displayWrapper)
            return false;

        queue = wl_display_create_queue(display);
        if (!queue)
        {
            wl_proxy_wrapper_destroy(displayWrapper);
            displayWrapper = nullptr;
            return false;
        }

        wl_proxy_set_queue((wl_proxy*)displayWrapper, queue);

        registry = wl_display_get_registry(displayWrapper);
        wl_registry_add_listener(registry, &registryListener, nullptr);

        // Roundtrip to discover globals (seat)
        wl_display_roundtrip_queue(display, queue);
        // Second roundtrip to get seat capabilities (keyboard + pointer)
        wl_display_roundtrip_queue(display, queue);

        createInputSurface();

        if (seat)
        {
            commonInitialized = true;
            Logger::info("Wayland: shared input resources initialized");
        }
        else
        {
            Logger::warn("Wayland: no seat found");
            if (registry)
            {
                wl_registry_destroy(registry);
                registry = nullptr;
            }
            if (queue)
            {
                wl_event_queue_destroy(queue);
                queue = nullptr;
            }
            if (displayWrapper)
            {
                wl_proxy_wrapper_destroy(displayWrapper);
                displayWrapper = nullptr;
            }
        }

        return seat != nullptr;
    }

    void beginWaylandInputFrame()
    {
        dispatchFrameId.fetch_add(1, std::memory_order_release);
    }

    void dispatchWaylandInputEvents()
    {
        // Skip if already dispatched this frame
        uint64_t currentFrame = dispatchFrameId.load(std::memory_order_acquire);
        if (lastDispatchedFrame.load(std::memory_order_acquire) == currentFrame)
            return;
        lastDispatchedFrame.store(currentFrame, std::memory_order_release);

        if (!queue)
            return;

        wl_display* display = getWaylandDisplay();
        if (!display)
            return;

        // drain our queue only; the socket is read by the game's event loop,
        // and taking the display read lock from here spun its runloop into a
        // freeze during compositor resizes
        wl_display_dispatch_queue_pending(display, queue);
    }

    void cleanupWaylandInputCommon()
    {
        destroyInputBuffer();
        if (inputRegion)
        {
            wl_region_destroy(inputRegion);
            inputRegion = nullptr;
        }
        if (inputSubsurface)
        {
            wl_subsurface_destroy(inputSubsurface);
            inputSubsurface = nullptr;
        }
        if (inputSurface)
        {
            wl_surface_destroy(inputSurface);
            inputSurface = nullptr;
        }
        if (shm)
        {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (subcompositor)
        {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
        }
        if (compositor)
        {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (seat)
        {
            wl_seat_destroy(seat);
            seat = nullptr;
        }
        if (registry)
        {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (queue)
        {
            wl_event_queue_destroy(queue);
            queue = nullptr;
        }
        if (displayWrapper)
        {
            wl_proxy_wrapper_destroy(displayWrapper);
            displayWrapper = nullptr;
        }

        keyboardBind = nullptr;
        pointerBind = nullptr;
        commonInitialized = false;
    }

} // namespace VKIntox
