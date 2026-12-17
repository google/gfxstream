// Copyright 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "display_vk.h"

#include <vulkan/vk_enum_string_helper.h>

#include <algorithm>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "color_buffer_vk.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/display_operations.h"
#include "gfxstream/system/System.h"
#include "vk_format_utils.h"

namespace gfxstream {
namespace host {
namespace vk {

#define ERR_ONCE(fmt, ...)                           \
    do {                                             \
        static bool displayVkInternalLogged = false; \
        if (!displayVkInternalLogged) {              \
            GFXSTREAM_ERROR(fmt, ##__VA_ARGS__);     \
            displayVkInternalLogged = true;          \
        }                                            \
    } while (0)

namespace {

bool shouldRecreateSwapchain(VkResult result) {
    switch (result) {
        case VK_SUBOPTIMAL_KHR:
        case VK_ERROR_OUT_OF_DATE_KHR:
        // b/217229121: drivers may return VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT in
        // vkQueuePresentKHR even if VK_EXT_full_screen_exclusive is not enabled.
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
            return true;

        default:
            return false;
    }
}

}  // namespace

DisplayVk::DisplayVk(const VulkanDispatch& vk, VkPhysicalDevice vkPhysicalDevice, VkDevice vkDevice,
                     CompositorVk* compositorVk, uint32_t compositorQueueFamilyIndex,
                     VkQueue compositorVkQueue,
                     std::shared_ptr<gfxstream::base::Lock> compositorVkQueueLock,
                     uint32_t swapChainQueueFamilyIndex, VkQueue swapChainVkqueue,
                     std::shared_ptr<gfxstream::base::Lock> swapChainVkQueueLock,
                     DebugUtilsHelper debugUtils)
    : m_vk(vk),
      m_vkPhysicalDevice(vkPhysicalDevice),
      m_vkDevice(vkDevice),
      m_debugUtilsHelper(debugUtils),
      m_compositorVk(compositorVk),
      m_compositorQueueFamilyIndex(compositorQueueFamilyIndex),
      m_compositorVkQueue(compositorVkQueue),
      m_compositorVkQueueLock(compositorVkQueueLock),
      m_swapChainQueueFamilyIndex(swapChainQueueFamilyIndex),
      m_swapChainVkQueue(swapChainVkqueue),
      m_swapChainVkQueueLock(swapChainVkQueueLock),
      m_vkCommandPool(VK_NULL_HANDLE),
      m_swapChainStateVk(nullptr) {
    // TODO(kaiyili): validate the capabilites of the passed in Vulkan
    // components.
    VkCommandPoolCreateInfo commandPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = m_compositorQueueFamilyIndex,
    };
    VK_CHECK(m_vk.vkCreateCommandPool(m_vkDevice, &commandPoolCi, nullptr, &m_vkCommandPool));
    m_debugUtilsHelper.addDebugLabel(m_vkCommandPool, "DisplayVk::commandPool");

    constexpr size_t imageBorrowResourcePoolSize = 10;
    for (size_t i = 0; i < imageBorrowResourcePoolSize; i++) {
        m_imageBorrowResources.emplace_back(
            ImageBorrowResource::create(m_vk, m_vkDevice, m_vkCommandPool));

        auto& res = m_imageBorrowResources.back();
        m_debugUtilsHelper.addDebugLabel(res->m_vkCommandBuffer,
                                         "DisplayVk::imageBorrowResources:CB%d", i);
        m_debugUtilsHelper.addDebugLabel(res->m_completeFence,
                                         "DisplayVk:imageBorrowResources:Fence%d", i);
    }
}

DisplayVk::~DisplayVk() {
    destroySwapchain();
    m_imageBorrowResources.clear();
    m_vk.vkDestroyCommandPool(m_vkDevice, m_vkCommandPool, nullptr);
}

void DisplayVk::drainQueues() {
    {
        gfxstream::base::AutoLock lock(*m_swapChainVkQueueLock);
        VK_CHECK(m_vk.vkQueueWaitIdle(m_swapChainVkQueue));
    }
    // We don't assume all VkCommandBuffer submitted to m_compositorVkQueueLock is always followed
    // by another operation on the m_swapChainVkQueue. Therefore, only waiting for the
    // m_swapChainVkQueue is not enough to guarantee all resources used are free to be destroyed.
    if (m_swapChainVkQueue != m_compositorVkQueue) {
        gfxstream::base::AutoLock lock(*m_compositorVkQueueLock);
        VK_CHECK(m_vk.vkQueueWaitIdle(m_compositorVkQueue));
    }
}

void DisplayVk::clear() {
    // Report once, as it's generally not a fatal issue but may cause graphical issues.
    ERR_ONCE("DisplayVk::%s: Unimplemented", __func__);
}

void DisplayVk::bindToSurfaceImpl(DisplaySurface* surface) { m_needToRecreateSwapChain = true; }

void DisplayVk::surfaceUpdated(DisplaySurface* surface) { m_needToRecreateSwapChain = true; }

void DisplayVk::unbindFromSurfaceImpl() { destroySwapchain(); }

void DisplayVk::destroySwapchain() {
    drainQueues();
    m_freePostResources.clear();
    m_postResourceFutures.clear();
    for (VkSemaphore semaphore : m_swapchainImageReleaseSemaphores) {
        m_vk.vkDestroySemaphore(m_vkDevice, semaphore, nullptr);
    }
    m_swapchainImageReleaseSemaphores.clear();
    m_swapChainStateVk.reset();
    m_needToRecreateSwapChain = true;
}

bool DisplayVk::recreateSwapchain() {
    destroySwapchain();

    const auto* surface = getBoundSurface();
    if (!surface) {
        GFXSTREAM_FATAL("DisplayVk can't create VkSwapchainKHR without a VkSurfaceKHR");
    }
    const auto* surfaceVk = static_cast<const DisplaySurfaceVk*>(surface->getImpl());

    if (!SwapChainStateVk::validateQueueFamilyProperties(
            m_vk, m_vkPhysicalDevice, surfaceVk->getSurface(), m_swapChainQueueFamilyIndex)) {
        GFXSTREAM_FATAL(
            "DisplayVk can't create VkSwapchainKHR with given VkDevice and VkSurfaceKHR.");
    }
    GFXSTREAM_INFO("Creating swapchain with size %" PRIu32 "x%" PRIu32 ".", surface->getWidth(),
                   surface->getHeight());
    auto swapChainCi = SwapChainStateVk::createSwapChainCi(
        m_vk, surfaceVk->getSurface(), m_vkPhysicalDevice, surface->getWidth(),
        surface->getHeight(), {m_swapChainQueueFamilyIndex, m_compositorQueueFamilyIndex});
    if (!swapChainCi) {
        return false;
    }
    VkFormatProperties formatProps;
    m_vk.vkGetPhysicalDeviceFormatProperties(m_vkPhysicalDevice,
                                             swapChainCi->mCreateInfo.imageFormat, &formatProps);
    if (!(formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        GFXSTREAM_FATAL(
            "DisplayVk: The image format chosen for present VkImage can't be used as the color "
            "attachment, and therefore can't be used as the render target of CompositorVk.");
    }
    m_swapChainStateVk = SwapChainStateVk::createSwapChainVk(
        m_vk, m_vkDevice, swapChainCi->mCreateInfo, m_debugUtilsHelper);
    if (m_swapChainStateVk == nullptr) return false;
    int numSwapChainImages = m_swapChainStateVk->getVkImages().size();

    m_swapchainImageReleaseSemaphores.reserve(numSwapChainImages);
    for (int i = 0; i < numSwapChainImages; ++i) {
        const VkSemaphoreCreateInfo semaphoreCi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        };
        VkSemaphore releaseSemaphore = VK_NULL_HANDLE;
        VK_CHECK(m_vk.vkCreateSemaphore(m_vkDevice, &semaphoreCi, nullptr, &releaseSemaphore));
        m_debugUtilsHelper.addDebugLabel(releaseSemaphore,
                                         "DisplayVk::swapchainReleaseSemaphore:%d", i);
        m_swapchainImageReleaseSemaphores.push_back(releaseSemaphore);
    }

    m_postResourceFutures.resize(numSwapChainImages, std::nullopt);
    for (int i = 0; i < numSwapChainImages + 1; ++i) {
        m_freePostResources.emplace_back(PostResource::create(m_vk, m_vkDevice, m_vkCommandPool));

        auto& res = m_freePostResources.back();
        m_debugUtilsHelper.addDebugLabel(res->m_swapchainImageReleaseFence,
                                         "DisplayVk::postResources:Fence%d", i);
        m_debugUtilsHelper.addDebugLabel(res->m_swapchainImageAcquireSemaphore,
                                         "DisplayVk::postResources:AcquireSemaphore%d", i);
        m_debugUtilsHelper.addDebugLabel(res->m_vkCommandBuffer, "DisplayVk::postResources:CB%d",
                                         i);
    }

    m_needToRecreateSwapChain = false;
    return true;
}

DisplayVk::PostResult DisplayVk::post(const Post& postCmd) {
    auto completedFuture = std::async(std::launch::deferred, [] {}).share();
    completedFuture.wait();

    const auto* surface = getBoundSurface();
    if (!surface) {
        GFXSTREAM_ERROR("Trying to present to non-existing surface!");
        return PostResult{
            .success = true,
            .postCompletedWaitable = completedFuture,
        };
    }

    if (m_needToRecreateSwapChain) {
        GFXSTREAM_INFO("Recreating swapchain...");

        constexpr const int kMaxRecreateSwapchainRetries = 8;
        int retriesRemaining = kMaxRecreateSwapchainRetries;
        while (retriesRemaining >= 0 && !recreateSwapchain()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            --retriesRemaining;
            GFXSTREAM_INFO("Swapchain recreation failed, retrying...");
        }

        if (retriesRemaining < 0) {
            GFXSTREAM_FATAL("Failed to create Swapchain. w:%d h:%d", surface->getWidth(),
                            surface->getHeight());
        }

        GFXSTREAM_INFO("Recreating swapchain completed.");
    }

    auto result = postImpl(postCmd);
    if (!result.success) {
        m_needToRecreateSwapChain = true;
    }
    return result;
}

DisplayVk::PostResult DisplayVk::postImpl(const Post& postCmd) {
    auto completedFuture = std::async(std::launch::deferred, [] {}).share();
    completedFuture.wait();

    // One for acquire, one for release.
    size_t requiredResources = postCmd.layers.size() * 2;
    std::vector<const ImageBorrowResource*> imageBorrowResources;
    imageBorrowResources.reserve(requiredResources);

    for (size_t i = 0; i < requiredResources; i++) {
        auto freeImageBorrowResource =
            std::find_if(m_imageBorrowResources.begin(), m_imageBorrowResources.end(),
                         [this](const std::unique_ptr<ImageBorrowResource>& imageBorrowResource) {
                             VkResult fenceStatus = m_vk.vkGetFenceStatus(
                                 m_vkDevice, imageBorrowResource->m_completeFence);
                             if (fenceStatus == VK_SUCCESS) {
                                 return true;
                             }
                             if (fenceStatus == VK_NOT_READY) {
                                 return false;
                             }
                             VK_CHECK(fenceStatus);
                             return false;
                         });
        if (freeImageBorrowResource == m_imageBorrowResources.end()) {
            freeImageBorrowResource = m_imageBorrowResources.begin();
            VK_CHECK(m_vk.vkWaitForFences(
                m_vkDevice, 1, &(*freeImageBorrowResource)->m_completeFence, VK_TRUE, UINT64_MAX));
        }
        VK_CHECK(m_vk.vkResetFences(m_vkDevice, 1, &(*freeImageBorrowResource)->m_completeFence));
        imageBorrowResources.push_back(freeImageBorrowResource->get());
    }
    // We need to unconditionally acquire and release the image to satisfy the requiremment for the
    // borrowed image.
    struct ImageBorrower {
        ImageBorrower(const VulkanDispatch& vk, VkQueue queue,
                      std::shared_ptr<gfxstream::base::Lock> queueLock,
                      uint32_t usedQueueFamilyIndex, const ColorBufferVkImageInfo& image,
                      const ImageBorrowResource& acquireResource,
                      const ImageBorrowResource& releaseResource, VkImageLayout layout)
            : m_vk(vk),
              m_vkQueue(queue),
              m_queueLock(queueLock),
              m_releaseResource(releaseResource) {
            std::vector<VkImageMemoryBarrier> acquireQueueTransferBarriers;
            std::vector<VkImageMemoryBarrier> acquireLayoutTransitionBarriers;
            std::vector<VkImageMemoryBarrier> releaseLayoutTransitionBarriers;
            std::vector<VkImageMemoryBarrier> releaseQueueTransferBarriers;
            VkAccessFlags accessMask = VK_ACCESS_TRANSFER_READ_BIT;
            if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                accessMask = VK_ACCESS_SHADER_READ_BIT;
            }

            vk_util::addNeededBarriersToUseImage(
                image.image, image.preBorrowQueueFamilyIndex, image.preBorrowLayout,
                image.postBorrowQueueFamilyIndex, image.postBorrowLayout, usedQueueFamilyIndex,
                /*usedInitialImageLayout=*/layout,
                /*usedFinalImageLayout=*/layout, accessMask, &acquireQueueTransferBarriers,
                &acquireLayoutTransitionBarriers, &releaseLayoutTransitionBarriers,
                &releaseQueueTransferBarriers);

            // Record the acquire commands.
            const VkCommandBufferBeginInfo acquireBeginInfo = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            VK_CHECK(
                m_vk.vkBeginCommandBuffer(acquireResource.m_vkCommandBuffer, &acquireBeginInfo));
            if (!acquireQueueTransferBarriers.empty()) {
                m_vk.vkCmdPipelineBarrier(
                    acquireResource.m_vkCommandBuffer,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 0, nullptr,
                    static_cast<uint32_t>(acquireQueueTransferBarriers.size()),
                    acquireQueueTransferBarriers.data());
            }
            if (!acquireLayoutTransitionBarriers.empty()) {
                VkPipelineStageFlags dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                }
                m_vk.vkCmdPipelineBarrier(
                    acquireResource.m_vkCommandBuffer,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    dstStageMask, 0, 0, nullptr, 0, nullptr,
                    static_cast<uint32_t>(acquireLayoutTransitionBarriers.size()),
                    acquireLayoutTransitionBarriers.data());
            }
            VK_CHECK(m_vk.vkEndCommandBuffer(acquireResource.m_vkCommandBuffer));

            // Record the release commands.
            const VkCommandBufferBeginInfo releaseBeginInfo = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            VK_CHECK(
                m_vk.vkBeginCommandBuffer(releaseResource.m_vkCommandBuffer, &releaseBeginInfo));
            if (!releaseLayoutTransitionBarriers.empty()) {
                VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                }
                m_vk.vkCmdPipelineBarrier(
                    releaseResource.m_vkCommandBuffer, srcStageMask,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                    static_cast<uint32_t>(releaseLayoutTransitionBarriers.size()),
                    releaseLayoutTransitionBarriers.data());
            }
            if (!releaseQueueTransferBarriers.empty()) {
                VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                }
                m_vk.vkCmdPipelineBarrier(
                    releaseResource.m_vkCommandBuffer, srcStageMask,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                    static_cast<uint32_t>(releaseQueueTransferBarriers.size()),
                    releaseQueueTransferBarriers.data());
            }
            VK_CHECK(m_vk.vkEndCommandBuffer(releaseResource.m_vkCommandBuffer));

