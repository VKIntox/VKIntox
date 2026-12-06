#include "input/sdl/sdl_event_gate.hh"

#include "util/logger.hh"

#include <atomic>
#include <cstdint>
#include <dlfcn.h>
#include <mutex>
#include <unordered_set>

namespace VKIntox
{
    namespace
    {
        // The slice of SDL3's stable event ABI the gate needs. SDL is only ever
        // taken from the running process, so there is no build dependency.
        constexpr uint32_t sdlInitVideo       = 0x20;
        constexpr uint32_t sdlKeyDown         = 0x300;
        constexpr uint32_t sdlKeyUp           = 0x301;
        constexpr uint32_t sdlTextEditing     = 0x302;
        constexpr uint32_t sdlTextInput       = 0x303;
        constexpr uint32_t sdlMouseMotion     = 0x400;
        constexpr uint32_t sdlMouseButtonDown = 0x401;
        constexpr uint32_t sdlMouseButtonUp   = 0x402;
        constexpr uint32_t sdlMouseWheel      = 0x403;

        struct SdlEventHeader
        {
            uint32_t type;
            uint32_t reserved;
            uint64_t timestamp;
            uint32_t windowId;
            uint32_t which;
        };
        struct SdlKeyEvent
        {
            SdlEventHeader header;
            uint32_t scancode;
        };
        struct SdlButtonEvent
        {
            SdlEventHeader header;
            uint8_t button;
        };

        using EventFilter = bool (*)(void*, void*);
        using WasInitFn   = uint32_t (*)(uint32_t);
        using GetFilterFn = bool (*)(EventFilter*, void**);
        using SetFilterFn = void (*)(EventFilter, void*);

        std::atomic<bool (*)(SdlInputKind)> g_blockNow{nullptr};
        std::atomic<EventFilter> g_gameFilter{nullptr};
        std::atomic<void*> g_gameUserdata{nullptr};

        // ownership is decided at the press and kept until the release, so the
        // game never sees half of a click or is left holding a key. SDL may
        // call the filter from any thread, so the sets are locked.
        std::mutex g_stateMutex;
        std::unordered_set<uint32_t> g_keysWithheld;
        std::unordered_set<uint32_t> g_buttonsWithheld;
        std::unordered_set<uint32_t> g_buttonsInGame;

        bool gameShouldSee(const void* event)
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            const auto* header = static_cast<const SdlEventHeader*>(event);
            const auto blockNow = g_blockNow.load(std::memory_order_acquire);
            const auto blocking = [&](SdlInputKind kind) { return blockNow && blockNow(kind); };

            switch (header->type)
            {
                case sdlKeyDown:
                {
                    const uint32_t key = static_cast<const SdlKeyEvent*>(event)->scancode;
                    if (blocking(SdlInputKind::Keyboard))
                    {
                        g_keysWithheld.insert(key);
                        return false;
                    }
                    g_keysWithheld.erase(key);
                    return true;
                }
                case sdlKeyUp:
                    // a release the game never saw pressed is harmless, and
                    // dropping a real one would leave the key stuck
                    g_keysWithheld.erase(static_cast<const SdlKeyEvent*>(event)->scancode);
                    return true;
                case sdlTextEditing:
                case sdlTextInput:
                    return !blocking(SdlInputKind::Keyboard);
                case sdlMouseWheel:
                    return !blocking(SdlInputKind::Pointer);
                case sdlMouseButtonDown:
                {
                    const uint32_t button = static_cast<const SdlButtonEvent*>(event)->button;
                    if (blocking(SdlInputKind::Pointer))
                    {
                        g_buttonsWithheld.insert(button);
                        return false;
                    }
                    g_buttonsInGame.insert(button);
                    return true;
                }
                case sdlMouseButtonUp:
                {
                    const uint32_t button = static_cast<const SdlButtonEvent*>(event)->button;
                    g_buttonsInGame.erase(button);
                    return g_buttonsWithheld.erase(button) == 0;
                }
                case sdlMouseMotion:
                    // a drag that started in the game (camera) stays the game's
                    if (!g_buttonsInGame.empty())
                        return true;
                    return g_buttonsWithheld.empty() && !blocking(SdlInputKind::Pointer);
                default:
                    return true;
            }
        }

        bool gateFilter(void*, void* event)
        {
            if (!gameShouldSee(event))
                return false;
            const EventFilter next = g_gameFilter.load(std::memory_order_acquire);
            return !next || next(g_gameUserdata.load(std::memory_order_acquire), event);
        }
    } // namespace

    bool sdlEventGateInstall(bool (*blockNow)(SdlInputKind))
    {
        static std::mutex mutex;
        std::lock_guard<std::mutex> lock(mutex);
        static WasInitFn wasInit = nullptr;
        static GetFilterFn getFilter = nullptr;
        static SetFilterFn setFilter = nullptr;

        if (!setFilter)
        {
            void* sdl = dlopen("libSDL3.so.0", RTLD_NOLOAD | RTLD_LAZY);
            if (!sdl)
                return false;
            wasInit = reinterpret_cast<WasInitFn>(dlsym(sdl, "SDL_WasInit"));
            getFilter = reinterpret_cast<GetFilterFn>(dlsym(sdl, "SDL_GetEventFilter"));
            const auto set = reinterpret_cast<SetFilterFn>(dlsym(sdl, "SDL_SetEventFilter"));
            if (!wasInit || !getFilter || !set)
                return false;
            setFilter = set;
        }

        // SDL loaded only for gamepads or audio is not where input comes from
        if ((wasInit(sdlInitVideo) & sdlInitVideo) == 0)
            return false;

        g_blockNow.store(blockNow, std::memory_order_release);

        EventFilter current = nullptr;
        void* userdata = nullptr;
        getFilter(&current, &userdata);
        if (current != &gateFilter)
        {
            g_gameFilter.store(current, std::memory_order_release);
            g_gameUserdata.store(userdata, std::memory_order_release);
            setFilter(&gateFilter, nullptr);
            Logger::info("input blocking: gating the game's SDL3 event queue");
        }
        return true;
    }
} // namespace VKIntox
