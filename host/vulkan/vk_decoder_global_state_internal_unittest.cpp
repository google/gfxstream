// Copyright (c) 2026 The Android Open Source Project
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

// TODO: This file is a temporary studio-only solution for existing unit tests
// that directly inspect or inject VkDecoderGlobalState::Impl internals and
// therefore still #include "vk_decoder_global_state.cpp". Do not add new tests
// here; add new unit tests to the upstream/GitHub version of
// vk_decoder_global_state_unittest.cpp using public VkDecoderGlobalState APIs.

#ifdef CONFIG_AEMU

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "gfxstream/BumpPool.h"
#include "gfxstream/host/features.h"
#include "vk_decoder_global_state.cpp"
#include "vk_utils.h"
#include "vulkan_boxed_handles.h"
#include "vulkan_dispatch.h"

namespace gfxstream {
namespace host {
namespace vk {

struct VkDecoderGlobalStateInternalTestPeer {
    VkDecoderGlobalState::Impl impl{VkDecoderGlobalState::Impl::InternalTestTag{}};

    void collectDescriptorPoolIds(gfxstream::base::BumpPool* pool, VkDevice device,
                                  VkDescriptorPool descriptorPool, uint32_t* pPoolIdCount,
                                  uint64_t* pPoolIds) {
        impl.on_vkCollectDescriptorPoolIdsGOOGLE(pool, kInvalidSnapshotApiCallHandle,
                                                 Boxed<VkDevice>(device), descriptorPool,
                                                 pPoolIdCount, pPoolIds);
    }

    VkDescriptorSet getOrAllocateDescriptorSetFromPoolAndId(VulkanDispatch* vk, VkDevice device,
                                                            VkDescriptorPool pool,
                                                            VkDescriptorSetLayout setLayout,
                                                            uint64_t poolId, uint32_t pendingAlloc,
                                                            bool* didAlloc) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.getOrAllocateDescriptorSetFromPoolAndIdLocked(vk, device, pool, setLayout,
                                                                  poolId, pendingAlloc, didAlloc);
    }

    void commitDescriptorSetUpdates(
        gfxstream::base::BumpPool* pool, VulkanDispatch* vk, VkDevice device,
        uint32_t descriptorPoolCount, const VkDescriptorPool* pDescriptorPools,
        uint32_t descriptorSetCount, const VkDescriptorSetLayout* pDescriptorSetLayouts,
        const uint64_t* pDescriptorSetPoolIds, const uint32_t* pDescriptorSetWhichPool,
        const uint32_t* pDescriptorSetPendingAllocation,
        const uint32_t* pDescriptorWriteStartingIndices, uint32_t pendingDescriptorWriteCount,
        const VkWriteDescriptorSet* pPendingDescriptorWrites,
        bool needToUnboxDescriptorSet = false) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        impl.on_vkQueueCommitDescriptorSetUpdatesGOOGLELocked(
            pool, kInvalidSnapshotApiCallHandle, vk, device, descriptorPoolCount, pDescriptorPools,
            descriptorSetCount, pDescriptorSetLayouts, pDescriptorSetPoolIds,
            pDescriptorSetWhichPool, pDescriptorSetPendingAllocation,
            pDescriptorWriteStartingIndices, pendingDescriptorWriteCount, pPendingDescriptorWrites,
            needToUnboxDescriptorSet);
    }

    // Mirrors vkDestroyInstanceImpl: extracts the instance and everything it
    // owns from the Impl info maps.
    InstanceObjects extractInstanceObjectsForCleanupTest(VkInstance unboxedInstance) {
        InstanceObjects instanceObjects;
        std::lock_guard<std::mutex> lock(impl.mMutex);
        impl.extractInstanceAndDependenciesLocked(unboxedInstance, instanceObjects);
        return instanceObjects;
    }

    void destroyInstanceObjects(InstanceObjects& instanceObjects) {
        impl.destroyInstanceObjects(instanceObjects);
    }

    void setSnapshotsEnabled(bool enabled) { impl.mSnapshotsEnabled = enabled; }

    VkDevice registerSnapshotImageTestRig(VulkanDispatch* globalVk, VulkanDispatch* instanceVk,
                                          VulkanDispatch* deviceVk, VkInstance unboxedInstance,
                                          VkPhysicalDevice unboxedPhysicalDevice,
                                          VkDevice unboxedDevice, uint32_t apiVersion,
                                          std::vector<std::string> instanceExtensions = {}) {
        impl.m_vk = globalVk;
        Boxed<VkInstance> boxedInstance = new_boxed_VkInstance(unboxedInstance, instanceVk);
        Boxed<VkPhysicalDevice> boxedPhysDev =
            new_boxed_VkPhysicalDevice(unboxedPhysicalDevice, instanceVk);
        Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, deviceVk);

        VkPhysicalDeviceMemoryProperties hostMemProps = {};
        hostMemProps.memoryHeapCount = 1;
        hostMemProps.memoryHeaps[0].size = 64ULL * 1024 * 1024;
        hostMemProps.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
        hostMemProps.memoryTypeCount = 1;
        hostMemProps.memoryTypes[0].heapIndex = 0;
        hostMemProps.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        std::lock_guard<std::mutex> lock(impl.mMutex);
        InstanceInfo& instanceInfo = impl.mInstanceInfo[unboxedInstance];
        instanceInfo.apiVersion = apiVersion;
        instanceInfo.enabledExtensionNames = std::move(instanceExtensions);
        instanceInfo.boxed = boxedInstance;
        instanceInfo.boxedPhysicalDevices = {boxedPhysDev};

        PhysicalDeviceInfo& physDevInfo = impl.mPhysdevInfo[unboxedPhysicalDevice];
        physDevInfo.instance = unboxedInstance;
        physDevInfo.props.apiVersion = apiVersion;
        physDevInfo.memoryPropertiesHelper =
            std::make_unique<EmulatedPhysicalDeviceMemoryProperties>(
                hostMemProps, /*hostColorBufferMemoryTypeIndex=*/0, gfxstream::host::FeatureSet{});

        DeviceInfo& devInfo = impl.mDeviceInfo[unboxedDevice];
        devInfo.physicalDevice = unboxedPhysicalDevice;
        devInfo.boxed = boxedDevice;
        devInfo.maxImageDimension2D = 4096;
        devInfo.decompPipelines =
            std::make_unique<GpuDecompressionPipelineManager>(deviceVk, unboxedDevice);
        devInfo.deviceOpTracker = std::make_shared<DeviceOpTracker>(unboxedDevice, deviceVk);
        devInfo.externalFencePool =
            std::make_unique<ExternalFencePool<VulkanDispatch>>(deviceVk, unboxedDevice);
        return boxedDevice.value();
    }

    VkResult createImage(gfxstream::base::BumpPool* pool, VkDevice boxedDevice,
                         const VkImageCreateInfo* pCreateInfo, VkImage* pImage) {
        return impl.on_vkCreateImage(pool, kInvalidSnapshotApiCallHandle,
                                     Boxed<VkDevice>(boxedDevice), pCreateInfo, nullptr, pImage);
    }

    void setBatchedDescriptorSetUpdateEnabled(bool enabled) {
        impl.mBatchedDescriptorSetUpdateEnabled = enabled;
    }

    VkResult createDescriptorSetLayout(Boxed<VkDevice> boxedDevice,
                                       const VkDescriptorSetLayoutCreateInfo* createInfo,
                                       Boxed<VkDescriptorSetLayout>* outBoxedLayout) {
        VkDescriptorSetLayout rawLayout = VK_NULL_HANDLE;
        VkResult res = impl.on_vkCreateDescriptorSetLayout(
            nullptr, kInvalidSnapshotApiCallHandle, boxedDevice, createInfo, nullptr, &rawLayout);
        *outBoxedLayout = Boxed<VkDescriptorSetLayout>(rawLayout);
        return res;
    }

    void destroyDescriptorSetLayout(Boxed<VkDevice> boxedDevice,
                                    VkDescriptorSetLayout unboxedLayout) {
        impl.on_vkDestroyDescriptorSetLayout(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                             unboxedLayout, nullptr);
    }

    VkResult createDescriptorPool(Boxed<VkDevice> boxedDevice,
                                  const VkDescriptorPoolCreateInfo* createInfo,
                                  Boxed<VkDescriptorPool>* outBoxedPool) {
        VkDescriptorPool rawPool = VK_NULL_HANDLE;
        VkResult res = impl.on_vkCreateDescriptorPool(nullptr, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, createInfo, nullptr, &rawPool);
        *outBoxedPool = Boxed<VkDescriptorPool>(rawPool);
        return res;
    }

    VkResult resetDescriptorPool(Boxed<VkDevice> boxedDevice, VkDescriptorPool unboxedPool) {
        return impl.on_vkResetDescriptorPool(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                             unboxedPool, 0);
    }

    void destroyDescriptorPool(Boxed<VkDevice> boxedDevice, VkDescriptorPool unboxedPool) {
        impl.on_vkDestroyDescriptorPool(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                        unboxedPool, nullptr);
    }

    VkResult allocateDescriptorSets(Boxed<VkDevice> boxedDevice,
                                    const VkDescriptorSetAllocateInfo* allocInfo,
                                    VkDescriptorSet* outBoxedSets) {
        return impl.on_vkAllocateDescriptorSets(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                allocInfo, outBoxedSets);
    }

    VkResult freeDescriptorSets(Boxed<VkDevice> boxedDevice, VkDescriptorPool unboxedPool,
                                uint32_t count, const VkDescriptorSet* unboxedSets) {
        return impl.on_vkFreeDescriptorSets(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                            unboxedPool, count, unboxedSets);
    }

    void updateDescriptorSets(gfxstream::base::BumpPool* pool, Boxed<VkDevice> boxedDevice,
                              uint32_t writeCount, const VkWriteDescriptorSet* writes,
                              uint32_t copyCount, const VkCopyDescriptorSet* copies) {
        impl.on_vkUpdateDescriptorSets(pool, kInvalidSnapshotApiCallHandle, boxedDevice, writeCount,
                                       writes, copyCount, copies);
    }

