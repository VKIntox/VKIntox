#include "effects/runtime/effect_reshade.hh"

#include <cstring>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cassert>

#include <set>
#include <algorithm>
#include <filesystem>
#include <functional>
#include <unordered_map>

#include "render/resources/image_view.hh"
#include "util/c_resource.hh"
#include "render/device/vk_handle.hh"
#include "render/resources/descriptor_set.hh"
#include "render/resources/buffer.hh"
#include "render/pipeline/renderpass.hh"
#include "render/pipeline/graphics_pipeline.hh"
#include "render/pipeline/framebuffer.hh"
#include "render/pipeline/shader.hh"
#include "render/resources/sampler.hh"
#include "render/resources/image.hh"
#include "render/resources/format.hh"
#include "config/config_serializer.hh"
#include "config/settings_manager.hh"
#include "vendor/reshade/reshade_depth_macros.hh"
#include "effects/compiler/compile_cache.hh"

#include "util/util.hh"

#include "vendor/stb/stb_image.h"
#include "vendor/stb/stb_image_dds.h"
#include "vendor/stb/stb_image_resize.h"

namespace VKIntox
{
    namespace
    {
        // stb returns a malloc'd buffer that only stbi_image_free may release.
        // The decode below sits between the load and the upload with several
        // exits, so owning the buffer is what stops a new early return from
        // leaking a decoded image. A deleter struct rather than a bare function
        // pointer because unique_ptr cannot default-construct with the latter,
        // and the pixels handle has to exist before the load is attempted.
        struct StbiDeleter
        {
            void operator()(void* pixels) const noexcept
            {
                stbi_image_free(pixels);
            }
        };

        using StbiImage = std::unique_ptr<stbi_uc, StbiDeleter>;

        uint64_t formatBytesPerPixel(VkFormat format)
        {
            switch (format)
            {
            case VK_FORMAT_R8_UNORM:
            case VK_FORMAT_R8_SNORM:
            case VK_FORMAT_R8_UINT:
            case VK_FORMAT_R8_SINT:
                return 1;
            case VK_FORMAT_R8G8_UNORM:
            case VK_FORMAT_R8G8_SNORM:
            case VK_FORMAT_R8G8_UINT:
            case VK_FORMAT_R8G8_SINT:
            case VK_FORMAT_R16_UNORM:
            case VK_FORMAT_R16_SNORM:
            case VK_FORMAT_R16_UINT:
            case VK_FORMAT_R16_SINT:
            case VK_FORMAT_R16_SFLOAT:
                return 2;
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SNORM:
            case VK_FORMAT_R8G8B8A8_UINT:
            case VK_FORMAT_R8G8B8A8_SINT:
            case VK_FORMAT_R8G8B8A8_SRGB:
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            case VK_FORMAT_R16G16_UNORM:
            case VK_FORMAT_R16G16_SNORM:
            case VK_FORMAT_R16G16_UINT:
            case VK_FORMAT_R16G16_SINT:
            case VK_FORMAT_R16G16_SFLOAT:
            case VK_FORMAT_R32_UINT:
            case VK_FORMAT_R32_SINT:
            case VK_FORMAT_R32_SFLOAT:
                return 4;
            case VK_FORMAT_R16G16B16A16_UNORM:
            case VK_FORMAT_R16G16B16A16_SNORM:
            case VK_FORMAT_R16G16B16A16_UINT:
            case VK_FORMAT_R16G16B16A16_SINT:
            case VK_FORMAT_R16G16B16A16_SFLOAT:
            case VK_FORMAT_R32G32_UINT:
            case VK_FORMAT_R32G32_SINT:
            case VK_FORMAT_R32G32_SFLOAT:
                return 8;
            case VK_FORMAT_R32G32B32A32_UINT:
            case VK_FORMAT_R32G32B32A32_SINT:
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                return 16;
            default:
                // assume the widest target for unknown formats
                return 16;
            }
        }

