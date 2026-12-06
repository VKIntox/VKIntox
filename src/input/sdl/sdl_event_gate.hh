#pragma once

namespace VKIntox
{
    // SDL3 reads input from raw/window-system paths our grabs cannot see, so
    // Roseline drops it in the game's event queue instead.
    enum class SdlInputKind
    {
        Keyboard,
        Pointer,
    };

    // blockNow answers whether the overlay owns that kind of input. Re-installs
    // if the game replaced the filter; false when SDL3 has no video session.
    bool sdlEventGateInstall(bool (*blockNow)(SdlInputKind));
} // namespace VKIntox
