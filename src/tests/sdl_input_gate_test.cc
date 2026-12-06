// SDL3 input gating, against a real SDL3 video session and the layer's real
// blocker: with the pointer over an overlay hitbox the game's SDL queue must
// not receive keys, buttons or wheel, and everything outside passes through.
//
// It synthesises real input, so it only runs with VKINTOX_X11_INPUT_TEST=1;
// otherwise, or without SDL3, it reports SKIP (exit 77).
//
// usage: vkintox-sdl-input-gate-tests <path to libvkintox.so>

#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <unistd.h>

namespace
{
    union Event { uint32_t type; uint8_t padding[128]; };
    struct Counts { int keyDown = 0, keyUp = 0, buttonDown = 0, buttonUp = 0, wheel = 0; };

    bool (*pollEvent)(Event*) = nullptr;
    int gameFilterCalls = 0;
    bool gameFilter(void*, Event*) { ++gameFilterCalls; return true; }
    int failures = 0;

    Counts drain()
    {
        Counts c;
        Event e{};
        for (int i = 0; i < 20; ++i)
        {
            while (pollEvent(&e))
            {
                if (e.type == 0x300) ++c.keyDown;
                if (e.type == 0x301) ++c.keyUp;
                if (e.type == 0x401) ++c.buttonDown;
                if (e.type == 0x402) ++c.buttonUp;
                if (e.type == 0x403) ++c.wheel;
            }
            usleep(10000);
        }
        return c;
    }

    void expect(bool ok, const char* what)
    {
        printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failures;
    }
}

int main(int argc, char** argv)
{
    if (!getenv("VKINTOX_X11_INPUT_TEST"))
    {
        printf("skipped: set VKINTOX_X11_INPUT_TEST=1 to run (it synthesises real input)\n");
        return 77;
    }
    setenv("SDL_VIDEO_DRIVER", "x11", 1);
    setenv("VKINTOX_ROSELINE", "1", 1);
    void* sdl = dlopen("libSDL3.so.0", RTLD_NOW);
    Display* probe = XOpenDisplay(nullptr);
    if (!sdl || !probe)
    {
        printf("skipped: no SDL3 or no X display\n");
        return 77;
    }
    void* lib = dlopen(argc > 1 ? argv[1] : "build/src/libvkintox.so", RTLD_NOW);
    if (!lib) { printf("dlopen failed: %s\n", dlerror()); return 1; }

    auto init      = (bool (*)(uint32_t)) dlsym(sdl, "SDL_Init");
    auto create    = (void* (*)(const char*, int, int, uint64_t)) dlsym(sdl, "SDL_CreateWindow");
    auto position  = (bool (*)(void*, int*, int*)) dlsym(sdl, "SDL_GetWindowPosition");
    auto props     = (uint32_t (*)(void*)) dlsym(sdl, "SDL_GetWindowProperties");
    auto number    = (int64_t (*)(uint32_t, const char*, int64_t)) dlsym(sdl, "SDL_GetNumberProperty");
    auto setFilter = (void (*)(bool (*)(void*, Event*), void*)) dlsym(sdl, "SDL_SetEventFilter");
    pollEvent      = (bool (*)(Event*)) dlsym(sdl, "SDL_PollEvent");

    auto initBlocker = (void (*)(bool)) dlsym(lib, "_ZN7VKIntox16initInputBlockerEb");
    auto setWindow   = (bool (*)(uint64_t, unsigned long)) dlsym(lib, "_ZN7VKIntox12setX11WindowEmm");
    auto setRects    = (void (*)(const void*, int)) dlsym(lib, "_ZN7VKIntox13setInputRectsEPKNS_9InputRectEi");
    auto setBlocked  = (void (*)(bool)) dlsym(lib, "_ZN7VKIntox15setInputBlockedEb");
    auto interactive = (void (*)(bool)) dlsym(lib, "_ZN7VKIntox19setInputInteractiveEb");
    auto pointer     = (void (*)(float, float)) dlsym(lib, "_ZN7VKIntox21updatePointerPositionEff");
    if (!init || !create || !initBlocker || !setWindow || !setRects || !setBlocked || !interactive || !pointer)
    {
        printf("missing symbols\n");
        return 1;
    }

    if (!init(0x20)) { printf("skipped: SDL video unavailable\n"); return 77; }
    void* window = create("vkintox sdl gate", 400, 300, 0);
    if (!window) { printf("skipped: no SDL window\n"); return 77; }
    setFilter(&gameFilter, nullptr); // a filter the game already had
    drain();
    const unsigned long xid = number(props(window), "SDL.window.x11.window", 0);
    int wx = 0, wy = 0;
    Window child = 0;
    XTranslateCoordinates(probe, xid, DefaultRootWindow(probe), 0, 0, &wx, &wy, &child);
    (void) position;

    setWindow(1, xid);
    initBlocker(true);
    struct { float x, y, w, h; } rect{0, 0, 150, 150};
    setRects(&rect, 1);
    setBlocked(true);
    interactive(false);
    XSetInputFocus(probe, xid, RevertToParent, CurrentTime);

    const auto moveTo = [&](int x, int y) {
        XTestFakeMotionEvent(probe, 0, wx + x, wy + y, CurrentTime);
        XSync(probe, False);
        pointer(x, y);
        drain();
    };
    const KeyCode w = XKeysymToKeycode(probe, XK_w);
    const auto key = [&](bool down) { XTestFakeKeyEvent(probe, w, down, 0); XSync(probe, False); };
    const auto button = [&](unsigned b, bool down) { XTestFakeButtonEvent(probe, b, down, 0); XSync(probe, False); };
    const auto tap = [&] {
        key(true); key(false);
        button(1, true); button(1, false);
        button(4, true); button(4, false);
        return drain();
    };

    printf("pointer outside the overlay\n");
    moveTo(300, 200);
    gameFilterCalls = 0;
    Counts c = tap();
    expect(c.keyDown == 1 && c.keyUp == 1, "keys reach the game");
    expect(c.buttonDown == 1 && c.buttonUp == 1, "clicks reach the game");
    expect(c.wheel >= 1, "wheel reaches the game");
    expect(gameFilterCalls > 0, "the game's own filter still runs");

    printf("pointer over the overlay\n");
    moveTo(50, 50);
    c = tap();
    expect(c.keyDown == 0, "key presses are withheld");
    expect(c.buttonDown == 0 && c.buttonUp == 0, "clicks are withheld");
    expect(c.wheel == 0, "wheel is withheld");

    printf("pointer outside with the shell open\n");
    interactive(true);
    moveTo(300, 200);
    c = tap();
    expect(c.keyDown == 0, "keys stay with the shell");
    expect(c.buttonDown == 1 && c.buttonUp == 1, "clicks still reach the game");

    printf("key held in the game while the pointer moves onto the overlay\n");
    interactive(false);
    moveTo(300, 200);
    key(true);
    drain();
    moveTo(50, 50);
    key(false);
    c = drain();
    expect(c.keyUp == 1, "its release still reaches the game");

    printf("overlay closed\n");
    interactive(false);
    setBlocked(false);
    setRects(nullptr, 0);
    c = tap();
    expect(c.keyDown == 1 && c.buttonDown == 1, "everything reaches the game again");

    printf("%s\n", failures ? "FAILURES PRESENT" : "ALL PASS");
    return failures ? 1 : 0;
}
