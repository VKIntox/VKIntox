#ifndef DEPTH_STATE_HPP_INCLUDED
#define DEPTH_STATE_HPP_INCLUDED

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "render/device/vulkan_include.hh"

namespace VKIntox
{
    struct DepthState
    {
        VkImageView imageView = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent3D extent = {0, 0, 1};
        VkImageLayout observedLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        // Sample count of the source depth image. 1 for non-MSAA, >1 for MSAA
        // depth buffers (e.g. Roblox). The resolve path uses this to decide
        // between copy / resolve / shader-resolve.
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        // True when the source image was created with
        // VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT. Transient images may have
        // restricted lifetime; the layer forces storeOp=STORE and uses the
        // depth-stencil resolve subpass to capture depth before potential
        // discard.
        bool transient = false;
        VkRect2D activeArea = {};
        bool activeAreaValid = false;
    };

    inline VkRect2D depthClampArea(VkRect2D area, VkExtent3D extent)
    {
        const int64_t x0 = std::max<int64_t>(0, area.offset.x);
        const int64_t y0 = std::max<int64_t>(0, area.offset.y);
        const int64_t x1 = std::min<int64_t>(extent.width,
                                             static_cast<int64_t>(area.offset.x) + area.extent.width);
        const int64_t y1 = std::min<int64_t>(extent.height,
                                             static_cast<int64_t>(area.offset.y) + area.extent.height);
        if (x1 <= x0 || y1 <= y0)
            return {};
        return {{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    }

    inline VkRect2D depthViewportArea(const VkViewport& viewport)
    {
        const double x0d = viewport.width >= 0.0f ? viewport.x : viewport.x + viewport.width;
        const double x1d = viewport.width >= 0.0f ? viewport.x + viewport.width : viewport.x;
        const double y0d = viewport.height >= 0.0f ? viewport.y : viewport.y + viewport.height;
        const double y1d = viewport.height >= 0.0f ? viewport.y + viewport.height : viewport.y;
        const int32_t x0 = static_cast<int32_t>(std::floor(x0d));
        const int32_t y0 = static_cast<int32_t>(std::floor(y0d));
        const int32_t x1 = static_cast<int32_t>(std::ceil(x1d));
        const int32_t y1 = static_cast<int32_t>(std::ceil(y1d));
        if (x1 <= x0 || y1 <= y0)
            return {};
        return {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    }

    inline VkRect2D depthIntersectAreas(VkRect2D a, VkRect2D b)
    {
        const int64_t x0 = std::max<int64_t>(a.offset.x, b.offset.x);
        const int64_t y0 = std::max<int64_t>(a.offset.y, b.offset.y);
        const int64_t x1 = std::min<int64_t>(static_cast<int64_t>(a.offset.x) + a.extent.width,
                                             static_cast<int64_t>(b.offset.x) + b.extent.width);
        const int64_t y1 = std::min<int64_t>(static_cast<int64_t>(a.offset.y) + a.extent.height,
                                             static_cast<int64_t>(b.offset.y) + b.extent.height);
        if (x1 <= x0 || y1 <= y0)
            return {};
        return {{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    }

    inline VkRect2D depthUnionAreas(VkRect2D a, VkRect2D b)
    {
        if (a.extent.width == 0 || a.extent.height == 0)
            return b;
        if (b.extent.width == 0 || b.extent.height == 0)
            return a;

        const int32_t x0 = std::min(a.offset.x, b.offset.x);
        const int32_t y0 = std::min(a.offset.y, b.offset.y);
        const int64_t x1 = std::max(static_cast<int64_t>(a.offset.x) + a.extent.width,
                                    static_cast<int64_t>(b.offset.x) + b.extent.width);
        const int64_t y1 = std::max(static_cast<int64_t>(a.offset.y) + a.extent.height,
                                    static_cast<int64_t>(b.offset.y) + b.extent.height);
        return {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    }

    inline VkRect2D depthEffectiveArea(const DepthState& depth)
    {
        if (depth.activeAreaValid && depth.activeArea.extent.width != 0 && depth.activeArea.extent.height != 0)
            return depthClampArea(depth.activeArea, depth.extent);
        return {{0, 0}, {depth.extent.width, depth.extent.height}};
    }

    inline bool depthAreaNeedsStretch(const DepthState& depth)
    {
        if (!depth.activeAreaValid)
            return false;
        const VkRect2D area = depthEffectiveArea(depth);
        return area.offset.x != 0 || area.offset.y != 0
            || area.extent.width != depth.extent.width
            || area.extent.height != depth.extent.height;
    }
} // namespace VKIntox

#endif // DEPTH_STATE_HPP_INCLUDED