            VkSubmitInfo submitInfo = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = nullptr,
                .pWaitDstStageMask = nullptr,
                .commandBufferCount = 1,
                .pCommandBuffers = &acquireResource.m_vkCommandBuffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = nullptr,
            };
            // Submit the acquire commands.
            {
                gfxstream::base::AutoLock lock(*m_queueLock);
                VK_CHECK(
                    m_vk.vkQueueSubmit(m_vkQueue, 1, &submitInfo, acquireResource.m_completeFence));
            }
        }

        const VulkanDispatch& m_vk;
        const VkQueue m_vkQueue;
        std::shared_ptr<gfxstream::base::Lock> m_queueLock;
        const ImageBorrowResource& m_releaseResource;
        ~ImageBorrower() {
            VkSubmitInfo submitInfo = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 0,
                .pWaitSemaphores = nullptr,
                .pWaitDstStageMask = nullptr,
                .commandBufferCount = 1,
                .pCommandBuffers = &m_releaseResource.m_vkCommandBuffer,
                .signalSemaphoreCount = 0,
                .pSignalSemaphores = nullptr,
            };
            // Submit the release commands.
            {
                gfxstream::base::AutoLock lock(*m_queueLock);
                VK_CHECK(m_vk.vkQueueSubmit(m_vkQueue, 1, &submitInfo,
                                            m_releaseResource.m_completeFence));
            }
        }
    };

    const auto* surface = getBoundSurface();
    if (!m_swapChainStateVk || !surface) {
        GFXSTREAM_ERROR("Cannot post ColorBuffer: No surface bound.");
        return PostResult{true, std::move(completedFuture)};
    }

    const bool hasScreenBackground = m_compositorVk && m_compositorVk->hasScreenBackground();
    bool useBlit = false;
    // We can only use blit if there is exactly one image, no screen background to draw behind it,
    // no rotation/color transform, and no custom display frame (full screen). Decide this before
    // borrowing source images so ImageBorrower transitions them to the matching layout.
    if (postCmd.layers.size() == 1 && !hasScreenBackground) {
        const auto& layer = postCmd.layers[0];
        if (layer.rotationDegrees == 0 && !layer.colorTransform.has_value() &&
            hwc_rect_get_width(&layer.displayFrame) == 0 && !postCmd.colorTransform.has_value()) {
            const auto* sourceImageInfoVk = layer.info;
            if (canPost(sourceImageInfoVk->imageCreateInfoShallow)) {
                useBlit = true;
            }
        }
    }

    std::vector<std::unique_ptr<ImageBorrower>> borrowers;
    borrowers.reserve(postCmd.layers.size());

    for (size_t i = 0; i < postCmd.layers.size(); ++i) {
        const auto& layer = postCmd.layers[i];
        const auto* sourceImageInfoVk = layer.info;
        VkImageLayout layout = useBlit ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        borrowers.emplace_back(std::make_unique<ImageBorrower>(
            m_vk, m_compositorVkQueue, m_compositorVkQueueLock, m_compositorQueueFamilyIndex,
            *sourceImageInfoVk, *imageBorrowResources[2 * i], *imageBorrowResources[2 * i + 1],
            layout));
    }

    for (auto& postResourceFutureOpt : m_postResourceFutures) {
        if (!postResourceFutureOpt.has_value()) {
            continue;
        }
        auto postResourceFuture = postResourceFutureOpt.value();
        if (!postResourceFuture.valid()) {
            GFXSTREAM_FATAL("Invalid postResourceFuture in m_postResourceFutures.");
        }
        std::future_status status = postResourceFuture.wait_for(std::chrono::seconds(0));
        if (status == std::future_status::ready) {
            m_freePostResources.emplace_back(postResourceFuture.get());
            postResourceFutureOpt = std::nullopt;
        }
    }
    if (m_freePostResources.empty()) {
        for (auto& postResourceFutureOpt : m_postResourceFutures) {
            if (!postResourceFutureOpt.has_value()) {
                continue;
            }
            m_freePostResources.emplace_back(postResourceFutureOpt.value().get());
            postResourceFutureOpt = std::nullopt;
            break;
        }
    }
    std::shared_ptr<PostResource> postResource = m_freePostResources.front();
    m_freePostResources.pop_front();

    VkSemaphore imageReadySem = postResource->m_swapchainImageAcquireSemaphore;

    uint32_t imageIndex;
    VkResult acquireRes =
        m_vk.vkAcquireNextImageKHR(m_vkDevice, m_swapChainStateVk->getSwapChain(), UINT64_MAX,
                                   imageReadySem, VK_NULL_HANDLE, &imageIndex);
    if (shouldRecreateSwapchain(acquireRes)) {
        // Keep postResource alive until destroySwapchain() drains queues because
        // vkAcquireNextImageKHR(VK_SUBOPTIMAL_KHR) still signals imageReadySem.
        m_freePostResources.emplace_back(std::move(postResource));
        return PostResult{false, std::shared_future<void>()};
    }
    if (acquireRes == VK_ERROR_SURFACE_LOST_KHR) {
        m_freePostResources.emplace_back(std::move(postResource));
        GFXSTREAM_ERROR("Cannot post ColorBuffer: Swapchain surface is lost.");
        return PostResult{false, std::move(completedFuture)};
    }
    VK_CHECK(acquireRes);

    if (m_postResourceFutures[imageIndex].has_value()) {
        m_freePostResources.emplace_back(m_postResourceFutures[imageIndex].value().get());
        m_postResourceFutures[imageIndex] = std::nullopt;
    }

    VkCommandBuffer cmdBuff = postResource->m_vkCommandBuffer;
    VK_CHECK(m_vk.vkResetCommandBuffer(cmdBuff, 0));

    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(m_vk.vkBeginCommandBuffer(cmdBuff, &beginInfo));

    VkImageLayout currentSwapchainLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkAccessFlags curSrcAccessMask = VK_ACCESS_NONE;
    VkImage currentSwapchainImage = m_swapChainStateVk->getVkImages()[imageIndex];
    VkRenderPass currentSwapchainRenderpass = m_swapChainStateVk->getVkRenderPasses()[imageIndex];
    VkFramebuffer currentSwapchainFramebuffer = m_swapChainStateVk->getVkFramebuffers()[imageIndex];
    const VkImageSubresourceRange subresourceRange = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    // Note: The extent used during swapchain creation must be used here and not the
    // current surface's extent as the swapchain may not have been updated after the
    // surface resized. The blit must not try to write outside of the extent of the
    // existing swapchain images.
    const VkExtent2D swapchainImageExtent = m_swapChainStateVk->getImageExtent();

    CompositorVkBase::ImmediateModeResources* imResources =
        m_compositorVk ? m_compositorVk->acquireImmediateModeResources() : nullptr;

    CompositorVk::ImageDrawParams drawParams = {
        .commandBuffer = cmdBuff,
        .targetFormat = m_swapChainStateVk->getFormat(),
        .targetWidth = swapchainImageExtent.width,
        .targetHeight = swapchainImageExtent.height,
        .targetRenderPass = currentSwapchainRenderpass,
        .targetFramebuffer = currentSwapchainFramebuffer,
        .frameResources = imResources,
        .rotationDegrees = 0.0f,
        .useScreenBlend = false,
        .colorTransform = std::nullopt,
    };

    // For multi-display, we process background/mask per-image in the loop below.
    const bool renderBackground = imResources && hasScreenBackground;
    // Explicitly clear swapchain if not using blit (ensures clean canvas for composition)
    // Only clear if we are NOT rendering the background skin (e.g. multi-display mode or no skin)
    // If we are rendering the skin, we rely on it to cover the frame (and avoid black corners in
    // gaps).
    const bool clearSwapchainImage =
        !useBlit && (!renderBackground || (postCmd.layers.size() > 1));
    // Chain the swapchain image acquire semaphore wait stage with the first pipeline
    // barrier touching the swapchain image so layout transitions synchronize properly
    // with vkAcquireNextImageKHR (avoiding SYNC-HAZARD-WRITE-AFTER-READ).
    const VkPipelineStageFlags acquireWaitStage =
        (useBlit || clearSwapchainImage) ? VK_PIPELINE_STAGE_TRANSFER_BIT
                                         : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkPipelineStageFlags curSrcStageMask = acquireWaitStage;

    if (clearSwapchainImage) {
        VkImageMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = curSrcAccessMask,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = currentSwapchainLayout,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = currentSwapchainImage,
            .subresourceRange = subresourceRange,
        };
        m_vk.vkCmdPipelineBarrier(cmdBuff, curSrcStageMask,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                  &barrier);

        const VkClearColorValue clearColor = {{0.0f, 0.0f, 0.0f, 1.0f}};
        m_vk.vkCmdClearColorImage(cmdBuff, currentSwapchainImage,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1,
                                  &subresourceRange);

        currentSwapchainLayout = barrier.newLayout;
        curSrcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        curSrcAccessMask = barrier.dstAccessMask;
    }

    if (useBlit) {
        // Use vkCmdBlitImage to post the image (single image optimized path)
        const auto& layer = postCmd.layers[0];
        const auto* sourceImageInfoVk = layer.info;
        VkImageMemoryBarrier acquireSwapchainImageBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = curSrcAccessMask,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = currentSwapchainLayout,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = currentSwapchainImage,
            .subresourceRange = subresourceRange,
        };
        m_vk.vkCmdPipelineBarrier(cmdBuff, curSrcStageMask,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                  &acquireSwapchainImageBarrier);
        currentSwapchainLayout = acquireSwapchainImageBarrier.newLayout;
        curSrcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        curSrcAccessMask = acquireSwapchainImageBarrier.dstAccessMask;

        const VkImageBlit region = {
            .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                               .mipLevel = 0,
                               .baseArrayLayer = 0,
                               .layerCount = 1},
            .srcOffsets =
                {{0, 0, 0},
                 {static_cast<int32_t>(sourceImageInfoVk->imageCreateInfoShallow.extent.width),
                  static_cast<int32_t>(sourceImageInfoVk->imageCreateInfoShallow.extent.height),
                  1}},
            .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                               .mipLevel = 0,
                               .baseArrayLayer = 0,
                               .layerCount = 1},
            .dstOffsets = {{0, 0, 0},
                           {static_cast<int32_t>(swapchainImageExtent.width),
                            static_cast<int32_t>(swapchainImageExtent.height), 1}},
        };
        VkFormat displayBufferFormat = sourceImageInfoVk->imageCreateInfoShallow.format;
        VkImageTiling displayBufferTiling = sourceImageInfoVk->imageCreateInfoShallow.tiling;

        VkFilter filter = VK_FILTER_NEAREST;
        VkFormatFeatureFlags displayBufferFormatFeatures =
            getFormatFeatures(displayBufferFormat, displayBufferTiling);
        if (formatIsDepthOrStencil(displayBufferFormat)) {
            ERR_ONCE(
                "The format of the display buffer, %s, is a depth/stencil format, we can only use "
                "the VK_FILTER_NEAREST filter according to VUID-vkCmdBlitImage-srcImage-00232.",
                string_VkFormat(displayBufferFormat));
            filter = VK_FILTER_NEAREST;
        } else if (!(displayBufferFormatFeatures &
                     VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
            ERR_ONCE(
                "The format of the display buffer, %s, with the tiling, %s, doesn't support "
                "VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, so we can only use the "
                "VK_FILTER_NEAREST filter according VUID-vkCmdBlitImage-filter-02001. The "
                "supported features are %s.",
                string_VkFormat(displayBufferFormat), string_VkImageTiling(displayBufferTiling),
                string_VkFormatFeatureFlags(displayBufferFormatFeatures).c_str());
            filter = VK_FILTER_NEAREST;
        } else {
            filter = VK_FILTER_LINEAR;
        }
        m_vk.vkCmdBlitImage(cmdBuff, sourceImageInfoVk->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            currentSwapchainImage, currentSwapchainLayout, 1, &region, filter);
    } else {
        // Use immediate drawImage call to render the images
        if (currentSwapchainLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            VkImageMemoryBarrier transitionSwapchainToAttachmentBarrier = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = curSrcAccessMask,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = currentSwapchainLayout,
                .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = currentSwapchainImage,
                .subresourceRange = subresourceRange,
            };
            m_vk.vkCmdPipelineBarrier(cmdBuff, curSrcStageMask,
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
                                      0, nullptr, 1, &transitionSwapchainToAttachmentBarrier);
            currentSwapchainLayout = transitionSwapchainToAttachmentBarrier.newLayout;
            curSrcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            curSrcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }

        // Compute logical width/height from the union of all image display frames
        int32_t logicalWidth = postCmd.frameWidth;
        int32_t logicalHeight = postCmd.frameHeight;
        if (logicalWidth == 0 || logicalHeight == 0) {
            for (const auto& layer : postCmd.layers) {
                logicalWidth = std::max(logicalWidth, layer.displayFrame.right);
                logicalHeight = std::max(logicalHeight, layer.displayFrame.bottom);
            }
        }

        // If logical size is 0 (e.g. single image with 0-init frame), assume it matches swapchain
        if (logicalWidth == 0) logicalWidth = swapchainImageExtent.width;
        if (logicalHeight == 0) logicalHeight = swapchainImageExtent.height;

        // Revert to Stretch scaling to match Input Mapper expectations (Fit Window)
        float scaleX = static_cast<float>(swapchainImageExtent.width) / logicalWidth;
        float scaleY = static_cast<float>(swapchainImageExtent.height) / logicalHeight;

        for (size_t i = 0; i < postCmd.layers.size(); ++i) {
            const auto& layer = postCmd.layers[i];
            const auto* sourceImageInfoVk = layer.info;
            // Strictly disable skin/mask if multi-display mode is active, regardless of image count
            bool isMultiDisplay = postCmd.layers.size() > 1;
            bool disableMask = isMultiDisplay;

            // Prefer per-layer color transform, then global, then none
            if (layer.colorTransform.has_value()) {
                drawParams.colorTransform = layer.colorTransform;
            } else {
                drawParams.colorTransform = postCmd.colorTransform;
            }
            drawParams.rotationDegrees = layer.rotationDegrees;

            if (hwc_rect_get_width(&layer.displayFrame) == 0 ||
                hwc_rect_get_height(&layer.displayFrame) == 0) {
                // Fallback for 0-sized frames
                drawParams.displayFrame.left = 0;
                drawParams.displayFrame.top = 0;
                drawParams.displayFrame.right = swapchainImageExtent.width;
                drawParams.displayFrame.bottom = swapchainImageExtent.height;
            } else {
                // Apply Y-Flip layout to match GL/Input expectations (Bottom-Left origin logic)
                int32_t flippedTop = logicalHeight - layer.displayFrame.bottom;
                drawParams.displayFrame.left =
                    static_cast<int32_t>(layer.displayFrame.left * scaleX);
                drawParams.displayFrame.top = static_cast<int32_t>(flippedTop * scaleY);
                drawParams.displayFrame.right =
                    static_cast<int32_t>(layer.displayFrame.right * scaleX);
                // bottom is determined by adding height (scaled) to top
                drawParams.displayFrame.bottom = static_cast<int32_t>(
                    (flippedTop + hwc_rect_get_height(&layer.displayFrame)) * scaleY);
            }

            // Ensure transition to COLOR_ATTACHMENT_OPTIMAL if we're about to draw (after clear)
            if (currentSwapchainLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                VkImageMemoryBarrier transitionToAttachment = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = curSrcAccessMask,
                    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    .oldLayout = currentSwapchainLayout,
                    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = currentSwapchainImage,
                    .subresourceRange = subresourceRange,
                };
                m_vk.vkCmdPipelineBarrier(cmdBuff, curSrcStageMask,
                                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                                          nullptr, 0, nullptr, 1, &transitionToAttachment);
                currentSwapchainLayout = transitionToAttachment.newLayout;
                curSrcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                curSrcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            }

            // Draw Background only if mask is allowed (single display mode)
            if (i == 0 && renderBackground && !disableMask) {
                m_compositorVk->drawScreenBackground(drawParams);

                // Draw subsequent passes in screen blend mode
                drawParams.useScreenBlend = true;

                // Adjust display rendering if a layout has been given
                const int targetWidth = drawParams.targetWidth;
                const int targetHeight = drawParams.targetHeight;
                Rect scaledDisplayRect = {};
                if (m_compositorVk->getScaledDisplayRect(scaledDisplayRect, targetWidth,
                                                         targetHeight)) {
                    drawParams.displayFrame.left = scaledDisplayRect.pos.x;
                    drawParams.displayFrame.top = scaledDisplayRect.pos.y;
                    drawParams.displayFrame.right =
                        drawParams.displayFrame.left + scaledDisplayRect.size.w;
                    drawParams.displayFrame.bottom =
                        drawParams.displayFrame.top + scaledDisplayRect.size.h;
                }
            }

            if (drawParams.displayFrame.right > drawParams.displayFrame.left &&
                drawParams.displayFrame.bottom > drawParams.displayFrame.top) {
                m_compositorVk->drawImage(drawParams, sourceImageInfoVk->imageView);
            }

            // Draw Mask only if mask is allowed (single display mode)
            if (i == 0 && m_compositorVk->hasScreenMask() && !disableMask) {
                m_compositorVk->drawScreenMask(drawParams);
            }
        }
    }

    VkImageMemoryBarrier releaseSwapchainImageBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = curSrcAccessMask,
        .dstAccessMask = 0,
        .oldLayout = currentSwapchainLayout,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = currentSwapchainImage,
        .subresourceRange = subresourceRange,
    };

    m_vk.vkCmdPipelineBarrier(cmdBuff, curSrcStageMask, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                              nullptr, 0, nullptr, 1, &releaseSwapchainImageBarrier);
    currentSwapchainLayout = releaseSwapchainImageBarrier.newLayout;
    curSrcStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    curSrcAccessMask = releaseSwapchainImageBarrier.dstAccessMask;

    VK_CHECK(m_vk.vkEndCommandBuffer(cmdBuff));

    VkFence postCompleteFence = postResource->m_swapchainImageReleaseFence;
    VK_CHECK(m_vk.vkResetFences(m_vkDevice, 1, &postCompleteFence));
    VkSemaphore postCompleteSemaphore = m_swapchainImageReleaseSemaphores[imageIndex];
    VkPipelineStageFlags waitStages[] = {acquireWaitStage};
    VkSubmitInfo submitInfo = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                               .waitSemaphoreCount = 1,
                               .pWaitSemaphores = &imageReadySem,
                               .pWaitDstStageMask = waitStages,
                               .commandBufferCount = 1,
                               .pCommandBuffers = &cmdBuff,
                               .signalSemaphoreCount = 1,
                               .pSignalSemaphores = &postCompleteSemaphore};
    {
        gfxstream::base::AutoLock lock(*m_compositorVkQueueLock);
        VK_CHECK(m_vk.vkQueueSubmit(m_compositorVkQueue, 1, &submitInfo, postCompleteFence));
    }
    std::shared_future<std::shared_ptr<PostResource>> postResourceFuture =
        std::async(std::launch::deferred, [postCompleteFence, postResource, this,
                                           imResources]() mutable {
            VkResult res = m_vk.vkWaitForFences(m_vkDevice, 1, &postCompleteFence, VK_TRUE,
                                                kVkWaitForFencesTimeoutNsecs);
            if (res == VK_TIMEOUT) {
                // Retry. If device lost, hopefully this returns immediately.
                res = m_vk.vkWaitForFences(m_vkDevice, 1, &postCompleteFence, VK_TRUE,
                                           kVkWaitForFencesTimeoutNsecs);
            }
            VK_CHECK(res);

            // This should always be waited even in failure
            if (imResources) {
                m_compositorVk->releaseImmediateModeResources(imResources);
            }
            return postResource;
        }).share();
    m_postResourceFutures[imageIndex] = postResourceFuture;

    auto swapChain = m_swapChainStateVk->getSwapChain();
    VkPresentInfoKHR presentInfo = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                                    .waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &postCompleteSemaphore,
                                    .swapchainCount = 1,
                                    .pSwapchains = &swapChain,
                                    .pImageIndices = &imageIndex};
    VkResult presentRes;
    {
        gfxstream::base::AutoLock lock(*m_swapChainVkQueueLock);
        presentRes = m_vk.vkQueuePresentKHR(m_swapChainVkQueue, &presentInfo);
    }
    if (shouldRecreateSwapchain(presentRes)) {
        postResourceFuture.wait();
        return PostResult{false, std::shared_future<void>()};
    }
    VK_CHECK(presentRes);
    return PostResult{true, std::async(std::launch::deferred, [postResourceFuture] {
                                // We can't directly wait for the VkFence here, because we
                                // share the VkFences on different frames, but we don't share
                                // the future on different frames. If we directly wait for the
                                // VkFence here, we may wait for a different frame if a new
                                // frame starts to be drawn before this future is waited.
                                postResourceFuture.wait();
                            }).share()};
}

