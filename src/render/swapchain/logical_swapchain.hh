#ifndef LOGICAL_SWAPCHAIN_HPP_INCLUDED
#define LOGICAL_SWAPCHAIN_HPP_INCLUDED
#include <vector>
#include <memory>
#include <unordered_map>
#include <atomic>
#include <string>
#include <thread>

#include "effects/runtime/effect.hh"

#include "render/device/vulkan_include.hh"

#include "render/device/logical_device.hh"

#include "framegen/present.hh"

namespace VKIntox
{
    class Config;

    // for each swapchain, we have the Images and the other stuff we need to execute the compute shader
    // Per-image depth resolve resources — kept together so they
    // can never desynchronize across parallel vectors.
    struct DepthResolvePerImage
    {
        VkImage        image     = VK_NULL_HANDLE;
        VkImageView    imageView = VK_NULL_HANDLE;
        VkDeviceMemory memory    = VK_NULL_HANDLE;
        bool           initialized = false;
    };

    struct HudPendingImages
    {
        VkImage        sceneImage = VK_NULL_HANDLE;
        VkDeviceMemory sceneMemory = VK_NULL_HANDLE;
        VkImage        finalImage = VK_NULL_HANDLE;
        VkDeviceMemory finalMemory = VK_NULL_HANDLE;
        bool           sceneUsed = false;
        bool           finalUsed = false;
    };

    struct HudProtectionState
    {
        bool                              initialized = false;
        bool                              hudPreserveValid = false;
        std::vector<VkImage>              sceneImages;
        std::vector<VkImageView>          sceneViews;
        std::vector<VkDeviceMemory>       sceneMemory;
        std::vector<VkImage>              finalImages;
        std::vector<VkImageView>          finalViews;
        std::vector<VkDeviceMemory>       finalMemory;
        std::vector<bool>                 sceneInitialized;
        std::vector<bool>                 finalInitialized;
        std::vector<bool>                 snapshotValid;
        std::vector<VkImage>              compositeImages;
        std::vector<VkImageView>          compositeViews;
        std::vector<VkDeviceMemory>       compositeMemory;
        std::vector<VkImageView>          sceneInputViews;
        std::vector<VkImageView>          processedViews;
        std::vector<VkImage>              validImages;
        std::vector<VkImageView>          validViews;
        std::vector<VkDeviceMemory>       validMemory;
        VkImage                           pendingValidImage = VK_NULL_HANDLE;
        VkDeviceMemory                    pendingValidMemory = VK_NULL_HANDLE;
        HudPendingImages                  pendingFrame;
    };

    struct LogicalSwapchain
    {
        LogicalDevice*                       logicalDevice;
        VkSwapchainCreateInfoKHR             swapchainCreateInfo;
        // the real swapchain this wraps; the inner FG acquires present
        // against it directly
        VkSwapchainKHR                       handle = VK_NULL_HANDLE;
        VkExtent2D                           imageExtent;
        VkFormat                             format;
        uint32_t                             imageCount;
        bool                                 useMutableFormat = false;
        std::vector<VkImage>                 images;
        std::vector<VkImageView>             imageViews;  // for overlay rendering
        std::vector<VkImage>                 fakeImages;
        HudProtectionState                   hud;
        std::shared_ptr<Effect>              hudPreserve;
        std::shared_ptr<Effect>              hudSceneInput;
        // per-swapchain pool: a shared-pool reset invalidated the replacement
        // swapchain's buffers while the old one was still being torn down
        VkCommandPool                        commandPool = VK_NULL_HANDLE;
        // real images served and presents passed through: zero-sized, layered,
        // or fake allocation failed
        bool                                 passthrough = false;
        size_t                               maxEffectSlots = 0;  // Max number of effects supported
        size_t                               activeChainSlots = 0;  // Enabled effects currently owning a slot
        std::vector<VkCommandBuffer>         commandBuffersEffect;
        std::vector<VkCommandBuffer>         commandBuffersNoEffect;
        std::vector<VkSemaphore>             semaphores;
        std::vector<VkSemaphore>             overlaySemaphores;
        std::vector<std::shared_ptr<Effect>> effects;
        std::shared_ptr<Effect>              defaultTransfer;
        std::vector<VkDeviceMemory>          fakeImageMemories;
        std::vector<DepthResolvePerImage>       depthResolvePerImage;
        VkFormat                             depthResolveFormat = VK_FORMAT_UNDEFINED;
        VkExtent3D                           depthResolveExtent = {0, 0, 1};
        VkImageView                          depthResolveSourceView = VK_NULL_HANDLE;  // Track which view we resolved for
        bool                                 depthResolveUsesShader = false;
        // MSAA depth resolve path. When the active depth source is multisampled
        // and not in GENERAL layout, the layer resolves it down to 1 sample via
        // a depth-stencil resolve subpass (VkSubpassDescriptionDepthStencilResolve)
        // before effects sample it. The resolve target is depthResolvePerImage.
        bool                                 depthResolveIsMsaa = false;
        VkSampleCountFlagBits                depthResolveSourceSamples = VK_SAMPLE_COUNT_1_BIT;
        VkResolveModeFlagBits                depthResolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        VkRenderPass                         depthResolveMsaaRenderPass = VK_NULL_HANDLE;
        std::vector<VkFramebuffer>           depthResolveMsaaFramebuffers;
        // msaa + transform: resolves into depthResolvePerImage, then a second
        // subpass writes the transformed copy effects read into
        // depthResolveTransformedPerImage — all inside one render pass.
        bool                                 depthResolveMsaaTransform = false;
        std::vector<DepthResolvePerImage>    depthResolveTransformedPerImage;
        VkRenderPass                         depthResolveTransformRenderPass = VK_NULL_HANDLE;
        std::vector<VkFramebuffer>           depthResolveTransformFramebuffers;
        VkSampler                            depthResolveSampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout                depthResolveDescriptorSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool                     depthResolveDescriptorPool = VK_NULL_HANDLE;
        std::vector<VkDescriptorSet>         depthResolveDescriptorSets;
        VkRenderPass                         depthResolveRenderPass = VK_NULL_HANDLE;
        VkPipelineLayout                     depthResolvePipelineLayout = VK_NULL_HANDLE;
        VkPipeline                           depthResolvePipeline = VK_NULL_HANDLE;
        std::vector<VkFramebuffer>           depthResolveFramebuffers;

