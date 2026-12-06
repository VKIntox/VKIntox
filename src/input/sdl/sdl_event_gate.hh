#pragma once

namespace VKIntox
{
    // Input gate for games that read input through SDL3 (Roseline's Rosemary
    // runner among them). SDL takes keys and buttons from XInput2 raw events or
    // its own Wayland listeners, which no grab or shield window of ours can
    // intercept, so events are dropped inside the game's SDL queue instead.
    //
    // blockNow answers "does the overlay own input right now". Safe to call
    // every frame: it re-installs if the game replaced the filter. Returns
    // false when the process has no SDL3 video session.
    bool sdlEventGateInstall(bool (*blockNow)());
} // namespace VKIntox
