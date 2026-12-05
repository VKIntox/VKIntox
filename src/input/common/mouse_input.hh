#ifndef MOUSE_INPUT_HPP_INCLUDED
#define MOUSE_INPUT_HPP_INCLUDED

#include <cstdint>

namespace VKIntox
{
    struct MouseState
    {
        int x = 0;
        int y = 0;
        int deltaX = 0;
        int deltaY = 0;
        bool leftButton = false;
        bool rightButton = false;
        bool middleButton = false;
        float scrollDelta = 0.0f;  // Positive = up, negative = down
    };

    // Samples the backend once per present. The overlay and effect uniforms
    // read that one snapshot, so neither can consume the other's wheel delta.
    void beginMouseInputFrame();
    MouseState getMouseState();

} // namespace VKIntox

#endif // MOUSE_INPUT_HPP_INCLUDED