    void registerPreallocatedPoolWithState(VkDevice unboxedDevice, VkDescriptorPool unboxedPool,
                                           Boxed<VkDescriptorPool> boxedPool, uint32_t maxSets,
                                           VkDescriptorType type, uint32_t descriptorCount,
                                           std::vector<Boxed<VkDescriptorSet>> preallocatedIds) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        DescriptorPoolInfo info = {};
        info.device = unboxedDevice;
        info.boxed = boxedPool;
        info.maxSets = maxSets;
        info.usedSets = 0;
        info.pools.push_back({type, descriptorCount, 0});
        info.preallocatedBoxedSets = std::move(preallocatedIds);
        impl.mDescriptorPoolInfo[unboxedPool] = std::move(info);
    }

    uint32_t descriptorPoolUsedSets(VkDescriptorPool unboxedPool) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mDescriptorPoolInfo.at(unboxedPool).usedSets;
    }

    uint32_t descriptorPoolUsedCount(VkDescriptorPool unboxedPool, size_t poolIdx = 0) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mDescriptorPoolInfo.at(unboxedPool).pools.at(poolIdx).used;
    }

    size_t sparseBindingWriteCount(VkDescriptorSet unboxedSet, uint32_t binding) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mDescriptorSetInfo.at(unboxedSet).allWrites.at(binding).size();
    }

    bool sparseBindingHasImageView(VkDescriptorSet unboxedSet, uint32_t binding, uint32_t elem,
                                   VkImageView expectedView) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        const auto& map = impl.mDescriptorSetInfo.at(unboxedSet).allWrites.at(binding);
        auto it = map.find(elem);
        return it != map.end() &&
               it->second.writeType == DescriptorSetInfo::DescriptorWriteType::ImageInfo &&
               it->second.imageInfo.imageView == expectedView;
    }

    void setGuestVulkanOnly(bool enabled) { impl.mGuestVulkanOnly = enabled; }

    void registerCommandBuffer(VkCommandBuffer unboxedCmdBuf, Boxed<VkCommandBuffer> boxedCmdBuf) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        CommandBufferInfo& cmdInfo = impl.mCommandBufferInfo[unboxedCmdBuf];
        cmdInfo.boxed = boxedCmdBuf;
    }

    void cmdBindDescriptorSets(Boxed<VkCommandBuffer> boxedCmdBuf,
                               VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
                               uint32_t firstSet, uint32_t descriptorSetCount,
                               const VkDescriptorSet* pDescriptorSets, uint32_t dynamicOffsetCount,
                               const uint32_t* pDynamicOffsets) {
        impl.on_vkCmdBindDescriptorSets(nullptr, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                        pipelineBindPoint, layout, firstSet, descriptorSetCount,
                                        pDescriptorSets, dynamicOffsetCount, pDynamicOffsets);
    }

    CommandBufferInfo commandBufferInfo(VkCommandBuffer unboxedCmdBuf) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mCommandBufferInfo.at(unboxedCmdBuf);
    }

    bool needsShadowImageBindForTest(VulkanDispatch* vk, VkDevice unboxedDevice,
                                     VkImage unboxedImage, HandleType boundColorBuffer) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        MemoryInfo memInfo = {};
        memInfo.device = unboxedDevice;
        memInfo.boundColorBuffer = boundColorBuffer;
        const ImageInfo* imgInfo = gfxstream::base::find(impl.mImageInfo, unboxedImage);
        return impl.needsShadowImageBindLocked(vk, unboxedDevice, &memInfo, unboxedImage, imgInfo);
    }

    void attachCompressInfoForTest(VkDevice unboxedDevice, VkImage unboxedImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        ImageInfo& imgInfo = impl.mImageInfo.at(unboxedImage);
        imgInfo.compressInfo = std::make_unique<CompressedImageInfo>(unboxedDevice);
        imgInfo.compressInfo->setOutputImage(unboxedImage);
    }

    void attachAnbInfoForTest(VkImage unboxedImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        ImageInfo& imgInfo = impl.mImageInfo.at(unboxedImage);
        imgInfo.anbInfo = std::unique_ptr<AndroidNativeBufferInfo>(new AndroidNativeBufferInfo());
    }

    bool performShadowImageBindForTest(VulkanDispatch* vk, VkDevice unboxedDevice,
                                       VkDeviceMemory unboxedMemory, uint32_t memoryIndex,
                                       VkDeviceSize memorySize, VkImage* unboxedImage,
                                       VkDeviceSize memoryOffset = 0) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        DeviceInfo* devInfo = gfxstream::base::find(impl.mDeviceInfo, unboxedDevice);
        MemoryInfo memInfo = {};
        memInfo.device = unboxedDevice;
        memInfo.memoryIndex = memoryIndex;
        memInfo.size = memorySize;
        ImageInfo* imgInfo = gfxstream::base::find(impl.mImageInfo, *unboxedImage);
        return impl.performShadowImageBindLocked(vk, unboxedDevice, devInfo, &memInfo, unboxedImage,
                                                 &imgInfo, unboxedMemory, memoryOffset);
    }

    VkImageTiling imageTiling(VkImage unboxedImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mImageInfo.at(unboxedImage).imageCreateInfoShallow.tiling;
    }

    VkImageUsageFlags imageUsage(VkImage unboxedImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mImageInfo.at(unboxedImage).imageCreateInfoShallow.usage;
    }

    bool isShadowedImage(VkImage unboxedImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return std::holds_alternative<ImageInfo::ShadowedImageMemory>(
            impl.mImageInfo.at(unboxedImage).memoryState);
    }

    void setupShadowImageBarrierScenarioForTest(
        VkDevice unboxedDevice, VkCommandBuffer unboxedCmdBuf, VkImage optimalImage,
        VkImage linearImage, VkDeviceMemory linearMem, VkDeviceMemory optimalMem,
        bool markRenderedInCmdBuffer,
        VkImageLayout preBarrierLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        DeviceInfo& devInfo = impl.mDeviceInfo[unboxedDevice];
        devInfo.emulateTextureEtc2 = false;
        devInfo.emulateTextureAstc = false;

        ImageInfo& imgInfo = impl.mImageInfo[optimalImage];
        imgInfo.device = unboxedDevice;
        imgInfo.imageCreateInfoShallow.extent = {64, 64, 1};
        imgInfo.layout = markRenderedInCmdBuffer ? preBarrierLayout : VK_IMAGE_LAYOUT_UNDEFINED;
        imgInfo.memoryState = ImageInfo::ShadowedImageMemory{
            .linearImage = linearImage,
            .linearImageMemory = linearMem,
            .linearImageLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
            .optimalImage = optimalImage,
            .optimalImageMemory = optimalMem,
        };

        CommandBufferInfo& cmdInfo = impl.mCommandBufferInfo[unboxedCmdBuf];
        cmdInfo = {};
        cmdInfo.device = unboxedDevice;
        if (markRenderedInCmdBuffer) {
            cmdInfo.renderedShadowImages.insert(optimalImage);
            cmdInfo.imageLayouts[optimalImage] = preBarrierLayout;
        }
    }

    void cmdPipelineBarrierForTest(Boxed<VkCommandBuffer> boxedCmdBuf,
                                   VkImageMemoryBarrier* barrier) {
        gfxstream::base::BumpPool pool;
        impl.on_vkCmdPipelineBarrier(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                     nullptr, 1, barrier);
    }

    void cmdPipelineBarrier2ForTest(Boxed<VkCommandBuffer> boxedCmdBuf,
                                    VkImageMemoryBarrier2* barrier2) {
        gfxstream::base::BumpPool pool;
        VkDependencyInfo depInfo = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .pNext = nullptr,
            .dependencyFlags = 0,
            .memoryBarrierCount = 0,
            .pMemoryBarriers = nullptr,
            .bufferMemoryBarrierCount = 0,
            .pBufferMemoryBarriers = nullptr,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = barrier2,
        };
        impl.on_vkCmdPipelineBarrier2(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf, &depInfo);
    }

    bool isImageMarkedRenderedInCmdBuffer(VkCommandBuffer unboxedCmdBuf, VkImage optimalImage) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        const auto& set = impl.mCommandBufferInfo.at(unboxedCmdBuf).renderedShadowImages;
        return set.find(optimalImage) != set.end();
    }

    void registerMappedMemoryForTest(VkDeviceMemory unboxedMemory, void* hostPtr,
                                     VkDeviceSize size) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        MemoryInfo info = {};
        info.ptr = hostPtr;
        info.size = size;
        impl.mMemoryInfo[unboxedMemory] = std::move(info);
    }

    void setGlDirectMemEnabledForTest(bool enabled) {
        impl.mTestFeatures.GlDirectMem.setEnabled(enabled);
    }

    void setUseOldMemoryCleanupPathForTest(bool enabled) {
        impl.mUseOldMemoryCleanupPath = enabled;
    }

    void* memoryPageAlignedHva(VkDeviceMemory unboxedMemory) {
        std::lock_guard<std::mutex> lock(impl.mMutex);
        return impl.mMemoryInfo.at(unboxedMemory).pageAlignedHva;
    }

    VkResult mapMemoryForTest(Boxed<VkDevice> boxedDevice, VkDeviceMemory unboxedMemory,
                              VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags,
                              void** ppData) {
        gfxstream::base::BumpPool pool;
        return impl.on_vkMapMemory(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, unboxedMemory,
                                   offset, size, flags, ppData);
    }

    VkResult mapMemory2ForTest(Boxed<VkDevice> boxedDevice, const VkMemoryMapInfo* pMemoryMapInfo,
                               void** ppData) {
        gfxstream::base::BumpPool pool;
        return impl.on_vkMapMemory2(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                    pMemoryMapInfo, ppData);
    }

    VkResult mapMemoryIntoAddressSpaceForTest(Boxed<VkDevice> boxedDevice,
                                              VkDeviceMemory unboxedMemory, uint64_t* pAddress) {
        gfxstream::base::BumpPool pool;
        return impl.on_vkMapMemoryIntoAddressSpaceGOOGLE(&pool, kInvalidSnapshotApiCallHandle,
                                                         boxedDevice, unboxedMemory, pAddress);
    }

    // Peer of the tests ported from goog/main at the end of this file. Unlike the peer above,
    // it owns a VkDecoderGlobalState and installs it as the global one while it is alive:
    // VkDecoder and unbox_VkQueue() look the state up with VkDecoderGlobalState::get(). It is
    // nested here so that it has the friendship of VkDecoderGlobalStateInternalTestPeer.
    struct WithGlobalState {
        VkDecoderGlobalState state{std::unique_ptr<VkDecoderGlobalState::Impl>(
            new VkDecoderGlobalState::Impl(VkDecoderGlobalState::Impl::InternalTestTag{}))};
        VkDecoderGlobalState::Impl& impl = *state.mImpl;
        VkDecoderGlobalState* prevGlobalState = nullptr;

        WithGlobalState() : prevGlobalState(sGlobalDecoderState) { sGlobalDecoderState = &state; }

        ~WithGlobalState() { sGlobalDecoderState = prevGlobalState; }

        void setVulkanQueueSubmitWithCommands(bool enabled) {
            impl.mTestFeatures.VulkanQueueSubmitWithCommands.setEnabled(enabled);
        }

        struct ExportFenceSnapshot {
            bool exists = false;
            Boxed<VkFence> boxed;
            uint32_t pendingExportWaits = 0;
            bool recycleWhenExportWaitsDone = false;
        };

        void registerDeviceWithExternalFencePool(VkDevice unboxedDevice,
                                                 Boxed<VkDevice> boxedDevice, VulkanDispatch* vk,
                                                 std::optional<uint32_t> contextId = std::nullopt,
                                                 VulkanDispatch* globalVk = nullptr) {
            if (globalVk) {
                impl.m_vk = globalVk;
            }
            std::lock_guard<std::mutex> lock(impl.mMutex);
            DeviceInfo& devInfo = impl.mDeviceInfo[unboxedDevice];
            devInfo.boxed = boxedDevice;
            devInfo.virtioGpuContextId = contextId;
            devInfo.decompPipelines =
                std::make_unique<GpuDecompressionPipelineManager>(vk, unboxedDevice);
            devInfo.deviceOpTracker = std::make_shared<DeviceOpTracker>(unboxedDevice, vk);
            devInfo.externalFencePool =
                std::make_unique<ExternalFencePool<VulkanDispatch>>(vk, unboxedDevice);
        }

        void registerFence(VkDevice unboxedDevice, VulkanDispatch* vk, VkFence fence,
                           Boxed<VkFence> boxed) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            FenceInfo& info = impl.mFenceInfo[fence];
            info.device = unboxedDevice;
            info.vk = vk;
            info.boxed = boxed;
            info.external = false;
            info.setState(FenceInfo::State::kWaitable);
        }

        void registerExternalFence(VkDevice unboxedDevice, VulkanDispatch* vk, VkFence fence,
                                   Boxed<VkFence> boxed, uint32_t pendingExportWaits = 0,
                                   bool recycleWhenExportWaitsDone = false) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            FenceInfo& info = impl.mFenceInfo[fence];
            info.device = unboxedDevice;
            info.vk = vk;
            info.boxed = boxed;
            info.external = true;
            info.generation = ++impl.mNextFenceGeneration;
            info.setState(FenceInfo::State::kWaitable);
            info.pendingExportWaits = pendingExportWaits;
            info.recycleWhenExportWaitsDone = recycleWhenExportWaitsDone;
        }

        void registerExportSemaphoreSync(VkDevice unboxedDevice, VulkanDispatch* vk,
                                         uint64_t syncId, VkFence underlyingFence,
                                         uint32_t contextId = 0) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            ExportedSemaphoreSyncInfo& syncInfo =
                impl.mExportedSemaphoreSyncs[{.device = unboxedDevice, .syncId = syncId}];
            syncInfo.device = unboxedDevice;
            syncInfo.contextId = contextId;
            syncInfo.vk = vk;
            syncInfo.underlying = underlyingFence;
            syncInfo.tracksOrigFenceWait = true;
        }

        bool hasExportSemaphoreSync(VkDevice unboxedDevice, uint64_t syncId) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            return impl.mExportedSemaphoreSyncs.find({.device = unboxedDevice, .syncId = syncId}) !=
                   impl.mExportedSemaphoreSyncs.end();
        }

        ExportFenceSnapshot getExportFenceSnapshot(VkFence fence) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            auto* info = gfxstream::base::find(impl.mFenceInfo, fence);
            if (!info) {
                return {};
            }
            return {
                .exists = true,
                .boxed = info->boxed,
                .pendingExportWaits = info->pendingExportWaits,
                .recycleWhenExportWaitsDone = info->recycleWhenExportWaitsDone,
            };
        }

        void registerSemaphoreWithLatestFence(VkDevice unboxedDevice, VulkanDispatch* vk,
                                              VkSemaphore semaphore,
                                              Boxed<VkSemaphore> boxedSemaphore,
                                              VkFence latestFence, DeviceOpWaitable latestUse,
                                              std::weak_ptr<void> latestFenceLifetime = {}) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            DeviceInfo& devInfo = impl.mDeviceInfo[unboxedDevice];
            if (!devInfo.deviceOpTracker) {
                devInfo.deviceOpTracker = std::make_shared<DeviceOpTracker>(unboxedDevice, vk);
            }
            SemaphoreInfo& semInfo = impl.mSemaphoreInfo[semaphore];
            semInfo.device = unboxedDevice;
            semInfo.boxed = boxedSemaphore;
            auto* fi = gfxstream::base::find(impl.mFenceInfo, latestFence);
            semInfo.latestFence = latestFence;
            semInfo.latestFenceGeneration = fi ? fi->generation : 0;
            semInfo.latestFenceLifetime = std::move(latestFenceLifetime);
            semInfo.latestUse = std::move(latestUse);
        }

        VkFence popExternalFence(VkDevice unboxedDevice) {
            VkFenceCreateInfo createInfo = {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
            };
            std::lock_guard<std::mutex> lock(impl.mMutex);
            return impl.mDeviceInfo[unboxedDevice].externalFencePool->pop(&createInfo);
        }

        std::vector<VkFence> popAllExternalFences(VkDevice unboxedDevice) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            return impl.mDeviceInfo[unboxedDevice].externalFencePool->popAll();
        }

        void clearDeviceAndFenceInfo(VkDevice unboxedDevice) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            impl.mExportedSemaphoreSyncs.clear();
            impl.mSemaphoreInfo.clear();
            impl.mFenceInfo.clear();
            impl.mDeviceInfo.erase(unboxedDevice);
        }

        VkResult getSemaphoreGOOGLE(Boxed<VkDevice> boxedDevice, VkSemaphore semaphore,
                                    uint64_t syncId) {
            gfxstream::base::BumpPool pool;
            return impl.on_vkGetSemaphoreGOOGLE(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                semaphore, syncId);
        }

        VkResult resetFences(Boxed<VkDevice> boxedDevice, uint32_t fenceCount,
                             const VkFence* pFences) {
            gfxstream::base::BumpPool pool;
            return impl.on_vkResetFences(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                         fenceCount, pFences);
        }

        VkResult waitForExportedSemaphoreSync(Boxed<VkDevice> boxedDevice, uint64_t syncId,
                                              uint64_t timeout) {
            return state.waitForExportedSemaphoreSync(boxedDevice, syncId, timeout);
        }

        void cleanupContextExportedSemaphoreSyncs(uint32_t contextId) {
            state.cleanupContextExportedSemaphoreSyncs(contextId);
        }

        void registerNotWaitableFence(VkDevice unboxedDevice, VulkanDispatch* vk, VkFence fence,
                                      Boxed<VkFence> boxed) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            FenceInfo& info = impl.mFenceInfo[fence];
            info.device = unboxedDevice;
            info.vk = vk;
            info.boxed = boxed;
            info.external = false;
            info.generation = ++impl.mNextFenceGeneration;
            info.setState(FenceInfo::State::kNotWaitable);
        }

        VkResult createFence(Boxed<VkDevice> boxedDevice, bool exportSyncFd,
                             Boxed<VkFence>* outBoxedFence) {
            VkExportFenceCreateInfo exportCi = {
                .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
                .pNext = nullptr,
                .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
            };
            VkFenceCreateInfo createInfo = {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .pNext = exportSyncFd ? &exportCi : nullptr,
                .flags = 0,
            };
            VkFence rawFence = VK_NULL_HANDLE;
            gfxstream::base::BumpPool pool;
            VkResult res = impl.on_vkCreateFence(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                 &createInfo, nullptr, &rawFence);
            *outBoxedFence = Boxed<VkFence>(rawFence);
            return res;
        }

        void clearAll() {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            impl.clearLocked();
        }

        void destroyFence(VkDevice device, VulkanDispatch* vk, VkFence fence) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            impl.destroyFenceLocked(device, vk, fence, /*allowExternalFenceRecycling=*/true);
        }

        void destroyDevice(Boxed<VkDevice> boxedDevice) {
            gfxstream::base::BumpPool pool;
            impl.on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
        }

        void setDisableCoherentMemoryAndEmulate(bool enabled) {
            impl.mTestFeatures.VulkanDisableCoherentMemoryAndEmulate.setEnabled(enabled);
        }

        void setAllocateHostVisibleAsUdmabuf(bool enabled) {
            impl.mTestFeatures.VulkanAllocateHostVisibleAsUdmabuf.setEnabled(enabled);
        }

        void setDeviceContextId(VkDevice unboxedDevice, uint32_t contextId) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            impl.mDeviceInfo[unboxedDevice].virtioGpuContextId = contextId;
        }

        void registerDeviceAndQueueForSubmitTest(VulkanDispatch* deviceVk, VkDevice unboxedDevice,
                                                 Boxed<VkDevice> boxedDevice, VkQueue unboxedQueue,
                                                 Boxed<VkQueue> boxedQueue) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            DeviceInfo& devInfo = impl.mDeviceInfo[unboxedDevice];
            devInfo.boxed = boxedDevice;
            devInfo.deviceOpTracker = std::make_shared<DeviceOpTracker>(unboxedDevice, deviceVk);
            devInfo.asyncWaitState = std::make_shared<AsyncDeviceWaitState>();

            QueueInfo& queueInfo = impl.mQueueInfo[unboxedQueue];
            queueInfo.device = unboxedDevice;
            queueInfo.boxed = boxedQueue;
            queueInfo.queueMutex = std::make_shared<std::mutex>();
            queueInfo.pendingOps = std::make_shared<PhysicalQueuePendingOps>();
        }

        void registerMemoryForCoherentEmulationTest(VkDevice unboxedDevice,
                                                    VkDeviceMemory unboxedMem, void* ptr,
                                                    VkDeviceSize size, bool needUnmap,
                                                    bool hasSharedMemory, bool tracked = true) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            MemoryInfo& memInfo = impl.mMemoryInfo[unboxedMem];
            memInfo.device = unboxedDevice;
            memInfo.ptr = ptr;
            memInfo.size = size;
            memInfo.needUnmap = needUnmap;
            memInfo.isHostVisible = true;
            if (hasSharedMemory) {
                memInfo.sharedMemory.emplace("", 0);
            }
            if (tracked) {
                impl.mDeviceInfo[unboxedDevice].emulatedCoherentMemories.insert(unboxedMem);
            }
        }

        bool registerMemoryForGetBlobTest(
            VkDevice unboxedDevice, VkDeviceMemory unboxedMem, void* ptr, VkDeviceSize size,
            bool needUnmap, uint64_t blobId, uint32_t caching, bool withOpenSharedMemory,
            std::optional<HandleType> boundColorBuffer = std::nullopt) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            MemoryInfo& memInfo = impl.mMemoryInfo[unboxedMem];
            memInfo.device = unboxedDevice;
            memInfo.ptr = ptr;
            memInfo.size = size;
            memInfo.needUnmap = needUnmap;
            memInfo.isHostVisible = true;
            memInfo.boundColorBuffer = boundColorBuffer;
            memInfo.blobId = blobId;
            memInfo.caching = caching;
            if (withOpenSharedMemory) {
                memInfo.sharedMemory.emplace("", 4096);
                if (memInfo.sharedMemory->createNoMapping(0600) != 0) {
                    return false;
                }
            }
            return true;
        }

        bool isTrackedEmulatedCoherent(VkDevice unboxedDevice, VkDeviceMemory unboxedMem) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            const auto* devInfo = gfxstream::base::find(impl.mDeviceInfo, unboxedDevice);
            return devInfo && devInfo->emulatedCoherentMemories.count(unboxedMem) > 0;
        }

        VkResult getBlobGOOGLE(Boxed<VkDevice> boxedDevice, VkDeviceMemory unboxedMem) {
            gfxstream::base::BumpPool pool;
            return impl.on_vkGetBlobGOOGLE(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                           unboxedMem);
        }

        std::pair<uint64_t, bool> getMemoryHostmemIdAndMapped(VkDeviceMemory unboxedMem) {
            std::lock_guard<std::mutex> lock(impl.mMutex);
            const auto* info = gfxstream::base::find(impl.mMemoryInfo, unboxedMem);
            if (!info) {
                return {0, false};
            }
            return {info->hostmemId, info->virtioGpuMapped};
        }

        VkResult queueSubmit(Boxed<VkQueue> boxedQueue, uint32_t submitCount,
                             const VkSubmitInfo* pSubmits, VkFence unboxedFence) {
            return impl.on_vkQueueSubmit(nullptr, kInvalidSnapshotApiCallHandle, boxedQueue,
                                         submitCount, pSubmits, unboxedFence);
        }

        VkResult queueWaitIdle(Boxed<VkQueue> boxedQueue) {
            return impl.on_vkQueueWaitIdle(nullptr, kInvalidSnapshotApiCallHandle, boxedQueue);
        }

        VkResult getFenceStatus(Boxed<VkDevice> boxedDevice, VkFence unboxedFence) {
            return impl.on_vkGetFenceStatus(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                            unboxedFence);
        }

        VkResult waitForFences(Boxed<VkDevice> boxedDevice, uint32_t fenceCount,
                               const VkFence* pFences, VkBool32 waitAll, uint64_t timeout) {
            return impl.on_vkWaitForFences(nullptr, kInvalidSnapshotApiCallHandle, boxedDevice,
                                           fenceCount, pFences, waitAll, timeout);
        }
    };
};

namespace {

TEST(VkDecoderGlobalStateBindlessDescriptorTest,
     VariableDescriptorCountPoolValidationAndDefaultZero) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setBatchedDescriptorSetUpdateEnabled(true);

