// Special-uniform parity: sources are driven with fake input/overlay state so
// the test is deterministic and GPU-free. The real backend is covered by the
// X11 vkcube integration script.

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "effects/compiler/reshade_uniforms.hh"
#include "input/common/input_blocker.hh"
#include "input/common/mouse_input.hh"
#include "vendor/reshade/effect_module.hh"

namespace VKIntox
{
    static MouseState testMouse;
    static bool testOverlayOpen = false;
    static bool testOverlayActive = false;
    static bool testOverlayHovered = false;

    MouseState getMouseState() { return testMouse; }
    bool isKeyHeld(uint32_t) { return false; }
    bool isOverlayOpen() { return testOverlayOpen; }
    bool isOverlayActive() { return testOverlayActive; }
    bool isOverlayHovered() { return testOverlayHovered; }
}

namespace
{
    int failures = 0;

    void expect(bool condition, const char* label)
    {
        std::printf("    %-44s %s\n", label, condition ? "ok" : "FAIL");
        if (!condition)
            failures++;
    }

    reshadefx::annotation intAnnotation(const char* name, int32_t value)
    {
        reshadefx::annotation a{};
        a.name = name;
        a.type = {reshadefx::type::t_int, 1, 1};
        a.value.as_int[0] = value;
        return a;
    }

    reshadefx::annotation floatAnnotation(const char* name, float value)
    {
        reshadefx::annotation a{};
        a.name = name;
        a.type = {reshadefx::type::t_float, 1, 1};
        a.value.as_float[0] = value;
        return a;
    }

    reshadefx::annotation stringAnnotation(const char* name, const char* value)
    {
        reshadefx::annotation a{};
        a.name = name;
        a.type = {reshadefx::type::t_string, 1, 1};
        a.value.string_data = value;
        return a;
    }

    reshadefx::uniform_info uniform(reshadefx::type::datatype base, uint32_t rows, uint32_t cols,
                                    std::vector<reshadefx::annotation> annotations = {})
    {
        reshadefx::uniform_info info{};
        info.type = {base, rows, cols};
        info.offset = 0;
        info.size = rows * cols * 4;
        info.annotations = std::move(annotations);
        return info;
    }

    float getFloat(const std::array<uint8_t, 256>& bytes, uint32_t component = 0)
    {
        float value = 0.0f;
        std::memcpy(&value, bytes.data() + component * sizeof(float), sizeof(float));
        return value;
    }

    int32_t getInt(const std::array<uint8_t, 256>& bytes, uint32_t component = 0)
    {
        int32_t value = 0;
        std::memcpy(&value, bytes.data() + component * sizeof(int32_t), sizeof(int32_t));
        return value;
    }

    uint32_t getUInt(const std::array<uint8_t, 256>& bytes, uint32_t component = 0)
    {
        uint32_t value = 0;
        std::memcpy(&value, bytes.data() + component * sizeof(uint32_t), sizeof(uint32_t));
        return value;
    }

    bool getBool(const std::array<uint8_t, 256>& bytes, uint32_t component = 0)
    {
        return getUInt(bytes, component) != 0;
    }
}

