#ifndef RESHADE_UNIFORMS_HPP_INCLUDED
#define RESHADE_UNIFORMS_HPP_INCLUDED
#include <vector>
#include <fstream>
#include <string>
#include <iostream>
#include <chrono>
#include <memory>

#include "render/device/vulkan_include.hh"

#include "vendor/reshade/effect_module.hh"

namespace VKIntox
{
    void enumerateReshadeUniforms(reshadefx::module module);

    class ReshadeUniform
    {
    public:
        void virtual update(void* mappedBuffer) = 0;
        virtual ~ReshadeUniform(){};

    protected:
        // Writes values using the uniform's declared type. ReShade sources can
        // be declared as float, int, uint, bool, or a vector of any of those.
        void initUniform(const reshadefx::uniform_info& uniformInfo);
        void writeValues(void* mappedBuffer, const double* values, uint32_t count) const;
        void writeBool(void* mappedBuffer, bool value) const;

        uint32_t offset = 0;
        uint32_t size = 0;
        reshadefx::type type{};
        uint32_t components = 1;
    };

    std::vector<std::shared_ptr<ReshadeUniform>> createReshadeUniforms(reshadefx::module module);

    class FrameTimeUniform : public ReshadeUniform
    {
    public:
        FrameTimeUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~FrameTimeUniform();

    private:
        std::chrono::time_point<std::chrono::high_resolution_clock> lastFrame;
    };

    class FrameCountUniform : public ReshadeUniform
    {
    public:
        FrameCountUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~FrameCountUniform();

    private:
        int32_t count = 0;
    };

    class DateUniform : public ReshadeUniform
    {
    public:
        DateUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~DateUniform();
    };

    class TimerUniform : public ReshadeUniform
    {
    public:
        TimerUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~TimerUniform();

    private:
        std::chrono::time_point<std::chrono::high_resolution_clock> start;
    };

    class PingPongUniform : public ReshadeUniform
    {
    public:
        PingPongUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~PingPongUniform();

    private:
        std::chrono::time_point<std::chrono::high_resolution_clock> lastFrame;

        float min             = 0.0f;
        float max             = 1.0f;
        float stepMin         = 0.0f;
        float stepMax         = 1.0f;
        float smoothing       = 0.0f;
        float currentValue[2] = {0.0f, 1.0f};
    };

    class RandomUniform : public ReshadeUniform
    {
    public:
        RandomUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~RandomUniform();

    private:
        int max = 0x7FFFFFFF;
        int min = 0;
    };

    // exported so the key uniform test can construct real instances against
    // the layer's live key state
    class __attribute__((visibility("default"))) KeyUniform : public ReshadeUniform
    {
    public:
        KeyUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~KeyUniform();

    private:
        enum class Mode { hold, press, toggle };

        // Windows virtual-key code the effect asked for, plus up to two X11
        // keysyms covering both sides of the generic modifier VKs
        uint32_t keysymA = 0;
        uint32_t keysymB = 0;
        Mode mode = Mode::hold;
        bool invert = false;

        // press/toggle edge tracking across frames
        bool lastDown = false;
        bool toggleState = false;
    };

    class MouseButtonUniform : public ReshadeUniform
    {
    public:
        MouseButtonUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~MouseButtonUniform();

    private:
        enum class Mode { hold, press, toggle };
        uint32_t button = 0;
        Mode mode = Mode::hold;
        bool lastDown = false;
        bool toggleState = false;
    };

    class MousePointUniform : public ReshadeUniform
    {
    public:
        MousePointUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~MousePointUniform();
    };

    class MouseDeltaUniform : public ReshadeUniform
    {
    public:
        MouseDeltaUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~MouseDeltaUniform();
    };

    class MouseWheelUniform : public ReshadeUniform
    {
    public:
        MouseWheelUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~MouseWheelUniform();

    private:
        float min = 0.0f;
        float max = 0.0f;
        float step = 1.0f;
        float current = 0.0f;
    };

    class OverlayOpenUniform : public ReshadeUniform
    {
    public:
        OverlayOpenUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~OverlayOpenUniform();
    };

    class OverlayActiveUniform : public ReshadeUniform
    {
    public:
        OverlayActiveUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~OverlayActiveUniform();
    };

    class OverlayHoveredUniform : public ReshadeUniform
    {
    public:
        OverlayHoveredUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        virtual ~OverlayHoveredUniform();
    };

    class DepthUniform : public ReshadeUniform
    {
    public:
        DepthUniform(reshadefx::uniform_info uniformInfo);
        void virtual update(void* mappedBuffer) override;
        void setDepthAvailable(bool available) { depthAvailable = available; }
        virtual ~DepthUniform();

    private:
        bool depthAvailable = false;
    };
} // namespace VKIntox

#endif // RESHADE_UNIFORMS_HPP_INCLUDED