    static uint64_t sNextHandle = 0xe100'0000ULL;
    VulkanDispatch deviceVk = {};
    deviceVk.vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                              const VkAllocationCallbacks*,
                                              VkDescriptorSetLayout* pSetLayout) -> VkResult {
        *pSetLayout = reinterpret_cast<VkDescriptorSetLayout>(++sNextHandle);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* ci,
                                           VkDescriptorSet* pSets) -> VkResult {
        for (uint32_t i = 0; i < ci->descriptorSetCount; ++i) {
            pSets[i] = reinterpret_cast<VkDescriptorSet>(++sNextHandle);
        }
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorPool = [](VkDevice, VkDescriptorPool,
                                          const VkAllocationCallbacks*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xe001'0000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkDescriptorPool unboxedPool = reinterpret_cast<VkDescriptorPool>(0xe002'0000ULL);
    Boxed<VkDescriptorPool> boxedPool = new_boxed_non_dispatchable_VkDescriptorPool(unboxedPool);
    peer.registerPreallocatedPoolWithState(unboxedDevice, unboxedPool, boxedPool, /*maxSets=*/3,
                                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           /*descriptorCount=*/64, {});

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 500000,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorBindingFlags bindingFlag = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &bindingFlag,
    };
    VkDescriptorSetLayoutCreateInfo layoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsCi,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    Boxed<VkDescriptorSetLayout> boxedLayout;
    ASSERT_EQ(VK_SUCCESS, peer.createDescriptorSetLayout(boxedDevice, &layoutCi, &boxedLayout));
    VkDescriptorSetLayout unboxedLayout = unbox_VkDescriptorSetLayout(boxedLayout);

    // Exceeding pool capacity via explicit variable count fails validation.
    uint32_t tooMany = 128;
    VkDescriptorSetVariableDescriptorCountAllocateInfo varAi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pDescriptorCounts = &tooMany,
    };
    VkDescriptorSetAllocateInfo allocCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = &varAi,
        .descriptorPool = unboxedPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedLayout,
    };
    VkDescriptorSet boxedSet1 = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_POOL_MEMORY,
              peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSet1));
    EXPECT_EQ(0u, peer.descriptorPoolUsedSets(unboxedPool));

    // Requesting 16 descriptors from a 500k max-bound layout succeeds and charges 16.
    uint32_t validCount = 16;
    varAi.pDescriptorCounts = &validCount;
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSet1));
    EXPECT_EQ(1u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(16u, peer.descriptorPoolUsedCount(unboxedPool));

    // Omitting VkDescriptorSetVariableDescriptorCountAllocateInfo defaults the variable count to 0.
    allocCi.pNext = nullptr;
    VkDescriptorSet boxedSet2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSet2));
    EXPECT_EQ(2u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(16u, peer.descriptorPoolUsedCount(unboxedPool));

    peer.destroyDescriptorPool(boxedDevice, unboxedPool);
    delete_VkDescriptorPool(boxedPool);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedLayout);
    delete_VkDescriptorSetLayout(boxedLayout);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateBindlessDescriptorTest,
     NonPreallocatedBoxedSetsDoNotLeakUnderBatchedMode) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setBatchedDescriptorSetUpdateEnabled(true);
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    static uint64_t sNextHandle = 0xe200'0000ULL;
    VulkanDispatch deviceVk = {};
    deviceVk.vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                              const VkAllocationCallbacks*,
                                              VkDescriptorSetLayout* pSetLayout) -> VkResult {
        *pSetLayout = reinterpret_cast<VkDescriptorSetLayout>(++sNextHandle);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* ci,
                                           VkDescriptorSet* pSets) -> VkResult {
        for (uint32_t i = 0; i < ci->descriptorSetCount; ++i) {
            pSets[i] = reinterpret_cast<VkDescriptorSet>(++sNextHandle);
        }
        return VK_SUCCESS;
    };
    deviceVk.vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t,
                                       const VkDescriptorSet*) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkResetDescriptorPool = [](VkDevice, VkDescriptorPool,
                                        VkDescriptorPoolResetFlags) -> VkResult {
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorPool = [](VkDevice, VkDescriptorPool,
                                          const VkAllocationCallbacks*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xe201'0000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkDescriptorPool unboxedPool = reinterpret_cast<VkDescriptorPool>(0xe202'0000ULL);
    Boxed<VkDescriptorPool> boxedPool = new_boxed_non_dispatchable_VkDescriptorPool(unboxedPool);
    Boxed<VkDescriptorSet> preallocSlot =
        new_boxed_non_dispatchable_VkDescriptorSet(VK_NULL_HANDLE);
    uint64_t preallocId = preallocSlot.toRaw();
    peer.registerPreallocatedPoolWithState(unboxedDevice, unboxedPool, boxedPool, /*maxSets=*/4,
                                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           /*descriptorCount=*/64, {preallocSlot});

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1024,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorBindingFlags bindingFlag = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &bindingFlag,
    };
    VkDescriptorSetLayoutCreateInfo layoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsCi,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    Boxed<VkDescriptorSetLayout> boxedLayout;
    ASSERT_EQ(VK_SUCCESS, peer.createDescriptorSetLayout(boxedDevice, &layoutCi, &boxedLayout));
    VkDescriptorSetLayout unboxedLayout = unbox_VkDescriptorSetLayout(boxedLayout);

    uint32_t varCount = 8;
    VkDescriptorSetVariableDescriptorCountAllocateInfo varAi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pDescriptorCounts = &varCount,
    };
    VkDescriptorSetAllocateInfo allocCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = &varAi,
        .descriptorPool = unboxedPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedLayout,
    };

    // 1. Individual free deletes non-preallocated boxed handle.
    VkDescriptorSet boxedSync1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSync1));
    VkDescriptorSet unboxedSync1 = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSync1));
    ASSERT_EQ(VK_SUCCESS, peer.freeDescriptorSets(boxedDevice, unboxedPool, 1, &unboxedSync1));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync1)));
    EXPECT_TRUE(sBoxedHandleManager.isLive(preallocSlot));
    EXPECT_EQ(0u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(0u, peer.descriptorPoolUsedCount(unboxedPool));

    // 2. Pool reset deletes non-preallocated boxed handle while keeping preallocated slot alive.
    VkDescriptorSet boxedSync2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSync2));
    bool didAlloc = false;
    VkDescriptorSet preallocUnboxed = peer.getOrAllocateDescriptorSetFromPoolAndId(
        &deviceVk, unboxedDevice, unboxedPool, unboxedLayout, preallocId,
        /*pendingAlloc=*/1, &didAlloc);
    ASSERT_NE(VK_NULL_HANDLE, preallocUnboxed);
    EXPECT_EQ(preallocSlot, unboxed_to_boxed(preallocUnboxed));
    ASSERT_EQ(VK_SUCCESS, peer.resetDescriptorPool(boxedDevice, unboxedPool));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync2)));
    EXPECT_EQ(std::optional<UnboxedHandle>{kNullUnboxedHandle},
              sBoxedHandleManager.getUnderlying(preallocSlot));
    EXPECT_EQ(Boxed<VkDescriptorSet>(), unboxed_to_boxed(preallocUnboxed));
    EXPECT_EQ(0u, peer.descriptorPoolUsedSets(unboxedPool));

    // 3. Pool destroy deletes both non-preallocated and preallocated boxed handles.
    VkDescriptorSet boxedSync3 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, &boxedSync3));
    peer.destroyDescriptorPool(boxedDevice, unboxedPool);
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync3)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(preallocSlot));

    delete_VkDescriptorPool(boxedPool);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedLayout);
    delete_VkDescriptorSetLayout(boxedLayout);
    delete_VkDevice(boxedDevice);
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST(VkDecoderGlobalStateBindlessDescriptorTest, ReallocatingPoolIdAndSparseDescriptorCopy) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setBatchedDescriptorSetUpdateEnabled(true);
    gfxstream::base::BumpPool bumpPool;

    static uint64_t sNextHandle = 0xe300'0000ULL;
    VulkanDispatch deviceVk = {};
    deviceVk.vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                              const VkAllocationCallbacks*,
                                              VkDescriptorSetLayout* pSetLayout) -> VkResult {
        *pSetLayout = reinterpret_cast<VkDescriptorSetLayout>(++sNextHandle);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* ci,
                                           VkDescriptorSet* pSets) -> VkResult {
        for (uint32_t i = 0; i < ci->descriptorSetCount; ++i) {
            pSets[i] = reinterpret_cast<VkDescriptorSet>(++sNextHandle);
        }
        return VK_SUCCESS;
    };
    deviceVk.vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t,
                                       const VkDescriptorSet*) -> VkResult { return VK_SUCCESS; };
    static VkDescriptorSet sLastDriverUpdatedDstSet = VK_NULL_HANDLE;
    sLastDriverUpdatedDstSet = VK_NULL_HANDLE;
    deviceVk.vkUpdateDescriptorSets = [](VkDevice, uint32_t writeCount,
                                         const VkWriteDescriptorSet* pWrites, uint32_t,
                                         const VkCopyDescriptorSet*) {
        if (writeCount > 0 && pWrites != nullptr) {
            sLastDriverUpdatedDstSet = pWrites[0].dstSet;
        }
    };
    deviceVk.vkDestroyDescriptorPool = [](VkDevice, VkDescriptorPool,
                                          const VkAllocationCallbacks*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xe301'0000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkDescriptorPool unboxedPool = reinterpret_cast<VkDescriptorPool>(0xe302'0000ULL);
    Boxed<VkDescriptorPool> boxedPool = new_boxed_non_dispatchable_VkDescriptorPool(unboxedPool);
    Boxed<VkDescriptorSet> preallocSlot =
        new_boxed_non_dispatchable_VkDescriptorSet(VK_NULL_HANDLE);
    uint64_t preallocId = preallocSlot.toRaw();
    peer.registerPreallocatedPoolWithState(unboxedDevice, unboxedPool, boxedPool, /*maxSets=*/4,
                                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           /*descriptorCount=*/500000, {preallocSlot});

    VkDescriptorSetLayoutBinding fixedBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 4,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo fixedLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &fixedBinding,
    };
    Boxed<VkDescriptorSetLayout> boxedFixedLayout;
    ASSERT_EQ(VK_SUCCESS,
              peer.createDescriptorSetLayout(boxedDevice, &fixedLayoutCi, &boxedFixedLayout));
    VkDescriptorSetLayout unboxedFixedLayout = unbox_VkDescriptorSetLayout(boxedFixedLayout);

    // Re-realizing the same poolId releases previous pool accounting instead of double-charging.
    bool didAlloc = false;
    ASSERT_NE(VK_NULL_HANDLE,
              peer.getOrAllocateDescriptorSetFromPoolAndId(&deviceVk, unboxedDevice, unboxedPool,
                                                           unboxedFixedLayout, preallocId,
                                                           /*pendingAlloc=*/1, &didAlloc));
    EXPECT_EQ(1u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(4u, peer.descriptorPoolUsedCount(unboxedPool));

    ASSERT_NE(VK_NULL_HANDLE,
              peer.getOrAllocateDescriptorSetFromPoolAndId(&deviceVk, unboxedDevice, unboxedPool,
                                                           unboxedFixedLayout, preallocId,
                                                           /*pendingAlloc=*/1, &didAlloc));
    EXPECT_EQ(1u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(4u, peer.descriptorPoolUsedCount(unboxedPool));

    // Sparse high-index write and copy keep per-binding storage O(written descriptors).
    VkDescriptorSetLayoutBinding bindlessBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 200000,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorBindingFlags varFlag = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &varFlag,
    };
    VkDescriptorSetLayoutCreateInfo bindlessLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsCi,
        .bindingCount = 1,
        .pBindings = &bindlessBinding,
    };
    Boxed<VkDescriptorSetLayout> boxedBindlessLayout;
    ASSERT_EQ(VK_SUCCESS,
              peer.createDescriptorSetLayout(boxedDevice, &bindlessLayoutCi, &boxedBindlessLayout));
    VkDescriptorSetLayout unboxedBindlessLayout = unbox_VkDescriptorSetLayout(boxedBindlessLayout);

    uint32_t varCounts[2] = {200000, 200000};
    VkDescriptorSetVariableDescriptorCountAllocateInfo varAi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 2,
        .pDescriptorCounts = varCounts,
    };
    VkDescriptorSetLayout layouts[2] = {unboxedBindlessLayout, unboxedBindlessLayout};
    VkDescriptorSetAllocateInfo allocCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = &varAi,
        .descriptorPool = unboxedPool,
        .descriptorSetCount = 2,
        .pSetLayouts = layouts,
    };
    VkDescriptorSet boxedSets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    ASSERT_EQ(VK_SUCCESS, peer.allocateDescriptorSets(boxedDevice, &allocCi, boxedSets));
    VkDescriptorSet srcSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[0]));
    VkDescriptorSet dstSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[1]));

    VkImageView fakeView = reinterpret_cast<VkImageView>(0xe399'0000ULL);
    VkDescriptorImageInfo imgInfo = {
        .imageView = fakeView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = srcSet,
        .dstBinding = 0,
        .dstArrayElement = 123456,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &imgInfo,
    };
    VkCopyDescriptorSet copy = {
        .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
        .srcSet = srcSet,
        .srcBinding = 0,
        .srcArrayElement = 123456,
        .dstSet = dstSet,
        .dstBinding = 0,
        .dstArrayElement = 199999,
        .descriptorCount = 1,
    };
    peer.updateDescriptorSets(&bumpPool, boxedDevice, 1, &write, 1, &copy);

    EXPECT_EQ(1u, peer.sparseBindingWriteCount(srcSet, 0));
    EXPECT_EQ(1u, peer.sparseBindingWriteCount(dstSet, 0));
    EXPECT_TRUE(peer.sparseBindingHasImageView(dstSet, 0, 199999, fakeView));

    // Snapshot load replays writes with boxed dstSet and pendingAlloc = 0; verify
    // needToUnboxDescriptorSet unboxes dstSet to the underlying host VkDescriptorSet.
    uint64_t boxedDstId = reinterpret_cast<uint64_t>(boxedSets[1]);
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 0;
    uint32_t writeStartIdx = 0;
    VkWriteDescriptorSet snapshotWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = boxedSets[1],
        .dstBinding = 0,
        .dstArrayElement = 77777,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &imgInfo,
    };
    peer.commitDescriptorSetUpdates(&bumpPool, &deviceVk, unboxedDevice, 1, &unboxedPool, 1,
                                    &unboxedBindlessLayout, &boxedDstId, &whichPool, &pendingAlloc,
                                    &writeStartIdx, 1, &snapshotWrite,
                                    /*needToUnboxDescriptorSet=*/true);
    EXPECT_EQ(dstSet, sLastDriverUpdatedDstSet);
    EXPECT_TRUE(peer.sparseBindingHasImageView(dstSet, 0, 77777, fakeView));

    peer.destroyDescriptorPool(boxedDevice, unboxedPool);
    delete_VkDescriptorPool(boxedPool);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedFixedLayout);
    delete_VkDescriptorSetLayout(boxedFixedLayout);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedBindlessLayout);
    delete_VkDescriptorSetLayout(boxedBindlessLayout);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateBindlessDescriptorTest,
     BatchedPoolCreateUnpatchedFallbackAndInlineUniformBlock) {
    const size_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setBatchedDescriptorSetUpdateEnabled(true);
    gfxstream::base::BumpPool bumpPool;

    static uint64_t sNextHandle = 0xe400'0000ULL;
    static bool sFailNextAlloc = false;
    static uint32_t sLastSeenDriverVarCount = 0;
    sFailNextAlloc = false;
    sLastSeenDriverVarCount = 0;

    VulkanDispatch deviceVk = {};
    deviceVk.vkCreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo*,
                                         const VkAllocationCallbacks*,
                                         VkDescriptorPool* pPool) -> VkResult {
        *pPool = reinterpret_cast<VkDescriptorPool>(++sNextHandle);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorPool = [](VkDevice, VkDescriptorPool,
                                          const VkAllocationCallbacks*) {};
    deviceVk.vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                              const VkAllocationCallbacks*,
                                              VkDescriptorSetLayout* pSetLayout) -> VkResult {
        *pSetLayout = reinterpret_cast<VkDescriptorSetLayout>(++sNextHandle);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* ci,
                                           VkDescriptorSet* pSets) -> VkResult {
        if (sFailNextAlloc) {
            return VK_ERROR_OUT_OF_POOL_MEMORY;
        }
        const auto* varInfo =
            vk_find_struct<VkDescriptorSetVariableDescriptorCountAllocateInfo>(ci);
        sLastSeenDriverVarCount =
            (varInfo && varInfo->descriptorSetCount > 0 && varInfo->pDescriptorCounts)
                ? varInfo->pDescriptorCounts[0]
                : 0xffffffffu;
        for (uint32_t i = 0; i < ci->descriptorSetCount; ++i) {
            pSets[i] = reinterpret_cast<VkDescriptorSet>(++sNextHandle);
        }
        return VK_SUCCESS;
    };
    deviceVk.vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t,
                                       const VkDescriptorSet*) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkUpdateDescriptorSets = [](VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t,
                                         const VkCopyDescriptorSet*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xe401'0000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);

    // 1. on_vkCreateDescriptorPool uses mBatchedDescriptorSetUpdateEnabled without requiring
    // m_vkEmulation and mints preallocatedBoxedSets.
    VkDescriptorPoolSize poolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16},
        {VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 64},
    };
    VkDescriptorPoolCreateInfo poolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 3,
        .poolSizeCount = 2,
        .pPoolSizes = poolSizes,
    };
    Boxed<VkDescriptorPool> boxedPool;
    ASSERT_EQ(VK_SUCCESS, peer.createDescriptorPool(boxedDevice, &poolCi, &boxedPool));
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(boxedPool);

    uint32_t poolIdCount = 0;
    peer.collectDescriptorPoolIds(&bumpPool, boxedDevice.value(), unboxedPool, &poolIdCount,
                                  nullptr);
    ASSERT_EQ(3u, poolIdCount);
    std::vector<uint64_t> poolIds(poolIdCount, 0);
    peer.collectDescriptorPoolIds(&bumpPool, boxedDevice.value(), unboxedPool, &poolIdCount,
                                  poolIds.data());

    // 2. Unpatched batched guest allocating a variable-count layout via poolId gets a clamped
    // VkDescriptorSetVariableDescriptorCountAllocateInfo accounting for fixed same-type bindings.
    VkDescriptorSetLayoutBinding mixedBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 100, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorBindingFlags mixedFlags[2] = {
        0,
        VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT,
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo mixedFlagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 2,
        .pBindingFlags = mixedFlags,
    };
    VkDescriptorSetLayoutCreateInfo mixedLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &mixedFlagsCi,
        .bindingCount = 2,
        .pBindings = mixedBindings,
    };
    Boxed<VkDescriptorSetLayout> boxedMixedLayout;
    ASSERT_EQ(VK_SUCCESS,
              peer.createDescriptorSetLayout(boxedDevice, &mixedLayoutCi, &boxedMixedLayout));
    VkDescriptorSetLayout unboxedMixedLayout = unbox_VkDescriptorSetLayout(boxedMixedLayout);

    // 3. Driver allocation failure does not corrupt pool accounting or mDescriptorSetInfo.
    sFailNextAlloc = true;
    bool didAlloc = true;
    EXPECT_EQ(VK_NULL_HANDLE,
              peer.getOrAllocateDescriptorSetFromPoolAndId(&deviceVk, unboxedDevice, unboxedPool,
                                                           unboxedMixedLayout, poolIds[0],
                                                           /*pendingAlloc=*/1, &didAlloc));
    EXPECT_FALSE(didAlloc);
    EXPECT_EQ(0u, peer.descriptorPoolUsedSets(unboxedPool));
    EXPECT_EQ(0u, peer.descriptorPoolUsedCount(unboxedPool));

    sFailNextAlloc = false;
    VkDescriptorSet fallbackSet = peer.getOrAllocateDescriptorSetFromPoolAndId(
        &deviceVk, unboxedDevice, unboxedPool, unboxedMixedLayout, poolIds[0],
        /*pendingAlloc=*/1, &didAlloc);
    ASSERT_NE(VK_NULL_HANDLE, fallbackSet);
    EXPECT_TRUE(didAlloc);
    EXPECT_EQ(12u, sLastSeenDriverVarCount);
    EXPECT_EQ(16u, peer.descriptorPoolUsedCount(unboxedPool, 0));

    // 4. Zero-count InlineUniformBlock write does not wrap into a higher binding or abort the
    // remaining writes in the batch, and valid InlineUniformBlock copies do not wrap either.
    VkDescriptorSetLayoutBinding iubBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 0, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo iubLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = iubBindings,
    };
    Boxed<VkDescriptorSetLayout> boxedIubLayout;
    ASSERT_EQ(VK_SUCCESS,
              peer.createDescriptorSetLayout(boxedDevice, &iubLayoutCi, &boxedIubLayout));
    VkDescriptorSetLayout unboxedIubLayout = unbox_VkDescriptorSetLayout(boxedIubLayout);

    ASSERT_EQ(VK_SUCCESS, peer.freeDescriptorSets(boxedDevice, unboxedPool, 1, &fallbackSet));
    VkDescriptorSet iubSet = peer.getOrAllocateDescriptorSetFromPoolAndId(
        &deviceVk, unboxedDevice, unboxedPool, unboxedIubLayout, poolIds[0], /*pendingAlloc=*/1,
        &didAlloc);
    ASSERT_NE(VK_NULL_HANDLE, iubSet);

    uint8_t iubBytes[4] = {1, 2, 3, 4};
    VkWriteDescriptorSetInlineUniformBlock iubWriteNext = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK,
        .dataSize = 4,
        .pData = iubBytes,
    };
    VkImageView expectedImg = reinterpret_cast<VkImageView>(0xe499'0001ULL);
    VkDescriptorImageInfo imgInfo = {
        .imageView = expectedImg,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet batchWrites[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &iubWriteNext,
            .dstSet = iubSet,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = iubSet,
            .dstBinding = 1,
            .dstArrayElement = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = &imgInfo,
        },
    };
    peer.updateDescriptorSets(&bumpPool, boxedDevice, 2, batchWrites, 0, nullptr);
    EXPECT_EQ(0u, peer.sparseBindingWriteCount(iubSet, 0));
    EXPECT_EQ(1u, peer.sparseBindingWriteCount(iubSet, 1));
    EXPECT_TRUE(peer.sparseBindingHasImageView(iubSet, 1, 1, expectedImg));

    peer.destroyDescriptorPool(boxedDevice, unboxedPool);
    delete_VkDescriptorPool(boxedPool);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedMixedLayout);
    delete_VkDescriptorSetLayout(boxedMixedLayout);
    peer.destroyDescriptorSetLayout(boxedDevice, unboxedIubLayout);
    delete_VkDescriptorSetLayout(boxedIubLayout);
    delete_VkDevice(boxedDevice);
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST(VkDecoderGlobalStateCmdBindDescriptorSetsTest,
     GuestVulkanOnlySkipsAllDescriptorSetsAndGraphicsTracking) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setGuestVulkanOnly(true);

    static int sBindCalls = 0;
    sBindCalls = 0;
    VulkanDispatch deviceVk = {};
    deviceVk.vkCmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                                          uint32_t, uint32_t, const VkDescriptorSet*, uint32_t,
                                          const uint32_t*) { ++sBindCalls; };

    VkCommandBuffer unboxedCmdBuf = reinterpret_cast<VkCommandBuffer>(0xc001'0000ULL);
    Boxed<VkCommandBuffer> boxedCmdBuf = new_boxed_VkCommandBuffer(unboxedCmdBuf, &deviceVk);
    peer.registerCommandBuffer(unboxedCmdBuf, boxedCmdBuf);

    VkPipelineLayout graphicsLayout = reinterpret_cast<VkPipelineLayout>(0xc002'0000ULL);
    VkPipelineLayout computeLayout = reinterpret_cast<VkPipelineLayout>(0xc003'0000ULL);
    VkDescriptorSet graphicsSet = reinterpret_cast<VkDescriptorSet>(0xc004'0000ULL);
    VkDescriptorSet computeSet = reinterpret_cast<VkDescriptorSet>(0xc005'0000ULL);
    uint32_t dynamicOffset = 64;

    peer.cmdBindDescriptorSets(boxedCmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsLayout,
                               /*firstSet=*/0, /*descriptorSetCount=*/1, &graphicsSet,
                               /*dynamicOffsetCount=*/1, &dynamicOffset);
    EXPECT_EQ(1, sBindCalls);
    CommandBufferInfo info = peer.commandBufferInfo(unboxedCmdBuf);
    EXPECT_TRUE(info.allDescriptorSets.empty());
    EXPECT_EQ(VK_NULL_HANDLE, info.descriptorLayout);
    EXPECT_TRUE(info.currentDescriptorSets.empty());
    EXPECT_TRUE(info.dynamicOffsets.empty());

    peer.cmdBindDescriptorSets(boxedCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, computeLayout,
                               /*firstSet=*/2, /*descriptorSetCount=*/1, &computeSet,
                               /*dynamicOffsetCount=*/1, &dynamicOffset);
    EXPECT_EQ(2, sBindCalls);
    info = peer.commandBufferInfo(unboxedCmdBuf);
    EXPECT_TRUE(info.allDescriptorSets.empty());
    EXPECT_EQ(computeLayout, info.descriptorLayout);
    EXPECT_EQ(2u, info.firstSet);
    EXPECT_THAT(info.currentDescriptorSets, ::testing::ElementsAre(computeSet));
    EXPECT_THAT(info.dynamicOffsets, ::testing::ElementsAre(dynamicOffset));

    delete_VkCommandBuffer(boxedCmdBuf);
}

TEST(VkDecoderGlobalStateCmdBindDescriptorSetsTest,
     DefaultModeTracksAllDescriptorSetsForGraphicsAndCompute) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setGuestVulkanOnly(false);

    static int sBindCalls = 0;
    sBindCalls = 0;
    VulkanDispatch deviceVk = {};
    deviceVk.vkCmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                                          uint32_t, uint32_t, const VkDescriptorSet*, uint32_t,
                                          const uint32_t*) { ++sBindCalls; };

    VkCommandBuffer unboxedCmdBuf = reinterpret_cast<VkCommandBuffer>(0xc011'0000ULL);
    Boxed<VkCommandBuffer> boxedCmdBuf = new_boxed_VkCommandBuffer(unboxedCmdBuf, &deviceVk);
    peer.registerCommandBuffer(unboxedCmdBuf, boxedCmdBuf);

    VkPipelineLayout graphicsLayout = reinterpret_cast<VkPipelineLayout>(0xc012'0000ULL);
    VkPipelineLayout computeLayout = reinterpret_cast<VkPipelineLayout>(0xc013'0000ULL);
    VkDescriptorSet graphicsSet = reinterpret_cast<VkDescriptorSet>(0xc014'0000ULL);
    VkDescriptorSet computeSet = reinterpret_cast<VkDescriptorSet>(0xc015'0000ULL);
    uint32_t dynamicOffset = 128;

    peer.cmdBindDescriptorSets(boxedCmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsLayout,
                               /*firstSet=*/1, /*descriptorSetCount=*/1, &graphicsSet,
                               /*dynamicOffsetCount=*/1, &dynamicOffset);
    EXPECT_EQ(1, sBindCalls);
    CommandBufferInfo info = peer.commandBufferInfo(unboxedCmdBuf);
    EXPECT_THAT(info.allDescriptorSets, ::testing::UnorderedElementsAre(graphicsSet));
    EXPECT_EQ(VK_NULL_HANDLE, info.descriptorLayout);
    EXPECT_TRUE(info.currentDescriptorSets.empty());
    EXPECT_TRUE(info.dynamicOffsets.empty());

    peer.cmdBindDescriptorSets(boxedCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, computeLayout,
                               /*firstSet=*/3, /*descriptorSetCount=*/1, &computeSet,
                               /*dynamicOffsetCount=*/1, &dynamicOffset);
    EXPECT_EQ(2, sBindCalls);
    info = peer.commandBufferInfo(unboxedCmdBuf);
    EXPECT_THAT(info.allDescriptorSets, ::testing::UnorderedElementsAre(graphicsSet, computeSet));
    EXPECT_EQ(computeLayout, info.descriptorLayout);
    EXPECT_EQ(3u, info.firstSet);
    EXPECT_THAT(info.currentDescriptorSets, ::testing::ElementsAre(computeSet));
    EXPECT_THAT(info.dynamicOffsets, ::testing::ElementsAre(dynamicOffset));

    delete_VkCommandBuffer(boxedCmdBuf);
}

class VkDecoderGlobalStateSnapshotImageFlagsTest : public ::testing::Test {
   protected:
    static constexpr VkImageUsageFlags kTransferUsage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        sLastCreatedUsage = 0;
        sNextImageId = 0xe100'0000ULL;
        sFormatProps = {
            .maxExtent = {4096, 4096, 256},
            .maxMipLevels = 12,
            .maxArrayLayers = 256,
            .sampleCounts = VK_SAMPLE_COUNT_1_BIT,
            .maxResourceSize = 1ULL << 30,
        };

        mInstanceVk.vkDestroyInstance = [](VkInstance, const VkAllocationCallbacks*) {};
        mDeviceVk.vkDestroyDevice = [](VkDevice, const VkAllocationCallbacks*) {};
        mDeviceVk.vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
        mDeviceVk.vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
                                     const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
            sLastCreatedUsage = pCreateInfo->usage;
            *pImage = reinterpret_cast<VkImage>(sNextImageId++);
            return VK_SUCCESS;
        };
        mDeviceVk.vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};
        mDeviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                                    const VkAllocationCallbacks*) {};
        mDeviceVk.vkDestroyPipelineLayout = [](VkDevice, VkPipelineLayout,
                                               const VkAllocationCallbacks*) {};
        mInstanceVk.vkGetPhysicalDeviceImageFormatProperties =
            [](VkPhysicalDevice, VkFormat, VkImageType, VkImageTiling, VkImageUsageFlags,
               VkImageCreateFlags, VkImageFormatProperties* pProps) -> VkResult {
            *pProps = sFormatProps;
            return VK_SUCCESS;
        };
        mPeer.setSnapshotsEnabled(true);
    }

    void TearDown() override {
        InstanceObjects instanceObjects = mPeer.extractInstanceObjectsForCleanupTest(mUnboxedInst);
        mPeer.destroyInstanceObjects(instanceObjects);
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    VkDevice registerRig() {
        return mPeer.registerSnapshotImageTestRig(&mGlobalVk, &mInstanceVk, &mDeviceVk,
                                                  mUnboxedInst, mUnboxedPhysDev, mUnboxedDev,
                                                  VK_API_VERSION_1_1);
    }

    static VkImageCreateInfo makeBaseImageCreateInfo(VkImageUsageFlags usage) {
        return VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {64, 64, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
    }

    VkDecoderGlobalStateInternalTestPeer mPeer;
    VulkanDispatch mGlobalVk = {};
    VulkanDispatch mInstanceVk = {};
    VulkanDispatch mDeviceVk = {};
    gfxstream::base::BumpPool mPool;
    uint64_t mBaselineHandles = 0;

    VkInstance mUnboxedInst = reinterpret_cast<VkInstance>(0xe001'0000ULL);
    VkPhysicalDevice mUnboxedPhysDev = reinterpret_cast<VkPhysicalDevice>(0xe002'0000ULL);
    VkDevice mUnboxedDev = reinterpret_cast<VkDevice>(0xe003'0000ULL);

    static inline VkImageUsageFlags sLastCreatedUsage = 0;
    static inline VkImageFormatProperties sFormatProps = {};
    static inline uint64_t sNextImageId = 0xe100'0000ULL;
};

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       ShadowImageBindReplacesOptimalWithLinearWhenSnapshotsEnabled) {
    VkDevice boxedDevice = registerRig();
    mInstanceVk.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat,
                                                         VkFormatProperties* pFormatProperties) {
        *pFormatProperties = {};
        pFormatProperties->linearTilingFeatures =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    };
    static VkImageUsageFlags sLastLinearCreatedUsage = 0;
    static VkImageUsageFlags sDisallowedLinearUsage = 0;
    sLastLinearCreatedUsage = 0;
    sDisallowedLinearUsage = kTransferUsage;
    mDeviceVk.vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
        sLastCreatedUsage = pCreateInfo->usage;
        if (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR) {
            sLastLinearCreatedUsage = pCreateInfo->usage;
            // Simulate a host ICD whose linearTilingFeatures support COLOR_ATTACHMENT/SAMPLED
            // without the disallowed transfer usage: linear replacement must not inherit
            // snapshot-injected transfer usage validated only for VK_IMAGE_TILING_OPTIMAL.
            if ((pCreateInfo->usage & sDisallowedLinearUsage) != 0) {
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
        }
        *pImage = reinterpret_cast<VkImage>(sNextImageId++);
        return VK_SUCCESS;
    };
    mDeviceVk.vkGetImageMemoryRequirements = [](VkDevice, VkImage,
                                                VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = 4096;
        pMemoryRequirements->alignment = 256;
        pMemoryRequirements->memoryTypeBits = 0x1;
    };
    static VkImage sBoundImage = VK_NULL_HANDLE;
    sBoundImage = VK_NULL_HANDLE;
    mDeviceVk.vkBindImageMemory = [](VkDevice, VkImage image, VkDeviceMemory,
                                     VkDeviceSize) -> VkResult {
        sBoundImage = image;
        return VK_SUCCESS;
    };

    const VkImageUsageFlags guestUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageCreateInfo ci = makeBaseImageCreateInfo(guestUsage);
    VkImage rawBoxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mPeer.createImage(&mPool, boxedDevice, &ci, &rawBoxedImage));
    EXPECT_EQ(guestUsage | kTransferUsage, sLastCreatedUsage);
    Boxed<VkImage> boxedImage(rawBoxedImage);
    VkImage originalUnboxedImage = unbox_VkImage(boxedImage);
    ASSERT_NE(VK_NULL_HANDLE, originalUnboxedImage);
    EXPECT_EQ(VK_IMAGE_TILING_OPTIMAL, mPeer.imageTiling(originalUnboxedImage));

    VkDeviceMemory unboxedMem = reinterpret_cast<VkDeviceMemory>(0xe200'0000ULL);
    VkImage currentUnboxedImage = originalUnboxedImage;
    ASSERT_TRUE(mPeer.performShadowImageBindForTest(&mDeviceVk, mUnboxedDev, unboxedMem,
                                                    /*memoryIndex=*/0, /*memorySize=*/4096,
                                                    &currentUnboxedImage));
    EXPECT_NE(originalUnboxedImage, currentUnboxedImage);
    EXPECT_EQ(currentUnboxedImage, sBoundImage);
    EXPECT_EQ(currentUnboxedImage, unbox_VkImage(boxedImage));
    EXPECT_EQ(boxedImage, unboxed_to_boxed_non_dispatchable_VkImage(currentUnboxedImage));
    EXPECT_EQ(VK_IMAGE_TILING_LINEAR, mPeer.imageTiling(currentUnboxedImage));
    EXPECT_EQ(guestUsage, sLastLinearCreatedUsage);
    EXPECT_EQ(guestUsage, mPeer.imageUsage(currentUnboxedImage));
    EXPECT_FALSE(mPeer.isShadowedImage(currentUnboxedImage));

    // Guest-requested TRANSFER_SRC_BIT must be preserved while snapshot-injected TRANSFER_DST_BIT
    // is omitted on the linear replacement image.
    sDisallowedLinearUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags guestUsageWithTransferSrc =
        guestUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageCreateInfo ciWithTransferSrc = makeBaseImageCreateInfo(guestUsageWithTransferSrc);
    VkImage rawBoxedImage2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mPeer.createImage(&mPool, boxedDevice, &ciWithTransferSrc, &rawBoxedImage2));
    EXPECT_EQ(guestUsage | kTransferUsage, sLastCreatedUsage);
    Boxed<VkImage> boxedImage2(rawBoxedImage2);
    VkImage originalUnboxedImage2 = unbox_VkImage(boxedImage2);
    VkImage currentUnboxedImage2 = originalUnboxedImage2;
    ASSERT_TRUE(mPeer.performShadowImageBindForTest(&mDeviceVk, mUnboxedDev, unboxedMem,
                                                    /*memoryIndex=*/0, /*memorySize=*/4096,
                                                    &currentUnboxedImage2));
    EXPECT_NE(originalUnboxedImage2, currentUnboxedImage2);
    EXPECT_EQ(guestUsageWithTransferSrc, sLastLinearCreatedUsage);
    EXPECT_EQ(guestUsageWithTransferSrc, mPeer.imageUsage(currentUnboxedImage2));
    EXPECT_FALSE(mPeer.isShadowedImage(currentUnboxedImage2));
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       ShadowImageBindSkipsLinearReplacementWhenCompressInfoOrAnbInfoPresent) {
    VkDevice boxedDevice = registerRig();
    mInstanceVk.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat,
                                                         VkFormatProperties* pFormatProperties) {
        *pFormatProperties = {};
        pFormatProperties->linearTilingFeatures =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    };
    mDeviceVk.vkGetImageMemoryRequirements = [](VkDevice, VkImage,
                                                VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = 4096;
        pMemoryRequirements->alignment = 256;
        pMemoryRequirements->memoryTypeBits = 0x1;
    };
    static uint64_t sNextAllocMemId = 0xe300'0000ULL;
    mDeviceVk.vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextAllocMemId++);
        return VK_SUCCESS;
    };
    mDeviceVk.vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    mDeviceVk.vkBindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult {
        return VK_SUCCESS;
    };
    static std::unordered_map<VkImage, int> sDestroyCounts;
    sDestroyCounts.clear();
    mDeviceVk.vkDestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) {
        ++sDestroyCounts[image];
    };

    const VkImageCreateInfo ci =
        makeBaseImageCreateInfo(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const VkDeviceMemory unboxedMem = reinterpret_cast<VkDeviceMemory>(0xe200'0000ULL);

    // 1. Image owning CompressedImageInfo must be excluded from needsShadowImageBindLocked and
    // must never have its mOutputImage destroyed/replaced by performShadowImageBindLocked.
    VkImage rawCompressedBoxed = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mPeer.createImage(&mPool, boxedDevice, &ci, &rawCompressedBoxed));
    const VkImage compressedOutputImage = unbox_VkImage(Boxed<VkImage>(rawCompressedBoxed));
    mPeer.attachCompressInfoForTest(mUnboxedDev, compressedOutputImage);

    EXPECT_FALSE(mPeer.needsShadowImageBindForTest(&mDeviceVk, mUnboxedDev, compressedOutputImage,
                                                   /*boundColorBuffer=*/1));
    VkImage currentCompressedImage = compressedOutputImage;
    ASSERT_TRUE(mPeer.performShadowImageBindForTest(&mDeviceVk, mUnboxedDev, unboxedMem,
                                                    /*memoryIndex=*/0, /*memorySize=*/4096,
                                                    &currentCompressedImage));
    EXPECT_EQ(compressedOutputImage, currentCompressedImage);
    EXPECT_EQ(0, sDestroyCounts[compressedOutputImage]);

    // 2. Image owning AndroidNativeBufferInfo must also be excluded from needsShadowImageBindLocked
    // and linear replacement.
    VkImage rawAnbBoxed = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mPeer.createImage(&mPool, boxedDevice, &ci, &rawAnbBoxed));
    const VkImage anbImage = unbox_VkImage(Boxed<VkImage>(rawAnbBoxed));
    mPeer.attachAnbInfoForTest(anbImage);

    EXPECT_FALSE(mPeer.needsShadowImageBindForTest(&mDeviceVk, mUnboxedDev, anbImage,
                                                   /*boundColorBuffer=*/1));
    VkImage currentAnbImage = anbImage;
    ASSERT_TRUE(mPeer.performShadowImageBindForTest(&mDeviceVk, mUnboxedDev, unboxedMem,
                                                    /*memoryIndex=*/0, /*memorySize=*/4096,
                                                    &currentAnbImage));
    EXPECT_EQ(anbImage, currentAnbImage);
    EXPECT_EQ(0, sDestroyCounts[anbImage]);
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     PostRenderBarrierFromUndefinedIsTreatedAsReleaseInsteadOfAcquire) {
    struct RecordedEvent {
        enum class Kind { ImageBarrier, CopyImage } kind;
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage copySrc = VK_NULL_HANDLE;
        VkImage copyDst = VK_NULL_HANDLE;
    };
    static std::vector<RecordedEvent> sEvents;

    VkDecoderGlobalStateInternalTestPeer peer;
    VulkanDispatch vk = {};
    vk.vkCmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                 VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                 const VkBufferMemoryBarrier*, uint32_t imageMemoryBarrierCount,
                                 const VkImageMemoryBarrier* pImageMemoryBarriers) {
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            sEvents.push_back({
                .kind = RecordedEvent::Kind::ImageBarrier,
                .image = pImageMemoryBarriers[i].image,
                .oldLayout = pImageMemoryBarriers[i].oldLayout,
                .newLayout = pImageMemoryBarriers[i].newLayout,
            });
        }
    };
    vk.vkCmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo* pDependencyInfo) {
        for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
            sEvents.push_back({
                .kind = RecordedEvent::Kind::ImageBarrier,
                .image = pDependencyInfo->pImageMemoryBarriers[i].image,
                .oldLayout = pDependencyInfo->pImageMemoryBarriers[i].oldLayout,
                .newLayout = pDependencyInfo->pImageMemoryBarriers[i].newLayout,
            });
        }
    };
    vk.vkCmdCopyImage = [](VkCommandBuffer, VkImage srcImage, VkImageLayout, VkImage dstImage,
                           VkImageLayout, uint32_t, const VkImageCopy*) {
        sEvents.push_back({
            .kind = RecordedEvent::Kind::CopyImage,
            .copySrc = srcImage,
            .copyDst = dstImage,
        });
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xf001'0000ULL);
    VkCommandBuffer unboxedCmdBuf = reinterpret_cast<VkCommandBuffer>(0xf002'0000ULL);
    VkImage optimalImage = reinterpret_cast<VkImage>(0xf003'0000ULL);
    VkImage linearImage = reinterpret_cast<VkImage>(0xf004'0000ULL);
    VkDeviceMemory linearMem = reinterpret_cast<VkDeviceMemory>(0xf005'0000ULL);
    VkDeviceMemory optimalMem = reinterpret_cast<VkDeviceMemory>(0xf006'0000ULL);

    Boxed<VkCommandBuffer> boxedCmdBuf = new_boxed_VkCommandBuffer(unboxedCmdBuf, &vk);
    struct CmdBufCleanup {
        Boxed<VkCommandBuffer> handle;
        ~CmdBufCleanup() { delete_VkCommandBuffer(handle); }
    } cleanup{boxedCmdBuf};

    auto runBarrier = [&](bool useSync2) {
        if (useSync2) {
            VkImageMemoryBarrier2 barrier2 = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .pNext = nullptr,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = optimalImage,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            peer.cmdPipelineBarrier2ForTest(boxedCmdBuf, &barrier2);
        } else {
            VkImageMemoryBarrier barrier = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = optimalImage,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            peer.cmdPipelineBarrierForTest(boxedCmdBuf, &barrier);
        }
    };

    for (const bool useSync2 : {false, true}) {
        SCOPED_TRACE(useSync2 ? "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier");

        // When optimalImage has NOT been rendered to in this command buffer, transitioning from
        // UNDEFINED to SHADER_READ_ONLY_OPTIMAL acquires from linearImage -> optimalImage and
        // keeps oldLayout = VK_IMAGE_LAYOUT_UNDEFINED on the initial host barrier.
        sEvents.clear();
        peer.setupShadowImageBarrierScenarioForTest(unboxedDevice, unboxedCmdBuf, optimalImage,
                                                    linearImage, linearMem, optimalMem,
                                                    /*markRenderedInCmdBuffer=*/false);
        runBarrier(useSync2);
        ASSERT_GE(sEvents.size(), 4u);
        EXPECT_EQ(RecordedEvent::Kind::ImageBarrier, sEvents[0].kind);
        EXPECT_EQ(optimalImage, sEvents[0].image);
        EXPECT_EQ(VK_IMAGE_LAYOUT_UNDEFINED, sEvents[0].oldLayout);
        EXPECT_EQ(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sEvents[0].newLayout);

        auto copyIt = std::find_if(sEvents.begin(), sEvents.end(), [](const RecordedEvent& e) {
            return e.kind == RecordedEvent::Kind::CopyImage;
        });
        ASSERT_NE(sEvents.end(), copyIt);
        EXPECT_EQ(linearImage, copyIt->copySrc);
        EXPECT_EQ(optimalImage, copyIt->copyDst);

        // When optimalImage HAS been rendered to in this command buffer, transitioning to
        // SHADER_READ_ONLY_OPTIMAL with guest oldLayout = UNDEFINED must:
        // 1. Rewrite the initial host barrier's oldLayout to the pre-barrier host layout (not
        //    VK_IMAGE_LAYOUT_UNDEFINED, which would let the host driver discard optimalImage
        //    before the release copy).
        // 2. Release optimalImage -> linearImage rather than acquiring linearImage ->
        //    optimalImage.
        for (const VkImageLayout preBarrierLayout :
             {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL}) {
            SCOPED_TRACE(preBarrierLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                             ? "pre_layout_color_attachment"
                             : "pre_layout_general");
            sEvents.clear();
            peer.setupShadowImageBarrierScenarioForTest(
                unboxedDevice, unboxedCmdBuf, optimalImage, linearImage, linearMem, optimalMem,
                /*markRenderedInCmdBuffer=*/true, preBarrierLayout);
            runBarrier(useSync2);
            ASSERT_GE(sEvents.size(), 4u);
            EXPECT_EQ(RecordedEvent::Kind::ImageBarrier, sEvents[0].kind);
            EXPECT_EQ(optimalImage, sEvents[0].image);
            EXPECT_EQ(preBarrierLayout, sEvents[0].oldLayout);
            EXPECT_EQ(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sEvents[0].newLayout);

            copyIt = std::find_if(sEvents.begin(), sEvents.end(), [](const RecordedEvent& e) {
                return e.kind == RecordedEvent::Kind::CopyImage;
            });
            ASSERT_NE(sEvents.end(), copyIt);
            EXPECT_GT(copyIt, sEvents.begin());
            EXPECT_EQ(optimalImage, copyIt->copySrc);
            EXPECT_EQ(linearImage, copyIt->copyDst);
            EXPECT_FALSE(peer.isImageMarkedRenderedInCmdBuffer(unboxedCmdBuf, optimalImage));
        }
    }
}

TEST(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemoryReturnsSentinelInsteadOfHostVa) {
    VkDecoderGlobalStateInternalTestPeer peer;
    constexpr VkDeviceSize kMemorySize = 256;
    alignas(16) uint8_t backing[kMemorySize] = {};
    const VkDeviceMemory mappedMemory = reinterpret_cast<VkDeviceMemory>(0xb001'0000ULL);
    const VkDeviceMemory unmappedMemory = reinterpret_cast<VkDeviceMemory>(0xb002'0000ULL);
    const VkDeviceMemory unknownMemory = reinterpret_cast<VkDeviceMemory>(0xb003'0000ULL);
    const Boxed<VkDevice> dummyDevice(VK_NULL_HANDLE);
    void* const expectedSentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(1));

    peer.registerMappedMemoryForTest(mappedMemory, backing, kMemorySize);
    peer.registerMappedMemoryForTest(unmappedMemory, nullptr, kMemorySize);

    // Offset 0 returns a non-null sentinel instead of the backing host pointer.
    void* outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryForTest(dummyDevice, mappedMemory, /*offset=*/0,
                                                kMemorySize, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing), outData);

    // Non-zero offsets within [0, kMemorySize] also return the sentinel.
    outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryForTest(dummyDevice, mappedMemory, /*offset=*/64,
                                                /*size=*/64, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing + 64), outData);

    outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryForTest(dummyDevice, mappedMemory, kMemorySize,
                                                /*size=*/0, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);

    // Internal host pointer lookup must remain intact for host-side consumers.
    EXPECT_EQ(backing, peer.impl.getMappedHostPointer(mappedMemory));

    // Invalid inputs fail without overwriting *ppData.
    void* const untouched = reinterpret_cast<void*>(static_cast<uintptr_t>(0xdead));
    outData = untouched;
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              peer.mapMemoryForTest(dummyDevice, mappedMemory, kMemorySize + 1, /*size=*/1,
                                    /*flags=*/0, &outData));
    EXPECT_EQ(untouched, outData);

    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              peer.mapMemoryForTest(dummyDevice, mappedMemory, /*offset=*/0, kMemorySize,
                                    /*flags=*/0, nullptr));
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              peer.mapMemoryForTest(dummyDevice, unmappedMemory, /*offset=*/0, kMemorySize,
                                    /*flags=*/0, &outData));
    EXPECT_EQ(untouched, outData);
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              peer.mapMemoryForTest(dummyDevice, unknownMemory, /*offset=*/0, kMemorySize,
                                    /*flags=*/0, &outData));
    EXPECT_EQ(untouched, outData);
}

TEST(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemory2ReturnsSentinelInsteadOfHostVa) {
    VkDecoderGlobalStateInternalTestPeer peer;
    constexpr VkDeviceSize kMemorySize = 256;
    alignas(16) uint8_t backing[kMemorySize] = {};
    const VkDeviceMemory mappedMemory = reinterpret_cast<VkDeviceMemory>(0xb004'0000ULL);
    const Boxed<VkDevice> dummyDevice(VK_NULL_HANDLE);
    void* const expectedSentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(1));

    peer.registerMappedMemoryForTest(mappedMemory, backing, kMemorySize);

    VkMemoryMapInfo mapInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO,
        .pNext = nullptr,
        .flags = 0,
        .memory = mappedMemory,
        .offset = 32,
        .size = 64,
    };
    void* outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemory2ForTest(dummyDevice, &mapInfo, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing + 32), outData);

    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED, peer.mapMemory2ForTest(dummyDevice, nullptr, &outData));
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED, peer.mapMemory2ForTest(dummyDevice, &mapInfo, nullptr));

    mapInfo.offset = kMemorySize + 1;
    void* const untouched = reinterpret_cast<void*>(static_cast<uintptr_t>(0xbeef));
    outData = untouched;
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED, peer.mapMemory2ForTest(dummyDevice, &mapInfo, &outData));
    EXPECT_EQ(untouched, outData);
}