VkFormatFeatureFlags DisplayVk::getFormatFeatures(VkFormat format, VkImageTiling tiling) {
    auto i = m_vkFormatProperties.find(format);
    if (i == m_vkFormatProperties.end()) {
        VkFormatProperties formatProperties;
        m_vk.vkGetPhysicalDeviceFormatProperties(m_vkPhysicalDevice, format, &formatProperties);
        i = m_vkFormatProperties.emplace(format, formatProperties).first;
    }
    const VkFormatProperties& formatProperties = i->second;
    VkFormatFeatureFlags formatFeatures = 0;
    // Host only uses DRM_FORMAT_MOD_LINEAR when this tiling is selected.
    if (tiling == VK_IMAGE_TILING_LINEAR || tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
        formatFeatures = formatProperties.linearTilingFeatures;
    } else if (tiling == VK_IMAGE_TILING_OPTIMAL) {
        formatFeatures = formatProperties.optimalTilingFeatures;
    } else {
        GFXSTREAM_ERROR("Unknown tiling %#" PRIx64 ".", static_cast<uint64_t>(tiling));
    }
    return formatFeatures;
}

bool DisplayVk::canPost(const VkImageCreateInfo& postImageCi) {
    // According to VUID-vkCmdBlitImage-srcImage-01999, the format features of srcImage must contain
    // VK_FORMAT_FEATURE_BLIT_SRC_BIT.
    VkFormatFeatureFlags formatFeatures = getFormatFeatures(postImageCi.format, postImageCi.tiling);
    if (!(formatFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        GFXSTREAM_ERROR(
            "VK_FORMAT_FEATURE_BLIT_SRC_BLIT is not supported for VkImage with format %s, tilling "
            "%s. Supported features are %s.",
            string_VkFormat(postImageCi.format), string_VkImageTiling(postImageCi.tiling),
            string_VkFormatFeatureFlags(formatFeatures).c_str());
        return false;
    }

    // According to VUID-vkCmdBlitImage-srcImage-06421, srcImage must not use a format that requires
    // a sampler Y’CBCR conversion.
    if (formatRequiresSamplerYcbcrConversion(postImageCi.format)) {
        GFXSTREAM_ERROR("Format %s requires a sampler Y'CbCr conversion. Can't be used to post.",
                        string_VkFormat(postImageCi.format));
        return false;
    }

    if (!(postImageCi.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        !(postImageCi.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        // According to VUID-vkCmdBlitImage-srcImage-00219, srcImage must have been created with
        // VK_IMAGE_USAGE_TRANSFER_SRC_BIT usage flag.
        // If we use drawImage, we need VK_IMAGE_USAGE_SAMPLED_BIT.
        GFXSTREAM_ERROR(
            "The VkImage is not created with the VK_IMAGE_USAGE_TRANSFER_SRC_BIT or "
            "VK_IMAGE_USAGE_SAMPLED_BIT usage flag. The usage flags are %s.",
            string_VkImageUsageFlags(postImageCi.usage).c_str());
        return false;
    }

    VkFormat swapChainFormat = m_swapChainStateVk->getFormat();
    if (formatIsSInt(postImageCi.format) || formatIsSInt(swapChainFormat)) {
        // According to VUID-vkCmdBlitImage-srcImage-00229, if either of srcImage or dstImage was
        // created with a signed integer VkFormat, the other must also have been created with a
        // signed integer VkFormat.
        if (!(formatIsSInt(postImageCi.format) && formatIsSInt(m_swapChainStateVk->getFormat()))) {
            GFXSTREAM_ERROR(
                "The format(%s) doesn't match with the format of the presentable image(%s): either "
                "of the formats is a signed integer VkFormat, but the other is not.",
                string_VkFormat(postImageCi.format), string_VkFormat(swapChainFormat));
            return false;
        }
    }

    if (formatIsUInt(postImageCi.format) || formatIsUInt(swapChainFormat)) {
        // According to VUID-vkCmdBlitImage-srcImage-00230, if either of srcImage or dstImage was
        // created with an unsigned integer VkFormat, the other must also have been created with an
        // unsigned integer VkFormat.
        if (!(formatIsUInt(postImageCi.format) && formatIsUInt(swapChainFormat))) {
            GFXSTREAM_ERROR(
                "The format(%s) doesn't match with the format of the presentable image(%s): either "
                "of the formats is an unsigned integer VkFormat, but the other is not.",
                string_VkFormat(postImageCi.format), string_VkFormat(swapChainFormat));
            return false;
        }
    }

    if (formatIsDepthOrStencil(postImageCi.format) || formatIsDepthOrStencil(swapChainFormat)) {
        // According to VUID-vkCmdBlitImage-srcImage-00231, if either of srcImage or dstImage was
        // created with a depth/stencil format, the other must have exactly the same format.
        if (postImageCi.format != swapChainFormat) {
            GFXSTREAM_ERROR(
                "The format(%s) doesn't match with the format of the presentable image(%s): either "
                "of the formats is a depth/stencil VkFormat, but the other is not the same format.",
                string_VkFormat(postImageCi.format), string_VkFormat(swapChainFormat));
            return false;
        }
    }

    if (postImageCi.samples != VK_SAMPLE_COUNT_1_BIT) {
        // According to VUID-vkCmdBlitImage-srcImage-00233, srcImage must have been created with a
        // samples value of VK_SAMPLE_COUNT_1_BIT.
        GFXSTREAM_ERROR(
            "The VkImage is not created with the VK_SAMPLE_COUNT_1_BIT samples value. The samples "
            "value is %s.",
            string_VkSampleCountFlagBits(postImageCi.samples));
        return false;
    }
    if (postImageCi.flags & VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT) {
        // According to VUID-vkCmdBlitImage-dstImage-02545, dstImage and srcImage must not have been
        // created with flags containing VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT.
        GFXSTREAM_ERROR(
            "The VkImage can't be created with flags containing "
            "VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT. The flags are %s.",
            string_VkImageCreateFlags(postImageCi.flags).c_str());
        return false;
    }
    return true;
}

std::shared_ptr<DisplayVk::PostResource> DisplayVk::PostResource::create(
    const VulkanDispatch& vk, VkDevice vkDevice, VkCommandPool vkCommandPool) {
    VkFenceCreateInfo fenceCi = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    VkFence fence;
    VK_CHECK(vk.vkCreateFence(vkDevice, &fenceCi, nullptr, &fence));

    const VkSemaphoreCreateInfo semaphoreCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    VkSemaphore acquireSemaphore = VK_NULL_HANDLE;
    VK_CHECK(vk.vkCreateSemaphore(vkDevice, &semaphoreCi, nullptr, &acquireSemaphore));
    VkCommandBuffer commandBuffer;
    VkCommandBufferAllocateInfo commandBufferAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vkCommandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VK_CHECK(vk.vkAllocateCommandBuffers(vkDevice, &commandBufferAllocInfo, &commandBuffer));

    return std::shared_ptr<PostResource>(new PostResource(
        vk, vkDevice, vkCommandPool, fence, acquireSemaphore, commandBuffer));
}

DisplayVk::PostResource::~PostResource() {
    m_vk.vkFreeCommandBuffers(m_vkDevice, m_vkCommandPool, 1, &m_vkCommandBuffer);
    m_vk.vkDestroyFence(m_vkDevice, m_swapchainImageReleaseFence, nullptr);
    m_vk.vkDestroySemaphore(m_vkDevice, m_swapchainImageAcquireSemaphore, nullptr);
}

DisplayVk::PostResource::PostResource(const VulkanDispatch& vk, VkDevice vkDevice,
                                      VkCommandPool vkCommandPool,
                                      VkFence swapchainImageReleaseFence,
                                      VkSemaphore swapchainImageAcquireSemaphore,
                                      VkCommandBuffer vkCommandBuffer)
    : m_swapchainImageReleaseFence(swapchainImageReleaseFence),
      m_swapchainImageAcquireSemaphore(swapchainImageAcquireSemaphore),
      m_vkCommandBuffer(vkCommandBuffer),
      m_vk(vk),
      m_vkDevice(vkDevice),
      m_vkCommandPool(vkCommandPool) {}

std::unique_ptr<DisplayVk::ImageBorrowResource> DisplayVk::ImageBorrowResource::create(
    const VulkanDispatch& vk, VkDevice device, VkCommandPool commandPool) {
    const VkCommandBufferAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .pNext = nullptr,
        .commandPool = commandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VK_CHECK(vk.vkAllocateCommandBuffers(device, &allocInfo, &commandBuffer));
    const VkFenceCreateInfo fenceCi = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    VkFence fence = VK_NULL_HANDLE;
    VK_CHECK(vk.vkCreateFence(device, &fenceCi, nullptr, &fence));
    return std::unique_ptr<ImageBorrowResource>(
        new ImageBorrowResource(vk, device, commandPool, fence, commandBuffer));
}

DisplayVk::ImageBorrowResource::~ImageBorrowResource() {
    m_vk.vkDestroyFence(m_vkDevice, m_completeFence, nullptr);
    m_vk.vkFreeCommandBuffers(m_vkDevice, m_vkCommandPool, 1, &m_vkCommandBuffer);
}

DisplayVk::ImageBorrowResource::ImageBorrowResource(const VulkanDispatch& vk, VkDevice device,
                                                    VkCommandPool commandPool, VkFence fence,
                                                    VkCommandBuffer commandBuffer)
    : m_completeFence(fence),
      m_vkCommandBuffer(commandBuffer),
      m_vk(vk),
      m_vkDevice(device),
      m_vkCommandPool(commandPool) {}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