        // Per-image fences to track effect command buffer completion.
        // CRITICAL: We must NOT update descriptor sets or free command buffers
        // while the GPU is still using them.  Each fence is signaled when the
        // corresponding effect CB (and its dependent overlay CB) is submitted.
        // Before re-recording or updating descriptor sets for imageIndex, we
        // wait on effectSubmitFences[imageIndex] to ensure the GPU finished the
        // previous frame's work.  Without this, UpdateDescriptorSets modifies a
        // descriptor set that's still bound to an in-flight CB → VK_ERROR_DEVICE_LOST.
        std::vector<VkFence>                  effectSubmitFences;
        std::vector<bool>                     effectSubmitFenceUsed;
        bool                                  depthReallocPending = false;
        bool                                  rebuildEffectsOnNextPresent = false;

        // FG frame generation; lives with the swapchain so a rebuild drops
        // the engine objects with it
        std::unique_ptr<FrameGen::FgSwapchain> fg;
        // engines replaced in place by a settings change. Their last
        // generated frames may still be queued for presentation, so they are
        // kept until every image has cycled through acquire again (or the
        // swapchain goes away) and only then destroyed.
        struct RetiredFg
        {
            std::unique_ptr<FrameGen::FgSwapchain> fg;
            uint32_t retiredAtPresent = 0;
        };
        std::vector<RetiredFg> fgRetired;
        // an engine being built off the present thread. Opening a context
        // can take seconds (a new backend compiles its pipelines), which used
        // to freeze the game and the overlay; presents pass through until it
        // is ready. The destructor joins, so teardown never races the build.
        struct FgBuild
        {
            std::thread thread;
            std::atomic<bool> done{false};
            std::unique_ptr<FrameGen::FgSwapchain> result;
            std::string error;
            FrameGen::FgProfile profile;
            ~FgBuild()
            {
                if (thread.joinable())
                    thread.join();
            }
        };
        std::unique_ptr<FgBuild> fgBuild;
        // profile the live engine was created with
        FrameGen::FgProfile fgProfile;
        // profile the swapchain image pool was created for; a pool built for
        // another multiplier cannot host the engine
        FrameGen::FgProfile fgCreateProfile;
        // settings changed after creation: keep the live engine untouched and
        // wait for the next launch instead of tearing it down mid-frame
        bool fgStale = false;
        bool fgChangeLogged = false;
        // the host stopped responding while the window was unfocused (a parked
        // compositor looks like a dead host); rebuild instead of latching FG off
        bool fgPausedByFocus = false;
        // engine init is expensive; a failed attempt is latched until the
        // next swapchain instead of being retried every present
        bool fgInitFailed = false;
        // delay engine startup until the swapchain has settled; games often
        // create a tiny window first and replace it with the real one
        uint32_t fgPresentCount = 0;
        // present mode the swapchain was really created with (after the FG
        // create hook); generated frames only reach the screen under FIFO
        VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
        // FG wanted vsync but the swapchain predates it: asked the app once
        // to recreate (SUBOPTIMAL) so the create hook can switch it to FIFO
        bool fgRecreateRequested = false;
        uint32_t fgRecreateRequestedAt = 0;
        // the create hook prepared this swapchain to host FG
        bool fgCapable = false;
        // a recreation can switch it to FIFO (the app's mode list allows it)
        bool fgFifoReachable = true;
        // the app ignored the FIFO recreation request: FG runs on CPU pacing
        bool fgFifoGaveUp = false;

        bool destroy();
        void reloadEffects(Config* config);
    };
} // namespace VKIntox

#endif // LOGICAL_SWAPCHAIN_HPP_INCLUDED