TEST(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemoryIntoAddressSpaceStripsUpperHostVaBits) {
    VkDecoderGlobalStateInternalTestPeer peer;
    peer.setGlDirectMemEnabledForTest(true);
    peer.setUseOldMemoryCleanupPathForTest(true);

    VulkanDispatch devVk = {};
    const VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xb010'0000ULL);
    const Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &devVk);

    const VkDeviceMemory alignedMem = reinterpret_cast<VkDeviceMemory>(0xb011'0000ULL);
    const VkDeviceMemory unalignedMemA = reinterpret_cast<VkDeviceMemory>(0xb012'0000ULL);
    const VkDeviceMemory unalignedMemB = reinterpret_cast<VkDeviceMemory>(0xb013'0000ULL);
    constexpr uintptr_t kBaseA = sizeof(uintptr_t) >= 8
                                     ? static_cast<uintptr_t>(0x7f12'3456'0000ULL)
                                     : static_cast<uintptr_t>(0x1234'0000ULL);
    constexpr uintptr_t kBaseB = sizeof(uintptr_t) >= 8
                                     ? static_cast<uintptr_t>(0x5555'abcd'0000ULL)
                                     : static_cast<uintptr_t>(0x5678'0000ULL);
    void* const alignedHostPtr = reinterpret_cast<void*>(kBaseA);
    void* const unalignedHostPtrA = reinterpret_cast<void*>(kBaseA + 0x240);
    void* const unalignedHostPtrB = reinterpret_cast<void*>(kBaseB + 0x240);
    peer.registerMappedMemoryForTest(alignedMem, alignedHostPtr, 4096);
    peer.registerMappedMemoryForTest(unalignedMemA, unalignedHostPtrA, 4096);
    peer.registerMappedMemoryForTest(unalignedMemB, unalignedHostPtrB, 4096);

    // Null pAddress fails safely without crashing.
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              peer.mapMemoryIntoAddressSpaceForTest(boxedDevice, alignedMem, nullptr));

    // Page-aligned memory returns sub-page offset 0 with all upper host VA bits stripped.
    uint64_t address = 0x2000'0000ULL;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryIntoAddressSpaceForTest(boxedDevice, alignedMem, &address));
    EXPECT_EQ(0ULL, address);

    // Unaligned memories with different upper host VAs and the same sub-page offset return only
    // that offset relative to pageAlignedHva (no upper host VA bits leaked).
    uint64_t unalignedAddressA = 0x3000'0000ULL;
    uint64_t unalignedAddressB = 0x3100'0000ULL;
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryIntoAddressSpaceForTest(boxedDevice, unalignedMemA,
                                                                &unalignedAddressA));
    EXPECT_EQ(VK_SUCCESS, peer.mapMemoryIntoAddressSpaceForTest(boxedDevice, unalignedMemB,
                                                                &unalignedAddressB));
    EXPECT_EQ(0x240ULL, unalignedAddressA);
    EXPECT_EQ(static_cast<uint64_t>(
                  reinterpret_cast<uintptr_t>(unalignedHostPtrA) -
                  reinterpret_cast<uintptr_t>(peer.memoryPageAlignedHva(unalignedMemA))),
              unalignedAddressA);
    EXPECT_EQ(unalignedAddressA, unalignedAddressB);

    // Unknown memory returns error and leaves *pAddress untouched.
    const VkDeviceMemory unknownMem = reinterpret_cast<VkDeviceMemory>(0xb014'0000ULL);
    uint64_t unknownAddress = 0x4000'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              peer.mapMemoryIntoAddressSpaceForTest(boxedDevice, unknownMem, &unknownAddress));
    EXPECT_EQ(0x4000'0000ULL, unknownAddress);

    delete_VkDevice(boxedDevice);
}

// The tests below are ported from vk_decoder_global_state_unittest.cpp of goog/main (b/476354031),
// where they use main's VkDecoderGlobalStateTestPeer. They are existing tests that inject fake
// devices, fences and memories into VkDecoderGlobalState::Impl, so they live here rather than in
// the upstream test file. Differences from main: the peer type, FenceInfo::setState(), and
// waitForExportedSemaphoreSync() where main has waitForFence(device, syncId).

TEST(VkDecoderSeqnoBackoffTest, WaitsWithSleepBackoffAndResumesWhenSeqnoAdvances) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    peer.setVulkanQueueSubmitWithCommands(true);

    auto resources = ProcessResources::create();
    ASSERT_NE(nullptr, resources);
    std::atomic<uint32_t>* seqnoPtr = resources->getSequenceNumberPtr();
    ASSERT_NE(nullptr, seqnoPtr);
    EXPECT_EQ(0u, seqnoPtr->load());

    // Build a 20-byte OP_vkTraceAsyncGOOGLE packet with seqno = 2 (waiting for seqno 1).
    std::vector<uint8_t> packet(20, 0);
    const uint32_t opcode = OP_vkTraceAsyncGOOGLE;
    const uint32_t packetLen = 20;
    const uint32_t seqno = 2;
    const uint64_t traceId = 77;
    std::memcpy(packet.data(), &opcode, sizeof(opcode));
    std::memcpy(packet.data() + 4, &packetLen, sizeof(packetLen));
    std::memcpy(packet.data() + 8, &seqno, sizeof(seqno));
    std::memcpy(packet.data() + 12, &traceId, sizeof(traceId));

    std::atomic<bool> shouldExit{false};
    std::atomic<uint64_t> threadCpuTimeUs{0};
    std::promise<void> enteredDecode;
    auto enteredFuture = enteredDecode.get_future();

    auto decodeFuture = std::async(std::launch::async, [&]() -> size_t {
        VkDecoder decoder;
        TrivialStream trivialStream;
        GfxApiLogger logger;
        VkDecoderContext context = {
            .processName = "seqno-backoff-test",
            .gfxApiLogger = &logger,
            .shouldExit = &shouldExit,
        };
        enteredDecode.set_value();
        const size_t consumed =
            decoder.decode(packet.data(), packet.size(), &trivialStream, resources.get(), context);
#if defined(__linux__)
        struct timespec ts = {};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
            threadCpuTimeUs.store(static_cast<uint64_t>(ts.tv_sec) * 1'000'000ULL +
                                  static_cast<uint64_t>(ts.tv_nsec) / 1000ULL);
        }
#endif
        return consumed;
    });
    struct ExitGuard {
        std::atomic<bool>& flag;
        ~ExitGuard() { flag.store(true, std::memory_order_relaxed); }
    } exitGuard{shouldExit};

    ASSERT_EQ(std::future_status::ready, enteredFuture.wait_for(std::chrono::milliseconds(200)));
    // Hold seqno at 0 for 30ms so the decoder enters its backoff loop.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(0u, seqnoPtr->load());

    // Advance seqno to 1; decoder should wake up promptly, process seqno 2, and advance seqno to 2.
    seqnoPtr->store(1, std::memory_order_seq_cst);
    ASSERT_EQ(std::future_status::ready, decodeFuture.wait_for(std::chrono::milliseconds(500)));
    EXPECT_EQ(packet.size(), decodeFuture.get());
    EXPECT_EQ(2u, seqnoPtr->load());
#if defined(__linux__)
    // With a 100 us sleep backoff after 1000 spins, 30ms of waiting should consume well under
    // 10ms of thread CPU time (whereas an unbounded sched_yield loop burns ~30ms of CPU time).
    EXPECT_LT(threadCpuTimeUs.load(), 10'000ULL);
#endif
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest, DefersRecycleUntilExportWaitCompletes) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    static std::atomic<uint64_t> nextReplacement{0x4210'0000ULL};
    nextReplacement.store(0x4210'0000ULL);
    vk.vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                          VkFence* pFence) -> VkResult {
        *pFence = reinterpret_cast<VkFence>(nextReplacement.fetch_add(1));
        return VK_SUCCESS;
    };
    vk.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    vk.vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult { return VK_SUCCESS; };
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0001ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);

    constexpr int kExtraDeferredFences = 32;
    VkFence origFence = reinterpret_cast<VkFence>(0x4201'0000ULL);
    VkFence normalFence = reinterpret_cast<VkFence>(0x4201'0100ULL);
    constexpr uint64_t kSyncId = 0x4202'0000ULL;
    std::vector<VkFence> resetList;
    std::vector<Boxed<VkFence>> boxedFences;
    resetList.push_back(origFence);
    boxedFences.push_back(new_boxed_non_dispatchable_VkFence(origFence));
    for (int i = 0; i < kExtraDeferredFences; ++i) {
        VkFence extra = reinterpret_cast<VkFence>(0x4201'0001ULL + i);
        resetList.push_back(extra);
        boxedFences.push_back(new_boxed_non_dispatchable_VkFence(extra));
    }
    resetList.push_back(normalFence);
    boxedFences.push_back(new_boxed_non_dispatchable_VkFence(normalFence));

    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk);
    for (size_t i = 0; i < resetList.size(); ++i) {
        const uint32_t pendingWaits = (resetList[i] == normalFence) ? 0u : 1u;
        peer.registerExternalFence(unboxedDevice, &vk, resetList[i], boxedFences[i], pendingWaits);
    }
    peer.registerExportSemaphoreSync(unboxedDevice, &vk, kSyncId, origFence);

    // Reset all external fences in one call so inserting replacements forces mFenceInfo to rehash.
    EXPECT_EQ(VK_SUCCESS, peer.resetFences(boxedDevice, static_cast<uint32_t>(resetList.size()),
                                           resetList.data()));

    {
        auto origSnap = peer.getExportFenceSnapshot(origFence);
        ASSERT_TRUE(origSnap.exists);
        EXPECT_EQ(Boxed<VkFence>{}, origSnap.boxed);
        EXPECT_EQ(1u, origSnap.pendingExportWaits);
        EXPECT_TRUE(origSnap.recycleWhenExportWaitsDone);

        auto pooled = peer.popAllExternalFences(unboxedDevice);
        ASSERT_EQ(1u, pooled.size());
        EXPECT_EQ(normalFence, pooled[0]);
    }

    // Once the exported semaphore sync wait completes, origFence is recycled into the pool.
    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(boxedDevice, kSyncId, 1'000'000ULL));

    {
        auto origSnap = peer.getExportFenceSnapshot(origFence);
        ASSERT_TRUE(origSnap.exists);
        EXPECT_EQ(0u, origSnap.pendingExportWaits);
        EXPECT_FALSE(origSnap.recycleWhenExportWaitsDone);

        auto pooled = peer.popAllExternalFences(unboxedDevice);
        ASSERT_EQ(1u, pooled.size());
        EXPECT_EQ(origFence, pooled[0]);
    }

    peer.clearDeviceAndFenceInfo(unboxedDevice);
    for (auto boxed : boxedFences) {
        delete_VkFence(boxed);
    }
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     CleanupContextExportedSemaphoreSyncsRecyclesDeferredUnderlyingFence) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0002ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);

    constexpr uint32_t kContextId = 7u;
    constexpr uint64_t kSyncId = 1ULL;
    VkFence origFence = reinterpret_cast<VkFence>(0x4203'0000ULL);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk, kContextId);
    peer.registerExternalFence(unboxedDevice, &vk, origFence, Boxed<VkFence>{},
                               /*pendingExportWaits=*/1u, /*recycleWhenExportWaitsDone=*/true);
    peer.registerExportSemaphoreSync(unboxedDevice, &vk, kSyncId, origFence, kContextId);
    EXPECT_TRUE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));

    peer.cleanupContextExportedSemaphoreSyncs(kContextId);

    {
        EXPECT_FALSE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));
        auto origSnap = peer.getExportFenceSnapshot(origFence);
        ASSERT_TRUE(origSnap.exists);
        EXPECT_EQ(0u, origSnap.pendingExportWaits);
        EXPECT_FALSE(origSnap.recycleWhenExportWaitsDone);

        auto pooled = peer.popAllExternalFences(unboxedDevice);
        ASSERT_EQ(1u, pooled.size());
        EXPECT_EQ(origFence, pooled[0]);
    }

    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest, PullsAlreadyPooledFenceBackOutOnSemaphoreExport) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    static std::atomic<uint64_t> nextSemaphore{0x4220'0000ULL};
    nextSemaphore.store(0x4220'0000ULL);
    vk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*,
                              VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(nextSemaphore.fetch_add(1));
        return VK_SUCCESS;
    };
    vk.vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
    vk.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    vk.vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult { return VK_SUCCESS; };
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0003ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);
    VkFence origFence = reinterpret_cast<VkFence>(0x4205'0000ULL);
    Boxed<VkFence> boxedOrigFence = new_boxed_non_dispatchable_VkFence(origFence);
    VkSemaphore origSemaphore = reinterpret_cast<VkSemaphore>(0x4206'0000ULL);
    Boxed<VkSemaphore> boxedSemaphore = new_boxed_non_dispatchable_VkSemaphore(origSemaphore);
    constexpr uint64_t kSyncId = 0x4207'0000ULL;

    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();

    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk);
    peer.registerExternalFence(unboxedDevice, &vk, origFence, boxedOrigFence);
    peer.registerSemaphoreWithLatestFence(unboxedDevice, &vk, origSemaphore, boxedSemaphore,
                                          origFence, pendingWaitable);

    // Guest destroys origFence before vkGetSemaphoreGOOGLE, pushing it into externalFencePool.
    peer.destroyFence(unboxedDevice, &vk, origFence);

    // Exporting the semaphore while its submission is still pending must pull origFence back out
    // of externalFencePool so pop() cannot reset and reuse it before the wait for the exported
    // sync completes.
    EXPECT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevice, origSemaphore, kSyncId));
    EXPECT_EQ(VK_NULL_HANDLE, peer.popExternalFence(unboxedDevice));
    {
        auto origSnap = peer.getExportFenceSnapshot(origFence);
        ASSERT_TRUE(origSnap.exists);
        EXPECT_EQ(1u, origSnap.pendingExportWaits);
        EXPECT_TRUE(origSnap.recycleWhenExportWaitsDone);
    }

    // Once that wait finishes, origFence is returned to externalFencePool.
    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(boxedDevice, kSyncId, 1'000'000ULL));
    {
        auto origSnap = peer.getExportFenceSnapshot(origFence);
        ASSERT_TRUE(origSnap.exists);
        EXPECT_EQ(0u, origSnap.pendingExportWaits);
        EXPECT_FALSE(origSnap.recycleWhenExportWaitsDone);

        auto pooled = peer.popAllExternalFences(unboxedDevice);
        ASSERT_EQ(1u, pooled.size());
        EXPECT_EQ(origFence, pooled[0]);
    }

    pendingOp.set_value();
    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkSemaphore(boxedSemaphore);
    delete_VkFence(boxedOrigFence);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     SameSyncIdAcrossContextsAndIntegerFenceHandleDoNotCollide) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    static std::atomic<uint64_t> nextSemaphore{0x4230'0000ULL};
    nextSemaphore.store(0x4230'0000ULL);
    vk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*,
                              VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(nextSemaphore.fetch_add(1));
        return VK_SUCCESS;
    };
    vk.vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
    vk.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    vk.vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult { return VK_SUCCESS; };
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        return VK_SUCCESS;
    };

    VkDevice devA = reinterpret_cast<VkDevice>(0x4200'0010ULL);
    VkDevice devB = reinterpret_cast<VkDevice>(0x4200'0020ULL);
    VkDevice devZeroCtx = reinterpret_cast<VkDevice>(0x4200'0021ULL);
    Boxed<VkDevice> boxedDevA = new_boxed_VkDevice(devA, &vk);
    Boxed<VkDevice> boxedDevB = new_boxed_VkDevice(devB, &vk);
    Boxed<VkDevice> boxedDevZeroCtx = new_boxed_VkDevice(devZeroCtx, &vk);
    peer.registerDeviceWithExternalFencePool(devA, boxedDevA, &vk, /*contextId=*/0u);
    peer.registerDeviceWithExternalFencePool(devB, boxedDevB, &vk, /*contextId=*/20u);
    peer.registerDeviceWithExternalFencePool(devZeroCtx, boxedDevZeroCtx, &vk, /*contextId=*/0u);

    // Integer VkFence handle 1 in mFenceInfo on devA + identical syncId = 1 across both different
    // Virtio-GPU contexts AND multiple devices sharing contextId = 0.
    constexpr uint64_t kSyncId = 1ULL;
    VkFence fenceA = reinterpret_cast<VkFence>(kSyncId);
    VkFence fenceB = reinterpret_cast<VkFence>(0x4231'0000ULL);
    VkFence fenceZeroCtx = reinterpret_cast<VkFence>(0x4231'0001ULL);
    Boxed<VkFence> boxedFenceA = new_boxed_non_dispatchable_VkFence(fenceA);
    Boxed<VkFence> boxedFenceB = new_boxed_non_dispatchable_VkFence(fenceB);
    Boxed<VkFence> boxedFenceZeroCtx = new_boxed_non_dispatchable_VkFence(fenceZeroCtx);
    VkSemaphore semA = reinterpret_cast<VkSemaphore>(0x4232'0001ULL);
    VkSemaphore semB = reinterpret_cast<VkSemaphore>(0x4232'0002ULL);
    VkSemaphore semZeroCtx = reinterpret_cast<VkSemaphore>(0x4232'0003ULL);
    Boxed<VkSemaphore> boxedSemA = new_boxed_non_dispatchable_VkSemaphore(semA);
    Boxed<VkSemaphore> boxedSemB = new_boxed_non_dispatchable_VkSemaphore(semB);
    Boxed<VkSemaphore> boxedSemZeroCtx = new_boxed_non_dispatchable_VkSemaphore(semZeroCtx);

    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();

    peer.registerExternalFence(devA, &vk, fenceA, boxedFenceA);
    peer.registerExternalFence(devB, &vk, fenceB, boxedFenceB);
    peer.registerExternalFence(devZeroCtx, &vk, fenceZeroCtx, boxedFenceZeroCtx);
    peer.registerSemaphoreWithLatestFence(devA, &vk, semA, boxedSemA, fenceA, pendingWaitable);
    peer.registerSemaphoreWithLatestFence(devB, &vk, semB, boxedSemB, fenceB, pendingWaitable);
    peer.registerSemaphoreWithLatestFence(devZeroCtx, &vk, semZeroCtx, boxedSemZeroCtx,
                                          fenceZeroCtx, pendingWaitable);

    EXPECT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevA, semA, kSyncId));
    EXPECT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevB, semB, kSyncId));
    EXPECT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevZeroCtx, semZeroCtx, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devA, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devB, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devZeroCtx, kSyncId));

    // Context 0 cleanup must be a no-op so shared-zero-context transports cannot wipe other
    // devices' exports.
    peer.cleanupContextExportedSemaphoreSyncs(0u);
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devA, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devZeroCtx, kSyncId));

    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(boxedDevA, kSyncId, 1'000'000ULL));
    EXPECT_FALSE(peer.hasExportSemaphoreSync(devA, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devB, kSyncId));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(devZeroCtx, kSyncId));

    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(boxedDevB, kSyncId, 1'000'000ULL));
    EXPECT_EQ(VK_SUCCESS,
              peer.waitForExportedSemaphoreSync(boxedDevZeroCtx, kSyncId, 1'000'000ULL));
    EXPECT_FALSE(peer.hasExportSemaphoreSync(devB, kSyncId));
    EXPECT_FALSE(peer.hasExportSemaphoreSync(devZeroCtx, kSyncId));

    pendingOp.set_value();
    peer.clearDeviceAndFenceInfo(devA);
    peer.clearDeviceAndFenceInfo(devB);
    peer.clearDeviceAndFenceInfo(devZeroCtx);
    delete_VkSemaphore(boxedSemA);
    delete_VkSemaphore(boxedSemB);
    delete_VkSemaphore(boxedSemZeroCtx);
    delete_VkFence(boxedFenceA);
    delete_VkFence(boxedFenceB);
    delete_VkFence(boxedFenceZeroCtx);
    delete_VkDevice(boxedDevA);
    delete_VkDevice(boxedDevB);
    delete_VkDevice(boxedDevZeroCtx);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     DestroyDeviceDestroysUnpooledPooledAndDeferredExternalFencesOnce) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch globalVk = {};
    VulkanDispatch deviceVk = {};
    static std::vector<VkFence>* sDestroyedFences = nullptr;
    std::vector<VkFence> destroyedFences;
    sDestroyedFences = &destroyedFences;

    globalVk.vkDestroyDevice = [](VkDevice, const VkAllocationCallbacks*) {};
    deviceVk.vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkDestroyPipelineLayout = [](VkDevice, VkPipelineLayout,
                                          const VkAllocationCallbacks*) {};
    deviceVk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*,
                                    const VkAllocationCallbacks*,
                                    VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(0x4240'0099ULL);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
    deviceVk.vkDestroyFence = [](VkDevice, VkFence fence, const VkAllocationCallbacks*) {
        if (sDestroyedFences) {
            sDestroyedFences->push_back(fence);
        }
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0030ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &deviceVk,
                                             /*contextId=*/30u, &globalVk);

    VkFence unpooledFence = reinterpret_cast<VkFence>(0x4240'0001ULL);
    VkFence pooledFence = reinterpret_cast<VkFence>(0x4240'0002ULL);
    VkFence deferredFence = reinterpret_cast<VkFence>(0x4240'0003ULL);
    VkFence unconsumedOpFence = reinterpret_cast<VkFence>(0x4240'0004ULL);
    Boxed<VkFence> boxedUnpooled = new_boxed_non_dispatchable_VkFence(unpooledFence);
    Boxed<VkFence> boxedPooled = new_boxed_non_dispatchable_VkFence(pooledFence);

    peer.registerExternalFence(unboxedDevice, &deviceVk, unpooledFence, boxedUnpooled);
    peer.registerExternalFence(unboxedDevice, &deviceVk, pooledFence, boxedPooled);
    peer.destroyFence(unboxedDevice, &deviceVk, pooledFence);
    delete_VkFence(boxedPooled);
    peer.registerExternalFence(unboxedDevice, &deviceVk, deferredFence, Boxed<VkFence>{},
                               /*pendingExportWaits=*/1u, /*recycleWhenExportWaitsDone=*/true);

    // Also leave an unconsumed vkGetSemaphoreGOOGLE export holding a fenceLifetime deleter.
    std::shared_ptr<void> unconsumedLifetime(reinterpret_cast<void*>(unconsumedOpFence),
                                             [unboxedDevice, &deviceVk, unconsumedOpFence](void*) {
                                                 deviceVk.vkDestroyFence(
                                                     unboxedDevice, unconsumedOpFence, nullptr);
                                             });
    VkSemaphore sem = reinterpret_cast<VkSemaphore>(0x4240'0010ULL);
    Boxed<VkSemaphore> boxedSem = new_boxed_non_dispatchable_VkSemaphore(sem);
    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();
    peer.registerSemaphoreWithLatestFence(unboxedDevice, &deviceVk, sem, boxedSem,
                                          unconsumedOpFence, pendingWaitable, unconsumedLifetime);
    ASSERT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevice, sem, /*syncId=*/55ULL));
    unconsumedLifetime.reset();
    pendingOp.set_value();

    peer.destroyDevice(boxedDevice);
    sDestroyedFences = nullptr;

    EXPECT_FALSE(peer.hasExportSemaphoreSync(unboxedDevice, 55ULL));
    EXPECT_EQ(4u, destroyedFences.size());
    EXPECT_EQ(1, std::count(destroyedFences.begin(), destroyedFences.end(), unpooledFence));
    EXPECT_EQ(1, std::count(destroyedFences.begin(), destroyedFences.end(), pooledFence));
    EXPECT_EQ(1, std::count(destroyedFences.begin(), destroyedFences.end(), deferredFence));
    EXPECT_EQ(1, std::count(destroyedFences.begin(), destroyedFences.end(), unconsumedOpFence));
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     DestroyDeviceWaitsForConcurrentSyncThreadWaitAndFenceLifetime) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch globalVk = {};
    VulkanDispatch deviceVk = {};

    static std::atomic<bool> sDeviceDestroyed{false};
    static std::atomic<bool> sUsedAfterDeviceDestroy{false};
    static std::promise<void>* sEnteredWait = nullptr;
    static std::shared_future<void>* sUnblockWait = nullptr;
    sDeviceDestroyed.store(false);
    sUsedAfterDeviceDestroy.store(false);

    std::promise<void> enteredWait;
    std::promise<void> unblockWaitPromise;
    std::shared_future<void> unblockWait = unblockWaitPromise.get_future().share();
    sEnteredWait = &enteredWait;
    sUnblockWait = &unblockWait;
    struct WaitCallbackResetGuard {
        ~WaitCallbackResetGuard() {
            sEnteredWait = nullptr;
            sUnblockWait = nullptr;
        }
    } waitCallbackResetGuard;

    globalVk.vkDestroyDevice = [](VkDevice, const VkAllocationCallbacks*) {
        sDeviceDestroyed.store(true, std::memory_order_seq_cst);
    };
    deviceVk.vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                               const VkAllocationCallbacks*) {};
    deviceVk.vkDestroyPipelineLayout = [](VkDevice, VkPipelineLayout,
                                          const VkAllocationCallbacks*) {};
    deviceVk.vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
    deviceVk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*,
                                    const VkAllocationCallbacks*,
                                    VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(0x4250'0099ULL);
        return VK_SUCCESS;
    };
    deviceVk.vkDestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {
        if (sDeviceDestroyed.load(std::memory_order_seq_cst)) {
            sUsedAfterDeviceDestroy.store(true, std::memory_order_seq_cst);
        }
    };
    deviceVk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                  uint64_t) -> VkResult {
        if (sEnteredWait) {
            sEnteredWait->set_value();
            sEnteredWait = nullptr;
        }
        if (sUnblockWait) {
            sUnblockWait->wait();
        }
        if (sDeviceDestroyed.load(std::memory_order_seq_cst)) {
            sUsedAfterDeviceDestroy.store(true, std::memory_order_seq_cst);
        }
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0040ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &deviceVk,
                                             /*contextId=*/40u, &globalVk);

    VkFence createdOpFence = reinterpret_cast<VkFence>(0x4250'0001ULL);
    std::shared_ptr<void> fenceLifetime(
        reinterpret_cast<void*>(createdOpFence), [unboxedDevice, &deviceVk, createdOpFence](void*) {
            deviceVk.vkDestroyFence(unboxedDevice, createdOpFence, nullptr);
        });
    VkSemaphore sem = reinterpret_cast<VkSemaphore>(0x4250'0002ULL);
    Boxed<VkSemaphore> boxedSem = new_boxed_non_dispatchable_VkSemaphore(sem);
    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();
    peer.registerSemaphoreWithLatestFence(unboxedDevice, &deviceVk, sem, boxedSem, createdOpFence,
                                          pendingWaitable, fenceLifetime);

    constexpr uint64_t kSyncId = 77ULL;
    ASSERT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevice, sem, kSyncId));
    // Drop the test's copy so SyncThread holds the sole remaining fenceLifetime reference.
    fenceLifetime.reset();
    pendingOp.set_value();

    auto waitFuture = std::async(std::launch::async, [&]() {
        return peer.waitForExportedSemaphoreSync(boxedDevice, kSyncId, 1'000'000'000ULL);
    });
    bool unblockedWait = false;
    struct UnblockWaitGuard {
        std::promise<void>& promise;
        bool& fulfilled;
        ~UnblockWaitGuard() {
            if (!fulfilled) {
                promise.set_value();
                fulfilled = true;
            }
        }
    } unblockWaitGuard{unblockWaitPromise, unblockedWait};

    ASSERT_EQ(std::future_status::ready,
              enteredWait.get_future().wait_for(std::chrono::milliseconds(500)));

    auto destroyFuture = std::async(std::launch::async, [&]() { peer.destroyDevice(boxedDevice); });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    unblockWaitPromise.set_value();
    unblockedWait = true;

    ASSERT_EQ(std::future_status::ready, waitFuture.wait_for(std::chrono::milliseconds(500)));
    ASSERT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::milliseconds(500)));
    EXPECT_TRUE(sDeviceDestroyed.load());
    EXPECT_FALSE(sUsedAfterDeviceDestroy.load());
}

