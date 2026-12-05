#pragma once

#include <cstdint>

#include "render/device/vulkan_include.hh"

namespace VKIntox
{
    struct SwapchainUsagePlan
    {
        VkImageUsageFlags imageUsage = 0;
        bool              useTransfer = false;
        bool              passthrough = false;
    };

    // Swapchains the fake-image scheme cannot represent. Protected and shared
    // present swapchains are owned by another process/compositor, and extended
    // usage without color attachment is not something an effect chain can write.
    inline SwapchainUsagePlan planSwapchainUsage(const VkSwapchainCreateInfoKHR& createInfo)
    {
        uint64_t requestedUsage = createInfo.imageUsage;
        bool hasExtendedUsage = false;
        // The image-usage-flags-2 struct is missing from the older
        // Vulkan-Headers used by some distro and Nix builds. Fall back to the
        // core imageUsage path there; an application built without the same
        // headers cannot put this struct in the pNext chain either.
#ifdef VK_STRUCTURE_TYPE_IMAGE_USAGE_FLAGS_2_CREATE_INFO_KHR
        for (const VkBaseInStructure* next = reinterpret_cast<const VkBaseInStructure*>(createInfo.pNext);
             next != nullptr; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_IMAGE_USAGE_FLAGS_2_CREATE_INFO_KHR)
            {
                requestedUsage = reinterpret_cast<const VkImageUsageFlags2CreateInfoKHR*>(next)->usage;
                hasExtendedUsage = true;
                break;
            }
        }
#endif

        const bool protectedSwapchain = (createInfo.flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR) != 0;
        const bool sharedPresent = createInfo.presentMode == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR
                                   || createInfo.presentMode == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR;
        const bool passthrough = protectedSwapchain || sharedPresent
                                 || (hasExtendedUsage && (requestedUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0);

        const VkImageUsageFlags imageUsage =
            (hasExtendedUsage || passthrough)
                ? createInfo.imageUsage
                : createInfo.imageUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

        return {imageUsage, (requestedUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0, passthrough};
    }
} // namespace VKIntox