        uint64_t deviceLocalEffectBudgetBytes(LogicalDevice* logicalDevice)
        {
            if (!logicalDevice)
                return 0;

            VkPhysicalDeviceMemoryProperties props{};
            logicalDevice->vki.GetPhysicalDeviceMemoryProperties(logicalDevice->physicalDevice, &props);
            uint64_t total = 0;
            for (uint32_t i = 0; i < props.memoryHeapCount; ++i)
            {
                if (props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    total += props.memoryHeaps[i].size;
            }

            // a quarter of vram, leaving room for the game and mako
            uint64_t budget = total / 4;
            budget = std::clamp<uint64_t>(budget, 256ull * 1024 * 1024, 2048ull * 1024 * 1024);
            return budget;
        }

        bool hasFatalCompilerDiagnostics(const std::string& diagnostics)
        {
            return diagnostics.find(" error ") != std::string::npos ||
                   diagnostics.find(": error ") != std::string::npos ||
                   diagnostics.find("error X") != std::string::npos ||
                   diagnostics.find("preprocessor error:") != std::string::npos;
        }

        // ReShade's effect ABI reports the back-buffer format as a
        // reshadefx::texture_format value, not a Vulkan format.
        uint32_t reshadeColorFormat(VkFormat format)
        {
            switch (format)
            {
                case VK_FORMAT_R8_UNORM: return static_cast<uint32_t>(reshadefx::texture_format::r8);
                case VK_FORMAT_R16_UNORM: return static_cast<uint32_t>(reshadefx::texture_format::r16);
                case VK_FORMAT_R16_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::r16f);
                case VK_FORMAT_R32_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::r32f);
                case VK_FORMAT_R32_SINT: return static_cast<uint32_t>(reshadefx::texture_format::r32i);
                case VK_FORMAT_R8G8_UNORM: return static_cast<uint32_t>(reshadefx::texture_format::rg8);
                case VK_FORMAT_R16G16_UNORM: return static_cast<uint32_t>(reshadefx::texture_format::rg16);
                case VK_FORMAT_R16G16_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::rg16f);
                case VK_FORMAT_R32G32_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::rg32f);
                case VK_FORMAT_R8G8B8A8_UNORM:
                case VK_FORMAT_R8G8B8A8_SRGB:
                case VK_FORMAT_B8G8R8A8_UNORM:
                case VK_FORMAT_B8G8R8A8_SRGB: return static_cast<uint32_t>(reshadefx::texture_format::rgba8);
                case VK_FORMAT_R16G16B16A16_UNORM: return static_cast<uint32_t>(reshadefx::texture_format::rgba16);
                case VK_FORMAT_R16G16B16A16_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::rgba16f);
                case VK_FORMAT_R32G32B32A32_SFLOAT: return static_cast<uint32_t>(reshadefx::texture_format::rgba32f);
                case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return static_cast<uint32_t>(reshadefx::texture_format::rgb10a2);
                case VK_FORMAT_R32_UINT: return static_cast<uint32_t>(reshadefx::texture_format::r32u);
                default: return static_cast<uint32_t>(reshadefx::texture_format::unknown);
            }
        }

        // Values match reshade_api_format.hpp's color_space enum.
        uint32_t reshadeColorSpace(VkColorSpaceKHR colorSpace)
        {
            switch (colorSpace)
            {
                case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return 1;
                case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return 2;
                case VK_COLOR_SPACE_HDR10_ST2084_EXT: return 3;
                case VK_COLOR_SPACE_HDR10_HLG_EXT: return 4;
                default: return 0;
            }
        }

        uint32_t applicationHash()
        {
            std::error_code ec;
            const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
            const std::string stem = ec ? std::string{} : exe.stem().string();
            return static_cast<uint32_t>(std::hash<std::string>{}(stem));
        }

        struct RuntimeCodegenPolicy
        {
            bool useLocalSizeId = true;
            bool useUniformSpecConstants = true;
            bool emitDebugInfo = true;
            bool disableComputePipelineOptimization = false;
        };

        bool getLocalSizeIdEnabledOverride(bool& hasOverride, bool defaultValue)
        {
            hasOverride = false;
            const char* value = std::getenv("VKINTOX_ENABLE_LOCAL_SIZE_ID");
            if (value == nullptr || *value == '\0')
                return defaultValue;

            hasOverride = true;
            if (value[0] == '0')
                return false;
            if (value[0] == '1')
                return true;

            Logger::warn(std::string("Invalid VKINTOX_ENABLE_LOCAL_SIZE_ID value '") + value +
                         "'. Expected 0 or 1.");
            return defaultValue;
        }

        RuntimeCodegenPolicy selectRuntimeCodegenPolicy(const LogicalDevice* logicalDevice, bool bakedUniformCodegen)
        {
            RuntimeCodegenPolicy policy;
            const bool isNvidiaGpu = (logicalDevice != nullptr) && logicalDevice->isNvidiaGpu;
            policy.useUniformSpecConstants = !isNvidiaGpu;
            policy.emitDebugInfo = !isNvidiaGpu;
            policy.disableComputePipelineOptimization = isNvidiaGpu;

            const char* overrideValue = std::getenv("VKINTOX_UNIFORM_SPEC_CONSTANTS");
            if (overrideValue && *overrideValue)
            {
                if (overrideValue[0] == '1')
                    policy.useUniformSpecConstants = true;
                else if (overrideValue[0] == '0')
                    policy.useUniformSpecConstants = false;
                else
                    Logger::warn(std::string("Invalid VKINTOX_UNIFORM_SPEC_CONSTANTS value '") + overrideValue +
                                 "'. Expected 0 or 1.");
            }

            policy.useUniformSpecConstants = policy.useUniformSpecConstants && bakedUniformCodegen;

            bool hasLocalSizeIdOverride = false;
            policy.useLocalSizeId = getLocalSizeIdEnabledOverride(hasLocalSizeIdOverride, !isNvidiaGpu);
            return policy;
        }

        bool hasSourceAnnotation(const reshadefx::uniform_info& uniform)
        {
            return std::any_of(uniform.annotations.begin(), uniform.annotations.end(), [](const auto& a) {
                return a.name == "source";
            });
        }

        bool isReshadeUniformLogEnabled()
        {            static const bool enabled = [] {
                const char* value = std::getenv("VKINTOX_DEBUG_LOG_RESHADE_UI_UNIFORMS");
                return value != nullptr && value[0] != '\0' && value[0] != '0';
            }();
            return enabled;
        }

        bool shouldLogReshadeUiUniform(const std::string& effectName, const std::string& uniformName)
        {
            if (!isReshadeUniformLogEnabled() || effectName != "DisplayDepth")
                return false;

            return uniformName == "fUIFarPlane"
                || uniformName == "iUIUpsideDown"
                || uniformName == "iUIReversed"
                || uniformName == "iUILogarithmic"
                || uniformName == "iUIPresentType"
                || uniformName == "bUIUsePreprocessorDefs";
        }

        std::string describeReshadeUiUniformValue(const EffectParam& param)
        {
            if (const auto* p = dynamic_cast<const FloatParam*>(&param))
                return std::to_string(p->value);
            if (const auto* p = dynamic_cast<const IntParam*>(&param))
                return std::to_string(p->value);
            if (const auto* p = dynamic_cast<const BoolParam*>(&param))
                return p->value ? "true" : "false";
            if (const auto* p = dynamic_cast<const FloatVecParam*>(&param))
            {
                std::string value = "[";
                for (uint32_t i = 0; i < p->componentCount; ++i)
                {
                    if (i != 0)
                        value += ", ";
                    value += std::to_string(p->value[i]);
                }
                value += "]";
                return value;
            }
            if (const auto* p = dynamic_cast<const IntVecParam*>(&param))
            {
                std::string value = "[";
                for (uint32_t i = 0; i < p->componentCount; ++i)
                {
                    if (i != 0)
                        value += ", ";
                    value += std::to_string(p->value[i]);
                }
                value += "]";
                return value;
            }
            if (const auto* p = dynamic_cast<const UintParam*>(&param))
                return std::to_string(p->value);
            if (const auto* p = dynamic_cast<const UintVecParam*>(&param))
            {
                std::string value = "[";
                for (uint32_t i = 0; i < p->componentCount; ++i)
                {
                    if (i != 0)
                        value += ", ";
                    value += std::to_string(p->value[i]);
                }
                value += "]";
                return value;
            }
            return "<unsupported>";
        }

        void maybeLogReshadeUiUniformWrite(const std::string& effectName, const std::string& uniformName, const EffectParam& param)
        {
            if (!shouldLogReshadeUiUniform(effectName, uniformName))
                return;

            static std::unordered_map<std::string, std::string> lastValues;
            const std::string key = effectName + "::" + uniformName;
            const std::string value = describeReshadeUiUniformValue(param);

            auto it = lastValues.find(key);
            if (it != lastValues.end() && it->second == value)
                return;

            lastValues[key] = value;
            VKINTOX_LOG_DEBUG([&](std::string& s) {
                s = "reshade ui uniform write: effect=" + effectName + " uniform=" + uniformName + " value=" + value;
            });
        }

        void writeDefaultUniformValue(void* mappedBuffer, const reshadefx::uniform_info& uniform)
        {
            if (!mappedBuffer || uniform.offset == 0xFFFFFFFFu || !uniform.has_initializer_value)
                return;

            const uint32_t componentCount = std::min<uint32_t>(uniform.type.components(), 16u);
            if (componentCount == 0)
                return;

            uint8_t* dst = static_cast<uint8_t*>(mappedBuffer) + uniform.offset;
            switch (uniform.type.base)
            {
                case reshadefx::type::t_float:
                    std::memcpy(dst, uniform.initializer_value.as_float, componentCount * sizeof(float));
                    break;
                case reshadefx::type::t_bool:
                {
                    VkBool32 values[16] = {};
                    for (uint32_t i = 0; i < componentCount; ++i)
                        values[i] = uniform.initializer_value.as_uint[i] != 0 ? VK_TRUE : VK_FALSE;
                    std::memcpy(dst, values, componentCount * sizeof(VkBool32));
                    break;
                }
                case reshadefx::type::t_int:
                    std::memcpy(dst, uniform.initializer_value.as_int, componentCount * sizeof(int32_t));
                    break;
                case reshadefx::type::t_uint:
                    std::memcpy(dst, uniform.initializer_value.as_uint, componentCount * sizeof(uint32_t));
                    break;
                default:
                    break;
            }
        }

        void writeConfiguredUniformValue(void* mappedBuffer, const reshadefx::uniform_info& uniform, const EffectParam* param)
        {
            if (!mappedBuffer || uniform.offset == 0xFFFFFFFFu || param == nullptr)
                return;

            uint8_t* dst = static_cast<uint8_t*>(mappedBuffer) + uniform.offset;

            if (const auto* p = dynamic_cast<const FloatParam*>(param))
            {
                std::memcpy(dst, &p->value, sizeof(float));
                return;
            }
            if (const auto* p = dynamic_cast<const FloatVecParam*>(param))
            {
                const uint32_t count = std::min<uint32_t>(p->componentCount, std::min<uint32_t>(uniform.type.components(), 4u));
                std::memcpy(dst, p->value, count * sizeof(float));
                return;
            }
            if (const auto* p = dynamic_cast<const IntParam*>(param))
            {
                const int32_t value = p->value;
                std::memcpy(dst, &value, sizeof(int32_t));
                return;
            }
            if (const auto* p = dynamic_cast<const IntVecParam*>(param))
            {
                const uint32_t count = std::min<uint32_t>(p->componentCount, std::min<uint32_t>(uniform.type.components(), 4u));
                std::memcpy(dst, p->value, count * sizeof(int32_t));
                return;
            }
            if (const auto* p = dynamic_cast<const UintParam*>(param))
            {
                const uint32_t value = p->value;
                std::memcpy(dst, &value, sizeof(uint32_t));
                return;
            }
            if (const auto* p = dynamic_cast<const UintVecParam*>(param))
            {
                const uint32_t count = std::min<uint32_t>(p->componentCount, std::min<uint32_t>(uniform.type.components(), 4u));
                std::memcpy(dst, p->value, count * sizeof(uint32_t));
                return;
            }
            if (const auto* p = dynamic_cast<const BoolParam*>(param))
            {
                const VkBool32 value = p->value ? VK_TRUE : VK_FALSE;
                std::memcpy(dst, &value, sizeof(VkBool32));
                return;
            }
        }
        bool extractUniformValueBytes(const EffectParam* param,
                                      const reshadefx::uniform_info& uniform,
                                      uint8_t (&bytes)[64],
                                      uint32_t& written)
        {
            if (param != nullptr)
            {
                const uint32_t components = std::min<uint32_t>(uniform.type.components(), 4u);

                if (const auto* p = dynamic_cast<const FloatParam*>(param))
                {
                    std::memcpy(bytes, &p->value, sizeof(float));
                    written = sizeof(float);
                    return true;
                }
                if (const auto* p = dynamic_cast<const FloatVecParam*>(param))
                {
                    const uint32_t count = std::min<uint32_t>(p->componentCount, components);
                    std::memcpy(bytes, p->value, count * sizeof(float));
                    written = count * sizeof(float);
                    return true;
                }
                if (const auto* p = dynamic_cast<const IntParam*>(param))
                {
                    const int32_t value = p->value;
                    std::memcpy(bytes, &value, sizeof(int32_t));
                    written = sizeof(int32_t);
                    return true;
                }
                if (const auto* p = dynamic_cast<const IntVecParam*>(param))
                {
                    const uint32_t count = std::min<uint32_t>(p->componentCount, components);
                    std::memcpy(bytes, p->value, count * sizeof(int32_t));
                    written = count * sizeof(int32_t);
                    return true;
                }
                if (const auto* p = dynamic_cast<const UintParam*>(param))
                {
                    const uint32_t value = p->value;
                    std::memcpy(bytes, &value, sizeof(uint32_t));
                    written = sizeof(uint32_t);
                    return true;
                }
                if (const auto* p = dynamic_cast<const UintVecParam*>(param))
                {
                    const uint32_t count = std::min<uint32_t>(p->componentCount, components);
                    std::memcpy(bytes, p->value, count * sizeof(uint32_t));
                    written = count * sizeof(uint32_t);
                    return true;
                }
                if (const auto* p = dynamic_cast<const BoolParam*>(param))
                {
                    const VkBool32 value = p->value ? VK_TRUE : VK_FALSE;
                    std::memcpy(bytes, &value, sizeof(VkBool32));
                    written = sizeof(VkBool32);
                    return true;
                }
                return false;
            }

            if (uniform.offset == 0xFFFFFFFFu || !uniform.has_initializer_value)
            {
                written = 0;
                return true;
            }

            const uint32_t componentCount = std::min<uint32_t>(uniform.type.components(), 16u);
            if (componentCount == 0)
            {
                written = 0;
                return true;
            }

            switch (uniform.type.base)
            {
                case reshadefx::type::t_float:
                    std::memcpy(bytes, uniform.initializer_value.as_float, componentCount * sizeof(float));
                    written = componentCount * sizeof(float);
                    return true;
                case reshadefx::type::t_bool:
                {
                    VkBool32 values[16] = {};
                    for (uint32_t i = 0; i < componentCount; ++i)
                        values[i] = uniform.initializer_value.as_uint[i] != 0 ? VK_TRUE : VK_FALSE;
                    std::memcpy(bytes, values, componentCount * sizeof(VkBool32));
                    written = componentCount * sizeof(VkBool32);
                    return true;
                }
                case reshadefx::type::t_int:
                    std::memcpy(bytes, uniform.initializer_value.as_int, componentCount * sizeof(int32_t));
                    written = componentCount * sizeof(int32_t);
                    return true;
                case reshadefx::type::t_uint:
                    std::memcpy(bytes, uniform.initializer_value.as_uint, componentCount * sizeof(uint32_t));
                    written = componentCount * sizeof(uint32_t);
                    return true;
                default:
                    return false;
            }
        }
    }

    // One cache per device, shared by every effect so a chain reload reuses the
    // pipelines the previous chain already made the driver compile. Created on
    // first use; effect construction always runs under globalLock, so no extra
    // locking is needed here.
    static VkPipelineCache devicePipelineCache(LogicalDevice* logicalDevice)
    {
        if (!logicalDevice)
            return VK_NULL_HANDLE;
        if (logicalDevice->pipelineCache == VK_NULL_HANDLE)
        {
            VkPipelineCacheCreateInfo createInfo = {};
            createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
            if (logicalDevice->vkd.CreatePipelineCache(logicalDevice->device, &createInfo, nullptr,
                                                       &logicalDevice->pipelineCache) != VK_SUCCESS)
            {
                logicalDevice->pipelineCache = VK_NULL_HANDLE;
            }
        }
        return logicalDevice->pipelineCache;
    }

    float ReshadeEffect::resolveRenderScale() const
    {
        if (!effectRegistry)
            return 1.0f;

        for (const EffectParam* param : effectRegistry->getParametersForEffect(effectName))
        {
            if (!param || (param->name != "MXAO_RENDER_SCALE" && param->name != "SSR_RENDER_SCALE"))
                continue;
            if (const auto* scale = dynamic_cast<const FloatParam*>(param))
                return std::clamp(scale->value, 0.25f, 2.0f);
        }
        return 1.0f;
    }

    void ReshadeEffect::applyRenderScale()
    {
        if (renderScale == 1.0f || module.textures.empty())
            return;

        auto isScaledTarget = [](const reshadefx::texture_info& texture) {
            if (!texture.semantic.empty())
                return false;
            return std::none_of(texture.annotations.begin(), texture.annotations.end(),
                                [](const auto& annotation) { return annotation.name == "source"; });
        };

        auto scaledExtent = [this](uint32_t extent) {
            const uint32_t scaled = std::max(1u, static_cast<uint32_t>(std::lround(extent * renderScale)));
            if (renderScale < 1.0f && scaled > 1 && scaled + 1 < extent && extent % scaled == 0)
                return scaled + 1;
            return scaled;
        };

        for (auto& texture : module.textures)
        {
            if (!isScaledTarget(texture))
                continue;
            texture.width = scaledExtent(texture.width);
            texture.height = scaledExtent(texture.height);
        }

        for (auto& technique : module.techniques)
        {
            for (auto& pass : technique.passes)
            {
                if (pass.viewport_width)
                    pass.viewport_width = scaledExtent(pass.viewport_width);
                if (pass.viewport_height)
                    pass.viewport_height = scaledExtent(pass.viewport_height);
            }
        }
    }

    uint64_t ReshadeEffect::estimateScaledTextureBytes() const
    {
        uint64_t bytes = 0;
        for (const auto& texture : module.textures)
        {
            if (!texture.semantic.empty())
                continue;

            const uint64_t bpp = formatBytesPerPixel(convertReshadeFormat(texture.format));
            const uint32_t depth = texture.dimensions == 3 ? std::max(texture.depth, 1u) : 1u;
            const uint32_t levels = std::max(texture.levels, 1u);
            for (uint32_t level = 0; level < levels; ++level)
            {
                const uint64_t width = std::max(1u, texture.width >> level);
                const uint64_t height = std::max(1u, texture.height >> level);
                bytes += width * height * depth * bpp;
            }
        }

        // full-res back buffer is not scaled; reserve one image set
        bytes += static_cast<uint64_t>(inputImages.size()) * imageExtent.width * imageExtent.height
            * formatBytesPerPixel(inputOutputFormatUNORM);

        // stencil plus descriptors/pipelines
        const uint64_t stencilWidth = std::max(1u, static_cast<uint32_t>(std::lround(imageExtent.width * renderScale)));
        const uint64_t stencilHeight = std::max(1u, static_cast<uint32_t>(std::lround(imageExtent.height * renderScale)));
        bytes += stencilWidth * stencilHeight * 4;
        bytes += 16ull * 1024 * 1024;
        return bytes;
    }

    ReshadeEffect::ReshadeEffect(LogicalDevice*       logicalDevice,
                                 VkFormat             format,
                                 VkColorSpaceKHR      colorSpace,
                                 VkExtent2D           imageExtent,
                                 std::vector<VkImage> inputImages,
                                 std::vector<VkImage> outputImages,
                                 EffectRegistry*      effectRegistry,
                                 std::string          effectName,
                                 std::string          effectPath,
                                 std::vector<PreprocessorDefinition> customDefs,
                                 bool                 bakedUniformCodegen,
                                 float                renderScaleOverride)
    {
        try
        {
        Logger::debug("in creating ReshadeEffect");

        this->logicalDevice        = logicalDevice;
        this->imageExtent           = imageExtent;
        this->inputImages           = inputImages;
        this->outputImages          = outputImages;
        outputImageInitialized.assign(outputImages.size(), false);
        this->effectRegistry       = effectRegistry;
        this->effectName            = effectName;
        this->effectPath            = effectPath;
        this->customPreprocessorDefs = customDefs;
        this->bakedUniformCodegen    = bakedUniformCodegen;
        inputOutputFormatUNORM = convertToUNORM(format);
        inputOutputFormatSRGB  = convertToSRGB(format);
        inputOutputColorSpace  = colorSpace;

        inputImageViewsSRGB  = createImageViews(logicalDevice, inputOutputFormatSRGB, inputImages);
        inputImageViewsUNORM = createImageViews(logicalDevice, inputOutputFormatUNORM, inputImages);
        Logger::debug("created input ImageViews");
        outputImageViewsSRGB  = createImageViews(logicalDevice, inputOutputFormatSRGB, outputImages);
        outputImageViewsUNORM = createImageViews(logicalDevice, inputOutputFormatUNORM, outputImages);
        Logger::debug("created ImageViews");
        if (inputImageViewsSRGB.empty() || inputImageViewsUNORM.empty()
            || outputImageViewsSRGB.empty() || outputImageViewsUNORM.empty())
        {
            throw EffectOutOfMemory("out of device memory creating effect image views",
                                    1.0f, 0, 0);
        }

        createReshadeModule();

        renderScale = renderScaleOverride > 0.0f ? renderScaleOverride : resolveRenderScale();
        applyRenderScale();
        if (renderScale != 1.0f)
            Logger::info("[render-scale] " + effectName + " = " + std::to_string(renderScale));

        // reject a scale that cannot fit before touching the allocator
        const uint64_t estimatedBytes = estimateScaledTextureBytes();
        const uint64_t budgetBytes = deviceLocalEffectBudgetBytes(logicalDevice);
        Logger::debug("effect " + effectName + " render scale " + std::to_string(renderScale)
                      + " estimated texture bytes " + std::to_string(estimatedBytes)
                      + " budget " + std::to_string(budgetBytes));
        if (estimatedBytes > budgetBytes)
        {
            throw EffectOutOfMemory("effect render targets exceed the device effect budget",
                                    renderScale, estimatedBytes, budgetBytes);
        }

        auto firstImageView = [&](VkFormat viewFormat, const std::vector<VkImage>& images,
                                  VkImageViewType viewType, uint32_t mipLevels) -> VkImageView {
            std::vector<VkImageView> views = createImageViews(
                logicalDevice, viewFormat, images, viewType, VK_IMAGE_ASPECT_COLOR_BIT, mipLevels);
            if (views.empty())
            {
                throw EffectOutOfMemory("out of device memory creating effect image views",
                                        renderScale, estimatedBytes, budgetBytes);
            }
            return views[0];
        };

        enumerateReshadeUniforms(module);

        uniforms = createReshadeUniforms(module);

        buildUiParamCache();

        bufferSize = module.total_uniform_size;
        if (bufferSize)
        {
            createBuffer(logicalDevice,
                         bufferSize,
                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         stagingBuffer,
                         stagingBufferMemory);
            // Persistent map — HOST_COHERENT means no flush needed, just write directly
            VkResult mapResult = logicalDevice->vkd.MapMemory(logicalDevice->device, stagingBufferMemory, 0, bufferSize, 0, &stagingBufferMapped);
            if (mapResult != VK_SUCCESS)
            {
                Logger::err("MapMemory failed for effect " + effectName + ": " + std::to_string(mapResult));
                stagingBufferMapped = nullptr;
            }
        }

        usesStencil = std::any_of(module.techniques.begin(), module.techniques.end(),
                                  [](const auto& technique) {
                                      return std::any_of(technique.passes.begin(), technique.passes.end(),
                                                         [](const auto& pass) { return pass.stencil_enable; });
                                  });

        textureMemory.push_back(VK_NULL_HANDLE);
        if (usesStencil)
        {
            stencilFormat = getStencilFormat(logicalDevice);
            stencilExtent = {
                std::max(1u, static_cast<uint32_t>(std::lround(imageExtent.width * renderScale))),
                std::max(1u, static_cast<uint32_t>(std::lround(imageExtent.height * renderScale)))};
            Logger::debug("Stencil Format: " + std::to_string(stencilFormat));
            stencilImage = createSingleImage(logicalDevice,
                                        {stencilExtent.width, stencilExtent.height, 1},
                                        stencilFormat,
                                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        textureMemory.back());
            if (stencilImage == VK_NULL_HANDLE)
            {
                throw EffectOutOfMemory("out of device memory creating the effect stencil target",
                                        renderScale, estimatedBytes, budgetBytes);
            }

            stencilImageView = createSingleImageView(
                logicalDevice, stencilFormat, stencilImage, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
            if (stencilImageView == VK_NULL_HANDLE)
            {
                throw EffectOutOfMemory("out of device memory creating the effect stencil view",
                                        renderScale, estimatedBytes, budgetBytes);
            }
        }

        std::vector<std::vector<VkImageView>> imageViewVector;

        // Cache shader manager config once for all texture lookups (avoids re-reading per texture)
        ShaderManagerConfig cachedShaderMgrConfig = ConfigSerializer::loadShaderManagerConfig();

        for (size_t i = 0; i < module.textures.size(); i++)
        {
            textureMipLevels[module.textures[i].unique_name] = module.textures[i].levels;
            const bool textureIs3D = module.textures[i].dimensions == 3;
            const VkImageViewType textureViewType = textureIs3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
            const uint32_t textureDepth = textureIs3D ? std::max(module.textures[i].depth, 1u) : 1u;
            textureExtents[module.textures[i].unique_name] = {module.textures[i].width, module.textures[i].height, textureDepth};
            if (module.textures[i].semantic == "COLOR")
            {
                textureImageViewsUNORM[module.textures[i].unique_name] = inputImageViewsUNORM;
                renderImageViewsUNORM[module.textures[i].unique_name]  = inputImageViewsUNORM;

                textureImageViewsSRGB[module.textures[i].unique_name] = inputImageViewsSRGB;
                renderImageViewsSRGB[module.textures[i].unique_name]  = inputImageViewsSRGB;

                textureFormatsUNORM[module.textures[i].unique_name] = inputOutputFormatUNORM;
                textureFormatsSRGB[module.textures[i].unique_name]  = inputOutputFormatSRGB;
                continue;
            }
            if (module.textures[i].semantic == "DEPTH")
            {
                textureImageViewsUNORM[module.textures[i].unique_name] = inputImageViewsUNORM;
                renderImageViewsUNORM[module.textures[i].unique_name]  = inputImageViewsUNORM;

                textureImageViewsSRGB[module.textures[i].unique_name] = inputImageViewsSRGB;
                renderImageViewsSRGB[module.textures[i].unique_name]  = inputImageViewsSRGB;

                textureFormatsUNORM[module.textures[i].unique_name] = inputOutputFormatUNORM;
                textureFormatsSRGB[module.textures[i].unique_name]  = inputOutputFormatSRGB;
                continue;
            }
            VkExtent3D textureExtent = {module.textures[i].width, module.textures[i].height, textureDepth};
            // TODO handle mip map levels correctly
            // TODO handle pooled textures better
            if (const auto source = std::find_if(
                    module.textures[i].annotations.begin(), module.textures[i].annotations.end(), [](const auto& a) { return a.name == "source"; });
                source == module.textures[i].annotations.end())
            {
                VkImageUsageFlags imageUsage =
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                if (!textureIs3D)
                    imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

                textureMemory.push_back(VK_NULL_HANDLE);
                std::vector<VkImage> images = createImages(logicalDevice,
                                                           1,
                                                           textureExtent,
                                                           convertReshadeFormat(module.textures[i].format),
                                                           imageUsage,
                                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                           textureMemory.back(),
                                                           module.textures[i].levels);

                if (images.empty())
                    throw EffectOutOfMemory("out of device memory creating effect textures",
                                            renderScale, estimatedBytes, budgetBytes);

                textureImages[module.textures[i].unique_name] = images;
                std::vector<VkImageView> imageViewsUNORM =
                    std::vector<VkImageView>(inputImages.size(),
                                             firstImageView(convertToUNORM(convertReshadeFormat(module.textures[i].format)), images, textureViewType, module.textures[i].levels));

                std::vector<VkImageView> imageViewsSRGB =
                    std::vector<VkImageView>(inputImages.size(),
                                             firstImageView(convertToSRGB(convertReshadeFormat(module.textures[i].format)), images, textureViewType, module.textures[i].levels));

                textureImageViewsUNORM[module.textures[i].unique_name] = imageViewsUNORM;
                textureImageViewsSRGB[module.textures[i].unique_name]  = imageViewsSRGB;

                if (module.textures[i].levels > 1)
                {

                    renderImageViewsUNORM[module.textures[i].unique_name] = std::vector<VkImageView>(
                        inputImages.size(),
                        firstImageView(convertToUNORM(convertReshadeFormat(module.textures[i].format)), images, textureViewType, module.textures[i].levels));

                    renderImageViewsSRGB[module.textures[i].unique_name] = std::vector<VkImageView>(
                        inputImages.size(),
                        firstImageView(convertToSRGB(convertReshadeFormat(module.textures[i].format)), images, textureViewType, module.textures[i].levels));
                }
                else
                {
                    renderImageViewsUNORM[module.textures[i].unique_name] = imageViewsUNORM;
                    renderImageViewsSRGB[module.textures[i].unique_name]  = imageViewsSRGB;
                }

                textureFormatsUNORM[module.textures[i].unique_name] = convertToUNORM(convertReshadeFormat(module.textures[i].format));
                textureFormatsSRGB[module.textures[i].unique_name]  = convertToSRGB(convertReshadeFormat(module.textures[i].format));
                changeImageLayout(logicalDevice, images, module.textures[i].levels);
                continue;
            }
            else
            {
                textureMemory.push_back(VK_NULL_HANDLE);
                std::vector<VkImage> images =
                    createImages(logicalDevice,
                                 1,
                                 textureExtent,
                                 convertReshadeFormat(module.textures[i].format), // TODO search for format and save it
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                 textureMemory.back(),
                                 module.textures[i].levels);

                if (images.empty())
                    throw EffectOutOfMemory("out of device memory creating effect textures",
                                            renderScale, estimatedBytes, budgetBytes);

                textureImages[module.textures[i].unique_name] = images;

                std::vector<VkImageView> imageViewsUNORM = std::vector<VkImageView>(
                    inputImages.size(),
                    firstImageView(convertToUNORM(convertReshadeFormat(module.textures[i].format)),
                                   images, textureViewType, module.textures[i].levels));

                std::vector<VkImageView> imageViewsSRGB = std::vector<VkImageView>(
                    inputImages.size(),
                    firstImageView(convertToSRGB(convertReshadeFormat(module.textures[i].format)),
                                   images, textureViewType, module.textures[i].levels));

                textureImageViewsUNORM[module.textures[i].unique_name] = imageViewsUNORM;
                textureImageViewsSRGB[module.textures[i].unique_name]  = imageViewsSRGB;

                renderImageViewsUNORM[module.textures[i].unique_name] = imageViewsUNORM;
                renderImageViewsSRGB[module.textures[i].unique_name]  = imageViewsSRGB;

                textureFormatsUNORM[module.textures[i].unique_name] = convertToUNORM(convertReshadeFormat(module.textures[i].format));
                textureFormatsSRGB[module.textures[i].unique_name]  = convertToSRGB(convertReshadeFormat(module.textures[i].format));

                int desiredChannels;
                switch (textureFormatsUNORM[module.textures[i].unique_name])
                {
                    case VK_FORMAT_R8_UNORM: desiredChannels = STBI_grey; break;
                    case VK_FORMAT_R8G8_UNORM:
                        desiredChannels = STBI_rgb_alpha; // TODO why doesn't STBI_grey_alpha work?
                        break;
                    case VK_FORMAT_R8G8B8A8_UNORM: desiredChannels = STBI_rgb_alpha; break;
                    case VK_FORMAT_R8G8B8A8_SRGB: desiredChannels = STBI_rgb_alpha; break;
                    default:
                        Logger::err("unsupported texture upload format" + std::to_string(textureFormatsUNORM[module.textures[i].unique_name]));
                        desiredChannels = 4;
                        break;
                }

                // Search for texture in discovered paths from shader manager
                std::string textureName = source->value.string_data;
                std::string filePath;
                UniqueCFile file;

                for (const auto& texPath : cachedShaderMgrConfig.discoveredTexturePaths)
                {
                    filePath = texPath + "/" + textureName;
                    file.reset(fopen(filePath.c_str(), "rb"));
                    if (file)
                        break;
                }

                // Fallback: recursive search by basename under discovered texture paths.
                // iMMERSE packages textures in subdirectories (e.g. Textures/iMMERSE),
                // while shader annotations often reference only the filename.
                if (!file)
                {
                    std::filesystem::path texturePath(textureName);
                    const std::string textureBaseName = texturePath.filename().string();

                    for (const auto& texPath : cachedShaderMgrConfig.discoveredTexturePaths)
                    {
                        std::error_code ec;
                        std::filesystem::recursive_directory_iterator it(
                            texPath, std::filesystem::directory_options::skip_permission_denied, ec);
                        std::filesystem::recursive_directory_iterator end;
                        if (ec)
                            continue;

                        for (; it != end; it.increment(ec))
                        {
                            if (ec)
                                break;
                            if (!it->is_regular_file(ec))
                                continue;
                            if (ec)
                                continue;

                            if (it->path().filename() == textureBaseName)
                            {
                                filePath = it->path().string();
                                file.reset(fopen(filePath.c_str(), "rb"));
                                if (file)
                                    break;
                            }
                        }

                        if (file)
                            break;
                    }
                }

                StbiImage            pixels;
                std::vector<stbi_uc> resizedPixels;
                uint32_t             size;
                int                  width  = 0;
                int                  height = 0;

                size = textureExtent.width * textureExtent.height * textureExtent.depth * desiredChannels;

                if (!file)
                {
                    Logger::err("couldn't open texture: " + textureName + " (searched " +
                        std::to_string(cachedShaderMgrConfig.discoveredTexturePaths.size()) + " directories, including recursive fallback)");
                    continue;
                }

                {
                    int channels = 0;
                    if (stbi_dds_test_file(file.get()))
                        pixels.reset(stbi_dds_load_from_file(file.get(), &width, &height, &channels, desiredChannels));
                    else
                        pixels.reset(stbi_load_from_file(file.get(), &width, &height, &channels, desiredChannels));
                }

                if (!pixels)
                {
                    Logger::err("failed to decode texture: " + textureName + " from " + filePath);
                    continue;
                }

                // change RGBA to RG
                if (textureFormatsUNORM[module.textures[i].unique_name] == VK_FORMAT_R8G8_UNORM)
                {
                    // unique_ptr has no subscript operator, and the squeeze walks
                    // the buffer in place, so the owned pointer is borrowed here
                    stbi_uc* pixelData = pixels.get();
                    uint32_t  pos      = 0;
                    for (uint32_t j = 0; j < size; j += 4)
                    {
                        pixelData[pos] = pixelData[j];
                        pos++;
                        pixelData[pos] = pixelData[j + 1];
                        pos++;
                    }
                    size /= 2;
                    desiredChannels /= 2;
                }

                if (static_cast<uint32_t>(width) != textureExtent.width || static_cast<uint32_t>(height) != textureExtent.height)
                {
                    resizedPixels.resize(size);
                    stbir_resize_uint8(pixels.get(), width, height, 0, resizedPixels.data(), textureExtent.width, textureExtent.height, 0, desiredChannels);
                }

                uploadToImage(
                    logicalDevice, images[0], textureExtent, size, resizedPixels.size() ? resizedPixels.data() : pixels.get(), module.textures[i].levels);
            }
        }

        std::set<std::string> depthTextureNames;
        for (const auto& texture : module.textures)
        {
            if (texture.semantic == "DEPTH")
                depthTextureNames.insert(texture.unique_name);
        }

        std::vector<reshadefx::texture_filter> samplerFilters;
        samplerFilters.reserve(module.samplers.size());
        for (size_t i = 0; i < module.samplers.size(); i++)
        {
            reshadefx::sampler_info info = module.samplers[i];
            if (depthTextureNames.find(info.texture_name) != depthTextureNames.end())
                info.filter = reshadefx::texture_filter::min_mag_mip_point;
            samplerFilters.push_back(info.filter);

            VkSampler sampler = createReshadeSampler(logicalDevice, info);

            samplers.push_back(sampler);

            imageViewVector.push_back(info.srgb ? textureImageViewsSRGB[info.texture_name] : textureImageViewsUNORM[info.texture_name]);
        }

        std::vector<VkDescriptorType> samplerBindingTypes(module.samplers.size(), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
        size_t sampledBindingCount = 0;
        size_t storageBindingCount = 0;
        for (size_t i = 0; i < module.samplers.size(); ++i)
        {
            if (module.samplers[i].storage)
            {
                samplerBindingTypes[i] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                ++storageBindingCount;
            }
            else
            {
                ++sampledBindingCount;
            }
            Logger::debug(
                "sampler binding " + std::to_string(i) + " name=" + module.samplers[i].unique_name +
                " texture=" + module.samplers[i].texture_name +
                " storage=" + (module.samplers[i].storage ? "1" : "0") +
                " filter=" + std::to_string(static_cast<uint32_t>(samplerFilters[i])));
        }

        imageSamplerDescriptorSetLayout = createImageSamplerDescriptorSetLayout(logicalDevice, samplerBindingTypes);
        uniformDescriptorSetLayout      = createUniformBufferDescriptorSetLayout(logicalDevice);
        Logger::debug("created descriptorSetLayouts");

        VkDescriptorPoolSize sampledImagePoolSize;
        sampledImagePoolSize.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sampledImagePoolSize.descriptorCount = inputImages.size() * sampledBindingCount * 3;

        VkDescriptorPoolSize storageImagePoolSize;
        storageImagePoolSize.type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        storageImagePoolSize.descriptorCount = inputImages.size() * storageBindingCount * 3;

        VkDescriptorPoolSize bufferPoolSize;
        bufferPoolSize.type            = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bufferPoolSize.descriptorCount = 3;

        std::vector<VkDescriptorPoolSize> poolSizes = {bufferPoolSize};
        if (sampledImagePoolSize.descriptorCount > 0)
            poolSizes.push_back(sampledImagePoolSize);
        if (storageImagePoolSize.descriptorCount > 0)
            poolSizes.push_back(storageImagePoolSize);

        descriptorPool = createDescriptorPool(logicalDevice, poolSizes);
        Logger::debug("created descriptorPool");

        std::vector<VkDescriptorSetLayout> descriptorSetLayouts = {uniformDescriptorSetLayout, imageSamplerDescriptorSetLayout};

        pipelineLayout = createGraphicsPipelineLayout(logicalDevice, descriptorSetLayouts);

        Logger::debug("created Pipeline layout");

        // count the back buffer writes across every technique
        for (const auto& technique : module.techniques)
        {
            for (const auto& pass : technique.passes)
            {
                if (pass.cs_entry_point.empty() && pass.render_target_names[0].empty())
                    outputWrites++;
            }
        }

        Logger::debug("output writes: " + std::to_string(outputWrites));
        if (bufferSize)
        {
            bufferDescriptorSet = writeBufferDescriptorSet(logicalDevice, descriptorPool, uniformDescriptorSetLayout, stagingBuffer);
        }

        inputDescriptorSets =
            allocateAndWriteImageSamplerDescriptorSets(
                logicalDevice, descriptorPool, imageSamplerDescriptorSetLayout, samplers, imageViewVector, samplerBindingTypes);

        // if there is only one outputWrite, we can directly write to outputImages
        if (outputWrites > 1)
        {
            textureMemory.push_back(VK_NULL_HANDLE);
            backBufferImages = createImages(logicalDevice,
                                            inputImages.size(),
                                            {imageExtent.width, imageExtent.height, 1},
                                            format, // TODO search for format and save it
                                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                            textureMemory.back());
            if (backBufferImages.empty())
            {
                throw EffectOutOfMemory("out of device memory creating the effect back buffer",
                                        renderScale, estimatedBytes, budgetBytes);
            }
            changeImageLayout(logicalDevice, backBufferImages, 1);

            backBufferImageViewsSRGB  = createImageViews(logicalDevice, inputOutputFormatSRGB, backBufferImages);
            backBufferImageViewsUNORM = createImageViews(logicalDevice, inputOutputFormatUNORM, backBufferImages);
            if (backBufferImageViewsSRGB.empty() || backBufferImageViewsUNORM.empty())
            {
                throw EffectOutOfMemory("out of device memory creating the effect back-buffer views",
                                        renderScale, estimatedBytes, budgetBytes);
            }

            std::replace(imageViewVector.begin(), imageViewVector.end(), inputImageViewsSRGB, backBufferImageViewsSRGB);
            std::replace(imageViewVector.begin(), imageViewVector.end(), inputImageViewsUNORM, backBufferImageViewsUNORM);

            backBufferDescriptorSets = allocateAndWriteImageSamplerDescriptorSets(
                logicalDevice, descriptorPool, imageSamplerDescriptorSetLayout, samplers, imageViewVector, samplerBindingTypes);
        }
        if (outputWrites > 2)
        {
            std::replace(imageViewVector.begin(), imageViewVector.end(), backBufferImageViewsSRGB, outputImageViewsSRGB);
            std::replace(imageViewVector.begin(), imageViewVector.end(), backBufferImageViewsUNORM, outputImageViewsUNORM);
            outputDescriptorSets = allocateAndWriteImageSamplerDescriptorSets(
                logicalDevice, descriptorPool, imageSamplerDescriptorSetLayout, samplers, imageViewVector, samplerBindingTypes);
        }

        Logger::debug("after writing ImageSamplerDescriptorSets");

        bool firstTimeStencilAccess = true; // Used to clear the sttencil attachment on the first time

        bool sourceHasDiscard = false;
        if (!effectPath.empty())
        {
            std::ifstream source(effectPath);
            const std::string contents((std::istreambuf_iterator<char>(source)),
                                       std::istreambuf_iterator<char>());
            sourceHasDiscard = contents.find("discard") != std::string::npos
                || contents.find("clip(") != std::string::npos;
        }

        auto buildSpecializationData = [&]() {
            std::vector<VkSpecializationMapEntry> specMapEntrys;
            std::vector<char>                     specData;
            const auto appendSpecValue = [&](uint32_t specId, const auto &value) {
                const uint32_t offset = static_cast<uint32_t>(specData.size());
                using ValueType = std::decay_t<decltype(value)>;
                specData.resize(offset + sizeof(ValueType));
                std::memcpy(specData.data() + offset, &value, sizeof(ValueType));
                specMapEntrys.push_back({specId, offset, sizeof(ValueType)});
            };

            // Track vector component index (for float2/float3/float4 which are split into multiple spec constants)
            std::string prevSpecName;
            int vectorComponentIndex = 0;

            for (uint32_t specId = 0; auto &opt : module.spec_constants)
            {
                if (!opt.name.empty())
                {
                    // Track which component of a vector this is (consecutive same-named spec constants = vector components)
                    if (opt.name == prevSpecName)
                    {
                        vectorComponentIndex++;
                    }
                    else
                    {
                        vectorComponentIndex = 0;
                        prevSpecName = opt.name;
                    }

                    // Get parameter from EffectRegistry (the single source of truth)
                    auto paramOpt = effectRegistry->getParameter(effectName, opt.name);
                    if (!paramOpt)
                    {
                        specId++;
                        continue;
                    }
                    // unwrapped once: the switch below dynamic_casts it in every
                    // branch, and the registry call keeps the optional at the edge
                    EffectParam* param = *paramOpt;

                    switch (opt.type.base)
                    {
                        case reshadefx::type::t_bool:
                            if (auto* bp = dynamic_cast<BoolParam*>(param))
                            {
                                const VkBool32 value = bp->value ? VK_TRUE : VK_FALSE;
                                appendSpecValue(specId, value);
                            }
                            break;
                        case reshadefx::type::t_int:
                            // Could be IntParam or IntVecParam (vector component)
                            if (auto* ivp = dynamic_cast<IntVecParam*>(param))
                            {
                                if (vectorComponentIndex < static_cast<int>(ivp->componentCount))
                                {
                                    const int32_t value = ivp->value[vectorComponentIndex];
                                    appendSpecValue(specId, value);
                                }
                            }
                            else if (auto* ip = dynamic_cast<IntParam*>(param))
                            {
                                const int32_t value = ip->value;
                                appendSpecValue(specId, value);
                            }
                            break;
                        case reshadefx::type::t_uint:
                            // Could be UintParam or UintVecParam (vector component)
                            if (auto* uvp = dynamic_cast<UintVecParam*>(param))
                            {
                                if (vectorComponentIndex < static_cast<int>(uvp->componentCount))
                                {
                                    const uint32_t value = uvp->value[vectorComponentIndex];
                                    appendSpecValue(specId, value);
                                }
                            }
                            else if (auto* up = dynamic_cast<UintParam*>(param))
                            {
                                const uint32_t value = up->value;
                                appendSpecValue(specId, value);
                            }
                            else if (auto* ip = dynamic_cast<IntParam*>(param))
                            {
                                const uint32_t value = static_cast<uint32_t>(ip->value);
                                appendSpecValue(specId, value);
                            }
                            break;
                        case reshadefx::type::t_float:
                            // Could be FloatParam or FloatVecParam (vector component)
                            if (auto* fvp = dynamic_cast<FloatVecParam*>(param))
                            {
                                if (vectorComponentIndex < static_cast<int>(fvp->componentCount))
                                {
                                    const float value = fvp->value[vectorComponentIndex];
                                    appendSpecValue(specId, value);
                                }
                            }
                            else if (auto* fp = dynamic_cast<FloatParam*>(param))
                            {
                                const float value = fp->value;
                                appendSpecValue(specId, value);
                            }
                            break;
                        default:
                            break;
                    }
                }
                specId++;
            }

            return std::make_pair(std::move(specMapEntrys), std::move(specData));
        };

        bool outputToBackBuffer = outputWrites % 2 == 0;
        for (auto& technique : module.techniques)
        {
            for (auto& pass : technique.passes)
            {
            const bool isComputePass = !pass.cs_entry_point.empty();
            if (!isComputePass && (pass.vs_entry_point.empty() || pass.ps_entry_point.empty()))
            {
                std::string error = "unsupported pass type in effect '" + effectName +
                                    "': graphics pass requires vertex and fragment entry points";
                Logger::err(error);
                throw std::runtime_error(error);
            }

            auto [specMapEntrys, specData] = buildSpecializationData();
            VkSpecializationInfo specializationInfo = {};
            if (!specMapEntrys.empty())
            {
                specializationInfo = {.mapEntryCount = static_cast<uint32_t>(specMapEntrys.size()),
                                      .pMapEntries   = specMapEntrys.data(),
                                      .dataSize      = specData.size(),
                                      .pData         = specData.data()};
            }

            if (isComputePass)
            {
                PassRuntime runtime = {};
                runtime.isCompute = true;
                runtime.dispatchSizeX = std::max(pass.dispatch_size_x, 1u);
                runtime.dispatchSizeY = std::max(pass.dispatch_size_y, 1u);
                runtime.dispatchSizeZ = std::max(pass.dispatch_size_z, 1u);

                VkPipelineShaderStageCreateInfo shaderStageCreateInfoCompute = {};
                shaderStageCreateInfoCompute.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                shaderStageCreateInfoCompute.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
                shaderStageCreateInfoCompute.module = shaderModule;
                shaderStageCreateInfoCompute.pName  = pass.cs_entry_point.c_str();
                shaderStageCreateInfoCompute.pSpecializationInfo = specMapEntrys.empty() ? nullptr : &specializationInfo;

                VkComputePipelineCreateInfo computePipelineCreateInfo = {};
                computePipelineCreateInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                computePipelineCreateInfo.stage = shaderStageCreateInfoCompute;
                computePipelineCreateInfo.layout = pipelineLayout;
                if (disableComputePipelineOptimization)
                    computePipelineCreateInfo.flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;

                Logger::debug("creating compute pipeline entry: " + pass.cs_entry_point);
                const VkResult computeResult = logicalDevice->vkd.CreateComputePipelines(
                    logicalDevice->device, devicePipelineCache(logicalDevice), 1, &computePipelineCreateInfo, nullptr, &runtime.pipeline);
                if (computeResult != VK_SUCCESS)
                {
                    std::string error = "CreateComputePipelines failed for effect '" + effectName +
                                        "', pass CS='" + pass.cs_entry_point +
                                        "', VkResult=" + std::to_string(computeResult);
                    Logger::err(error);
                    throw std::runtime_error(error);
                }

                Logger::debug("compute  entry: " + pass.cs_entry_point +
                              " dispatch(" + std::to_string(runtime.dispatchSizeX) + ", " +
                              std::to_string(runtime.dispatchSizeY) + ", " +
                              std::to_string(runtime.dispatchSizeZ) + ")");
                passRuntimes.push_back(std::move(runtime));
                continue;
            }

            std::vector<VkAttachmentReference>               attachmentReferences;
            std::vector<VkAttachmentDescription>             attachmentDescriptions;
            std::vector<VkPipelineColorBlendAttachmentState> attachmentBlendStates;
            std::vector<std::vector<VkImageView>>            attachmentImageViews;
            std::vector<std::string>                         currentRenderTargets;

            for (int i = 0; i < 8; i++)
            {
                std::string target = pass.render_target_names[i];
                Logger::debug("render target:" + target);

                VkAttachmentDescription attachmentDescription;
                attachmentDescription.flags   = 0;
                attachmentDescription.format  = pass.srgb_write_enable ? textureFormatsSRGB[target] : textureFormatsUNORM[target];
                attachmentDescription.samples = VK_SAMPLE_COUNT_1_BIT;
                attachmentDescription.loadOp  = pass.clear_render_targets ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                                          : VK_ATTACHMENT_LOAD_OP_LOAD;

                attachmentDescription.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
                attachmentDescription.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                attachmentDescription.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                attachmentDescription.initialLayout  = VK_IMAGE_LAYOUT_GENERAL;
                attachmentDescription.finalLayout    = VK_IMAGE_LAYOUT_GENERAL;

                if (target.empty() && i == 0)
                {
                    attachmentDescription.format        = pass.srgb_write_enable ? inputOutputFormatSRGB : inputOutputFormatUNORM;
                    attachmentDescription.loadOp        = VK_ATTACHMENT_LOAD_OP_LOAD;
                    attachmentDescription.storeOp       = VK_ATTACHMENT_STORE_OP_STORE;
                    attachmentDescription.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
                    attachmentDescription.finalLayout   = VK_IMAGE_LAYOUT_GENERAL;
                }
                else if (target.empty())
                {
                    break;
                }

                attachmentDescriptions.push_back(attachmentDescription);

                VkAttachmentReference attachmentReference;
                attachmentReference.attachment = i;
                attachmentReference.layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                attachmentReferences.push_back(attachmentReference);

                VkPipelineColorBlendAttachmentState colorBlendAttachment;
                colorBlendAttachment.blendEnable         = pass.blend_enable;
                colorBlendAttachment.srcColorBlendFactor = convertReshadeBlendFactor(pass.src_blend);
                colorBlendAttachment.dstColorBlendFactor = convertReshadeBlendFactor(pass.dest_blend);
                colorBlendAttachment.colorBlendOp        = convertReshadeBlendOp(pass.blend_op);
                colorBlendAttachment.srcAlphaBlendFactor = convertReshadeBlendFactor(pass.src_blend_alpha);
                colorBlendAttachment.dstAlphaBlendFactor = convertReshadeBlendFactor(pass.dest_blend_alpha);
                colorBlendAttachment.alphaBlendOp        = convertReshadeBlendOp(pass.blend_op_alpha);
                colorBlendAttachment.colorWriteMask      = pass.color_write_mask;

                attachmentBlendStates.push_back(colorBlendAttachment);

                attachmentImageViews.push_back(pass.srgb_write_enable ? renderImageViewsSRGB[target] : renderImageViewsUNORM[target]);
                if (!target.empty())
                {
                    currentRenderTargets.push_back(target);
                }
            }

            VkRect2D scissor;
            scissor.offset        = {0, 0};
            scissor.extent.width  = pass.viewport_width ? pass.viewport_width : imageExtent.width;
            scissor.extent.height = pass.viewport_height ? pass.viewport_height : imageExtent.height;

            Logger::debug(std::to_string(scissor.extent.width) + " x " + std::to_string(scissor.extent.height));

            VkViewport viewport;
            viewport.x        = 0.0f;
            viewport.y        = 0.0f;
            viewport.width    = static_cast<float>(scissor.extent.width);
            viewport.height   = static_cast<float>(scissor.extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;

            uint32_t depthAttachmentCount = 0;

            if (usesStencil && scissor.extent.width == stencilExtent.width && scissor.extent.height == stencilExtent.height)
            {
                depthAttachmentCount = 1;

                attachmentImageViews.push_back(std::vector<VkImageView>(inputImages.size(), stencilImageView));

                VkAttachmentReference attachmentReference;
                attachmentReference.attachment = attachmentReferences.size();
                attachmentReference.layout     = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                attachmentReferences.push_back(attachmentReference);

                VkAttachmentDescription attachmentDescription;
                attachmentDescription.flags          = 0;
                attachmentDescription.format         = stencilFormat;
                attachmentDescription.samples        = VK_SAMPLE_COUNT_1_BIT;
                attachmentDescription.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                attachmentDescription.storeOp        = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                attachmentDescription.stencilLoadOp  = firstTimeStencilAccess ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                attachmentDescription.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
                attachmentDescription.initialLayout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                attachmentDescription.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                firstTimeStencilAccess = false;

                attachmentDescriptions.push_back(attachmentDescription);
            }

            VkSubpassDescription subpassDescription;
            subpassDescription.flags                   = 0;
            subpassDescription.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpassDescription.inputAttachmentCount    = 0;
            subpassDescription.pInputAttachments       = nullptr;
            subpassDescription.colorAttachmentCount    = attachmentReferences.size() - depthAttachmentCount;
            subpassDescription.pColorAttachments       = attachmentReferences.data();
            subpassDescription.pResolveAttachments     = nullptr;
            subpassDescription.pDepthStencilAttachment = depthAttachmentCount ? &attachmentReferences.back() : nullptr;
            subpassDescription.preserveAttachmentCount = 0;
            subpassDescription.pPreserveAttachments    = nullptr;

            VkSubpassDependency subpassDependencies[2] = {};
            subpassDependencies[0].srcSubpass      = VK_SUBPASS_EXTERNAL;
            subpassDependencies[0].dstSubpass      = 0;
            subpassDependencies[0].srcStageMask    = VK_PIPELINE_STAGE_TRANSFER_BIT
                                                  | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                  | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                                  | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            subpassDependencies[0].dstStageMask    = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            subpassDependencies[0].srcAccessMask   = VK_ACCESS_TRANSFER_WRITE_BIT
                                                  | VK_ACCESS_SHADER_READ_BIT
                                                  | VK_ACCESS_SHADER_WRITE_BIT
                                                  | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            subpassDependencies[0].dstAccessMask   = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            subpassDependencies[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

            subpassDependencies[1].srcSubpass      = 0;
            subpassDependencies[1].dstSubpass      = VK_SUBPASS_EXTERNAL;
            subpassDependencies[1].srcStageMask    = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            subpassDependencies[1].dstStageMask    = VK_PIPELINE_STAGE_TRANSFER_BIT
                                                  | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                  | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                                  | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            subpassDependencies[1].srcAccessMask   = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            subpassDependencies[1].dstAccessMask   = VK_ACCESS_TRANSFER_READ_BIT
                                                  | VK_ACCESS_TRANSFER_WRITE_BIT
                                                  | VK_ACCESS_SHADER_READ_BIT
                                                  | VK_ACCESS_SHADER_WRITE_BIT
                                                  | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                                  | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            subpassDependencies[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

            VkRenderPassCreateInfo renderPassCreateInfo;
            renderPassCreateInfo.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            renderPassCreateInfo.pNext           = nullptr;
            renderPassCreateInfo.flags           = 0;
            renderPassCreateInfo.attachmentCount = attachmentDescriptions.size();
            renderPassCreateInfo.pAttachments    = attachmentDescriptions.data();
            renderPassCreateInfo.subpassCount    = 1;
            renderPassCreateInfo.pSubpasses      = &subpassDescription;
            renderPassCreateInfo.dependencyCount = 2;
            renderPassCreateInfo.pDependencies   = subpassDependencies;

            PassRuntime runtime = {};
            runtime.renderTargets = std::move(currentRenderTargets);
            runtime.vertexCount = pass.num_vertices == 0 ? 3 : pass.num_vertices;

            VkResult result = logicalDevice->vkd.CreateRenderPass(logicalDevice->device, &renderPassCreateInfo, nullptr, &runtime.renderPass);
            ASSERT_VULKAN(result);

            runtime.renderArea = scissor;
            runtime.clearValueCount = std::min<uint32_t>(attachmentDescriptions.size(), runtime.clearValues.size());

            if (pass.render_target_names[0].empty())
            {
                std::vector<VkImageView> backBufferImageViews = pass.srgb_write_enable ? backBufferImageViewsSRGB : backBufferImageViewsUNORM;
                std::vector<VkImageView> finalOutputImageViews = pass.srgb_write_enable ? outputImageViewsSRGB : outputImageViewsUNORM;
                std::vector<std::vector<VkImageView>> framebufferViews{
                    outputToBackBuffer ? backBufferImageViews : finalOutputImageViews};
                if (usesStencil && imageExtent.width == stencilExtent.width && imageExtent.height == stencilExtent.height)
                    framebufferViews.push_back(std::vector<VkImageView>(inputImages.size(), stencilImageView));
                runtime.framebuffers = createFramebuffers(
                    logicalDevice, runtime.renderPass, imageExtent, framebufferViews);
                runtime.writesOutput = true;
                runtime.overwritesOutput = scissor.extent.width == imageExtent.width
                    && scissor.extent.height == imageExtent.height
                    && !pass.blend_enable
                    && !pass.stencil_enable
                    && pass.color_write_mask == 0xFu
                    && runtime.vertexCount == 3;
                outputToBackBuffer = !outputToBackBuffer;
                runtime.switchSamplers = true;
            }
            else
            {
                runtime.framebuffers = createFramebuffers(logicalDevice, runtime.renderPass, scissor.extent, attachmentImageViews);
                runtime.switchSamplers = false;
            }

            VkPipelineShaderStageCreateInfo shaderStageCreateInfoVert = {};
            shaderStageCreateInfoVert.sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            shaderStageCreateInfoVert.stage               = VK_SHADER_STAGE_VERTEX_BIT;
            shaderStageCreateInfoVert.module              = shaderModule;
            shaderStageCreateInfoVert.pName               = pass.vs_entry_point.c_str();
            shaderStageCreateInfoVert.pSpecializationInfo = specMapEntrys.empty() ? nullptr : &specializationInfo;

            VkPipelineShaderStageCreateInfo shaderStageCreateInfoFrag = {};
            shaderStageCreateInfoFrag.sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            shaderStageCreateInfoFrag.stage               = VK_SHADER_STAGE_FRAGMENT_BIT;
            shaderStageCreateInfoFrag.module              = shaderModule;
            shaderStageCreateInfoFrag.pName               = pass.ps_entry_point.c_str();
            shaderStageCreateInfoFrag.pSpecializationInfo = specMapEntrys.empty() ? nullptr : &specializationInfo;

            VkPipelineShaderStageCreateInfo shaderStages[] = {shaderStageCreateInfoVert, shaderStageCreateInfoFrag};

            VkPipelineVertexInputStateCreateInfo vertexInputCreateInfo = {};
            vertexInputCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

            VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            switch (pass.topology)
            {
                case reshadefx::primitive_topology::point_list: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
                case reshadefx::primitive_topology::line_list: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
                case reshadefx::primitive_topology::line_strip: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
                case reshadefx::primitive_topology::triangle_list: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
                case reshadefx::primitive_topology::triangle_strip: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
                default: Logger::err("unsupported primitiv type" + convertToString((uint8_t) pass.topology)); break;
            }

            VkPipelineInputAssemblyStateCreateInfo inputAssemblyCreateInfo = {};
            inputAssemblyCreateInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            inputAssemblyCreateInfo.topology               = topology;
            inputAssemblyCreateInfo.primitiveRestartEnable = VK_FALSE;

            VkPipelineViewportStateCreateInfo viewportStateCreateInfo = {};
            viewportStateCreateInfo.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportStateCreateInfo.viewportCount = 1;
            viewportStateCreateInfo.pViewports    = &viewport;
            viewportStateCreateInfo.scissorCount  = 1;
            viewportStateCreateInfo.pScissors     = &scissor;

            VkPipelineRasterizationStateCreateInfo rasterizationCreateInfo = {};
            rasterizationCreateInfo.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rasterizationCreateInfo.depthClampEnable        = VK_FALSE;
            rasterizationCreateInfo.rasterizerDiscardEnable = VK_FALSE;
            rasterizationCreateInfo.polygonMode             = VK_POLYGON_MODE_FILL;
            rasterizationCreateInfo.cullMode                = VK_CULL_MODE_NONE;
            rasterizationCreateInfo.frontFace               = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rasterizationCreateInfo.lineWidth               = 1.0f;

            VkPipelineMultisampleStateCreateInfo multisampleCreateInfo = {};
            multisampleCreateInfo.sType                 = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            multisampleCreateInfo.rasterizationSamples  = VK_SAMPLE_COUNT_1_BIT;
            multisampleCreateInfo.sampleShadingEnable   = VK_FALSE;
            multisampleCreateInfo.minSampleShading      = 1.0f;
            multisampleCreateInfo.alphaToCoverageEnable = VK_FALSE;
            multisampleCreateInfo.alphaToOneEnable      = VK_FALSE;

            VkPipelineColorBlendStateCreateInfo colorBlendCreateInfo = {};
            colorBlendCreateInfo.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            colorBlendCreateInfo.logicOpEnable   = VK_FALSE;
            colorBlendCreateInfo.logicOp         = VK_LOGIC_OP_NO_OP;
            colorBlendCreateInfo.attachmentCount = attachmentBlendStates.size();
            colorBlendCreateInfo.pAttachments    = attachmentBlendStates.data();

            VkPipelineDynamicStateCreateInfo dynamicStateCreateInfo = {};
            dynamicStateCreateInfo.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dynamicStateCreateInfo.dynamicStateCount = 0;
            dynamicStateCreateInfo.pDynamicStates    = nullptr;

            VkPipelineDepthStencilStateCreateInfo depthStencilStateCreateInfo = {};
            depthStencilStateCreateInfo.sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencilStateCreateInfo.depthTestEnable       = VK_FALSE;
            depthStencilStateCreateInfo.depthWriteEnable      = VK_FALSE;
            depthStencilStateCreateInfo.depthCompareOp        = VK_COMPARE_OP_ALWAYS;
            depthStencilStateCreateInfo.depthBoundsTestEnable = VK_FALSE;
            depthStencilStateCreateInfo.stencilTestEnable     = pass.stencil_enable && depthAttachmentCount > 0;
            depthStencilStateCreateInfo.front.failOp          = convertReshadeStencilOp(pass.stencil_op_fail);
            depthStencilStateCreateInfo.front.passOp          = convertReshadeStencilOp(pass.stencil_op_pass);
            depthStencilStateCreateInfo.front.depthFailOp     = convertReshadeStencilOp(pass.stencil_op_depth_fail);
            depthStencilStateCreateInfo.front.compareOp       = convertReshadeCompareOp(pass.stencil_comparison_func);
            depthStencilStateCreateInfo.front.compareMask     = pass.stencil_read_mask;
            depthStencilStateCreateInfo.front.writeMask       = pass.stencil_write_mask;
            depthStencilStateCreateInfo.front.reference       = pass.stencil_reference_value;
            depthStencilStateCreateInfo.back                  = depthStencilStateCreateInfo.front;
            depthStencilStateCreateInfo.minDepthBounds        = 0.0f;
            depthStencilStateCreateInfo.maxDepthBounds        = 1.0f;

            VkGraphicsPipelineCreateInfo pipelineCreateInfo = {};
            pipelineCreateInfo.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            pipelineCreateInfo.stageCount          = 2;
            pipelineCreateInfo.pStages             = shaderStages;
            pipelineCreateInfo.pVertexInputState   = &vertexInputCreateInfo;
            pipelineCreateInfo.pInputAssemblyState = &inputAssemblyCreateInfo;
            pipelineCreateInfo.pViewportState      = &viewportStateCreateInfo;
            pipelineCreateInfo.pRasterizationState = &rasterizationCreateInfo;
            pipelineCreateInfo.pMultisampleState   = &multisampleCreateInfo;
            pipelineCreateInfo.pDepthStencilState  = &depthStencilStateCreateInfo;
            pipelineCreateInfo.pColorBlendState    = &colorBlendCreateInfo;
            pipelineCreateInfo.pDynamicState       = &dynamicStateCreateInfo;
            pipelineCreateInfo.layout              = pipelineLayout;
            pipelineCreateInfo.renderPass          = runtime.renderPass;
            pipelineCreateInfo.subpass             = 0;
            pipelineCreateInfo.basePipelineHandle  = VK_NULL_HANDLE;
            pipelineCreateInfo.basePipelineIndex   = -1;

            Logger::debug("creating graphics pipeline VS=" + pass.vs_entry_point + " PS=" + pass.ps_entry_point);
            result = logicalDevice->vkd.CreateGraphicsPipelines(
                logicalDevice->device, devicePipelineCache(logicalDevice), 1, &pipelineCreateInfo, nullptr, &runtime.pipeline);
            if (result != VK_SUCCESS)
            {
                std::string error = "CreateGraphicsPipelines failed for effect '" + effectName +
                                    "', pass VS='" + pass.vs_entry_point + "', PS='" + pass.ps_entry_point +
                                    "', VkResult=" + std::to_string(result);
                Logger::err(error);
                throw std::runtime_error(error);
            }

            Logger::debug("vertex   entry: " + pass.vs_entry_point);
            Logger::debug("fragment entry: " + pass.ps_entry_point);
                passRuntimes.push_back(std::move(runtime));
            }
        }

        needsSeedCopy = outputWrites == 0;
        bool seenOutputTarget[2] = {false, false};
        bool toBackBuffer = outputWrites % 2 == 0;
        for (const PassRuntime& runtime : passRuntimes)
        {
            if (!runtime.writesOutput)
                continue;
            const int target = toBackBuffer ? 0 : 1;
            if (!seenOutputTarget[target])
            {
                seenOutputTarget[target] = true;
                if (!runtime.overwritesOutput || sourceHasDiscard)
                    needsSeedCopy = true;
            }
            toBackBuffer = !toBackBuffer;
        }

        // Info, not debug, and deliberately here rather than in the destructor:
        // this line is how the smoke test proves an effect was really built
        // instead of the layer quietly falling back to the pass-through path.
        // The version of that assertion this replaces keyed off the destructor's
        // trace, which only appears if something tears the effect down -- and a
        // crash-only test cannot rely on a teardown happening, since the usual
        // outcome is vkcube being killed by the timeout. Reaching this point at
        // all means the shader was found, parsed, compiled, and turned into
        // render passes, which is the thing actually worth asserting.
        Logger::info("[effect-built] " + effectName + " passes=" + std::to_string(passRuntimes.size()));
        }
        catch (...)
        {
            releaseResources();
            throw;
        }
    }

    // Resolving the registry param per frame meant taking the registry mutex and
    // scanning effect then parameter name lists for every uniform of every
    // enabled effect. the registry bumps its generation when a reparse frees
    // params, so cache once here and rebuild when that generation moves.
    void ReshadeEffect::buildUiParamCache()
    {
        uiParamCache.clear();
        for (const auto& uniform : module.uniforms)
        {
            if (uniform.name.empty())
                continue;
            auto paramOpt = effectRegistry->getParameter(effectName, uniform.name);
            uiParamCache[uniform.name] = paramOpt ? *paramOpt : nullptr;
        }
        uiParamCacheGeneration = effectRegistry->parameterGeneration();
        uniformIsSource.assign(module.uniforms.size(), false);
        uniformShadows.assign(module.uniforms.size(), {});
        uniformTouched.assign(module.uniforms.size(), 0);
        for (size_t i = 0; i < module.uniforms.size(); ++i)
            uniformIsSource[i] = hasSourceAnnotation(module.uniforms[i]) ? 1 : 0;
    }

    void ReshadeEffect::updateEffect()
    {
        if (effectRegistry->parameterGeneration() != uiParamCacheGeneration)
            buildUiParamCache();

        if (stagingBufferMapped)
        {
            const size_t uniformCount = module.uniforms.size();
            for (size_t uniformIndex = 0; uniformIndex < uniformCount; ++uniformIndex)
            {
                const auto& uniform = module.uniforms[uniformIndex];
                if (uniformIndex < uniformIsSource.size() && uniformIsSource[uniformIndex])
                    continue;
                if (uniform.name.empty())
                    continue;

                EffectParam* registryParam = nullptr;
                if (auto it = uiParamCache.find(uniform.name); it != uiParamCache.end())
                    registryParam = it->second;
                uint8_t bytes[64];
                uint32_t written = 0;
                std::vector<uint8_t>* shadow = nullptr;
                uint8_t* touched = nullptr;
                if (uniformIndex < uniformShadows.size() && uniformIndex < uniformTouched.size())
                {
                    shadow = &uniformShadows[uniformIndex];
                    touched = &uniformTouched[uniformIndex];
                }

                bool shouldWrite = true;
                if (shadow && touched && *touched
                    && extractUniformValueBytes(registryParam, uniform, bytes, written)
                    && shadow->size() == written
                    && std::memcmp(shadow->data(), bytes, written) == 0)
                    shouldWrite = false;

                if (shouldWrite)
                {
                    if (registryParam)
                    {
                        maybeLogReshadeUiUniformWrite(effectName, uniform.name, *registryParam);
                        writeConfiguredUniformValue(stagingBufferMapped, uniform, registryParam);
                    }
                    else
                        writeDefaultUniformValue(stagingBufferMapped, uniform);

                    if (touched && extractUniformValueBytes(registryParam, uniform, bytes, written)
                        && shadow->size() == written)
                    {
                        shadow->assign(bytes, bytes + written);
                        *touched = 1;
                    }
                }
            }

            for (auto& uniform : uniforms)
                uniform->update(stagingBufferMapped);
            // HOST_COHERENT: no flush needed, GPU sees writes automatically
        }
    }

    void ReshadeEffect::useDepthImage(uint32_t imageIndex, VkImageView depthImageView, VkImageLayout depthImageLayout)
    {
        if (imageIndex >= inputImages.size() || imageIndex >= inputDescriptorSets.size() || imageIndex >= inputImageViewsUNORM.size())
            return;

        // Update DepthUniforms so bufready_depth reports correctly
        bool hasDepth = (depthImageView != VK_NULL_HANDLE);
        for (auto& uniform : uniforms)
        {
            auto* depthUniform = dynamic_cast<DepthUniform*>(uniform.get());
            if (depthUniform)
                depthUniform->setDepthAvailable(hasDepth);
        }

        std::vector<std::string> depthTextureNames;

        for (auto& texture : module.textures)
        {
            if (texture.semantic == "DEPTH")
            {
                depthTextureNames.push_back(texture.unique_name);
            }
        }

        for (size_t i = 0; i < module.samplers.size(); i++)
        {
            reshadefx::sampler_info info = module.samplers[i];
            for (auto& name : depthTextureNames)
            {
                if (info.texture_name == name)
                {
                    VkDescriptorImageInfo imageInfo;
                    imageInfo.sampler = module.samplers[i].storage ? VK_NULL_HANDLE : samplers[i];
                    // Use a input image if there is no depth image to prevent a crash
                    imageInfo.imageView   = depthImageView ? depthImageView : inputImageViewsUNORM[imageIndex];
                    imageInfo.imageLayout = module.samplers[i].storage
                        ? VK_IMAGE_LAYOUT_GENERAL
                        : (depthImageView ? depthImageLayout : VK_IMAGE_LAYOUT_GENERAL);

                    VKINTOX_LOG_DEBUG([&](std::string& s) {
                        s = "useDepthImage: effect=" + effectName
                            + " imageIndex=" + std::to_string(imageIndex)
                            + " binding=" + std::to_string(i)
                            + " texture=" + name
                            + " hasDepth=" + std::string(depthImageView ? "true" : "false")
                            + " imageView=" + convertToString(imageInfo.imageView)
                            + " imageLayout=" + convertToString(imageInfo.imageLayout);
                    });

                    VkWriteDescriptorSet writeDescriptorSet = {};

                    writeDescriptorSet.sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    writeDescriptorSet.pNext            = nullptr;
                    writeDescriptorSet.dstSet           = inputDescriptorSets[imageIndex];
                    writeDescriptorSet.dstBinding       = i;
                    writeDescriptorSet.dstArrayElement  = 0;
                    writeDescriptorSet.descriptorCount  = 1;
                    writeDescriptorSet.descriptorType =
                        module.samplers[i].storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    writeDescriptorSet.pImageInfo       = &imageInfo;
                    writeDescriptorSet.pBufferInfo      = nullptr;
                    writeDescriptorSet.pTexelBufferView = nullptr;

                    logicalDevice->vkd.UpdateDescriptorSets(logicalDevice->device, 1, &writeDescriptorSet, 0, nullptr);
                    if (outputWrites > 1 && imageIndex < backBufferDescriptorSets.size())
                    {
                        writeDescriptorSet.dstSet = backBufferDescriptorSets[imageIndex];
                        logicalDevice->vkd.UpdateDescriptorSets(logicalDevice->device, 1, &writeDescriptorSet, 0, nullptr);
                    }
                    if (outputWrites > 2 && imageIndex < outputDescriptorSets.size())
                    {
                        writeDescriptorSet.dstSet = outputDescriptorSets[imageIndex];
                        logicalDevice->vkd.UpdateDescriptorSets(logicalDevice->device, 1, &writeDescriptorSet, 0, nullptr);
                    }
                    break;
                }
            }
        }
    }
    void ReshadeEffect::applyEffect(uint32_t imageIndex, VkCommandBuffer commandBuffer)
    {
        const VkPipelineStageFlags shaderStages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        const VkPipelineStageFlags transferStage = VK_PIPELINE_STAGE_TRANSFER_BIT;

        VkImageCopy fullCopyRegion = {};
        fullCopyRegion.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        fullCopyRegion.srcSubresource.mipLevel = 0;
        fullCopyRegion.srcSubresource.baseArrayLayer = 0;
        fullCopyRegion.srcSubresource.layerCount = 1;
        fullCopyRegion.dstSubresource = fullCopyRegion.srcSubresource;
        fullCopyRegion.extent = {imageExtent.width, imageExtent.height, 1};

        VkImageMemoryBarrier memoryBarrier;
        memoryBarrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        memoryBarrier.pNext               = nullptr;
        memoryBarrier.srcAccessMask       = 0;
        memoryBarrier.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        memoryBarrier.oldLayout           = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        memoryBarrier.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        memoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        memoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        memoryBarrier.image               = inputImages[imageIndex];

        memoryBarrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        memoryBarrier.subresourceRange.baseMipLevel   = 0;
        memoryBarrier.subresourceRange.levelCount     = 1;
        memoryBarrier.subresourceRange.baseArrayLayer = 0;
        memoryBarrier.subresourceRange.layerCount     = 1;

        VkImageMemoryBarrier secondBarrier;
        secondBarrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        secondBarrier.pNext               = nullptr;
        secondBarrier.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        secondBarrier.dstAccessMask       = 0;
        secondBarrier.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        secondBarrier.newLayout           = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        secondBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        secondBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        secondBarrier.image               = inputImages[imageIndex];

        secondBarrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        secondBarrier.subresourceRange.baseMipLevel   = 0;
        secondBarrier.subresourceRange.levelCount     = 1;
        secondBarrier.subresourceRange.baseArrayLayer = 0;
        secondBarrier.subresourceRange.layerCount     = 1;

        if (needsSeedCopy)
        {
            // Transition input image for seed copy.
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, transferStage, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);

            // Seed output image from current input so backbuffer/load-based passes never start from undefined data.
            memoryBarrier.image = outputImages[imageIndex];
            memoryBarrier.oldLayout = outputImageInitialized[imageIndex] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED;
            memoryBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            memoryBarrier.srcAccessMask = 0;
            memoryBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, transferStage, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);

            logicalDevice->vkd.CmdCopyImage(commandBuffer,
                                             inputImages[imageIndex],
                                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                             outputImages[imageIndex],
                                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             1,
                                             &fullCopyRegion);

            if (outputWrites > 1)
            {
                memoryBarrier.image = backBufferImages[imageIndex];
                memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                memoryBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                memoryBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                memoryBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                logicalDevice->vkd.CmdPipelineBarrier(
                    commandBuffer,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | shaderStages,
                    transferStage,
                    0,
                    0,
                    nullptr,
                    0,
                    nullptr,
                    1,
                    &memoryBarrier);

                logicalDevice->vkd.CmdCopyImage(commandBuffer,
                                                 inputImages[imageIndex],
                                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                 backBufferImages[imageIndex],
                                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                 1,
                                                 &fullCopyRegion);
            }

            // Used to make the image accessible by shaders after seed copy.
            secondBarrier.image = inputImages[imageIndex];
            memoryBarrier.image = inputImages[imageIndex];
            memoryBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, transferStage, shaderStages, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);
            memoryBarrier.image     = outputImages[imageIndex];
            memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            memoryBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, transferStage, shaderStages, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);
            if (outputWrites > 1)
            {
                memoryBarrier.image = backBufferImages[imageIndex];
                memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                memoryBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                logicalDevice->vkd.CmdPipelineBarrier(commandBuffer,
                                                       transferStage,
                                                       shaderStages,
                                                       0,
                                                       0,
                                                       nullptr,
                                                       0,
                                                       nullptr,
                                                       1,
                                                       &memoryBarrier);
            }
        }
        else
        {
            memoryBarrier.image = inputImages[imageIndex];
            memoryBarrier.srcAccessMask = 0;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, shaderStages, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);

            memoryBarrier.image = outputImages[imageIndex];
            memoryBarrier.srcAccessMask = 0;
            memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            memoryBarrier.oldLayout = outputImageInitialized[imageIndex] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED;
            memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            logicalDevice->vkd.CmdPipelineBarrier(
                commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, shaderStages, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);

            if (outputWrites > 1)
            {
                memoryBarrier.image = backBufferImages[imageIndex];
                memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                memoryBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                memoryBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                logicalDevice->vkd.CmdPipelineBarrier(
                    commandBuffer,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | shaderStages,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | shaderStages,
                    0,
                    0,
                    nullptr,
                    0,
                    nullptr,
                    1,
                    &memoryBarrier);
            }
        }
        outputImageInitialized[imageIndex] = true;

        if (usesStencil)
        {
            // stencil image
            memoryBarrier.image                       = stencilImage;
            memoryBarrier.srcAccessMask               = 0;
            memoryBarrier.dstAccessMask               = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            memoryBarrier.oldLayout                   = VK_IMAGE_LAYOUT_UNDEFINED;
            memoryBarrier.newLayout                   = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            memoryBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT | VK_IMAGE_ASPECT_DEPTH_BIT;

            logicalDevice->vkd.CmdPipelineBarrier(commandBuffer,
                                                   VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                                   VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                                   0,
                                                   0,
                                                   nullptr,
                                                   0,
                                                   nullptr,
                                                   1,
                                                   &memoryBarrier);
        }

        // texture-less effects (uniforms only) leave the image-sampler set
        // empty; nothing to bind then, and set 1 of the pipeline layout goes
        // unused
        const bool bindSamplerSet = !inputDescriptorSets.empty();
        VkDescriptorSet currentSamplerSet = bindSamplerSet ? inputDescriptorSets[imageIndex] : VK_NULL_HANDLE;
        bool backBufferNext = outputWrites % 2 == 0;
        for (size_t i = 0; i < passRuntimes.size(); i++)
        {
            auto& runtime = passRuntimes[i];
            if (runtime.isCompute)
            {
                if (bindSamplerSet)
                {
                    logicalDevice->vkd.CmdBindDescriptorSets(
                        commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 1, 1, &currentSamplerSet, 0, nullptr);
                }
                if (bufferSize)
                {
                    logicalDevice->vkd.CmdBindDescriptorSets(
                        commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &bufferDescriptorSet, 0, nullptr);
                }

                logicalDevice->vkd.CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, runtime.pipeline);
                logicalDevice->vkd.CmdDispatch(commandBuffer, runtime.dispatchSizeX, runtime.dispatchSizeY, runtime.dispatchSizeZ);
            }
            else
            {
                if (bindSamplerSet)
                {
                    logicalDevice->vkd.CmdBindDescriptorSets(
                        commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 1, 1, &currentSamplerSet, 0, nullptr);
                }
                if (bufferSize)
                {
                    logicalDevice->vkd.CmdBindDescriptorSets(
                        commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &bufferDescriptorSet, 0, nullptr);
                }

                VkRenderPassBeginInfo renderPassBeginInfo = {};
                renderPassBeginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                renderPassBeginInfo.renderPass = runtime.renderPass;
                renderPassBeginInfo.framebuffer = runtime.framebuffers[imageIndex];
                renderPassBeginInfo.renderArea = runtime.renderArea;
                renderPassBeginInfo.clearValueCount = runtime.clearValueCount;
                renderPassBeginInfo.pClearValues = runtime.clearValues.data();

                logicalDevice->vkd.CmdBeginRenderPass(commandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
                logicalDevice->vkd.CmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, runtime.pipeline);
                logicalDevice->vkd.CmdDraw(commandBuffer, runtime.vertexCount, 1, 0, 0);
                logicalDevice->vkd.CmdEndRenderPass(commandBuffer);

                if (runtime.switchSamplers && outputWrites > 1)
                {
                    if (backBufferNext)
                    {
                        if (imageIndex < backBufferDescriptorSets.size())
                            currentSamplerSet = backBufferDescriptorSets[imageIndex];
                    }
                    else if (outputWrites > 2 && imageIndex < outputDescriptorSets.size())
                    {
                        currentSamplerSet = outputDescriptorSets[imageIndex];
                    }
                    backBufferNext = !backBufferNext;
                }

                for (const auto& renderTarget : runtime.renderTargets)
                {
                    generateMipMaps(
                        logicalDevice, commandBuffer, textureImages[renderTarget][0], textureExtents[renderTarget], textureMipLevels[renderTarget]);
                }
            }

            VkMemoryBarrier passMemoryBarrier = {};
            passMemoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            passMemoryBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            passMemoryBarrier.dstAccessMask =
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            logicalDevice->vkd.CmdPipelineBarrier(commandBuffer,
                                                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | shaderStages,
                                                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | shaderStages,
                                                   0,
                                                   1,
                                                   &passMemoryBarrier,
                                                   0,
                                                   nullptr,
                                                   0,
                                                   nullptr);
        }

        logicalDevice->vkd.CmdPipelineBarrier(commandBuffer, shaderStages, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &secondBarrier);
        secondBarrier.image = outputImages[imageIndex];
        secondBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        logicalDevice->vkd.CmdPipelineBarrier(commandBuffer, shaderStages, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &secondBarrier);
    }

    std::vector<std::unique_ptr<EffectParam>> ReshadeEffect::getParameters() const
    {
        std::vector<std::unique_ptr<EffectParam>> params;

        // Helper lambdas
        auto findAnnotation = [](const auto& annotations, const std::string& name) {
            return std::find_if(annotations.begin(), annotations.end(),
                [&name](const auto& a) { return a.name == name; });
        };

        auto getAnnotationFloat = [](const auto& annotation) {
            return annotation.type.is_floating_point()
                ? annotation.value.as_float[0]
                : static_cast<float>(annotation.value.as_int[0]);
        };

        auto getAnnotationInt = [](const auto& annotation) {
            return annotation.type.is_integral()
                ? annotation.value.as_int[0]
                : static_cast<int>(annotation.value.as_float[0]);
        };

        auto parseNullSeparatedString = [](const std::string& str) {
            std::vector<std::string> items;
            size_t start = 0;
            for (size_t i = 0; i <= str.size(); i++)
            {
                if (i == str.size() || str[i] == '\0')
                {
                    if (i > start)
                        items.push_back(str.substr(start, i - start));
                    start = i + 1;
                }
            }
            return items;
        };

        for (const auto& spec : module.spec_constants)
        {
            // Skip uniforms with "source" annotation (auto-updated like frametime)
            if (findAnnotation(spec.annotations, "source") != spec.annotations.end())
                continue;

            // Skip if no name (can't be configured)
            if (spec.name.empty())
                continue;
            // Skip VKIntox-internal runtime specialization constants.
            if (spec.name.rfind("__vkintox_", 0) == 0)
                continue;

            // Get common annotations
            auto labelIt = findAnnotation(spec.annotations, "ui_label");
            std::string label = (labelIt != spec.annotations.end()) ? labelIt->value.string_data : spec.name;

            auto tooltipIt = findAnnotation(spec.annotations, "ui_tooltip");
            std::string tooltip = (tooltipIt != spec.annotations.end()) ? tooltipIt->value.string_data : "";

            auto typeIt = findAnnotation(spec.annotations, "ui_type");
            std::string uiType = (typeIt != spec.annotations.end()) ? typeIt->value.string_data : "";

            // Get current value from EffectRegistry (the single source of truth)
            // unwrapped once here because the branches below dynamic_cast it
            // repeatedly; the registry call itself still returns an optional, so
            // "no such parameter" stays in the type at the boundary
            auto registryParamOpt = effectRegistry->getParameter(effectName, spec.name);
            EffectParam* registryParam = registryParamOpt ? *registryParamOpt : nullptr;

            // Create appropriate subclass based on spec type
            if (spec.type.is_floating_point())
            {
                auto p = std::make_unique<FloatParam>();
                p->effectName = effectName;
                p->name = spec.name;
                p->label = label;
                p->tooltip = tooltip;
                p->uiType = uiType;
                p->defaultValue = spec.initializer_value.as_float[0];
                // Get value from registry if available
                if (auto* rp = dynamic_cast<FloatParam*>(registryParam))
                    p->value = rp->value;
                else
                    p->value = p->defaultValue;

                auto minIt = findAnnotation(spec.annotations, "ui_min");
                auto maxIt = findAnnotation(spec.annotations, "ui_max");
                if (minIt != spec.annotations.end())
                    p->minValue = getAnnotationFloat(*minIt);
                if (maxIt != spec.annotations.end())
                    p->maxValue = getAnnotationFloat(*maxIt);

                auto stepIt = findAnnotation(spec.annotations, "ui_step");
                if (stepIt != spec.annotations.end())
                    p->step = getAnnotationFloat(*stepIt);

                params.push_back(std::move(p));
            }
            else if (spec.type.is_boolean())
            {
                auto p = std::make_unique<BoolParam>();
                p->effectName = effectName;
                p->name = spec.name;
                p->label = label;
                p->tooltip = tooltip;
                p->uiType = uiType;
                p->defaultValue = (spec.initializer_value.as_uint[0] != 0);
                // Get value from registry if available
                if (auto* rp = dynamic_cast<BoolParam*>(registryParam))
                    p->value = rp->value;
                else
                    p->value = p->defaultValue;

                params.push_back(std::move(p));
            }
            else if (spec.type.is_integral())
            {
                auto p = std::make_unique<IntParam>();
                p->effectName = effectName;
                p->name = spec.name;
                p->label = label;
                p->tooltip = tooltip;
                p->uiType = uiType;
                p->defaultValue = spec.initializer_value.as_int[0];
                // Get value from registry if available
                if (auto* rp = dynamic_cast<IntParam*>(registryParam))
                    p->value = rp->value;
                else
                    p->value = p->defaultValue;

                auto minIt = findAnnotation(spec.annotations, "ui_min");
                auto maxIt = findAnnotation(spec.annotations, "ui_max");
                if (minIt != spec.annotations.end())
                    p->minValue = getAnnotationInt(*minIt);
                if (maxIt != spec.annotations.end())
                    p->maxValue = getAnnotationInt(*maxIt);

                auto stepIt = findAnnotation(spec.annotations, "ui_step");
                if (stepIt != spec.annotations.end())
                    p->step = getAnnotationFloat(*stepIt);

                auto itemsIt = findAnnotation(spec.annotations, "ui_items");
                if (itemsIt != spec.annotations.end())
                    p->items = parseNullSeparatedString(itemsIt->value.string_data);

                params.push_back(std::move(p));
            }
        }

        return params;
    }

    // Registration order within a phase is the reverse of release order, because
    // the queue releases equal phases newest-first. So a dependent object has to be
    // registered AFTER the thing it depends on: images before their views, memory
    // before both. Getting this backwards is silent until a driver dereferences
    // freed memory, which is why it is stated here rather than left to the reader.
    void ReshadeEffect::releaseResources()
    {
        if (!logicalDevice || logicalDevice->device == VK_NULL_HANDLE)
            return;

        Logger::info("[DESTROY-TRACE] ~ReshadeEffect start: " + effectName + " passRuntimes=" + std::to_string(passRuntimes.size()));

        auto queue = DeferredDestroyQueue::instance().forOwner(logicalDevice);
        auto  device = logicalDevice->device;
        auto& vkd    = logicalDevice->vkd;

        // ---- Resource phase, registered bottom-up so views precede images ----

        // memory first: it backs everything below it, so it must be released last.
        // Lambdas capture by value from locals only, so every handle is copied out
        // of the member first -- capturing the member itself would be a dangling
        // read of a half-destroyed object, and capturing `this` would defeat the
        // point of deferring.
        for (auto memory : textureMemory)
        {
            if (memory != VK_NULL_HANDLE)
                queue.push(DestroyPhase::Memory, [vkd, device, memory] { vkd.FreeMemory(device, memory, nullptr); });
        }
        const VkDeviceMemory stagingMemory = stagingBufferMemory;
        if (stagingMemory != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Memory, [vkd, device, stagingMemory] { vkd.FreeMemory(device, stagingMemory, nullptr); });

        // the unmap has to happen before the memory goes, and it is a live call on
        // the device, so it stays inline rather than being deferred
        if (stagingBufferMapped)
            vkd.UnmapMemory(device, stagingBufferMemory);

        for (auto image : collectOwnedImages())
            queue.push(DestroyPhase::Resource, [vkd, device, image] { vkd.DestroyImage(device, image, nullptr); });

        // views after the images, so the reverse-order release destroys them first
        for (auto view : collectOwnedImageViews())
            queue.push(DestroyPhase::Resource, [vkd, device, view] { vkd.DestroyImageView(device, view, nullptr); });

        for (auto sampler : samplers)
        {
            if (sampler != VK_NULL_HANDLE)
                queue.push(DestroyPhase::Resource, [vkd, device, sampler] { vkd.DestroySampler(device, sampler, nullptr); });
        }

        const VkBuffer     buffer     = stagingBuffer;
        const VkShaderModule module     = shaderModule;
        if (buffer != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Resource, [vkd, device, buffer] { vkd.DestroyBuffer(device, buffer, nullptr); });
        if (module != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Resource, [vkd, device, module] { vkd.DestroyShaderModule(device, module, nullptr); });

        // ---- Layout phase: pipeline layout and descriptor set layouts ----
        // The pipeline layout names the descriptor set layouts, so it is registered
        // last of the three and therefore released first.
        const VkDescriptorSetLayout uniformLayout  = uniformDescriptorSetLayout;
        const VkDescriptorSetLayout samplerLayout  = imageSamplerDescriptorSetLayout;
        const VkPipelineLayout      pipelineLay    = pipelineLayout;
        if (uniformLayout != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Layout, [vkd, device, uniformLayout] { vkd.DestroyDescriptorSetLayout(device, uniformLayout, nullptr); });
        if (samplerLayout != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Layout, [vkd, device, samplerLayout] { vkd.DestroyDescriptorSetLayout(device, samplerLayout, nullptr); });
        if (pipelineLay != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Layout, [vkd, device, pipelineLay] { vkd.DestroyPipelineLayout(device, pipelineLay, nullptr); });

        // ---- Descriptor phase: the pool implicitly frees its sets ----
        const VkDescriptorPool pool = descriptorPool;
        if (pool != VK_NULL_HANDLE)
            queue.push(DestroyPhase::Descriptor, [vkd, device, pool] { vkd.DestroyDescriptorPool(device, pool, nullptr); });

        // ---- RenderPass phase: framebuffers before the passes they were built from ----
        for (auto& passRuntime : passRuntimes)
        {
            for (auto framebuffer : passRuntime.framebuffers)
            {
                if (framebuffer != VK_NULL_HANDLE)
                    queue.push(DestroyPhase::RenderPass, [vkd, device, framebuffer] { vkd.DestroyFramebuffer(device, framebuffer, nullptr); });
            }
            if (passRuntime.renderPass != VK_NULL_HANDLE)
                queue.push(DestroyPhase::RenderPass, [vkd, device, renderPass = passRuntime.renderPass] { vkd.DestroyRenderPass(device, renderPass, nullptr); });
        }

        // ---- Pipeline phase: the pipeline references its layout and its stages ----
        for (auto& passRuntime : passRuntimes)
        {
            if (passRuntime.pipeline != VK_NULL_HANDLE)
                queue.push(DestroyPhase::Pipeline, [vkd, device, pipeline = passRuntime.pipeline] { vkd.DestroyPipeline(device, pipeline, nullptr); });
        }

        Logger::info("[DESTROY-TRACE] ~ReshadeEffect complete: handed " + std::to_string(queue.pending()) + " releases to the queue");
    }

    // The same handle is stored in several members -- a COLOR and a DEPTH texture
    // can share an image view, and back buffer views are also reachable through the
    // texture maps. Releasing them in per-member loops double-frees, which the
    // NVIDIA driver does not survive, so every release goes through these dedup
    // sets instead.
    std::set<VkImageView> ReshadeEffect::collectOwnedImageViews() const
    {
        std::set<VkImageView> all;

        auto collectViews = [&all](const std::vector<VkImageView>& views)
        {
            for (auto v : views)
                if (v != VK_NULL_HANDLE)
                    all.insert(v);
        };
        auto collectViewMap = [&all](const std::unordered_map<std::string, std::vector<VkImageView>>& map)
        {
            for (auto& kv : map)
                for (auto v : kv.second)
                    if (v != VK_NULL_HANDLE)
                        all.insert(v);
        };

        collectViews(inputImageViewsSRGB);
        collectViews(inputImageViewsUNORM);
        collectViews(outputImageViewsSRGB);
        collectViews(outputImageViewsUNORM);
        collectViews(backBufferImageViewsSRGB);
        collectViews(backBufferImageViewsUNORM);
        collectViewMap(textureImageViewsSRGB);
        collectViewMap(textureImageViewsUNORM);
        collectViewMap(renderImageViewsSRGB);
        collectViewMap(renderImageViewsUNORM);
        if (stencilImageView != VK_NULL_HANDLE)
            all.insert(stencilImageView);

        return all;
    }

    std::set<VkImage> ReshadeEffect::collectOwnedImages() const
    {
        std::set<VkImage> all;
        for (auto& kv : textureImages)
            for (auto img : kv.second)
                if (img != VK_NULL_HANDLE)
                    all.insert(img);
        for (auto img : backBufferImages)
            if (img != VK_NULL_HANDLE)
                all.insert(img);
        if (stencilImage != VK_NULL_HANDLE)
            all.insert(stencilImage);
        return all;
    }

    ReshadeEffect::~ReshadeEffect()
    {
        // Everything is handed to the deferred queue rather than released here.
        // The device guard moved into releaseResources() with the rest of the
        // logic; keeping it in one place is the point, since a null device is a
        // real case here: the VkDevice can be destroyed before every
        // shared_ptr<Effect> reference drops, on teardown paths where the
        // swapchain is destroyed and recreated before a frame ever renders.
        releaseResources();
    }

    void ReshadeEffect::createReshadeModule()
    {
        reshadefx::preprocessor preprocessor;
        // Compatibility target for effect feature branches. 60000 is ReShade
        // 6.0; VKIntox intentionally does not advertise a newer effect ABI.
        preprocessor.add_macro_definition("__RESHADE__", "60000");
        preprocessor.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "0");
        preprocessor.add_macro_definition("__RENDERER__", "0x20000");

        VkPhysicalDeviceProperties deviceProperties = {};
        if (logicalDevice)
            logicalDevice->vki.GetPhysicalDeviceProperties(logicalDevice->physicalDevice, &deviceProperties);
        preprocessor.add_macro_definition("__VENDOR__", std::to_string(deviceProperties.vendorID));
        preprocessor.add_macro_definition("__DEVICE__", std::to_string(deviceProperties.deviceID));
        preprocessor.add_macro_definition("__APPLICATION__", std::to_string(applicationHash()));

        preprocessor.add_macro_definition("BUFFER_WIDTH", std::to_string(imageExtent.width));
        preprocessor.add_macro_definition("BUFFER_HEIGHT", std::to_string(imageExtent.height));
        preprocessor.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
        preprocessor.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
        const uint32_t colorSpaceMacro = reshadeColorSpace(inputOutputColorSpace);
        const uint32_t colorFormatMacro = reshadeColorFormat(inputOutputFormatUNORM);
        const uint32_t colorDepthMacro = (inputOutputFormatUNORM == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
                                          inputOutputFormatUNORM == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 10 : 8;
        preprocessor.add_macro_definition("BUFFER_COLOR_SPACE", std::to_string(colorSpaceMacro));
        preprocessor.add_macro_definition("BUFFER_COLOR_FORMAT", std::to_string(colorFormatMacro));
        preprocessor.add_macro_definition("BUFFER_COLOR_DEPTH", std::to_string(colorDepthMacro));
        preprocessor.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", std::to_string(colorDepthMacro));

        Logger::debug("reshade ABI macros: renderer=0x20000 vendor=" + std::to_string(deviceProperties.vendorID) +
                      " device=" + std::to_string(deviceProperties.deviceID) +
                      " application=" + std::to_string(applicationHash()) +
                      " color_space=" + std::to_string(colorSpaceMacro) +
                      " color_format=" + std::to_string(colorFormatMacro) +
                      " color_depth=" + std::to_string(colorDepthMacro));
        
        // Pass the static source encoding to ReShade so effects interpret the
        // resolved depth correctly. The user's invert/flip/flop transforms are
        // runtime resolve push constants and must not be baked in as macros:
        // doing both meant a chain reload recompiled the effects and cancelled
        // the transform that was already applied to the depth image.
        const int depthMode = settingsManager.getDepthSourceChannel();
        addReshadeDepthMacros(preprocessor, depthMode);

        // Keep runtime compilation behavior aligned with reshade_parser
        // compatibility shims. The native intrinsics handle the rest.
        preprocessor.append_string(
            "#define storage1D storage\n"
            "#define float2x3 matrix<float, 2, 3>\n"
            "#define float2x4 matrix<float, 2, 4>\n"
            "#define float3x2 matrix<float, 3, 2>\n"
            "#define float3x4 matrix<float, 3, 4>\n"
            "#define float4x2 matrix<float, 4, 2>\n"
            "#define float4x3 matrix<float, 4, 3>\n");

        // Add custom preprocessor definitions (user-configurable macros)
        for (const auto& def : customPreprocessorDefs)
        {
            preprocessor.add_macro_definition(def.name, def.value);
            Logger::debug("  custom macro: " + def.name + " = " + def.value);
        }

        // Add all discovered shader paths from shader manager
        ShaderManagerConfig shaderMgrConfig = ConfigSerializer::loadShaderManagerConfig();
        for (const auto& path : ConfigSerializer::expandShaderIncludePaths(shaderMgrConfig.discoveredShaderPaths))
            preprocessor.add_include_path(path);

        // Use provided effectPath, or try to find it in discovered shader paths
        std::string shaderPath = this->effectPath;
        if (shaderPath.empty())
        {
            shaderPath = effectRegistry->getEffectFilePath(effectName);
            if (shaderPath.empty())
            {
                // Search discovered shader paths for the effect
                for (const auto& searchPath : shaderMgrConfig.discoveredShaderPaths)
                {
                    std::string candidate = searchPath + "/" + effectName + ".fx";
                    if (std::filesystem::exists(candidate))
                    {
                        shaderPath = candidate;
                        break;
                    }
                    candidate = searchPath + "/" + effectName;
                    if (std::filesystem::exists(candidate))
                    {
                        shaderPath = candidate;
                        break;
                    }
                }
            }
        }

        if (shaderPath.empty() || !preprocessor.append_file(shaderPath))
        {
            Logger::err("failed to load shader file: " + shaderPath);
            Logger::err("Does the filepath exist and does it not include spaces?");
            throw std::runtime_error("failed to load shader: " + effectName);
        }

        reshadefx::parser parser;

        std::string errors = preprocessor.errors();
        if (!errors.empty())
            Logger::err(errors);

        const RuntimeCodegenPolicy runtimePolicy = selectRuntimeCodegenPolicy(logicalDevice, bakedUniformCodegen);
        disableComputePipelineOptimization = runtimePolicy.disableComputePipelineOptimization;
        Logger::debug("runtime codegen policy: local_size_id=" + std::to_string(runtimePolicy.useLocalSizeId ? 1 : 0) +
                      " uniform_spec_constants=" + std::to_string(runtimePolicy.useUniformSpecConstants ? 1 : 0) +
                      " debug_info=" + std::to_string(runtimePolicy.emitDebugInfo ? 1 : 0) +
                      " disable_compute_opt=" + std::to_string(runtimePolicy.disableComputePipelineOptimization ? 1 : 0));

        // The preprocessor output has every include and macro folded in, so its
        // hash is a complete cache key: an edited include or a changed macro
        // misses and recompiles, an unchanged effect is reused across reloads.
        // That reuse is what keeps a chain rebuild from re-parsing every effect.
        std::string preprocessedSource = std::move(preprocessor.output());
        const uint64_t sourceHash = hashBytes(preprocessedSource.data(), preprocessedSource.size());
        const uint32_t codegenFlags =
            (runtimePolicy.useLocalSizeId ? 1u : 0u) |
            (runtimePolicy.useUniformSpecConstants ? 2u : 0u) |
            (runtimePolicy.emitDebugInfo ? 4u : 0u);

        static CompileCache<reshadefx::module> s_moduleCache(64);
        const CompileCache<reshadefx::module>::Key cacheKey{sourceHash, codegenFlags};

        if (s_moduleCache.lookup(cacheKey, module))
        {
            Logger::debug("reshade compile cache hit for " + effectName);
        }
        else
        {
            std::unique_ptr<reshadefx::codegen> codegen(reshadefx::create_codegen_spirv(
                true /* vulkan semantics */,
                runtimePolicy.emitDebugInfo,
                runtimePolicy.useUniformSpecConstants,
                true /* flip vertex shader */,
                runtimePolicy.useLocalSizeId));

            if (!parser.parse(std::move(preprocessedSource), codegen.get()))
            {
                errors = parser.errors();
                if (!errors.empty())
                    Logger::err(errors);
                throw std::runtime_error("failed to compile shader: " + effectName);
            }

            errors = parser.errors();
            if (!errors.empty())
            {
                if (hasFatalCompilerDiagnostics(errors))
                {
                    Logger::err(errors);
                    throw std::runtime_error("failed to compile shader: " + effectName);
                }

                Logger::warn(errors);
            }

            codegen->write_result(module);
            s_moduleCache.store(cacheKey, module);
        }

        if (module.techniques.empty())
        {
            Logger::err("shader has no techniques: " + effectName);
            throw std::runtime_error("shader has no techniques: " + effectName);
        }
        else if (module.techniques.size() > 1)
        {
            std::string names;
            for (const auto& technique : module.techniques)
            {
                if (!names.empty())
                    names += ", ";
                names += technique.name;
            }
            Logger::info("shader runs " + std::to_string(module.techniques.size()) +
                         " techniques (" + names + "): " + effectName);
        }

        if (module.spirv.empty())
        {
            Logger::err("shader produced empty SPIR-V: " + effectName);
            throw std::runtime_error("shader produced empty SPIR-V: " + effectName);
        }
        if (bakedUniformCodegen)
            hasBakeableUniforms = !module.spec_constants.empty();
        else
            hasBakeableUniforms = std::any_of(module.uniforms.begin(), module.uniforms.end(), [](const reshadefx::uniform_info& u) {
                return !u.name.empty() && u.offset != 0xFFFFFFFFu &&
                       std::none_of(u.annotations.begin(), u.annotations.end(), [](const auto& a) {
                           return a.name == "source";
                       });
            });

        VkShaderModuleCreateInfo shaderCreateInfo;
        shaderCreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shaderCreateInfo.pNext    = nullptr;
        shaderCreateInfo.flags    = 0;
        shaderCreateInfo.codeSize = module.spirv.size() * sizeof(uint32_t);
        shaderCreateInfo.pCode    = module.spirv.data();

        VkResult result = logicalDevice->vkd.CreateShaderModule(logicalDevice->device, &shaderCreateInfo, nullptr, &shaderModule);
        if (result != VK_SUCCESS)
        {
            Logger::err("failed to create shader module for: " + effectName);
            throw std::runtime_error("VkCreateShaderModule failed for: " + effectName);
        }

        Logger::debug("created reshade shaderModule");
    }

    VkFormat ReshadeEffect::convertReshadeFormat(reshadefx::texture_format texFormat) const
    {
        switch (texFormat)
        {
            case reshadefx::texture_format::r8: return VK_FORMAT_R8_UNORM;
            case reshadefx::texture_format::r16: return VK_FORMAT_R16_UNORM;
            case reshadefx::texture_format::r16f: return VK_FORMAT_R16_SFLOAT;
            case reshadefx::texture_format::r32f: return VK_FORMAT_R32_SFLOAT;
            case reshadefx::texture_format::r32i: return VK_FORMAT_R32_SINT;
            case reshadefx::texture_format::rg8: return VK_FORMAT_R8G8_UNORM;
            case reshadefx::texture_format::rg16: return VK_FORMAT_R16G16_UNORM;
            case reshadefx::texture_format::rg16f: return VK_FORMAT_R16G16_SFLOAT;
            case reshadefx::texture_format::rg32f: return VK_FORMAT_R32G32_SFLOAT;
            case reshadefx::texture_format::rgba8: return VK_FORMAT_R8G8B8A8_UNORM;
            case reshadefx::texture_format::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
            case reshadefx::texture_format::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
            case reshadefx::texture_format::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
            case reshadefx::texture_format::rgb10a2: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            case reshadefx::texture_format::r32u: return VK_FORMAT_R32_UINT;
            default: return VK_FORMAT_UNDEFINED;
        }
    }

    VkCompareOp ReshadeEffect::convertReshadeCompareOp(reshadefx::pass_stencil_func compareOp)
    {
        switch (compareOp)
        {
            case reshadefx::pass_stencil_func::never: return VK_COMPARE_OP_NEVER;
            case reshadefx::pass_stencil_func::less: return VK_COMPARE_OP_LESS;
            case reshadefx::pass_stencil_func::equal: return VK_COMPARE_OP_EQUAL;
            case reshadefx::pass_stencil_func::less_equal: return VK_COMPARE_OP_LESS_OR_EQUAL;
            case reshadefx::pass_stencil_func::greater: return VK_COMPARE_OP_GREATER;
            case reshadefx::pass_stencil_func::not_equal: return VK_COMPARE_OP_NOT_EQUAL;
            case reshadefx::pass_stencil_func::greater_equal: return VK_COMPARE_OP_GREATER_OR_EQUAL;
            case reshadefx::pass_stencil_func::always: return VK_COMPARE_OP_ALWAYS;
            default: return VK_COMPARE_OP_ALWAYS;
        }
    }

    VkStencilOp ReshadeEffect::convertReshadeStencilOp(reshadefx::pass_stencil_op stencilOp)
    {
        switch (stencilOp)
        {
            case reshadefx::pass_stencil_op::zero: return VK_STENCIL_OP_ZERO;
            case reshadefx::pass_stencil_op::keep: return VK_STENCIL_OP_KEEP;
            case reshadefx::pass_stencil_op::replace: return VK_STENCIL_OP_REPLACE;
            case reshadefx::pass_stencil_op::incr_sat: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
            case reshadefx::pass_stencil_op::decr_sat: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
            case reshadefx::pass_stencil_op::invert: return VK_STENCIL_OP_INVERT;
            case reshadefx::pass_stencil_op::incr: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
            case reshadefx::pass_stencil_op::decr: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
            default: return VK_STENCIL_OP_KEEP;
        }
    }

    VkBlendOp ReshadeEffect::convertReshadeBlendOp(reshadefx::pass_blend_op blendOp)
    {
        switch (blendOp)
        {
            case reshadefx::pass_blend_op::add: return VK_BLEND_OP_ADD;
            case reshadefx::pass_blend_op::subtract: return VK_BLEND_OP_SUBTRACT;
            case reshadefx::pass_blend_op::rev_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
            case reshadefx::pass_blend_op::min: return VK_BLEND_OP_MIN;
            case reshadefx::pass_blend_op::max: return VK_BLEND_OP_MAX;
            default: return VK_BLEND_OP_ADD;
        }
    }

    VkBlendFactor ReshadeEffect::convertReshadeBlendFactor(reshadefx::pass_blend_func blendFactor)
    {
        switch (blendFactor)
        {
            case reshadefx::pass_blend_func::zero: return VK_BLEND_FACTOR_ZERO;
            case reshadefx::pass_blend_func::one: return VK_BLEND_FACTOR_ONE;
            case reshadefx::pass_blend_func::src_color: return VK_BLEND_FACTOR_SRC_COLOR;
            case reshadefx::pass_blend_func::src_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
            case reshadefx::pass_blend_func::inv_src_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            case reshadefx::pass_blend_func::inv_src_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            case reshadefx::pass_blend_func::dst_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
            case reshadefx::pass_blend_func::inv_dst_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            case reshadefx::pass_blend_func::dst_color: return VK_BLEND_FACTOR_DST_COLOR;
            case reshadefx::pass_blend_func::inv_dst_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
            default: return VK_BLEND_FACTOR_ZERO;
        }
    }
} // namespace VKIntox