// Not ported from goog/main: VkDecoderGlobalStateExportFenceRecycleTest.
// DestroyDeviceWakesAndDrainsWaitingBoxedFence. It waits for a VkFence through main's
// VkDecoderGlobalState::waitForFence(), which this branch does not have: a VkFence is waited on
// with acquireSyncFdFence() and waitForSyncFdFence(), and a wait cancelled by the destruction of
// the device returns VK_SUCCESS here, not VK_TIMEOUT. That is covered by
// VkDecoderGlobalStateSyncFdFenceTest.DeviceDestroyCancelsInFlightUnsubmittedFenceWait in
// vk_decoder_global_state_unittest.cpp.

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     IgnoresRecycledExternalFenceReusedBeforeSemaphoreExport) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    const VkFence kExpectedOrigFence = reinterpret_cast<VkFence>(0x4208'0000ULL);
    vk.vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                          VkFence* pFence) -> VkResult {
        *pFence = reinterpret_cast<VkFence>(0x4208'0000ULL);
        return VK_SUCCESS;
    };
    vk.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    vk.vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult { return VK_SUCCESS; };
    vk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*,
                              VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(0x4208'0099ULL);
        return VK_SUCCESS;
    };
    vk.vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0060ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk, /*contextId=*/60u);

    Boxed<VkFence> boxedF1;
    ASSERT_EQ(VK_SUCCESS, peer.createFence(boxedDevice, /*exportSyncFd=*/true, &boxedF1));
    VkFence origFence = try_unbox_VkFence(boxedF1);
    ASSERT_EQ(kExpectedOrigFence, origFence);

    VkSemaphore sem = reinterpret_cast<VkSemaphore>(0x4208'0001ULL);
    Boxed<VkSemaphore> boxedSem = new_boxed_non_dispatchable_VkSemaphore(sem);
    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();
    peer.registerSemaphoreWithLatestFence(unboxedDevice, &vk, sem, boxedSem, origFence,
                                          pendingWaitable);

    // Destroy F1 (moves origFence to externalFencePool), then create external fence F2 which pops
    // the same origFence handle (never submitted, so without a reset) before
    // vkGetSemaphoreGOOGLE runs.
    peer.destroyFence(unboxedDevice, &vk, origFence);
    Boxed<VkFence> boxedF2;
    ASSERT_EQ(VK_SUCCESS, peer.createFence(boxedDevice, /*exportSyncFd=*/true, &boxedF2));
    ASSERT_EQ(origFence, try_unbox_VkFence(boxedF2));

    constexpr uint64_t kSyncId = 600ULL;
    EXPECT_EQ(VK_SUCCESS, peer.getSemaphoreGOOGLE(boxedDevice, sem, kSyncId));
    auto snap = peer.getExportFenceSnapshot(origFence);
    ASSERT_TRUE(snap.exists);
    EXPECT_EQ(0u, snap.pendingExportWaits);
    EXPECT_FALSE(snap.recycleWhenExportWaitsDone);
    EXPECT_FALSE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));

    pendingOp.set_value();
    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkSemaphore(boxedSem);
    delete_VkFence(boxedF1);
    delete_VkFence(boxedF2);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest, RejectsCrossDeviceSemaphoreExport) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    static std::vector<VkSemaphore>* sDestroyedSemaphores = nullptr;
    std::vector<VkSemaphore> destroyedSemaphores;
    sDestroyedSemaphores = &destroyedSemaphores;
    const VkSemaphore kReplacementSem = reinterpret_cast<VkSemaphore>(0x4209'0099ULL);

    vk.vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*,
                              VkSemaphore* pSemaphore) -> VkResult {
        *pSemaphore = reinterpret_cast<VkSemaphore>(0x4209'0099ULL);
        return VK_SUCCESS;
    };
    vk.vkDestroySemaphore = [](VkDevice, VkSemaphore sem, const VkAllocationCallbacks*) {
        if (sDestroyedSemaphores) {
            sDestroyedSemaphores->push_back(sem);
        }
    };

    VkDevice devA = reinterpret_cast<VkDevice>(0x4200'0071ULL);
    VkDevice devB = reinterpret_cast<VkDevice>(0x4200'0072ULL);
    Boxed<VkDevice> boxedDevA = new_boxed_VkDevice(devA, &vk);
    Boxed<VkDevice> boxedDevB = new_boxed_VkDevice(devB, &vk);
    peer.registerDeviceWithExternalFencePool(devA, boxedDevA, &vk, /*contextId=*/71u);
    peer.registerDeviceWithExternalFencePool(devB, boxedDevB, &vk, /*contextId=*/72u);

    VkFence fenceA = reinterpret_cast<VkFence>(0x4209'0001ULL);
    Boxed<VkFence> boxedFenceA = new_boxed_non_dispatchable_VkFence(fenceA);
    VkSemaphore semA = reinterpret_cast<VkSemaphore>(0x4209'0002ULL);
    Boxed<VkSemaphore> boxedSemA = new_boxed_non_dispatchable_VkSemaphore(semA);
    std::promise<void> pendingOp;
    DeviceOpWaitable pendingWaitable = pendingOp.get_future().share();
    peer.registerExternalFence(devA, &vk, fenceA, boxedFenceA);
    peer.registerSemaphoreWithLatestFence(devA, &vk, semA, boxedSemA, fenceA, pendingWaitable);

    constexpr uint64_t kSyncId = 700ULL;
    EXPECT_EQ(VK_ERROR_INVALID_EXTERNAL_HANDLE, peer.getSemaphoreGOOGLE(boxedDevB, semA, kSyncId));
    sDestroyedSemaphores = nullptr;

    EXPECT_EQ(0, std::count(destroyedSemaphores.begin(), destroyedSemaphores.end(), semA));
    EXPECT_EQ(1,
              std::count(destroyedSemaphores.begin(), destroyedSemaphores.end(), kReplacementSem));
    EXPECT_FALSE(peer.hasExportSemaphoreSync(devB, kSyncId));
    EXPECT_EQ(0u, peer.getExportFenceSnapshot(fenceA).pendingExportWaits);

    pendingOp.set_value();
    peer.clearDeviceAndFenceInfo(devA);
    peer.clearDeviceAndFenceInfo(devB);
    delete_VkSemaphore(boxedSemA);
    delete_VkFence(boxedFenceA);
    delete_VkDevice(boxedDevA);
    delete_VkDevice(boxedDevB);
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest, ClearLockedClearsExportedSemaphoreSyncs) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    VkDevice dev = reinterpret_cast<VkDevice>(0x4200'0080ULL);
    Boxed<VkDevice> boxedDev = new_boxed_VkDevice(dev, &vk);
    peer.registerDeviceWithExternalFencePool(dev, boxedDev, &vk, /*contextId=*/80u);

    VkFence origFence = reinterpret_cast<VkFence>(0x420a'0001ULL);
    constexpr uint64_t kSyncId = 88ULL;
    peer.registerExportSemaphoreSync(dev, &vk, kSyncId, origFence, /*contextId=*/80u);
    ASSERT_TRUE(peer.hasExportSemaphoreSync(dev, kSyncId));

    peer.clearAll();
    EXPECT_FALSE(peer.hasExportSemaphoreSync(dev, kSyncId));
}

TEST(VkDecoderGlobalStateExportFenceRecycleTest,
     WaitForExportedSemaphoreSyncRejectsUnboxedRawDeviceHandle) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch vk = {};
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4200'0090ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk, /*contextId=*/90u);

    VkFence origFence = reinterpret_cast<VkFence>(0x420b'0001ULL);
    constexpr uint64_t kSyncId = 99ULL;
    peer.registerExportSemaphoreSync(unboxedDevice, &vk, kSyncId, origFence, /*contextId=*/90u);
    ASSERT_TRUE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));

    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(
                              Boxed<VkDevice>::fromRaw(0x4200'0090ULL), kSyncId, 1'000'000ULL));
    EXPECT_TRUE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));

    EXPECT_EQ(VK_SUCCESS, peer.waitForExportedSemaphoreSync(boxedDevice, kSyncId, 1'000'000ULL));
    EXPECT_FALSE(peer.hasExportSemaphoreSync(unboxedDevice, kSyncId));

    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderAsyncResetsTest, DecodesReplyLessResetOpcodes) {
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    peer.setVulkanQueueSubmitWithCommands(true);

    static VkFence lastResetFence = VK_NULL_HANDLE;
    static VkCommandPool lastResetCmdPool = VK_NULL_HANDLE;
    static VkCommandPoolResetFlags lastResetCmdPoolFlags = 0;
    static VkDescriptorPool lastResetDescPool = VK_NULL_HANDLE;
    static VkDescriptorPoolResetFlags lastResetDescPoolFlags = 0;
    static VkEvent lastResetEvent = VK_NULL_HANDLE;
    lastResetFence = VK_NULL_HANDLE;
    lastResetCmdPool = VK_NULL_HANDLE;
    lastResetCmdPoolFlags = 0;
    lastResetDescPool = VK_NULL_HANDLE;
    lastResetDescPoolFlags = 0;
    lastResetEvent = VK_NULL_HANDLE;

    VulkanDispatch vk = {};
    vk.vkResetFences = [](VkDevice, uint32_t count, const VkFence* pFences) -> VkResult {
        if (count == 1) {
            lastResetFence = pFences[0];
        }
        return VK_SUCCESS;
    };
    vk.vkResetCommandPool = [](VkDevice, VkCommandPool pool,
                               VkCommandPoolResetFlags flags) -> VkResult {
        lastResetCmdPool = pool;
        lastResetCmdPoolFlags = flags;
        return VK_SUCCESS;
    };
    vk.vkResetDescriptorPool = [](VkDevice, VkDescriptorPool pool,
                                  VkDescriptorPoolResetFlags flags) -> VkResult {
        lastResetDescPool = pool;
        lastResetDescPoolFlags = flags;
        return VK_SUCCESS;
    };
    vk.vkResetEvent = [](VkDevice, VkEvent event) -> VkResult {
        lastResetEvent = event;
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x5200'0001ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &vk);
    peer.registerDeviceWithExternalFencePool(unboxedDevice, boxedDevice, &vk);
    VkFence unboxedFence = reinterpret_cast<VkFence>(0x5200'0010ULL);
    Boxed<VkFence> boxedFence = new_boxed_non_dispatchable_VkFence(unboxedFence);
    peer.registerFence(unboxedDevice, &vk, unboxedFence, boxedFence);
    VkCommandPool unboxedCmdPool = reinterpret_cast<VkCommandPool>(0x5200'0020ULL);
    Boxed<VkCommandPool> boxedCmdPool = new_boxed_non_dispatchable_VkCommandPool(unboxedCmdPool);
    VkDescriptorPool unboxedDescPool = reinterpret_cast<VkDescriptorPool>(0x5200'0030ULL);
    Boxed<VkDescriptorPool> boxedDescPool =
        new_boxed_non_dispatchable_VkDescriptorPool(unboxedDescPool);
    VkEvent unboxedEvent = reinterpret_cast<VkEvent>(0x5200'0040ULL);
    Boxed<VkEvent> boxedEvent = new_boxed_non_dispatchable_VkEvent(unboxedEvent);

    auto resources = ProcessResources::create();
    ASSERT_NE(nullptr, resources);
    std::atomic<uint32_t>* seqnoPtr = resources->getSequenceNumberPtr();
    ASSERT_NE(nullptr, seqnoPtr);

    auto appendBytes = [](std::vector<uint8_t>& buf, const void* src, size_t n) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        buf.insert(buf.end(), bytes, bytes + n);
    };
    auto appendVal = [&](std::vector<uint8_t>& buf, auto val) {
        appendBytes(buf, &val, sizeof(val));
    };

    std::vector<uint8_t> streamBuf;
    const uint64_t devRaw = boxedDevice.toRaw();

    // 1. OP_vkResetFencesAsyncGOOGLE (seqno 1)
    {
        const uint32_t opcode = OP_vkResetFencesAsyncGOOGLE;
        const uint32_t packetLen = 4 + 4 + 4 + 8 + 4 + 8;
        const uint32_t seqno = 1;
        const uint32_t fenceCount = 1;
        const uint64_t fenceRaw = boxedFence.toRaw();
        appendVal(streamBuf, opcode);
        appendVal(streamBuf, packetLen);
        appendVal(streamBuf, seqno);
        appendVal(streamBuf, devRaw);
        appendVal(streamBuf, fenceCount);
        appendVal(streamBuf, fenceRaw);
    }

    // 2. OP_vkResetCommandPoolAsyncGOOGLE (seqno 2)
    {
        const uint32_t opcode = OP_vkResetCommandPoolAsyncGOOGLE;
        const uint32_t packetLen = 4 + 4 + 4 + 8 + 8 + 4;
        const uint32_t seqno = 2;
        const uint64_t poolRaw = boxedCmdPool.toRaw();
        const VkCommandPoolResetFlags flags = VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT;
        appendVal(streamBuf, opcode);
        appendVal(streamBuf, packetLen);
        appendVal(streamBuf, seqno);
        appendVal(streamBuf, devRaw);
        appendVal(streamBuf, poolRaw);
        appendVal(streamBuf, flags);
    }

    // 3. OP_vkResetDescriptorPoolAsyncGOOGLE (seqno 3)
    {
        const uint32_t opcode = OP_vkResetDescriptorPoolAsyncGOOGLE;
        const uint32_t packetLen = 4 + 4 + 4 + 8 + 8 + 4;
        const uint32_t seqno = 3;
        const uint64_t poolRaw = boxedDescPool.toRaw();
        const VkDescriptorPoolResetFlags flags = 0;
        appendVal(streamBuf, opcode);
        appendVal(streamBuf, packetLen);
        appendVal(streamBuf, seqno);
        appendVal(streamBuf, devRaw);
        appendVal(streamBuf, poolRaw);
        appendVal(streamBuf, flags);
    }

    // 4. OP_vkResetEventAsyncGOOGLE (seqno 4)
    {
        const uint32_t opcode = OP_vkResetEventAsyncGOOGLE;
        const uint32_t packetLen = 4 + 4 + 4 + 8 + 8;
        const uint32_t seqno = 4;
        const uint64_t eventRaw = boxedEvent.toRaw();
        appendVal(streamBuf, opcode);
        appendVal(streamBuf, packetLen);
        appendVal(streamBuf, seqno);
        appendVal(streamBuf, devRaw);
        appendVal(streamBuf, eventRaw);
    }

    VkDecoder decoder;
    TrivialStream trivialStream;
    GfxApiLogger logger;
    std::atomic<bool> shouldExit{false};
    VkDecoderContext context = {
        .processName = "async-resets-test",
        .gfxApiLogger = &logger,
        .shouldExit = &shouldExit,
    };
    const size_t consumed = decoder.decode(streamBuf.data(), streamBuf.size(), &trivialStream,
                                           resources.get(), context);
    EXPECT_EQ(streamBuf.size(), consumed);
    EXPECT_EQ(4u, seqnoPtr->load());
    EXPECT_EQ(unboxedFence, lastResetFence);
    EXPECT_EQ(unboxedCmdPool, lastResetCmdPool);
    EXPECT_EQ(VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT, lastResetCmdPoolFlags);
    EXPECT_EQ(unboxedDescPool, lastResetDescPool);
    EXPECT_EQ(0u, lastResetDescPoolFlags);
    EXPECT_EQ(unboxedEvent, lastResetEvent);

    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkEvent(boxedEvent);
    delete_VkDescriptorPool(boxedDescPool);
    delete_VkCommandPool(boxedCmdPool);
    delete_VkFence(boxedFence);
    delete_VkDevice(boxedDevice);
}

TEST(VkDecoderGlobalStateCoherentEmulationTest,
     FlushesOnSubmitAndInvalidatesOnWaitsForTrackedDriverMappedMemory) {
    const size_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    peer.setDisableCoherentMemoryAndEmulate(true);

    static std::vector<VkDeviceMemory> sFlushedMemories;
    static std::vector<VkDeviceMemory> sInvalidatedMemories;
    static std::vector<std::string> sSyncOrder;
    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();

    VulkanDispatch deviceVk = {};
    deviceVk.vkFlushMappedMemoryRanges = [](VkDevice, uint32_t rangeCount,
                                            const VkMappedMemoryRange* pRanges) -> VkResult {
        for (uint32_t i = 0; i < rangeCount; ++i) {
            sFlushedMemories.push_back(pRanges[i].memory);
        }
        sSyncOrder.push_back("flush");
        return VK_SUCCESS;
    };
    deviceVk.vkInvalidateMappedMemoryRanges = [](VkDevice, uint32_t rangeCount,
                                                 const VkMappedMemoryRange* pRanges) -> VkResult {
        for (uint32_t i = 0; i < rangeCount; ++i) {
            sInvalidatedMemories.push_back(pRanges[i].memory);
        }
        sSyncOrder.push_back("invalidate");
        return VK_SUCCESS;
    };
    deviceVk.vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        return VK_SUCCESS;
    };
    deviceVk.vkQueueWaitIdle = [](VkQueue) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                  uint64_t) -> VkResult { return VK_SUCCESS; };
    deviceVk.vkDestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xf001'0000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkQueue unboxedQueue = reinterpret_cast<VkQueue>(0xf002'0000ULL);
    Boxed<VkQueue> boxedQueue = new_boxed_VkQueue(unboxedQueue, &deviceVk);
    VkFence unboxedFence = reinterpret_cast<VkFence>(0xf003'0000ULL);
    Boxed<VkFence> boxedFence = new_boxed_non_dispatchable_VkFence(unboxedFence);

    peer.registerDeviceAndQueueForSubmitTest(&deviceVk, unboxedDevice, boxedDevice, unboxedQueue,
                                             boxedQueue);
    peer.registerNotWaitableFence(unboxedDevice, &deviceVk, unboxedFence, boxedFence);

    alignas(64) uint8_t driverMappedBuf[128] = {};
    alignas(64) uint8_t preMappedSharedBuf[128] = {};
    alignas(64) uint8_t untrackedBuf[128] = {};
    VkDeviceMemory driverMappedMem = reinterpret_cast<VkDeviceMemory>(0xf010'0001ULL);
    VkDeviceMemory preMappedSharedMem = reinterpret_cast<VkDeviceMemory>(0xf010'0002ULL);
    VkDeviceMemory unmappedMem = reinterpret_cast<VkDeviceMemory>(0xf010'0003ULL);
    VkDeviceMemory untrackedMem = reinterpret_cast<VkDeviceMemory>(0xf010'0004ULL);

    peer.registerMemoryForCoherentEmulationTest(unboxedDevice, driverMappedMem, driverMappedBuf,
                                                sizeof(driverMappedBuf), /*needUnmap=*/true,
                                                /*hasSharedMemory=*/true, /*tracked=*/true);
    peer.registerMemoryForCoherentEmulationTest(unboxedDevice, preMappedSharedMem,
                                                preMappedSharedBuf, sizeof(preMappedSharedBuf),
                                                /*needUnmap=*/false, /*hasSharedMemory=*/true,
                                                /*tracked=*/true);
    peer.registerMemoryForCoherentEmulationTest(unboxedDevice, unmappedMem, nullptr, 128,
                                                /*needUnmap=*/false, /*hasSharedMemory=*/false,
                                                /*tracked=*/true);
    peer.registerMemoryForCoherentEmulationTest(unboxedDevice, untrackedMem, untrackedBuf,
                                                sizeof(untrackedBuf), /*needUnmap=*/true,
                                                /*hasSharedMemory=*/true, /*tracked=*/false);

    ASSERT_EQ(VK_SUCCESS, peer.queueSubmit(boxedQueue, 0, nullptr, unboxedFence));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_TRUE(sInvalidatedMemories.empty());
    EXPECT_EQ((std::vector<std::string>{"flush"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS, peer.queueWaitIdle(boxedQueue));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS, peer.getFenceStatus(boxedDevice, unboxedFence));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS, peer.waitForFences(boxedDevice, 1, &unboxedFence, VK_TRUE, 0));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    peer.clearDeviceAndFenceInfo(unboxedDevice);
    delete_VkFence(boxedFence);
    delete_VkQueue(boxedQueue);
    delete_VkDevice(boxedDevice);
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

#if defined(__linux__)
TEST(VkDecoderGlobalStateCoherentEmulationTest,
     GetBlobSkipsDuplicateHostMappingOnDescriptorExportAndAssignsHostmemIdOnMappingPath) {
    const size_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    VulkanDispatch deviceVk = {};
    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xf001'1000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkQueue unboxedQueue = reinterpret_cast<VkQueue>(0xf002'1000ULL);
    Boxed<VkQueue> boxedQueue = new_boxed_VkQueue(unboxedQueue, &deviceVk);
    peer.registerDeviceAndQueueForSubmitTest(&deviceVk, unboxedDevice, boxedDevice, unboxedQueue,
                                             boxedQueue);
    constexpr uint32_t kContextId = 7u;
    peer.setDeviceContextId(unboxedDevice, kContextId);

    // 1. Descriptor-export path (needUnmap == true, sharedMemory set): must register blob
    // descriptor without adding a duplicate ExternalObjectManager mapping.
    constexpr uint64_t kExportBlobId = 501u;
    alignas(4096) uint8_t buf[4096] = {};
    VkDeviceMemory exportMem = reinterpret_cast<VkDeviceMemory>(0xf010'1001ULL);
    peer.setAllocateHostVisibleAsUdmabuf(true);
    ASSERT_TRUE(peer.registerMemoryForGetBlobTest(unboxedDevice, exportMem, buf, sizeof(buf),
                                                  /*needUnmap=*/true, kExportBlobId,
                                                  MAP_CACHE_CACHED,
                                                  /*withOpenSharedMemory=*/true));
    ASSERT_EQ(VK_SUCCESS, peer.getBlobGOOGLE(boxedDevice, exportMem));
    EXPECT_TRUE(ExternalObjectManager::get()
                    ->removeBlobDescriptorInfo(kContextId, kExportBlobId)
                    .has_value());
    EXPECT_FALSE(
        ExternalObjectManager::get()->removeMapping(kContextId, kExportBlobId).has_value());
    EXPECT_EQ(std::make_pair(uint64_t{0}, false), peer.getMemoryHostmemIdAndMapped(exportMem));

    // 2. Host-mapping else path (needUnmap == true, no sharedMemory): must register mapping and
    // record hostmemId = blobId.
    constexpr uint64_t kMapBlobId = 502u;
    alignas(4096) uint8_t buf2[4096] = {};
    VkDeviceMemory mapMem = reinterpret_cast<VkDeviceMemory>(0xf010'1002ULL);
    peer.setAllocateHostVisibleAsUdmabuf(false);
    ASSERT_TRUE(peer.registerMemoryForGetBlobTest(unboxedDevice, mapMem, buf2, sizeof(buf2),
                                                  /*needUnmap=*/true, kMapBlobId, MAP_CACHE_CACHED,
                                                  /*withOpenSharedMemory=*/false));
    ASSERT_EQ(VK_SUCCESS, peer.getBlobGOOGLE(boxedDevice, mapMem));
    auto removedMap = ExternalObjectManager::get()->removeMapping(kContextId, kMapBlobId);
    ASSERT_TRUE(removedMap.has_value());
    EXPECT_EQ(buf2, removedMap->addr);
    EXPECT_EQ(std::make_pair(kMapBlobId, true), peer.getMemoryHostmemIdAndMapped(mapMem));

    peer.clearAll();
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST(VkDecoderGlobalStateCoherentEmulationTest,
     GetBlobLazilyMapsHostVisibleBlobAndSkipsBoundColorBuffer) {
    const size_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    VkDecoderGlobalStateInternalTestPeer::WithGlobalState peer;
    peer.setDisableCoherentMemoryAndEmulate(true);
    peer.setAllocateHostVisibleAsUdmabuf(true);

    alignas(64) static uint8_t sBlobBuf[4096] = {};
    static std::vector<VkDeviceMemory> sMappedMemories;
    sMappedMemories.clear();

    VulkanDispatch deviceVk = {};
    deviceVk.vkMapMemory = [](VkDevice, VkDeviceMemory mem, VkDeviceSize, VkDeviceSize,
                              VkMemoryMapFlags, void** ppData) -> VkResult {
        sMappedMemories.push_back(mem);
        *ppData = sBlobBuf;
        return VK_SUCCESS;
    };

    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0xf001'2000ULL);
    Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(unboxedDevice, &deviceVk);
    VkQueue unboxedQueue = reinterpret_cast<VkQueue>(0xf002'2000ULL);
    Boxed<VkQueue> boxedQueue = new_boxed_VkQueue(unboxedQueue, &deviceVk);
    peer.registerDeviceAndQueueForSubmitTest(&deviceVk, unboxedDevice, boxedDevice, unboxedQueue,
                                             boxedQueue);
    constexpr uint32_t kContextId = 9u;
    peer.setDeviceContextId(unboxedDevice, kContextId);

    VkDeviceMemory blobMem = reinterpret_cast<VkDeviceMemory>(0xf010'2001ULL);
    VkDeviceMemory cbMem = reinterpret_cast<VkDeviceMemory>(0xf010'2002ULL);
    ASSERT_TRUE(peer.registerMemoryForGetBlobTest(unboxedDevice, blobMem, nullptr, 4096,
                                                  /*needUnmap=*/false, 601u, MAP_CACHE_CACHED,
                                                  /*withOpenSharedMemory=*/true));
    ASSERT_TRUE(peer.registerMemoryForGetBlobTest(unboxedDevice, cbMem, nullptr, 4096,
                                                  /*needUnmap=*/false, 602u, MAP_CACHE_CACHED,
                                                  /*withOpenSharedMemory=*/true,
                                                  /*boundColorBuffer=*/HandleType{77}));

    // Regular host-visible blob lazily maps on vkGetBlobGOOGLE and enters per-device tracking.
    ASSERT_EQ(VK_SUCCESS, peer.getBlobGOOGLE(boxedDevice, blobMem));
    EXPECT_TRUE(
        ExternalObjectManager::get()->removeBlobDescriptorInfo(kContextId, 601u).has_value());
    EXPECT_EQ((std::vector<VkDeviceMemory>{blobMem}), sMappedMemories);
    EXPECT_TRUE(peer.isTrackedEmulatedCoherent(unboxedDevice, blobMem));

    // Bound ColorBuffer scanout allocation is not host-mapped or tracked for coherent sync.
    sMappedMemories.clear();
    ASSERT_EQ(VK_SUCCESS, peer.getBlobGOOGLE(boxedDevice, cbMem));
    EXPECT_TRUE(
        ExternalObjectManager::get()->removeBlobDescriptorInfo(kContextId, 602u).has_value());
    EXPECT_TRUE(sMappedMemories.empty());
    EXPECT_FALSE(peer.isTrackedEmulatedCoherent(unboxedDevice, cbMem));

    peer.clearAll();
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}
#endif

#if !defined(_WIN32)
TEST(VkCommonOperationsExternalMemoryTest, DupExternalMemoryHandlesAhbAndPosixFds) {
    // Non-owning AHB handle passes through unchanged without calling dup().
    constexpr ExternalHandleType kDummyAhbPtr = 0x12345678LL;
    auto ahbDup = dupExternalMemory(ExternalHandleInfo{
        .handle = kDummyAhbPtr,
        .streamHandleType = STREAM_HANDLE_TYPE_PLATFORM_AHB,
    });
    ASSERT_TRUE(ahbDup.has_value());
    EXPECT_EQ(ahbDup->handle, kDummyAhbPtr);
    EXPECT_EQ(ahbDup->streamHandleType, static_cast<uint32_t>(STREAM_HANDLE_TYPE_PLATFORM_AHB));

    // POSIX fd blob handle types duplicate the underlying fd.
    for (uint32_t handleType : {
             static_cast<uint32_t>(STREAM_HANDLE_TYPE_MEM_OPAQUE_FD),
             static_cast<uint32_t>(STREAM_HANDLE_TYPE_MEM_DMABUF),
             static_cast<uint32_t>(STREAM_HANDLE_TYPE_MEM_SHM),
         }) {
        int pipeFds[2] = {-1, -1};
        ASSERT_EQ(pipe(pipeFds), 0);
        close(pipeFds[1]);
        gfxstream::base::ManagedDescriptor readFd(pipeFds[0]);
        auto duped = dupExternalMemory(ExternalHandleInfo{
            .handle = pipeFds[0],
            .streamHandleType = handleType,
        });
        ASSERT_TRUE(duped.has_value());
        gfxstream::base::ManagedDescriptor dupedFd(duped->getFd());
        EXPECT_NE(duped->getFd(), pipeFds[0]);
        EXPECT_GE(duped->getFd(), 0);
        EXPECT_EQ(duped->streamHandleType, handleType);
    }

    // Negative fd and missing handleInfo are rejected.
    EXPECT_FALSE(dupExternalMemory(ExternalHandleInfo{
                                       .handle = -1,
                                       .streamHandleType = STREAM_HANDLE_TYPE_MEM_SHM,
                                   })
                     .has_value());
    EXPECT_FALSE(dupExternalMemory(std::nullopt).has_value());
}
#endif

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream

#endif  // CONFIG_AEMU