int main()
{
    std::printf("\n1. pingpong defaults and vector write\n");
    {
        auto info = uniform(reshadefx::type::t_float, 2, 1,
                            {stringAnnotation("source", "pingpong")});
        VKIntox::PingPongUniform value(info);
        std::array<uint8_t, 256> bytes{};
        value.update(bytes.data());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        value.update(bytes.data());
        const float position = getFloat(bytes, 0);
        const float direction = getFloat(bytes, 1);
        expect(position > 0.0f && position <= 1.0f, "default max advances above zero");
        expect(direction == 1.0f, "default direction starts positive");
    }

    std::printf("\n2. random default range\n");
    {
        auto info = uniform(reshadefx::type::t_int, 1, 1,
                            {stringAnnotation("source", "random")});
        VKIntox::RandomUniform value(info);
        std::array<uint8_t, 256> bytes{};
        bool sawNonZero = false;
        for (int i = 0; i < 4; ++i)
        {
            value.update(bytes.data());
            sawNonZero = sawNonZero || getInt(bytes) != 0;
        }
        expect(sawNonZero, "omitted max does not pin the value to zero");
    }

    std::printf("\n3. framecount follows the declared type\n");
    {
        auto intInfo = uniform(reshadefx::type::t_int, 1, 1,
                               {stringAnnotation("source", "framecount")});
        VKIntox::FrameCountUniform intValue(intInfo);
        std::array<uint8_t, 256> bytes{};
        intValue.update(bytes.data());
        const int first = getInt(bytes);
        intValue.update(bytes.data());
        const int second = getInt(bytes);
        expect(first == 0 && second == 1, "int framecount increments");

        auto boolInfo = uniform(reshadefx::type::t_bool, 1, 1,
                                {stringAnnotation("source", "framecount")});
        VKIntox::FrameCountUniform boolValue(boolInfo);
        boolValue.update(bytes.data());
        const bool boolFirst = getBool(bytes);
        boolValue.update(bytes.data());
        const bool boolSecond = getBool(bytes);
        expect(boolFirst && !boolSecond, "bool framecount alternates");
    }

    std::printf("\n4. date, timer and scalar-to-vector writes\n");
    {
        auto dateInfo = uniform(reshadefx::type::t_int, 4, 1,
                                {stringAnnotation("source", "date")});
        VKIntox::DateUniform date(dateInfo);
        std::array<uint8_t, 256> bytes{};
        date.update(bytes.data());
        const int year = getInt(bytes, 0);
        const int month = getInt(bytes, 1);
        const int day = getInt(bytes, 2);
        const int seconds = getInt(bytes, 3);
        expect(year >= 2020 && month >= 1 && month <= 12 && day >= 1 && day <= 31,
               "date writes int4 fields");
        expect(seconds >= 0 && seconds < 86400, "date writes seconds");

        auto timerInfo = uniform(reshadefx::type::t_int, 1, 1,
                                 {stringAnnotation("source", "timer")});
        VKIntox::TimerUniform timer(timerInfo);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        timer.update(bytes.data());
        expect(getInt(bytes) > 0, "timer converts milliseconds to int");
    }

    std::printf("\n5. mouse point, delta, button and wheel\n");
    {
        VKIntox::testMouse = {};
        VKIntox::testMouse.x = 123;
        VKIntox::testMouse.y = 456;
        VKIntox::testMouse.deltaX = 7;
        VKIntox::testMouse.deltaY = -8;

        auto pointInfo = uniform(reshadefx::type::t_float, 2, 1,
                                 {stringAnnotation("source", "mousepoint")});
        VKIntox::MousePointUniform point(pointInfo);
        std::array<uint8_t, 256> bytes{};
        point.update(bytes.data());
        expect(getFloat(bytes, 0) == 123.0f && getFloat(bytes, 1) == 456.0f,
               "mousepoint writes screen position");

        auto deltaInfo = uniform(reshadefx::type::t_float, 2, 1,
                                 {stringAnnotation("source", "mousedelta")});
        VKIntox::MouseDeltaUniform delta(deltaInfo);
        delta.update(bytes.data());
        expect(getFloat(bytes, 0) == 7.0f && getFloat(bytes, 1) == -8.0f,
               "mousedelta writes per-frame movement");

        auto buttonInfo = uniform(reshadefx::type::t_bool, 1, 1,
                                  {stringAnnotation("source", "mousebutton"),
                                   intAnnotation("keycode", 0),
                                   stringAnnotation("mode", "press")});
        VKIntox::MouseButtonUniform button(buttonInfo);
        VKIntox::testMouse.leftButton = true;
        button.update(bytes.data());
        const bool pressEdge = getBool(bytes);
        button.update(bytes.data());
        const bool pressHeld = getBool(bytes);
        expect(pressEdge && !pressHeld, "mousebutton press edge");

        auto wheelInfo = uniform(reshadefx::type::t_float, 2, 1,
                                 {stringAnnotation("source", "mousewheel"),
                                  floatAnnotation("min", 0.0f),
                                  floatAnnotation("max", 10.0f)});
        wheelInfo.has_initializer_value = true;
        wheelInfo.initializer_value.as_float[0] = 1.0f;
        VKIntox::MouseWheelUniform wheel(wheelInfo);
        VKIntox::testMouse.scrollDelta = 2.0f;
        wheel.update(bytes.data());
        expect(getFloat(bytes, 0) == 3.0f && getFloat(bytes, 1) == 2.0f,
               "mousewheel accumulates and reports delta");
        VKIntox::testMouse.scrollDelta = 0.0f;
        wheel.update(bytes.data());
        expect(getFloat(bytes, 0) == 3.0f && getFloat(bytes, 1) == 0.0f,
               "mousewheel delta clears next frame");
    }

    std::printf("\n6. overlay state sources\n");
    {
        VKIntox::testOverlayOpen = true;
        VKIntox::testOverlayActive = true;
        VKIntox::testOverlayHovered = true;
        std::array<uint8_t, 256> bytes{};

        auto openInfo = uniform(reshadefx::type::t_bool, 1, 1,
                                {stringAnnotation("source", "overlay_open")});
        VKIntox::OverlayOpenUniform open(openInfo);
        open.update(bytes.data());
        expect(getBool(bytes), "overlay_open follows overlay state");

        auto activeInfo = uniform(reshadefx::type::t_bool, 1, 1,
                                  {stringAnnotation("source", "overlay_active")});
        VKIntox::OverlayActiveUniform active(activeInfo);
        active.update(bytes.data());
        expect(getBool(bytes), "overlay_active follows overlay state");

        auto hoveredInfo = uniform(reshadefx::type::t_bool, 1, 1,
                                   {stringAnnotation("source", "overlay_hovered")});
        VKIntox::OverlayHoveredUniform hovered(hoveredInfo);
        hovered.update(bytes.data());
        expect(getBool(bytes), "overlay_hovered follows overlay state");

        VKIntox::testOverlayOpen = false;
        VKIntox::testOverlayActive = false;
        VKIntox::testOverlayHovered = false;
        open.update(bytes.data());
        expect(!getBool(bytes), "overlay_open clears");
        active.update(bytes.data());
        expect(!getBool(bytes), "overlay_active clears");
        hovered.update(bytes.data());
        expect(!getBool(bytes), "overlay_hovered clears");
    }

    std::printf("\n%s\n", failures == 0 ? "ALL PASS" : "FAILURES PRESENT");
    return failures == 0 ? 0 : 1;
}
