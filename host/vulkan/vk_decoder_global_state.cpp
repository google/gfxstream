// Copyright 2018 The Android Open Source Project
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
#include "vk_decoder_global_state.h"

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <vulkan/vulkan_beta.h> // for MoltenVK portability extensions
#endif

#include <vulkan/vk_enum_string_helper.h>
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "common/goldfish_vk_deepcopy.h"
#include "common/goldfish_vk_dispatch.h"
#include "common/goldfish_vk_marshaling.h"
#include "common/goldfish_vk_reserved_marshaling.h"
#include "common/goldfish_vk_supported_extensions.h"
#include "emulated_textures/astc_texture.h"
#include "emulated_textures/compressed_image_info.h"
#include "emulated_textures/gpu_decompression_pipeline.h"
#include "gfxstream/Macros.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/containers/Lookup.h"
#include "gfxstream/host/RenderDoc.h"
#include "gfxstream/host/address_space_operations.h"
#include "gfxstream/host/astc_cpu_decompressor.h"
#include "gfxstream/host/graphics_driver_lock.h"
#include "gfxstream/host/tracing.h"
#include "gfxstream/host/vm_operations.h"
#include "gfxstream/strings.h"
#include "render-utils/stream.h"
#include "render_thread_info_vk.h"
#include "trivial_stream.h"
#include "vk_android_native_buffer_operations.h"
#include "vk_common_operations.h"
#include "vk_decoder_context.h"
#include "vk_decoder_internal_structs.h"
#include "vk_decoder_snapshot.h"
#include "vk_decoder_snapshot_utils.h"
#include "vk_emulated_physical_device_memory.h"
#include "vk_emulated_physical_device_queue.h"
#include "vk_format_utils.h"
#include "vk_memory_allocation_helper.h"
#include "vk_utils.h"
#include "vulkan_boxed_handles.h"
#include "vulkan_dispatch.h"
#include "vulkan_stream.h"

// Verbose logging only when ANDROID_EMU_VK_LOG_CALLS is set
#define LOG_CALLS_VERBOSE(fmt, ...)          \
    if (mLogging) {                          \
        GFXSTREAM_DEBUG(fmt, ##__VA_ARGS__); \
    }

// Enable this to debug issues with signalling and waiting of timeline semaphores
#define DEBUG_TIMELINE_SEMAPHORES 0

namespace gfxstream {
namespace host {
namespace vk {

using gfxstream::base::AutoLock;
using gfxstream::base::DescriptorType;
using gfxstream::base::Lock;
using gfxstream::base::Optional;
using gfxstream::base::SharedMemory;
using gfxstream::base::StaticLock;
using gfxstream::base::UdmabufCreator;
using gfxstream::host::GfxApiLogger;

#define VALIDATE_REQUIRED_HANDLE(parameter)                                                    \
    do {                                                                                       \
        VkResult validateResult = validateRequiredHandle(__FUNCTION__, #parameter, parameter); \
        if (validateResult != VK_SUCCESS) {                                                    \
            return validateResult;                                                             \
        }                                                                                      \
    } while (0)

template <typename T>
VkResult validateRequiredHandle(const char* api_name, const char* parameter_name, T value) {
    if (value == VK_NULL_HANDLE) {
        if (VkDecoderGlobalState::get()->isSnapshotCurrentlyLoading()) {
            GFXSTREAM_ERROR("Invalid required handle for %s param %s during snapshot load",
                            api_name, parameter_name);
            VkDecoderGlobalState::get()->setSnapshotLoadError();
            return VK_ERROR_VALIDATION_FAILED;
        }
        GFXSTREAM_FATAL("Invalid required handle for %s param %s", api_name, parameter_name);
        return VK_ERROR_VALIDATION_FAILED;
    }
    return VK_SUCCESS;
}

#define VALIDATE_NEW_HANDLE_INFO_ENTRY(objectMap, newEntry) \
    validateNewHandleInfoEntry(objectMap, newEntry, #objectMap)

template <typename T, typename K>
void validateNewHandleInfoEntry(const std::unordered_map<T, K>& vkObjectMap, const T& newEntry,
                                const char* typeName) {
    if (vkObjectMap.find(newEntry) != vkObjectMap.end()) {
        GFXSTREAM_ERROR("Found duplicate in %s (%p)!", typeName, newEntry);
    }
}

static bool isValidImageLayoutForSnapshot(uint32_t layout) {
    // TODO(b/535587757): some of these don't make sense in snapshot (e.g. undefined).
    // For the layouts that don't make sense, we should skip or transition before saving.
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED: return true;
        case VK_IMAGE_LAYOUT_GENERAL: return true;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_PREINITIALIZED: return true;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL: return true;
        case VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ: return true;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_DECODE_SRC_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR: return true;
        case VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR: return true;
        case VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT: return true;
        case VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_ENCODE_DST_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR: return true;
        case VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR: return true;
        case VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT: return true;
        case VK_IMAGE_LAYOUT_TENSOR_ALIASING_ARM: return true;
        case VK_IMAGE_LAYOUT_VIDEO_ENCODE_QUANTIZATION_MAP_KHR: return true;
        case VK_IMAGE_LAYOUT_ZERO_INITIALIZED_EXT: return true;
        default: return false;
    }
}

#ifdef _WIN32
static VK_EXT_SYNC_HANDLE dupExternalSync(VK_EXT_SYNC_HANDLE h) {
    auto myProcessHandle = GetCurrentProcess();
    VK_EXT_SYNC_HANDLE res;
    DuplicateHandle(myProcessHandle, h,     // source process and handle
                    myProcessHandle, &res,  // target process and pointer to handle
                    0 /* desired access (ignored) */, true /* inherit */,
                    DUPLICATE_SAME_ACCESS /* same access option */);
    return res;
}
#endif

// A list of device extensions that should not be passed to the host driver.
// These will mainly include Vulkan features that we emulate ourselves.
static constexpr const char* const kEmulatedDeviceExtensions[] = {
    "VK_ANDROID_external_memory_android_hardware_buffer",
    "VK_ANDROID_native_buffer",
    "VK_FUCHSIA_buffer_collection",
    "VK_FUCHSIA_external_memory",
    "VK_FUCHSIA_external_semaphore",
    VK_EXT_DEVICE_MEMORY_REPORT_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
#if defined(__QNX__)
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
#endif
#if defined(__ANDROID__)
    // Hidden from the guest in AndroidAHB mode, but guest drivers such as Mesa may still request
    // it, which fails device creation if the host driver does not support it. It is enabled on the
    // host anyway if the host driver supports it (see filteredDeviceExtensionNames()).
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
#endif
};

// A list of instance extensions that should not be passed to the host driver.
// On older pre-1.1 Vulkan platforms, gfxstream emulates these features.
static constexpr const char* const kEmulatedInstanceExtensions[] = {
    VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
    VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
};

static bool isDescriptorTypeImageInfo(VkDescriptorType descType) {
    return (descType == VK_DESCRIPTOR_TYPE_SAMPLER) ||
           (descType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
           (descType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) ||
           (descType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) ||
           (descType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
}

static bool isDescriptorTypeBufferInfo(VkDescriptorType descType) {
    return (descType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ||
           (descType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) ||
           (descType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) ||
           (descType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);
}

static bool isDescriptorTypeBufferView(VkDescriptorType descType) {
    return (descType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) ||
           (descType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);
}

DescriptorUpdateTemplateInfo calcLinearizedDescriptorUpdateTemplateInfo(
    const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo) {
    DescriptorUpdateTemplateInfo res;
    res.createInfo = *pCreateInfo;

    size_t numImageInfos = 0;
    size_t numBufferInfos = 0;
    size_t numBufferViews = 0;
    size_t numInlineUniformBlocks = 0;

    for (uint32_t i = 0; i < pCreateInfo->descriptorUpdateEntryCount; ++i) {
        const auto& entry = pCreateInfo->pDescriptorUpdateEntries[i];
        auto type = entry.descriptorType;
        auto count = entry.descriptorCount;
        if (isDescriptorTypeImageInfo(type)) {
            numImageInfos += count;
        } else if (isDescriptorTypeBufferInfo(type)) {
            numBufferInfos += count;
        } else if (isDescriptorTypeBufferView(type)) {
            numBufferViews += count;
        } else if (type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK_EXT) {
            numInlineUniformBlocks += count;
        } else {
            const std::string typeString = string_VkDescriptorType(type);
            GFXSTREAM_FATAL("Unhandled descriptor type %s.", typeString.c_str());
        }
    }

    size_t imageInfoBytes = numImageInfos * sizeof(VkDescriptorImageInfo);
    size_t bufferInfoBytes = numBufferInfos * sizeof(VkDescriptorBufferInfo);
    size_t bufferViewBytes = numBufferViews * sizeof(VkBufferView);
    size_t inlineUniformBlockBytes = numInlineUniformBlocks;

    res.data.resize(imageInfoBytes + bufferInfoBytes + bufferViewBytes + inlineUniformBlockBytes);
    res.imageInfoStart = 0;
    res.imageInfoCount = numImageInfos;
    res.bufferInfoStart = imageInfoBytes;
    res.bufferInfoCount = numBufferInfos;
    res.bufferViewStart = imageInfoBytes + bufferInfoBytes;
    res.bufferViewCount = numBufferViews;
    res.inlineUniformBlockStart = imageInfoBytes + bufferInfoBytes + bufferViewBytes;
    res.inlineUniformBlockCount = numInlineUniformBlocks;

    size_t imageInfoCount = 0;
    size_t bufferInfoCount = 0;
    size_t bufferViewCount = 0;
    size_t inlineUniformBlockCount = 0;

    for (uint32_t i = 0; i < pCreateInfo->descriptorUpdateEntryCount; ++i) {
        const auto& entry = pCreateInfo->pDescriptorUpdateEntries[i];
        VkDescriptorUpdateTemplateEntry entryForHost = entry;

        auto type = entry.descriptorType;

        // The guest sends every array element of an entry, in entry order, so an entry
        // starts after all elements of the entries before it.
        if (isDescriptorTypeImageInfo(type)) {
            entryForHost.offset =
                res.imageInfoStart + imageInfoCount * sizeof(VkDescriptorImageInfo);
            entryForHost.stride = sizeof(VkDescriptorImageInfo);
            imageInfoCount += entryForHost.descriptorCount;
        } else if (isDescriptorTypeBufferInfo(type)) {
            entryForHost.offset =
                res.bufferInfoStart + bufferInfoCount * sizeof(VkDescriptorBufferInfo);
            entryForHost.stride = sizeof(VkDescriptorBufferInfo);
            bufferInfoCount += entryForHost.descriptorCount;
        } else if (isDescriptorTypeBufferView(type)) {
            entryForHost.offset = res.bufferViewStart + bufferViewCount * sizeof(VkBufferView);
            entryForHost.stride = sizeof(VkBufferView);
            bufferViewCount += entryForHost.descriptorCount;
        } else if (type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK_EXT) {
            entryForHost.offset = res.inlineUniformBlockStart + inlineUniformBlockCount;
            entryForHost.stride = 0;
            inlineUniformBlockCount += entryForHost.descriptorCount;
        } else {
            const std::string typeString = string_VkDescriptorType(type);
            GFXSTREAM_FATAL("Unhandled descriptor type %s.", typeString.c_str());
        }

        res.linearizedTemplateEntries.push_back(entryForHost);
    }

    res.createInfo.pDescriptorUpdateEntries = res.linearizedTemplateEntries.data();

    return res;
}

enum class CoherentEmulationSyncDirection {
    kFlushToDevice,
    kInvalidateToHost,
};

class VkDecoderGlobalState::Impl {
   public:
    Impl(VkEmulation* emulation)
        : m_vk(emulation && emulation->getGlobalVkDispatch() ? emulation->getGlobalVkDispatch()
                                                             : vkDispatch()) {
        if (!emulation || !m_vk) {
            GFXSTREAM_FATAL("Cannot initialize VkDecoderGlobalState!");
        }
        m_vkEmulation = emulation;
        mRenderDocWithMultipleVkInstances = m_vkEmulation->getRenderDoc();
        mSnapshotsEnabled = m_vkEmulation->getFeatures().VulkanSnapshots.enabled();
        mBatchedDescriptorSetUpdateEnabled =
            m_vkEmulation->getFeatures().VulkanBatchedDescriptorSetUpdate.enabled();
        mGuestVulkanOnly = m_vkEmulation->getFeatures().GuestVulkanOnly.enabled();
        mDisableSparseBindingSupport = false;
#ifdef CONFIG_AEMU
        if (!m_vkEmulation->getFeatures().BypassVulkanDeviceFeatureOverrides.enabled()) {
            // Sparse binding features are disabled on Android as they lack widespread
            // physical device support and can cause host crashes. See b/407982047 for context.
            GFXSTREAM_INFO("Disabling sparse binding feature support");
            mDisableSparseBindingSupport = true;
        }
#endif
        mVkCleanupEnabled =
            gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP") != "1";
        mLogging = gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_LOG_CALLS") == "1";
        mVerbosePrints = gfxstream::base::getEnvironmentVariable("ANDROID_EMUGL_VERBOSE") == "1";

        if (get_gfxstream_address_space_ops().control_get_hw_funcs &&
            get_gfxstream_address_space_ops().control_get_hw_funcs()) {
            mUseOldMemoryCleanupPath = 0 == get_gfxstream_address_space_ops()
                                                .control_get_hw_funcs()
                                                ->getPhysAddrStartLocked();
        }

        mMemoryAllocationHelper = {
            .features = &m_vkEmulation->getFeatures(),
            .externalMemoryMode = m_vkEmulation->getExternalMemoryMode(),
            .defaultExternalMemoryHandleType =
                m_vkEmulation->getDefaultExternalMemoryHandleType(),
            .supportsExternalMemoryImport = m_vkEmulation->supportsExternalMemoryImport(),
            .supportsExternalMemoryHostProperties =
                m_vkEmulation->supportsExternalMemoryHostProperties(),
            .minImportedHostPointerAlignment =
                m_vkEmulation->externalMemoryHostProperties().minImportedHostPointerAlignment,
            .supportsDmaBuf = m_vkEmulation->supportsDmaBuf(),
            .hostPageSize = VkMemoryAllocationHelper::DefaultHostPageSize(),
            .guestPageSize = gfxstream::host::get_gfxstream_guest_page_size(),
        };
    }

    ~Impl() = default;

    // Resets all internal tracking info.
    // Assumes that the heavyweight cleanup operations have already happened.
    void clearLocked() REQUIRES(mMutex) {
        mInstanceInfo.clear();
        mPhysdevInfo.clear();
        mDeviceInfo.clear();
        mImageInfo.clear();
        mShadowedImageCount.store(0, std::memory_order_release);
        mHasUpdateAfterBind.store(false, std::memory_order_release);
        mImageViewInfo.clear();
        mBufferViewInfo.clear();
        mEventInfo.clear();
        mQueryPoolInfo.clear();
        mSamplerInfo.clear();
        mCommandBufferInfo.clear();
        mCommandPoolInfo.clear();
        mQueueInfo.clear();
        mBufferInfo.clear();
        // Live direct mappings must already have been torn down by drainAllDirectMappings(),
        // which runs without mMutex because unmapping may take QEMU's VmLock (BQL).
        mMemoryInfo.clear();
        {
            std::lock_guard<std::mutex> lock(mDirectMappedGpasMutex);
            mDirectMappedGpas.clear();
        }
        mShaderModuleInfo.clear();
        mSamplerYcbcrConversionInfo.clear();
        mPipelineCacheInfo.clear();
        mPipelineLayoutInfo.clear();
        mPipelineInfo.clear();
        mRenderPassInfo.clear();
        mFramebufferInfo.clear();
        mSemaphoreInfo.clear();
        for (auto& [fence, fenceInfo] : mFenceInfo) {
            fenceInfo.setState(FenceInfo::State::kDestroyed);
        }
        mFenceInfo.clear();
        {
            std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
            mSyncFdFencePins.clear();
        }
        mExportedSemaphoreSyncs.clear();
        mNextFenceGeneration = 0;
        mDeviceLostLogged.store(false, std::memory_order_relaxed);
#ifdef _WIN32
        mSemaphoreId = 1;
        mExternalSemaphoresById.clear();
#endif
        mDescriptorUpdateTemplateInfo.clear();

        sBoxedHandleManager.clear();

        mSnapshot.clear();
    }

    bool snapshotsEnabled() const { return mSnapshotsEnabled; }

    bool batchedDescriptorSetUpdateEnabled() const { return mBatchedDescriptorSetUpdateEnabled; }

    bool vkCleanupEnabled() const { return mVkCleanupEnabled; }

    const gfxstream::host::FeatureSet& getFeatures() const {
        return m_vkEmulation->getFeatures();
    }

    void loadEvents(gfxstream::Stream* stream) REQUIRES(mMutex) {
        const uint32_t sz = stream->getBe32();

        std::unordered_map<Boxed<VkQueue>, QueueInfo*> q2Info;
        for (auto& [unboxed_queue, queueinfo] : mQueueInfo) {
            q2Info[queueinfo.boxed] = &queueinfo;
        }
        for (uint32_t i = 0; i < sz; ++i) {
            const Boxed<VkEvent> boxed_event = Boxed<VkEvent>::fromRaw(stream->getBe64());
            const VkEvent unboxed_event = unbox_VkEvent(boxed_event);
            const Boxed<VkQueue> boxed_queue = Boxed<VkQueue>::fromRaw(stream->getBe64());
            const uint64_t flags = stream->getBe64();
            const bool isFromHost = stream->getBe32() ? true : false;

            VkDevice unboxed_device{};
            VkQueue unboxed_queue_of_event{};
            int queueFamilyIndex = -1;
            if (q2Info.find(boxed_queue) == q2Info.end()) {
                continue;
            }

            EventInfo& eventInfo = mEventInfo[unboxed_event];
            eventInfo.isSignaled = true;
            eventInfo.flags = flags;
            eventInfo.isFromHost = isFromHost;
            eventInfo.boxed_queue = boxed_queue;

            if (isFromHost) {
                const auto& device = mEventInfo[unboxed_event].device;
                const auto& deviceInfo = gfxstream::base::find(mDeviceInfo, device);
                VulkanDispatch* dvk = dispatch_VkDevice(deviceInfo->boxed);
                dvk->vkSetEvent(device, unboxed_event);
                continue;
            }

            auto& queueinfo = *q2Info[boxed_queue];
            unboxed_device = queueinfo.device;
            unboxed_queue_of_event = unbox_VkQueue(boxed_queue);
            queueFamilyIndex = queueinfo.queueFamilyIndex;
            StateBlock stateBlock =
                createSnapshotStateBlock(unboxed_device, unboxed_queue_of_event, queueFamilyIndex);
            setEventInQueue(&stateBlock, unboxed_event, flags);
            releaseSnapshotStateBlock(&stateBlock);
        }
    }

    void saveEvents(gfxstream::Stream* stream) REQUIRES(mMutex) {
        uint32_t sz = 0;
        for (const auto& [event, eventInfo] : mEventInfo) {
            if (eventInfo.isSignaled) {
                ++sz;
            }
        }
        stream->putBe32(sz);
        for (const auto& [event, eventInfo] : mEventInfo) {
            if (eventInfo.isSignaled) {
                stream->putBe64(eventInfo.boxed.toRaw());
                stream->putBe64(eventInfo.boxed_queue.toRaw());
                stream->putBe64(eventInfo.flags);
                stream->putBe32(eventInfo.isFromHost ? 1 : 0);
            }
        }
    }

    void saveSemaphores(gfxstream::Stream* stream) REQUIRES(mMutex) {
        uint32_t sz = 0;
        for (const auto& [semaphore, semaphoreInfo] : mSemaphoreInfo) {
            if (semaphoreInfo.isSignaled) {
                ++sz;
            }
        }
        stream->putBe32(sz);
        for (const auto& [semaphore, semaphoreInfo] : mSemaphoreInfo) {
            if (semaphoreInfo.isSignaled) {
                stream->putBe64(semaphoreInfo.boxed.toRaw());
            }
        }
    }

    void loadSemaphores(gfxstream::Stream* stream) REQUIRES(mMutex) {
        const uint32_t sz = stream->getBe32();
        for (uint32_t i = 0; i < sz; ++i) {
            const Boxed<VkSemaphore> boxed_semaphore =
                Boxed<VkSemaphore>::fromRaw(stream->getBe64());
            const VkSemaphore unboxed_semaphore = unbox_VkSemaphore(boxed_semaphore);

            SemaphoreInfo& semaphoreInfo = mSemaphoreInfo[unboxed_semaphore];
            semaphoreInfo.isSignaled = true;

            StateBlock stateBlock = createSnapshotStateBlock(semaphoreInfo.device);
            signalSemaphore(&stateBlock, unboxed_semaphore);
            releaseSnapshotStateBlock(&stateBlock);
        }
    }

    void processEventsForSubmittedCommandBuffer(VkQueue queue, VkCommandBuffer commandBuffer) {
        std::lock_guard<std::mutex> lock(mMutex);
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            GFXSTREAM_WARNING("Failed to find unboxed command buffer: 0x%llx boxed 0x%llx",
                              reinterpret_cast<unsigned long long>(commandBuffer),
                              static_cast<unsigned long long>(
                                  unboxed_to_boxed_VkCommandBuffer(commandBuffer).toRaw()));
            return;
        }
        for (auto event : cmdBufferInfo->eventsSet) {
            auto* eventInfo = gfxstream::base::find(mEventInfo, event);
            if (eventInfo) {
                eventInfo->isSignaled = true;
                eventInfo->boxed_queue = mQueueInfo[queue].boxed;
            }
        }
        cmdBufferInfo->eventsSet.clear();
        for (auto event : cmdBufferInfo->eventsReset) {
            auto* eventInfo = gfxstream::base::find(mEventInfo, event);
            if (eventInfo) {
                eventInfo->isSignaled = false;
                eventInfo->boxed_queue = Boxed<VkQueue>();
                eventInfo->flags = 0;
            }
        }
        cmdBufferInfo->eventsReset.clear();
    }

    bool isMemoryBoundToColorBuffer(VkDeviceMemory memory) REQUIRES(mMutex) {
        if (memory == VK_NULL_HANDLE) {
            return false;
        }
        auto* memoryInfo = gfxstream::base::find(mMemoryInfo, memory);
        if (memoryInfo && memoryInfo->boundColorBuffer) {
            return true;
        }
        return false;
    }

    StateBlock createSnapshotStateBlock(VkDevice unboxed_device,
                                        VkQueue unboxed_queue = VK_NULL_HANDLE,
                                        int queueFamilyIndex = -1) REQUIRES(mMutex) {
        const auto& device = unboxed_device;
        const auto& deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        const auto physicalDevice = deviceInfo->physicalDevice;
        const auto& physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        const auto& instanceInfo = gfxstream::base::find(mInstanceInfo, physicalDeviceInfo->instance);

        VulkanDispatch* ivk = dispatch_VkInstance(instanceInfo->boxed);
        VulkanDispatch* dvk = dispatch_VkDevice(deviceInfo->boxed);

        StateBlock stateBlock{
            .physicalDevice = physicalDevice,
            .physicalDeviceInfo = physicalDeviceInfo,
            .device = device,
            .deviceDispatch = dvk,
            .queue = VK_NULL_HANDLE,
            .commandPool = VK_NULL_HANDLE,
        };

        if (unboxed_queue == VK_NULL_HANDLE) {
            uint32_t queueFamilyCount = 0;
            ivk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount,
                                                          nullptr);
            std::vector<VkQueueFamilyProperties> queueFamilyProps(queueFamilyCount);
            ivk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount,
                                                          queueFamilyProps.data());
            for (auto queue : deviceInfo->queues) {
                int idx = queue.first;
                if ((queueFamilyProps[idx].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
                    continue;
                }
                stateBlock.queue = queue.second[0];
                queueFamilyIndex = idx;
                break;
            }
        } else {
            stateBlock.queue = unboxed_queue;
        }

        VkCommandPoolCreateInfo commandPoolCi = {
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            0,
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            static_cast<uint32_t>(queueFamilyIndex),
        };
        dvk->vkCreateCommandPool(device, &commandPoolCi, nullptr, &stateBlock.commandPool);
        return stateBlock;
    }

    void releaseSnapshotStateBlock(const StateBlock* stateBlock) {
        stateBlock->deviceDispatch->vkDestroyCommandPool(stateBlock->device, stateBlock->commandPool, nullptr);
    }

    bool save(gfxstream::Stream* stream) {
        GFXSTREAM_DEBUG("VulkanSnapshots save (begin)");
        std::lock_guard<std::mutex> lock(mMutex);

        struct ScopedSnapshotSaveState {
            Impl* self;
            ScopedSnapshotSaveState(Impl* impl) : self(impl) {
                self->mSnapshotState = SnapshotState::Saving;
            }
            ~ScopedSnapshotSaveState() {
                self->mSnapshotState = SnapshotState::Normal;
            }
        } scopedSnapshotSaveState(this);

#ifdef CONFIG_AEMU
        if (!mInstanceInfo.empty()) {
            get_gfxstream_vm_operations().set_snapshot_uses_vulkan();
        }
#endif

        GFXSTREAM_DEBUG("snapshot save: setup internal structures");
        {
            std::unordered_map<Boxed<VkDevice>, uint32_t> deviceToContextId;
            for (const auto& [device, deviceInfo] : mDeviceInfo) {
                if (!deviceInfo.virtioGpuContextId) {
                    GFXSTREAM_FATAL("VkDevice:%p missing context id.", device);
                }
                deviceToContextId[deviceInfo.boxed] = *deviceInfo.virtioGpuContextId;
            }
            stream->putBe64(static_cast<uint64_t>(deviceToContextId.size()));
            for (const auto [device, contextId] : deviceToContextId) {
                stream->putBe64(device.toRaw());
                stream->putBe32(contextId);
            }
        }

        GFXSTREAM_DEBUG("snapshot save: save boxed instance and context id");
        {
            stream->putBe64(static_cast<uint64_t>(mInstanceInfo.size()));
            for (const auto& [instance, instanceInfo] : mInstanceInfo) {
                stream->putBe64(instanceInfo.boxed.toRaw());
                stream->putBe32(reinterpret_cast<uint32_t>(instanceInfo.contextId));
            }
        }

        stream->putBe64(mNextHostBlobId.load());

        snapshot()->saveReplayBuffers(stream);

        // Save mapped memory and host/guest blob ids.
        GFXSTREAM_DEBUG("snapshot save: mapped memory and host blob ids");
        stream->putBe32(static_cast<uint32_t>(mMemoryInfo.size()));
        for (const auto& it : mMemoryInfo) {
            stream->putBe64(unboxed_to_boxed_non_dispatchable_VkDeviceMemory(it.first).toRaw());

            bool hasPtr = it.second.ptr != nullptr;
            stream->putByte(hasPtr ? 1 : 0);
            if (hasPtr) {
                stream->putBe64(it.second.size);
                stream->write(it.second.ptr, it.second.size);
            }

            stream->putBe64(it.second.hostmemId);
            stream->putBe64(it.second.blobId);
        }

        // Set up VK structs to snapshot other Vulkan objects
        // TODO(b/323064243): group all images from the same device and reuse queue / command pool

        // snapshot buffers before images so that on load, loadImageContent (vkCmdCopyBufferToImage)
        // is always the final write to any unified/shared VkDeviceMemory.
        GFXSTREAM_DEBUG("snapshot save: buffers");
        std::vector<Boxed<VkBuffer>> sortedBoxedBuffers;
        for (const auto& bufferIte : mBufferInfo) {
            sortedBoxedBuffers.push_back(
                unboxed_to_boxed_non_dispatchable_VkBuffer(bufferIte.first));
        }
        sort(sortedBoxedBuffers.begin(), sortedBoxedBuffers.end());
        for (const auto& boxedBuffer : sortedBoxedBuffers) {
            auto unboxedBuffer = try_unbox_VkBuffer(boxedBuffer);
            if (unboxedBuffer == VK_NULL_HANDLE) {
                GFXSTREAM_ERROR("Failed to unbox VkBuffer %p when saving snapshot.",
                                boxedBuffer.value());
                return false;
            }
            const BufferInfo& bufferInfo = mBufferInfo[unboxedBuffer];
            const bool hasContentToSave = (bufferInfo.memory != VK_NULL_HANDLE);
            stream->putBe32(hasContentToSave ? 1 : 0);
            if (!hasContentToSave) {
                continue;
            }
            // TODO: add a special case for host mapped memory
            StateBlock stateBlock = createSnapshotStateBlock(bufferInfo.device);

            // TODO(b/294277842): make sure the queue is empty before using.
            if (!saveBufferContent(stream, &stateBlock, unboxedBuffer, &bufferInfo)) {
                releaseSnapshotStateBlock(&stateBlock);
                return false;
            }
            releaseSnapshotStateBlock(&stateBlock);
        }

        GFXSTREAM_DEBUG("snapshot save: image content");
        std::vector<Boxed<VkImage>> sortedBoxedImages;
        for (const auto& imageIte : mImageInfo) {
            sortedBoxedImages.push_back(unboxed_to_boxed_non_dispatchable_VkImage(imageIte.first));
        }
        // Image contents need to be saved and loaded in the same order.
        // So sort them (by boxed handles) first.
        std::sort(sortedBoxedImages.begin(), sortedBoxedImages.end());
        for (const auto& boxedImage : sortedBoxedImages) {
            auto unboxedImage = try_unbox_VkImage(boxedImage);
            if (unboxedImage == VK_NULL_HANDLE) {
                GFXSTREAM_ERROR("Failed to unbox VkImage %p when saving snapshot.",
                                boxedImage.value());
                return false;
            }
            const ImageInfo& imageInfo = mImageInfo[unboxedImage];
            const VkDeviceMemory memory = imageInfo.getBoundMemory();

            // Color buffer is saved in ColorBufferVk already
            const bool hasContentToSave =
                (memory != VK_NULL_HANDLE) && !isMemoryBoundToColorBuffer(memory);
            stream->putBe32(hasContentToSave ? 1 : 0);
            if (!hasContentToSave) {
                continue;
            }

            uint32_t layoutVal = static_cast<uint32_t>(imageInfo.layout);
            if (!isValidImageLayoutForSnapshot(layoutVal)) {
                GFXSTREAM_ERROR("Snapshot save: image %p layout %s [%u] is invalid",
                                boxedImage.value(), string_VkImageLayout(imageInfo.layout),
                                layoutVal);
                return false;
            }
            // Vulkan command playback doesn't recover image layout. We need to do it here.
            stream->putBe32(layoutVal);

            StateBlock stateBlock = createSnapshotStateBlock(imageInfo.device);
            // TODO(b/294277842): make sure the queue is empty before using.
            if (!saveImageContent(stream, &stateBlock, unboxedImage, &imageInfo)) {
                releaseSnapshotStateBlock(&stateBlock);
                return false;
            }
            releaseSnapshotStateBlock(&stateBlock);
        }

        // snapshot descriptors
        GFXSTREAM_DEBUG("snapshot save: descriptors");
        std::vector<Boxed<VkDescriptorPool>> sortedBoxedDescriptorPools;
        for (const auto& descriptorPoolIte : mDescriptorPoolInfo) {
            auto boxed =
                unboxed_to_boxed_non_dispatchable_VkDescriptorPool(descriptorPoolIte.first);
            sortedBoxedDescriptorPools.push_back(boxed);
        }
        int dpoolcount = sortedBoxedDescriptorPools.size();
        std::sort(sortedBoxedDescriptorPools.begin(), sortedBoxedDescriptorPools.end());
        GFXSTREAM_DEBUG("snapshot save: %d descriptor pools", dpoolcount);
        for (const auto& boxedDescriptorPool : sortedBoxedDescriptorPools) {
            auto unboxedDescriptorPool = unbox_VkDescriptorPool(boxedDescriptorPool);
            const DescriptorPoolInfo& poolInfo = mDescriptorPoolInfo[unboxedDescriptorPool];

            // Boxed VkDescriptorSet handles whose contents are serialized for this
            // pool, one record each.
            std::vector<Boxed<VkDescriptorSet>> boxedSetsToSave = poolInfo.preallocatedBoxedSets;
            if (!mBatchedDescriptorSetUpdateEnabled) {
                // Without batched updates there are no pre-minted slots, so
                // serialize the sets that are currently allocated instead.
                boxedSetsToSave.clear();
                for (auto it : poolInfo.allocatedSetsUnboxedToBoxed) {
                    boxedSetsToSave.push_back(it.second);
                }
                std::sort(boxedSetsToSave.begin(), boxedSetsToSave.end());
            } else if (!poolInfo.nonPreallocatedBoxedSets.empty()) {
                std::vector<Boxed<VkDescriptorSet>> extraBoxedSets(
                    poolInfo.nonPreallocatedBoxedSets.begin(),
                    poolInfo.nonPreallocatedBoxedSets.end());
                std::sort(extraBoxedSets.begin(), extraBoxedSets.end());
                boxedSetsToSave.insert(boxedSetsToSave.end(), extraBoxedSets.begin(),
                                       extraBoxedSets.end());
            }
            int dcount = boxedSetsToSave.size();
            GFXSTREAM_DEBUG("snapshot save: %d descriptor sets for this pool", dcount);
            stream->putBe64(boxedSetsToSave.size());
            for (Boxed<VkDescriptorSet> boxedSet : boxedSetsToSave) {
                stream->putBe64(boxedSet.toRaw());
                const std::optional<UnboxedHandle> setUnderlying =
                    sBoxedHandleManager.getUnderlying(boxedSet);
                bool allocated =
                    setUnderlying.has_value() && (*setUnderlying != kNullUnboxedHandle);
                stream->putByte(allocated);
                if (!allocated) {
                    GFXSTREAM_DEBUG("snapshot save: skip 0x%llx descriptor set for this pool",
                                    (unsigned long long)boxedSet.toRaw());
                    continue;
                }
                GFXSTREAM_DEBUG("snapshot save: keep 0x%llx descriptor set for this pool",
                                (unsigned long long)boxedSet.toRaw());

                const DescriptorSetInfo& descriptorSetInfo =
                    mDescriptorSetInfo[fromUnboxedHandle<VkDescriptorSet>(*setUnderlying)];
                Boxed<VkDescriptorSetLayout> boxedLayout =
                    unboxed_to_boxed_non_dispatchable_VkDescriptorSetLayout(
                        descriptorSetInfo.unboxedLayout);
                stream->putBe64(boxedLayout.toRaw());
                // Count all valid descriptors.
                //
                // There is a use case where user can create an image, write it to a descriptor,
                // read/write the image by committing a command, then delete the image without
                // unbinding the descriptor. For example:
                //
                // T1: create "vkimage1" (original)
                // T2: update binding1 of vkdescriptorset1 with vkimage1
                // T3: draw
                // T4: delete "vkimage1" (original)
                // T5: create "vkimage1" (recycled)
                // T6: snapshot load
                //
                // At the point of the snapshot, the original vk image has been invalidated,
                // thus we cannot call vkUpdateDescriptorSets for it, and need to remove it
                // from the snapshot.
                //
                // The current implementation bases on smart pointers. A descriptor set info
                // holds weak pointers to their underlying resources (image, image view, buffer).
                // On snapshot load, we check if any of the smart pointers are invalidated.
                //
                // An alternative approach has been discussed by, instead of using smart
                // pointers, checking valid handles on snapshot save. This approach has the
                // advantage that it reduces number of smart pointer allocations. After discussion
                // we concluded that there is at least one corner case that will break the
                // alternative approach. That is when the user deletes a bound vkimage and creates
                // a new vkimage. The driver is free to reuse released handles, thus we might
                // end up having a new vkimage with the same handle as the old one (see T5 in the
                // example), and think the binding is still valid. And if we bind the new image
                // regardless, we might hit a Vulkan validation error because the new image might
                // have the "usage" flag that is unsuitable to bind to descriptors.
                std::vector<std::pair<int, int>> validWriteIndices;
                for (int bindingIdx = 0; bindingIdx < (int)descriptorSetInfo.allWrites.size();
                     bindingIdx++) {
                    for (const auto& [bindingElemIdx, entry] :
                         descriptorSetInfo.allWrites[bindingIdx]) {
                        if (entry.writeType == DescriptorSetInfo::DescriptorWriteType::Empty) {
                            continue;
                        }
                        int dependencyObjCount =
                            descriptorDependencyObjectCount(entry.descriptorType);
                        if ((int)entry.alives.size() < dependencyObjCount) {
                            continue;
                        }
                        bool isValid = true;
                        for (const auto& alive : entry.alives) {
                            isValid &= !alive.expired();
                            if (!isValid) {
                                break;
                            }
                        }
                        if (!isValid) {
                            continue;
                        }
                        validWriteIndices.push_back(
                            std::make_pair(bindingIdx, (int)bindingElemIdx));
                    }
                }
                std::sort(validWriteIndices.begin(), validWriteIndices.end());
                stream->putBe64(validWriteIndices.size());
                // Save all valid descriptors
                for (const auto& idx : validWriteIndices) {
                    const auto& entry = descriptorSetInfo.allWrites[idx.first].at(idx.second);
                    stream->putBe32(idx.first);
                    stream->putBe32(idx.second);
                    stream->putBe32(entry.writeType);
                    // entry.descriptorType might be redundant.
                    stream->putBe32(entry.descriptorType);
                    switch (entry.writeType) {
                        case DescriptorSetInfo::DescriptorWriteType::ImageInfo: {
                            VkDescriptorImageInfo imageInfo = entry.imageInfo;
                            // Get the boxed version
                            imageInfo.imageView =
                                descriptorTypeContainsImage(entry.descriptorType)
                                    ? unboxed_to_boxed_non_dispatchable_VkImageView(
                                          imageInfo.imageView)
                                          .value()
                                    : VK_NULL_HANDLE;
                            imageInfo.sampler =
                                descriptorTypeContainsSampler(entry.descriptorType)
                                    ? unboxed_to_boxed_non_dispatchable_VkSampler(imageInfo.sampler)
                                          .value()
                                    : VK_NULL_HANDLE;
                            stream->write(&imageInfo, sizeof(imageInfo));
                        } break;
                        case DescriptorSetInfo::DescriptorWriteType::BufferInfo: {
                            VkDescriptorBufferInfo bufferInfo = entry.bufferInfo;
                            // Get the boxed version
                            bufferInfo.buffer =
                                unboxed_to_boxed_non_dispatchable_VkBuffer(bufferInfo.buffer)
                                    .value();
                            stream->write(&bufferInfo, sizeof(bufferInfo));
                        } break;
                        case DescriptorSetInfo::DescriptorWriteType::BufferView: {
                            // Get the boxed version
                            VkBufferView bufferView =
                                unboxed_to_boxed_non_dispatchable_VkBufferView(entry.bufferView)
                                    .value();
                            stream->write(&bufferView, sizeof(bufferView));
                        } break;
                        case DescriptorSetInfo::DescriptorWriteType::InlineUniformBlock: {
                            uint32_t dataSize = entry.inlineUniformBlockBuffer.size();
                            stream->putBe32(dataSize);
                            stream->write(entry.inlineUniformBlockBuffer.data(), dataSize);
                        } break;
                        case DescriptorSetInfo::DescriptorWriteType::AccelerationStructure:
                            GFXSTREAM_ERROR(
                                "Encountered pending acceleration "
                                "structure desc write, abort (NYI)");
                            return false;
                        default:
                            break;
                    }
                }
            }
        }

        // Fences
        GFXSTREAM_DEBUG("snapshot save: fences");
        std::vector<VkFence> unsignaledFencesBoxed;
        for (const auto& fence : mFenceInfo) {
            if (!fence.second.boxed) {
                continue;
            }
            const auto& device = fence.second.device;
            const auto& deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            VulkanDispatch* dvk = dispatch_VkDevice(deviceInfo->boxed);
            if (VK_NOT_READY == dvk->vkGetFenceStatus(device, fence.first)) {
                unsignaledFencesBoxed.push_back(fence.second.boxed.value());
            }
        }
        stream->putBe64(unsignaledFencesBoxed.size());
        stream->write(unsignaledFencesBoxed.data(), unsignaledFencesBoxed.size() * sizeof(VkFence));

        // Events
        saveEvents(stream);

        // Semaphores
        saveSemaphores(stream);

        GFXSTREAM_DEBUG("VulkanSnapshots save (end)");
        if (stream && stream->hasErrors()) {
            GFXSTREAM_ERROR("VulkanSnapshots save failed due to stream errors: %s",
                            stream->getErrors().value_or("unknown error").c_str());
            return false;
        }
        return true;
    }

    bool load(gfxstream::Stream* stream, GfxApiLogger& gfxLogger) {
        // assume that we already destroyed all instances
        // from FrameBuffer's onLoad method.
        GFXSTREAM_DEBUG("VulkanSnapshots load (begin)");

        struct ScopedSnapshotLoadState {
            Impl* self;
            ~ScopedSnapshotLoadState() {
                std::lock_guard<std::mutex> lock(self->mMutex);
                self->mSnapshotLoadVkDeviceToVirtioCpuContextId.reset();
                self->mSnapshotLoadBoxedInstance2ContextId.clear();
                self->mSnapshotState = SnapshotState::Normal;
                sBoxedHandleManager.replayHandles({});
            }
        } scopedSnapshotLoadState{this};

        // destroy all current internal data structures
        GFXSTREAM_DEBUG("snapshot load: setup internal structures");
        drainAllDirectMappings();
        {
            std::lock_guard<std::mutex> lock(mMutex);

            clearLocked();

            mSnapshotState = SnapshotState::Loading;
            mSnapshotLoadHasError = false;

            // This needs to happen before the replay in the decoder so that virtio gpu context ids
            // are available for operations involving `ExternalObjectManager`.
            mSnapshotLoadVkDeviceToVirtioCpuContextId.emplace();
            const uint64_t count = stream->getBe64();
            for (uint64_t i = 0; i < count; i++) {
                const uint64_t device = stream->getBe64();
                const uint32_t contextId = stream->getBe32();
                (*mSnapshotLoadVkDeviceToVirtioCpuContextId)[Boxed<VkDevice>::fromRaw(device)] =
                    contextId;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);
            mSnapshotLoadBoxedInstance2ContextId.clear();
            const uint64_t count = stream->getBe64();
            for (uint64_t i = 0; i < count; i++) {
                const uint64_t boxed_instance = stream->getBe64();
                const uint64_t contextId = stream->getBe32();
                mSnapshotLoadBoxedInstance2ContextId[Boxed<VkInstance>::fromRaw(boxed_instance)] =
                    contextId;
            }
        }

        GFXSTREAM_DEBUG("snapshot load: host blob id counter");
        mNextHostBlobId.store(stream->getBe64());

        // Replay command stream:
        GFXSTREAM_DEBUG("snapshot load: replay command stream");
        {
            std::vector<uint64_t> handleReplayBuffer;
            std::vector<uint8_t> decoderReplayBuffer;
            VkDecoderSnapshot::loadReplayBuffers(stream, &handleReplayBuffer, &decoderReplayBuffer);

            sBoxedHandleManager.replayHandles(handleReplayBuffer);

            VkDecoder decoderForLoading;
            // A decoder that is set for snapshot load will load up the created handles first,
            // if any, allowing us to 'catch' the results as they are decoded.
            decoderForLoading.setForSnapshotLoad(true);
            TrivialStream trivialStream;

            // TODO: This needs to be the puid seqno ptr
            auto resources = ProcessResources::create();
            VkDecoderContext context = {
                .processName = nullptr,
                .gfxApiLogger = &gfxLogger,
            };
            size_t consumed = decoderForLoading.decode(decoderReplayBuffer.data(), decoderReplayBuffer.size(),
                                                       &trivialStream, resources.get(), context);
            if (consumed != decoderReplayBuffer.size()) {
                GFXSTREAM_ERROR("Failed to completely decode snapshot replay buffer. Consumed %zu of %zu bytes",
                                consumed, decoderReplayBuffer.size());
                return false;
            }
            if (mSnapshotLoadHasError) {
                GFXSTREAM_ERROR("Failed to decode snapshot replay buffer due to errors.");
                return false;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);

            // load mapped memory and host blob ids
            GFXSTREAM_DEBUG("snapshot load: mapped memory and host blob ids");
            uint32_t memoryCount = stream->getBe32();
            for (uint32_t i = 0; i < memoryCount; i++) {
                Boxed<VkDeviceMemory> boxedMemory =
                    Boxed<VkDeviceMemory>::fromRaw(stream->getBe64());
                VkDeviceMemory unboxedMemory = try_unbox_VkDeviceMemory(boxedMemory);
                auto it = (unboxedMemory != VK_NULL_HANDLE) ? mMemoryInfo.find(unboxedMemory)
                                                            : mMemoryInfo.end();
                if (it == mMemoryInfo.end()) {
                    GFXSTREAM_WARNING(
                        "Snapshot load: cannot find memory handle for VkDeviceMemory:%p, "
                        "skipping memory info restore.",
                        boxedMemory.value());
                    bool hasPtr = stream->getByte() != 0;
                    if (hasPtr) {
                        VkDeviceSize size = stream->getBe64();
                        std::vector<uint8_t> discard(size);
                        stream->read(discard.data(), size);
                    }
                    stream->getBe64();  // hostmemId
                    stream->getBe64();  // blobId
                    continue;
                }

                bool hasPtr = stream->getByte() != 0;
                if (hasPtr) {
                    VkDeviceSize size = stream->getBe64();
                    if (!loadMappedMemoryContent(stream, &it->second, size)) {
                        GFXSTREAM_ERROR(
                            "Snapshot load failure: memory size does not match for "
                            "VkDeviceMemory:%p",
                            boxedMemory.value());
                        return false;
                    }
                }

                uint64_t hostmemId = stream->getBe64();
                uint64_t blobId = stream->getBe64();
                uint64_t existingBlobId =
                    it->second.hostmemId ? it->second.hostmemId : it->second.blobId;
                it->second.hostmemId = hostmemId;
                it->second.blobId = blobId;
                uint64_t blobIdToRestore = hostmemId ? hostmemId : blobId;
                if (blobIdToRestore) {
                    const bool isDeferredMapping = !hostmemId;
                    if (isDeferredMapping && !it->second.virtioGpuMapped) {
                        // Allocated with VkCreateBlobGOOGLE (so blobId != 0), and on Windows
                        // VulkanAllocateHostMemory also set ptr != nullptr at vkAllocateMemory time,
                        // but the guest never called vkGetBlobGOOGLE (OP_vkGetBlobGOOGLE was not
                        // replayed). Do not register it in ExternalObjectManager; if the guest maps
                        // this memory later, vkGetBlobGOOGLE will register it then.
                        continue;
                    }
                    if (!it->second.ptr) {
                        // Nothing to remap: this memory has a blob id but was never mapped on
                        // the host (e.g. a guest-handle blob). Keep the ids so that a later
                        // vkGetBlobGOOGLE() still sees consistent state, but do not fail the
                        // whole snapshot load.
                        GFXSTREAM_WARNING(
                            "Snapshot load: no host mapping for blob id %" PRIu64
                            ", skipping external object remapping.",
                            blobIdToRestore);
                        continue;
                    }
                    auto ctxIdOpt = getContextIdForDeviceLocked(it->second.device);
                    if (!ctxIdOpt) {
                        GFXSTREAM_ERROR(
                            "Snapshot load failure: missing context id for blob id %" PRIu64,
                            blobIdToRestore);
                        return false;
                    }
                    if (existingBlobId) {
                        ExternalObjectManager::get()->removeMapping(*ctxIdOpt, existingBlobId);
                    }
                    ExternalObjectManager::get()->addMapping(*ctxIdOpt, blobIdToRestore,
                                                             it->second.ptr, it->second.caching);
                }
            }

            // Set up VK structs to snapshot other Vulkan objects
            // TODO(b/323064243): group all images from the same device and reuse queue / command
            // pool

            // snapshot buffers before images so that loadImageContent (vkCmdCopyBufferToImage)
            // is always the final write to any unified/shared VkDeviceMemory.
            GFXSTREAM_DEBUG("snapshot load: buffers");
            std::vector<Boxed<VkBuffer>> sortedBoxedBuffers;
            for (const auto& bufferIte : mBufferInfo) {
                sortedBoxedBuffers.push_back(
                    unboxed_to_boxed_non_dispatchable_VkBuffer(bufferIte.first));
            }
            sort(sortedBoxedBuffers.begin(), sortedBoxedBuffers.end());
            for (const auto& boxedBuffer : sortedBoxedBuffers) {
                auto unboxedBuffer = try_unbox_VkBuffer(boxedBuffer);
                if (unboxedBuffer == VK_NULL_HANDLE) {
                    GFXSTREAM_ERROR("Failed to unbox VkBuffer %p when loading snapshot.",
                                    boxedBuffer.value());
                    return false;
                }
                const BufferInfo& bufferInfo = mBufferInfo[unboxedBuffer];
                const bool hasContentToLoad = stream->getBe32() == 1;
                if (!hasContentToLoad) {
                    continue;
                }
                if (bufferInfo.memory == VK_NULL_HANDLE) {
                    GFXSTREAM_ERROR(
                        "Snapshot load failure: buffer %p has content to load but no memory.",
                        boxedBuffer.value());
                    return false;
                }
                // TODO: add a special case for host mapped memory
                StateBlock stateBlock = createSnapshotStateBlock(bufferInfo.device);
                // TODO(b/294277842): make sure the queue is empty before using.
                if (!loadBufferContent(stream, &stateBlock, unboxedBuffer, &bufferInfo)) {
                    releaseSnapshotStateBlock(&stateBlock);
                    return false;
                }
                releaseSnapshotStateBlock(&stateBlock);
            }

            GFXSTREAM_DEBUG("snapshot load: image content");
            std::vector<Boxed<VkImage>> sortedBoxedImages;
            for (const auto& imageIte : mImageInfo) {
                sortedBoxedImages.push_back(
                    unboxed_to_boxed_non_dispatchable_VkImage(imageIte.first));
            }
            sort(sortedBoxedImages.begin(), sortedBoxedImages.end());
            for (const auto& boxedImage : sortedBoxedImages) {
                auto unboxedImage = try_unbox_VkImage(boxedImage);
                if (unboxedImage == VK_NULL_HANDLE) {
                    GFXSTREAM_ERROR("Failed to unbox VkImage %p when loading snapshot.",
                                    boxedImage.value());
                    return false;
                }

                ImageInfo& imageInfo = mImageInfo[unboxedImage];

                const bool hasContentToLoad = (stream->getBe32() == 1);
                if (!hasContentToLoad) {
                    continue;
                }

                const VkDeviceMemory memory = imageInfo.getBoundMemory();
                if (memory == VK_NULL_HANDLE || isMemoryBoundToColorBuffer(memory)) {
                    // Color buffer should have been handled by ColorBufferVk already
                    // and saved with 'hasContentToSave' set to false.
                    GFXSTREAM_ERROR("Cannot load image %p with content in the snapshot",
                                    boxedImage.value());
                    return false;
                }

                // Playback doesn't recover image layout. We need to do it here.
                //
                // Layout transform was done by vkCmdPipelineBarrier but we don't record such
                // command directly. Instead, we memorize the current layout and add our own
                // vkCmdPipelineBarrier after load.
                //
                // We do the layout transform in loadImageContent. There are still use cases where
                // it should recover the layout but does not.
                //
                uint32_t layoutRead = stream->getBe32();
                if (!isValidImageLayoutForSnapshot(layoutRead)) {
                    // We check this when saving the layout, so it should never happen here unless
                    // the stream is corrupted.
                    GFXSTREAM_ERROR("Snapshot load: image %p layout %s [%u] is invalid",
                                    boxedImage.value(),
                                    string_VkImageLayout(static_cast<VkImageLayout>(layoutRead)),
                                    layoutRead);
                    return false;
                }
                imageInfo.layout = static_cast<VkImageLayout>(layoutRead);
                StateBlock stateBlock = createSnapshotStateBlock(imageInfo.device);
                // TODO(b/294277842): make sure the queue is empty before using.
                if (!loadImageContent(stream, &stateBlock, unboxedImage, &imageInfo)) {
                    releaseSnapshotStateBlock(&stateBlock);
                    return false;
                }
                releaseSnapshotStateBlock(&stateBlock);
            }

            // snapshot descriptors
            GFXSTREAM_DEBUG("snapshot load: descriptors");
            gfxstream::base::BumpPool bumpPool;
            std::vector<Boxed<VkDescriptorPool>> sortedBoxedDescriptorPools;
            for (const auto& descriptorPoolIte : mDescriptorPoolInfo) {
                auto boxed =
                    unboxed_to_boxed_non_dispatchable_VkDescriptorPool(descriptorPoolIte.first);
                sortedBoxedDescriptorPools.push_back(boxed);
            }
            sort(sortedBoxedDescriptorPools.begin(), sortedBoxedDescriptorPools.end());
            // writeDescriptorSets constructed below store boxed dstSet handles, and pendingAlloc
            // is false for already-replayed sets (including nonPreallocatedBoxedSets when batched
            // updates are enabled), so always unbox dstSet to setsToUpdate[i].
            const bool needToUnboxDescriptorSet = true;
            for (const auto& boxedDescriptorPool : sortedBoxedDescriptorPools) {
                auto unboxedDescriptorPool = unbox_VkDescriptorPool(boxedDescriptorPool);
                DescriptorPoolInfo& poolInfo = mDescriptorPoolInfo[unboxedDescriptorPool];

                std::vector<VkDescriptorSetLayout> layouts;
                // Boxed VkDescriptorSet handles whose contents are restored for
                // this pool (passed as the "pool ids" of the commit below).
                std::vector<uint64_t> boxedSetsToRestore;
                std::vector<uint32_t> pendingAlloc;
                std::vector<VkWriteDescriptorSet> writeDescriptorSets;
                std::vector<uint32_t> writeStartingIndices;
                // Boxed sets that save() wrote a record for (and that were
                // allocated at save time); used to prune replayed sets that the
                // snapshot does not know about.
                std::unordered_set<Boxed<VkDescriptorSet>> savedBoxedSets;

                // Temporary structures for the pointers in VkWriteDescriptorSet.
                // Use unique_ptr so that the pointers don't change when vector resizes.
                std::vector<std::unique_ptr<VkDescriptorImageInfo>> tmpImageInfos;
                std::vector<std::unique_ptr<VkDescriptorBufferInfo>> tmpBufferInfos;
                std::vector<std::unique_ptr<VkBufferView>> tmpBufferViews;
                std::vector<std::unique_ptr<VkWriteDescriptorSetInlineUniformBlockEXT>>
                    tmpInlineUniformBlocks;
                std::vector<std::vector<uint8_t>> tmpInlineUniformBlockBuffers;

                // The stream is self-framing: save() wrote the number of boxed
                // set records followed by each boxed set handle.
                uint64_t savedBoxedSetCount = stream->getBe64();
                for (uint64_t setIdx = 0; setIdx < savedBoxedSetCount; ++setIdx) {
                    const Boxed<VkDescriptorSet> boxedSet =
                        Boxed<VkDescriptorSet>::fromRaw(stream->getBe64());
                    bool allocated = stream->getByte();
                    if (!allocated) {
                        continue;
                    }
                    savedBoxedSets.insert(boxedSet);
                    GFXSTREAM_DEBUG("snapshot load: 0x%llx descriptor set for this pool",
                                    (unsigned long long)boxedSet.toRaw());
                    Boxed<VkDescriptorSetLayout> boxedLayout =
                        Boxed<VkDescriptorSetLayout>::fromRaw(stream->getBe64());
                    VkDescriptorSetLayout unboxedLayout =
                        try_unbox_VkDescriptorSetLayout(boxedLayout);
                    const std::optional<UnboxedHandle> setUnderlying =
                        sBoxedHandleManager.getUnderlying(boxedSet);
                    const bool isPreallocatedSlot =
                        mBatchedDescriptorSetUpdateEnabled &&
                        !poolInfo.nonPreallocatedBoxedSets.count(boxedSet);
                    const bool layoutValid = (!boxedLayout || unboxedLayout != VK_NULL_HANDLE);
                    bool setValid = (setUnderlying.has_value() &&
                                     (*setUnderlying != kNullUnboxedHandle ||
                                      (isPreallocatedSlot && unboxedLayout != VK_NULL_HANDLE)) &&
                                     layoutValid);
                    if (setValid) {
                        boxedSetsToRestore.push_back(boxedSet.toRaw());
                        pendingAlloc.push_back(*setUnderlying == kNullUnboxedHandle ? 1u : 0u);
                        writeStartingIndices.push_back(writeDescriptorSets.size());
                        layouts.push_back(unboxedLayout);
                    }
                    uint64_t validWriteCount = stream->getBe64();
                    for (uint64_t write = 0; write < validWriteCount; write++) {
                        uint32_t binding = stream->getBe32();
                        uint32_t arrayElement = stream->getBe32();
                        DescriptorSetInfo::DescriptorWriteType writeType =
                            static_cast<DescriptorSetInfo::DescriptorWriteType>(stream->getBe32());
                        VkDescriptorType descriptorType =
                            static_cast<VkDescriptorType>(stream->getBe32());
                        VkWriteDescriptorSet writeDescriptorSet = {
                            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            .dstSet = boxedSet.value(),
                            .dstBinding = binding,
                            .dstArrayElement = arrayElement,
                            .descriptorCount = 1,
                            .descriptorType = descriptorType,
                        };
                        bool writeValid = setValid;
                        switch (writeType) {
                            case DescriptorSetInfo::DescriptorWriteType::ImageInfo: {
                                tmpImageInfos.push_back(std::make_unique<VkDescriptorImageInfo>());
                                writeDescriptorSet.pImageInfo = tmpImageInfos.back().get();
                                VkDescriptorImageInfo& imageInfo = *tmpImageInfos.back();
                                stream->read(&imageInfo, sizeof(imageInfo));
                                Boxed<VkImageView> boxedImageView(imageInfo.imageView);
                                Boxed<VkSampler> boxedSampler(imageInfo.sampler);
                                imageInfo.imageView =
                                    descriptorTypeContainsImage(descriptorType)
                                        ? try_unbox_VkImageView(boxedImageView)
                                        : VK_NULL_HANDLE;
                                imageInfo.sampler =
                                    descriptorTypeContainsSampler(descriptorType)
                                        ? try_unbox_VkSampler(boxedSampler)
                                        : VK_NULL_HANDLE;
                                if ((descriptorTypeContainsImage(descriptorType) &&
                                     boxedImageView && imageInfo.imageView == VK_NULL_HANDLE) ||
                                    (descriptorTypeContainsSampler(descriptorType) &&
                                     boxedSampler && imageInfo.sampler == VK_NULL_HANDLE)) {
                                    writeValid = false;
                                }
                            } break;
                            case DescriptorSetInfo::DescriptorWriteType::BufferInfo: {
                                tmpBufferInfos.push_back(
                                    std::make_unique<VkDescriptorBufferInfo>());
                                writeDescriptorSet.pBufferInfo = tmpBufferInfos.back().get();
                                VkDescriptorBufferInfo& bufferInfo = *tmpBufferInfos.back();
                                stream->read(&bufferInfo, sizeof(bufferInfo));
                                Boxed<VkBuffer> boxedBuffer(bufferInfo.buffer);
                                bufferInfo.buffer = try_unbox_VkBuffer(boxedBuffer);
                                if (boxedBuffer && bufferInfo.buffer == VK_NULL_HANDLE) {
                                    writeValid = false;
                                }
                            } break;
                            case DescriptorSetInfo::DescriptorWriteType::BufferView: {
                                tmpBufferViews.push_back(std::make_unique<VkBufferView>());
                                writeDescriptorSet.pTexelBufferView = tmpBufferViews.back().get();
                                VkBufferView& bufferView = *tmpBufferViews.back();
                                stream->read(&bufferView, sizeof(bufferView));
                                Boxed<VkBufferView> boxedBufferView(bufferView);
                                bufferView = try_unbox_VkBufferView(boxedBufferView);
                                if (boxedBufferView && bufferView == VK_NULL_HANDLE) {
                                    writeValid = false;
                                }
                            } break;
                            case DescriptorSetInfo::DescriptorWriteType::InlineUniformBlock: {
                                uint32_t dataSize = stream->getBe32();
                                tmpInlineUniformBlockBuffers.push_back(
                                    std::vector<uint8_t>(dataSize));
                                stream->read(tmpInlineUniformBlockBuffers.back().data(), dataSize);
                                tmpInlineUniformBlocks.push_back(
                                    std::make_unique<VkWriteDescriptorSetInlineUniformBlockEXT>());
                                VkWriteDescriptorSetInlineUniformBlockEXT& inlineUniformBlock =
                                    *tmpInlineUniformBlocks.back();
                                inlineUniformBlock.sType =
                                    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK_EXT;
                                inlineUniformBlock.pNext = nullptr;
                                inlineUniformBlock.dataSize = dataSize;
                                inlineUniformBlock.pData =
                                    tmpInlineUniformBlockBuffers.back().data();
                                writeDescriptorSet.pNext = &inlineUniformBlock;
                                // Note: following is redundant, as arrayElement is guaranteed to be
                                // 0 due to the way descriptor is handled in snapshot. it just
                                // serves to clarify that we are updating the whole buffer, to
                                // account the possibility of accumulative updating
                                writeDescriptorSet.dstArrayElement = 0;
                                // Note: following is important to indicate we are updating
                                // the whole buffer, as it could accumulate multiple updates before
                                // snapshot is taken
                                writeDescriptorSet.descriptorCount = dataSize;
                            } break;
                            case DescriptorSetInfo::DescriptorWriteType::AccelerationStructure:
                                // TODO
                                GFXSTREAM_ERROR(
                                    "Encountered pending acceleration "
                                    "structure desc write, abort (NYI)");
                                return false;
                            default:
                                break;
                        }
                        if (writeValid) {
                            writeDescriptorSets.push_back(writeDescriptorSet);
                        }
                    }
                }
                std::vector<uint32_t> whichPool(boxedSetsToRestore.size(), 0);

                const auto& device = poolInfo.device;
                const auto& deviceInfo = gfxstream::base::find(mDeviceInfo, device);
                VulkanDispatch* dvk = dispatch_VkDevice(deviceInfo->boxed);
                if (!mBatchedDescriptorSetUpdateEnabled ||
                    !poolInfo.nonPreallocatedBoxedSets.empty()) {
                    // Replay may have recreated descriptor sets that were no longer
                    // allocated when the snapshot was saved. Drop them so that the
                    // pool accounting matches the saved state.
                    std::vector<VkDescriptorSet> staleUnboxedSets;
                    for (const auto& [allocedUnboxedSet, allocedBoxedSet] :
                         poolInfo.allocatedSetsUnboxedToBoxed) {
                        if (mBatchedDescriptorSetUpdateEnabled &&
                            !poolInfo.nonPreallocatedBoxedSets.count(allocedBoxedSet)) {
                            continue;
                        }
                        if (savedBoxedSets.find(allocedBoxedSet) == savedBoxedSets.end()) {
                            staleUnboxedSets.push_back(allocedUnboxedSet);
                        }
                    }
                    if (!staleUnboxedSets.empty()) {
                        GFXSTREAM_WARNING(
                            "snapshot load: VkDescriptorPool:%p has %zu replayed descriptor "
                            "set(s) that were not in the snapshot; removing them",
                            unboxedDescriptorPool, staleUnboxedSets.size());
                        if (poolInfo.createInfo.flags &
                            VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT) {
                            dvk->vkFreeDescriptorSets(device, unboxedDescriptorPool,
                                                      staleUnboxedSets.size(),
                                                      staleUnboxedSets.data());
                        }
                    }
                    for (VkDescriptorSet staleSet : staleUnboxedSets) {
                        Boxed<VkDescriptorSet> boxedStaleSet =
                            poolInfo.allocatedSetsUnboxedToBoxed[staleSet];
                        if (auto* setInfo = gfxstream::base::find(mDescriptorSetInfo, staleSet)) {
                            removeDescriptorSetAllocationLocked(poolInfo, setInfo->bindings);
                        }
                        mDescriptorSetInfo.erase(staleSet);
                        poolInfo.allocatedSetsUnboxedToBoxed.erase(staleSet);
                        poolInfo.nonPreallocatedBoxedSets.erase(boxedStaleSet);
                        delete_VkDescriptorSet(boxedStaleSet);
                    }
                }
                if (!boxedSetsToRestore.empty()) {
                    on_vkQueueCommitDescriptorSetUpdatesGOOGLELocked(
                        &bumpPool, kInvalidSnapshotApiCallHandle, dvk, device, 1,
                        &unboxedDescriptorPool, boxedSetsToRestore.size(), layouts.data(),
                        boxedSetsToRestore.data(), whichPool.data(), pendingAlloc.data(),
                        writeStartingIndices.data(), writeDescriptorSets.size(),
                        writeDescriptorSets.data(), needToUnboxDescriptorSet);
                }
            }

            // Fences
            GFXSTREAM_DEBUG("snapshot load: fences");
            uint64_t fenceCount = stream->getBe64();
            std::vector<VkFence> unsignaledFencesBoxed(fenceCount);
            stream->read(unsignaledFencesBoxed.data(), fenceCount * sizeof(VkFence));
            for (VkFence boxedFence : unsignaledFencesBoxed) {
                VkFence unboxedFence = unbox_VkFence(Boxed<VkFence>(boxedFence));
                auto it = mFenceInfo.find(unboxedFence);
                if (it == mFenceInfo.end()) {
                    GFXSTREAM_ERROR("Snapshot load failure: unrecognized VkFence");
                    return false;
                }
                const auto& device = it->second.device;
                const auto& deviceInfo = gfxstream::base::find(mDeviceInfo, device);
                VulkanDispatch* dvk = dispatch_VkDevice(deviceInfo->boxed);
                dvk->vkResetFences(device, 1, &unboxedFence);
            }
#ifdef CONFIG_AEMU
            if (!mInstanceInfo.empty()) {
                get_gfxstream_vm_operations().set_snapshot_uses_vulkan();
            }
#endif

            // Events
            loadEvents(stream);

            // semaphores
            loadSemaphores(stream);
        }
        GFXSTREAM_DEBUG("VulkanSnapshots load (end)");
        if (hasSnapshotLoadError()) {
            GFXSTREAM_ERROR("VulkanSnapshots load failed due to handle unboxing errors.");
            return false;
        }
        if (stream && stream->hasErrors()) {
            GFXSTREAM_ERROR("VulkanSnapshots load failed due to stream errors: %s",
                            stream->getErrors().value_or("unknown error").c_str());
            return false;
        }
        return true;
    }

    std::optional<uint32_t> getContextIdForDeviceLocked(VkDevice device) REQUIRES(mMutex) {
        auto deviceInfoIt = mDeviceInfo.find(device);
        if (deviceInfoIt == mDeviceInfo.end()) {
            return std::nullopt;
        }
        auto& deviceInfo = deviceInfoIt->second;
        if (!deviceInfo.virtioGpuContextId) {
            return std::nullopt;
        }
        return *deviceInfo.virtioGpuContextId;
    }

    PFN_vkVoidFunction on_vkGetInstanceProcAddr(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                                Boxed<VkInstance>, const char*) {
        // Guest can not use host function pointers.
        return nullptr;
    }

    PFN_vkVoidFunction on_vkGetDeviceProcAddr(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                              Boxed<VkDevice>, const char*) {
        // Guest can not use host function pointers.
        return nullptr;
    }

    VkResult on_vkEnumerateInstanceVersion(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                           uint32_t* pApiVersion) {
        if (m_vk->vkEnumerateInstanceVersion) {
            VkResult res = m_vk->vkEnumerateInstanceVersion(pApiVersion);
            m_vkEmulation->applyApiVersionLimits(*pApiVersion);
            return res;
        }
        *pApiVersion = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }

    VkResult on_vkEnumerateInstanceExtensionProperties(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle, const char* pLayerName,
                                                   uint32_t* pPropertyCount,
                                                   VkExtensionProperties* pProperties) {
        if (pPropertyCount == nullptr) {
            return VK_INCOMPLETE;
        }

#if defined(__linux__)
        // TODO(b/401005629) always lock before the call on linux
        std::lock_guard<std::mutex> lock(mMutex);
#endif
        // Start with host extensions:
        std::vector<VkExtensionProperties> properties;
        VkResult result = enumerateInstanceExtensionProperties(m_vk, pLayerName, properties);
        if (result != VK_SUCCESS) {
            GFXSTREAM_ERROR("Failed to query host instance extensions.");
            return result;
        }

        // Remove all extensions that are not supported by the host codegen to prevent
        // guest to host compatibility issues:
        const auto& supportedInstanceExtensions = GetInstanceExtensionsSupportedByCodegen();
        properties.erase(
            std::remove_if(properties.begin(), properties.end(),
                           [&](const VkExtensionProperties& extension) {
                               return supportedInstanceExtensions.find(extension.extensionName) ==
                                      supportedInstanceExtensions.end();
                           }),
            properties.end());

        if (pProperties == nullptr) {
            *pPropertyCount = properties.size();
        } else {
            // return number of structures actually written to pProperties.
            *pPropertyCount = std::min((uint32_t)properties.size(), *pPropertyCount);
            if (*pPropertyCount > 0) {
                std::memcpy(pProperties, properties.data(), *pPropertyCount * sizeof(VkExtensionProperties));
            }
        }
        return *pPropertyCount < properties.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    VkResult on_vkCreateInstance(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 const VkInstanceCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks*, VkInstance* pInstance) {
        std::vector<const char*> finalExts = filteredInstanceExtensionNames(
            pCreateInfo->enabledExtensionCount, pCreateInfo->ppEnabledExtensionNames);

        // Create higher version instance whenever it is possible.
        uint32_t apiVersion = VK_MAKE_VERSION(1, 0, 0);
        if (pCreateInfo->pApplicationInfo) {
            apiVersion = pCreateInfo->pApplicationInfo->apiVersion;
        }
        if (m_vk->vkEnumerateInstanceVersion) {
            uint32_t instanceVersion;
            VkResult result = m_vk->vkEnumerateInstanceVersion(&instanceVersion);
            if (result == VK_SUCCESS && instanceVersion >= VK_MAKE_VERSION(1, 1, 0)) {
                apiVersion = instanceVersion;
            }
        }

        VkInstanceCreateInfo createInfoFiltered;
        VkApplicationInfo appInfo = {};
        deepcopy_VkInstanceCreateInfo(pool, VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, pCreateInfo,
                                      &createInfoFiltered);

        std::string vvlAppName = "";
        std::string vvlEngineName = "";
        if (pCreateInfo->pApplicationInfo) {
            if (pCreateInfo->pApplicationInfo->pApplicationName) {
                vvlAppName = pCreateInfo->pApplicationInfo->pApplicationName;
            }
            if (pCreateInfo->pApplicationInfo->pEngineName) {
                vvlEngineName = pCreateInfo->pApplicationInfo->pEngineName;
            }
        }

        VkDebugUtilsMessengerCreateInfoEXT debugInfo = {};
        std::unique_ptr<VVLContext> debugContext =
            m_vkEmulation->createVVLContext(vvlAppName, vvlEngineName, &debugInfo);

        if (debugContext) {
            GFXSTREAM_INFO("VVL: Enabling for %s %s", vvlAppName.c_str(), vvlEngineName.c_str());

            bool hasDebugUtils = false;
            for (const char* ext : finalExts) {
                if (ext && strcmp(ext, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                    hasDebugUtils = true;
                    break;
                }
            }
            if (!hasDebugUtils) {
                finalExts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            }
        } else if (!vvlAppName.empty() || !vvlEngineName.empty()) {
            GFXSTREAM_VERBOSE("VVL: Not enabling for %s %s", vvlAppName.c_str(), vvlEngineName.c_str());
        }

        createInfoFiltered.enabledExtensionCount = static_cast<uint32_t>(finalExts.size());
        createInfoFiltered.ppEnabledExtensionNames = finalExts.data();
        if (createInfoFiltered.pApplicationInfo != nullptr) {
            const_cast<VkApplicationInfo*>(createInfoFiltered.pApplicationInfo)->apiVersion =
                apiVersion;
            appInfo = *createInfoFiltered.pApplicationInfo;
        }

        vk_struct_chain_filter<VkDebugReportCallbackCreateInfoEXT>(&createInfoFiltered);
        vk_struct_chain_filter<VkDebugUtilsMessengerCreateInfoEXT>(&createInfoFiltered);
        vk_struct_chain_filter<VkGuestCapabilitiesGOOGLE>(&createInfoFiltered);

        if (debugContext) {
            auto chainIter = vk_make_chain_iterator(&createInfoFiltered);
            vk_append_struct(&chainIter, &debugInfo);
        }

#if defined(__APPLE__)
        if (m_vkEmulation->supportsPortabilityEnumeration()) {
            createInfoFiltered.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
#endif

        const bool swiftshader =
            (gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD").compare("swiftshader") ==
             0);
        VkResult res = VK_SUCCESS;
        if (!swiftshader) {
            res = m_vk->vkCreateInstance(&createInfoFiltered, nullptr, pInstance);
        }
        std::lock_guard<std::mutex> lock(mMutex);
        if (swiftshader) {
            // b/155795731: inside the lock.
            res = m_vk->vkCreateInstance(&createInfoFiltered, nullptr, pInstance);
        }
        if (res != VK_SUCCESS) {
            GFXSTREAM_WARNING("Failed to create Vulkan instance: %s.", string_VkResult(res));
            return res;
        }

        InstanceInfo info;
        info.apiVersion = apiVersion;
        if (pCreateInfo->pApplicationInfo) {
            if (pCreateInfo->pApplicationInfo->pApplicationName) {
                info.applicationName = pCreateInfo->pApplicationInfo->pApplicationName;
            }
            if (pCreateInfo->pApplicationInfo->pEngineName) {
                info.engineName = pCreateInfo->pApplicationInfo->pEngineName;
            }
        }
        for (uint32_t i = 0; i < createInfoFiltered.enabledExtensionCount; ++i) {
            info.enabledExtensionNames.push_back(createInfoFiltered.ppEnabledExtensionNames[i]);
        }
        const VkGuestCapabilitiesGOOGLE* guestCapabilities =
            vk_find_struct<VkGuestCapabilitiesGOOGLE>(pCreateInfo);
        if (guestCapabilities != nullptr) {
            info.guestCapabilities = guestCapabilities->capabilities;
        }

        GFXSTREAM_INFO("Created VkInstance:%p for application:'%s' engine:'%s'.", *pInstance,
                       info.applicationName.c_str(), info.engineName.c_str());

#ifdef CONFIG_AEMU
        if (m_vkEmulation->getGlobalState()) {
            m_vkEmulation->getGlobalState()->registerVulkanInstance((uint64_t)*pInstance,
                                                                    info.applicationName.c_str());
        }
#endif
        // Box it up
        Boxed<VkInstance> boxed = new_boxed_VkInstance(*pInstance, nullptr);
        init_vulkan_dispatch_from_instance(m_vk, *pInstance, dispatch_VkInstance(boxed));
        info.boxed = boxed;

        std::string_view engineName = appInfo.pEngineName ? appInfo.pEngineName : "";
        info.isAngle = (engineName == "ANGLE");

        if (mSnapshotState == SnapshotState::Loading) {
            info.contextId = mSnapshotLoadBoxedInstance2ContextId[boxed];
        } else {
            auto* renderThreadInfo = RenderThreadInfoVk::get();
            info.contextId = renderThreadInfo->ctx_id;
        }

        if (debugContext) {
            auto vk = dispatch_VkInstance(boxed);
            if (vk && vk->vkCreateDebugUtilsMessengerEXT && vk->vkDestroyDebugUtilsMessengerEXT) {
                VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
                VkResult messengerRes = vk->vkCreateDebugUtilsMessengerEXT(*pInstance, &debugInfo, nullptr, &messenger);
                if (messengerRes == VK_SUCCESS) {
                    info.debugMessenger = messenger;
                } else {
                    GFXSTREAM_WARNING("Failed to create Vulkan debug utils messenger: %s", string_VkResult(messengerRes));
                }
            }
        }

        uint64_t contextId = info.contextId;
        info.debugContext = std::move(debugContext);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mInstanceInfo, *pInstance);
        mInstanceInfo[*pInstance] = std::move(info);

        *pInstance = boxed.value();

        if (vkCleanupEnabled() && m_vkEmulation->getGlobalState()) {
            m_vkEmulation->getGlobalState()->registerProcessCleanupCallback(
                unbox_VkInstance(boxed), contextId, [this, boxed] {
                    if (snapshotsEnabled()) {
                        snapshot()->vkDestroyInstance(nullptr, kInvalidSnapshotApiCallHandle, nullptr, 0, boxed.value(), nullptr);
                    }
                    vkDestroyInstanceImpl(unbox_VkInstance(boxed));
                });
        }

        return VK_SUCCESS;
    }

    void processDelayedRemovesForDevice(VkDevice device) EXCLUDES(mMutex) {
        sBoxedHandleManager.processDelayedRemoves(device);
    }

    void vkDestroyInstanceImpl(VkInstance instance) {
        std::vector<VkDevice> devicesToDestroy;

        // Get the list of devices to destroy inside the lock ...
        {
            std::lock_guard<std::mutex> lock(mMutex);

            for (const auto& [device, deviceInfo] : mDeviceInfo) {
                auto* physDevInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo.physicalDevice);
                if (physDevInfo && instance == physDevInfo->instance) {
                    devicesToDestroy.push_back(device);
                }
            }
        }

        // ... but process the delayed remove callbacks out of the lock as callbacks may
        // call into `VkDecoderGlobalState` methods.
        for (auto device : devicesToDestroy) {
            processDelayedRemovesForDevice(device);
        }

        InstanceObjects instanceObjects;

        {
            std::lock_guard<std::mutex> lock(mMutex);
            extractInstanceAndDependenciesLocked(instance, instanceObjects);
        }

        if (mRenderDocWithMultipleVkInstances) {
            mRenderDocWithMultipleVkInstances->removeVkInstance(instance);
        }

        destroyInstanceObjects(instanceObjects);
    }

    void on_vkDestroyInstance(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkInstance> boxed_instance, const VkAllocationCallbacks*) {
        auto instance = try_unbox_VkInstance(boxed_instance);
        if (instance == VK_NULL_HANDLE) {
            return;
        }
        // The instance should not be used after vkDestroyInstanceImpl is called,
        // remove it from the cleanup callback mapping.
        if (m_vkEmulation->getGlobalState()) {
            m_vkEmulation->getGlobalState()->unregisterProcessCleanupCallback(instance);
        }

        vkDestroyInstanceImpl(instance);
    }

    VkResult GetPhysicalDevices(VkInstance instance, VulkanDispatch* vk,
                                std::vector<VkPhysicalDevice>& outPhysicalDevices) {
        uint32_t physicalDevicesCount = 0;
        auto res = vk->vkEnumeratePhysicalDevices(instance, &physicalDevicesCount, nullptr);
        if (res != VK_SUCCESS) {
            return res;
        }

        outPhysicalDevices.resize(physicalDevicesCount);

        res = vk->vkEnumeratePhysicalDevices(instance, &physicalDevicesCount,
                                             outPhysicalDevices.data());
        if (res != VK_SUCCESS) {
            outPhysicalDevices.clear();
            return res;
        }

        outPhysicalDevices.resize(physicalDevicesCount);

        return VK_SUCCESS;
    }

    void FilterPhysicalDevicesLocked(VkInstance instance, VulkanDispatch* vk,
                                     std::vector<VkPhysicalDevice>& toFilterPhysicalDevices) {
        if (m_vkEmulation->supportsGetPhysicalDeviceProperties2()) {
            const auto emulationPhysicalDeviceUuid = *m_vkEmulation->getDeviceUuid();

            PFN_vkGetPhysicalDeviceProperties2KHR getPhysdevProps2Func =
                vk_util::getVkInstanceProcAddrWithFallback<
                    vk_util::vk_fn_info::GetPhysicalDeviceProperties2>(
                    {
                        vk->vkGetInstanceProcAddr,
                        m_vk->vkGetInstanceProcAddr,
                    },
                    instance);

            if (getPhysdevProps2Func) {
                // Remove those devices whose UUIDs don't match the one in VkCommonOperations.
                toFilterPhysicalDevices.erase(
                    std::remove_if(toFilterPhysicalDevices.begin(), toFilterPhysicalDevices.end(),
                                   [&](VkPhysicalDevice physicalDevice) {
                                       // We can get the device UUID.
                                       VkPhysicalDeviceIDPropertiesKHR idProps = {
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES_KHR,
                                           nullptr,
                                       };
                                       VkPhysicalDeviceProperties2KHR propsWithId = {
                                           VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR,
                                           &idProps,
                                       };
                                       getPhysdevProps2Func(physicalDevice, &propsWithId);

                                       return memcmp(emulationPhysicalDeviceUuid.data(),
                                                     idProps.deviceUUID, VK_UUID_SIZE) != 0;
                                   }),
                    toFilterPhysicalDevices.end());
            } else {
                GFXSTREAM_ERROR("Failed to vkGetPhysicalDeviceProperties2KHR().");
            }
        } else {
            // If we don't support ID properties then just advertise only the
            // first physical device.
            GFXSTREAM_WARNING("Device ID not available, returning first physical device.");
        }
        if (!toFilterPhysicalDevices.empty()) {
            toFilterPhysicalDevices.erase(std::next(toFilterPhysicalDevices.begin()),
                                          toFilterPhysicalDevices.end());
        }
    }

    // Enumerates the host physical devices visible to `instance`, records their
    // properties in mPhysdevInfo and boxes them into
    // `instanceInfo.boxedPhysicalDevices`. Called once per instance: the boxed
    // handles live as long as the instance and are released with it.
    VkResult populatePhysicalDevicesLocked(VkInstance instance, VulkanDispatch* vk,
                                           InstanceInfo& instanceInfo) REQUIRES(mMutex) {
        std::vector<VkPhysicalDevice> physicalDevices;
        VkResult res = GetPhysicalDevices(instance, vk, physicalDevices);
        if (res != VK_SUCCESS) {
            return res;
        }

        FilterPhysicalDevicesLocked(instance, vk, physicalDevices);

        instanceInfo.boxedPhysicalDevices.reserve(physicalDevices.size());
        for (VkPhysicalDevice physicalDevice : physicalDevices) {
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mPhysdevInfo, physicalDevice);
            auto& physdevInfo = mPhysdevInfo[physicalDevice];
            physdevInfo.instance = instance;

            vk->vkGetPhysicalDeviceProperties(physicalDevice, &physdevInfo.props);

            m_vkEmulation->applyApiVersionLimits(physdevInfo.props.apiVersion);

            VkPhysicalDeviceMemoryProperties hostMemoryProperties;
            vk->vkGetPhysicalDeviceMemoryProperties(physicalDevice, &hostMemoryProperties);

            physdevInfo.memoryPropertiesHelper =
                std::make_unique<EmulatedPhysicalDeviceMemoryProperties>(
                    hostMemoryProperties,
                    m_vkEmulation->getRepresentativeColorBufferMemoryTypeInfo()
                        .hostMemoryTypeIndex,
                    getFeatures());

            std::vector<VkQueueFamilyProperties> queueFamilyProperties;
            uint32_t queueFamilyPropCount = 0;
            vk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyPropCount,
                                                         nullptr);
            queueFamilyProperties.resize((size_t)queueFamilyPropCount);
            vk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyPropCount,
                                                         queueFamilyProperties.data());

            physdevInfo.queuePropertiesHelper =
                std::make_unique<EmulatedPhysicalDeviceQueueProperties>(queueFamilyProperties,
                                                                        getFeatures());

            instanceInfo.boxedPhysicalDevices.push_back(
                new_boxed_VkPhysicalDevice(physicalDevice, vk));
        }

        return VK_SUCCESS;
    }

    VkResult on_vkEnumeratePhysicalDevices(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                           Boxed<VkInstance> boxed_instance,
                                           uint32_t* pPhysicalDeviceCount,
                                           VkPhysicalDevice* pPhysicalDevices) {
        auto instance = unbox_VkInstance(boxed_instance);
        auto vk = dispatch_VkInstance(boxed_instance);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* instanceInfo = gfxstream::base::find(mInstanceInfo, instance);
        if (!instanceInfo) {
            GFXSTREAM_ERROR("%s: unknown VkInstance %p.", __func__, instance);
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        // The physical devices are owned by the instance: box them on the first
        // call and hand out the same boxed handles afterwards, as Vulkan requires
        // repeated enumeration on the same instance to return the same handles.
        if (instanceInfo->boxedPhysicalDevices.empty()) {
            VkResult res = populatePhysicalDevicesLocked(instance, vk, *instanceInfo);
            if (res != VK_SUCCESS) {
                return res;
            }
        }

        const std::vector<Boxed<VkPhysicalDevice>>& boxedPhysicalDevices =
            instanceInfo->boxedPhysicalDevices;
        const uint32_t availableCount = static_cast<uint32_t>(boxedPhysicalDevices.size());

        if (!pPhysicalDeviceCount) {
            return VK_SUCCESS;
        }

        if (!pPhysicalDevices) {
            *pPhysicalDeviceCount = availableCount;
            return VK_SUCCESS;
        }

        // Standard Vulkan two-call pattern: write at most *pPhysicalDeviceCount
        // handles, report how many were actually written, and return
        // VK_INCOMPLETE if the array was too small. The decoder writes exactly
        // *pPhysicalDeviceCount handles back to the guest, so it must match the
        // number copied here.
        const uint32_t requestedCount = *pPhysicalDeviceCount;
        const uint32_t writtenCount = std::min(requestedCount, availableCount);
        for (uint32_t i = 0; i < writtenCount; ++i) {
            pPhysicalDevices[i] = boxedPhysicalDevices[i].value();
        }
        *pPhysicalDeviceCount = writtenCount;

        return writtenCount < availableCount ? VK_INCOMPLETE : VK_SUCCESS;
    }

    void on_vkGetPhysicalDeviceFeatures(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                        Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                        VkPhysicalDeviceFeatures* pFeatures) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        vk->vkGetPhysicalDeviceFeatures(physicalDevice, pFeatures);

        pFeatures->textureCompressionETC2 |= enableEmulatedEtc2();
        pFeatures->textureCompressionASTC_LDR |= enableEmulatedAstc();

        if (mDisableSparseBindingSupport && pFeatures->sparseBinding) {
            pFeatures->sparseBinding = VK_FALSE;
            pFeatures->sparseResidencyBuffer = VK_FALSE;
            pFeatures->sparseResidencyImage2D = VK_FALSE;
            pFeatures->sparseResidencyImage3D = VK_FALSE;
            pFeatures->sparseResidency2Samples = VK_FALSE;
            pFeatures->sparseResidency4Samples = VK_FALSE;
            pFeatures->sparseResidency8Samples = VK_FALSE;
            pFeatures->sparseResidency16Samples = VK_FALSE;
            pFeatures->sparseResidencyAliased = VK_FALSE;
        }
    }

    void on_vkGetPhysicalDeviceFeatures2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                         VkPhysicalDeviceFeatures2* pFeatures) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        const bool emulateAstc = needEmulatedAstc(physicalDevice, vk);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physdevInfo) return;

        auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
        if (!instanceInfo) return;

        if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
            physdevInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            vk->vkGetPhysicalDeviceFeatures2(physicalDevice, pFeatures);
        } else if (hasInstanceExtension(physdevInfo->instance,
                                        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            vk->vkGetPhysicalDeviceFeatures2KHR(physicalDevice, pFeatures);
        } else {
            // No instance extension, fake it!!!!
            if (pFeatures->pNext) {
                GFXSTREAM_WARNING(
                        "%s: Warning: Trying to use extension struct in "
                        "VkPhysicalDeviceFeatures2 without having enabled "
                        "the extension!",
                        __func__);
            }
            *pFeatures = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                0,
            };
            vk->vkGetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);
        }

        pFeatures->features.textureCompressionETC2 |= enableEmulatedEtc2();
        pFeatures->features.textureCompressionASTC_LDR |= enableEmulatedAstc();

        VkPhysicalDeviceSamplerYcbcrConversionFeatures* ycbcrFeatures =
            vk_find_struct<VkPhysicalDeviceSamplerYcbcrConversionFeatures>(pFeatures);
        if (ycbcrFeatures != nullptr) {
            ycbcrFeatures->samplerYcbcrConversion |= m_vkEmulation->isYcbcrEmulationEnabled();
        }

        // Disable a set of Vulkan features if BypassVulkanDeviceFeatureOverrides is NOT enabled.
        if (!m_vkEmulation->getFeatures().BypassVulkanDeviceFeatureOverrides.enabled()) {
            VkPhysicalDeviceVulkan11Features* vulkan11Features =
                vk_find_struct<VkPhysicalDeviceVulkan11Features>(pFeatures);
            VkPhysicalDeviceVulkan13Features* vulkan13Features =
                vk_find_struct<VkPhysicalDeviceVulkan13Features>(pFeatures);
            VkPhysicalDeviceVulkan14Features* vulkan14Features =
                vk_find_struct<VkPhysicalDeviceVulkan14Features>(pFeatures);
            VkPhysicalDeviceProtectedMemoryFeatures* protectedMemoryFeatures =
                vk_find_struct<VkPhysicalDeviceProtectedMemoryFeatures>(pFeatures);
            VkPhysicalDevicePipelineProtectedAccessFeatures* pipelineAccessFeatures =
                vk_find_struct<VkPhysicalDevicePipelineProtectedAccessFeatures>(pFeatures);

            if (m_vkEmulation->isShaderFloatControls2Disabled()) {
                vk_util::clearShaderFloatControls2Features(pFeatures);
            }

            if (enableProtectedMemoryEmulation() ) {
                if (protectedMemoryFeatures) {
                    protectedMemoryFeatures->protectedMemory = VK_TRUE;
                }
                if (vulkan11Features) {
                    vulkan11Features->protectedMemory = VK_TRUE;
                }
                if (pipelineAccessFeatures) {
                    pipelineAccessFeatures->pipelineProtectedAccess = VK_TRUE;
                }
                if (vulkan14Features) {
                    vulkan14Features->pipelineProtectedAccess = VK_TRUE;
                }
            } else {
                if (protectedMemoryFeatures) {
                    protectedMemoryFeatures->protectedMemory = VK_FALSE;
                }
                if (vulkan11Features) {
                    vulkan11Features->protectedMemory = VK_FALSE;
                }
                // No need to change pipelineProtectedAccess features as they
                // can be enabled without enabling 'protectedMemory'
            }

            if (m_vkEmulation->getFeatures().VulkanBatchedDescriptorSetUpdate.enabled() &&
                !instanceInfo->hasGuestCapability(
                    VK_GUEST_CAPABILITY_BATCHED_INLINE_UNIFORM_BLOCK_BIT_GOOGLE)) {
                VkPhysicalDeviceInlineUniformBlockFeatures* iubFeatures =
                    vk_find_struct<VkPhysicalDeviceInlineUniformBlockFeatures>(pFeatures);
                if (iubFeatures != nullptr) {
                    iubFeatures->inlineUniformBlock = VK_FALSE;
                }
                if (vulkan13Features != nullptr) {
                    vulkan13Features->inlineUniformBlock = VK_FALSE;
                }
            }
        }

#if defined(__APPLE__)
        // TODO(b/589726678): Emulated VK_EXT_primitive_topology_list_restart on
        // KosmicKrisp causes GPU stalls and progress timeouts (b/586468030).
        if (auto* listRestartFeatures =
                vk_find_struct<VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>(
                    pFeatures)) {
            listRestartFeatures->primitiveTopologyListRestart = VK_FALSE;
            listRestartFeatures->primitiveTopologyPatchListRestart = VK_FALSE;
        }
#endif

        // Gfxstream ASTC emulation only supports ASTC LDR (UNORM/SRGB), not ASTC HDR (SFLOAT).
        // Because LDR and HDR ASTC formats share format compatibility classes, exposing native
        // ASTC HDR while emulating ASTC LDR allows guests to create SFLOAT image views on emulated
        // LDR images, which cannot be backed by the decompressed/RGBA32Uint host images. Hide ASTC
        // HDR regardless of BypassVulkanDeviceFeatureOverrides.
        if (emulateAstc) {
            if (auto* astcHdrFeatures =
                    vk_find_struct<VkPhysicalDeviceTextureCompressionASTCHDRFeatures>(pFeatures)) {
                astcHdrFeatures->textureCompressionASTC_HDR = VK_FALSE;
            }
            if (auto* vulkan13Features =
                    vk_find_struct<VkPhysicalDeviceVulkan13Features>(pFeatures)) {
                vulkan13Features->textureCompressionASTC_HDR = VK_FALSE;
            }
        }

        // Host image copies need the guest to send the memory referenced by pHostPointer in
        // VkHostPointerResolveGOOGLE. Older guests send guest addresses instead, so hide the
        // feature from them regardless of BypassVulkanDeviceFeatureOverrides.
        if (!instanceInfo->hasGuestCapability(
                VK_GUEST_CAPABILITY_HOST_POINTER_RESOLVE_BIT_GOOGLE)) {
            VkPhysicalDeviceHostImageCopyFeatures* hostImageCopyFeatures =
                vk_find_struct<VkPhysicalDeviceHostImageCopyFeatures>(pFeatures);
            if (hostImageCopyFeatures != nullptr) {
                hostImageCopyFeatures->hostImageCopy = VK_FALSE;
            }
            VkPhysicalDeviceVulkan14Features* vulkan14Features =
                vk_find_struct<VkPhysicalDeviceVulkan14Features>(pFeatures);
            if (vulkan14Features != nullptr) {
                vulkan14Features->hostImageCopy = VK_FALSE;
            }
        }

        if (mDisableSparseBindingSupport && pFeatures->features.sparseBinding) {
            pFeatures->features.sparseBinding = VK_FALSE;
            pFeatures->features.sparseResidencyBuffer = VK_FALSE;
            pFeatures->features.sparseResidencyImage2D = VK_FALSE;
            pFeatures->features.sparseResidencyImage3D = VK_FALSE;
            pFeatures->features.sparseResidency2Samples = VK_FALSE;
            pFeatures->features.sparseResidency4Samples = VK_FALSE;
            pFeatures->features.sparseResidency8Samples = VK_FALSE;
            pFeatures->features.sparseResidency16Samples = VK_FALSE;
            pFeatures->features.sparseResidencyAliased = VK_FALSE;
        }
    }

    VkResult on_vkGetPhysicalDeviceImageFormatProperties(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice, VkFormat format, VkImageType type,
        VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags,
        VkImageFormatProperties* pImageFormatProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        VkResult checkRes = CheckImageFormatPropertiesForUnsupportedExtensions(
            vk, physicalDevice, format, tiling, usage, flags, pImageFormatProperties);
        if (checkRes != VK_SUCCESS) {
            return checkRes;
        }
        const bool emulatedTexture = isEmulatedCompressedTexture(format, physicalDevice, vk);
        if (emulatedTexture) {
            if (!supportEmulatedCompressedImageFormatProperty(format, type, tiling, usage, flags)) {
                memset(pImageFormatProperties, 0, sizeof(VkImageFormatProperties));
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            flags &= ~VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
            flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            format = CompressedImageInfo::getCompressedMipmapsFormat(format);
        }

        VkResult res = vk->vkGetPhysicalDeviceImageFormatProperties(
            physicalDevice, format, type, tiling, usage, flags, pImageFormatProperties);
        if (res != VK_SUCCESS) {
            return res;
        }
        if (emulatedTexture) {
            maskImageFormatPropertiesForEmulatedTextures(pImageFormatProperties);
        }
        return res;
    }

    VkResult on_vkGetPhysicalDeviceImageFormatProperties2(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
        VkImageFormatProperties2* pImageFormatProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        VkPhysicalDeviceImageFormatInfo2 imageFormatInfo;
        VkFormat format = pImageFormatInfo->format;
        VkResult checkRes = CheckImageFormatPropertiesForUnsupportedExtensions(
            vk, physicalDevice, format, pImageFormatInfo->tiling, pImageFormatInfo->usage,
            pImageFormatInfo->flags, &pImageFormatProperties->imageFormatProperties);
        if (checkRes != VK_SUCCESS) {
            return checkRes;
        }
        const bool emulatedTexture = isEmulatedCompressedTexture(format, physicalDevice, vk);
        if (emulatedTexture) {
            if (!supportEmulatedCompressedImageFormatProperty(
                    pImageFormatInfo->format, pImageFormatInfo->type, pImageFormatInfo->tiling,
                    pImageFormatInfo->usage, pImageFormatInfo->flags)) {
                memset(&pImageFormatProperties->imageFormatProperties, 0,
                       sizeof(VkImageFormatProperties));
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            imageFormatInfo = *pImageFormatInfo;
            pImageFormatInfo = &imageFormatInfo;
            imageFormatInfo.flags &= ~VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
            imageFormatInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            imageFormatInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            imageFormatInfo.format = CompressedImageInfo::getCompressedMipmapsFormat(format);
        }

        auto* extImageFormatInfo =
            vk_find_struct<VkPhysicalDeviceExternalImageFormatInfo>(pImageFormatInfo);

        const bool useFormatDmaBuf = usesPerFormatDmaBufFallback(pImageFormatInfo->format);
        bool queriedFormatDmaBuf = false;
        if (extImageFormatInfo) {
            auto* mutExtImageFormatInfo =
                const_cast<VkPhysicalDeviceExternalImageFormatInfo*>(extImageFormatInfo);
            mutExtImageFormatInfo->handleType =
                static_cast<VkExternalMemoryHandleTypeFlagBits>(
                    m_vkEmulation->transformExternalMemoryHandleTypeFlags_tohost(
                        mutExtImageFormatInfo->handleType));
            if (useFormatDmaBuf &&
                (mutExtImageFormatInfo->handleType ==
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ||
                 mutExtImageFormatInfo->handleType ==
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID)) {
                mutExtImageFormatInfo->handleType =
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                queriedFormatDmaBuf = true;
            } else if (mutExtImageFormatInfo->handleType ==
                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
                mutExtImageFormatInfo->handleType =
                    m_vkEmulation->getDefaultExternalMemoryHandleType();
            }

            if (mutExtImageFormatInfo->handleType &
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) {
                std::unique_ptr<VkImageCreateInfo> colorBufferVkImageCi =
                    m_vkEmulation->generateColorBufferVkImageCreateInfo(
                        pImageFormatInfo->format, 1, 1, pImageFormatInfo->tiling, 1);
                if (!colorBufferVkImageCi) {
                    return VK_ERROR_FORMAT_NOT_SUPPORTED;
                }
                if (pImageFormatInfo != &imageFormatInfo) {
                    imageFormatInfo = *pImageFormatInfo;
                    pImageFormatInfo = &imageFormatInfo;
                }
                imageFormatInfo.format = colorBufferVkImageCi->format;
                imageFormatInfo.flags |= colorBufferVkImageCi->flags;
                imageFormatInfo.usage |= colorBufferVkImageCi->usage;
            }
        }
        VkResult res = VK_ERROR_INITIALIZATION_FAILED;
        bool useCore11 = false;
        bool useKhr = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
            if (!physdevInfo) {
                return res;
            }

            auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
            if (!instanceInfo) {
                return res;
            }

            useCore11 = instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
                        physdevInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0);
            useKhr = !useCore11 &&
                     hasInstanceExtension(physdevInfo->instance,
                                          VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        }

        if (useCore11) {
            res = vk->vkGetPhysicalDeviceImageFormatProperties2(physicalDevice, pImageFormatInfo,
                                                                pImageFormatProperties);
        } else if (useKhr) {
            res = vk->vkGetPhysicalDeviceImageFormatProperties2KHR(physicalDevice, pImageFormatInfo,
                                                                   pImageFormatProperties);
        } else {
            // No instance extension, fake it!!!!
            if (pImageFormatProperties->pNext) {
                GFXSTREAM_WARNING(
                        "%s: Warning: Trying to use extension struct in "
                        "VkPhysicalDeviceFeatures2 without having enabled "
                        "the extension!",
                        __func__);
            }
            *pImageFormatProperties = {
                VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                0,
            };
            res = vk->vkGetPhysicalDeviceImageFormatProperties(
                physicalDevice, pImageFormatInfo->format, pImageFormatInfo->type,
                pImageFormatInfo->tiling, pImageFormatInfo->usage, pImageFormatInfo->flags,
                &pImageFormatProperties->imageFormatProperties);
        }
        auto* outExtProps =
            vk_find_struct<VkExternalImageFormatProperties>(pImageFormatProperties);
        auto hasDmaBufExtProps = [&]() {
            if (!outExtProps) {
                return true;
            }
            const auto& extMemProps = outExtProps->externalMemoryProperties;
            return (extMemProps.compatibleHandleTypes &
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) != 0 &&
                   (extMemProps.externalMemoryFeatures &
                    (VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                     VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) != 0;
        };
        const bool needsDmaBufFallback =
            queriedFormatDmaBuf && (res != VK_SUCCESS || !hasDmaBufExtProps());
        if (needsDmaBufFallback && pImageFormatInfo->type == VK_IMAGE_TYPE_2D &&
            (useCore11 || useKhr)) {
            if (res == VK_SUCCESS) {
                res = VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            auto tryDmaBufFallback = [&](const VkPhysicalDeviceImageFormatInfo2& fmtInfo) {
                VkResult probeRes =
                    useCore11
                        ? vk->vkGetPhysicalDeviceImageFormatProperties2(physicalDevice, &fmtInfo,
                                                                        pImageFormatProperties)
                        : vk->vkGetPhysicalDeviceImageFormatProperties2KHR(
                              physicalDevice, &fmtInfo, pImageFormatProperties);
                return probeRes == VK_SUCCESS && hasDmaBufExtProps();
            };

            const auto preferredFallbackTiling =
                m_vkEmulation
                    ? m_vkEmulation->getDmaBufFallbackTilingForFormat(pImageFormatInfo->format)
                    : std::nullopt;
            if (pImageFormatInfo->tiling == VK_IMAGE_TILING_OPTIMAL &&
                preferredFallbackTiling == VK_IMAGE_TILING_LINEAR) {
                VkPhysicalDeviceExternalImageFormatInfo dmabufExtInfo = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                    .pNext = nullptr,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                };
                VkPhysicalDeviceImageFormatInfo2 linearFmtInfo = *pImageFormatInfo;
                linearFmtInfo.pNext = &dmabufExtInfo;
                linearFmtInfo.tiling = VK_IMAGE_TILING_LINEAR;
                linearFmtInfo.flags &=
                    ~static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
                if (tryDmaBufFallback(linearFmtInfo)) {
                    res = VK_SUCCESS;
                }
            }

            if (res != VK_SUCCESS && m_vkEmulation && m_vkEmulation->supportsDrmFormatModifier() &&
                pImageFormatInfo->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                    .pNext = nullptr,
                    .drmFormatModifier =
                        LinearDrmFormatModifierImageCreatePlan::kDrmFormatModLinear,
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                };
                VkPhysicalDeviceExternalImageFormatInfo dmabufExtInfo = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                    .pNext = &drmModInfo,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                };
                VkPhysicalDeviceImageFormatInfo2 modFmtInfo = *pImageFormatInfo;
                modFmtInfo.pNext = &dmabufExtInfo;
                modFmtInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                modFmtInfo.flags &=
                    ~static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
                if (tryDmaBufFallback(modFmtInfo)) {
                    res = VK_SUCCESS;
                }
            }
        } else if (needsDmaBufFallback && res == VK_SUCCESS) {
            res = VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        if (res != VK_SUCCESS) {
            return res;
        }

        VkExternalImageFormatProperties* extImageFormatProps =
            vk_find_struct<VkExternalImageFormatProperties>(pImageFormatProperties);

        // Only allow dedicated allocations for external images.
        if (extImageFormatInfo && extImageFormatProps) {
            extImageFormatProps->externalMemoryProperties.externalMemoryFeatures |=
                VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT;
            if (queriedFormatDmaBuf) {
                extImageFormatProps->externalMemoryProperties.externalMemoryFeatures |=
                    VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
                extImageFormatProps->externalMemoryProperties.exportFromImportedHandleTypes |=
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                extImageFormatProps->externalMemoryProperties.compatibleHandleTypes |=
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            }
        }

        if (emulatedTexture) {
            maskImageFormatPropertiesForEmulatedTextures(
                &pImageFormatProperties->imageFormatProperties);
        }

        return res;
    }

    void on_vkGetPhysicalDeviceFormatProperties(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle,
                                                Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                                VkFormat format,
                                                VkFormatProperties* pFormatProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        getPhysicalDeviceFormatPropertiesCore<VkFormatProperties>(
            [vk](VkPhysicalDevice physicalDevice, VkFormat format,
                 VkFormatProperties* pFormatProperties) {
                vk->vkGetPhysicalDeviceFormatProperties(physicalDevice, format, pFormatProperties);
            },
            vk, physicalDevice, format, pFormatProperties);
    }

    void on_vkGetPhysicalDeviceFormatProperties2(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle,
                                                 Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                                 VkFormat format,
                                                 VkFormatProperties2* pFormatProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        enum class WhichFunc {
            kGetPhysicalDeviceFormatProperties,
            kGetPhysicalDeviceFormatProperties2,
            kGetPhysicalDeviceFormatProperties2KHR,
        };

        auto func = WhichFunc::kGetPhysicalDeviceFormatProperties2KHR;

        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
            if (!physdevInfo) return;

            auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
            if (!instanceInfo) return;

            if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
                physdevInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
                func = WhichFunc::kGetPhysicalDeviceFormatProperties2;
            } else if (hasInstanceExtension(
                           physdevInfo->instance, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
                func = WhichFunc::kGetPhysicalDeviceFormatProperties2KHR;
            }
        }

        switch (func) {
            case WhichFunc::kGetPhysicalDeviceFormatProperties2: {
                getPhysicalDeviceFormatPropertiesCore<VkFormatProperties2>(
                    [vk](VkPhysicalDevice physicalDevice, VkFormat format,
                         VkFormatProperties2* pFormatProperties) {
                        vk->vkGetPhysicalDeviceFormatProperties2(physicalDevice, format,
                                                                 pFormatProperties);
                    },
                    vk, physicalDevice, format, pFormatProperties);
                break;
            }
            case WhichFunc::kGetPhysicalDeviceFormatProperties2KHR: {
                getPhysicalDeviceFormatPropertiesCore<VkFormatProperties2>(
                    [vk](VkPhysicalDevice physicalDevice, VkFormat format,
                         VkFormatProperties2* pFormatProperties) {
                        vk->vkGetPhysicalDeviceFormatProperties2KHR(physicalDevice, format,
                                                                    pFormatProperties);
                    },
                    vk, physicalDevice, format, pFormatProperties);
                break;
            }
            case WhichFunc::kGetPhysicalDeviceFormatProperties: {
                // No instance extension, fake it!!!!
                if (pFormatProperties->pNext) {
                    GFXSTREAM_WARNING(
                            "%s: Warning: Trying to use extension struct in "
                            "vkGetPhysicalDeviceFormatProperties2 without having "
                            "enabled the extension!",
                            __func__);
                }
                pFormatProperties->sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
                getPhysicalDeviceFormatPropertiesCore<VkFormatProperties>(
                    [vk](VkPhysicalDevice physicalDevice, VkFormat format,
                         VkFormatProperties* pFormatProperties) {
                        vk->vkGetPhysicalDeviceFormatProperties(physicalDevice, format,
                                                                pFormatProperties);
                    },
                    vk, physicalDevice, format, &pFormatProperties->formatProperties);
                break;
            }
        }
    }

    void on_vkGetPhysicalDeviceProperties(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                          VkPhysicalDeviceProperties* pProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        vk->vkGetPhysicalDeviceProperties(physicalDevice, pProperties);

        m_vkEmulation->applyApiVersionLimits(pProperties->apiVersion);
    }

    void on_vkGetPhysicalDeviceProperties2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                           Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                           VkPhysicalDeviceProperties2* pProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physdevInfo) return;

        auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
        if (!instanceInfo) return;

        if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
            physdevInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            vk->vkGetPhysicalDeviceProperties2(physicalDevice, pProperties);
        } else if (hasInstanceExtension(physdevInfo->instance,
                                        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            vk->vkGetPhysicalDeviceProperties2KHR(physicalDevice, pProperties);
        } else {
            // No instance extension, fake it!!!!
            if (pProperties->pNext) {
                GFXSTREAM_WARNING(
                        "%s: Warning: Trying to use extension struct in "
                        "VkPhysicalDeviceProperties2 without having enabled "
                        "the extension!",
                        __func__);
            }
            *pProperties = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                0,
            };
            vk->vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
        }

        if (enableProtectedMemoryEmulation()) {
            VkPhysicalDeviceProtectedMemoryProperties* protectedMemoryProperties =
                vk_find_struct<VkPhysicalDeviceProtectedMemoryProperties>(pProperties);
            if (protectedMemoryProperties) {
                // Unprotected accesses will not result in device lost, it's already emulated
                protectedMemoryProperties->protectedNoFault = VK_TRUE;
            }
        }

        m_vkEmulation->applyApiVersionLimits(pProperties->properties.apiVersion);
    }

    void on_vkGetPhysicalDeviceQueueFamilyProperties(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice, uint32_t* pQueueFamilyPropertyCount,
        VkQueueFamilyProperties* pQueueFamilyProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);

        std::lock_guard<std::mutex> lock(mMutex);

        const PhysicalDeviceInfo* physicalDeviceInfo =
            gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physicalDeviceInfo || !physicalDeviceInfo->queuePropertiesHelper) {
            GFXSTREAM_ERROR("Failed to find physical device info.");
            return;
        }

        // Use queuePropertiesHelper to accommodate for any property overrides/emulation
        const auto& properties =
            physicalDeviceInfo->queuePropertiesHelper->getQueueFamilyProperties();
        if (pQueueFamilyProperties) {
            // Count is given by the client to define amount of space available
            *pQueueFamilyPropertyCount =
                std::min((uint32_t)properties.size(), *pQueueFamilyPropertyCount);
            for (uint32_t i = 0; i < *pQueueFamilyPropertyCount; i++) {
                pQueueFamilyProperties[i] = properties[i];
            }
        } else {
            *pQueueFamilyPropertyCount = (uint32_t)properties.size();
        }
    }

    void on_vkGetPhysicalDeviceQueueFamilyProperties2(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice, uint32_t* pQueueFamilyPropertyCount,
        VkQueueFamilyProperties2* pQueueFamilyProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        std::lock_guard<std::mutex> lock(mMutex);

        const PhysicalDeviceInfo* physicalDeviceInfo =
            gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physicalDeviceInfo || !physicalDeviceInfo->queuePropertiesHelper) {
            GFXSTREAM_ERROR("Failed to find physical device info.");
            return;
        }

        const InstanceInfo* instanceInfo =
            gfxstream::base::find(mInstanceInfo, physicalDeviceInfo->instance);
        if (!instanceInfo) {
            GFXSTREAM_ERROR("Failed to find instance info.");
            return;
        }

        if (pQueueFamilyProperties && pQueueFamilyProperties->pNext) {
            // We need to call the driver version to fill in any pNext values
            if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
                physicalDeviceInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
                vk->vkGetPhysicalDeviceQueueFamilyProperties2) {
                vk->vkGetPhysicalDeviceQueueFamilyProperties2(
                    physicalDevice, pQueueFamilyPropertyCount, pQueueFamilyProperties);
            } else if (hasInstanceExtension(
                           physicalDeviceInfo->instance,
                           VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) &&
                       vk->vkGetPhysicalDeviceQueueFamilyProperties2KHR) {
                vk->vkGetPhysicalDeviceQueueFamilyProperties2KHR(
                    physicalDevice, pQueueFamilyPropertyCount, pQueueFamilyProperties);
            }
        }

        // Use queuePropertiesHelper to accommodate for any property overrides/emulation
        const auto& properties =
            physicalDeviceInfo->queuePropertiesHelper->getQueueFamilyProperties();
        if (pQueueFamilyProperties) {
            // Count is given by the client to define amount of space available
            *pQueueFamilyPropertyCount =
                std::min((uint32_t)properties.size(), *pQueueFamilyPropertyCount);
            for (uint32_t i = 0; i < *pQueueFamilyPropertyCount; i++) {
                pQueueFamilyProperties[i].queueFamilyProperties = properties[i];
            }
        } else {
            *pQueueFamilyPropertyCount = (uint32_t)properties.size();
        }
    }

    void on_vkGetPhysicalDeviceMemoryProperties(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_ERROR("Failed to find physical device info.");
            return;
        }

        auto& physicalDeviceMemoryHelper = physicalDeviceInfo->memoryPropertiesHelper;
        *pMemoryProperties = physicalDeviceMemoryHelper->getGuestMemoryProperties();
    }

    void on_vkGetPhysicalDeviceMemoryProperties2(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physicalDeviceInfo) return;

        auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physicalDeviceInfo->instance);
        if (!instanceInfo) return;

        if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
            physicalDeviceInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            vk->vkGetPhysicalDeviceMemoryProperties2(physicalDevice, pMemoryProperties);
        } else if (hasInstanceExtension(physicalDeviceInfo->instance,
                                        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            vk->vkGetPhysicalDeviceMemoryProperties2KHR(physicalDevice, pMemoryProperties);
        } else {
            // No instance extension, fake it!!!!
            if (pMemoryProperties->pNext) {
                GFXSTREAM_WARNING(
                        "%s: Warning: Trying to use extension struct in "
                        "VkPhysicalDeviceMemoryProperties2 without having enabled "
                        "the extension!",
                        __func__);
            }
            *pMemoryProperties = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
                0,
            };
        }

        auto& physicalDeviceMemoryHelper = physicalDeviceInfo->memoryPropertiesHelper;
        pMemoryProperties->memoryProperties =
            physicalDeviceMemoryHelper->getGuestMemoryProperties();

        physicalDeviceMemoryHelper->clampMemoryBudgetToGuestHeapSizes(
            vk_find_struct<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(pMemoryProperties));
    }

    bool physicalDeviceHasGuestCapability(VkPhysicalDevice physicalDevice,
                                          VkGuestCapabilityFlagBitsGOOGLE capability) {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
        if (!physdevInfo) return false;
        const auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
        return instanceInfo && instanceInfo->hasGuestCapability(capability);
    }

    VkResult on_vkEnumerateDeviceExtensionProperties(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle,
                                                     Boxed<VkPhysicalDevice> boxed_physicalDevice,
                                                     const char* pLayerName,
                                                     uint32_t* pPropertyCount,
                                                     VkExtensionProperties* pProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        // Start with host extensions:
        std::vector<VkExtensionProperties> properties;
        VkResult result =
            enumerateDeviceExtensionProperties(vk, physicalDevice, pLayerName, properties);
        if (result != VK_SUCCESS) {
            GFXSTREAM_ERROR("Failed to query host device extensions.");
            return result;
        }

        // Remove all extensions that are not supported by the host codegen to prevent
        // guest to host compatibility issues:
        std::unordered_set<std::string> allowedDeviceExtensions =
            GetDeviceExtensionsSupportedByCodegen();

        // In AndroidAHB mode, guest dmabufs are backed by AHardwareBuffers whose layout is
        // chosen by gralloc, so native DRM format modifiers can't be honored. Hide the
        // extension so the guest falls back to its DRM_FORMAT_MOD_LINEAR emulation.
        if (m_vkEmulation->getExternalMemoryMode() == ExternalMemory::Mode::AndroidAHB) {
            allowedDeviceExtensions.erase(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        }

        if (m_vkEmulation->isShaderFloatControls2Disabled()) {
            allowedDeviceExtensions.erase(VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME);
        }

#if defined(__APPLE__)
        // TODO(b/589726678): Emulated VK_EXT_primitive_topology_list_restart on
        // KosmicKrisp causes GPU stalls and progress timeouts (b/586468030).
        allowedDeviceExtensions.erase(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
#endif

        // Gfxstream ASTC emulation only supports ASTC LDR, not ASTC HDR. Hide the ASTC HDR
        // extension when ASTC LDR is emulated so guests do not mix native HDR views with emulated
        // LDR images.
        if (needEmulatedAstc(physicalDevice, vk)) {
            allowedDeviceExtensions.erase(VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME);
        }

        properties.erase(
            std::remove_if(properties.begin(), properties.end(),
                           [&](const VkExtensionProperties& extension) {
                               return allowedDeviceExtensions.find(extension.extensionName) ==
                                      allowedDeviceExtensions.end();
                           }),
            properties.end());

        // Host image copies are not supported for guests that do not resolve pHostPointer, see
        // on_vkGetPhysicalDeviceFeatures2().
        if (!physicalDeviceHasGuestCapability(
                physicalDevice, VK_GUEST_CAPABILITY_HOST_POINTER_RESOLVE_BIT_GOOGLE)) {
            properties.erase(
                std::remove_if(properties.begin(), properties.end(),
                               [](const VkExtensionProperties& extension) {
                                   return strcmp(extension.extensionName,
                                                 VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME) == 0;
                               }),
                properties.end());
        }

        // In AndroidAHB mode, guest dmabufs are backed by AHardwareBuffers whose layout is
        // chosen by gralloc, so native DRM format modifiers can't be honored. Hide the
        // extension so the guest falls back to its DRM_FORMAT_MOD_LINEAR emulation.
        if (m_vkEmulation->getExternalMemoryMode() == ExternalMemory::Mode::AndroidAHB) {
            properties.erase(
                std::remove_if(properties.begin(), properties.end(),
                               [](const VkExtensionProperties& extension) {
                                   return strcmp(extension.extensionName,
                                                 VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ==
                                          0;
                               }),
                properties.end());
        }

        // Add in emulated extensions:

#if defined(_WIN32)
        // Temporary fix to get old system images working with lavapipe
        // TODO(b/409769371): remove this once system images updated or win32 extension is supported
        const bool advertiseHostAllocAsWin32 =
            (m_vkEmulation->getExternalMemoryMode() == ExternalMemory::Mode::HostAllocation);
#endif

        // If MoltenVK is supported on host, we need to ensure that we include
        // VK_MVK_moltenvk extension in returned properties.
#if defined(__APPLE__) && defined(VK_MVK_moltenvk)
        // Guest will check for VK_MVK_moltenvk extension for enabling AHB support
        if ((m_vkEmulation->getExternalMemoryMode() == ExternalMemory::Mode::Metal) &&
            !hasDeviceExtension(properties, VK_MVK_MOLTENVK_EXTENSION_NAME)) {
            // TODO(b/433496880): make sure any relevant guest image will check external memory
            // metal instead
            VkExtensionProperties mvk_props;
            strncpy(mvk_props.extensionName, VK_MVK_MOLTENVK_EXTENSION_NAME,
                    sizeof(mvk_props.extensionName));
            mvk_props.specVersion = VK_MVK_MOLTENVK_SPEC_VERSION;
            properties.push_back(mvk_props);
        }
#endif

        if (m_vkEmulation->isYcbcrEmulationEnabled() &&
            !hasDeviceExtension(properties, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME)) {
            VkExtensionProperties ycbcr_props;
            strncpy(ycbcr_props.extensionName, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
                    sizeof(ycbcr_props.extensionName));
            ycbcr_props.specVersion = VK_KHR_SAMPLER_YCBCR_CONVERSION_SPEC_VERSION;
            properties.push_back(ycbcr_props);
        }

#if defined(_WIN32)
        if (advertiseHostAllocAsWin32) {
            // Add "VK_KHR_external_memory_win32" to the list, which will be checked by the
            // guest to enable VK_ANDROID_external_memory_android_hardware_buffer support.
            GFXSTREAM_DEBUG("%s: adding '%s', to get external memory support on the guest",
                            __func__, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
            VkExtensionProperties ext_win32_props;
            strncpy(ext_win32_props.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                    sizeof(ext_win32_props.extensionName));
            ext_win32_props.specVersion = VK_KHR_EXTERNAL_MEMORY_WIN32_SPEC_VERSION;
            properties.push_back(ext_win32_props);
        }
#endif

        if (enableProtectedMemoryEmulation()) {
            if (!hasDeviceExtension(properties, VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME)) {
                // Enable VK_EXT_pipeline_protected_access extension support
                VkExtensionProperties protected_access_props;
                strncpy(protected_access_props.extensionName,
                        VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME,
                        sizeof(protected_access_props.extensionName));
                protected_access_props.specVersion = VK_EXT_PIPELINE_PROTECTED_ACCESS_SPEC_VERSION;
                properties.push_back(protected_access_props);
            }
        }

        if (pProperties == nullptr) {
            *pPropertyCount = properties.size();
        } else {
            // return number of structures actually written to pProperties.
            *pPropertyCount = std::min((uint32_t)properties.size(), *pPropertyCount);
            memcpy(pProperties, properties.data(), *pPropertyCount * sizeof(VkExtensionProperties));
        }
        return *pPropertyCount < properties.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    VkResult on_vkCreateDevice(gfxstream::base::BumpPool* pool,
                               VkSnapshotApiCallHandle apiCallHandle,
                               Boxed<VkPhysicalDevice> boxed_physicalDevice,
                               const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
                               VkDevice* pDevice) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);

        if (m_vkEmulation->isShaderFloatControls2Disabled()) {
            VkResult validationRes = vk_util::validateShaderFloatControls2CreateInfo(pCreateInfo);
            if (validationRes != VK_SUCCESS) {
                return validationRes;
            }
        }

        std::vector<const char*> updatedDeviceExtensions =
            filteredDeviceExtensionNames(vk, physicalDevice, pCreateInfo->enabledExtensionCount,
                                         pCreateInfo->ppEnabledExtensionNames);

        m_vkEmulation->getDeviceLostHelper().addNeededDeviceExtensions(&updatedDeviceExtensions);

        uint32_t supportedFenceHandleTypes = 0;
        uint32_t supportedBinarySemaphoreHandleTypes = 0;
        // Run the underlying API call, filtering extensions and features.

        VkDeviceCreateInfo createInfoFiltered;
        deepcopy_VkDeviceCreateInfo(pool, VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, pCreateInfo,
                                      &createInfoFiltered);

        // According to the spec, it seems that the application can use compressed texture formats
        // without enabling the feature when creating the VkDevice, as long as
        // vkGetPhysicalDeviceFormatProperties and vkGetPhysicalDeviceImageFormatProperties reports
        // support: to query for additional properties, or if the feature is not enabled,
        // vkGetPhysicalDeviceFormatProperties and vkGetPhysicalDeviceImageFormatProperties can be
        // used to check for supported properties of individual formats as normal.
        const bool emulateTextureEtc2 = needEmulatedEtc2(physicalDevice, vk);
        const bool emulateTextureAstc = needEmulatedAstc(physicalDevice, vk);
        const bool emulateProtectedMemory = needEmulatedProtectedMemory(physicalDevice, vk);
        VkPhysicalDeviceFeatures featuresFiltered;
        std::vector<VkPhysicalDeviceFeatures*> featuresToFilter;

        if (pCreateInfo->pEnabledFeatures) {
            featuresFiltered = *pCreateInfo->pEnabledFeatures;
            createInfoFiltered.pEnabledFeatures = &featuresFiltered;
            featuresToFilter.emplace_back(&featuresFiltered);
        }

        // TODO(b/378686769): Force enable private data feature when available to
        //  mitigate the issues with duplicated vulkan handles. This should be
        //  removed once the issue is properly fixed.
        VkPhysicalDevicePrivateDataFeatures forceEnablePrivateData = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES,
            nullptr,
            VK_TRUE,
        };
        if (m_vkEmulation->supportsPrivateData()) {
            VkPhysicalDevicePrivateDataFeatures* privateDataFeatures =
                vk_find_struct<VkPhysicalDevicePrivateDataFeatures>(&createInfoFiltered);
            if (privateDataFeatures != nullptr) {
                privateDataFeatures->privateData = VK_TRUE;
            } else {
                VkPhysicalDeviceVulkan13Features* vkPhysicalDeviceVulkan13Features =
                    vk_find_struct<VkPhysicalDeviceVulkan13Features>(&createInfoFiltered);
                if (vkPhysicalDeviceVulkan13Features == nullptr) {
                    // Insert into device create info chain
                    forceEnablePrivateData.pNext = const_cast<void*>(createInfoFiltered.pNext);
                    createInfoFiltered.pNext = &forceEnablePrivateData;
                    privateDataFeatures = &forceEnablePrivateData;
                } else {
                    // Attempted to add VkPhysicalDevicePrivateDataFeatures but
                    // VkPhysicalDeviceVulkan13Features is already present which will result in
                    // a spec violation
                    vkPhysicalDeviceVulkan13Features->privateData = VK_TRUE;
                }
            }
        }

#if defined(__ANDROID__)
        updatedDeviceExtensions.push_back("VK_ANDROID_external_memory_android_hardware_buffer");
#endif

        const auto r2features = m_vkEmulation->getRobustness2Features();
        const bool forceEnableRobustness =
            r2features &&
            (vk_find_struct<VkPhysicalDeviceRobustness2FeaturesEXT>(&createInfoFiltered) == nullptr);
        VkPhysicalDeviceRobustness2FeaturesEXT modifiedRobustness2features;
        if (forceEnableRobustness) {
            GFXSTREAM_VERBOSE("Force-enabling VK_EXT_robustness2 on device creation.");
            updatedDeviceExtensions.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
            modifiedRobustness2features = *r2features;
            modifiedRobustness2features.pNext = const_cast<void*>(createInfoFiltered.pNext);
            createInfoFiltered.pNext = &modifiedRobustness2features;
        }

        if (VkPhysicalDeviceFeatures2* features2 =
                vk_find_struct<VkPhysicalDeviceFeatures2>(&createInfoFiltered)) {
            featuresToFilter.emplace_back(&features2->features);
        }

        // Handle protected memory related features
        {
            // b/329845987, protected memory is not supported on emulators.
            // We override feature information to mark as unsupported and need to return correct
            // error code here even if the feature is supported by the underlying driver.
            VkPhysicalDeviceProtectedMemoryFeatures* protectedMemoryFeatures =
                vk_find_struct<VkPhysicalDeviceProtectedMemoryFeatures>(&createInfoFiltered);
            bool protectedMemoryFeatureRequested = false;
            if (protectedMemoryFeatures != nullptr && protectedMemoryFeatures->protectedMemory) {
                protectedMemoryFeatureRequested = true;
            }

            VkPhysicalDeviceVulkan11Features* vulkan11Features =
                vk_find_struct<VkPhysicalDeviceVulkan11Features>(&createInfoFiltered);
            if (vulkan11Features != nullptr && vulkan11Features->protectedMemory) {
                protectedMemoryFeatureRequested = true;
            }

            bool pipelineProtectedAccessFeatureRequested = false;
            VkPhysicalDevicePipelineProtectedAccessFeatures* pipelineAccessFeatures =
                vk_find_struct<VkPhysicalDevicePipelineProtectedAccessFeatures>(&createInfoFiltered);
            if (pipelineAccessFeatures && pipelineAccessFeatures->pipelineProtectedAccess) {
                pipelineProtectedAccessFeatureRequested = true;
            }

            if (emulateProtectedMemory) {
                // Features are emulated, disable related bits before calling the underlying driver
                if (protectedMemoryFeatures != nullptr &&
                    protectedMemoryFeatures->protectedMemory) {
                    protectedMemoryFeatures->protectedMemory = false;
                }
                if (vulkan11Features != nullptr && vulkan11Features->protectedMemory) {
                    vulkan11Features->protectedMemory = false;
                }

                if (pipelineProtectedAccessFeatureRequested) {
                    pipelineAccessFeatures->pipelineProtectedAccess = false;
                }
            } else if (protectedMemoryFeatureRequested) {
                // This may be hit by the CTS in create_device_unsupported_features tests.
                // We log the behavior, to identify cases as some system apps may still try creating
                // protected memory devices without checking the feature support.
                GFXSTREAM_INFO("%s: Unsupported protected memory feature is requested!", __func__);
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }

            // Always clear protected memory bits when passing the call to the host driver
            for (uint32_t i = 0; i < createInfoFiltered.queueCreateInfoCount; i++) {
                (const_cast<VkDeviceQueueCreateInfo*>(createInfoFiltered.pQueueCreateInfos))[i]
                    .flags &= ~VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
            }
        }

        // Host image copies are not reported to guests that do not resolve pHostPointer,
        // see on_vkGetPhysicalDeviceFeatures2() and on_vkEnumerateDeviceExtensionProperties().
        if (!physicalDeviceHasGuestCapability(
                physicalDevice, VK_GUEST_CAPABILITY_HOST_POINTER_RESOLVE_BIT_GOOGLE)) {
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
                const char* extName = pCreateInfo->ppEnabledExtensionNames
                                          ? pCreateInfo->ppEnabledExtensionNames[i]
                                          : nullptr;
                if (extName && strcmp(extName, VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME) == 0) {
                    GFXSTREAM_INFO("%s: Unsupported %s extension is requested!", __func__,
                                   VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
                    return VK_ERROR_EXTENSION_NOT_PRESENT;
                }
            }
            const VkPhysicalDeviceHostImageCopyFeatures* hostImageCopyFeatures =
                vk_find_struct<VkPhysicalDeviceHostImageCopyFeatures>(&createInfoFiltered);
            const VkPhysicalDeviceVulkan14Features* vulkan14Features =
                vk_find_struct<VkPhysicalDeviceVulkan14Features>(&createInfoFiltered);
            if ((hostImageCopyFeatures != nullptr && hostImageCopyFeatures->hostImageCopy) ||
                (vulkan14Features != nullptr && vulkan14Features->hostImageCopy)) {
                GFXSTREAM_INFO("%s: Unsupported hostImageCopy feature is requested!", __func__);
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
        }

        if (emulateTextureAstc) {
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
                const char* extName = pCreateInfo->ppEnabledExtensionNames
                                          ? pCreateInfo->ppEnabledExtensionNames[i]
                                          : nullptr;
                if (extName &&
                    strcmp(extName, VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME) == 0) {
                    GFXSTREAM_INFO(
                        "%s: Unsupported %s extension is requested while ASTC is emulated!",
                        __func__, VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME);
                    return VK_ERROR_EXTENSION_NOT_PRESENT;
                }
            }
            const VkPhysicalDeviceTextureCompressionASTCHDRFeatures* astcHdrFeatures =
                vk_find_struct<VkPhysicalDeviceTextureCompressionASTCHDRFeatures>(
                    &createInfoFiltered);
            const VkPhysicalDeviceVulkan13Features* vulkan13Features =
                vk_find_struct<VkPhysicalDeviceVulkan13Features>(&createInfoFiltered);
            if ((astcHdrFeatures != nullptr && astcHdrFeatures->textureCompressionASTC_HDR) ||
                (vulkan13Features != nullptr && vulkan13Features->textureCompressionASTC_HDR)) {
                GFXSTREAM_INFO(
                    "%s: Unsupported textureCompressionASTC_HDR feature is requested while ASTC is "
                    "emulated!",
                    __func__);
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
        }

        VkPhysicalDeviceDiagnosticsConfigFeaturesNV deviceDiagnosticsConfigFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV,
            .diagnosticsConfig = VK_TRUE,
        };
        if (m_vkEmulation->commandBufferCheckpointsEnabled()) {
            deviceDiagnosticsConfigFeatures.pNext = const_cast<void*>(createInfoFiltered.pNext);
            createInfoFiltered.pNext = &deviceDiagnosticsConfigFeatures;
        }

        for (VkPhysicalDeviceFeatures* feature : featuresToFilter) {
            if (emulateTextureEtc2) {
                feature->textureCompressionETC2 = VK_FALSE;
            }
            if (emulateTextureAstc) {
                feature->textureCompressionASTC_LDR = VK_FALSE;
            }

            // vkCreateDevice() - VUID-04000: If robustBufferAccess2 is enabled then
            // robustBufferAccess must be enabled.
            if (forceEnableRobustness && modifiedRobustness2features.robustBufferAccess2) {
                feature->robustBufferAccess = VK_TRUE;
            }

            if (mDisableSparseBindingSupport && feature->sparseBinding) {
                GFXSTREAM_WARNING("Unsupported sparse binding feature is requested.");
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
        }

        if (auto* ycbcrFeatures = vk_find_struct<VkPhysicalDeviceSamplerYcbcrConversionFeatures>(
                &createInfoFiltered)) {
            if (m_vkEmulation->isYcbcrEmulationEnabled() &&
                !m_vkEmulation->supportsSamplerYcbcrConversion()) {
                ycbcrFeatures->samplerYcbcrConversion = VK_FALSE;
            }
        }

        if (auto* swapchainMaintenance1Features =
                vk_find_struct<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT>(
                    &createInfoFiltered)) {
            if (!supportsSwapchainMaintenance1(physicalDevice, vk)) {
                swapchainMaintenance1Features->swapchainMaintenance1 = VK_FALSE;
            }
        }

        VkDeviceQueueCreateInfo filteredQueueCreateInfo = {};
        // Use VulkanVirtualQueue directly to avoid locking for hasVirtualGraphicsQueue call.
        if (m_vkEmulation->getFeatures().VulkanVirtualQueue.enabled() &&
            (createInfoFiltered.queueCreateInfoCount == 1) &&
            (createInfoFiltered.pQueueCreateInfos[0].queueCount == 2)) {
            // In virtual secondary queue mode, we should filter the queue count
            // value inside the device create info before calling the underlying driver.
            filteredQueueCreateInfo = createInfoFiltered.pQueueCreateInfos[0];
            filteredQueueCreateInfo.queueCount = 1;
            createInfoFiltered.pQueueCreateInfos = &filteredQueueCreateInfo;
        }

#ifdef __APPLE__
#ifndef VK_ENABLE_BETA_EXTENSIONS
        // TODO(b/349066492): Update Vulkan headers, stringhelpers and compilation parameters
        // to use this directly from beta extensions and use regular chain append commands
        const VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR =
            (VkStructureType)1000163000;
#endif
        // Enable all portability features supported on the device
        VkPhysicalDevicePortabilitySubsetFeaturesKHR supportedPortabilityFeatures = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR, nullptr};
        if (m_vkEmulation->supportsPortabilityEnumeration()) {
            auto getPhysicalDeviceFeatures2 = vk->vkGetPhysicalDeviceFeatures2
                                                  ? vk->vkGetPhysicalDeviceFeatures2
                                                  : vk->vkGetPhysicalDeviceFeatures2KHR;
            if (getPhysicalDeviceFeatures2) {
                VkPhysicalDeviceFeatures2 features2 = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                    .pNext = &supportedPortabilityFeatures,
                };
                getPhysicalDeviceFeatures2(physicalDevice, &features2);

                if (mVerbosePrints) {
                    GFXSTREAM_VERBOSE(
                            "VERBOSE:%s: MoltenVK supportedPortabilityFeatures\n"
                            "constantAlphaColorBlendFactors = %d\n"
                            "events = %d\n"
                            "imageViewFormatReinterpretation = %d\n"
                            "imageViewFormatSwizzle = %d\n"
                            "imageView2DOn3DImage = %d\n"
                            "multisampleArrayImage = %d\n"
                            "mutableComparisonSamplers = %d\n"
                            "pointPolygons = %d\n"
                            "samplerMipLodBias = %d\n"
                            "separateStencilMaskRef = %d\n"
                            "shaderSampleRateInterpolationFunctions = %d\n"
                            "tessellationIsolines = %d\n"
                            "tessellationPointMode = %d\n"
                            "triangleFans = %d\n"
                            "vertexAttributeAccessBeyondStride = %d\n",
                            __func__, supportedPortabilityFeatures.constantAlphaColorBlendFactors,
                            supportedPortabilityFeatures.events,
                            supportedPortabilityFeatures.imageViewFormatReinterpretation,
                            supportedPortabilityFeatures.imageViewFormatSwizzle,
                            supportedPortabilityFeatures.imageView2DOn3DImage,
                            supportedPortabilityFeatures.multisampleArrayImage,
                            supportedPortabilityFeatures.mutableComparisonSamplers,
                            supportedPortabilityFeatures.pointPolygons,
                            supportedPortabilityFeatures.samplerMipLodBias,
                            supportedPortabilityFeatures.separateStencilMaskRef,
                            supportedPortabilityFeatures.shaderSampleRateInterpolationFunctions,
                            supportedPortabilityFeatures.tessellationIsolines,
                            supportedPortabilityFeatures.tessellationPointMode,
                            supportedPortabilityFeatures.triangleFans,
                            supportedPortabilityFeatures.vertexAttributeAccessBeyondStride);
                }

                // Insert into device create info chain
                supportedPortabilityFeatures.pNext = const_cast<void*>(createInfoFiltered.pNext);
                createInfoFiltered.pNext = &supportedPortabilityFeatures;
            }
        }
#endif

        // Filter device memory report as callbacks can not be passed between guest and host.
        vk_struct_chain_filter<VkDeviceDeviceMemoryReportCreateInfoEXT>(&createInfoFiltered);
        vk_struct_chain_filter<VkPhysicalDeviceDeviceMemoryReportFeaturesEXT>(&createInfoFiltered);

        // Filter device groups as they are effectively disabled.
        vk_struct_chain_filter<VkDeviceGroupDeviceCreateInfo>(&createInfoFiltered);

        createInfoFiltered.enabledExtensionCount = (uint32_t)updatedDeviceExtensions.size();
        createInfoFiltered.ppEnabledExtensionNames = updatedDeviceExtensions.data();


        const bool swiftshader =
            (gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD").compare("swiftshader") ==
             0);

        VkResult result = VK_SUCCESS;
        if (!swiftshader) {
            result = vk->vkCreateDevice(physicalDevice, &createInfoFiltered, nullptr, pDevice);
        }
        std::lock_guard<std::mutex> lock(mMutex);
        if (swiftshader) {
            result = vk->vkCreateDevice(physicalDevice, &createInfoFiltered, nullptr, pDevice);
        }

        if (result != VK_SUCCESS) {
            GFXSTREAM_WARNING("Failed to create VkDevice: %s.", string_VkResult(result));

            // Provide extra information on specific cases
            if (createInfoFiltered.pEnabledFeatures && result == VK_ERROR_FEATURE_NOT_PRESENT) {
                VkPhysicalDeviceFeatures supported;
                vk->vkGetPhysicalDeviceFeatures(physicalDevice, &supported);

                std::string missingFeatures;
                vk_util::getMissingFeatures(supported, *createInfoFiltered.pEnabledFeatures,
                                            missingFeatures);
                GFXSTREAM_WARNING("Missing features: %s", missingFeatures.c_str());
            } else if (result == VK_ERROR_EXTENSION_NOT_PRESENT) {
                uint32_t extCount;
                vk->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount,
                                                         nullptr);
                std::vector<VkExtensionProperties> availableExts(extCount);
                vk->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount,
                                                         availableExts.data());

                std::string missingExtensions;
                vk_util::getMissingExtensions(availableExts, createInfoFiltered.enabledExtensionCount,
                                              createInfoFiltered.ppEnabledExtensionNames,
                                              missingExtensions);
                GFXSTREAM_WARNING("Missing extensions: %s", missingExtensions.c_str());
            }
            return result;
        }

        auto physicalDeviceInfoIt = mPhysdevInfo.find(physicalDevice);
        if (physicalDeviceInfoIt == mPhysdevInfo.end()) return VK_ERROR_INITIALIZATION_FAILED;
        auto& physicalDeviceInfo = physicalDeviceInfoIt->second;

        auto instanceInfoIt = mInstanceInfo.find(physicalDeviceInfo.instance);
        if (instanceInfoIt == mInstanceInfo.end()) return VK_ERROR_INITIALIZATION_FAILED;
        auto& instanceInfo = instanceInfoIt->second;

        // Fill out information about the logical device here.
        // Do not error out after this point, as it may lead to issues when cleaning up
        // the device handles created later on.
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mDeviceInfo, *pDevice);
        auto& deviceInfo = mDeviceInfo[*pDevice];
        deviceInfo.physicalDevice = physicalDevice;
        deviceInfo.maxImageDimension2D = physicalDeviceInfo.props.limits.maxImageDimension2D;
        deviceInfo.emulateTextureEtc2 = emulateTextureEtc2;
        deviceInfo.emulateTextureAstc = emulateTextureAstc;
        deviceInfo.emulateProtectedMemory = emulateProtectedMemory;
        deviceInfo.useAstcCpuDecompression =
            m_vkEmulation->getAstcLdrEmulationMode() == AstcEmulationMode::Cpu &&
            AstcCpuDecompressor::get().available();
        getSupportedFenceHandleTypes(vk, physicalDevice, &supportedFenceHandleTypes);
        getSupportedSemaphoreHandleTypes(vk, physicalDevice, &supportedBinarySemaphoreHandleTypes);

        deviceInfo.externalFenceInfo.supportedFenceHandleTypes =
            static_cast<VkExternalFenceHandleTypeFlagBits>(supportedFenceHandleTypes);
        deviceInfo.externalFenceInfo.supportedBinarySemaphoreHandleTypes =
            static_cast<VkExternalSemaphoreHandleTypeFlagBits>(supportedBinarySemaphoreHandleTypes);

        GFXSTREAM_INFO(
            "Created VkDevice:%p for application:'%s' instance:%p. ASTC emulation:%s CPU "
            "decoding:%s. Protected memory:%s",
            *pDevice, instanceInfo.applicationName.c_str(), physicalDeviceInfo.instance,
            deviceInfo.emulateTextureAstc ? "on" : "off",
            deviceInfo.useAstcCpuDecompression ? "on" : "off",
            deviceInfo.emulateProtectedMemory ? "on" : "off");

        for (uint32_t i = 0; i < createInfoFiltered.enabledExtensionCount; ++i) {
            deviceInfo.enabledExtensionNames.push_back(
                createInfoFiltered.ppEnabledExtensionNames[i]);
        }

        // First, get the dispatch table.
        Boxed<VkDevice> boxedDevice = new_boxed_VkDevice(*pDevice, nullptr);

        if (mLogging) {
            GFXSTREAM_INFO("%s: init vulkan dispatch from device", __func__);
        }

        VulkanDispatch* dispatch = dispatch_VkDevice(boxedDevice);
        init_vulkan_dispatch_from_device(vk, *pDevice, dispatch);
        deviceInfo.decompPipelines =
            std::make_unique<GpuDecompressionPipelineManager>(dispatch, *pDevice);

        if (mLogging) {
            GFXSTREAM_INFO("%s: init vulkan dispatch from device (end)", __func__);
        }

        if (m_vkEmulation->debugUtilsEnabled()) {
            deviceInfo.debugUtilsHelper = DebugUtilsHelper::withUtilsEnabled(*pDevice, dispatch);
        }

        deviceInfo.externalFencePool =
            std::make_unique<ExternalFencePool<VulkanDispatch>>(dispatch, *pDevice);

        deviceInfo.deviceOpTracker = std::make_shared<DeviceOpTracker>(*pDevice, dispatch);

        deviceInfo.boxed = boxedDevice;

        DeviceLostHelper::DeviceWithQueues deviceWithQueues = {
            .device = *pDevice,
            .deviceDispatch = dispatch,
        };

        if (mSnapshotState == SnapshotState::Loading) {
            if (!mSnapshotLoadVkDeviceToVirtioCpuContextId) {
                GFXSTREAM_ERROR("Missing device to context id map during snapshot load.");
                setSnapshotLoadError();
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            auto contextIdIt = mSnapshotLoadVkDeviceToVirtioCpuContextId->find(boxedDevice);
            if (contextIdIt == mSnapshotLoadVkDeviceToVirtioCpuContextId->end()) {
                GFXSTREAM_ERROR("Missing context id for VkDevice:%p", boxedDevice.value());
                setSnapshotLoadError();
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            deviceInfo.virtioGpuContextId = contextIdIt->second;
        } else {
            auto* renderThreadInfo = RenderThreadInfoVk::get();
            deviceInfo.virtioGpuContextId = renderThreadInfo->ctx_id;
        }

        // Next, get information about the queue families used by this device.
        std::unordered_map<uint32_t, uint32_t> queueFamilyIndexCounts;
        for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i) {
            const auto& queueCreateInfo = pCreateInfo->pQueueCreateInfos[i];
            auto unsupportedFlags = queueCreateInfo.flags;
            if (emulateProtectedMemory) {
                unsupportedFlags &= ~VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
            }
            // Check only queues created with flags = 0 in VkDeviceQueueCreateInfo.
            if (unsupportedFlags) {
                GFXSTREAM_ERROR(
                    "%s: Unsupported queue creation flags(%d) for device creation",
                    __func__, unsupportedFlags);
                continue;
            }
            uint32_t queueFamilyIndex = queueCreateInfo.queueFamilyIndex;
            uint32_t queueCount = queueCreateInfo.queueCount;
            queueFamilyIndexCounts[queueFamilyIndex] = queueCount;
        }

        std::vector<uint64_t> extraHandles;
        for (auto it : queueFamilyIndexCounts) {
            auto queueFamilyIndex = it.first;
            auto count = it.second;
            auto addVirtualQueue =
                (count == 2) && physicalDeviceInfo.queuePropertiesHelper->hasVirtualGraphicsQueue();
            for (uint32_t i = 0; i < count; ++i) {
                VkQueue physicalQueue;

                if (mLogging) {
                    GFXSTREAM_INFO("%s: get device queue (begin)", __func__);
                }

                assert(i == 0 || !addVirtualQueue);
                vk->vkGetDeviceQueue(*pDevice, queueFamilyIndex, i, &physicalQueue);

                if (mLogging) {
                    GFXSTREAM_INFO("%s: get device queue (end)", __func__);
                }
                auto boxedQueue = new_boxed_VkQueue(physicalQueue, dispatch);
                extraHandles.push_back(boxedQueue.toRaw());

                VALIDATE_NEW_HANDLE_INFO_ENTRY(mQueueInfo, physicalQueue);
                QueueInfo& physicalQueueInfo = mQueueInfo[physicalQueue];
                physicalQueueInfo.device = *pDevice;
                physicalQueueInfo.queueFamilyIndex = queueFamilyIndex;
                physicalQueueInfo.boxed = boxedQueue;
                physicalQueueInfo.queueMutex = std::make_shared<std::mutex>();
                // Only set pendingOps if it's a shared queue. If it's not shared, submissions
                // should not be deferred
                physicalQueueInfo.pendingOps =
                    addVirtualQueue ? std::make_shared<PhysicalQueuePendingOps>() : nullptr;
                physicalQueueInfo.usingSharedPhysicalQueue = addVirtualQueue;
                deviceInfo.queues[queueFamilyIndex].push_back(physicalQueue);

                deviceWithQueues.queues.push_back(DeviceLostHelper::QueueWithMutex{
                    .queue = physicalQueue,
                    .queueMutex = physicalQueueInfo.queueMutex,
                });

                if (addVirtualQueue) {
                    GFXSTREAM_DEBUG("Creating virtual device queue for physical VkQueue %p",
                                    physicalQueue);
                    const uint64_t physicalQueue64 = reinterpret_cast<uint64_t>(physicalQueue);

                    if ((physicalQueue64 & QueueInfo::kVirtualQueueBit) != 0) {
                        // Cannot use queue virtualization on this GPU, where the physical handle
                        // values generated are not 2-byte aligned. This is very unusual, but the
                        // spec is not enforcing handle values to be aligned and the driver is free
                        // to use a similar logic to use the last bit for other purposes.
                        // In this case, we ask users to disable the virtual queue support as
                        // handling the error dynamically is not feasible.
                        GFXSTREAM_FATAL( "Cannot use `VulkanVirtualQueue` feature: Unexpected physical queue "
                               "handle value.");
                    } else {
                        uint64_t virtualQueue64 = (physicalQueue64 | QueueInfo::kVirtualQueueBit);
                        VkQueue virtualQueue = reinterpret_cast<VkQueue>(virtualQueue64);

                        auto boxedVirtualQueue = new_boxed_VkQueue(virtualQueue, dispatch);
                        extraHandles.push_back(boxedVirtualQueue.toRaw());

                        VALIDATE_NEW_HANDLE_INFO_ENTRY(mQueueInfo, virtualQueue);
                        QueueInfo& virtualQueueInfo = mQueueInfo[virtualQueue];
                        virtualQueueInfo.device = physicalQueueInfo.device;
                        virtualQueueInfo.queueFamilyIndex = physicalQueueInfo.queueFamilyIndex;
                        virtualQueueInfo.boxed = boxedVirtualQueue;
                        virtualQueueInfo.queueMutex = physicalQueueInfo.queueMutex;  // Shares the same lock!
                        virtualQueueInfo.pendingOps = physicalQueueInfo.pendingOps;  // Shares the same pendingOps!
                        physicalQueueInfo.usingSharedPhysicalQueue = true;
                        deviceInfo.queues[queueFamilyIndex].push_back(virtualQueue);
                    }
                    i++;
                }
            }
        }
        if (snapshotsEnabled() && apiCallHandle != kInvalidSnapshotApiCallHandle) {
            mSnapshot.addOrderedBoxedHandlesCreatedByCall(apiCallHandle,
                                                          extraHandles.data(),
                                                          extraHandles.size());
        }

        m_vkEmulation->getDeviceLostHelper().onDeviceCreated(std::move(deviceWithQueues));

        // Box the device.
        *pDevice = deviceInfo.boxed.value();

        if (mLogging) {
            GFXSTREAM_INFO("%s: (end)", __func__);
        }

        return VK_SUCCESS;
    }

    void on_vkGetDeviceQueue(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
                             Boxed<VkDevice> boxed_device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                             VkQueue* pQueue) {
        VkDeviceQueueInfo2 info2 = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2,
            .pNext = nullptr,
            .queueFamilyIndex = queueFamilyIndex,
            .queueIndex = queueIndex,
        };
        return on_vkGetDeviceQueue2(pool, apiCallHandle, boxed_device, &info2, pQueue);
    }

    void on_vkGetDeviceQueue2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
                              Boxed<VkDevice> boxed_device, const VkDeviceQueueInfo2* pQueueInfo,
                              VkQueue* pQueue) {
        auto device = unbox_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        *pQueue = VK_NULL_HANDLE;

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("vkGetDeviceQueue invalid device: %p", device);
            return;
        }

        if (!deviceInfo->emulateProtectedMemory) {
            // Protected memory is not supported. So we should
            // not return any queue if a client requests a protected device
            // queue. See b/328436383.
            if (pQueueInfo->flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT) {
                *pQueue = VK_NULL_HANDLE;
                GFXSTREAM_WARNING("%s: Cannot get protected Vulkan device queue", __func__);
                return;
            }
        }

        const auto& queues = deviceInfo->queues;

        const auto* queueList = gfxstream::base::find(queues, pQueueInfo->queueFamilyIndex);
        if (!queueList) {
            GFXSTREAM_ERROR("vkGetDeviceQueue failed on queue family index: %d", pQueueInfo->queueFamilyIndex);
            return;
        }
        if (pQueueInfo->queueIndex >= queueList->size()) {
            GFXSTREAM_ERROR("vkGetDeviceQueue invalid queueIndex: %d", pQueueInfo->queueIndex);
            return;
        }

        VkQueue unboxedQueue = (*queueList)[pQueueInfo->queueIndex];

        auto* queueInfo = gfxstream::base::find(mQueueInfo, unboxedQueue);
        if (!queueInfo) {
            GFXSTREAM_ERROR("vkGetDeviceQueue invalid queue: %p", unboxedQueue);
            return;
        }

        *pQueue = queueInfo->boxed.value();
    }

    void on_vkGetPhysicalDeviceSparseImageFormatProperties(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice, VkFormat format, VkImageType type,
        VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling,
        uint32_t* pPropertyCount, VkSparseImageFormatProperties* pProperties) {
        if (mDisableSparseBindingSupport) {
            *pPropertyCount = 0;
            return;
        }

        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        return vk->vkGetPhysicalDeviceSparseImageFormatProperties(
            physicalDevice, format, type, samples, usage, tiling, pPropertyCount, pProperties);
    }

    void on_vkGetPhysicalDeviceSparseImageFormatProperties2(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        const VkPhysicalDeviceSparseImageFormatInfo2* pFormatInfo, uint32_t* pPropertyCount,
        VkSparseImageFormatProperties2* pProperties) {
        if (mDisableSparseBindingSupport) {
            *pPropertyCount = 0;
            return;
        }

        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        return vk->vkGetPhysicalDeviceSparseImageFormatProperties2(physicalDevice, pFormatInfo,
                                                                   pPropertyCount, pProperties);
    }

    void on_vkGetPhysicalDeviceSparseImageFormatProperties2KHR(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        const VkPhysicalDeviceSparseImageFormatInfo2* pFormatInfo, uint32_t* pPropertyCount,
        VkSparseImageFormatProperties2* pProperties) {
        if (mDisableSparseBindingSupport) {
            *pPropertyCount = 0;
            return;
        }

        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);
        auto vk = dispatch_VkPhysicalDevice(boxed_physicalDevice);
        return vk->vkGetPhysicalDeviceSparseImageFormatProperties2KHR(physicalDevice, pFormatInfo,
                                                                      pPropertyCount, pProperties);
    }

    void on_vkGetDeviceBufferMemoryRequirements(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                Boxed<VkDevice> boxed_device,
                                                const VkDeviceBufferMemoryRequirements* pInfo,
                                                VkMemoryRequirements2* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkDeviceBufferMemoryRequirements localInfo;
        VkBufferCreateInfo localCreateInfo;
        if (snapshotsEnabled()) {
            localInfo = *pInfo;
            localCreateInfo = *pInfo->pCreateInfo;
            if (localCreateInfo.usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
                localCreateInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            }
            localInfo.pCreateInfo = &localCreateInfo;
            pInfo = &localInfo;
        }

        VkExternalMemoryBufferCreateInfo externalCI = {
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        if (m_vkEmulation->getFeatures().VulkanAllocateHostMemory.enabled()) {
            localInfo = *pInfo;
            localCreateInfo = *pInfo->pCreateInfo;
            externalCI.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            externalCI.pNext = localCreateInfo.pNext;
            localCreateInfo.pNext = &externalCI;
            localInfo.pCreateInfo = &localCreateInfo;
            pInfo = &localInfo;
        }

        if (vk->vkGetDeviceBufferMemoryRequirements) {
            vk->vkGetDeviceBufferMemoryRequirements(device, pInfo, pMemoryRequirements);
        } else if (vk->vkGetDeviceBufferMemoryRequirementsKHR) {
            vk->vkGetDeviceBufferMemoryRequirementsKHR(device, pInfo, pMemoryRequirements);
        } else {
            GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
        }

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("%s: Failed to find device info for device: %p", __func__, device);
            return;
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_FATAL("No physical device info available for VkPhysicalDevice: %p",
                            deviceInfo->physicalDevice);
        }

        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;
        physicalDeviceMemHelper->transformToGuestMemoryRequirements(
            &pMemoryRequirements->memoryRequirements);
    }

    static constexpr VkImageUsageFlags kSnapshotTransferUsage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    static bool satisfiesImageFormatLimits(const VkImageCreateInfo& ci,
                                           const VkImageFormatProperties& props) {
        return ci.extent.width <= props.maxExtent.width &&
               ci.extent.height <= props.maxExtent.height &&
               ci.extent.depth <= props.maxExtent.depth &&
               ci.mipLevels <= props.maxMipLevels &&
               ci.arrayLayers <= props.maxArrayLayers &&
               (props.sampleCounts & ci.samples) == ci.samples;
    }

    bool canAddSnapshotTransferUsageLocked(const DeviceInfo& deviceInfo,
                                           const VkImageCreateInfo* pCreateInfo) REQUIRES(mMutex) {
        if (!snapshotsEnabled() || !pCreateInfo) {
            return false;
        }
        if (vk_find_struct<VkNativeBufferANDROID>(pCreateInfo) != nullptr) {
            return false;
        }
        if ((pCreateInfo->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0 ||
            (pCreateInfo->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) != 0) {
            return false;
        }
        // Avoid redundant driver queries when both transfer flags are already requested for all
        // image aspects. The stencil aspect has its own usage when VkImageStencilUsageCreateInfo
        // is chained.
        const auto* stencilUsageInfo = vk_find_struct<VkImageStencilUsageCreateInfo>(pCreateInfo);
        const bool hasTransferUsage =
            (pCreateInfo->usage & kSnapshotTransferUsage) == kSnapshotTransferUsage;
        const bool hasStencilTransferUsage =
            !stencilUsageInfo ||
            (stencilUsageInfo->stencilUsage & kSnapshotTransferUsage) == kSnapshotTransferUsage;
        if (hasTransferUsage && hasStencilTransferUsage) {
            return false;
        }

        const PhysicalDeviceInfo* physicalDeviceInfo =
            gfxstream::base::find(mPhysdevInfo, deviceInfo.physicalDevice);
        if (!physicalDeviceInfo) {
            return false;
        }
        const InstanceInfo* instanceInfo =
            gfxstream::base::find(mInstanceInfo, physicalDeviceInfo->instance);
        if (!instanceInfo || !instanceInfo->boxed) {
            return false;
        }
        // Physical-device commands must be invoked through the instance dispatch table;
        // vkGetDeviceProcAddr leaves them null on device dispatch tables.
        VulkanDispatch* ivk = dispatch_VkInstance(instanceInfo->boxed);
        if (!ivk) {
            return false;
        }

        const VkImageUsageFlags targetUsage = pCreateInfo->usage | kSnapshotTransferUsage;
        if (pCreateInfo->pNext == nullptr &&
            pCreateInfo->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
            ivk->vkGetPhysicalDeviceImageFormatProperties != nullptr) {
            VkImageFormatProperties imgFmtProps = {};
            return ivk->vkGetPhysicalDeviceImageFormatProperties(
                       deviceInfo.physicalDevice, pCreateInfo->format, pCreateInfo->imageType,
                       pCreateInfo->tiling, targetUsage, pCreateInfo->flags,
                       &imgFmtProps) == VK_SUCCESS &&
                   satisfiesImageFormatLimits(*pCreateInfo, imgFmtProps);
        }

        PFN_vkGetPhysicalDeviceImageFormatProperties2 getImageFormatProperties2 = nullptr;
        if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
            physicalDeviceInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            getImageFormatProperties2 = ivk->vkGetPhysicalDeviceImageFormatProperties2;
        }
        if (!getImageFormatProperties2 &&
            hasInstanceExtension(physicalDeviceInfo->instance,
                                 VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            getImageFormatProperties2 = ivk->vkGetPhysicalDeviceImageFormatProperties2KHR;
        }
        if (!getImageFormatProperties2) {
            return false;
        }

        std::vector<std::shared_ptr<void>> clonedStructs;
        VkBaseOutStructure* forwardedChainHead = nullptr;
        VkBaseOutStructure* forwardedChainTail = nullptr;
        auto appendClonedStruct = [&](const auto* typedSrc) {
            using StructType = std::decay_t<decltype(*typedSrc)>;
            auto copy = std::make_shared<StructType>(*typedSrc);
            auto* base = reinterpret_cast<VkBaseOutStructure*>(copy.get());
            base->pNext = nullptr;
            if (!forwardedChainHead) {
                forwardedChainHead = base;
            } else {
                forwardedChainTail->pNext = base;
            }
            forwardedChainTail = base;
            clonedStructs.push_back(std::move(copy));
        };

        VkExternalMemoryHandleTypeFlags externalHandleTypes = 0;
        std::vector<uint64_t> drmModifiers;
        for (const auto* node = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
             node != nullptr; node = node->pNext) {
            switch (node->sType) {
                case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
                    appendClonedStruct(reinterpret_cast<const VkImageFormatListCreateInfo*>(node));
                    break;
                case VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO: {
                    const auto* stencilInfo =
                        reinterpret_cast<const VkImageStencilUsageCreateInfo*>(node);
                    if ((stencilInfo->stencilUsage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) !=
                        0) {
                        return false;
                    }
                    // Snapshot transfers access the stencil aspect too, so its separate usage
                    // needs the transfer flags as well.
                    VkImageStencilUsageCreateInfo targetStencilInfo = *stencilInfo;
                    targetStencilInfo.stencilUsage |= kSnapshotTransferUsage;
                    appendClonedStruct(&targetStencilInfo);
                    break;
                }
                case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT:
                    appendClonedStruct(
                        reinterpret_cast<const VkImageCompressionControlEXT*>(node));
                    break;
                case VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV:
                    appendClonedStruct(
                        reinterpret_cast<const VkOpticalFlowImageFormatInfoNV*>(node));
                    break;
                case VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR:
                    appendClonedStruct(reinterpret_cast<const VkVideoProfileListInfoKHR*>(node));
                    break;
                case VK_STRUCTURE_TYPE_DATA_GRAPH_OPTICAL_FLOW_IMAGE_FORMAT_INFO_ARM:
                    appendClonedStruct(
                        reinterpret_cast<const VkDataGraphOpticalFlowImageFormatInfoARM*>(node));
                    break;
                case VK_STRUCTURE_TYPE_IMAGE_CREATE_FLAGS_2_CREATE_INFO_KHR: {
                    const auto* flags2Info =
                        reinterpret_cast<const VkImageCreateFlags2CreateInfoKHR*>(node);
                    // Sparse images can also be requested through the 64-bit create flags.
                    if ((flags2Info->flags & VK_IMAGE_CREATE_2_SPARSE_BINDING_BIT_KHR) != 0) {
                        return false;
                    }
                    appendClonedStruct(flags2Info);
                    break;
                }
                case VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO: {
                    const auto* extMemInfo =
                        reinterpret_cast<const VkExternalMemoryImageCreateInfo*>(node);
                    if ((extMemInfo->handleTypes &
                         VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) != 0) {
                        return false;
                    }
                    externalHandleTypes |= extMemInfo->handleTypes;
                    break;
                }
                case VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT: {
                    const auto* modInfo =
                        reinterpret_cast<const VkImageDrmFormatModifierExplicitCreateInfoEXT*>(
                            node);
                    drmModifiers.push_back(modInfo->drmFormatModifier);
                    break;
                }
                case VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT: {
                    const auto* modList =
                        reinterpret_cast<const VkImageDrmFormatModifierListCreateInfoEXT*>(node);
                    if (modList->drmFormatModifierCount == 0 || !modList->pDrmFormatModifiers) {
                        return false;
                    }
                    drmModifiers.insert(
                        drmModifiers.end(), modList->pDrmFormatModifiers,
                        modList->pDrmFormatModifiers + modList->drmFormatModifierCount);
                    break;
                }
                default:
                    // Conservatively avoid modifying usage when unrecognized extension structs are
                    // chained on VkImageCreateInfo.
                    return false;
            }
        }

        auto querySingleConfig = [&](const void* extraInputPNext) -> bool {
            if (externalHandleTypes == 0) {
                VkPhysicalDeviceImageFormatInfo2 formatInfo2 = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                    .pNext = extraInputPNext,
                    .format = pCreateInfo->format,
                    .type = pCreateInfo->imageType,
                    .tiling = pCreateInfo->tiling,
                    .usage = targetUsage,
                    .flags = pCreateInfo->flags,
                };
                VkImageFormatProperties2 formatProps2 = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                    .pNext = nullptr,
                };
                return getImageFormatProperties2(deviceInfo.physicalDevice, &formatInfo2,
                                                 &formatProps2) == VK_SUCCESS &&
                       satisfiesImageFormatLimits(*pCreateInfo, formatProps2.imageFormatProperties);
            }

            uint32_t remaining = externalHandleTypes;
            while (remaining != 0) {
                const uint32_t handleBit = remaining & (~remaining + 1u);
                remaining ^= handleBit;

                VkPhysicalDeviceExternalImageFormatInfo extFormatInfo = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                    .pNext = extraInputPNext,
                    .handleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(handleBit),
                };
                VkPhysicalDeviceImageFormatInfo2 formatInfo2 = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                    .pNext = &extFormatInfo,
                    .format = pCreateInfo->format,
                    .type = pCreateInfo->imageType,
                    .tiling = pCreateInfo->tiling,
                    .usage = targetUsage,
                    .flags = pCreateInfo->flags,
                };
                VkExternalImageFormatProperties extFormatProps = {
                    .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
                    .pNext = nullptr,
                };
                VkImageFormatProperties2 formatProps2 = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                    .pNext = &extFormatProps,
                };
                if (getImageFormatProperties2(deviceInfo.physicalDevice, &formatInfo2,
                                              &formatProps2) != VK_SUCCESS ||
                    !satisfiesImageFormatLimits(*pCreateInfo, formatProps2.imageFormatProperties)) {
                    return false;
                }
                const VkExternalMemoryProperties& extMemProps =
                    extFormatProps.externalMemoryProperties;
                if ((extMemProps.externalMemoryFeatures &
                     (VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                      VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) == 0) {
                    return false;
                }
                if ((extMemProps.compatibleHandleTypes & externalHandleTypes) !=
                    externalHandleTypes) {
                    return false;
                }
            }
            return true;
        };

        if (pCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
            if (drmModifiers.empty()) {
                return false;
            }
            // The driver may select any of the listed modifiers, so all of them must support the
            // transfer usage.
            for (uint64_t modifier : drmModifiers) {
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModifierInfo = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                    .pNext = forwardedChainHead,
                    .drmFormatModifier = modifier,
                    .sharingMode = pCreateInfo->sharingMode,
                    .queueFamilyIndexCount = pCreateInfo->queueFamilyIndexCount,
                    .pQueueFamilyIndices = pCreateInfo->pQueueFamilyIndices,
                };
                if (!querySingleConfig(&drmModifierInfo)) {
                    return false;
                }
            }
            return true;
        }

        return querySingleConfig(forwardedChainHead);
    }

    // Returns a copy of |createInfo| that also requests kSnapshotTransferUsage for all image
    // aspects. The pNext chain is deep copied into |pool| only when the separately specified
    // stencil usage needs the transfer flags as well.
    static VkImageCreateInfo withSnapshotTransferUsage(gfxstream::base::BumpPool* pool,
                                                       const VkImageCreateInfo& createInfo) {
        VkImageCreateInfo result = createInfo;
        if (vk_find_struct<VkImageStencilUsageCreateInfo>(&createInfo) != nullptr) {
            deepcopy_VkImageCreateInfo(pool, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &createInfo,
                                       &result);
            if (auto* stencilUsageInfo = vk_find_struct<VkImageStencilUsageCreateInfo>(&result)) {
                stencilUsageInfo->stencilUsage |= kSnapshotTransferUsage;
            }
        }
        result.usage |= kSnapshotTransferUsage;
        return result;
    }

    void on_vkGetDeviceImageMemoryRequirements(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               Boxed<VkDevice> boxed_device,
                                               const VkDeviceImageMemoryRequirements* pInfo,
                                               VkMemoryRequirements2* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("%s: Failed to find device info for device: %p", __func__, device);
            return;
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_ERROR("Failed to find physical device info for physical device:%p",
                            deviceInfo->physicalDevice);
            return;
        }
        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;

        const VkFormat format = pInfo->pCreateInfo->format;
        const bool needDecompression =
            (isEtc2(format) || isAstc(format)) && deviceInfo->needEmulatedDecompression(format);

        // With emulated decompression, the snapshot transfer usage is applied to the decompressed
        // image below instead.
        VkDeviceImageMemoryRequirements queryInfo = *pInfo;
        VkImageCreateInfo snapshotCreateInfo;
        if (!needDecompression &&
            canAddSnapshotTransferUsageLocked(*deviceInfo, pInfo->pCreateInfo)) {
            snapshotCreateInfo = withSnapshotTransferUsage(pool, *pInfo->pCreateInfo);
            queryInfo.pCreateInfo = &snapshotCreateInfo;
        }

        if (vk->vkGetDeviceImageMemoryRequirements) {
            vk->vkGetDeviceImageMemoryRequirements(device, &queryInfo, pMemoryRequirements);
        } else if (vk->vkGetDeviceImageMemoryRequirementsKHR) {
            vk->vkGetDeviceImageMemoryRequirementsKHR(device, &queryInfo, pMemoryRequirements);
        } else {
            GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
        }

        if (!needDecompression) {
            physicalDeviceMemHelper->transformToGuestImageMemoryRequirements(
                pInfo->pCreateInfo->tiling, &pMemoryRequirements->memoryRequirements);
            return;
        }

        // Create CompressedImageInfo on the fly to get requirements to use when creating the image
        CompressedImageInfo cmpInfo =
            CompressedImageInfo(device, *pInfo->pCreateInfo, deviceInfo->decompPipelines.get());
        {
            VkImageCreateInfo decompInfo = cmpInfo.getOutputCreateInfo(*pInfo->pCreateInfo);
            if (canAddSnapshotTransferUsageLocked(*deviceInfo, &decompInfo)) {
                decompInfo = withSnapshotTransferUsage(pool, decompInfo);
            }
            VkImage tempImage;
            VkResult createRes = vk->vkCreateImage(device, &decompInfo, nullptr, &tempImage);
            if (createRes != VK_SUCCESS) {
                GFXSTREAM_ERROR(
                    "%s: Failed to create temporary decompressed image with format %s for device "
                    "%p: %s (%d)",
                    __func__, string_VkFormat(decompInfo.format), device,
                    string_VkResult(createRes), createRes);
                return;
            }

            cmpInfo.setOutputImage(tempImage);
            cmpInfo.createCompressedMipmapImages(vk, decompInfo);
        }

        pMemoryRequirements->memoryRequirements = cmpInfo.getMemoryRequirements();
        cmpInfo.destroy(vk);

        physicalDeviceMemHelper->transformToGuestImageMemoryRequirements(
            pInfo->pCreateInfo->tiling, &pMemoryRequirements->memoryRequirements);
    }

    void destroyDeviceWithExclusiveInfo(VkDevice device, DeviceInfo& deviceInfo,
                                        std::unordered_map<VkFence, FenceInfo>& fenceInfos,
                                        std::unordered_map<VkQueue, QueueInfo>& queueInfos) {
        if (m_vkEmulation) {
            m_vkEmulation->getDeviceLostHelper().onDeviceDestroyed(device);
        }

        deviceInfo.decompPipelines->clear();

        auto eraseIt = queueInfos.begin();
        for (; eraseIt != queueInfos.end();) {
            if (eraseIt->second.device == device) {
                if (eraseIt->second.pendingOps) {
                    std::vector<std::unique_ptr<PhysicalQueuePendingOps::DeferredSubmitCall>>
                        abortedCalls;
                    if (eraseIt->second.queueMutex) {
                        std::lock_guard<std::mutex> queueLock(*eraseIt->second.queueMutex);
                        abortedCalls.swap(eraseIt->second.pendingOps->mSubmitCalls);
                    } else {
                        abortedCalls.swap(eraseIt->second.pendingOps->mSubmitCalls);
                    }
                }
                eraseIt->second.queueMutex.reset();
                delete_VkQueue(eraseIt->second.boxed);
                eraseIt = queueInfos.erase(eraseIt);
            } else {
                ++eraseIt;
            }
        }

        VulkanDispatch* deviceDispatch = dispatch_VkDevice(deviceInfo.boxed);

        // Cancel and drain in-flight sync fd waits (including on pooled fences below, whose
        // FenceInfo is kept while pooled) before destroying any fence, VkDevice, or dispatch.
        cancelAndDrainSyncFdFences(device, fenceInfos);

        // Pending ops hold raw VkFence handles: wait for the device to idle and drop them
        // before destroying any fence (live or pooled).
        if (deviceInfo.deviceOpTracker) {
            deviceInfo.deviceOpTracker->OnDestroyDevice();
        }

        for (auto fenceInfoIt = fenceInfos.begin(); fenceInfoIt != fenceInfos.end();) {
            auto fence = fenceInfoIt->first;
            auto& fenceInfo = fenceInfoIt->second;
            if (fenceInfo.device == device) {
                const Boxed<VkFence> boxed = fenceInfo.boxed;
                destroyFenceWithExclusiveInfo(device, deviceDispatch, deviceInfo, fence, fenceInfo,
                                              /*allowExternalFenceRecycling=*/false);
                delete_VkFence(boxed);
                fenceInfoIt = fenceInfos.erase(fenceInfoIt);
            } else {
                ++fenceInfoIt;
            }
        }

        deviceInfo.deviceOpTracker.reset();

        // Destroy pooled external fences
        auto deviceFences = deviceInfo.externalFencePool->popAll();
        for (auto fence : deviceFences) {
            deviceDispatch->vkDestroyFence(device, fence, nullptr);
            fenceInfos.erase(fence);
        }
        deviceInfo.externalFencePool.reset();

        // Run the underlying API call.
        {
            AutoLock lock(*graphicsDriverLock());
            if (deviceDispatch && deviceDispatch->vkDestroyDevice) {
                deviceDispatch->vkDestroyDevice(device, nullptr);
            } else if (m_vk && m_vk->vkDestroyDevice) {
                m_vk->vkDestroyDevice(device, nullptr);
            }
        }

        GFXSTREAM_INFO("Destroyed VkDevice:%p", device);
        delete_VkDevice(deviceInfo.boxed);
    }

    void destroyDevice(VkDevice device) EXCLUDES(mMutex) {
        // Extract under mMutex, then destroy outside it: tearing down direct-mapped memory calls
        // into VM / address-space ops which may take QEMU's VmLock (BQL).
        InstanceObjects::DeviceObjects deviceObjects;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto deviceInfoIt = mDeviceInfo.find(device);
            if (deviceInfoIt == mDeviceInfo.end()) {
                GFXSTREAM_WARNING("Could not find device:%p to destroy", device);
                return;
            }
            deviceObjects.device = mDeviceInfo.extract(deviceInfoIt);
            extractDeviceAndDependenciesLocked(device, deviceObjects);
        }

        destroyDeviceObjects(deviceObjects);
    }

    void on_vkDestroyDevice(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                            Boxed<VkDevice> boxed_device, const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);

        processDelayedRemovesForDevice(device);

        destroyDevice(device);
    }

    VkResult on_vkCreateBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                               Boxed<VkDevice> boxed_device, const VkBufferCreateInfo* pCreateInfo,
                               const VkAllocationCallbacks*, VkBuffer* pBuffer) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkBufferCreateInfo localCreateInfo;
        if (snapshotsEnabled()) {
            localCreateInfo = *pCreateInfo;
            // Add transfer src bit for potential device local memories.
            //
            // There are 3 ways to populate buffer content:
            //   a) use host coherent memory and memory mapping;
            //   b) use transfer_dst and vkcmdcopy* (for device local memories);
            //   c) use storage and compute shaders.
            //
            // (a) is covered by memory snapshot. (b) requires an extra vkCmdCopyBuffer
            // command on snapshot, thus we need to add transfer_src for (b) so that
            // they could be loaded back on snapshot save. (c) is still future work.
            if (localCreateInfo.usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
                localCreateInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            }
            pCreateInfo = &localCreateInfo;
        }

        VkExternalMemoryBufferCreateInfo externalCI = {
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        if (m_vkEmulation->getFeatures().VulkanAllocateHostMemory.enabled()) {
            localCreateInfo = *pCreateInfo;
            // Hint that we 'may' use host allocation for this buffer. This will only be used for
            // host visible memory.
            externalCI.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;

            // Insert the new struct to the chain
            externalCI.pNext = localCreateInfo.pNext;
            localCreateInfo.pNext = &externalCI;

            pCreateInfo = &localCreateInfo;
        }

        VkResult result = vk->vkCreateBuffer(device, pCreateInfo, nullptr, pBuffer);

        if (result == VK_SUCCESS) {
            std::lock_guard<std::mutex> lock(mMutex);
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mBufferInfo, *pBuffer);
            auto& bufInfo = mBufferInfo[*pBuffer];
            bufInfo.device = device;
            bufInfo.usage = pCreateInfo->usage;
            bufInfo.size = pCreateInfo->size;
            bufInfo.boxed = new_boxed_non_dispatchable_VkBuffer(*pBuffer);
            *pBuffer = bufInfo.boxed.value();
        }

        return result;
    }

    void destroyBufferWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                        VkBuffer buffer, BufferInfo& bufferInfo) {
        deviceDispatch->vkDestroyBuffer(device, buffer, nullptr);
    }

    void destroyBufferLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkBuffer buffer)
        REQUIRES(mMutex) {
        auto bufferInfoIt = mBufferInfo.find(buffer);
        if (bufferInfoIt == mBufferInfo.end()) return;
        auto& bufferInfo = bufferInfoIt->second;

        destroyBufferWithExclusiveInfo(device, deviceDispatch, buffer, bufferInfo);
        mBufferInfo.erase(buffer);
    }

    void on_vkDestroyBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                            Boxed<VkDevice> boxed_device, VkBuffer buffer, const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyBufferLocked(device, deviceDispatch, buffer);
    }

    VkResult setBufferMemoryBindInfoLocked(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                       VkDeviceSize memoryOffset) REQUIRES(mMutex) {
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, buffer);
        if (!bufferInfo) {
            GFXSTREAM_WARNING("%s: failed to find buffer info!", __func__);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        bufferInfo->memory = memory;
        bufferInfo->memoryOffset = memoryOffset;

        auto* memoryInfo = gfxstream::base::find(mMemoryInfo, memory);
        if (!memoryInfo) {
            GFXSTREAM_WARNING("Failed to find VkDeviceMemory:%p", memory);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        if (memoryInfo->boundBuffer) {
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (deviceInfo) {
                deviceInfo->debugUtilsHelper.addDebugLabel(buffer, "Buffer:%d",
                                                           *memoryInfo->boundBuffer);
            }
        }
        return VK_SUCCESS;
    }

    VkResult on_vkBindBufferMemory(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device, VkBuffer buffer, VkDeviceMemory memory,
                                   VkDeviceSize memoryOffset) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VALIDATE_REQUIRED_HANDLE(memory);
        VkResult result = vk->vkBindBufferMemory(device, buffer, memory, memoryOffset);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        return setBufferMemoryBindInfoLocked(device, buffer, memory, memoryOffset);
    }

    VkResult on_vkBindBufferMemory2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device, uint32_t bindInfoCount,
                                    const VkBindBufferMemoryInfo* pBindInfos) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        for (uint32_t i = 0; i < bindInfoCount; ++i) {
            VALIDATE_REQUIRED_HANDLE(pBindInfos[i].memory);
        }
        VkResult result = vk->vkBindBufferMemory2(device, bindInfoCount, pBindInfos);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        for (uint32_t i = 0; i < bindInfoCount; ++i) {
            result = setBufferMemoryBindInfoLocked(device, pBindInfos[i].buffer, pBindInfos[i].memory,
                                            pBindInfos[i].memoryOffset);
            if (result != VK_SUCCESS) {
                return result;
            }
        }

        return VK_SUCCESS;
    }

    VkResult on_vkBindBufferMemory2KHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       Boxed<VkDevice> boxed_device, uint32_t bindInfoCount,
                                       const VkBindBufferMemoryInfo* pBindInfos) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        for (uint32_t i = 0; i < bindInfoCount; ++i) {
            VALIDATE_REQUIRED_HANDLE(pBindInfos[i].memory);
        }
        VkResult result = vk->vkBindBufferMemory2KHR(device, bindInfoCount, pBindInfos);

        if (result == VK_SUCCESS) {
            std::lock_guard<std::mutex> lock(mMutex);
            for (uint32_t i = 0; i < bindInfoCount; ++i) {
                setBufferMemoryBindInfoLocked(device, pBindInfos[i].buffer, pBindInfos[i].memory,
                                              pBindInfos[i].memoryOffset);
            }
        }

        return result;
    }

    VkResult on_vkCreateImage(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkDevice> boxed_device, const VkImageCreateInfo* pCreateInfo,
                              const VkAllocationCallbacks*, VkImage* pImage, bool boxImage = true) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        if (pCreateInfo->format == VK_FORMAT_UNDEFINED) {
            // VUID-VkImageCreateInfo-pNext-01975:
            // If the pNext chain does not include a VkExternalFormatANDROID structure, or does
            // and its externalFormat member is 0, the format must not be VK_FORMAT_UNDEFINED.
            //
            // VkExternalFormatANDROID usages should be replaced with Vulkan formats on the guest
            // side during image creation. We don't support external formats on the host side and
            // format should be valid at this stage. This error indicates usage of an unsupported
            // external format, or an old system image.
            // We handle this here to better report the error and avoid crashes in the driver.
            GFXSTREAM_ERROR(
                "vkCreateImage called with VK_FORMAT_UNDEFINED, external format is not supported.");
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        // Change creation parameters before the validation checks below as the
        // creation format and its device properties may change
        const bool needDecompression = deviceInfo->needEmulatedDecompression(pCreateInfo->format);
        std::unique_ptr<CompressedImageInfo> cmpInfo = nullptr;
        VkImageCreateInfo decompInfo;
        if (needDecompression) {
            cmpInfo = std::make_unique<CompressedImageInfo>(device, *pCreateInfo,
                                                            deviceInfo->decompPipelines.get());
            decompInfo = cmpInfo->getOutputCreateInfo(*pCreateInfo);
            pCreateInfo = &decompInfo;
        }

        // We do some validation to avoid undefined behaviors, for stability.
        // This is needed mainly for Metal backend, as the invalid usage leads
        // to driver crashes, but it's also required for software backend to avoid
        // integer overflows and potential vulnerabilities.
        if (pCreateInfo->imageType == VK_IMAGE_TYPE_2D &&
            (pCreateInfo->extent.width > deviceInfo->maxImageDimension2D ||
             pCreateInfo->extent.height > deviceInfo->maxImageDimension2D)) {
            GFXSTREAM_WARNING(
                "vkCreateImage: requested image dimensions (%u x %u) "
                "exceed maxImageDimension2D limit (%u).",
                pCreateInfo->extent.width, pCreateInfo->extent.height,
                deviceInfo->maxImageDimension2D);
            return VK_ERROR_VALIDATION_FAILED;
        }

        std::unique_ptr<AndroidNativeBufferInfo> anbInfo = nullptr;
        const VkNativeBufferANDROID* nativeBufferANDROID =
            vk_find_struct<VkNativeBufferANDROID>(pCreateInfo);

        // Enable transfer source and destination usage flags for snapshotting when
        // supported by the driver. It is required for some implementations that don't
        // enable these flags by default.
        const VkImageUsageFlags preSnapshotUsage = pCreateInfo->usage;
        VkImageCreateInfo snapshotCreateInfo;
        if (canAddSnapshotTransferUsageLocked(*deviceInfo, pCreateInfo)) {
            snapshotCreateInfo = withSnapshotTransferUsage(pool, *pCreateInfo);
            pCreateInfo = &snapshotCreateInfo;
        }

        VkImageCreateInfo effectiveCreateInfo = *pCreateInfo;
        VkExternalMemoryHandleTypeFlags externalHandleTypes = 0;
        if (const auto* extMemCreateInfo =
                vk_find_struct<VkExternalMemoryImageCreateInfo>(pCreateInfo)) {
            externalHandleTypes = extMemCreateInfo->handleTypes;
        }
        VkResult createRes = VK_SUCCESS;

        if (nativeBufferANDROID) {
            auto* physicalDeviceInfo =
                gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
            if (!physicalDeviceInfo) {
                return VK_ERROR_DEVICE_LOST;
            }

            const VkPhysicalDeviceMemoryProperties& memoryProperties =
                physicalDeviceInfo->memoryPropertiesHelper->getHostMemoryProperties();

            anbInfo = AndroidNativeBufferInfo::create(
                m_vkEmulation, vk, device, *pool, pCreateInfo, nativeBufferANDROID, nullptr,
                &memoryProperties, deviceInfo->debugUtilsHelper);
            if (anbInfo == nullptr) {
                createRes = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }

            if (createRes == VK_SUCCESS) {
                *pImage = anbInfo->getImage();
            }
        } else {
            createRes = vk->vkCreateImage(device, pCreateInfo, nullptr, pImage);
            if (createRes != VK_SUCCESS && usesPerFormatDmaBufFallback(pCreateInfo->format) &&
                (externalHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) != 0) {
                if (pCreateInfo->imageType == VK_IMAGE_TYPE_2D &&
                    pCreateInfo->tiling == VK_IMAGE_TILING_OPTIMAL && m_vkEmulation &&
                    m_vkEmulation->getDmaBufFallbackTilingForFormat(pCreateInfo->format) ==
                        VK_IMAGE_TILING_LINEAR) {
                    VkImageCreateInfo linearCreateInfo = *pCreateInfo;
                    linearCreateInfo.tiling = VK_IMAGE_TILING_LINEAR;
                    linearCreateInfo.flags &=
                        ~static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
                    if (vk->vkCreateImage(device, &linearCreateInfo, nullptr, pImage) ==
                        VK_SUCCESS) {
                        createRes = VK_SUCCESS;
                        effectiveCreateInfo = linearCreateInfo;
                        pCreateInfo = &effectiveCreateInfo;
                    }
                }
                if (createRes != VK_SUCCESS &&
                    pCreateInfo->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
                    hasDeviceExtension(device, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
                    const VkResult fallbackRes = CreateImageWithLinearDrmModifierFallback(
                        vk, device, *pCreateInfo, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                        pImage, &effectiveCreateInfo);
                    if (fallbackRes == VK_SUCCESS) {
                        createRes = VK_SUCCESS;
                        externalHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                        pCreateInfo = &effectiveCreateInfo;
                    }
                }
            }
        }

        if (createRes != VK_SUCCESS) return createRes;

        if (needDecompression) {
            cmpInfo->setOutputImage(*pImage);
            cmpInfo->createCompressedMipmapImages(vk, *pCreateInfo);

            if (deviceInfo->useAstcCpuDecompression && cmpInfo->isAstc()) {
                VulkanDispatch* instanceDispatch = m_vk;
                if (auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice)) {
                    if (auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance)) {
                        if (auto* ivk = dispatch_VkInstance(instanceInfo->boxed)) {
                            instanceDispatch = ivk;
                        }
                    }
                }
                cmpInfo->initAstcCpuDecompression(instanceDispatch, deviceInfo->physicalDevice);
            }
        }

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mImageInfo, *pImage);
        auto& imageInfo = mImageInfo[*pImage];
        imageInfo.device = device;
        imageInfo.compressInfo = std::move(cmpInfo);
        imageInfo.imageCreateInfoShallow = vk_make_orphan_copy(*pCreateInfo);
        imageInfo.preSnapshotUsage = preSnapshotUsage;
        imageInfo.layout = pCreateInfo->initialLayout;
        imageInfo.anbInfo = std::move(anbInfo);
        imageInfo.externalHandleTypes = externalHandleTypes;
#ifdef __ANDROID__
        // Deferred image layout, see ImageInfo::DeferredLayoutInfo. Only for supported 1-mip,
        // 1-layer AHB-external images we are not already backing another way: the ANB path owns
        // its own buffer, and for compressed images updateImageMemoryRequirementsLocked()
        // overwrites them anyway.
        if (m_vkEmulation && IsDeferredLayoutAhbSupported(pCreateInfo) &&
            (imageInfo.externalHandleTypes &
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) &&
            !imageInfo.anbInfo && !imageInfo.compressInfo) {
            VkMemoryRequirements probeReqs = {};
            vk->vkGetImageMemoryRequirements(device, *pImage, &probeReqs);
            // Only intervene where the driver actually refused to answer. A driver that reports a
            // real size and valid memoryTypeBits needs no help from us, and substituting there
            // would be a regression. Some drivers report size=0 (linear) or memoryTypeBits=0
            // (optimal) until the AHB is bound.
            if (probeReqs.size == 0 || probeReqs.memoryTypeBits == 0) {
                if (auto cached = m_vkEmulation->findCachedDeferredLayout(pCreateInfo)) {
                    imageInfo.deferredLayout.size = cached->size;
                    imageInfo.deferredLayout.alignment =
                        probeReqs.alignment ? probeReqs.alignment : cached->alignment;
                    imageInfo.deferredLayout.memoryTypeBits = cached->memoryTypeBits;
                    imageInfo.deferredLayout.rowPitch = cached->rowPitch;
                } else if (AHardwareBuffer* rawAhb = m_vkEmulation->allocAhb(pCreateInfo)) {
                    VkAndroidHardwareBufferPropertiesANDROID ahbProps = {
                        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
                        .pNext = nullptr,
                    };
                    VkResult propsRes =
                        vk->vkGetAndroidHardwareBufferPropertiesANDROID(device, rawAhb, &ahbProps);
                    if (propsRes == VK_SUCCESS && ahbProps.allocationSize > 0) {
                        AHardwareBuffer_Desc ahbDesc = {};
                        AHardwareBuffer_describe(rawAhb, &ahbDesc);
                        const uint32_t bytesPerPixel =
                            vk_util::ahbFormatBytesPerPixel(ahbDesc.format);
                        const CachedAhbLayout layout = {
                            .size = ahbProps.allocationSize,
                            .alignment = probeReqs.alignment ? probeReqs.alignment : 1,
                            .memoryTypeBits = ahbProps.memoryTypeBits,
                            .rowPitch = static_cast<VkDeviceSize>(ahbDesc.stride) * bytesPerPixel,
                        };
                        imageInfo.deferredLayout.size = layout.size;
                        imageInfo.deferredLayout.alignment = layout.alignment;
                        imageInfo.deferredLayout.memoryTypeBits = layout.memoryTypeBits;
                        imageInfo.deferredLayout.rowPitch = layout.rowPitch;
                        m_vkEmulation->recordCachedDeferredLayout(pCreateInfo, layout);
                        // Transfer single ownership of rawAhb so a matching ColorBuffer allocation
                        // can adopt it instead of calling AHardwareBuffer_allocate() a second time.
                        m_vkEmulation->stashPendingDeferredLayoutAhb(pCreateInfo, rawAhb);
                        GFXSTREAM_INFO(
                            "DL-AHB tracked image=%p size=%llu typeBits=0x%x rowPitch=%llu "
                            "ahbStridePx=%u (driver said size=%llu typeBits=0x%x)",
                            (void*)*pImage, (unsigned long long)imageInfo.deferredLayout.size,
                            imageInfo.deferredLayout.memoryTypeBits,
                            (unsigned long long)imageInfo.deferredLayout.rowPitch, ahbDesc.stride,
                            (unsigned long long)probeReqs.size, probeReqs.memoryTypeBits);
                    } else {
                        GFXSTREAM_ERROR(
                            "DL-AHB properties query failed (res=%d size=%llu); leaving "
                            "requirements untouched",
                            (int)propsRes, (unsigned long long)ahbProps.allocationSize);
                        AHardwareBuffer_release(rawAhb);
                    }
                } else {
                    GFXSTREAM_ERROR("DL-AHB allocAhb failed for image=%p", (void*)*pImage);
                }
            }
        }
#endif

        if (boxImage) {
            imageInfo.boxed = new_boxed_non_dispatchable_VkImage(*pImage);
            *pImage = imageInfo.boxed.value();
        }
        return createRes;
    }

    void destroyImageWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                       VkImage image, ImageInfo& imageInfo,
                                       DeviceOpTracker* deviceOpTracker) {
        bool optimalImageHandled = false;
        if (auto* shadowed = std::get_if<ImageInfo::ShadowedImageMemory>(&imageInfo.memoryState)) {
            const bool destroyOptimalImage =
                !imageInfo.anbInfo &&
                (!imageInfo.compressInfo || image != imageInfo.compressInfo->outputImage());
            prunePendingUses(shadowed->pendingUses);
            const bool deferDestroy = deviceOpTracker && !shadowed->pendingUses.empty();
            if (deferDestroy) {
                if (shadowed->linearImage != VK_NULL_HANDLE) {
                    deviceOpTracker->AddPendingGarbage(shadowed->pendingUses,
                                                       shadowed->linearImage);
                }
                if (destroyOptimalImage) {
                    deviceOpTracker->AddPendingGarbage(shadowed->pendingUses, image);
                    optimalImageHandled = true;
                }
                if (shadowed->optimalImageMemory != VK_NULL_HANDLE) {
                    deviceOpTracker->AddPendingGarbage(shadowed->pendingUses,
                                                       shadowed->optimalImageMemory);
                }
                deviceOpTracker->PollAndProcessGarbage();
            } else {
                if (shadowed->linearImage != VK_NULL_HANDLE) {
                    deviceDispatch->vkDestroyImage(device, shadowed->linearImage, nullptr);
                }
                if (destroyOptimalImage) {
                    deviceDispatch->vkDestroyImage(device, image, nullptr);
                    optimalImageHandled = true;
                }
                if (shadowed->optimalImageMemory != VK_NULL_HANDLE) {
                    deviceDispatch->vkFreeMemory(device, shadowed->optimalImageMemory, nullptr);
                }
            }
            imageInfo.memoryState = std::monostate{};
            decrementShadowedImageCount();
        }
        if (!imageInfo.anbInfo) {
            if (!optimalImageHandled &&
                (!imageInfo.compressInfo || image != imageInfo.compressInfo->outputImage())) {
                deviceDispatch->vkDestroyImage(device, image, nullptr);
            }
            if (imageInfo.compressInfo) {
                imageInfo.compressInfo->destroy(deviceDispatch);
                imageInfo.compressInfo.reset();
            }
        }

        imageInfo.anbInfo.reset();
    }

    void unbindFromOptimalImageLocked(MemoryInfo* memoryInfo, VkImage image) {
        memoryInfo->optimalImageMemoryRanges.erase(image);
    }

    void bindToOptimalImageLocked(MemoryInfo* memoryInfo, VkImage image, VkDeviceSize offset,
                                  VkDeviceSize size) {
        memoryInfo->optimalImageMemoryRanges[image] = {offset, size};
    }

    void recordImageMemoryBindLocked(VkDevice device, VulkanDispatch* vk, VkImage image,
                                     ImageInfo* imageInfo, MemoryInfo* memoryInfo,
                                     VkDeviceMemory memory, VkDeviceSize memoryOffset)
        REQUIRES(mMutex) {
        if (!std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState)) {
            imageInfo->memoryState = ImageInfo::NormalImageMemory{.memory = memory};
        }
        imageInfo->memoryOffset = memoryOffset;
        if (imageInfo->imageCreateInfoShallow.tiling == VK_IMAGE_TILING_OPTIMAL &&
            !imageInfo->anbInfo &&
            !std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState)) {
            VkMemoryRequirements memReqs = {};
            if (vk && vk->vkGetImageMemoryRequirements) {
                vk->vkGetImageMemoryRequirements(device, image, &memReqs);
            }
            updateImageMemoryRequirementsLocked(device, image, &memReqs);
            imageInfo->memorySize = memReqs.size;
            if (imageInfo->memorySize > 0) {
                bindToOptimalImageLocked(memoryInfo, image, memoryOffset, imageInfo->memorySize);
            }
        }
    }

    void destroyImageLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkImage image)
        REQUIRES(mMutex) {
        auto imageInfoIt = mImageInfo.find(image);
        if (imageInfoIt == mImageInfo.end()) return;
        auto& imageInfo = imageInfoIt->second;

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        DeviceOpTracker* deviceOpTracker =
            (deviceInfo && deviceInfo->deviceOpTracker) ? deviceInfo->deviceOpTracker.get()
                                                        : nullptr;
        VkDeviceMemory boundMemory = imageInfo.getBoundMemory();
        destroyImageWithExclusiveInfo(device, deviceDispatch, image, imageInfo, deviceOpTracker);
        if (boundMemory != VK_NULL_HANDLE) {
            auto* memoryInfo = gfxstream::base::find(mMemoryInfo, boundMemory);
            if (memoryInfo) {
                unbindFromOptimalImageLocked(memoryInfo, image);
            }
        }

        mImageInfo.erase(image);
    }

    void on_vkDestroyImage(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                           Boxed<VkDevice> boxed_device, VkImage image, const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyImageLocked(device, deviceDispatch, image);
    }

    VkResult performBindImageMemoryDeferredAhb(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               Boxed<VkDevice> boxed_device,
                                               const VkBindImageMemoryInfo* bimi) {
        auto original_underlying_image = bimi->image;
        auto original_boxed_image = unboxed_to_boxed_non_dispatchable_VkImage(original_underlying_image);

        if (!original_boxed_image) {
            GFXSTREAM_ERROR("Original boxed image not found for deferred AHB bind.");
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        VkImageCreateInfo ici = {};
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* imageInfo = gfxstream::base::find(mImageInfo, original_underlying_image);
            if (!imageInfo) {
                GFXSTREAM_ERROR("Image for deferred AHB bind does not exist.");
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }

            ici = imageInfo->imageCreateInfoShallow;
        }

        ici.pNext = vk_find_struct<VkNativeBufferANDROID>(bimi);
        if (!ici.pNext) {
            GFXSTREAM_FATAL("Missing VkNativeBufferANDROID for deferred AHB bind.");
        }

        VkImage underlying_replacement_image = VK_NULL_HANDLE;
        VkResult result = on_vkCreateImage(pool, apiCallHandle, boxed_device, &ici, nullptr,
                                           &underlying_replacement_image, false);
        if (result != VK_SUCCESS) {
            GFXSTREAM_ERROR("Failed to create image for deferred AHB bind.");
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        on_vkDestroyImage(pool, apiCallHandle, boxed_device, original_underlying_image, nullptr);

        {
            std::lock_guard<std::mutex> lock(mMutex);

            set_boxed_non_dispatchable_VkImage(original_boxed_image, underlying_replacement_image);
            const_cast<VkBindImageMemoryInfo*>(bimi)->image = underlying_replacement_image;
            const_cast<VkBindImageMemoryInfo*>(bimi)->memory = nullptr;
        }

        return VK_SUCCESS;
    }

    // See `ImageInfo::ShadowedImageMemory`.
    bool needsShadowImageBindLocked(VulkanDispatch* vk, VkDevice device,
                                    const MemoryInfo* memoryInfo, VkImage image,
                                    const ImageInfo* imageInfo) REQUIRES(mMutex) {
        if (!memoryInfo->boundColorBuffer.has_value() || imageInfo->compressInfo != nullptr ||
            imageInfo->anbInfo != nullptr) {
            return false;
        }

        auto colorBufferInfoOpt = m_vkEmulation->getColorBufferInfo(*memoryInfo->boundColorBuffer);
        if (!colorBufferInfoOpt) {
            return false;
        }
        auto& colorBufferInfo = *colorBufferInfoOpt;

        // Android AHardwareBuffer image imports (STREAM_HANDLE_TYPE_PLATFORM_AHB) require
        // VkMemoryDedicatedAllocateInfo bound to the original guest image
        // (VUID-VkMemoryAllocateInfo-pNext-02390 / VUID-vkBindImageMemory-memory-01509), so do
        // not redirect or shadow-bind them with guest-imported memory.
        if (colorBufferInfo.memory.handleInfo.has_value() &&
            colorBufferInfo.memory.handleInfo->streamHandleType ==
                STREAM_HANDLE_TYPE_PLATFORM_AHB) {
            return false;
        }

        const bool colorBufferIsLinearlyTiled =
            (colorBufferInfo.memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 ||
            colorBufferInfo.imageCreateInfoShallow.tiling == VK_IMAGE_TILING_LINEAR ||
            colorBufferInfo.imageCreateInfoShallow.tiling ==
                VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;

        VkMemoryRequirements imageMemoryRequirements{};
        getImageMemoryRequirements(vk, device, image, imageInfo->imageCreateInfoShallow.tiling,
                                   &imageMemoryRequirements);

        const bool guestSuppliedMemorySupportsImageUsages =
            memoryInfo->memoryIndex < VK_MAX_MEMORY_TYPES &&
            (imageMemoryRequirements.memoryTypeBits & (1u << memoryInfo->memoryIndex)) != 0;
        const bool colorBufferUsesDrmModifier =
            colorBufferInfo.imageCreateInfoShallow.tiling ==
            VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        const bool guestSuppliedImageIsLinearlyTiled =
            colorBufferUsesDrmModifier
                ? (imageInfo->imageCreateInfoShallow.tiling ==
                   VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
                : (imageInfo->imageCreateInfoShallow.tiling == VK_IMAGE_TILING_LINEAR);

        if (guestSuppliedMemorySupportsImageUsages &&
            (!colorBufferIsLinearlyTiled || guestSuppliedImageIsLinearlyTiled)) {
            return false;
        }

        return true;
    }

    // See `ImageInfo::ShadowedImageMemory`.
    bool performShadowImageBindLocked(VulkanDispatch* vk, VkDevice device,
                                      const DeviceInfo* deviceInfo,
                                      const MemoryInfo* memoryInfo, VkImage* image,
                                      ImageInfo** imageInfo, VkDeviceMemory memory,
                                      VkDeviceSize memoryOffset) REQUIRES(mMutex) {
        VkExternalMemoryHandleTypeFlags externalHandleTypes = (*imageInfo)->externalHandleTypes;
        if (m_vkEmulation) {
            externalHandleTypes |= static_cast<VkExternalMemoryHandleTypeFlags>(
                m_vkEmulation->getDefaultExternalMemoryHandleType());
            if (m_vkEmulation->supportsDmaBuf()) {
                externalHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            }
            if (memoryInfo->boundColorBuffer.has_value()) {
                auto cbInfoOpt = m_vkEmulation->getColorBufferInfo(*memoryInfo->boundColorBuffer);
                if (cbInfoOpt && cbInfoOpt->memory.handleInfo &&
                    cbInfoOpt->memory.handleInfo->streamHandleType ==
                        STREAM_HANDLE_TYPE_MEM_DMABUF) {
                    externalHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                }
            }
        }

        const auto* physicalDeviceInfo =
            gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        const auto* instanceInfo =
            physicalDeviceInfo ? gfxstream::base::find(mInstanceInfo, physicalDeviceInfo->instance)
                               : nullptr;
        VulkanDispatch* ivk = (instanceInfo && instanceInfo->boxed)
                                  ? dispatch_VkInstance(instanceInfo->boxed)
                                  : m_vk;

        // ColorBuffer-backed images skip saveImageContent() during snapshot save, so omit any
        // snapshot transfer usage flags that were injected only for VK_IMAGE_TILING_OPTIMAL.
        const VkImageUsageFlags replacementUsage =
            (*imageInfo)->preSnapshotUsage.value_or((*imageInfo)->imageCreateInfoShallow.usage);
        const bool guestSuppliedImageHasColorAttachmentUsage =
            (replacementUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
        VkFormatProperties formatProps = {};
        if (ivk && ivk->vkGetPhysicalDeviceFormatProperties) {
            ivk->vkGetPhysicalDeviceFormatProperties(deviceInfo->physicalDevice,
                                                     (*imageInfo)->imageCreateInfoShallow.format,
                                                     &formatProps);
        }
        const bool hostSupportsLinearColorAttachment =
            (formatProps.linearTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
        const bool canReplaceWithLinearImage =
            (*imageInfo)->compressInfo == nullptr && (*imageInfo)->anbInfo == nullptr &&
            (*imageInfo)->imageCreateInfoShallow.imageType == VK_IMAGE_TYPE_2D &&
            (*imageInfo)->imageCreateInfoShallow.mipLevels == 1 &&
            (*imageInfo)->imageCreateInfoShallow.arrayLayers == 1 &&
            (*imageInfo)->imageCreateInfoShallow.samples == VK_SAMPLE_COUNT_1_BIT &&
            (!guestSuppliedImageHasColorAttachmentUsage || hostSupportsLinearColorAttachment);
        if (canReplaceWithLinearImage) {
            VkExternalMemoryImageCreateInfo extImageCi = {
                .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .handleTypes = externalHandleTypes,
            };
            VkImageCreateInfo linearCi = (*imageInfo)->imageCreateInfoShallow;
            linearCi.pNext = &extImageCi;
            linearCi.tiling = VK_IMAGE_TILING_LINEAR;
            linearCi.usage = replacementUsage;

            VkImage replacementImage = VK_NULL_HANDLE;
            if (vk->vkCreateImage(device, &linearCi, nullptr, &replacementImage) == VK_SUCCESS) {
                VkMemoryRequirements linearReqs{};
                vk->vkGetImageMemoryRequirements(device, replacementImage, &linearReqs);
                if (memoryInfo->memoryIndex < VK_MAX_MEMORY_TYPES &&
                    (linearReqs.memoryTypeBits & (1u << memoryInfo->memoryIndex)) != 0 &&
                    linearReqs.alignment > 0 &&
                    (memoryOffset % linearReqs.alignment) == 0 &&
                    memoryOffset <= memoryInfo->size &&
                    linearReqs.size <= (memoryInfo->size - memoryOffset) &&
                    vk->vkBindImageMemory(device, replacementImage, memory, memoryOffset) ==
                        VK_SUCCESS) {
                    Boxed<VkImage> boxedImage = (*imageInfo)->boxed;
                    if (!boxedImage) {
                        boxedImage = unboxed_to_boxed_non_dispatchable_VkImage(*image);
                    }
                    ImageInfo movedInfo = std::move(**imageInfo);
                    movedInfo.imageCreateInfoShallow.tiling = VK_IMAGE_TILING_LINEAR;
                    movedInfo.imageCreateInfoShallow.usage = replacementUsage;
                    movedInfo.memoryState = ImageInfo::NormalImageMemory{.memory = memory};
                    vk->vkDestroyImage(device, *image, nullptr);
                    mImageInfo.erase(*image);
                    mImageInfo[replacementImage] = std::move(movedInfo);
                    if (boxedImage) {
                        set_boxed_non_dispatchable_VkImage(boxedImage, replacementImage);
                    }
                    *image = replacementImage;
                    *imageInfo = gfxstream::base::find(mImageInfo, *image);
                    return true;
                }
                vk->vkDestroyImage(device, replacementImage, nullptr);
            }
        }

        VkMemoryDedicatedRequirements optimalDedicatedReqs = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
            .pNext = nullptr,
        };
        VkMemoryRequirements2 optimalReqs2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .pNext = &optimalDedicatedReqs,
        };
        VkMemoryRequirements imageMemoryRequirements{};
        const VkImageMemoryRequirementsInfo2 reqsInfo2 = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
            .pNext = nullptr,
            .image = *image,
        };
        if (vk->vkGetImageMemoryRequirements2) {
            vk->vkGetImageMemoryRequirements2(device, &reqsInfo2, &optimalReqs2);
            imageMemoryRequirements = optimalReqs2.memoryRequirements;
        } else if (vk->vkGetImageMemoryRequirements2KHR) {
            vk->vkGetImageMemoryRequirements2KHR(device, &reqsInfo2, &optimalReqs2);
            imageMemoryRequirements = optimalReqs2.memoryRequirements;
        } else {
            vk->vkGetImageMemoryRequirements(device, *image, &imageMemoryRequirements);
        }

        std::optional<uint32_t> optimalMemTypeIdx;
        if (physicalDeviceInfo && physicalDeviceInfo->memoryPropertiesHelper) {
            const auto& hostMemProps =
                physicalDeviceInfo->memoryPropertiesHelper->getHostMemoryProperties();
            std::optional<uint32_t> deviceLocalNonCoherent;
            std::optional<uint32_t> deviceLocalAny;
            for (uint32_t i = 0; i < hostMemProps.memoryTypeCount; ++i) {
                if ((imageMemoryRequirements.memoryTypeBits & (1u << i)) == 0) {
                    continue;
                }
                const VkMemoryPropertyFlags flags = hostMemProps.memoryTypes[i].propertyFlags;
                if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) {
                    continue;
                }
                // Prefer pure DEVICE_LOCAL (matching VkEmulation::getValidMemoryTypeIndex):
                // drivers such as MoltenVK reject dedicated allocations of HOST_COHERENT memory
                // for VK_IMAGE_TILING_OPTIMAL images.
                if (flags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
                    optimalMemTypeIdx = i;
                    break;
                }
                if (!deviceLocalNonCoherent.has_value() &&
                    (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
                    deviceLocalNonCoherent = i;
                }
                if (!deviceLocalAny.has_value()) {
                    deviceLocalAny = i;
                }
            }
            if (!optimalMemTypeIdx.has_value()) {
                optimalMemTypeIdx =
                    deviceLocalNonCoherent.has_value() ? deviceLocalNonCoherent : deviceLocalAny;
            }
        }
        if (!optimalMemTypeIdx.has_value()) {
            for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; ++i) {
                if (imageMemoryRequirements.memoryTypeBits & (1u << i)) {
                    optimalMemTypeIdx = i;
                    break;
                }
            }
        }
        if (!optimalMemTypeIdx.has_value()) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: no suitable memory type for optimalImage "
                "(memoryTypeBits=0x%x)",
                imageMemoryRequirements.memoryTypeBits);
            return false;
        }

        ImageInfo::ShadowedImageMemory shadowed = {
            .linearImage = VK_NULL_HANDLE,
            .linearImageMemory = memory,
            .linearImageLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
            .optimalImage = *image,
            .optimalImageMemory = VK_NULL_HANDLE,
        };

        VkExternalMemoryImageCreateInfo extImageCi = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .handleTypes = externalHandleTypes,
        };
        VkImageCreateInfo linearImageCi = (*imageInfo)->imageCreateInfoShallow;
        linearImageCi.pNext = &extImageCi;
        linearImageCi.flags = 0;
        linearImageCi.mipLevels = 1;
        linearImageCi.arrayLayers = 1;
        linearImageCi.samples = VK_SAMPLE_COUNT_1_BIT;
        linearImageCi.tiling = VK_IMAGE_TILING_LINEAR;
        linearImageCi.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        linearImageCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        linearImageCi.queueFamilyIndexCount = 0;
        linearImageCi.pQueueFamilyIndices = nullptr;
        linearImageCi.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        VkResult createLinearRes =
            vk->vkCreateImage(device, &linearImageCi, nullptr, &shadowed.linearImage);
        if (createLinearRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: vkCreateImage(linearImage) failed: %s [%d]",
                string_VkResult(createLinearRes), createLinearRes);
            return false;
        }

        VkMemoryRequirements linearImageMemoryRequirements{};
        vk->vkGetImageMemoryRequirements(device, shadowed.linearImage,
                                         &linearImageMemoryRequirements);
        if (memoryInfo->memoryIndex >= VK_MAX_MEMORY_TYPES ||
            (linearImageMemoryRequirements.memoryTypeBits & (1u << memoryInfo->memoryIndex)) == 0 ||
            linearImageMemoryRequirements.alignment == 0 ||
            (memoryOffset % linearImageMemoryRequirements.alignment) != 0 ||
            memoryOffset > memoryInfo->size ||
            linearImageMemoryRequirements.size > (memoryInfo->size - memoryOffset)) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: linearImage memory requirements mismatch "
                "(reqSize=%llu, reqAlignment=%llu, reqTypeBits=0x%x, memSize=%llu, memOffset=%llu, "
                "memTypeIndex=%u)",
                (unsigned long long)linearImageMemoryRequirements.size,
                (unsigned long long)linearImageMemoryRequirements.alignment,
                linearImageMemoryRequirements.memoryTypeBits,
                (unsigned long long)memoryInfo->size, (unsigned long long)memoryOffset,
                memoryInfo->memoryIndex);
            vk->vkDestroyImage(device, shadowed.linearImage, nullptr);
            return false;
        }

        VkResult bindLinearRes = vk->vkBindImageMemory(
            device, shadowed.linearImage, shadowed.linearImageMemory, memoryOffset);
        if (bindLinearRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: vkBindImageMemory(linearImage) failed: %s [%d]",
                string_VkResult(bindLinearRes), bindLinearRes);
            vk->vkDestroyImage(device, shadowed.linearImage, nullptr);
            return false;
        }

        const VkMemoryDedicatedAllocateInfo dedicatedAllocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .pNext = nullptr,
            .image = shadowed.optimalImage,
            .buffer = VK_NULL_HANDLE,
        };
        const bool useDedicatedAlloc = optimalDedicatedReqs.requiresDedicatedAllocation ||
                                       optimalDedicatedReqs.prefersDedicatedAllocation;
        const VkMemoryAllocateInfo optimalAllocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = useDedicatedAlloc ? &dedicatedAllocInfo : nullptr,
            .allocationSize = imageMemoryRequirements.size,
            .memoryTypeIndex = *optimalMemTypeIdx,
        };
        VkResult allocOptimalRes = vk->vkAllocateMemory(device, &optimalAllocInfo, nullptr,
                                                        &shadowed.optimalImageMemory);
        if (allocOptimalRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: vkAllocateMemory(optimalImageMemory, size=%llu, "
                "typeIndex=%u) failed: %s [%d]",
                (unsigned long long)optimalAllocInfo.allocationSize,
                optimalAllocInfo.memoryTypeIndex, string_VkResult(allocOptimalRes),
                allocOptimalRes);
            vk->vkDestroyImage(device, shadowed.linearImage, nullptr);
            return false;
        }

        VkResult bindOptimalRes =
            vk->vkBindImageMemory(device, shadowed.optimalImage, shadowed.optimalImageMemory, 0);
        if (bindOptimalRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "performShadowImageBindLocked: vkBindImageMemory(optimalImage) failed: %s [%d]",
                string_VkResult(bindOptimalRes), bindOptimalRes);
            vk->vkDestroyImage(device, shadowed.linearImage, nullptr);
            vk->vkFreeMemory(device, shadowed.optimalImageMemory, nullptr);
            return false;
        }

        (*imageInfo)->memoryState = shadowed;
        mShadowedImageCount.fetch_add(1, std::memory_order_release);
        return true;
    }

    VkResult performBindImageMemory(gfxstream::base::BumpPool* pool,
                                    VkSnapshotApiCallHandle apiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkBindImageMemoryInfo* bimi) EXCLUDES(mMutex) {
        auto image = bimi->image;
        auto memory = bimi->memory;
        auto memoryOffset = bimi->memoryOffset;

        const auto* anb = vk_find_struct<VkNativeBufferANDROID>(bimi);
        if (memory == VK_NULL_HANDLE && anb != nullptr) {
            return performBindImageMemoryDeferredAhb(pool, apiCallHandle, boxed_device, bimi);
        }

        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VALIDATE_REQUIRED_HANDLE(image);
        VALIDATE_REQUIRED_HANDLE(memory);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

        auto* memoryInfo = gfxstream::base::find(mMemoryInfo, memory);
        if (!memoryInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        if (!imageInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

        if (needsShadowImageBindLocked(vk, device, memoryInfo, image, imageInfo)) {
            if (!performShadowImageBindLocked(vk, device, deviceInfo, memoryInfo, &image,
                                              &imageInfo, memory, memoryOffset)) {
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }
            const_cast<VkBindImageMemoryInfo*>(bimi)->image = image;
        } else {
            VkResult result = vk->vkBindImageMemory(device, image, memory, memoryOffset);
            if (result != VK_SUCCESS) {
                return result;
            }
            imageInfo->memoryState = ImageInfo::NormalImageMemory{.memory = memory};
        }

        imageInfo->boundColorBuffer = memoryInfo->boundColorBuffer;
        if (imageInfo->boundColorBuffer) {
            deviceInfo->debugUtilsHelper.addDebugLabel(image, "ColorBuffer:%d",
                                                       *imageInfo->boundColorBuffer);
        }
        recordImageMemoryBindLocked(device, vk, image, imageInfo, memoryInfo, memory, memoryOffset);

        if (!imageInfo->compressInfo) {
            return VK_SUCCESS;
        }

        return imageInfo->compressInfo->bindCompressedMipmapsMemory(vk, memory, memoryOffset);
    }

    VkResult on_vkBindImageMemory(gfxstream::base::BumpPool* pool,
                                  VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                  VkImage image, VkDeviceMemory memory, VkDeviceSize memoryOffset)
        EXCLUDES(mMutex) {
        VkBindImageMemoryInfo bimi = {
            .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
            .pNext = nullptr,
            .image = image,
            .memory = memory,
            .memoryOffset = memoryOffset,
        };
        return performBindImageMemory(pool, apiCallHandle, boxed_device, &bimi);
    }

    VkResult on_vkBindImageMemory2(gfxstream::base::BumpPool* pool,
                                   VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                   uint32_t bindInfoCount, const VkBindImageMemoryInfo* pBindInfos)
        EXCLUDES(mMutex) {
#ifdef CONFIG_AEMU
        if (bindInfoCount > 1 && snapshotsEnabled()) {
            if (mVerbosePrints) {
                GFXSTREAM_WARNING(
                    "vkBindImageMemory2 with more than 1 bindInfoCount not supporting snapshot");
            }
            get_gfxstream_vm_operations().set_skip_snapshot_save(true);
            get_gfxstream_vm_operations().set_skip_snapshot_save_reason(
                GFXSTREAM_SNAPSHOT_SKIP_REASON_UNSUPPORTED_VK_API);
        }
#endif

        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        bool needEmulation = false;

        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) return VK_ERROR_UNKNOWN;

            for (uint32_t i = 0; i < bindInfoCount; i++) {
                auto* imageInfo = gfxstream::base::find(mImageInfo, pBindInfos[i].image);
                if (!imageInfo) return VK_ERROR_UNKNOWN;

                const auto* anb = vk_find_struct<VkNativeBufferANDROID>(&pBindInfos[i]);
                if (anb != nullptr) {
                    needEmulation = true;
                    break;
                }

                if (imageInfo->compressInfo) {
                    needEmulation = true;
                    break;
                }

                if (pBindInfos[i].memory != VK_NULL_HANDLE) {
                    auto* memoryInfo = gfxstream::base::find(mMemoryInfo, pBindInfos[i].memory);
                    if (memoryInfo && memoryInfo->boundColorBuffer.has_value()) {
                        needEmulation = true;
                        break;
                    }
                }
            }
        }

        if (needEmulation) {
            VkResult result;
            for (uint32_t i = 0; i < bindInfoCount; i++) {
                result = performBindImageMemory(pool, apiCallHandle, boxed_device, &pBindInfos[i]);
                if (result != VK_SUCCESS) return result;
            }

            return VK_SUCCESS;
        }

        VkResult result = vk->vkBindImageMemory2(device, bindInfoCount, pBindInfos);
        if (result != VK_SUCCESS) {
            return result;
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) return VK_ERROR_UNKNOWN;

            for (uint32_t i = 0; i < bindInfoCount; i++) {
                auto* memoryInfo = gfxstream::base::find(mMemoryInfo, pBindInfos[i].memory);
                if (!memoryInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

                auto* imageInfo = gfxstream::base::find(mImageInfo, pBindInfos[i].image);
                if (!imageInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

                imageInfo->boundColorBuffer = memoryInfo->boundColorBuffer;
                if (memoryInfo->boundColorBuffer && deviceInfo->debugUtilsHelper.isEnabled()) {
                    deviceInfo->debugUtilsHelper.addDebugLabel(
                        pBindInfos[i].image, "ColorBuffer:%d", *memoryInfo->boundColorBuffer);
                }
                recordImageMemoryBindLocked(device, vk, pBindInfos[i].image, imageInfo, memoryInfo,
                                            pBindInfos[i].memory, pBindInfos[i].memoryOffset);
            }
        }

        return result;
    }

    VkResult on_vkCreateImageView(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkDevice> boxed_device, const VkImageViewCreateInfo* pCreateInfo,
                                  const VkAllocationCallbacks*, VkImageView* pView) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        if (!pCreateInfo) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        const VkImage originalImage = pCreateInfo->image;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        auto* imageInfo = gfxstream::base::find(mImageInfo, originalImage);
        if (!deviceInfo || !imageInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;
        VkImageViewCreateInfo createInfo;
        bool needEmulatedAlpha = false;
        if (deviceInfo->needEmulatedDecompression(pCreateInfo->format)) {
            if (imageInfo->compressInfo && imageInfo->compressInfo->outputImage()) {
                createInfo = *pCreateInfo;
                createInfo.format = CompressedImageInfo::getOutputFormat(pCreateInfo->format);
                needEmulatedAlpha = CompressedImageInfo::needEmulatedAlpha(pCreateInfo->format);
                createInfo.image = imageInfo->compressInfo->outputImage();
                pCreateInfo = &createInfo;
            }
        } else if (imageInfo->compressInfo) {
            if (isAstcHdr(pCreateInfo->format)) {
                GFXSTREAM_ERROR(
                    "%s: ASTC HDR image view format (%s) is not supported on emulated compressed "
                    "images.",
                    __func__, string_VkFormat(pCreateInfo->format));
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            // Image view on the compressed mipmaps
            createInfo = *pCreateInfo;
            createInfo.format =
                CompressedImageInfo::getCompressedMipmapsFormat(pCreateInfo->format);
            needEmulatedAlpha = false;
            createInfo.image = imageInfo->compressInfo->compressedMipmap(
                pCreateInfo->subresourceRange.baseMipLevel);
            if (createInfo.image == VK_NULL_HANDLE) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            createInfo.subresourceRange.baseMipLevel = 0;
            pCreateInfo = &createInfo;
        }
        if (imageInfo->anbInfo && imageInfo->anbInfo->isExternallyBacked()) {
            createInfo = *pCreateInfo;
            pCreateInfo = &createInfo;
        }

        VkResult result = vk->vkCreateImageView(device, pCreateInfo, nullptr, pView);
        if (result != VK_SUCCESS) {
            return result;
        }

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mImageViewInfo, *pView);
        auto& imageViewInfo = mImageViewInfo[*pView];
        imageViewInfo.device = device;
        imageViewInfo.image = originalImage;
        imageViewInfo.needEmulatedAlpha = needEmulatedAlpha;
        imageViewInfo.boundColorBuffer = imageInfo->boundColorBuffer;
        if (imageViewInfo.boundColorBuffer) {
            deviceInfo->debugUtilsHelper.addDebugLabel(*pView, "ColorBuffer:%d",
                                                       *imageViewInfo.boundColorBuffer);
        }

        imageViewInfo.boxed = new_boxed_non_dispatchable_VkImageView(*pView);
        *pView = imageViewInfo.boxed.value();
        return result;
    }

    void destroyImageViewWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                           VkImageView imageView, ImageViewInfo& imageViewInfo) {
        deviceDispatch->vkDestroyImageView(device, imageView, nullptr);
    }

    void destroyImageViewLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                VkImageView imageView) REQUIRES(mMutex) {
        auto imageViewInfoIt = mImageViewInfo.find(imageView);
        if (imageViewInfoIt == mImageViewInfo.end()) return;
        auto& imageViewInfo = imageViewInfoIt->second;

        destroyImageViewWithExclusiveInfo(device, deviceDispatch, imageView, imageViewInfo);

        mImageViewInfo.erase(imageView);
    }

    void on_vkDestroyImageView(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                               Boxed<VkDevice> boxed_device, VkImageView imageView,
                               const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyImageViewLocked(device, deviceDispatch, imageView);
    }

    VkResult on_vkCreateBufferView(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device, const VkBufferViewCreateInfo* pCreateInfo,
                                   const VkAllocationCallbacks*, VkBufferView* pView) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkResult result = vk->vkCreateBufferView(device, pCreateInfo, nullptr, pView);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mBufferViewInfo, *pView);
        auto& bufferViewInfo = mBufferViewInfo[*pView];
        bufferViewInfo.device = device;

        bufferViewInfo.boxed = new_boxed_non_dispatchable_VkBufferView(*pView);
        *pView = bufferViewInfo.boxed.value();
        return result;
    }

    void destroyBufferViewWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                            VkBufferView bufferView,
                                            BufferViewInfo& bufferViewInfo) {
        deviceDispatch->vkDestroyBufferView(device, bufferView, nullptr);
    }

    void destroyBufferViewLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                 VkBufferView bufferView) REQUIRES(mMutex) {
        auto bufferViewInfoIt = mBufferViewInfo.find(bufferView);
        if (bufferViewInfoIt == mBufferViewInfo.end()) return;
        auto& bufferViewInfo = bufferViewInfoIt->second;

        destroyBufferViewWithExclusiveInfo(device, deviceDispatch, bufferView, bufferViewInfo);

        mBufferViewInfo.erase(bufferView);
    }

    void on_vkDestroyBufferView(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkDevice> boxed_device, VkBufferView bufferView,
                                const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyBufferViewLocked(device, deviceDispatch, bufferView);
    }

    VkResult on_vkCreateSampler(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkDevice> boxed_device, const VkSamplerCreateInfo* pCreateInfo,
                                const VkAllocationCallbacks*, VkSampler* pSampler) {
        if (pCreateInfo->borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT ||
            pCreateInfo->borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT) {
            const VkSamplerCustomBorderColorCreateInfoEXT* customColorCI =
                vk_find_struct<VkSamplerCustomBorderColorCreateInfoEXT>(pCreateInfo);
            if (!customColorCI) {
                // Avoid invalid usage and crashes on the driver, ref: b/495478375
                GFXSTREAM_ERROR("%s: Invalid usage with missing custom border color structure.",
                                __func__);
                const_cast<VkSamplerCreateInfo*>(pCreateInfo)->borderColor =
                    VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            }
        }

        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkResult result = vk->vkCreateSampler(device, pCreateInfo, nullptr, pSampler);
        if (result != VK_SUCCESS) {
            return result;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mSamplerInfo, *pSampler);
        auto& samplerInfo = mSamplerInfo[*pSampler];
        samplerInfo.device = device;
        deepcopy_VkSamplerCreateInfo(&samplerInfo.pool, VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                     pCreateInfo, &samplerInfo.createInfo);
        // We emulate RGB with RGBA for some compressed textures, which does not
        // handle transparent border correctly.
        samplerInfo.needEmulatedAlpha =
            (pCreateInfo->addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
             pCreateInfo->addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
             pCreateInfo->addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) &&
            (pCreateInfo->borderColor == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK ||
             pCreateInfo->borderColor == VK_BORDER_COLOR_INT_TRANSPARENT_BLACK ||
             pCreateInfo->borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT ||
             pCreateInfo->borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT);

        samplerInfo.boxed = new_boxed_non_dispatchable_VkSampler(*pSampler);
        *pSampler = samplerInfo.boxed.value();

        return result;
    }

    void destroySamplerWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                         VkSampler sampler, SamplerInfo& samplerInfo) {
        deviceDispatch->vkDestroySampler(device, sampler, nullptr);

        if (samplerInfo.emulatedborderSampler != VK_NULL_HANDLE) {
            deviceDispatch->vkDestroySampler(device, samplerInfo.emulatedborderSampler, nullptr);
        }
    }

    void destroyEventWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                       VkEvent event, EventInfo& eventInfo) {
        deviceDispatch->vkDestroyEvent(device, event, nullptr);
    }

    void destroyQueryPoolWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                           VkQueryPool queryPool, QueryPoolInfo&) {
        deviceDispatch->vkDestroyQueryPool(device, queryPool, nullptr);
    }

    void destroySamplerLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkSampler sampler)
        REQUIRES(mMutex) {
        auto samplerInfoIt = mSamplerInfo.find(sampler);
        if (samplerInfoIt == mSamplerInfo.end()) return;
        auto& samplerInfo = samplerInfoIt->second;

        destroySamplerWithExclusiveInfo(device, deviceDispatch, sampler, samplerInfo);

        mSamplerInfo.erase(samplerInfoIt);
    }

    void on_vkDestroySampler(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                             Boxed<VkDevice> boxed_device, VkSampler sampler,
                             const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroySamplerLocked(device, deviceDispatch, sampler);
    }

    VkResult exportSemaphore(
        VulkanDispatch* vk, VkDevice device, VkSemaphore semaphore, VK_EXT_SYNC_HANDLE* outHandle,
        std::optional<VkExternalSemaphoreHandleTypeFlagBits> handleType = std::nullopt)
        EXCLUDES(mMutex) {
#if defined(_WIN32)
        VkSemaphoreGetWin32HandleInfoKHR getWin32 = {
            VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR,
            0,
            semaphore,
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
        };

        return vk->vkGetSemaphoreWin32HandleKHR(device, &getWin32, outHandle);
#elif defined(__linux__)
        VkExternalSemaphoreHandleTypeFlagBits handleTypeBits =
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
        if (handleType) {
            handleTypeBits = *handleType;
        }

        VkSemaphoreGetFdInfoKHR getFd = {
            VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            0,
            semaphore,
            handleTypeBits,
        };

        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!hasDeviceExtension(device, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
                // Note: VK_KHR_external_semaphore_fd might be advertised in the guest,
                // because SYNC_FD handling is performed guest-side only. But still need
                // to error out here when handling a non-sync, opaque FD.
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }

        return vk->vkGetSemaphoreFdKHR(device, &getFd, outHandle);
#else
        return VK_ERROR_OUT_OF_HOST_MEMORY;
#endif
    }

    VkResult on_vkCreateSemaphore(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkDevice> boxed_device, const VkSemaphoreCreateInfo* pCreateInfo,
                                  const VkAllocationCallbacks*, VkSemaphore* pSemaphore) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkSemaphoreCreateInfo localCreateInfo = vk_make_orphan_copy(*pCreateInfo);
        vk_struct_chain_iterator structChainIter = vk_make_chain_iterator(&localCreateInfo);

        bool timelineSemaphore = false;
        uint64_t initialValue = 0;

        VkSemaphoreTypeCreateInfoKHR localSemaphoreTypeCreateInfo;
        if (const VkSemaphoreTypeCreateInfoKHR* semaphoreTypeCiPtr =
                vk_find_struct<VkSemaphoreTypeCreateInfoKHR>(pCreateInfo);
            semaphoreTypeCiPtr) {
            localSemaphoreTypeCreateInfo = vk_make_orphan_copy(*semaphoreTypeCiPtr);
            vk_append_struct(&structChainIter, &localSemaphoreTypeCreateInfo);

            if (localSemaphoreTypeCreateInfo.semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
                timelineSemaphore = true;
                initialValue = localSemaphoreTypeCreateInfo.initialValue;
            }
        }

        VkExportSemaphoreCreateInfoKHR localExportSemaphoreCi = {};

        /* Timeline semaphores are exportable:
         *
         * "Timeline semaphore specific external sharing capabilities can be queried using
         *  vkGetPhysicalDeviceExternalSemaphoreProperties by chaining the new
         *  VkSemaphoreTypeCreateInfoKHR structure to its pExternalSemaphoreInfo structure.
         *  This allows having a different set of external semaphore handle types supported
         *  for timeline semaphores vs. binary semaphores."
         *
         *  We just don't support this here since neither Android or Zink use this feature
         *  with timeline semaphores yet.
         */
        if (m_vkEmulation->getFeatures().VulkanExternalSync.enabled() && !timelineSemaphore) {
            localExportSemaphoreCi.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            localExportSemaphoreCi.pNext = nullptr;

            {
                std::lock_guard<std::mutex> lock(mMutex);
                auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);

                if (!deviceInfo) {
                    return VK_ERROR_DEVICE_LOST;
                }

                if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT) {
                    localExportSemaphoreCi.handleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
                } else if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                           VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
                    localExportSemaphoreCi.handleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                } else if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                           VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) {
                    localExportSemaphoreCi.handleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
                }
            }

            vk_append_struct(&structChainIter, &localExportSemaphoreCi);
        }

        VkResult res = vk->vkCreateSemaphore(device, &localCreateInfo, nullptr, pSemaphore);

        if (res != VK_SUCCESS) return res;

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mSemaphoreInfo, *pSemaphore);
        auto& semaphoreInfo = mSemaphoreInfo[*pSemaphore];
        semaphoreInfo.device = device;
        semaphoreInfo.isTimelineSemaphore = timelineSemaphore;
        semaphoreInfo.lastSignalValue = initialValue;

        semaphoreInfo.boxed = new_boxed_non_dispatchable_VkSemaphore(*pSemaphore);
        *pSemaphore = semaphoreInfo.boxed.value();

        return res;
    }

    VkResult on_vkCreateFence(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkDevice> boxed_device, const VkFenceCreateInfo* pCreateInfo,
                              const VkAllocationCallbacks*, VkFence* pFence) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkFenceCreateInfo localCreateInfo = *pCreateInfo;
        if (mSnapshotState == SnapshotState::Loading) {
            // On snapshot load we create all fences as signaled then reset those that are not.
            localCreateInfo.flags |= VK_FENCE_CREATE_SIGNALED_BIT;
        }

        const VkExportFenceCreateInfo* exportFenceInfoPtr =
            vk_find_struct<VkExportFenceCreateInfo>(&localCreateInfo);
        bool exportSyncFd = exportFenceInfoPtr && (exportFenceInfoPtr->handleTypes &
                                                   VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT);

        *pFence = VK_NULL_HANDLE;

        if (exportSyncFd) {
            // Remove VkExportFenceCreateInfo, since host doesn't need to create
            // an exportable fence in this case
            vk_struct_chain_remove(exportFenceInfoPtr, &localCreateInfo);
            std::lock_guard<std::mutex> lock(mMutex);
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;
            if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                return VK_ERROR_DEVICE_LOST;
            }
            VkFence reused = VK_NULL_HANDLE;
            VkResult popRes = deviceInfo->externalFencePool->pop(
                &localCreateInfo, &reused,
                [this](VkFence pooled) { return canRecycleExternalFence(pooled); },
                [deviceInfo](VkFence pooled) {
                    completePendingOpsForRecycledFence(*deviceInfo, pooled);
                });
            if (popRes != VK_SUCCESS) {
                if (popRes == VK_ERROR_DEVICE_LOST) {
                    markDeviceLostLocked(device);
                }
                return popRes;
            }
            if (reused != VK_NULL_HANDLE) {
                auto& fenceInfo = mFenceInfo[reused];
                fenceInfo = {};
                fenceInfo.device = device;
                fenceInfo.vk = vk;
                registerSyncFdFence(reused);
                fenceInfo.boxed = new_boxed_non_dispatchable_VkFence(reused);
                *pFence = fenceInfo.boxed.value();
                fenceInfo.external = true;
                fenceInfo.generation = ++mNextFenceGeneration;
                fenceInfo.pendingExportWaits = 0;
                fenceInfo.recycleWhenExportWaitsDone = false;
                fenceInfo.latestUse.reset();
                fenceInfo.setState((localCreateInfo.flags & VK_FENCE_CREATE_SIGNALED_BIT)
                                       ? FenceInfo::State::kWaitable
                                       : FenceInfo::State::kNotWaitable);
                return VK_SUCCESS;
            }
        }

        VkResult res = vk->vkCreateFence(device, &localCreateInfo, nullptr, pFence);
        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_DEVICE_LOST) {
                markDeviceLost(device);
            }
            return res;
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);

            // Create FenceInfo for *pFence.
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mFenceInfo, *pFence);
            auto& fenceInfo = mFenceInfo[*pFence];
            fenceInfo = {};
            fenceInfo.device = device;
            fenceInfo.vk = vk;

            if (exportSyncFd) {
                registerSyncFdFence(*pFence);
            }
            fenceInfo.boxed = new_boxed_non_dispatchable_VkFence(*pFence);
            *pFence = fenceInfo.boxed.value();
            fenceInfo.external = exportSyncFd;
            fenceInfo.generation = ++mNextFenceGeneration;
            fenceInfo.pendingExportWaits = 0;
            fenceInfo.recycleWhenExportWaitsDone = false;
            fenceInfo.latestUse.reset();

            if (auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
                deviceInfo && isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                fenceInfo.setState(FenceInfo::State::kDeviceLost);
            } else if (localCreateInfo.flags & VK_FENCE_CREATE_SIGNALED_BIT) {
                fenceInfo.setState(FenceInfo::State::kWaitable);
            } else {
                fenceInfo.setState(FenceInfo::State::kNotWaitable);
            }
        }

        return VK_SUCCESS;
    }

    VkResult on_vkGetFenceStatus(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, VkFence fence) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        std::shared_ptr<AsyncDeviceWaitState> waitState;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* fenceInfo = gfxstream::base::find(mFenceInfo, fence);
            if (!fenceInfo) {
                GFXSTREAM_ERROR("%s: Invalid fence %p", fence);
                return VK_SUCCESS;
            }
            if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
                waitState = devInfo->asyncWaitState;
            }
        }
        if (isWaitStateDeviceLost(waitState)) {
            return VK_ERROR_DEVICE_LOST;
        }

        VkResult res = vk->vkGetFenceStatus(device, fence);
        if (res == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(device);
        } else if (res == VK_SUCCESS) {
            syncEmulatedCoherentMemory(device, vk,
                                       CoherentEmulationSyncDirection::kInvalidateToHost);
        }
        return res;
    }

    VkResult on_vkWaitForFences(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                Boxed<VkDevice> boxed_device, uint32_t fenceCount, const VkFence* pFences,
                                VkBool32 waitAll, uint64_t timeout) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        // TODO(b/397501277): wait state checks cause test failures on old API levels
        return waitForFences(device, vk, fenceCount, pFences, waitAll, timeout, false);
    }

    VkResult on_vkResetFences(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkDevice> boxed_device, uint32_t fenceCount, const VkFence* pFences) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::vector<VkFence> cleanedFences;
        std::vector<VkFence> externalFences;

        std::vector<DeviceOpWaitable> pendingUses;
        ScopedAsyncDeviceOp asyncOp;

        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device)) {
                if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                    return VK_ERROR_DEVICE_LOST;
                }
                asyncOp = ScopedAsyncDeviceOp(deviceInfo->asyncWaitState);
                if (asyncOp.isClosing()) {
                    return VK_SUCCESS;
                }
            }

            for (uint32_t i = 0; i < fenceCount; i++) {
                VkFence fence = pFences[i];
                if (fence == VK_NULL_HANDLE) continue;

                auto fenceInfoIt = mFenceInfo.find(fence);
                if (fenceInfoIt == mFenceInfo.end()) {
                    GFXSTREAM_ERROR("Invalid fence handle: %p!", pFences[i]);
                    continue;
                }
                FenceInfo& fenceInfo = fenceInfoIt->second;

                if (fenceInfo.latestUse) {
                    if (!IsDone(*fenceInfo.latestUse)) {
                        pendingUses.emplace_back(*fenceInfo.latestUse);
                    }
                    fenceInfo.latestUse.reset();
                }

                if (fenceInfo.external) {
                    externalFences.push_back(fence);
                } else {
                    // Reset all fences' states to kNotWaitable.
                    cleanedFences.push_back(fence);
                    fenceInfo.setState(FenceInfo::State::kNotWaitable);
                    fenceInfo.generation = ++mNextFenceGeneration;
                }
            }
        }

        // Ensure that any host operations that reference this fence have completed
        // before resetting.
        std::shared_ptr<const ProcessResources> processResources = getCurrentProcessResources();
        uint32_t spinCount = 0;
        while (!pendingUses.empty()) {
            if (asyncOp.isDeviceLost()) {
                GFXSTREAM_WARNING(
                    "on_vkResetFences: aborting wait for %zu pending fence uses on VkDevice:%p "
                    "because device is lost.",
                    pendingUses.size(), device);
                return VK_ERROR_DEVICE_LOST;
            }
            if (asyncOp.isClosing()) {
                GFXSTREAM_WARNING(
                    "on_vkResetFences: aborting wait for %zu pending fence uses on VkDevice:%p "
                    "because device is closing.",
                    pendingUses.size(), device);
                return VK_SUCCESS;
            }
            if (processResources && processResources->isGuestProcessDead()) {
                GFXSTREAM_WARNING(
                    "on_vkResetFences: aborting wait for %zu pending fence uses on VkDevice:%p "
                    "because guest process is dead.",
                    pendingUses.size(), device);
                return VK_SUCCESS;
            }
            {
                std::lock_guard<std::mutex> lock(mMutex);

                auto deviceInfoIt = mDeviceInfo.find(device);
                if (deviceInfoIt == mDeviceInfo.end()) {
                    if (asyncOp.isDeviceLost()) {
                        GFXSTREAM_WARNING(
                            "on_vkResetFences: aborting wait for %zu pending fence uses on "
                            "VkDevice:%p because device is lost.",
                            pendingUses.size(), device);
                        return VK_ERROR_DEVICE_LOST;
                    }
                    if (asyncOp.isClosing()) {
                        GFXSTREAM_WARNING(
                            "on_vkResetFences: aborting wait for %zu pending fence uses on "
                            "VkDevice:%p because device is closing.",
                            pendingUses.size(), device);
                        return VK_SUCCESS;
                    }
                    GFXSTREAM_ERROR("Invalid VkDevice:%p!", device);
                    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                }
                DeviceInfo& deviceInfo = deviceInfoIt->second;
                if (asyncOp.isDeviceLost() || isWaitStateDeviceLost(deviceInfo.asyncWaitState)) {
                    GFXSTREAM_WARNING(
                        "on_vkResetFences: aborting wait for %zu pending fence uses on "
                        "VkDevice:%p because device is lost.",
                        pendingUses.size(), device);
                    return VK_ERROR_DEVICE_LOST;
                }
                if (asyncOp.isClosing()) {
                    GFXSTREAM_WARNING(
                        "on_vkResetFences: aborting wait for %zu pending fence uses on "
                        "VkDevice:%p because device is closing.",
                        pendingUses.size(), device);
                    return VK_SUCCESS;
                }

                if (!deviceInfo.deviceOpTracker) {
                    GFXSTREAM_ERROR("VkDevice:%p missing op tracker?", device);
                    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                }
                deviceInfo.deviceOpTracker->PollAndProcessGarbage();
            }

            pendingUses.erase(
                std::remove_if(pendingUses.begin(),
                               pendingUses.end(),
                               [](const DeviceOpWaitable& waitable) {
                                    return IsDone(waitable);
                               }),
                pendingUses.end());

            if (!pendingUses.empty()) {
                if (++spinCount > 100) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } else {
                    std::this_thread::yield();
                }
            }
        }

        if (asyncOp.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (asyncOp.isClosing()) {
            GFXSTREAM_WARNING(
                "on_vkResetFences: skipping vkResetFences on VkDevice:%p because device is "
                "closing.",
                device);
            return VK_SUCCESS;
        }

        if (!cleanedFences.empty()) {
            VkResult res = vk->vkResetFences(device, (uint32_t)cleanedFences.size(),
                                             cleanedFences.data());
            if (res != VK_SUCCESS) {
                if (res == VK_ERROR_DEVICE_LOST) {
                    markDeviceLost(device);
                }
                return res;
            }
        }

        // For external fences, we unilaterally put them in the pool to ensure they finish
        // TODO: should store creation info / pNext chain per fence and re-apply?
        VkFenceCreateInfo createInfo{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = 0,
            .flags = 0,
        };

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            if (asyncOp.isDeviceLost()) {
                return VK_ERROR_DEVICE_LOST;
            }
            if (asyncOp.isClosing()) {
                return VK_SUCCESS;
            }
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        if (asyncOp.isDeviceLost() || isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (asyncOp.isClosing()) {
            return VK_SUCCESS;
        }
        for (auto fence : externalFences) {
            auto fenceInfoIt = mFenceInfo.find(fence);
            if (fenceInfoIt == mFenceInfo.end() || !fenceInfoIt->second.boxed) {
                continue;
            }
            Boxed<VkFence> boxed_fence = fenceInfoIt->second.boxed;
            const auto poolState = pooledFenceState(fenceInfoIt->second);

            VkFence replacement = VK_NULL_HANDLE;
            VkResult popRes = deviceInfo->externalFencePool->pop(
                &createInfo, &replacement,
                [this](VkFence pooled) { return canRecycleExternalFence(pooled); },
                [deviceInfo](VkFence pooled) {
                    completePendingOpsForRecycledFence(*deviceInfo, pooled);
                });
            if (popRes != VK_SUCCESS) {
                if (popRes == VK_ERROR_DEVICE_LOST) {
                    markDeviceLostLocked(device);
                }
                return popRes;
            }
            if (replacement == VK_NULL_HANDLE) {
                VkResult res = vk->vkCreateFence(device, &createInfo, 0, &replacement);
                if (res != VK_SUCCESS) {
                    if (res == VK_ERROR_DEVICE_LOST) {
                        markDeviceLostLocked(device);
                    }
                    return res;
                }
            }

            fenceInfoIt->second.boxed = {};
            // Registered before the boxed handle points at it, so that a concurrent
            // acquireSyncFdFence() resolves to either the old or the new fence.
            registerSyncFdFence(replacement);
            set_boxed_non_dispatchable_VkFence(boxed_fence, replacement);

            auto& replacementInfo = mFenceInfo[replacement];
            replacementInfo = {};
            replacementInfo.device = device;
            replacementInfo.vk = vk;
            replacementInfo.boxed = boxed_fence;
            replacementInfo.external = true;
            replacementInfo.generation = ++mNextFenceGeneration;
            replacementInfo.setState(FenceInfo::State::kNotWaitable);

            // Looked up again: adding the replacement may have rehashed mFenceInfo.
            auto& oldFenceInfo = mFenceInfo[fence];
            if (oldFenceInfo.pendingExportWaits > 0) {
                oldFenceInfo.recycleWhenExportWaitsDone = true;
            } else {
                deviceInfo->externalFencePool->add(fence, poolState);
            }
        }

        return VK_SUCCESS;
    }

    VkResult on_vkImportSemaphoreFdKHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       Boxed<VkDevice> boxed_device,
                                       const VkImportSemaphoreFdInfoKHR* pImportSemaphoreFdInfo) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

#ifdef _WIN32
        VK_EXT_SYNC_HANDLE handle = VK_EXT_SYNC_HANDLE_INVALID;
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* infoPtr = gfxstream::base::find(
                mSemaphoreInfo, mExternalSemaphoresById[pImportSemaphoreFdInfo->fd]);
            if (!infoPtr) {
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }

            handle = dupExternalSync(infoPtr->externalHandle);
        }

        VkImportSemaphoreWin32HandleInfoKHR win32ImportInfo = {
            VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
            0,
            pImportSemaphoreFdInfo->semaphore,
            pImportSemaphoreFdInfo->flags,
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR,
            handle,
            L"",
        };

        return vk->vkImportSemaphoreWin32HandleKHR(device, &win32ImportInfo);
#else
        {
            std::lock_guard<std::mutex> lock(mMutex);

            if (!hasDeviceExtension(device, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
                // Note: VK_KHR_external_semaphore_fd might be advertised in the guest,
                // because SYNC_FD handling is performed guest-side only. But still need
                // to error out here when handling a non-sync, opaque FD.
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }

        VkImportSemaphoreFdInfoKHR importInfo = *pImportSemaphoreFdInfo;
        importInfo.fd = dup(pImportSemaphoreFdInfo->fd);
        return vk->vkImportSemaphoreFdKHR(device, &importInfo);
#endif
    }

    VkResult on_vkGetSemaphoreFdKHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkSemaphoreGetFdInfoKHR* pGetFdInfo, int* pFd) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VK_EXT_SYNC_HANDLE handle;

        VkResult result = exportSemaphore(vk, device, pGetFdInfo->semaphore, &handle);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        mSemaphoreInfo[pGetFdInfo->semaphore].externalHandle = handle;
#ifdef _WIN32
        int nextId = genSemaphoreId();
        mExternalSemaphoresById[nextId] = pGetFdInfo->semaphore;
        *pFd = nextId;
#else
        // No next id; its already an fd
        mSemaphoreInfo[pGetFdInfo->semaphore].externalHandle = handle;
#endif
        return result;
    }

    VkResult on_vkGetSemaphoreGOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                     Boxed<VkDevice> boxed_device, VkSemaphore semaphore,
                                     uint64_t syncId) {
        auto vk = dispatch_VkDevice(boxed_device);
        auto device = unbox_VkDevice(boxed_device);

        if (!m_vkEmulation || !m_vkEmulation->getFeatures().VulkanExternalSync.enabled()) {
            if (syncId == 0 ||
                BoxedHandleManager::Store::EM::getHandleType(syncId) == Tag_VkFence) {
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }

            const VkSemaphoreCreateInfo semaphoreCi = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
            };
            VkSemaphore replacement = VK_NULL_HANDLE;
            VkResult result = vk->vkCreateSemaphore(device, &semaphoreCi, nullptr, &replacement);
            if (result != VK_SUCCESS) {
                return result;
            }

            std::lock_guard<std::mutex> lock(mMutex);
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) {
                vk->vkDestroySemaphore(device, replacement, nullptr);
                return VK_ERROR_DEVICE_LOST;
            }

            auto semaphoreInfoIt = mSemaphoreInfo.find(semaphore);
            if (semaphoreInfoIt == mSemaphoreInfo.end()) {
                vk->vkDestroySemaphore(device, replacement, nullptr);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            auto& semaphoreInfo = semaphoreInfoIt->second;
            if (semaphoreInfo.device != device) {
                vk->vkDestroySemaphore(device, replacement, nullptr);
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            if (semaphoreInfo.isTimelineSemaphore) {
                vk->vkDestroySemaphore(device, replacement, nullptr);
                return VK_ERROR_FEATURE_NOT_PRESENT;
            }
            const ExportedSemaphoreSyncKey syncKey{
                .device = device,
                .syncId = syncId,
            };
            if (mExportedSemaphoreSyncs.find(syncKey) != mExportedSemaphoreSyncs.end()) {
                vk->vkDestroySemaphore(device, replacement, nullptr);
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }

            if (semaphoreInfo.latestUse && !IsDone(*semaphoreInfo.latestUse) &&
                semaphoreInfo.latestFence != VK_NULL_HANDLE) {
                std::shared_ptr<void> fenceLifetime = semaphoreInfo.latestFenceLifetime.lock();
                auto* origFenceInfo = gfxstream::base::find(mFenceInfo, semaphoreInfo.latestFence);
                const bool validOrigFence =
                    origFenceInfo != nullptr && origFenceInfo->device == device &&
                    origFenceInfo->generation == semaphoreInfo.latestFenceGeneration;
                if (validOrigFence) {
                    origFenceInfo->external = true;
                    origFenceInfo->pendingExportWaits++;
                    if (deviceInfo->externalFencePool &&
                        deviceInfo->externalFencePool->remove(semaphoreInfo.latestFence)) {
                        origFenceInfo->recycleWhenExportWaitsDone = true;
                    }
                }
                if (fenceLifetime || validOrigFence) {
                    auto& syncInfo = mExportedSemaphoreSyncs[syncKey];
                    syncInfo.device = device;
                    syncInfo.contextId = deviceInfo->virtioGpuContextId.value_or(0);
                    syncInfo.vk = vk;
                    syncInfo.underlying = semaphoreInfo.latestFence;
                    syncInfo.fenceLifetime = std::move(fenceLifetime);
                    syncInfo.tracksOrigFenceWait = validOrigFence;
                }
            }

            Boxed<VkSemaphore> boxedSemaphore = semaphoreInfo.boxed;

            set_boxed_non_dispatchable_VkSemaphore(boxedSemaphore, replacement);

            destroySemaphoreWithExclusiveInfo(device, vk, semaphore, *deviceInfo, semaphoreInfo);
            mSemaphoreInfo.erase(semaphoreInfoIt);

            auto& newSemInfo = mSemaphoreInfo[replacement];
            newSemInfo.device = device;
            newSemInfo.boxed = boxedSemaphore;
            return VK_SUCCESS;
        }

        uint32_t virtioGpuContextId = 0;
        VkExternalSemaphoreHandleTypeFlagBits flagBits =
            static_cast<VkExternalSemaphoreHandleTypeFlagBits>(0);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);

            if (!deviceInfo) {
                return VK_ERROR_DEVICE_LOST;
            }

            if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT) {
                flagBits = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            } else if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
                flagBits = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            } else if (deviceInfo->externalFenceInfo.supportedBinarySemaphoreHandleTypes &
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) {
                flagBits = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            }

            if (!deviceInfo->virtioGpuContextId) {
                GFXSTREAM_ERROR("VkDevice:%p is missing virtio gpu context id.", device);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            virtioGpuContextId = *deviceInfo->virtioGpuContextId;
        }

        VK_EXT_SYNC_HANDLE handle;
        VkResult result =
            exportSemaphore(vk, device, semaphore, &handle,
                            std::make_optional<VkExternalSemaphoreHandleTypeFlagBits>(flagBits));
        if (result != VK_SUCCESS) {
            return result;
        }

        ManagedDescriptor descriptor(handle);
        ExternalObjectManager::get()->addSyncDescriptorInfo(
            virtioGpuContextId, syncId, std::move(descriptor), /*streamHandleType*/ 0);
        return VK_SUCCESS;
    }

    void destroySemaphoreWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                           VkSemaphore semaphore, DeviceInfo& deviceInfo,
                                           SemaphoreInfo& semaphoreInfo) {
#ifndef _WIN32
        if (semaphoreInfo.externalHandle != VK_EXT_SYNC_HANDLE_INVALID) {
            close(semaphoreInfo.externalHandle);
        }
#endif
        if (!deviceInfo.deviceOpTracker) {
            GFXSTREAM_ERROR("%s called after device destroy", __func__);
        }

        if (deviceInfo.deviceOpTracker && semaphoreInfo.latestUse && !IsDone(*semaphoreInfo.latestUse)) {
            deviceInfo.deviceOpTracker->AddPendingGarbage(*semaphoreInfo.latestUse, semaphore);
            deviceInfo.deviceOpTracker->PollAndProcessGarbage();
        } else {
            deviceDispatch->vkDestroySemaphore(device, semaphore, nullptr);
        }
    }

    void destroySemaphoreLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                VkSemaphore semaphore) REQUIRES(mMutex) {
        auto deviceInfoIt = mDeviceInfo.find(device);
        if (deviceInfoIt == mDeviceInfo.end()) return;
        auto& deviceInfo = deviceInfoIt->second;

        auto semaphoreInfoIt = mSemaphoreInfo.find(semaphore);
        if (semaphoreInfoIt == mSemaphoreInfo.end()) return;
        auto& semaphoreInfo = semaphoreInfoIt->second;

        destroySemaphoreWithExclusiveInfo(device, deviceDispatch, semaphore, deviceInfo,
                                          semaphoreInfo);
        mSemaphoreInfo.erase(semaphoreInfoIt);
    }

    void on_vkDestroySemaphore(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                               Boxed<VkDevice> boxed_device, VkSemaphore semaphore,
                               const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroySemaphoreLocked(device, deviceDispatch, semaphore);
    }

    std::shared_ptr<const ProcessResources> getCurrentProcessResources() const {
        auto* renderThreadInfo = RenderThreadInfoVk::get();
        if (!renderThreadInfo) {
            return nullptr;
        }
        if (renderThreadInfo->m_processResources) {
            return renderThreadInfo->m_processResources;
        }
        if (!m_vkEmulation || !m_vkEmulation->getGlobalState() || renderThreadInfo->ctx_id == 0) {
            return nullptr;
        }
        renderThreadInfo->m_processResources =
            m_vkEmulation->getGlobalState()->getProcessResources(renderThreadInfo->ctx_id);
        return renderThreadInfo->m_processResources;
    }

    class ScopedAsyncDeviceOp {
       public:
        ScopedAsyncDeviceOp() = default;
        explicit ScopedAsyncDeviceOp(std::shared_ptr<AsyncDeviceWaitState> state)
            : mState(std::move(state)) {
            if (mState) {
                std::lock_guard<std::mutex> lock(mState->mutex);
                mState->activeOps++;
            }
        }
        ScopedAsyncDeviceOp(const ScopedAsyncDeviceOp&) = delete;
        ScopedAsyncDeviceOp& operator=(const ScopedAsyncDeviceOp&) = delete;
        ScopedAsyncDeviceOp(ScopedAsyncDeviceOp&& other) noexcept
            : mState(std::move(other.mState)) {}
        ScopedAsyncDeviceOp& operator=(ScopedAsyncDeviceOp&& other) noexcept {
            if (this != &other) {
                reset();
                mState = std::move(other.mState);
            }
            return *this;
        }
        ~ScopedAsyncDeviceOp() { reset(); }

        void reset() {
            if (!mState) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mState->mutex);
                if (--mState->activeOps == 0) {
                    mState->cv.notify_all();
                }
            }
            mState.reset();
        }

        bool hasState() const { return mState != nullptr; }

        bool isClosing() const {
            if (!mState) {
                return false;
            }
            std::lock_guard<std::mutex> lock(mState->mutex);
            return mState->closing;
        }

        bool isDeviceLost() const {
            return mState && mState->deviceLost.load(std::memory_order_acquire);
        }

       private:
        std::shared_ptr<AsyncDeviceWaitState> mState;
    };

    static bool isWaitStateDeviceLost(const std::shared_ptr<AsyncDeviceWaitState>& waitState) {
        return waitState && waitState->deviceLost.load(std::memory_order_acquire);
    }

    void markDeviceLostLocked(VkDevice device) REQUIRES(mMutex) {
        if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
            if (devInfo->asyncWaitState) {
                devInfo->asyncWaitState->deviceLost.store(true, std::memory_order_release);
            }
        }
        for (auto& [_, fenceInfo] : mFenceInfo) {
            if (fenceInfo.device == device) {
                fenceInfo.setState(FenceInfo::State::kDeviceLost);
            }
        }
    }

    void markDeviceLost(VkDevice device) EXCLUDES(mMutex) {
        std::lock_guard<std::mutex> lock(mMutex);
        markDeviceLostLocked(device);
    }

    void markQueueDeviceLost(VkQueue queue) EXCLUDES(mMutex) {
        std::lock_guard<std::mutex> lock(mMutex);
        if (auto* queueInfo = gfxstream::base::find(mQueueInfo, queue)) {
            markDeviceLostLocked(queueInfo->device);
        }
    }

    template <typename WaitFn, typename AbortFn>
    VkResult waitWithProcessDeathCheck(uint64_t timeoutNs, WaitFn&& waitFn, AbortFn&& shouldAbort,
                                       uint64_t stepSliceNs = 1ULL * 1000ULL * 1000ULL * 1000ULL) {
        std::shared_ptr<const ProcessResources> processResources = getCurrentProcessResources();
        uint64_t remainingTimeoutNs = timeoutNs;
        auto lastTime = std::chrono::steady_clock::now();
        while (true) {
            if (shouldAbort() || (processResources && processResources->isGuestProcessDead())) {
                return VK_TIMEOUT;
            }
            const uint64_t stepTimeoutNs = std::min(remainingTimeoutNs, stepSliceNs);
            VkResult result = waitFn(stepTimeoutNs);
            if (result != VK_TIMEOUT) {
                return result;
            }
            if (stepTimeoutNs == remainingTimeoutNs) {
                return VK_TIMEOUT;
            }
            if (timeoutNs != UINT64_MAX) {
                const auto now = std::chrono::steady_clock::now();
                const uint64_t elapsedNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastTime).count();
                lastTime = now;
                if (elapsedNs >= remainingTimeoutNs) {
                    return VK_TIMEOUT;
                }
                remainingTimeoutNs -= elapsedNs;
            }
        }
    }

    template <typename WaitFn>
    VkResult waitWithProcessDeathCheck(uint64_t timeoutNs, WaitFn&& waitFn) {
        return waitWithProcessDeathCheck(timeoutNs, std::forward<WaitFn>(waitFn),
                                         [] { return false; });
    }

    VkResult on_vkWaitSemaphores(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, const VkSemaphoreWaitInfo* pWaitInfo,
                                 uint64_t timeout) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        ScopedAsyncDeviceOp asyncOp;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
                asyncOp = ScopedAsyncDeviceOp(devInfo->asyncWaitState);
            }
        }
        if (asyncOp.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }

        VkResult res = waitWithProcessDeathCheck(
            timeout,
            [&](uint64_t stepTimeoutNs) {
                return deviceDispatch->vkWaitSemaphores(device, pWaitInfo, stepTimeoutNs);
            },
            [&]() { return asyncOp.isClosing() || asyncOp.isDeviceLost(); });
        if (res == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(device);
            return VK_ERROR_DEVICE_LOST;
        }
        if (asyncOp.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (res == VK_SUCCESS && device != VK_NULL_HANDLE) {
            syncEmulatedCoherentMemory(device, deviceDispatch,
                                       CoherentEmulationSyncDirection::kInvalidateToHost);
        }
        return res;
    }

    VkResult onSemaphoreSignalledOnSharedQueue(VulkanDispatch* deviceDispatch,
                                               VkSemaphore semaphore, uint64_t value)
        EXCLUDES(mMutex) {
        // This should only be called when VulkanVirtualQueue enabled. It updates semaphore signal
        // values and dispatches any pending submissions automatically
        std::vector<std::pair<VkSemaphore, uint64_t>> signalSemaphores;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            auto semaphoreInfo = gfxstream::base::find(mSemaphoreInfo, semaphore);
            if (!semaphoreInfo) {
                GFXSTREAM_VERBOSE("%s: could not find semaphore info for %p", __func__, semaphore);
                return VK_SUCCESS;
            }

            if (!semaphoreInfo->isTimelineSemaphore) {
                // Binary semaphore signal values are fixed at 1 and handled via submission order.
                return VK_SUCCESS;
            }

            if (semaphoreInfo->lastSignalValue >= value) {
                // Timeline's arrow only marches forward..
                return VK_SUCCESS;
            }

#if DEBUG_TIMELINE_SEMAPHORES
            GFXSTREAM_INFO("%s: %p %llu", __func__, semaphore, value);
#endif

            // Update signal value for the semaphore
            semaphoreInfo->lastSignalValue = value;

            // Check if any of the pending submissions can now be executed
            auto deviceInfo = gfxstream::base::find(mDeviceInfo, semaphoreInfo->device);
            if (!deviceInfo) {
                GFXSTREAM_VERBOSE("%s: could not find device info for %p", __func__,
                                  semaphoreInfo->device);
                return VK_SUCCESS;
            }
            if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                return VK_ERROR_DEVICE_LOST;
            }

            for (auto queue_iter : deviceInfo->queues) {
                for (auto& unboxed_queue : queue_iter.second) {
                    auto queueInfo = gfxstream::base::find(mQueueInfo, unboxed_queue);
                    if (!queueInfo) {
                        GFXSTREAM_VERBOSE("%s: could not find queue info for %p", __func__,
                                          unboxed_queue);
                        continue;
                    }

                    if (queueInfo->pendingOps == nullptr) {
                        // Not a shared queue
                        continue;
                    }

                    auto& pendingCalls = queueInfo->pendingOps->mSubmitCalls;
                    auto call_iter = pendingCalls.begin();
                    while (call_iter != pendingCalls.end()) {
                        const auto& pendingSubmitCall = *call_iter;
                        bool canBeCalledNow = safeToSubmitLocked(*pendingSubmitCall);

                        if (!canBeCalledNow) {
                            // Only increment if we didn't erase
                            ++call_iter;
                            continue;
                        }

                        // It's now safe to submit this dispatch call
                        const VkFence deferredFence = pendingSubmitCall->mFence;
                        LOG_CALLS_VERBOSE("%s: executing deferred queue submission for fence %p",
                                          __func__, deferredFence);

                        // We're not calling onSemaphoreSignalledOnSharedQueue until after the lock
                        // to avoid messing up the iteration.
                        std::function<void()> deferredAbortOnFailure;
                        VkResult res = VK_SUCCESS;
                        {
                            std::lock_guard<std::mutex> queueLock(*queueInfo->queueMutex);
                            DispatchedShadowSubmitState shadowState;
                            if (!pendingSubmitCall->mSubmitInfo2s.empty()) {
                                // Deferred vkQueueSubmit2 call
                                const uint32_t count =
                                    static_cast<uint32_t>(pendingSubmitCall->mSubmitInfo2s.size());
                                res = prepareAndDispatchShadowSubmitsLocked(
                                    deviceDispatch, semaphoreInfo->device, unboxed_queue,
                                    queueInfo->queueFamilyIndex, *deviceInfo, count,
                                    pendingSubmitCall->mSubmitInfo2s.data(), deferredFence,
                                    &shadowState);

                                if (res == VK_SUCCESS) {
                                    pendingSubmitCall->mOnAborted = nullptr;
                                    finalizeDispatchedShadowSubmitLocked(
                                        shadowState, count, pendingSubmitCall->mSubmitInfo2s.data(),
                                        pendingSubmitCall->mCompletion);
                                    // We'll signal semaphores after the submission
                                    for (const auto& submit : pendingSubmitCall->mSubmitInfo2s) {
                                        const uint32_t signalSemaphoreInfoCount =
                                            getSignalSemaphoreCount(submit);
                                        for (uint32_t j = 0; j < signalSemaphoreInfoCount; j++) {
                                            VkSemaphore signalSem = getSignalSemaphore(submit, j);
                                            uint64_t signalSemValue =
                                                getSignalSemaphoreValue(submit, j);
                                            signalSemaphores.push_back(
                                                std::make_pair(signalSem, signalSemValue));
                                        }
                                    }
                                }
                            } else {
                                // Deferred vkQueueSubmit call
                                const uint32_t count =
                                    static_cast<uint32_t>(pendingSubmitCall->mSubmitInfos.size());
                                res = prepareAndDispatchShadowSubmitsLocked(
                                    deviceDispatch, semaphoreInfo->device, unboxed_queue,
                                    queueInfo->queueFamilyIndex, *deviceInfo, count,
                                    pendingSubmitCall->mSubmitInfos.data(), deferredFence,
                                    &shadowState);

                                if (res == VK_SUCCESS) {
                                    pendingSubmitCall->mOnAborted = nullptr;
                                    finalizeDispatchedShadowSubmitLocked(
                                        shadowState, count, pendingSubmitCall->mSubmitInfos.data(),
                                        pendingSubmitCall->mCompletion);
                                    // We'll signal semaphores after the submission
                                    for (const auto& submit : pendingSubmitCall->mSubmitInfos) {
                                        const uint32_t signalSemaphoreInfoCount =
                                            getSignalSemaphoreCount(submit);
                                        for (uint32_t j = 0; j < signalSemaphoreInfoCount; j++) {
                                            VkSemaphore signalSem = getSignalSemaphore(submit, j);
                                            uint64_t signalSemValue =
                                                getSignalSemaphoreValue(submit, j);
                                            signalSemaphores.push_back(
                                                std::make_pair(signalSem, signalSemValue));
                                        }
                                    }
                                }
                            }

                            if (res != VK_SUCCESS) {
                                deferredAbortOnFailure = std::move(pendingSubmitCall->mOnAborted);
                            }

                            // Remove 'call_iter' from the pending list
                            call_iter = pendingCalls.erase(call_iter);
                        }

                        if (res != VK_SUCCESS) {
                            GFXSTREAM_VERBOSE(
                                "%s failed to execute pending submissions, fence: %p.", __func__,
                                deferredFence);
                            if (res == VK_ERROR_DEVICE_LOST) {
                                markDeviceLostLocked(semaphoreInfo->device);
                            }
                            lock.unlock();
                            if (deferredAbortOnFailure) {
                                deferredAbortOnFailure();
                            }
                            return res;
                        }
                    }
                }
            }
        }

        // Update status for signal semaphores
        for (auto& iter : signalSemaphores) {
            VkResult res =
                onSemaphoreSignalledOnSharedQueue(deviceDispatch, iter.first, iter.second);
            if (res != VK_SUCCESS) {
                return res;
            }
        }

        return VK_SUCCESS;
    }

    VkResult on_vkSignalSemaphore(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkDevice> boxed_device, const VkSemaphoreSignalInfo* pSignalInfo) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::shared_ptr<AsyncDeviceWaitState> waitState;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
                waitState = devInfo->asyncWaitState;
            }
        }
        if (isWaitStateDeviceLost(waitState)) {
            return VK_ERROR_DEVICE_LOST;
        }

        VkResult res = deviceDispatch->vkSignalSemaphore(device, pSignalInfo);
        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_DEVICE_LOST) {
                markDeviceLost(device);
            }
            return res;
        }

        if (getFeatures().VulkanVirtualQueue.enabled()) {
            res = onSemaphoreSignalledOnSharedQueue(deviceDispatch, pSignalInfo->semaphore,
                                                    pSignalInfo->value);
            if (res != VK_SUCCESS) {
                return res;
            }
        }

        return VK_SUCCESS;
    }

    enum class DestroyFenceStatus { kDestroyed, kRecycled };

    DestroyFenceStatus destroyFenceWithExclusiveInfo(VkDevice device,
                                                     VulkanDispatch* deviceDispatch,
                                                     DeviceInfo& deviceInfo, VkFence fence,
                                                     FenceInfo& fenceInfo,
                                                     bool allowExternalFenceRecycling) {
        const Boxed<VkFence> boxed = fenceInfo.boxed;
        fenceInfo.boxed = {};

        // External fences are just slated for recycling unless the owning device is
        // being destroyed (`!allowExternalFenceRecycling`), in which case any pooled
        // entry must be removed so the host VkFence is destroyed once. b/228221208
        if (fenceInfo.external) {
            if (allowExternalFenceRecycling) {
                // OP_vkDestroyFence deletes the boxed handle after releasing mMutex; detach it
                // before pooling so no live boxed handle still resolves to a recyclable fence.
                if (boxed) {
                    set_boxed_non_dispatchable_VkFence(boxed, VK_NULL_HANDLE);
                }
                if (fenceInfo.pendingExportWaits > 0) {
                    fenceInfo.recycleWhenExportWaitsDone = true;
                } else {
                    deviceInfo.externalFencePool->add(fence, pooledFenceState(fenceInfo));
                }
                return DestroyFenceStatus::kRecycled;
            }
            if (deviceInfo.externalFencePool) {
                deviceInfo.externalFencePool->remove(fence);
            }
        }

        if (!deviceInfo.deviceOpTracker) {
            GFXSTREAM_ERROR("%s called after device destroy", __func__);
        }

        std::optional<DeviceOpWaitable> pendingUse;
        if (fenceInfo.latestUse && !IsDone(*fenceInfo.latestUse)) {
            pendingUse = *fenceInfo.latestUse;
        } else if (deviceInfo.deviceOpTracker) {
            pendingUse = deviceInfo.deviceOpTracker->GetPendingOpWaitableForFence(fence);
        }

        // Do not re-check !IsDone(*pendingUse) outside DeviceOpTracker::mPollFunctionsMutex: a
        // concurrent unlocked PollAndProcessGarbage() can complete the newer waitable while an
        // older PollFunction for `fence` remains queued. Deferring any non-empty `pendingUse`
        // routes destruction through PollAndProcessGarbage() under mPollFunctionsMutex.
        if (deviceInfo.deviceOpTracker && pendingUse) {
            deviceInfo.deviceOpTracker->AddPendingGarbage(*pendingUse, fence);
            deviceInfo.deviceOpTracker->PollAndProcessGarbage();
        } else {
            deviceDispatch->vkDestroyFence(device, fence, nullptr);
        }

        return DestroyFenceStatus::kDestroyed;
    }

    void releaseOrigFenceExportWaitLocked(VkDevice device, VkFence origFence) REQUIRES(mMutex) {
        auto* origInfo = gfxstream::base::find(mFenceInfo, origFence);
        if (!origInfo || origInfo->pendingExportWaits == 0) {
            return;
        }
        if (--origInfo->pendingExportWaits > 0 || !origInfo->recycleWhenExportWaitsDone) {
            return;
        }
        origInfo->recycleWhenExportWaitsDone = false;
        if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device);
            devInfo && devInfo->externalFencePool) {
            devInfo->externalFencePool->add(origFence, pooledFenceState(*origInfo));
        }
    }

    void destroyFenceLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkFence fence,
                            bool allowExternalFenceRecycling) REQUIRES(mMutex) {
        auto fenceInfoIt = mFenceInfo.find(fence);
        if (fenceInfoIt == mFenceInfo.end()) {
            GFXSTREAM_ERROR("Failed to find fence info for VkFence:%p. Leaking fence!", fence);
            return;
        }
        auto& fenceInfo = fenceInfoIt->second;

        auto deviceInfoIt = mDeviceInfo.find(device);
        if (deviceInfoIt == mDeviceInfo.end()) {
            GFXSTREAM_ERROR(
                "Failed to find device info for VkDevice:%p for VkFence:%p. Leaking fence!", device,
                fence);
            return;
        }
        auto& deviceInfo = deviceInfoIt->second;

        auto destroyStatus = destroyFenceWithExclusiveInfo(
            device, deviceDispatch, deviceInfo, fence, fenceInfo, allowExternalFenceRecycling);
        if (destroyStatus == DestroyFenceStatus::kDestroyed) {
            mFenceInfo.erase(fenceInfoIt);
        }
    }

    void on_vkDestroyFence(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                           Boxed<VkDevice> boxed_device, VkFence fence, const VkAllocationCallbacks*) {
        if (fence == VK_NULL_HANDLE) return;

        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyFenceLocked(device, deviceDispatch, fence, /*allowExternalFenceRecycling=*/true);
    }

    VkResult on_vkCreateDescriptorSetLayout(gfxstream::base::BumpPool* pool,
                                            VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
                                            const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                            const VkAllocationCallbacks*,
                                            VkDescriptorSetLayout* pSetLayout) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        auto res = vk->vkCreateDescriptorSetLayout(device, pCreateInfo, nullptr, pSetLayout);

        if (res == VK_SUCCESS) {
            std::lock_guard<std::mutex> lock(mMutex);
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mDescriptorSetLayoutInfo, *pSetLayout);
            auto& info = mDescriptorSetLayoutInfo[*pSetLayout];
            info.device = device;
            info.boxed = new_boxed_non_dispatchable_VkDescriptorSetLayout(*pSetLayout);
            *pSetLayout = info.boxed.value();

            info.createInfo = *pCreateInfo;
            const auto* bindingFlagsCi =
                vk_find_struct<VkDescriptorSetLayoutBindingFlagsCreateInfo>(pCreateInfo);
            bool hasUpdateAfterBind =
                (pCreateInfo->flags &
                 VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT) != 0;
            bool hasStorageImageBinding = false;
            for (uint32_t i = 0; i < pCreateInfo->bindingCount; ++i) {
                info.bindings.push_back(pCreateInfo->pBindings[i]);
                VkDescriptorBindingFlags flags =
                    (bindingFlagsCi && bindingFlagsCi->bindingCount > i &&
                     bindingFlagsCi->pBindingFlags)
                        ? bindingFlagsCi->pBindingFlags[i]
                        : 0;
                if ((flags & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) != 0) {
                    hasUpdateAfterBind = true;
                }
                if (pCreateInfo->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                    hasStorageImageBinding = true;
                }
                info.bindingFlags.push_back(flags);
            }
            info.hasUpdateAfterBind = hasUpdateAfterBind;
            info.hasUpdateAfterBindStorageImage = hasUpdateAfterBind && hasStorageImageBinding;
            if (hasUpdateAfterBind) {
                mHasUpdateAfterBind.store(true, std::memory_order_release);
            }
        }

        return res;
    }

    void destroyDescriptorSetLayoutWithExclusiveInfo(
        VkDevice device, VulkanDispatch* deviceDispatch, VkDescriptorSetLayout descriptorSetLayout,
        DescriptorSetLayoutInfo& descriptorSetLayoutInfo) {
        deviceDispatch->vkDestroyDescriptorSetLayout(device, descriptorSetLayout, nullptr);
    }

    void destroyDescriptorSetLayoutLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                          VkDescriptorSetLayout descriptorSetLayout)
        REQUIRES(mMutex) {
        auto descriptorSetLayoutInfoIt = mDescriptorSetLayoutInfo.find(descriptorSetLayout);
        if (descriptorSetLayoutInfoIt == mDescriptorSetLayoutInfo.end()) return;
        auto& descriptorSetLayoutInfo = descriptorSetLayoutInfoIt->second;

        destroyDescriptorSetLayoutWithExclusiveInfo(device, deviceDispatch, descriptorSetLayout,
                                                    descriptorSetLayoutInfo);

        mDescriptorSetLayoutInfo.erase(descriptorSetLayoutInfoIt);
    }

    void on_vkDestroyDescriptorSetLayout(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device,
                                         VkDescriptorSetLayout descriptorSetLayout,
                                         const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyDescriptorSetLayoutLocked(device, deviceDispatch, descriptorSetLayout);
    }

    VkResult on_vkCreateDescriptorPool(gfxstream::base::BumpPool* pool,
                                       VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                       const VkDescriptorPoolCreateInfo* pCreateInfo,
                                       const VkAllocationCallbacks*,
                                       VkDescriptorPool* pDescriptorPool) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        auto res = vk->vkCreateDescriptorPool(device, pCreateInfo, nullptr, pDescriptorPool);

        if (res == VK_SUCCESS) {
            std::lock_guard<std::mutex> lock(mMutex);
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mDescriptorPoolInfo, *pDescriptorPool);
            auto& info = mDescriptorPoolInfo[*pDescriptorPool];
            info.device = device;
            info.boxed = new_boxed_non_dispatchable_VkDescriptorPool(*pDescriptorPool);
            *pDescriptorPool = info.boxed.value();
            info.createInfo = *pCreateInfo;
            info.maxSets = pCreateInfo->maxSets;
            info.usedSets = 0;

            for (uint32_t i = 0; i < pCreateInfo->poolSizeCount; ++i) {
                DescriptorPoolInfo::PoolState state;
                state.type = pCreateInfo->pPoolSizes[i].type;
                state.descriptorCount = pCreateInfo->pPoolSizes[i].descriptorCount;
                state.used = 0;
                info.pools.push_back(state);
            }

            if (mBatchedDescriptorSetUpdateEnabled) {
                info.preallocatedBoxedSets.reserve(pCreateInfo->maxSets);
                for (uint32_t i = 0; i < pCreateInfo->maxSets; ++i) {
                    info.preallocatedBoxedSets.push_back(
                        new_boxed_non_dispatchable_VkDescriptorSet(VK_NULL_HANDLE));
                }
                if (snapshotsEnabled() && apiCallHandle != kInvalidSnapshotApiCallHandle) {
                    std::vector<VkObjectHandle> rawHandles;
                    rawHandles.reserve(info.preallocatedBoxedSets.size());
                    for (Boxed<VkDescriptorSet> boxedSet : info.preallocatedBoxedSets) {
                        rawHandles.push_back(boxedSet.toRaw());
                    }
                    mSnapshot.addOrderedBoxedHandlesCreatedByCall(
                        apiCallHandle, rawHandles.data(), rawHandles.size());
                }
            }
        }

        return res;
    }

    void cleanupDescriptorPoolAllocedSetsLocked(
        DescriptorPoolInfo& descriptorPoolInfo,
        std::unordered_map<VkDescriptorSet, DescriptorSetInfo>& descriptorSetInfos,
        bool isDestroy = false) {
        for (auto it : descriptorPoolInfo.allocatedSetsUnboxedToBoxed) {
            auto unboxedSet = it.first;
            auto boxedSet = it.second;
            descriptorSetInfos.erase(unboxedSet);
            if (!mBatchedDescriptorSetUpdateEnabled ||
                descriptorPoolInfo.nonPreallocatedBoxedSets.count(boxedSet)) {
                delete_boxed(boxedSet);
            }
        }
        descriptorPoolInfo.nonPreallocatedBoxedSets.clear();

        if (mBatchedDescriptorSetUpdateEnabled) {
            if (isDestroy) {
                for (Boxed<VkDescriptorSet> boxedSet : descriptorPoolInfo.preallocatedBoxedSets) {
                    delete_boxed(boxedSet);
                }
            } else {
                for (Boxed<VkDescriptorSet> boxedSet : descriptorPoolInfo.preallocatedBoxedSets) {
                    set_boxed(boxedSet, VK_NULL_HANDLE);
                }
            }
        }

        descriptorPoolInfo.usedSets = 0;
        descriptorPoolInfo.allocatedSetsUnboxedToBoxed.clear();

        for (auto& pool : descriptorPoolInfo.pools) {
            pool.used = 0;
        }
    }

    void destroyDescriptorPoolWithExclusiveInfo(
        VkDevice device, VulkanDispatch* deviceDispatch, VkDescriptorPool descriptorPool,
        DescriptorPoolInfo& descriptorPoolInfo,
        std::unordered_map<VkDescriptorSet, DescriptorSetInfo>& descriptorSetInfos) {
        cleanupDescriptorPoolAllocedSetsLocked(descriptorPoolInfo, descriptorSetInfos,
                                               true /* destroy */);

        deviceDispatch->vkDestroyDescriptorPool(device, descriptorPool, nullptr);
    }

    void destroyDescriptorPoolLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                     VkDescriptorPool descriptorPool) REQUIRES(mMutex) {
        auto descriptorPoolInfoIt = mDescriptorPoolInfo.find(descriptorPool);
        if (descriptorPoolInfoIt == mDescriptorPoolInfo.end()) return;
        auto& descriptorPoolInfo = descriptorPoolInfoIt->second;

        destroyDescriptorPoolWithExclusiveInfo(device, deviceDispatch, descriptorPool,
                                               descriptorPoolInfo, mDescriptorSetInfo);

        mDescriptorPoolInfo.erase(descriptorPoolInfoIt);
    }

    void on_vkDestroyDescriptorPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device, VkDescriptorPool descriptorPool,
                                    const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyDescriptorPoolLocked(device, deviceDispatch, descriptorPool);
    }

    void resetDescriptorPoolInfoLocked(VkDescriptorPool descriptorPool) REQUIRES(mMutex) {
        auto descriptorPoolInfoIt = mDescriptorPoolInfo.find(descriptorPool);
        if (descriptorPoolInfoIt == mDescriptorPoolInfo.end()) return;
        auto& descriptorPoolInfo = descriptorPoolInfoIt->second;

        cleanupDescriptorPoolAllocedSetsLocked(descriptorPoolInfo, mDescriptorSetInfo,
                                               /*isDestroy=*/false);
    }

    VkResult on_vkResetDescriptorPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                      Boxed<VkDevice> boxed_device, VkDescriptorPool descriptorPool,
                                      VkDescriptorPoolResetFlags flags) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        auto result = deviceDispatch->vkResetDescriptorPool(device, descriptorPool, flags);
        if (result != VK_SUCCESS) return result;

        std::lock_guard<std::mutex> lock(mMutex);
        resetDescriptorPoolInfoLocked(descriptorPool);

        return VK_SUCCESS;
    }

    std::vector<VkDescriptorSetLayoutBinding> getEffectiveLayoutBindings(
        const DescriptorSetLayoutInfo& setLayoutInfo, const uint32_t* variableDescriptorCount) {
        std::vector<VkDescriptorSetLayoutBinding> bindings = setLayoutInfo.bindings;
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (i < setLayoutInfo.bindingFlags.size() &&
                (setLayoutInfo.bindingFlags[i] &
                 VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)) {
                bindings[i].descriptorCount =
                    variableDescriptorCount
                        ? std::min(*variableDescriptorCount, bindings[i].descriptorCount)
                        : 0;
            }
        }
        return bindings;
    }

    void initDescriptorSetInfoLocked(VkDevice device, VkDescriptorPool pool,
                                     VkDescriptorSetLayout setLayout,
                                     Boxed<VkDescriptorSet> boxedDescriptorSet,
                                     VkDescriptorSet descriptorSet,
                                     const uint32_t* variableDescriptorCount = nullptr)
        REQUIRES(mMutex) {
        auto* poolInfo = gfxstream::base::find(mDescriptorPoolInfo, pool);
        if (!poolInfo) {
            GFXSTREAM_FATAL("Cannot find info for VkDescriptorPool:%p", pool);
        }

        auto* setLayoutInfo = gfxstream::base::find(mDescriptorSetLayoutInfo, setLayout);
        if (!setLayoutInfo) {
            GFXSTREAM_FATAL("Cannot find info for VkDescriptorSetLayout:%p", setLayout);
        }

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mDescriptorSetInfo, descriptorSet);
        auto& setInfo = mDescriptorSetInfo[descriptorSet];

        setInfo.device = device;
        setInfo.pool = pool;
        setInfo.unboxedLayout = setLayout;
        setInfo.hasUpdateAfterBind = setLayoutInfo->hasUpdateAfterBind;
        setInfo.hasUpdateAfterBindStorageImage = setLayoutInfo->hasUpdateAfterBindStorageImage;
        setInfo.bindings = getEffectiveLayoutBindings(*setLayoutInfo, variableDescriptorCount);
        for (size_t i = 0; i < setInfo.bindings.size(); i++) {
            VkDescriptorSetLayoutBinding dslBinding = setInfo.bindings[i];
            int bindingIdx = dslBinding.binding;
            if ((int)setInfo.allWrites.size() <= bindingIdx) {
                setInfo.allWrites.resize(bindingIdx + 1);
                setInfo.bindingDescriptorCounts.resize(bindingIdx + 1, 0);
                setInfo.bindingDescriptorTypes.resize(bindingIdx + 1, VK_DESCRIPTOR_TYPE_MAX_ENUM);
            }
            setInfo.bindingDescriptorCounts[bindingIdx] = dslBinding.descriptorCount;
            setInfo.bindingDescriptorTypes[bindingIdx] = dslBinding.descriptorType;
        }

        poolInfo->allocatedSetsUnboxedToBoxed[descriptorSet] = boxedDescriptorSet;
        applyDescriptorSetAllocationLocked(*poolInfo, setInfo.bindings);
    }

    VkResult on_vkAllocateDescriptorSets(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device,
                                         const VkDescriptorSetAllocateInfo* pAllocateInfo,
                                         VkDescriptorSet* pDescriptorSets) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        if (mBatchedDescriptorSetUpdateEnabled) {
            auto allocValidationRes = validateDescriptorSetAllocLocked(pAllocateInfo);
            if (allocValidationRes != VK_SUCCESS) return allocValidationRes;
        }

        auto res = vk->vkAllocateDescriptorSets(device, pAllocateInfo, pDescriptorSets);

        if (res == VK_SUCCESS) {
            auto* poolInfo =
                gfxstream::base::find(mDescriptorPoolInfo, pAllocateInfo->descriptorPool);
            if (!poolInfo) return res;

            const auto* varDescCountAllocInfo =
                vk_find_struct<VkDescriptorSetVariableDescriptorCountAllocateInfo>(pAllocateInfo);

            for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; ++i) {
                auto unboxed = pDescriptorSets[i];
                Boxed<VkDescriptorSet> boxed =
                    new_boxed_non_dispatchable_VkDescriptorSet(unboxed);
                pDescriptorSets[i] = boxed.value();
                if (mBatchedDescriptorSetUpdateEnabled) {
                    poolInfo->nonPreallocatedBoxedSets.insert(boxed);
                }
                const uint32_t* varCount =
                    (varDescCountAllocInfo && varDescCountAllocInfo->descriptorSetCount > i &&
                     varDescCountAllocInfo->pDescriptorCounts)
                        ? &varDescCountAllocInfo->pDescriptorCounts[i]
                        : nullptr;
                initDescriptorSetInfoLocked(device, pAllocateInfo->descriptorPool,
                                            pAllocateInfo->pSetLayouts[i], boxed, unboxed,
                                            varCount);
            }
        }

        return res;
    }

    VkResult on_vkFreeDescriptorSets(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                     Boxed<VkDevice> boxed_device, VkDescriptorPool descriptorPool,
                                     uint32_t descriptorSetCount,
                                     const VkDescriptorSet* pDescriptorSets) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        auto res =
            vk->vkFreeDescriptorSets(device, descriptorPool, descriptorSetCount, pDescriptorSets);

        if (res == VK_SUCCESS) {
            std::lock_guard<std::mutex> lock(mMutex);

            for (uint32_t i = 0; i < descriptorSetCount; ++i) {
                auto* setInfo = gfxstream::base::find(mDescriptorSetInfo, pDescriptorSets[i]);
                if (!setInfo) continue;
                auto* poolInfo = gfxstream::base::find(mDescriptorPoolInfo, setInfo->pool);
                if (!poolInfo) continue;

                removeDescriptorSetAllocationLocked(*poolInfo, setInfo->bindings);

                auto descSetAllocedEntry = gfxstream::base::find(
                    poolInfo->allocatedSetsUnboxedToBoxed, pDescriptorSets[i]);
                if (!descSetAllocedEntry) continue;

                if (sBoxedHandleManager.isLive(*descSetAllocedEntry)) {
                    if (mBatchedDescriptorSetUpdateEnabled &&
                        poolInfo->nonPreallocatedBoxedSets.erase(*descSetAllocedEntry) == 0) {
                        set_boxed(*descSetAllocedEntry, VK_NULL_HANDLE);
                    } else {
                        delete_boxed(*descSetAllocedEntry);
                    }
                }

                poolInfo->allocatedSetsUnboxedToBoxed.erase(pDescriptorSets[i]);

                mDescriptorSetInfo.erase(pDescriptorSets[i]);
            }
        }

        return res;
    }

    void on_vkUpdateDescriptorSets(gfxstream::base::BumpPool* pool,
                                   VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                   uint32_t descriptorWriteCount,
                                   const VkWriteDescriptorSet* pDescriptorWrites,
                                   uint32_t descriptorCopyCount,
                                   const VkCopyDescriptorSet* pDescriptorCopies) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        on_vkUpdateDescriptorSetsImpl(pool, apiCallHandle, vk, device, descriptorWriteCount, pDescriptorWrites,
                                      descriptorCopyCount, pDescriptorCopies);
    }

    static bool ResolveDescriptorSetElementIndexWrapping(const DescriptorSetInfo& descriptorSetInfo,
                                                         uint32_t& bindingIndex,
                                                         uint32_t& arrayElementIndex) {
        while (bindingIndex < descriptorSetInfo.allWrites.size()) {
            if (arrayElementIndex < descriptorSetInfo.bindingDescriptorCounts[bindingIndex]) {
                return true;
            }
            // Descriptor writes wrap to the next binding. See
            // https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkWriteDescriptorSet.html
            arrayElementIndex -= descriptorSetInfo.bindingDescriptorCounts[bindingIndex];
            ++bindingIndex;
        }
        return false;
    }

    static DescriptorSetInfo::DescriptorWrite* GetDescriptorSetElementEntryWrapping(
        DescriptorSetInfo& descriptorSetInfo, uint32_t& bindingIndex, uint32_t& arrayElementIndex) {
        if (!ResolveDescriptorSetElementIndexWrapping(descriptorSetInfo, bindingIndex,
                                                      arrayElementIndex)) {
            return nullptr;
        }
        auto& bindingTable = descriptorSetInfo.allWrites[bindingIndex];
        auto [it, inserted] = bindingTable.try_emplace(arrayElementIndex);
        if (inserted) {
            it->second.descriptorType = descriptorSetInfo.bindingDescriptorTypes[bindingIndex];
            it->second.dstArrayElement = 0;
        }
        return &it->second;
    }

    static const DescriptorSetInfo::DescriptorWrite* FindDescriptorSetElementEntryWrapping(
        const DescriptorSetInfo& descriptorSetInfo, uint32_t& bindingIndex,
        uint32_t& arrayElementIndex) {
        if (!ResolveDescriptorSetElementIndexWrapping(descriptorSetInfo, bindingIndex,
                                                      arrayElementIndex)) {
            return nullptr;
        }
        const auto& bindingTable = descriptorSetInfo.allWrites[bindingIndex];
        auto it = bindingTable.find(arrayElementIndex);
        return (it != bindingTable.end()) ? &it->second : nullptr;
    }

    static uint64_t packDescriptorSlotKey(uint32_t bindingIndex, uint32_t arrayElementIndex) {
        return (static_cast<uint64_t>(bindingIndex) << 32) |
               static_cast<uint64_t>(arrayElementIndex);
    }

    void updateDescriptorShadowedImageBindingLocked(DescriptorSetInfo& descriptorSetInfo,
                                                    uint32_t bindingIndex,
                                                    uint32_t arrayElementIndex,
                                                    VkDescriptorType descType,
                                                    const ImageViewInfo* imageViewInfo)
        REQUIRES(mMutex) {
        const uint64_t slotKey = packDescriptorSlotKey(bindingIndex, arrayElementIndex);
        if (mShadowedImageCount.load(std::memory_order_acquire) == 0 &&
            descriptorSetInfo.shadowedImageWrites.empty()) {
            return;
        }
        if (imageViewInfo != nullptr && descriptorTypeContainsImage(descType)) {
            const auto* imageInfo = gfxstream::base::find(mImageInfo, imageViewInfo->image);
            if (imageInfo &&
                std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState)) {
                descriptorSetInfo.shadowedImageWrites[slotKey] =
                    DescriptorSetInfo::ShadowedImageBinding{
                        .image = imageViewInfo->image,
                        .descriptorType = descType,
                        .imageViewAlive = imageViewInfo->alive,
                    };
                return;
            }
        }
        descriptorSetInfo.shadowedImageWrites.erase(slotKey);
    }

    void on_vkUpdateDescriptorSetsImpl(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       VulkanDispatch* vk, VkDevice device,
                                       uint32_t descriptorWriteCount,
                                       const VkWriteDescriptorSet* pDescriptorWrites,
                                       uint32_t descriptorCopyCount,
                                       const VkCopyDescriptorSet* pDescriptorCopies) REQUIRES(mMutex) {
        for (uint32_t writeIdx = 0; writeIdx < descriptorWriteCount; writeIdx++) {
            const VkWriteDescriptorSet& descriptorWrite = pDescriptorWrites[writeIdx];
            auto ite = mDescriptorSetInfo.find(descriptorWrite.dstSet);
            if (ite == mDescriptorSetInfo.end()) {
                continue;
            }
            DescriptorSetInfo& descriptorSetInfo = ite->second;
            VkDescriptorType descType = descriptorWrite.descriptorType;
            uint32_t dstBinding = descriptorWrite.dstBinding;
            uint32_t dstArrayElement = descriptorWrite.dstArrayElement;
            uint32_t descriptorCount = descriptorWrite.descriptorCount;

            if (isDescriptorTypeImageInfo(descType)) {
                for (uint32_t writeElemIdx = 0; writeElemIdx < descriptorCount;
                     ++writeElemIdx, ++dstArrayElement) {
                    auto* entry = GetDescriptorSetElementEntryWrapping(descriptorSetInfo,
                                                                       dstBinding, dstArrayElement);
                    if (entry == nullptr) break;
                    entry->imageInfo = descriptorWrite.pImageInfo[writeElemIdx];
                    entry->writeType = DescriptorSetInfo::DescriptorWriteType::ImageInfo;
                    entry->descriptorType = descType;
                    entry->alives.clear();
                    entry->boundColorBuffer.reset();
                    const ImageViewInfo* imageViewInfo = nullptr;
                    if (descriptorTypeContainsImage(descType)) {
                        imageViewInfo =
                            gfxstream::base::find(mImageViewInfo, entry->imageInfo.imageView);
                        if (imageViewInfo) {
                            entry->alives.push_back(imageViewInfo->alive);
                            entry->boundColorBuffer = imageViewInfo->boundColorBuffer;
                        }
                    }
                    updateDescriptorShadowedImageBindingLocked(
                        descriptorSetInfo, dstBinding, dstArrayElement, descType, imageViewInfo);
                    if (descriptorTypeContainsSampler(descType)) {
                        auto* samplerInfo =
                            gfxstream::base::find(mSamplerInfo, entry->imageInfo.sampler);
                        if (samplerInfo) {
                            entry->alives.push_back(samplerInfo->alive);
                        }
                    }
                }
            } else if (isDescriptorTypeBufferInfo(descType)) {
                for (uint32_t writeElemIdx = 0; writeElemIdx < descriptorCount;
                     ++writeElemIdx, ++dstArrayElement) {
                    auto* entry = GetDescriptorSetElementEntryWrapping(descriptorSetInfo,
                                                                       dstBinding, dstArrayElement);
                    if (entry == nullptr) break;
                    entry->bufferInfo = descriptorWrite.pBufferInfo[writeElemIdx];
                    entry->writeType = DescriptorSetInfo::DescriptorWriteType::BufferInfo;
                    entry->descriptorType = descType;
                    entry->alives.clear();
                    auto* bufferInfo = gfxstream::base::find(mBufferInfo, entry->bufferInfo.buffer);
                    if (bufferInfo) {
                        entry->alives.push_back(bufferInfo->alive);
                    }
                }
            } else if (isDescriptorTypeBufferView(descType)) {
                for (uint32_t writeElemIdx = 0; writeElemIdx < descriptorCount;
                     ++writeElemIdx, ++dstArrayElement) {
                    auto* entry = GetDescriptorSetElementEntryWrapping(descriptorSetInfo,
                                                                       dstBinding, dstArrayElement);
                    if (entry == nullptr) break;
                    entry->bufferView = descriptorWrite.pTexelBufferView[writeElemIdx];
                    entry->writeType = DescriptorSetInfo::DescriptorWriteType::BufferView;
                    entry->descriptorType = descType;
                    entry->alives.clear();
                    if (snapshotsEnabled()) {
                        auto* bufferViewInfo =
                            gfxstream::base::find(mBufferViewInfo, entry->bufferView);
                        if (bufferViewInfo) {
                            entry->alives.push_back(bufferViewInfo->alive);
                        }
                    }
                }
            } else if (isDescriptorTypeInlineUniformBlock(descType)) {
                const VkWriteDescriptorSetInlineUniformBlock* descInlineUniformBlock =
                    static_cast<const VkWriteDescriptorSetInlineUniformBlock*>(
                        descriptorWrite.pNext);
                while (descInlineUniformBlock &&
                       descInlineUniformBlock->sType !=
                           VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK) {
                    descInlineUniformBlock =
                        static_cast<const VkWriteDescriptorSetInlineUniformBlock*>(
                            descInlineUniformBlock->pNext);
                }
                if (!descInlineUniformBlock) {
                    GFXSTREAM_FATAL("Did not find inline uniform block");
                    return;
                }

                // Inline uniform block descriptors have a single element and do not wrap
                // across consecutive bindings.
                if (dstBinding >= descriptorSetInfo.allWrites.size() ||
                    descriptorSetInfo.bindingDescriptorCounts[dstBinding] == 0 ||
                    !isDescriptorTypeInlineUniformBlock(
                        descriptorSetInfo.bindingDescriptorTypes[dstBinding])) {
                    continue;
                }
                auto& entryRef = descriptorSetInfo.allWrites[dstBinding][0];
                auto* entry = &entryRef;

                entry->inlineUniformBlock = *descInlineUniformBlock;
                if (entry->inlineUniformBlockBuffer.size() <
                    dstArrayElement + descInlineUniformBlock->dataSize) {
                    entry->inlineUniformBlockBuffer.resize(dstArrayElement +
                                                           descInlineUniformBlock->dataSize);
                }
                memcpy(entry->inlineUniformBlockBuffer.data() + dstArrayElement,
                       descInlineUniformBlock->pData, descInlineUniformBlock->dataSize);
                entry->writeType = DescriptorSetInfo::DescriptorWriteType::InlineUniformBlock;
                entry->descriptorType = descType;
                entry->dstArrayElement = dstArrayElement;
            } else if (isDescriptorTypeAccelerationStructure(descType)) {
                // TODO
                // Look for pNext inline uniform block or acceleration structure.
                // Append new DescriptorWrite entry that holds the buffer
                if (snapshotsEnabled()) {
                    GFXSTREAM_ERROR(
                        "%s: Ignoring Snapshot for emulated write for descriptor type 0x%x\n",
                        __func__, descType);
                }
            }
        }
        for (uint32_t copyIdx = 0; copyIdx < descriptorCopyCount; copyIdx++) {
            const VkCopyDescriptorSet& descriptorCopy = pDescriptorCopies[copyIdx];
            auto srcIte = mDescriptorSetInfo.find(descriptorCopy.srcSet);
            if (srcIte == mDescriptorSetInfo.end()) {
                continue;
            }
            auto dstIte = mDescriptorSetInfo.find(descriptorCopy.dstSet);
            if (dstIte == mDescriptorSetInfo.end()) {
                continue;
            }

            DescriptorSetInfo& srcDescriptorSetInfo = srcIte->second;
            DescriptorSetInfo& dstDescriptorSetInfo = dstIte->second;

            uint32_t srcBinding = descriptorCopy.srcBinding;
            uint32_t srcArrayElement = descriptorCopy.srcArrayElement;
            uint32_t dstBinding = descriptorCopy.dstBinding;
            uint32_t dstArrayElement = descriptorCopy.dstArrayElement;
            uint32_t descriptorCount = descriptorCopy.descriptorCount;

            const bool srcIsInlineUniformBlock =
                srcBinding < srcDescriptorSetInfo.allWrites.size() &&
                isDescriptorTypeInlineUniformBlock(
                    srcDescriptorSetInfo.bindingDescriptorTypes[srcBinding]);
            const bool dstIsInlineUniformBlock =
                dstBinding < dstDescriptorSetInfo.allWrites.size() &&
                isDescriptorTypeInlineUniformBlock(
                    dstDescriptorSetInfo.bindingDescriptorTypes[dstBinding]);
            if (srcIsInlineUniformBlock || dstIsInlineUniformBlock) {
                if (srcIsInlineUniformBlock && dstIsInlineUniformBlock &&
                    srcDescriptorSetInfo.bindingDescriptorCounts[srcBinding] > 0 &&
                    dstDescriptorSetInfo.bindingDescriptorCounts[dstBinding] > 0) {
                    const auto& srcBindingTable = srcDescriptorSetInfo.allWrites[srcBinding];
                    auto srcElemIt = srcBindingTable.find(0);
                    if (srcElemIt != srcBindingTable.end() &&
                        srcElemIt->second.writeType ==
                            DescriptorSetInfo::DescriptorWriteType::InlineUniformBlock) {
                        auto& dstEntry = dstDescriptorSetInfo.allWrites[dstBinding][0];
                        if (dstEntry.inlineUniformBlockBuffer.size() <
                            dstArrayElement + descriptorCount) {
                            dstEntry.inlineUniformBlockBuffer.resize(dstArrayElement +
                                                                     descriptorCount);
                        }
                        if (srcElemIt->second.inlineUniformBlockBuffer.size() > srcArrayElement) {
                            uint32_t copySize = std::min(
                                descriptorCount,
                                (uint32_t)srcElemIt->second.inlineUniformBlockBuffer.size() -
                                    srcArrayElement);
                            memmove(
                                dstEntry.inlineUniformBlockBuffer.data() + dstArrayElement,
                                srcElemIt->second.inlineUniformBlockBuffer.data() + srcArrayElement,
                                copySize);
                        }
                        dstEntry.writeType =
                            DescriptorSetInfo::DescriptorWriteType::InlineUniformBlock;
                        dstEntry.descriptorType = srcElemIt->second.descriptorType;
                    }
                }
                continue;
            }

            for (uint32_t writeElemIdx = 0; writeElemIdx < descriptorCount;
                 ++writeElemIdx, ++srcArrayElement, ++dstArrayElement) {
                if (!ResolveDescriptorSetElementIndexWrapping(srcDescriptorSetInfo, srcBinding,
                                                              srcArrayElement) ||
                    !ResolveDescriptorSetElementIndexWrapping(dstDescriptorSetInfo, dstBinding,
                                                              dstArrayElement)) {
                    break;
                }

                const uint64_t srcSlotKey = packDescriptorSlotKey(srcBinding, srcArrayElement);
                const uint64_t dstSlotKey = packDescriptorSlotKey(dstBinding, dstArrayElement);
                if (auto srcShadowIt = srcDescriptorSetInfo.shadowedImageWrites.find(srcSlotKey);
                    srcShadowIt != srcDescriptorSetInfo.shadowedImageWrites.end()) {
                    const DescriptorSetInfo::ShadowedImageBinding srcShadowCopy =
                        srcShadowIt->second;
                    dstDescriptorSetInfo.shadowedImageWrites[dstSlotKey] = srcShadowCopy;
                } else {
                    dstDescriptorSetInfo.shadowedImageWrites.erase(dstSlotKey);
                }

                const auto& srcBindingTable = srcDescriptorSetInfo.allWrites[srcBinding];
                auto srcElemIt = srcBindingTable.find(srcArrayElement);
                if (srcElemIt == srcBindingTable.end() ||
                    srcElemIt->second.writeType == DescriptorSetInfo::DescriptorWriteType::Empty) {
                    dstDescriptorSetInfo.allWrites[dstBinding].erase(dstArrayElement);
                    continue;
                }

                DescriptorSetInfo::DescriptorWrite srcCopy = srcElemIt->second;
                dstDescriptorSetInfo.allWrites[dstBinding][dstArrayElement] = std::move(srcCopy);
            }
        }
        bool needEmulateWriteDescriptor = false;
        // c++ seems to allow for 0-size array allocation
        std::unique_ptr<bool[]> descriptorWritesNeedDeepCopy(new bool[descriptorWriteCount]);
        for (uint32_t i = 0; i < descriptorWriteCount; i++) {
            const VkWriteDescriptorSet& descriptorWrite = pDescriptorWrites[i];
            descriptorWritesNeedDeepCopy[i] = false;
            if (!vk_util::vk_descriptor_type_has_image_view(descriptorWrite.descriptorType)) {
                continue;
            }
            for (uint32_t j = 0; j < descriptorWrite.descriptorCount; j++) {
                const VkDescriptorImageInfo& imageInfo = descriptorWrite.pImageInfo[j];
                const auto* imgViewInfo = gfxstream::base::find(mImageViewInfo, imageInfo.imageView);
                if (!imgViewInfo) {
                    continue;
                }
                if (descriptorWrite.descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                    continue;
                }
                const auto* samplerInfo = gfxstream::base::find(mSamplerInfo, imageInfo.sampler);
                if (samplerInfo && imgViewInfo->needEmulatedAlpha &&
                    samplerInfo->needEmulatedAlpha) {
                    needEmulateWriteDescriptor = true;
                    descriptorWritesNeedDeepCopy[i] = true;
                    break;
                }
            }
        }
        if (!needEmulateWriteDescriptor) {
            vk->vkUpdateDescriptorSets(device, descriptorWriteCount, pDescriptorWrites,
                                       descriptorCopyCount, pDescriptorCopies);
            return;
        }
        std::list<std::unique_ptr<VkDescriptorImageInfo[]>> imageInfoPool;
        std::unique_ptr<VkWriteDescriptorSet[]> descriptorWrites(
            new VkWriteDescriptorSet[descriptorWriteCount]);
        for (uint32_t i = 0; i < descriptorWriteCount; i++) {
            const VkWriteDescriptorSet& srcDescriptorWrite = pDescriptorWrites[i];
            VkWriteDescriptorSet& dstDescriptorWrite = descriptorWrites[i];
            // Shallow copy first
            dstDescriptorWrite = srcDescriptorWrite;
            if (!descriptorWritesNeedDeepCopy[i]) {
                continue;
            }
            // Deep copy
            assert(dstDescriptorWrite.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
            imageInfoPool.emplace_back(
                new VkDescriptorImageInfo[dstDescriptorWrite.descriptorCount]);
            VkDescriptorImageInfo* imageInfos = imageInfoPool.back().get();
            memcpy(imageInfos, srcDescriptorWrite.pImageInfo,
                   dstDescriptorWrite.descriptorCount * sizeof(VkDescriptorImageInfo));
            dstDescriptorWrite.pImageInfo = imageInfos;
            for (uint32_t j = 0; j < dstDescriptorWrite.descriptorCount; j++) {
                VkDescriptorImageInfo& imageInfo = imageInfos[j];
                const auto* imgViewInfo = gfxstream::base::find(mImageViewInfo, imageInfo.imageView);
                auto* samplerInfo = gfxstream::base::find(mSamplerInfo, imageInfo.sampler);
                if (!imgViewInfo || !samplerInfo) continue;
                if (imgViewInfo->needEmulatedAlpha && samplerInfo->needEmulatedAlpha) {
                    if (samplerInfo->emulatedborderSampler == VK_NULL_HANDLE) {
                        // create the emulated sampler
                        VkSamplerCreateInfo createInfo;
                        deepcopy_VkSamplerCreateInfo(pool, VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                                     &samplerInfo->createInfo, &createInfo);
                        switch (createInfo.borderColor) {
                            case VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK:
                                createInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                                break;
                            case VK_BORDER_COLOR_INT_TRANSPARENT_BLACK:
                                createInfo.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
                                break;
                            case VK_BORDER_COLOR_FLOAT_CUSTOM_EXT:
                            case VK_BORDER_COLOR_INT_CUSTOM_EXT: {
                                VkSamplerCustomBorderColorCreateInfoEXT*
                                    customBorderColorCreateInfo =
                                        vk_find_struct<VkSamplerCustomBorderColorCreateInfoEXT>(
                                            &createInfo);
                                if (customBorderColorCreateInfo) {
                                    switch (createInfo.borderColor) {
                                        case VK_BORDER_COLOR_FLOAT_CUSTOM_EXT:
                                            customBorderColorCreateInfo->customBorderColor
                                                .float32[3] = 1.0f;
                                            break;
                                        case VK_BORDER_COLOR_INT_CUSTOM_EXT:
                                            customBorderColorCreateInfo->customBorderColor
                                                .int32[3] = 128;
                                            break;
                                        default:
                                            break;
                                    }
                                }
                                break;
                            }
                            default:
                                break;
                        }
                        vk->vkCreateSampler(device, &createInfo, nullptr,
                                            &samplerInfo->emulatedborderSampler);
                    }
                    imageInfo.sampler = samplerInfo->emulatedborderSampler;
                }
            }
        }
        vk->vkUpdateDescriptorSets(device, descriptorWriteCount, descriptorWrites.get(),
                                   descriptorCopyCount, pDescriptorCopies);
    }

    VkResult on_vkCreateShaderModule(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                     Boxed<VkDevice> boxed_device,
                                     const VkShaderModuleCreateInfo* pCreateInfo,
                                     const VkAllocationCallbacks*, VkShaderModule* pShaderModule) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result =
            deviceDispatch->vkCreateShaderModule(device, pCreateInfo, nullptr, pShaderModule);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mShaderModuleInfo, *pShaderModule);
        auto& shaderModuleInfo = mShaderModuleInfo[*pShaderModule];
        shaderModuleInfo.device = device;

        shaderModuleInfo.boxed = new_boxed_non_dispatchable_VkShaderModule(*pShaderModule);
        *pShaderModule = shaderModuleInfo.boxed.value();

        return result;
    }

    void destroyShaderModuleWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                              VkShaderModule shaderModule, ShaderModuleInfo&) {
        deviceDispatch->vkDestroyShaderModule(device, shaderModule, nullptr);
    }

    void destroyShaderModuleLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                   VkShaderModule shaderModule) REQUIRES(mMutex) {
        auto shaderModuleInfoIt = mShaderModuleInfo.find(shaderModule);
        if (shaderModuleInfoIt == mShaderModuleInfo.end()) return;
        auto& shaderModuleInfo = shaderModuleInfoIt->second;

        destroyShaderModuleWithExclusiveInfo(device, deviceDispatch, shaderModule,
                                             shaderModuleInfo);

        mShaderModuleInfo.erase(shaderModuleInfoIt);
    }

    void on_vkDestroyShaderModule(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkDevice> boxed_device, VkShaderModule shaderModule,
                                  const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyShaderModuleLocked(device, deviceDispatch, shaderModule);
    }

    VkResult on_vkCreatePipelineCache(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                      Boxed<VkDevice> boxed_device,
                                      const VkPipelineCacheCreateInfo* pCreateInfo,
                                      const VkAllocationCallbacks*,
                                      VkPipelineCache* pPipelineCache) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result =
            deviceDispatch->vkCreatePipelineCache(device, pCreateInfo, nullptr, pPipelineCache);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mPipelineCacheInfo, *pPipelineCache);
        auto& pipelineCacheInfo = mPipelineCacheInfo[*pPipelineCache];
        pipelineCacheInfo.device = device;

        pipelineCacheInfo.boxed = new_boxed_non_dispatchable_VkPipelineCache(*pPipelineCache);
        *pPipelineCache = pipelineCacheInfo.boxed.value();

        return result;
    }

    void destroyPipelineCacheWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                               VkPipelineCache pipelineCache,
                                               PipelineCacheInfo& pipelineCacheInfo) {
        deviceDispatch->vkDestroyPipelineCache(device, pipelineCache, nullptr);
    }

    void destroyPipelineCacheLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                    VkPipelineCache pipelineCache) REQUIRES(mMutex) {
        auto pipelineCacheInfoIt = mPipelineCacheInfo.find(pipelineCache);
        if (pipelineCacheInfoIt == mPipelineCacheInfo.end()) return;
        auto& pipelineCacheInfo = pipelineCacheInfoIt->second;

        destroyPipelineCacheWithExclusiveInfo(device, deviceDispatch, pipelineCache,
                                              pipelineCacheInfo);

        mPipelineCacheInfo.erase(pipelineCache);
    }

    void on_vkDestroyPipelineCache(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device, VkPipelineCache pipelineCache,
                                   const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyPipelineCacheLocked(device, deviceDispatch, pipelineCache);
    }

    VkResult on_vkCreatePipelineLayout(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       Boxed<VkDevice> boxed_device,
                                       const VkPipelineLayoutCreateInfo* pCreateInfo,
                                       const VkAllocationCallbacks*,
                                       VkPipelineLayout* pPipelineLayout) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result =
            deviceDispatch->vkCreatePipelineLayout(device, pCreateInfo, nullptr, pPipelineLayout);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mPipelineLayoutInfo, *pPipelineLayout);
        auto& pipelineLayoutInfo = mPipelineLayoutInfo[*pPipelineLayout];
        pipelineLayoutInfo.device = device;

        pipelineLayoutInfo.boxed = new_boxed_non_dispatchable_VkPipelineLayout(*pPipelineLayout);
        *pPipelineLayout = pipelineLayoutInfo.boxed.value();

        return result;
    }

    void destroyPipelineLayoutWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                                VkPipelineLayout pipelineLayout,
                                                PipelineLayoutInfo& pipelineLayoutInfo) {
        deviceDispatch->vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
    }

    void destroyPipelineLayoutLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                     VkPipelineLayout pipelineLayout) REQUIRES(mMutex) {
        auto pipelineLayoutInfoIt = mPipelineLayoutInfo.find(pipelineLayout);
        if (pipelineLayoutInfoIt == mPipelineLayoutInfo.end()) return;
        auto& pipelineLayoutInfo = pipelineLayoutInfoIt->second;

        destroyPipelineLayoutWithExclusiveInfo(device, deviceDispatch, pipelineLayout,
                                               pipelineLayoutInfo);

        mPipelineLayoutInfo.erase(pipelineLayout);
    }

    // This call will be delayed as VulkanQueueSubmitWithCommands feature can change order
    // of the commands and pipeline layouts need to stay valid during recording.
    void on_vkDestroyPipelineLayout(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device, VkPipelineLayout pipelineLayout,
                                    const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyPipelineLayoutLocked(device, deviceDispatch, pipelineLayout);
    }

    VkResult on_vkCreateGraphicsPipelines(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkDevice> boxed_device, VkPipelineCache pipelineCache,
                                          uint32_t createInfoCount,
                                          const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                          const VkAllocationCallbacks*, VkPipeline* pPipelines) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result = deviceDispatch->vkCreateGraphicsPipelines(
            device, pipelineCache, createInfoCount, pCreateInfos, nullptr, pPipelines);
        if (result != VK_SUCCESS && result != VK_PIPELINE_COMPILE_REQUIRED) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        for (uint32_t i = 0; i < createInfoCount; i++) {
            if (!pPipelines[i]) {
                continue;
            }
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mPipelineInfo, pPipelines[i]);
            auto& pipelineInfo = mPipelineInfo[pPipelines[i]];
            pipelineInfo.device = device;

            pipelineInfo.boxed = new_boxed_non_dispatchable_VkPipeline(pPipelines[i]);
            pPipelines[i] = pipelineInfo.boxed.value();
        }

        return result;
    }

    VkResult on_vkCreateComputePipelines(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device, VkPipelineCache pipelineCache,
                                         uint32_t createInfoCount,
                                         const VkComputePipelineCreateInfo* pCreateInfos,
                                         const VkAllocationCallbacks*, VkPipeline* pPipelines) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result = deviceDispatch->vkCreateComputePipelines(
            device, pipelineCache, createInfoCount, pCreateInfos, nullptr, pPipelines);
        if (result != VK_SUCCESS && result != VK_PIPELINE_COMPILE_REQUIRED) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        for (uint32_t i = 0; i < createInfoCount; i++) {
            if (!pPipelines[i]) {
                continue;
            }
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mPipelineInfo, pPipelines[i]);
            auto& pipelineInfo = mPipelineInfo[pPipelines[i]];
            pipelineInfo.device = device;

            pipelineInfo.boxed = new_boxed_non_dispatchable_VkPipeline(pPipelines[i]);
            pPipelines[i] = pipelineInfo.boxed.value();
        }

        return result;
    }

    void destroyPipelineWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                          VkPipeline pipeline, PipelineInfo& pipelineInfo) {
        deviceDispatch->vkDestroyPipeline(device, pipeline, nullptr);
    }

    void destroyPipelineLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkPipeline pipeline)
        REQUIRES(mMutex) {
        auto pipelineInfoIt = mPipelineInfo.find(pipeline);
        if (pipelineInfoIt == mPipelineInfo.end()) return;
        auto& pipelineInfo = pipelineInfoIt->second;

        destroyPipelineWithExclusiveInfo(device, deviceDispatch, pipeline, pipelineInfo);

        mPipelineInfo.erase(pipeline);
    }

    void on_vkDestroyPipeline(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkDevice> boxed_device, VkPipeline pipeline,
                              const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyPipelineLocked(device, deviceDispatch, pipeline);
    }

    void trackShadowImageTransferLocked(VkCommandBuffer commandBuffer, VkImage srcImage,
                                        const ImageInfo* srcImgInfo, VkImage dstImage,
                                        const ImageInfo* dstImgInfo, VkImageLayout dstImageLayout)
        REQUIRES(mMutex) {
        if (mShadowedImageCount.load(std::memory_order_acquire) == 0) {
            return;
        }
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            return;
        }
        if (srcImage != VK_NULL_HANDLE && srcImgInfo &&
            std::holds_alternative<ImageInfo::ShadowedImageMemory>(srcImgInfo->memoryState) &&
            cmdBufferInfo->acquiredShadowImages.find(srcImage) ==
                cmdBufferInfo->acquiredShadowImages.end() &&
            cmdBufferInfo->renderedShadowImages.find(srcImage) ==
                cmdBufferInfo->renderedShadowImages.end() &&
            cmdBufferInfo->writtenShadowImages.find(srcImage) ==
                cmdBufferInfo->writtenShadowImages.end()) {
            cmdBufferInfo->readShadowImages.insert(srcImage);
            cmdBufferInfo->shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::ReadImage(srcImage));
        }
        if (dstImage != VK_NULL_HANDLE && dstImgInfo &&
            std::holds_alternative<ImageInfo::ShadowedImageMemory>(dstImgInfo->memoryState)) {
            cmdBufferInfo->writtenShadowImages.insert(dstImage);
            cmdBufferInfo->flushedShadowImages.erase(dstImage);
            if (dstImageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                const VkImageLayout adjustedLayout =
                    m_vkEmulation ? m_vkEmulation->adjustImageLayout(dstImageLayout)
                                  : dstImageLayout;
                cmdBufferInfo->imageLayouts[dstImage] = adjustedLayout;
                cmdBufferInfo->shadowSyncEvents.push_back(
                    CommandBufferInfo::ShadowSyncEvent::OptimalLayout(dstImage, adjustedLayout));
            }
        }
    }

    void on_vkCmdCopyImage(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                           Boxed<VkCommandBuffer> boxed_commandBuffer, VkImage srcImage,
                           VkImageLayout srcImageLayout, VkImage dstImage,
                           VkImageLayout dstImageLayout, uint32_t regionCount,
                           const VkImageCopy* pRegions) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* srcImg = gfxstream::base::find(mImageInfo, srcImage);
        auto* dstImg = gfxstream::base::find(mImageInfo, dstImage);
        if (!srcImg || !dstImg) return;

        VkDevice device = srcImg->device;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return;

        if (!srcImg->compressInfo && !dstImg->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, srcImage, srcImg, dstImage, dstImg,
                                           dstImageLayout);
            vk->vkCmdCopyImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                               regionCount, pRegions);
            return;
        }
        VkImage srcImageMip = srcImage;
        VkImage dstImageMip = dstImage;
        for (uint32_t r = 0; r < regionCount; r++) {
            if (srcImg->compressInfo) {
                srcImageMip =
                    srcImg->compressInfo->compressedMipmap(pRegions[r].srcSubresource.mipLevel);
                if (srcImageMip == VK_NULL_HANDLE) continue;
            }
            if (dstImg->compressInfo) {
                dstImageMip =
                    dstImg->compressInfo->compressedMipmap(pRegions[r].dstSubresource.mipLevel);
                if (dstImageMip == VK_NULL_HANDLE) continue;
            }
            VkImageCopy region = CompressedImageInfo::getCompressedMipmapsImageCopy(
                pRegions[r], srcImg->compressInfo.get(), dstImg->compressInfo.get());
            vk->vkCmdCopyImage(commandBuffer, srcImageMip, srcImageLayout, dstImageMip,
                               dstImageLayout, 1, &region);
        }
    }

    void on_vkCmdCopyImageToBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkCommandBuffer> boxed_commandBuffer, VkImage srcImage,
                                   VkImageLayout srcImageLayout, VkBuffer dstBuffer,
                                   uint32_t regionCount, const VkBufferImageCopy* pRegions) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, srcImage);
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, dstBuffer);
        if (!imageInfo || !bufferInfo) return;
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, srcImage, imageInfo, VK_NULL_HANDLE,
                                           nullptr, VK_IMAGE_LAYOUT_UNDEFINED);
            vk->vkCmdCopyImageToBuffer(commandBuffer, srcImage, srcImageLayout, dstBuffer,
                                       regionCount, pRegions);
            return;
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < regionCount; r++) {
            uint32_t mipLevel = pRegions[r].imageSubresource.mipLevel;
            VkImage mipImage = cmpInfo.compressedMipmap(mipLevel);
            if (mipImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy region = cmpInfo.getBufferImageCopy(pRegions[r]);
            vk->vkCmdCopyImageToBuffer(commandBuffer, mipImage,
                                       srcImageLayout, dstBuffer, 1, &region);
        }
    }

    void on_vkCmdCopyImage2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                            Boxed<VkCommandBuffer> boxed_commandBuffer,
                            const VkCopyImageInfo2* pCopyImageInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* srcImg = gfxstream::base::find(mImageInfo, pCopyImageInfo->srcImage);
        auto* dstImg = gfxstream::base::find(mImageInfo, pCopyImageInfo->dstImage);
        if (!srcImg || !dstImg) return;

        VkDevice device = srcImg->device;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return;

        if (!srcImg->compressInfo && !dstImg->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, pCopyImageInfo->srcImage, srcImg,
                                           pCopyImageInfo->dstImage, dstImg,
                                           pCopyImageInfo->dstImageLayout);
            vk->vkCmdCopyImage2(commandBuffer, pCopyImageInfo);
            return;
        }
        VkImage srcImageMip = pCopyImageInfo->srcImage;
        VkImage dstImageMip = pCopyImageInfo->dstImage;
        for (uint32_t r = 0; r < pCopyImageInfo->regionCount; r++) {
            if (srcImg->compressInfo) {
                srcImageMip = srcImg->compressInfo->compressedMipmap(
                    pCopyImageInfo->pRegions[r].srcSubresource.mipLevel);
                if (srcImageMip == VK_NULL_HANDLE) continue;
            }
            if (dstImg->compressInfo) {
                dstImageMip = dstImg->compressInfo->compressedMipmap(
                    pCopyImageInfo->pRegions[r].dstSubresource.mipLevel);
                if (dstImageMip == VK_NULL_HANDLE) continue;
            }

            VkCopyImageInfo2 inf2 = *pCopyImageInfo;
            inf2.regionCount = 1;
            inf2.srcImage = srcImageMip;
            inf2.dstImage = dstImageMip;

            VkImageCopy2 region = CompressedImageInfo::getCompressedMipmapsImageCopy(
                pCopyImageInfo->pRegions[r], srcImg->compressInfo.get(), dstImg->compressInfo.get());
            inf2.pRegions = &region;

            vk->vkCmdCopyImage2(commandBuffer, &inf2);
        }
    }

    void on_vkCmdCopyImageToBuffer2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkCommandBuffer> boxed_commandBuffer,
                                    const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyImageToBufferInfo->srcImage);
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, pCopyImageToBufferInfo->dstBuffer);
        if (!imageInfo || !bufferInfo) return;
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, pCopyImageToBufferInfo->srcImage,
                                           imageInfo, VK_NULL_HANDLE, nullptr,
                                           VK_IMAGE_LAYOUT_UNDEFINED);
            vk->vkCmdCopyImageToBuffer2(commandBuffer, pCopyImageToBufferInfo);
            return;
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < pCopyImageToBufferInfo->regionCount; r++) {
            uint32_t mipLevel = pCopyImageToBufferInfo->pRegions[r].imageSubresource.mipLevel;
            VkImage mipImage = cmpInfo.compressedMipmap(mipLevel);
            if (mipImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy2 region = cmpInfo.getBufferImageCopy(pCopyImageToBufferInfo->pRegions[r]);
            VkCopyImageToBufferInfo2 inf = *pCopyImageToBufferInfo;
            inf.regionCount = 1;
            inf.pRegions = &region;
            inf.srcImage = mipImage;

            vk->vkCmdCopyImageToBuffer2(commandBuffer, &inf);
        }
    }

    void on_vkCmdCopyImage2KHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                               Boxed<VkCommandBuffer> boxed_commandBuffer,
                               const VkCopyImageInfo2KHR* pCopyImageInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* srcImg = gfxstream::base::find(mImageInfo, pCopyImageInfo->srcImage);
        auto* dstImg = gfxstream::base::find(mImageInfo, pCopyImageInfo->dstImage);
        if (!srcImg || !dstImg) return;

        VkDevice device = srcImg->device;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return;

        if (!srcImg->compressInfo && !dstImg->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, pCopyImageInfo->srcImage, srcImg,
                                           pCopyImageInfo->dstImage, dstImg,
                                           pCopyImageInfo->dstImageLayout);
            vk->vkCmdCopyImage2KHR(commandBuffer, pCopyImageInfo);
            return;
        }
        VkImage srcImageMip = pCopyImageInfo->srcImage;
        VkImage dstImageMip = pCopyImageInfo->dstImage;
        for (uint32_t r = 0; r < pCopyImageInfo->regionCount; r++) {
            if (srcImg->compressInfo) {
                srcImageMip = srcImg->compressInfo->compressedMipmap(
                    pCopyImageInfo->pRegions[r].srcSubresource.mipLevel);
                if (srcImageMip == VK_NULL_HANDLE) continue;
            }
            if (dstImg->compressInfo) {
                dstImageMip = dstImg->compressInfo->compressedMipmap(
                    pCopyImageInfo->pRegions[r].dstSubresource.mipLevel);
                if (dstImageMip == VK_NULL_HANDLE) continue;
            }

            VkCopyImageInfo2KHR inf2 = *pCopyImageInfo;
            inf2.regionCount = 1;
            inf2.srcImage = srcImageMip;
            inf2.dstImage = dstImageMip;

            VkImageCopy2KHR region = CompressedImageInfo::getCompressedMipmapsImageCopy(
                pCopyImageInfo->pRegions[r], srcImg->compressInfo.get(), dstImg->compressInfo.get());
            inf2.pRegions = &region;

            vk->vkCmdCopyImage2KHR(commandBuffer, &inf2);
        }
    }

    void on_vkCmdCopyImageToBuffer2KHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       Boxed<VkCommandBuffer> boxed_commandBuffer,
                                       const VkCopyImageToBufferInfo2KHR* pCopyImageToBufferInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyImageToBufferInfo->srcImage);
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, pCopyImageToBufferInfo->dstBuffer);
        if (!imageInfo || !bufferInfo) return;
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, pCopyImageToBufferInfo->srcImage,
                                           imageInfo, VK_NULL_HANDLE, nullptr,
                                           VK_IMAGE_LAYOUT_UNDEFINED);
            vk->vkCmdCopyImageToBuffer2KHR(commandBuffer, pCopyImageToBufferInfo);
            return;
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < pCopyImageToBufferInfo->regionCount; r++) {
            uint32_t mipLevel = pCopyImageToBufferInfo->pRegions[r].imageSubresource.mipLevel;
            VkImage mipImage = cmpInfo.compressedMipmap(mipLevel);
            if (mipImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy2KHR region = cmpInfo.getBufferImageCopy(pCopyImageToBufferInfo->pRegions[r]);
            VkCopyImageToBufferInfo2KHR inf = *pCopyImageToBufferInfo;
            inf.regionCount = 1;
            inf.pRegions = &region;
            inf.srcImage = mipImage;

            vk->vkCmdCopyImageToBuffer2KHR(commandBuffer, &inf);
        }
    }

    // An AHB-backed image does not need to be CPU-mappable, and it
    // must not be: if the guest picks a HOST_VISIBLE memory type, gfxstream has to expose the
    // allocation as a mappable blob, and crosvm's resource_map_blob() only accepts Mesa handles --
    // an AHB-backed blob fails with "invalid Mesa handle" and the guest's mmap64 returns EINVAL.
    // So hand back only the device-local, non-host-visible subset when one exists.
    void on_vkGetImageMemoryRequirements(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device, VkImage image,
                                         VkMemoryRequirements* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            tiling = imageTilingLocked(image);
        }
        getImageMemoryRequirements(vk, device, image, tiling, pMemoryRequirements);
        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("Failed to find device info for device: %p", device);
            return;
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_ERROR("Failed to find physical device info for physical device: %p",
                            deviceInfo->physicalDevice);
            return;
        }

        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;
        updateImageMemoryRequirementsLocked(device, image, pMemoryRequirements);
        physicalDeviceMemHelper->transformToGuestImageMemoryRequirements(
            imageTilingLocked(image), pMemoryRequirements);
    }

    // A driver that defers the layout also reports rowPitch=0; answer with the AHB's stride.
    void on_vkGetImageSubresourceLayout(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                        Boxed<VkDevice> boxed_device, VkImage image,
                                        const VkImageSubresource* pSubresource,
                                        VkSubresourceLayout* pLayout) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkImageSubresource subresource = *pSubresource;
        VkImage targetImage = image;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* imageInfo = gfxstream::base::find(mImageInfo, image);
            if (imageInfo && imageInfo->compressInfo) {
                if (subresource.mipLevel >= imageInfo->imageCreateInfoShallow.mipLevels) {
                    GFXSTREAM_ERROR("%s: Invalid mip level %u.", __func__, subresource.mipLevel);
                    *pLayout = {};
                    return;
                }
                targetImage = imageInfo->compressInfo->compressedMipmap(subresource.mipLevel);
                subresource.mipLevel = 0;
            } else if (imageInfo) {
                adjustSubresourceAspectForTiling(imageInfo->imageCreateInfoShallow.tiling,
                                                 &subresource.aspectMask);
            }
        }
        vk->vkGetImageSubresourceLayout(device, targetImage, &subresource, pLayout);
#ifdef __ANDROID__
        if (pLayout && pLayout->rowPitch == 0) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* dlInfo = gfxstream::base::find(mImageInfo, image);
            if (dlInfo && dlInfo->deferredLayout.rowPitch > 0) {
                pLayout->rowPitch = dlInfo->deferredLayout.rowPitch;
                if (pLayout->size == 0) pLayout->size = dlInfo->deferredLayout.size;
                GFXSTREAM_INFO("DL-AHB stride image=%p rowPitch=%llu", (void*)image,
                               (unsigned long long)pLayout->rowPitch);
            }
        }
#endif
    }

    // Calls whichever vkGetImageSubresourceLayout2 entry point the device supports. Returns false
    // if there is none.
    static bool getImageSubresourceLayout2(VulkanDispatch* vk, VkDevice device, VkImage image,
                                           const VkImageSubresource2* pSubresource,
                                           VkSubresourceLayout2* pLayout) {
        if (vk->vkGetImageSubresourceLayout2) {
            vk->vkGetImageSubresourceLayout2(device, image, pSubresource, pLayout);
        } else if (vk->vkGetImageSubresourceLayout2EXT) {
            vk->vkGetImageSubresourceLayout2EXT(device, image, pSubresource, pLayout);
        } else if (vk->vkGetImageSubresourceLayout2KHR) {
            vk->vkGetImageSubresourceLayout2KHR(device, image, pSubresource, pLayout);
        } else {
            return false;
        }
        return true;
    }

    void on_vkGetImageSubresourceLayout2(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device, VkImage image,
                                         const VkImageSubresource2* pSubresource,
                                         VkSubresourceLayout2* pLayout) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkImageSubresource2 subresource = *pSubresource;
        VkImage targetImage = image;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* imageInfo = gfxstream::base::find(mImageInfo, image);
            if (imageInfo && imageInfo->compressInfo) {
                const uint32_t mipLevel = subresource.imageSubresource.mipLevel;
                if (mipLevel >= imageInfo->imageCreateInfoShallow.mipLevels) {
                    GFXSTREAM_ERROR("%s: Invalid mip level %u.", __func__, mipLevel);
                    pLayout->subresourceLayout = {};
                    return;
                }
                targetImage = imageInfo->compressInfo->compressedMipmap(mipLevel);
                subresource.imageSubresource.mipLevel = 0;
            } else if (imageInfo) {
                adjustSubresourceAspectForTiling(imageInfo->imageCreateInfoShallow.tiling,
                                                 &subresource.imageSubresource.aspectMask);
            }
        }
        getImageSubresourceLayout2(vk, device, targetImage, &subresource, pLayout);
#ifdef __ANDROID__
        if (pLayout && pLayout->subresourceLayout.rowPitch == 0) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* dlInfo = gfxstream::base::find(mImageInfo, image);
            if (dlInfo && dlInfo->deferredLayout.rowPitch > 0) {
                pLayout->subresourceLayout.rowPitch = dlInfo->deferredLayout.rowPitch;
                if (pLayout->subresourceLayout.size == 0) {
                    pLayout->subresourceLayout.size = dlInfo->deferredLayout.size;
                }
                GFXSTREAM_INFO("DL-AHB stride image=%p rowPitch=%llu", (void*)image,
                               (unsigned long long)pLayout->subresourceLayout.rowPitch);
            }
        }
#endif
    }

    // Returns the size of the host memory that a host image copy region accesses: the offset of
    // the last texel block that it copies plus the size of that block. Returns std::nullopt if the
    // region is invalid or would access more than UINT32_MAX bytes, the largest
    // VkHostPointerResolveGOOGLE::pointerSize.
    template <typename HostImageCopyRegion>
    std::optional<uint64_t> getHostImageCopyMemorySize(VulkanDispatch* vk, VkDevice device,
                                                       VkImage image, const ImageInfo& imageInfo,
                                                       VkHostImageCopyFlags flags,
                                                       const HostImageCopyRegion& region) {
        constexpr uint64_t kMaxSize = std::numeric_limits<uint32_t>::max();

        const VkImageCreateInfo& createInfo = imageInfo.imageCreateInfoShallow;
        const VkImageSubresourceLayers& subresource = region.imageSubresource;
        if (subresource.mipLevel >= createInfo.mipLevels ||
            subresource.baseArrayLayer >= createInfo.arrayLayers) {
            return std::nullopt;
        }
        const uint32_t availableLayers = createInfo.arrayLayers - subresource.baseArrayLayer;
        const uint32_t layerCount = subresource.layerCount == VK_REMAINING_ARRAY_LAYERS
                                        ? availableLayers
                                        : subresource.layerCount;
        if (layerCount == 0 || layerCount > availableLayers) {
            return std::nullopt;
        }

        if (flags & VK_HOST_IMAGE_COPY_MEMCPY_BIT) {
            // Each layer is copied as VkSubresourceHostMemcpySize::size bytes in an
            // implementation-defined layout. Query the image that the copy will access.
            VkImage copyImage = image;
            uint32_t copyMipLevel = subresource.mipLevel;
            if (imageInfo.compressInfo) {
                copyImage = imageInfo.compressInfo->compressedMipmap(subresource.mipLevel);
                copyMipLevel = 0;
            }
            uint64_t size = 0;
            for (uint32_t i = 0; i < layerCount; ++i) {
                VkImageSubresource2 copySubresource = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2,
                    .pNext = nullptr,
                    .imageSubresource =
                        {
                            .aspectMask = subresource.aspectMask,
                            .mipLevel = copyMipLevel,
                            .arrayLayer = subresource.baseArrayLayer + i,
                        },
                };
                if (!imageInfo.compressInfo) {
                    adjustSubresourceAspectForTiling(createInfo.tiling,
                                                     &copySubresource.imageSubresource.aspectMask);
                }
                VkSubresourceHostMemcpySize memcpySize = {
                    .sType = VK_STRUCTURE_TYPE_SUBRESOURCE_HOST_MEMCPY_SIZE,
                    .pNext = nullptr,
                    .size = 0,
                };
                VkSubresourceLayout2 layout = {
                    .sType = VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2,
                    .pNext = &memcpySize,
                };
                if (!getImageSubresourceLayout2(vk, device, copyImage, &copySubresource, &layout) ||
                    memcpySize.size == 0 || memcpySize.size > kMaxSize - size) {
                    return std::nullopt;
                }
                size += memcpySize.size;
            }
            return size;
        }

        // Emulated compressed images are copied with the layout of the guest's format.
        const VkFormat format = imageInfo.compressInfo ? imageInfo.compressInfo->compressedFormat()
                                                       : createInfo.format;
        const std::optional<TexelBlockInfo> block =
            getCopyTexelBlockInfo(format, subresource.aspectMask);
        if (!block || block->width == 0 || block->height == 0 || block->depth == 0) {
            return std::nullopt;
        }

        const VkExtent3D& extent = region.imageExtent;
        if (extent.width == 0 || extent.height == 0 || extent.depth == 0 ||
            (region.memoryRowLength != 0 && region.memoryRowLength < extent.width) ||
            (region.memoryImageHeight != 0 && region.memoryImageHeight < extent.height)) {
            return std::nullopt;
        }
        const uint64_t rowLength = region.memoryRowLength ? region.memoryRowLength : extent.width;
        const uint64_t imageHeight =
            region.memoryImageHeight ? region.memoryImageHeight : extent.height;
        auto ceilDiv = [](uint64_t value, uint64_t divisor) {
            return (value + divisor - 1) / divisor;
        };

        // All operands are at most kMaxSize, so the products fit in 64 bits before being clamped.
        bool tooLarge = false;
        auto mul = [&](uint64_t a, uint64_t b) {
            const uint64_t product = a * b;
            if (product > kMaxSize) {
                tooLarge = true;
                return kMaxSize;
            }
            return product;
        };
        const uint64_t depthBlocks = ceilDiv(extent.depth, block->depth);
        const uint64_t rowPitch = mul(ceilDiv(rowLength, block->width), block->sizeBytes);
        const uint64_t slicePitch = mul(ceilDiv(imageHeight, block->height), rowPitch);
        const uint64_t layerPitch = mul(depthBlocks, slicePitch);
        const uint64_t size = mul(layerCount - 1, layerPitch) + mul(depthBlocks - 1, slicePitch) +
                              mul(ceilDiv(extent.height, block->height) - 1, rowPitch) +
                              mul(ceilDiv(extent.width, block->width), block->sizeBytes);
        if (tooLarge || size > kMaxSize) {
            return std::nullopt;
        }
        return size;
    }

    // Checks that every region of a host image copy points at memory received from the guest in
    // VkHostPointerResolveGOOGLE, and that this memory is large enough for the copy. Without the
    // struct, pHostPointer points at a single byte, see transformImpl_VkMemoryToImageCopy_tohost().
    template <typename HostImageCopyRegion>
    bool validateHostImageCopyRegions(VulkanDispatch* vk, VkDevice device, VkImage image,
                                      const ImageInfo& imageInfo, VkHostImageCopyFlags flags,
                                      uint32_t regionCount, const HostImageCopyRegion* pRegions) {
        for (uint32_t r = 0; r < regionCount; r++) {
            const HostImageCopyRegion& region = pRegions[r];
            const VkHostPointerResolveGOOGLE* hostPtrResolve =
                vk_find_struct<VkHostPointerResolveGOOGLE>(&region);
            if (!hostPtrResolve || !hostPtrResolve->pHostPointer ||
                region.pHostPointer != hostPtrResolve->pHostPointer) {
                GFXSTREAM_ERROR("%s: Region %u has no VkHostPointerResolveGOOGLE data.", __func__,
                                r);
                return false;
            }
            const std::optional<uint64_t> size =
                getHostImageCopyMemorySize(vk, device, image, imageInfo, flags, region);
            if (!size) {
                GFXSTREAM_ERROR("%s: Region %u is invalid.", __func__, r);
                return false;
            }
            if (*size > hostPtrResolve->pointerSize) {
                GFXSTREAM_ERROR("%s: Region %u accesses %" PRIu64 " bytes, but only %u are available.",
                                __func__, r, *size, hostPtrResolve->pointerSize);
                return false;
            }
        }
        return true;
    }

    VkResult on_vkCopyMemoryToImage_common(bool isExt, Boxed<VkDevice> boxed_device,
                                           const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        auto copyMemoryToImageFn =
            isExt ? (vk->vkCopyMemoryToImageEXT ? vk->vkCopyMemoryToImageEXT
                                                : vk->vkCopyMemoryToImage)
                  : (vk->vkCopyMemoryToImage ? vk->vkCopyMemoryToImage
                                             : vk->vkCopyMemoryToImageEXT);
        if (!copyMemoryToImageFn) {
            GFXSTREAM_ERROR("%s: Host image copy is not supported by host driver.", __func__);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyMemoryToImageInfo->dstImage);
        if (!imageInfo) return VK_ERROR_INITIALIZATION_FAILED;
        if (!validateHostImageCopyRegions(vk, device, pCopyMemoryToImageInfo->dstImage, *imageInfo,
                                          pCopyMemoryToImageInfo->flags,
                                          pCopyMemoryToImageInfo->regionCount,
                                          pCopyMemoryToImageInfo->pRegions)) {
            return VK_ERROR_VALIDATION_FAILED;
        }
        if (!imageInfo->compressInfo) {
            return copyMemoryToImageFn(device, pCopyMemoryToImageInfo);
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < pCopyMemoryToImageInfo->regionCount; r++) {
            uint32_t mipLevel = pCopyMemoryToImageInfo->pRegions[r].imageSubresource.mipLevel;
            VkMemoryToImageCopy region =
                cmpInfo.getMemoryToImageCopy(pCopyMemoryToImageInfo->pRegions[r]);
            VkCopyMemoryToImageInfo inf = *pCopyMemoryToImageInfo;
            inf.dstImage = cmpInfo.compressedMipmap(mipLevel);
            inf.regionCount = 1;
            inf.pRegions = &region;

            VkResult res = copyMemoryToImageFn(device, &inf);
            if (res != VK_SUCCESS) return res;
        }
        return VK_SUCCESS;
    }

    VkResult on_vkCopyMemoryToImage(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
        return on_vkCopyMemoryToImage_common(false, boxed_device, pCopyMemoryToImageInfo);
    }

    VkResult on_vkCopyMemoryToImageEXT(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                       Boxed<VkDevice> boxed_device,
                                       const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
        return on_vkCopyMemoryToImage_common(true, boxed_device, pCopyMemoryToImageInfo);
    }

    VkResult on_vkCopyImageToMemory_common(bool isExt, Boxed<VkDevice> boxed_device,
                                           const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        auto copyImageToMemoryFn =
            isExt ? (vk->vkCopyImageToMemoryEXT ? vk->vkCopyImageToMemoryEXT
                                                : vk->vkCopyImageToMemory)
                  : (vk->vkCopyImageToMemory ? vk->vkCopyImageToMemory
                                             : vk->vkCopyImageToMemoryEXT);
        if (!copyImageToMemoryFn) {
            GFXSTREAM_ERROR("%s: Host image copy is not supported by host driver.", __func__);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyImageToMemoryInfo->srcImage);
        if (!imageInfo) return VK_ERROR_INITIALIZATION_FAILED;
        if (!validateHostImageCopyRegions(vk, device, pCopyImageToMemoryInfo->srcImage, *imageInfo,
                                          pCopyImageToMemoryInfo->flags,
                                          pCopyImageToMemoryInfo->regionCount,
                                          pCopyImageToMemoryInfo->pRegions)) {
            return VK_ERROR_VALIDATION_FAILED;
        }
        if (!imageInfo->compressInfo) {
            return copyImageToMemoryFn(device, pCopyImageToMemoryInfo);
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < pCopyImageToMemoryInfo->regionCount; r++) {
            uint32_t mipLevel = pCopyImageToMemoryInfo->pRegions[r].imageSubresource.mipLevel;
            VkImageToMemoryCopy region =
                cmpInfo.getImageToMemoryCopy(pCopyImageToMemoryInfo->pRegions[r]);
            VkCopyImageToMemoryInfo inf = *pCopyImageToMemoryInfo;
            inf.srcImage = cmpInfo.compressedMipmap(mipLevel);
            inf.regionCount = 1;
            inf.pRegions = &region;

            VkResult res = copyImageToMemoryFn(device, &inf);
            if (res != VK_SUCCESS) return res;
        }
        return VK_SUCCESS;
    }

    VkResult on_vkCopyImageToMemory(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
        return on_vkCopyImageToMemory_common(false, boxed_device, pCopyImageToMemoryInfo);
    }

    VkResult on_vkCopyImageToMemoryEXT(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                       Boxed<VkDevice> boxed_device,
                                       const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
        return on_vkCopyImageToMemory_common(true, boxed_device, pCopyImageToMemoryInfo);
    }

    VkResult on_vkCopyImageToImage_common(bool isExt, Boxed<VkDevice> boxed_device,
                                          const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        auto copyImageToImageFn =
            isExt ? (vk->vkCopyImageToImageEXT ? vk->vkCopyImageToImageEXT
                                               : vk->vkCopyImageToImage)
                  : (vk->vkCopyImageToImage ? vk->vkCopyImageToImage
                                            : vk->vkCopyImageToImageEXT);
        if (!copyImageToImageFn) {
            GFXSTREAM_ERROR("%s: Host image copy is not supported by host driver.", __func__);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        auto* srcImg = gfxstream::base::find(mImageInfo, pCopyImageToImageInfo->srcImage);
        auto* dstImg = gfxstream::base::find(mImageInfo, pCopyImageToImageInfo->dstImage);
        if (!srcImg || !dstImg) return VK_ERROR_INITIALIZATION_FAILED;

        if (!srcImg->compressInfo && !dstImg->compressInfo) {
            return copyImageToImageFn(device, pCopyImageToImageInfo);
        }

        for (uint32_t r = 0; r < pCopyImageToImageInfo->regionCount; r++) {
            const VkImageCopy2& region = pCopyImageToImageInfo->pRegions[r];
            if ((srcImg->compressInfo &&
                 region.srcSubresource.mipLevel >= srcImg->imageCreateInfoShallow.mipLevels) ||
                (dstImg->compressInfo &&
                 region.dstSubresource.mipLevel >= dstImg->imageCreateInfoShallow.mipLevels)) {
                GFXSTREAM_ERROR("%s: Region %u has an invalid mip level.", __func__, r);
                return VK_ERROR_VALIDATION_FAILED;
            }
        }

        VkImage srcImageMip = pCopyImageToImageInfo->srcImage;
        VkImage dstImageMip = pCopyImageToImageInfo->dstImage;
        for (uint32_t r = 0; r < pCopyImageToImageInfo->regionCount; r++) {
            if (srcImg->compressInfo) {
                srcImageMip = srcImg->compressInfo->compressedMipmap(
                    pCopyImageToImageInfo->pRegions[r].srcSubresource.mipLevel);
            }
            if (dstImg->compressInfo) {
                dstImageMip = dstImg->compressInfo->compressedMipmap(
                    pCopyImageToImageInfo->pRegions[r].dstSubresource.mipLevel);
            }

            VkCopyImageToImageInfo inf = *pCopyImageToImageInfo;
            inf.regionCount = 1;
            inf.srcImage = srcImageMip;
            inf.dstImage = dstImageMip;

            VkImageCopy2 region = CompressedImageInfo::getCompressedMipmapsImageCopy(
                pCopyImageToImageInfo->pRegions[r], srcImg->compressInfo.get(),
                dstImg->compressInfo.get());
            inf.pRegions = &region;

            VkResult res = copyImageToImageFn(device, &inf);
            if (res != VK_SUCCESS) return res;
        }
        return VK_SUCCESS;
    }

    VkResult on_vkCopyImageToImage(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device,
                                   const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
        return on_vkCopyImageToImage_common(false, boxed_device, pCopyImageToImageInfo);
    }

    VkResult on_vkCopyImageToImageEXT(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                      Boxed<VkDevice> boxed_device,
                                      const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
        return on_vkCopyImageToImage_common(true, boxed_device, pCopyImageToImageInfo);
    }

    VkResult on_vkTransitionImageLayout_common(
        bool isExt, Boxed<VkDevice> boxed_device, uint32_t transitionCount,
        const VkHostImageLayoutTransitionInfo* pTransitions) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        auto transitionImageLayoutFn =
            isExt ? (vk->vkTransitionImageLayoutEXT ? vk->vkTransitionImageLayoutEXT
                                                    : vk->vkTransitionImageLayout)
                  : (vk->vkTransitionImageLayout ? vk->vkTransitionImageLayout
                                                 : vk->vkTransitionImageLayoutEXT);
        if (!transitionImageLayoutFn) {
            GFXSTREAM_ERROR("%s: Host image copy is not supported by host driver.", __func__);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        std::vector<VkHostImageLayoutTransitionInfo> expandedTransitions;
        expandedTransitions.reserve(transitionCount);
        for (uint32_t i = 0; i < transitionCount; i++) {
            const VkHostImageLayoutTransitionInfo& srcTransition = pTransitions[i];
            auto* imageInfo = gfxstream::base::find(mImageInfo, srcTransition.image);
            if (imageInfo && imageInfo->compressInfo) {
                const VkImageSubresourceRange& range = srcTransition.subresourceRange;
                const uint32_t mipLevels = imageInfo->imageCreateInfoShallow.mipLevels;
                if (range.baseMipLevel >= mipLevels ||
                    (range.levelCount != VK_REMAINING_MIP_LEVELS &&
                     range.levelCount > mipLevels - range.baseMipLevel)) {
                    GFXSTREAM_ERROR("%s: Transition %u has an invalid mip range.", __func__, i);
                    return VK_ERROR_VALIDATION_FAILED;
                }
                std::vector<VkHostImageLayoutTransitionInfo> cmpTransitions =
                    imageInfo->compressInfo->getImageLayoutTransitions(srcTransition);
                expandedTransitions.insert(expandedTransitions.end(), cmpTransitions.begin(),
                                           cmpTransitions.end());
            } else {
                expandedTransitions.push_back(srcTransition);
            }
        }
        return transitionImageLayoutFn(device, static_cast<uint32_t>(expandedTransitions.size()),
                                       expandedTransitions.data());
    }

    VkResult on_vkTransitionImageLayout(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                        Boxed<VkDevice> boxed_device, uint32_t transitionCount,
                                        const VkHostImageLayoutTransitionInfo* pTransitions) {
        return on_vkTransitionImageLayout_common(false, boxed_device, transitionCount, pTransitions);
    }

    VkResult on_vkTransitionImageLayoutEXT(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle,
                                           Boxed<VkDevice> boxed_device, uint32_t transitionCount,
                                           const VkHostImageLayoutTransitionInfo* pTransitions) {
        return on_vkTransitionImageLayout_common(true, boxed_device, transitionCount, pTransitions);
    }

    void on_vkGetImageMemoryRequirements2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkDevice> boxed_device,
                                          const VkImageMemoryRequirementsInfo2* pInfo,
                                          VkMemoryRequirements2* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("Failed to find device info for device: %p", device);
            return;
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_ERROR("Failed to find physical device info for physical device: %p",
                            deviceInfo->physicalDevice);
            return;
        }

        if ((physicalDeviceInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) &&
            vk->vkGetImageMemoryRequirements2) {
            vk->vkGetImageMemoryRequirements2(device, pInfo, pMemoryRequirements);
        } else if (hasDeviceExtension(device, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) {
            vk->vkGetImageMemoryRequirements2KHR(device, pInfo, pMemoryRequirements);
        } else {
            if (pInfo->pNext) {
                GFXSTREAM_ERROR(
                    "Warning: trying to use extension struct in VkMemoryRequirements2 without "
                    "having enabled the extension!");
            }

            vk->vkGetImageMemoryRequirements(device, pInfo->image,
                                             &pMemoryRequirements->memoryRequirements);
        }

        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;
        updateImageMemoryRequirementsLocked(device, pInfo->image,
                                            &pMemoryRequirements->memoryRequirements);
#ifdef __ANDROID__
        if (auto* dedicatedReqs =
                vk_find_struct<VkMemoryDedicatedRequirements>(pMemoryRequirements)) {
            auto* imageInfo = gfxstream::base::find(mImageInfo, pInfo->image);
            if (imageInfo &&
                (imageInfo->deferredLayout.size > 0 ||
                 (imageInfo->externalHandleTypes &
                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID))) {
                dedicatedReqs->prefersDedicatedAllocation = VK_TRUE;
                dedicatedReqs->requiresDedicatedAllocation = VK_TRUE;
            }
        }
#endif
        physicalDeviceMemHelper->transformToGuestImageMemoryRequirements(
            imageTilingLocked(pInfo->image), &pMemoryRequirements->memoryRequirements);
    }

    void on_vkGetBufferMemoryRequirements(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkDevice> boxed_device, VkBuffer buffer,
                                          VkMemoryRequirements* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        vk->vkGetBufferMemoryRequirements(device, buffer, pMemoryRequirements);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_FATAL("Failed to find device info for device: %p", device);
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_FATAL("No physical device info available for VkPhysicalDevice: %p",
                            deviceInfo->physicalDevice);
        }

        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;
        physicalDeviceMemHelper->transformToGuestMemoryRequirements(pMemoryRequirements);
    }

    void on_vkGetBufferMemoryRequirements2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                           Boxed<VkDevice> boxed_device,
                                           const VkBufferMemoryRequirementsInfo2* pInfo,
                                           VkMemoryRequirements2* pMemoryRequirements) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            GFXSTREAM_ERROR("Failed to find device info for device: %p", device);
            return;
        }

        auto* physicalDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
        if (!physicalDeviceInfo) {
            GFXSTREAM_FATAL("No available for VkPhysicalDevice:%p", deviceInfo->physicalDevice);
        }

        if ((physicalDeviceInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) &&
            vk->vkGetBufferMemoryRequirements2) {
            vk->vkGetBufferMemoryRequirements2(device, pInfo, pMemoryRequirements);
        } else if (hasDeviceExtension(device, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) {
            vk->vkGetBufferMemoryRequirements2KHR(device, pInfo, pMemoryRequirements);
        } else {
            if (pInfo->pNext) {
                GFXSTREAM_ERROR(
                    "Warning: trying to use extension struct in VkMemoryRequirements2 without "
                    "having enabled the extension!");
            }

            vk->vkGetBufferMemoryRequirements(device, pInfo->buffer,
                                              &pMemoryRequirements->memoryRequirements);
        }

        auto& physicalDeviceMemHelper = physicalDeviceInfo->memoryPropertiesHelper;
        physicalDeviceMemHelper->transformToGuestMemoryRequirements(
            &pMemoryRequirements->memoryRequirements);
    }

    void on_vkCmdCopyBufferToImage(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkCommandBuffer> boxed_commandBuffer, VkBuffer srcBuffer,
                                   VkImage dstImage, VkImageLayout dstImageLayout,
                                   uint32_t regionCount, const VkBufferImageCopy* pRegions,
                                   const VkDecoderContext& context) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, dstImage);
        if (!imageInfo) return;
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, srcBuffer);
        if (!bufferInfo) {
            return;
        }
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            return;
        }
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, VK_NULL_HANDLE, nullptr, dstImage,
                                           imageInfo, dstImageLayout);
            vk->vkCmdCopyBufferToImage(commandBuffer, srcBuffer, dstImage, dstImageLayout,
                                       regionCount, pRegions);
            return;
        }
        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;

        for (uint32_t r = 0; r < regionCount; r++) {
            uint32_t mipLevel = pRegions[r].imageSubresource.mipLevel;
            VkImage mipImage = cmpInfo.compressedMipmap(mipLevel);
            if (mipImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy region = cmpInfo.getBufferImageCopy(pRegions[r]);
            vk->vkCmdCopyBufferToImage(commandBuffer, srcBuffer, mipImage,
                                       dstImageLayout, 1, &region);
        }

        if (cmpInfo.canDecompressOnCpu()) {
            // Get a pointer to the compressed image memory
            const MemoryInfo* memoryInfo = gfxstream::base::find(mMemoryInfo, bufferInfo->memory);
            if (!memoryInfo) {
                GFXSTREAM_WARNING("ASTC CPU decompression: couldn't find mapped memory info");
                return;
            }
            if (!memoryInfo->ptr) {
                GFXSTREAM_WARNING("ASTC CPU decompression: VkBuffer memory isn't host-visible");
                return;
            }
            // memoryOffset and the buffer size are guest-controlled; make sure the buffer's range
            // actually lies within the mapped allocation before the CPU decompressor reads from it.
            if (bufferInfo->memoryOffset > memoryInfo->size ||
                bufferInfo->size > memoryInfo->size - bufferInfo->memoryOffset) {
                GFXSTREAM_WARNING(
                    "ASTC CPU decompression: buffer range [offset %llu, size %llu] out of bounds of "
                    "mapped memory size %llu.",
                    (unsigned long long)bufferInfo->memoryOffset,
                    (unsigned long long)bufferInfo->size, (unsigned long long)memoryInfo->size);
                return;
            }
            uint8_t* astcData = (uint8_t*)(memoryInfo->ptr) + bufferInfo->memoryOffset;
            cmpInfo.decompressOnCpu(commandBuffer, astcData, bufferInfo->size, dstImage,
                                    dstImageLayout, regionCount, pRegions, context);
        }
    }

    void on_vkCmdCopyBufferToImage2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkCommandBuffer> boxed_commandBuffer,
                                    const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo,
                                    const VkDecoderContext& context) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyBufferToImageInfo->dstImage);
        if (!imageInfo) return;
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, pCopyBufferToImageInfo->srcBuffer);
        if (!bufferInfo) {
            return;
        }
        VkDevice device = bufferInfo->device;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            return;
        }
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            return;
        }
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, VK_NULL_HANDLE, nullptr,
                                           pCopyBufferToImageInfo->dstImage, imageInfo,
                                           pCopyBufferToImageInfo->dstImageLayout);
            vk->vkCmdCopyBufferToImage2(commandBuffer, pCopyBufferToImageInfo);
            return;
        }
        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;

        for (uint32_t r = 0; r < pCopyBufferToImageInfo->regionCount; r++) {
            VkCopyBufferToImageInfo2 inf = *pCopyBufferToImageInfo;
            uint32_t mipLevel = pCopyBufferToImageInfo->pRegions[r].imageSubresource.mipLevel;
            inf.dstImage = cmpInfo.compressedMipmap(mipLevel);
            if (inf.dstImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy2 region = cmpInfo.getBufferImageCopy(pCopyBufferToImageInfo->pRegions[r]);
            inf.regionCount = 1;
            inf.pRegions = &region;

            vk->vkCmdCopyBufferToImage2(commandBuffer, &inf);
        }

        if (cmpInfo.canDecompressOnCpu()) {
            // Get a pointer to the compressed image memory
            const MemoryInfo* memoryInfo = gfxstream::base::find(mMemoryInfo, bufferInfo->memory);
            if (!memoryInfo) {
                GFXSTREAM_WARNING("ASTC CPU decompression: couldn't find mapped memory info");
                return;
            }
            if (!memoryInfo->ptr) {
                GFXSTREAM_WARNING("ASTC CPU decompression: VkBuffer memory isn't host-visible");
                return;
            }
            uint8_t* astcData = (uint8_t*)(memoryInfo->ptr) + bufferInfo->memoryOffset;

            cmpInfo.decompressOnCpu(commandBuffer, astcData, bufferInfo->size, pCopyBufferToImageInfo, context);
        }
    }

    void on_vkCmdCopyBufferToImage2KHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                       Boxed<VkCommandBuffer> boxed_commandBuffer,
                                       const VkCopyBufferToImageInfo2KHR* pCopyBufferToImageInfo,
                                       const VkDecoderContext& context) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::lock_guard<std::mutex> lock(mMutex);
        auto* imageInfo = gfxstream::base::find(mImageInfo, pCopyBufferToImageInfo->dstImage);
        if (!imageInfo) return;
        auto* bufferInfo = gfxstream::base::find(mBufferInfo, pCopyBufferToImageInfo->srcBuffer);
        if (!bufferInfo) {
            return;
        }
        VkDevice device = bufferInfo->device;
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) {
            return;
        }
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            return;
        }
        if (!imageInfo->compressInfo) {
            trackShadowImageTransferLocked(commandBuffer, VK_NULL_HANDLE, nullptr,
                                           pCopyBufferToImageInfo->dstImage, imageInfo,
                                           pCopyBufferToImageInfo->dstImageLayout);
            vk->vkCmdCopyBufferToImage2KHR(commandBuffer, pCopyBufferToImageInfo);
            return;
        }

        CompressedImageInfo& cmpInfo = *imageInfo->compressInfo;
        for (uint32_t r = 0; r < pCopyBufferToImageInfo->regionCount; r++) {
            VkCopyBufferToImageInfo2KHR inf = *pCopyBufferToImageInfo;
            uint32_t mipLevel = pCopyBufferToImageInfo->pRegions[r].imageSubresource.mipLevel;
            inf.dstImage = cmpInfo.compressedMipmap(mipLevel);
            if (inf.dstImage == VK_NULL_HANDLE) continue;
            VkBufferImageCopy2KHR region = cmpInfo.getBufferImageCopy(pCopyBufferToImageInfo->pRegions[r]);
            inf.regionCount = 1;
            inf.pRegions = &region;

            vk->vkCmdCopyBufferToImage2KHR(commandBuffer, &inf);
        }

        if (cmpInfo.canDecompressOnCpu()) {
            // Get a pointer to the compressed image memory
            const MemoryInfo* memoryInfo = gfxstream::base::find(mMemoryInfo, bufferInfo->memory);
            if (!memoryInfo) {
                GFXSTREAM_WARNING("ASTC CPU decompression: couldn't find mapped memory info");
                return;
            }
            if (!memoryInfo->ptr) {
                GFXSTREAM_WARNING("ASTC CPU decompression: VkBuffer memory isn't host-visible");
                return;
            }
            uint8_t* astcData = (uint8_t*)(memoryInfo->ptr) + bufferInfo->memoryOffset;

            cmpInfo.decompressOnCpu(commandBuffer, astcData, bufferInfo->size, pCopyBufferToImageInfo, context);
        }
    }

    void ConvertQueueFamilyForeignToExternal(uint32_t* queue_family_index_ptr) {
        if (*queue_family_index_ptr == VK_QUEUE_FAMILY_FOREIGN_EXT) {
            *queue_family_index_ptr = VK_QUEUE_FAMILY_EXTERNAL;
        }
    }

    void ConvertQueueFamilyIgnored(uint32_t* src_queue_family_index_ptr, uint32_t* dst_queue_family_index_ptr) {
        if (*src_queue_family_index_ptr == *dst_queue_family_index_ptr) {
            *src_queue_family_index_ptr = VK_QUEUE_FAMILY_IGNORED;
            *dst_queue_family_index_ptr = VK_QUEUE_FAMILY_IGNORED;
        }
    }

    void convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier(
        VkBufferMemoryBarrier& barrier) {
        ConvertQueueFamilyForeignToExternal(&barrier.srcQueueFamilyIndex);
        ConvertQueueFamilyForeignToExternal(&barrier.dstQueueFamilyIndex);
        ConvertQueueFamilyIgnored(&barrier.srcQueueFamilyIndex, &barrier.dstQueueFamilyIndex);
    }
    void convertQueueFamilyForeignToExternal_VkImageMemoryBarrier(
        VkImageMemoryBarrier& barrier) {
        ConvertQueueFamilyForeignToExternal(&barrier.srcQueueFamilyIndex);
        ConvertQueueFamilyForeignToExternal(&barrier.dstQueueFamilyIndex);
        ConvertQueueFamilyIgnored(&barrier.srcQueueFamilyIndex, &barrier.dstQueueFamilyIndex);
    }
    void convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier2(
        VkBufferMemoryBarrier2& barrier) {
        ConvertQueueFamilyForeignToExternal(&barrier.srcQueueFamilyIndex);
        ConvertQueueFamilyForeignToExternal(&barrier.dstQueueFamilyIndex);
        ConvertQueueFamilyIgnored(&barrier.srcQueueFamilyIndex, &barrier.dstQueueFamilyIndex);
    }
    void convertQueueFamilyForeignToExternal_VkImageMemoryBarrier2(
        VkImageMemoryBarrier2& barrier) {
        ConvertQueueFamilyForeignToExternal(&barrier.srcQueueFamilyIndex);
        ConvertQueueFamilyForeignToExternal(&barrier.dstQueueFamilyIndex);
        ConvertQueueFamilyIgnored(&barrier.srcQueueFamilyIndex, &barrier.dstQueueFamilyIndex);
    }

    inline VkImage getIMBImage(const VkImageMemoryBarrier& imb) { return imb.image; }
    inline VkImage getIMBImage(const VkImageMemoryBarrier2& imb) { return imb.image; }

    inline VkImageLayout getIMBNewLayout(const VkImageMemoryBarrier& imb) { return imb.newLayout; }
    inline VkImageLayout getIMBNewLayout(const VkImageMemoryBarrier2& imb) { return imb.newLayout; }

    inline uint32_t getIMBSrcQueueFamilyIndex(const VkImageMemoryBarrier& imb) {
        return imb.srcQueueFamilyIndex;
    }
    inline uint32_t getIMBSrcQueueFamilyIndex(const VkImageMemoryBarrier2& imb) {
        return imb.srcQueueFamilyIndex;
    }
    inline uint32_t getIMBDstQueueFamilyIndex(const VkImageMemoryBarrier& imb) {
        return imb.dstQueueFamilyIndex;
    }
    inline uint32_t getIMBDstQueueFamilyIndex(const VkImageMemoryBarrier2& imb) {
        return imb.dstQueueFamilyIndex;
    }

    template <typename BarrierType>
    bool needsImageLayoutAdjustment(uint32_t count, const BarrierType* barriers) {
        if (!m_vkEmulation || !m_vkEmulation->needsImageLayoutAdjustment()) {
            return false;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (barriers[i].oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ||
                barriers[i].newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                return true;
            }
        }
        return false;
    }

    template <typename BarrierType>
    void adjustImageLayout(uint32_t count, BarrierType* barriers) {
        for (uint32_t i = 0; i < count; ++i) {
            barriers[i].oldLayout = m_vkEmulation->adjustImageLayout(barriers[i].oldLayout);
            barriers[i].newLayout = m_vkEmulation->adjustImageLayout(barriers[i].newLayout);
        }
    }

    template <typename VkImageMemoryBarrierType>
    void processSingleImageMemoryBarrierLocked(CommandBufferInfo* cmdBufferInfo,
                                               const VkImageMemoryBarrierType& barrier)
        REQUIRES(mMutex) {
        VkImage img = getIMBImage(barrier);
        auto* imageInfo = gfxstream::base::find(mImageInfo, img);
        if (!imageInfo) {
            return;
        }
        const VkImageLayout newLayout = getIMBNewLayout(barrier);
        const bool isLayoutTransition = (barrier.oldLayout != newLayout);
        // Update image layout in CommandBufferInfo (do not overwrite an existing layout on a
        // same-layout barrier such as an in-renderpass subpass self-dependency, which would
        // clobber the renderpass's attachmentFinalLayouts).
        if (isLayoutTransition ||
            (!cmdBufferInfo->inRenderPassContinue &&
             cmdBufferInfo->imageLayouts.find(img) == cmdBufferInfo->imageLayouts.end())) {
            cmdBufferInfo->imageLayouts[img] = newLayout;
            cmdBufferInfo->shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::OptimalLayout(img, newLayout));
        }

        if (!imageInfo->boundColorBuffer.has_value()) {
            return;
        }
        HandleType cb = imageInfo->boundColorBuffer.value();
        if (getIMBSrcQueueFamilyIndex(barrier) == VK_QUEUE_FAMILY_EXTERNAL) {
            cmdBufferInfo->acquiredColorBuffers.insert(cb);
        }
        if (getIMBDstQueueFamilyIndex(barrier) == VK_QUEUE_FAMILY_EXTERNAL) {
            cmdBufferInfo->releasedColorBuffers.insert(cb);
        }
        if (isLayoutTransition ||
            cmdBufferInfo->cbLayouts.find(cb) == cmdBufferInfo->cbLayouts.end()) {
            cmdBufferInfo->cbLayouts[cb] = newLayout;
        }
    }

    template <typename VkImageMemoryBarrierType>
    void processImageMemoryBarrierLocked(VkCommandBuffer commandBuffer,
                                         uint32_t imageMemoryBarrierCount,
                                         const VkImageMemoryBarrierType* pImageMemoryBarriers)
        REQUIRES(mMutex) {
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) return;

        for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
            processSingleImageMemoryBarrierLocked(cmdBufferInfo, pImageMemoryBarriers[i]);
        }
    }

    template <typename VkImageMemoryBarrierType>
    bool isShadowImageReleaseBarrier(const CommandBufferInfo* cmdBufferInfo, VkImage img,
                                     const VkImageMemoryBarrierType& guestBarrier) {
        const VkImageLayout guestOldLayout = guestBarrier.oldLayout;
        const VkImageLayout guestNewLayout = getIMBNewLayout(guestBarrier);
        const bool isLayoutTransition = (guestOldLayout != guestNewLayout);
        const bool isExternalRelease =
            getIMBDstQueueFamilyIndex(guestBarrier) == VK_QUEUE_FAMILY_EXTERNAL;
        const bool isExternalAcquire =
            getIMBSrcQueueFamilyIndex(guestBarrier) == VK_QUEUE_FAMILY_EXTERNAL;
        const bool wasRenderedOrTransferWritten =
            cmdBufferInfo &&
            (cmdBufferInfo->renderedShadowImages.find(img) !=
                 cmdBufferInfo->renderedShadowImages.end() ||
             cmdBufferInfo->writtenShadowImages.find(img) !=
                 cmdBufferInfo->writtenShadowImages.end());
        // Storage images must be in VK_IMAGE_LAYOUT_GENERAL during shader writes; pre-dispatch
        // barriers transitioning *into* GENERAL (e.g. UNDEFINED -> GENERAL or
        // SHADER_READ_ONLY_OPTIMAL -> GENERAL) must never be misclassified as post-write releases.
        const bool wasStorageWriteRelease =
            cmdBufferInfo &&
            cmdBufferInfo->storageBoundShadowImages.find(img) !=
                cmdBufferInfo->storageBoundShadowImages.end() &&
            guestOldLayout == VK_IMAGE_LAYOUT_GENERAL;
        return isExternalRelease ||
               (!isExternalAcquire && isLayoutTransition &&
                (wasRenderedOrTransferWritten || wasStorageWriteRelease ||
                 guestOldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                 guestOldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                 guestNewLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ||
                 guestNewLayout == VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR));
    }

    static VkImageLayout resolveShadowImagePreBarrierHostLayout(
        const CommandBufferInfo* cmdBufferInfo, VkImage img, const ImageInfo& imageInfo) {
        VkImageLayout layout = imageInfo.layout;
        if (cmdBufferInfo) {
            auto layoutIt = cmdBufferInfo->imageLayouts.find(img);
            if (layoutIt != cmdBufferInfo->imageLayouts.end()) {
                layout = layoutIt->second;
            }
        }
        // Only coerce UNDEFINED/PREINITIALIZED to COLOR_ATTACHMENT_OPTIMAL for images actually
        // rendered as color attachments (`renderedShadowImages`), NOT for storage images or
        // transfers (`writtenShadowImages`), so uninitialized storage images are never given an
        // invalid COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL transition.
        if ((layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED) &&
            cmdBufferInfo &&
            cmdBufferInfo->renderedShadowImages.find(img) !=
                cmdBufferInfo->renderedShadowImages.end()) {
            layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        return layout;
    }

    // Updates command-buffer barrier tracking and prepares host barriers for ShadowedImageMemory
    // images:
    // 1. Rewrites `oldLayout == VK_IMAGE_LAYOUT_UNDEFINED` to the pre-barrier host layout on
    //    release barriers so the host barrier does not discard `optimalImage` contents before
    //    `syncShadowImageForImageBarriersLocked` copies `optimalImage -> linearImage`.
    // 2. Strips `VK_QUEUE_FAMILY_EXTERNAL` since `optimalImage` uses host-private device-local
    //    memory.
    template <typename BarrierType>
    void processAndPrepareImageBarriersLocked(CommandBufferInfo* cmdBufferInfo, uint32_t count,
                                              const BarrierType* guestBarriers,
                                              const BarrierType** hostBarriers,
                                              std::vector<BarrierType>* mappedBarriers)
        REQUIRES(mMutex) {
        for (uint32_t i = 0; i < count; ++i) {
            const VkImage img = getIMBImage((*hostBarriers)[i]);
            const auto* imageInfo = gfxstream::base::find(mImageInfo, img);
            const bool isShadowed =
                imageInfo &&
                std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState);

            VkImageLayout preservedOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            bool rewriteOldLayout = false;
            bool stripExternalQueueFamily = false;
            if (isShadowed) {
                if ((*hostBarriers)[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    isShadowImageReleaseBarrier(cmdBufferInfo, img, guestBarriers[i])) {
                    preservedOldLayout =
                        resolveShadowImagePreBarrierHostLayout(cmdBufferInfo, img, *imageInfo);
                    rewriteOldLayout = (preservedOldLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
                                        preservedOldLayout != VK_IMAGE_LAYOUT_PREINITIALIZED);
                }
                stripExternalQueueFamily =
                    ((*hostBarriers)[i].srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL ||
                     (*hostBarriers)[i].dstQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL);
            }

            processSingleImageMemoryBarrierLocked(cmdBufferInfo, (*hostBarriers)[i]);

            if (rewriteOldLayout || stripExternalQueueFamily) {
                if (mappedBarriers->empty()) {
                    mappedBarriers->assign(*hostBarriers, *hostBarriers + count);
                    *hostBarriers = mappedBarriers->data();
                }
                if (rewriteOldLayout) {
                    (*mappedBarriers)[i].oldLayout = preservedOldLayout;
                }
                if (stripExternalQueueFamily) {
                    (*mappedBarriers)[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    (*mappedBarriers)[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                }
            }
        }
    }

    // Records barrier -> vkCmdCopyImage -> barrier between `linearImage` and `optimalImage`
    // without requiring `mMutex`. Safe to call both inline during guest command recording and
    // when recording pre-submit shadow acquire command buffers in `on_vkQueueSubmit()`.
    static void recordShadowImageCopyCommands(VulkanDispatch* vk, VkCommandBuffer commandBuffer,
                                              VkImage linearImage, VkImage optimalImage,
                                              VkImageLayout linearOldLayout,
                                              VkImageLayout currentLayout, VkFormat imageFormat,
                                              VkExtent3D extent, bool isRelease) {
        const VkImageLayout optimalTransferLayout =
            isRelease ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                      : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        const VkImageLayout linearTransferLayout =
            isRelease ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                      : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const VkImageAspectFlags aspectMask = getFormatAspects(imageFormat);
        VkImageMemoryBarrier toTransfer[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask =
                    isRelease ? static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_READ_BIT)
                              : static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_WRITE_BIT),
                .oldLayout = isRelease ? currentLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = optimalTransferLayout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = optimalImage,
                .subresourceRange = {aspectMask, 0, 1, 0, 1},
            },
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT |
                                 (isRelease ? static_cast<VkAccessFlags>(0)
                                            : static_cast<VkAccessFlags>(VK_ACCESS_HOST_WRITE_BIT)),
                .dstAccessMask =
                    isRelease ? static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_WRITE_BIT)
                              : static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_READ_BIT),
                .oldLayout = isRelease ? VK_IMAGE_LAYOUT_UNDEFINED : linearOldLayout,
                .newLayout = linearTransferLayout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = linearImage,
                .subresourceRange = {aspectMask, 0, 1, 0, 1},
            },
        };
        const VkPipelineStageFlags toTransferSrcStage =
            isRelease ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                      : static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT |
                                                          VK_PIPELINE_STAGE_HOST_BIT);
        vk->vkCmdPipelineBarrier(commandBuffer, toTransferSrcStage, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, toTransfer);

        auto blitInfoOpt = getBlitInfo(imageFormat, extent);
        if (!blitInfoOpt || blitInfoOpt->imageCopies.empty()) {
            blitInfoOpt = BlitInfo{
                .imageCopies =
                    {
                        VkImageCopy{
                            .srcSubresource = {aspectMask, 0, 0, 1},
                            .srcOffset = {0, 0, 0},
                            .dstSubresource = {aspectMask, 0, 0, 1},
                            .dstOffset = {0, 0, 0},
                            .extent = extent,
                        },
                    },
            };
        }
        if (isRelease) {
            vk->vkCmdCopyImage(commandBuffer, optimalImage, optimalTransferLayout, linearImage,
                               linearTransferLayout,
                               static_cast<uint32_t>(blitInfoOpt->imageCopies.size()),
                               blitInfoOpt->imageCopies.data());
        } else {
            vk->vkCmdCopyImage(commandBuffer, linearImage, linearTransferLayout, optimalImage,
                               optimalTransferLayout,
                               static_cast<uint32_t>(blitInfoOpt->imageCopies.size()),
                               blitInfoOpt->imageCopies.data());
        }

        VkImageMemoryBarrier fromTransfer[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask =
                    isRelease ? static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_READ_BIT)
                              : static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_WRITE_BIT),
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                .oldLayout = optimalTransferLayout,
                .newLayout = currentLayout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = optimalImage,
                .subresourceRange = {aspectMask, 0, 1, 0, 1},
            },
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask =
                    isRelease ? static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_WRITE_BIT)
                              : static_cast<VkAccessFlags>(VK_ACCESS_TRANSFER_READ_BIT),
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                  VK_ACCESS_HOST_READ_BIT,
                .oldLayout = linearTransferLayout,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = linearImage,
                .subresourceRange = {aspectMask, 0, 1, 0, 1},
            },
        };
        vk->vkCmdPipelineBarrier(
            commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 0,
            nullptr, 2, fromTransfer);
    }

    // See `ImageInfo::ShadowedImageMemory`.
    void recordShadowImageCopyLocked(VulkanDispatch* vk, VkCommandBuffer commandBuffer,
                                     CommandBufferInfo* cmdBufferInfo, VkImage img,
                                     const ImageInfo* imageInfo,
                                     ImageInfo::ShadowedImageMemory* shadowed, bool isRelease,
                                     VkImageLayout currentLayout) REQUIRES(mMutex) {
        VkImageLayout linearOldLayout = shadowed->linearImageLayout;
        if (cmdBufferInfo) {
            auto it = cmdBufferInfo->shadowLinearImageLayouts.find(img);
            if (it != cmdBufferInfo->shadowLinearImageLayouts.end()) {
                linearOldLayout = it->second;
            }
        }
        recordShadowImageCopyCommands(vk, commandBuffer, shadowed->linearImage,
                                      shadowed->optimalImage, linearOldLayout, currentLayout,
                                      imageInfo->imageCreateInfoShallow.format,
                                      imageInfo->imageCreateInfoShallow.extent, isRelease);
        if (cmdBufferInfo) {
            cmdBufferInfo->shadowLinearImageLayouts[img] = VK_IMAGE_LAYOUT_GENERAL;
            cmdBufferInfo->shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::LinearLayout(img, VK_IMAGE_LAYOUT_GENERAL));
        } else {
            shadowed->linearImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }

    // See `ImageInfo::ShadowedImageMemory`.
    template <typename VkImageMemoryBarrierType>
    void syncShadowImageForImageBarriersLocked(
        VulkanDispatch* vk, VkCommandBuffer commandBuffer, uint32_t imageMemoryBarrierCount,
        const VkImageMemoryBarrierType* pGuestImageMemoryBarriers) REQUIRES(mMutex) {
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (cmdBufferInfo && cmdBufferInfo->inRenderPassContinue) {
            // Never record vkCmdCopyImage inside a secondary command buffer executing within an
            // inherited render pass (VUID-vkCmdCopyImage-renderpass).
            return;
        }
        for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
            VkImage img = getIMBImage(pGuestImageMemoryBarriers[i]);
            auto* imageInfo = gfxstream::base::find(mImageInfo, img);
            if (!imageInfo) {
                continue;
            }
            const VkImageLayout guestOldLayout = pGuestImageMemoryBarriers[i].oldLayout;
            const VkImageLayout guestNewLayout = getIMBNewLayout(pGuestImageMemoryBarriers[i]);
            const VkImageLayout adjustedNewLayout =
                m_vkEmulation ? m_vkEmulation->adjustImageLayout(guestNewLayout) : guestNewLayout;
            const bool isLayoutTransition = (guestOldLayout != guestNewLayout);
            auto* shadowed =
                std::get_if<ImageInfo::ShadowedImageMemory>(&imageInfo->memoryState);
            if (!shadowed) {
                continue;
            }
            const bool isExternalAcquire =
                getIMBSrcQueueFamilyIndex(pGuestImageMemoryBarriers[i]) == VK_QUEUE_FAMILY_EXTERNAL;
            const bool isExternalRelease =
                getIMBDstQueueFamilyIndex(pGuestImageMemoryBarriers[i]) == VK_QUEUE_FAMILY_EXTERNAL;
            const bool isRelease =
                isShadowImageReleaseBarrier(cmdBufferInfo, img, pGuestImageMemoryBarriers[i]);
            // Only emit an inline linearImage -> optimalImage acquire copy on explicit external
            // queue-family acquires or transitions out of UNDEFINED/PREINITIALIZED (where
            // pre-submit acquire cannot run). Non-external transitions out of already-initialized
            // layouts (e.g. GENERAL -> SHADER_READ_ONLY_OPTIMAL in a later command buffer after an
            // earlier CB wrote via an UPDATE_AFTER_BIND STORAGE_IMAGE) must not overwrite
            // optimalImage with stale linearImage contents; pre-submit acquire already syncs
            // external updates for initialized images before the submit executes.
            const bool isFromUninitializedLayout =
                guestOldLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
                guestOldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED;
            const bool isAcquire =
                !isRelease &&
                (isExternalAcquire ||
                 (isLayoutTransition && isFromUninitializedLayout &&
                  (guestNewLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                   guestNewLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                   guestNewLayout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL ||
                   guestNewLayout == VK_IMAGE_LAYOUT_GENERAL)));
            if (isRelease || isAcquire) {
                if (isRelease && cmdBufferInfo) {
                    cmdBufferInfo->renderedShadowImages.erase(img);
                    cmdBufferInfo->writtenShadowImages.erase(img);
                    cmdBufferInfo->storageBoundShadowImages.erase(img);
                    cmdBufferInfo->flushedShadowImages.insert(img);
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::ReleaseFlush(img));
                } else if (isAcquire && cmdBufferInfo) {
                    cmdBufferInfo->acquiredShadowImages.insert(img);
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::AcquireBarrier(img));
                }
                VkImageLayout currentLayout = adjustedNewLayout;
                if (currentLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
                    currentLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
                    currentLayout = VK_IMAGE_LAYOUT_GENERAL;
                }
                recordShadowImageCopyLocked(vk, commandBuffer, cmdBufferInfo, img, imageInfo,
                                            shadowed, isRelease, currentLayout);
            }
            // Re-arm storage-image release tracking when a shadowed image transitions into
            // VK_IMAGE_LAYOUT_GENERAL while a STORAGE_IMAGE descriptor set remains bound in this
            // command buffer (Vulkan descriptor bindings persist across pipeline barriers).
            if (cmdBufferInfo && !isExternalRelease && guestNewLayout == VK_IMAGE_LAYOUT_GENERAL) {
                bool hasBoundStorageForImg = false;
                for (VkDescriptorSet ds : cmdBufferInfo->allDescriptorSets) {
                    const auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, ds);
                    if (!dsInfo || dsInfo->shadowedImageWrites.empty()) {
                        continue;
                    }
                    for (const auto& [slotKey, binding] : dsInfo->shadowedImageWrites) {
                        if (binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                            !binding.imageViewAlive.expired() && binding.image == img) {
                            hasBoundStorageForImg = true;
                            break;
                        }
                    }
                    if (hasBoundStorageForImg) {
                        break;
                    }
                }
                if (hasBoundStorageForImg) {
                    cmdBufferInfo->storageBoundShadowImages.insert(img);
                    cmdBufferInfo->flushedShadowImages.erase(img);
                } else if (cmdBufferInfo->hasBoundUpdateAfterBindStorageImage) {
                    cmdBufferInfo->flushedShadowImages.erase(img);
                }
                if (hasBoundStorageForImg || cmdBufferInfo->hasBoundUpdateAfterBindStorageImage) {
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::RearmStorageImage(img));
                }
            }
        }
    }

    // See `ImageInfo::ShadowedImageMemory`.
    void syncShadowImageForCommandBufferLocked(VulkanDispatch* vk, VkCommandBuffer commandBuffer,
                                               CommandBufferInfo* commandBufferInfo)
        REQUIRES(mMutex) {
        if (commandBufferInfo->inRenderPassContinue) {
            // Defer flushing to the executing primary command buffer (outside the render pass)
            // so we never record vkCmdCopyImage inside a RENDER_PASS_CONTINUE secondary CB.
            return;
        }
        // Also capture any STORAGE_IMAGE shadowed bindings updated between vkCmdBindDescriptorSets
        // and vkEndCommandBuffer that were not already flushed by an explicit release barrier.
        if (mShadowedImageCount.load(std::memory_order_acquire) > 0) {
            for (VkDescriptorSet ds : commandBufferInfo->allDescriptorSets) {
                const auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, ds);
                if (!dsInfo || dsInfo->shadowedImageWrites.empty()) {
                    continue;
                }
                for (const auto& [slotKey, binding] : dsInfo->shadowedImageWrites) {
                    if (binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                        !binding.imageViewAlive.expired() &&
                        commandBufferInfo->flushedShadowImages.find(binding.image) ==
                            commandBufferInfo->flushedShadowImages.end()) {
                        commandBufferInfo->storageBoundShadowImages.insert(binding.image);
                    }
                }
            }
        }

        std::unordered_set<VkImage> toFlush;
        toFlush.insert(commandBufferInfo->renderedShadowImages.begin(),
                       commandBufferInfo->renderedShadowImages.end());
        toFlush.insert(commandBufferInfo->writtenShadowImages.begin(),
                       commandBufferInfo->writtenShadowImages.end());
        toFlush.insert(commandBufferInfo->storageBoundShadowImages.begin(),
                       commandBufferInfo->storageBoundShadowImages.end());
        for (VkImage img : toFlush) {
            auto* imageInfo = gfxstream::base::find(mImageInfo, img);
            auto* shadowed =
                imageInfo ? std::get_if<ImageInfo::ShadowedImageMemory>(&imageInfo->memoryState)
                          : nullptr;
            if (!shadowed) {
                commandBufferInfo->renderedShadowImages.erase(img);
                commandBufferInfo->writtenShadowImages.erase(img);
                commandBufferInfo->storageBoundShadowImages.erase(img);
                continue;
            }
            const VkImageLayout currentLayout =
                resolveShadowImagePreBarrierHostLayout(commandBufferInfo, img, *imageInfo);
            if (currentLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
                currentLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
                // Keep `img` tracked so if this is a secondary CB whose parent primary CB
                // transitions `img` before vkCmdExecuteCommands, on_vkCmdExecuteCommands
                // propagates the pending write to the primary CB.
                continue;
            }
            recordShadowImageCopyLocked(vk, commandBuffer, commandBufferInfo, img, imageInfo,
                                        shadowed, /*isRelease=*/true, currentLayout);
            commandBufferInfo->flushedShadowImages.insert(img);
            commandBufferInfo->shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::ReleaseFlush(img));
            commandBufferInfo->renderedShadowImages.erase(img);
            commandBufferInfo->writtenShadowImages.erase(img);
            commandBufferInfo->storageBoundShadowImages.erase(img);
        }
    }

    void on_vkCmdPipelineBarrier(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkCommandBuffer> boxed_commandBuffer,
        VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
        VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
        const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
        const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
        const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        for (uint32_t i = 0; i < bufferMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier(const_cast<VkBufferMemoryBarrier&>(pBufferMemoryBarriers[i]));
        }

        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkImageMemoryBarrier(const_cast<VkImageMemoryBarrier&>(pImageMemoryBarriers[i]));
        }

        const VkImageMemoryBarrier* guestImageMemoryBarriers = pImageMemoryBarriers;
        const VkImageMemoryBarrier* hostImageMemoryBarriers = pImageMemoryBarriers;
        std::vector<VkImageMemoryBarrier> mappedImageMemoryBarriers;
        if (needsImageLayoutAdjustment(imageMemoryBarrierCount, pImageMemoryBarriers)) {
            mappedImageMemoryBarriers.assign(pImageMemoryBarriers,
                                             pImageMemoryBarriers + imageMemoryBarrierCount);
            adjustImageLayout(imageMemoryBarrierCount, mappedImageMemoryBarriers.data());
            hostImageMemoryBarriers = mappedImageMemoryBarriers.data();
        }

        if (imageMemoryBarrierCount == 0) {
            vk->vkCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                                     memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                                     pBufferMemoryBarriers, imageMemoryBarrierCount,
                                     hostImageMemoryBarriers);
            return;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) return;

        DeviceInfo* deviceInfo = gfxstream::base::find(mDeviceInfo, cmdBufferInfo->device);
        if (!deviceInfo) return;

        processAndPrepareImageBarriersLocked(cmdBufferInfo, imageMemoryBarrierCount,
                                             guestImageMemoryBarriers, &hostImageMemoryBarriers,
                                             &mappedImageMemoryBarriers);

        if (!deviceInfo->emulateTextureEtc2 && !deviceInfo->emulateTextureAstc) {
            vk->vkCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                                     memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                                     pBufferMemoryBarriers, imageMemoryBarrierCount,
                                     hostImageMemoryBarriers);
            syncShadowImageForImageBarriersLocked(vk, commandBuffer, imageMemoryBarrierCount,
                                                  guestImageMemoryBarriers);
            return;
        }

        // This is a compressed image. Handle decompression before calling vkCmdPipelineBarrier

        std::vector<VkImageMemoryBarrier> imageBarriers;
        bool needRebind = false;

        for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
            const VkImageMemoryBarrier& srcBarrier = hostImageMemoryBarriers[i];
            auto* imageInfo = gfxstream::base::find(mImageInfo, srcBarrier.image);

            // If the image doesn't need GPU decompression, nothing to do.
            bool needGpuDecompression = false;
            if (imageInfo && imageInfo->compressInfo) {
                needGpuDecompression =
                    !imageInfo->compressInfo->isAstc() || !deviceInfo->useAstcCpuDecompression;
            }
            // If the image doesn't need GPU decompression, nothing to do.
            if (!needGpuDecompression) {
                imageBarriers.push_back(srcBarrier);
                continue;
            }

            // Otherwise, decompress the image, if we're going to read from it.
            needRebind |= imageInfo->compressInfo->decompressIfNeeded(
                vk, commandBuffer, srcStageMask, dstStageMask, srcBarrier, imageBarriers);
        }

        if (needRebind && cmdBufferInfo->computePipeline) {
            // Recover pipeline bindings
            // TODO(gregschlom): instead of doing this here again and again after each image we
            // decompress, could we do it once before calling vkCmdDispatch?
            vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  cmdBufferInfo->computePipeline);
            if (!cmdBufferInfo->currentDescriptorSets.empty()) {
                vk->vkCmdBindDescriptorSets(
                    commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cmdBufferInfo->descriptorLayout,
                    cmdBufferInfo->firstSet, cmdBufferInfo->currentDescriptorSets.size(),
                    cmdBufferInfo->currentDescriptorSets.data(),
                    cmdBufferInfo->dynamicOffsets.size(), cmdBufferInfo->dynamicOffsets.data());
            }
        }

        // Apply the remaining barriers
        if (memoryBarrierCount || bufferMemoryBarrierCount || !imageBarriers.empty()) {
            vk->vkCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                                     memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                                     pBufferMemoryBarriers, imageBarriers.size(),
                                     imageBarriers.data());
        }
        syncShadowImageForImageBarriersLocked(vk, commandBuffer, imageMemoryBarrierCount,
                                              guestImageMemoryBarriers);
    }

    // Conservatively converts synchronization2 stage masks for the legacy decompression path.
    static VkPipelineStageFlags toLegacyPipelineStageFlags(VkPipelineStageFlags2 flags) {
        const uint64_t upperBits = static_cast<uint64_t>(flags) & ~uint64_t{UINT32_MAX};
        VkPipelineStageFlags result = static_cast<VkPipelineStageFlags>(flags);
        if (upperBits != 0 || result == 0) {
            result |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        return result;
    }

    // Conservatively converts synchronization2 access masks for legacy image barriers.
    static VkAccessFlags toLegacyAccessFlags(VkAccessFlags2 flags) {
        const uint64_t upperBits = static_cast<uint64_t>(flags) & ~uint64_t{UINT32_MAX};
        VkAccessFlags result = static_cast<VkAccessFlags>(flags);
        if (upperBits != 0) {
            result |= VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
        return result;
    }

    // Converts a synchronization2 image barrier for the existing decompression implementation.
    static VkImageMemoryBarrier toLegacyImageMemoryBarrier(const VkImageMemoryBarrier2& barrier) {
        return {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = toLegacyAccessFlags(barrier.srcAccessMask),
            .dstAccessMask = toLegacyAccessFlags(barrier.dstAccessMask),
            .oldLayout = barrier.oldLayout,
            .newLayout = barrier.newLayout,
            .srcQueueFamilyIndex = barrier.srcQueueFamilyIndex,
            .dstQueueFamilyIndex = barrier.dstQueueFamilyIndex,
            .image = barrier.image,
            .subresourceRange = barrier.subresourceRange,
        };
    }

    // Converts an expanded legacy image barrier back to synchronization2.
    static VkImageMemoryBarrier2 toImageMemoryBarrier2(const VkImageMemoryBarrier& barrier,
                                                       VkPipelineStageFlags2 srcStageMask,
                                                       VkPipelineStageFlags2 dstStageMask) {
        return {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .pNext = nullptr,
            .srcStageMask = srcStageMask,
            .srcAccessMask = barrier.srcAccessMask,
            .dstStageMask = dstStageMask,
            .dstAccessMask = barrier.dstAccessMask,
            .oldLayout = barrier.oldLayout,
            .newLayout = barrier.newLayout,
            .srcQueueFamilyIndex = barrier.srcQueueFamilyIndex,
            .dstQueueFamilyIndex = barrier.dstQueueFamilyIndex,
            .image = barrier.image,
            .subresourceRange = barrier.subresourceRange,
        };
    }

    void on_vkCmdPipelineBarrier2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkCommandBuffer> boxed_commandBuffer,
                                  const VkDependencyInfo* pDependencyInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        auto dispatchCmdPipelineBarrier2 = [&](const VkDependencyInfo* info) {
            if (vk->vkCmdPipelineBarrier2) {
                vk->vkCmdPipelineBarrier2(commandBuffer, info);
            } else if (vk->vkCmdPipelineBarrier2KHR) {
                vk->vkCmdPipelineBarrier2KHR(commandBuffer, info);
            } else {
                GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
            }
        };

        for (uint32_t i = 0; i < pDependencyInfo->bufferMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier2(
                const_cast<VkBufferMemoryBarrier2&>(pDependencyInfo->pBufferMemoryBarriers[i]));
        }

        for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkImageMemoryBarrier2(
                const_cast<VkImageMemoryBarrier2&>(pDependencyInfo->pImageMemoryBarriers[i]));
        }

        const VkImageMemoryBarrier2* guestImageMemoryBarriers =
            pDependencyInfo->pImageMemoryBarriers;
        VkDependencyInfo mappedDependencyInfo = *pDependencyInfo;
        std::vector<VkImageMemoryBarrier2> mappedImageMemoryBarriers;
        if (needsImageLayoutAdjustment(pDependencyInfo->imageMemoryBarrierCount,
                                       pDependencyInfo->pImageMemoryBarriers)) {
            mappedImageMemoryBarriers.assign(
                pDependencyInfo->pImageMemoryBarriers,
                pDependencyInfo->pImageMemoryBarriers + pDependencyInfo->imageMemoryBarrierCount);
            adjustImageLayout(pDependencyInfo->imageMemoryBarrierCount,
                              mappedImageMemoryBarriers.data());
            mappedDependencyInfo.pImageMemoryBarriers = mappedImageMemoryBarriers.data();
            pDependencyInfo = &mappedDependencyInfo;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) return;

        DeviceInfo* deviceInfo = gfxstream::base::find(mDeviceInfo, cmdBufferInfo->device);
        if (!deviceInfo) return;

        const VkImageMemoryBarrier2* hostImageMemoryBarriers =
            pDependencyInfo->pImageMemoryBarriers;
        processAndPrepareImageBarriersLocked(
            cmdBufferInfo, pDependencyInfo->imageMemoryBarrierCount, guestImageMemoryBarriers,
            &hostImageMemoryBarriers, &mappedImageMemoryBarriers);
        if (hostImageMemoryBarriers != pDependencyInfo->pImageMemoryBarriers) {
            mappedDependencyInfo.pImageMemoryBarriers = hostImageMemoryBarriers;
            pDependencyInfo = &mappedDependencyInfo;
        }

        if (!deviceInfo->emulateTextureEtc2 && !deviceInfo->emulateTextureAstc) {
            dispatchCmdPipelineBarrier2(pDependencyInfo);
            syncShadowImageForImageBarriersLocked(vk, commandBuffer,
                                                  pDependencyInfo->imageMemoryBarrierCount,
                                                  guestImageMemoryBarriers);
            return;
        }

        std::vector<VkImageMemoryBarrier2> imageBarriers;
        bool needRebind = false;
        for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
            const VkImageMemoryBarrier2& srcBarrier = pDependencyInfo->pImageMemoryBarriers[i];
            auto* imageInfo = gfxstream::base::find(mImageInfo, srcBarrier.image);
            bool needGpuDecompression = false;
            if (imageInfo && imageInfo->compressInfo) {
                needGpuDecompression =
                    !imageInfo->compressInfo->isAstc() || !deviceInfo->useAstcCpuDecompression;
            }
            if (!needGpuDecompression) {
                imageBarriers.push_back(srcBarrier);
                continue;
            }

            const VkImageMemoryBarrier legacyBarrier = toLegacyImageMemoryBarrier(srcBarrier);
            std::vector<VkImageMemoryBarrier> legacyOutputBarriers;
            needRebind |= imageInfo->compressInfo->decompressIfNeeded(
                vk, commandBuffer, toLegacyPipelineStageFlags(srcBarrier.srcStageMask),
                toLegacyPipelineStageFlags(srcBarrier.dstStageMask), legacyBarrier,
                legacyOutputBarriers);
            for (const auto& barrier : legacyOutputBarriers) {
                imageBarriers.push_back(toImageMemoryBarrier2(barrier, srcBarrier.srcStageMask,
                                                              srcBarrier.dstStageMask));
            }
        }

        if (needRebind && cmdBufferInfo->computePipeline) {
            vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  cmdBufferInfo->computePipeline);
            if (!cmdBufferInfo->currentDescriptorSets.empty()) {
                vk->vkCmdBindDescriptorSets(
                    commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cmdBufferInfo->descriptorLayout,
                    cmdBufferInfo->firstSet, cmdBufferInfo->currentDescriptorSets.size(),
                    cmdBufferInfo->currentDescriptorSets.data(),
                    cmdBufferInfo->dynamicOffsets.size(), cmdBufferInfo->dynamicOffsets.data());
            }
        }

        VkDependencyInfo dependencyInfo = *pDependencyInfo;
        dependencyInfo.imageMemoryBarrierCount = static_cast<uint32_t>(imageBarriers.size());
        dependencyInfo.pImageMemoryBarriers = imageBarriers.data();
        dispatchCmdPipelineBarrier2(&dependencyInfo);
        syncShadowImageForImageBarriersLocked(vk, commandBuffer,
                                              pDependencyInfo->imageMemoryBarrierCount,
                                              guestImageMemoryBarriers);
    }

    void on_vkCmdPipelineBarrier2KHR(gfxstream::base::BumpPool* pool,
                                     VkSnapshotApiCallHandle apiCallHandle,
                                     Boxed<VkCommandBuffer> boxed_commandBuffer,
                                     const VkDependencyInfo* pDependencyInfo) {
        on_vkCmdPipelineBarrier2(pool, apiCallHandle, boxed_commandBuffer, pDependencyInfo);
    }

    void on_vkCmdWaitEvents(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                            Boxed<VkCommandBuffer> boxed_commandBuffer, uint32_t eventCount,
                            const VkEvent* pEvents, VkPipelineStageFlags srcStageMask,
                            VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount,
                            const VkMemoryBarrier* pMemoryBarriers,
                            uint32_t bufferMemoryBarrierCount,
                            const VkBufferMemoryBarrier* pBufferMemoryBarriers,
                            uint32_t imageMemoryBarrierCount,
                            const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        for (uint32_t i = 0; i < bufferMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier(
                const_cast<VkBufferMemoryBarrier&>(pBufferMemoryBarriers[i]));
        }

        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            convertQueueFamilyForeignToExternal_VkImageMemoryBarrier(
                const_cast<VkImageMemoryBarrier&>(pImageMemoryBarriers[i]));
        }

        std::vector<VkImageMemoryBarrier> mappedImageMemoryBarriers;
        if (needsImageLayoutAdjustment(imageMemoryBarrierCount, pImageMemoryBarriers)) {
            mappedImageMemoryBarriers.assign(pImageMemoryBarriers,
                                             pImageMemoryBarriers + imageMemoryBarrierCount);
            adjustImageLayout(imageMemoryBarrierCount, mappedImageMemoryBarriers.data());
            pImageMemoryBarriers = mappedImageMemoryBarriers.data();
        }

        std::lock_guard<std::mutex> lock(mMutex);
        processImageMemoryBarrierLocked(commandBuffer, imageMemoryBarrierCount,
                                        pImageMemoryBarriers);

        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        DeviceInfo* deviceInfo =
            cmdBufferInfo ? gfxstream::base::find(mDeviceInfo, cmdBufferInfo->device) : nullptr;
        if (!deviceInfo || (!deviceInfo->emulateTextureEtc2 && !deviceInfo->emulateTextureAstc)) {
            vk->vkCmdWaitEvents(commandBuffer, eventCount, pEvents, srcStageMask, dstStageMask,
                                memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                                pBufferMemoryBarriers, imageMemoryBarrierCount,
                                pImageMemoryBarriers);
            return;
        }

        std::vector<VkImageMemoryBarrier> waitImageBarriers;
        std::vector<std::pair<CompressedImageInfo*, VkImageMemoryBarrier>> barriersToDecompress;

        for (uint32_t i = 0; i < imageMemoryBarrierCount; i++) {
            const VkImageMemoryBarrier& srcBarrier = pImageMemoryBarriers[i];
            auto* imageInfo = gfxstream::base::find(mImageInfo, srcBarrier.image);
            bool needGpuDecompression = false;
            if (imageInfo && imageInfo->compressInfo) {
                needGpuDecompression =
                    !imageInfo->compressInfo->isAstc() || !deviceInfo->useAstcCpuDecompression;
            }
            if (!needGpuDecompression) {
                waitImageBarriers.push_back(srcBarrier);
                continue;
            }

            if (imageInfo->compressInfo->willDecompress(srcBarrier)) {
                barriersToDecompress.emplace_back(imageInfo->compressInfo.get(), srcBarrier);
            } else {
                imageInfo->compressInfo->decompressIfNeeded(
                    vk, commandBuffer, srcStageMask, dstStageMask, srcBarrier, waitImageBarriers);
            }
        }

        VkPipelineStageFlags waitDstStageMask =
            barriersToDecompress.empty() ? dstStageMask
                                         : (dstStageMask | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vk->vkCmdWaitEvents(commandBuffer, eventCount, pEvents, srcStageMask, waitDstStageMask,
                            memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                            pBufferMemoryBarriers, waitImageBarriers.size(),
                            waitImageBarriers.data());

        bool needRebind = false;
        std::vector<VkImageMemoryBarrier> unusedBarriers;
        for (const auto& [compressInfo, srcBarrier] : barriersToDecompress) {
            needRebind |= compressInfo->decompressIfNeeded(
                vk, commandBuffer, srcStageMask, dstStageMask, srcBarrier, unusedBarriers);
        }

        if (needRebind && cmdBufferInfo->computePipeline) {
            vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  cmdBufferInfo->computePipeline);
            if (!cmdBufferInfo->currentDescriptorSets.empty()) {
                vk->vkCmdBindDescriptorSets(
                    commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cmdBufferInfo->descriptorLayout,
                    cmdBufferInfo->firstSet, cmdBufferInfo->currentDescriptorSets.size(),
                    cmdBufferInfo->currentDescriptorSets.data(),
                    cmdBufferInfo->dynamicOffsets.size(), cmdBufferInfo->dynamicOffsets.data());
            }
        }
    }

    void on_vkCmdWaitEvents2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                             Boxed<VkCommandBuffer> boxed_commandBuffer, uint32_t eventCount,
                             const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        std::vector<VkDependencyInfo> mappedDependencyInfos;
        std::vector<std::vector<VkImageMemoryBarrier2>> mappedImageMemoryBarriers;

        bool needFiltering = false;
        for (uint32_t i = 0; i < eventCount; ++i) {
            for (uint32_t j = 0; j < pDependencyInfos[i].bufferMemoryBarrierCount; ++j) {
                convertQueueFamilyForeignToExternal_VkBufferMemoryBarrier2(
                    const_cast<VkBufferMemoryBarrier2&>(
                        pDependencyInfos[i].pBufferMemoryBarriers[j]));
            }
            for (uint32_t j = 0; j < pDependencyInfos[i].imageMemoryBarrierCount; ++j) {
                convertQueueFamilyForeignToExternal_VkImageMemoryBarrier2(
                    const_cast<VkImageMemoryBarrier2&>(
                        pDependencyInfos[i].pImageMemoryBarriers[j]));
            }
            if (needsImageLayoutAdjustment(pDependencyInfos[i].imageMemoryBarrierCount,
                                           pDependencyInfos[i].pImageMemoryBarriers)) {
                needFiltering = true;
            }
        }

        if (needFiltering) {
            mappedDependencyInfos.assign(pDependencyInfos, pDependencyInfos + eventCount);
            mappedImageMemoryBarriers.resize(eventCount);
            for (uint32_t i = 0; i < eventCount; ++i) {
                if (needsImageLayoutAdjustment(mappedDependencyInfos[i].imageMemoryBarrierCount,
                                               mappedDependencyInfos[i].pImageMemoryBarriers)) {
                    mappedImageMemoryBarriers[i].assign(
                        mappedDependencyInfos[i].pImageMemoryBarriers,
                        mappedDependencyInfos[i].pImageMemoryBarriers +
                            mappedDependencyInfos[i].imageMemoryBarrierCount);
                    adjustImageLayout(mappedDependencyInfos[i].imageMemoryBarrierCount,
                                      mappedImageMemoryBarriers[i].data());
                    mappedDependencyInfos[i].pImageMemoryBarriers =
                        mappedImageMemoryBarriers[i].data();
                }
            }
            pDependencyInfos = mappedDependencyInfos.data();
        }

        std::lock_guard<std::mutex> lock(mMutex);
        for (uint32_t i = 0; i < eventCount; ++i) {
            processImageMemoryBarrierLocked(commandBuffer,
                                            pDependencyInfos[i].imageMemoryBarrierCount,
                                            pDependencyInfos[i].pImageMemoryBarriers);
        }

        if (vk->vkCmdWaitEvents2) {
            vk->vkCmdWaitEvents2(commandBuffer, eventCount, pEvents, pDependencyInfos);
        } else if (vk->vkCmdWaitEvents2KHR) {
            vk->vkCmdWaitEvents2KHR(commandBuffer, eventCount, pEvents, pDependencyInfos);
        } else {
            GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
        }
    }

    void on_vkCmdWaitEvents2KHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkCommandBuffer> boxed_commandBuffer, uint32_t eventCount,
                                const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos) {
        on_vkCmdWaitEvents2(pool, {}, boxed_commandBuffer, eventCount, pEvents, pDependencyInfos);
    }

    bool isDirectMapStateRetiredLocked(const DirectMapState& state) const
        REQUIRES(mDirectMappedGpasMutex) {
        return !state.cleanupInProgress &&
               state.unmapState.load(std::memory_order_acquire) == DirectMapState::kUnmapped &&
               (!state.hasDeallocationCallback ||
                state.callbackFinished.load(std::memory_order_acquire));
    }

    struct PendingDirectMap {
        std::shared_ptr<DirectMapState> state;
        Boxed<VkDeviceMemory> expectedBoxed;
        void* pageAlignedHva = nullptr;
        void* rawPtr = nullptr;
        uint64_t subPageOffset = 0;
        uint64_t newLast = 0;
    };

    static void unmapDirectMapState(DirectMapState& state, bool waitForCompletion) {
        uint8_t cur = state.unmapState.load(std::memory_order_acquire);
        while (true) {
            if (cur == DirectMapState::kUnmapped) {
                return;
            }
            if (cur == DirectMapState::kMapping) {
                if (state.unmapState.compare_exchange_weak(
                        cur, DirectMapState::kCancelPending, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    // The mapping thread owns completing cancellation (skipping or undoing
                    // map_user_memory) and transitioning to kUnmapped.
                    cur = DirectMapState::kCancelPending;
                    break;
                }
                continue;
            }
            if (cur == DirectMapState::kMapped) {
                if (state.unmapState.compare_exchange_weak(
                        cur, DirectMapState::kUnmapping, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    if (auto unmapUserMemory = get_gfxstream_vm_operations().unmap_user_memory) {
                        unmapUserMemory(state.gpa, state.sizeToPage);
                    }
                    {
                        std::lock_guard<std::mutex> lock(state.doneMutex);
                        state.unmapState.store(DirectMapState::kUnmapped,
                                               std::memory_order_release);
                    }
                    state.doneCv.notify_all();
                    return;
                }
                continue;
            }
            // cur is kCancelPending or kUnmapping.
            break;
        }
        // Only the destroy/teardown path may wait here. The address-space deallocation
        // callback may run with QEMU's VmLock (BQL) already held during guest MMIO, so
        // waiting on a thread trying to take VmLock inside map_user_memory()/unmap_user_memory()
        // would deadlock.
        if (waitForCompletion &&
            (cur == DirectMapState::kUnmapping || cur == DirectMapState::kCancelPending)) {
            std::unique_lock<std::mutex> lock(state.doneMutex);
            state.doneCv.wait(lock, [&state] {
                return state.unmapState.load(std::memory_order_acquire) ==
                       DirectMapState::kUnmapped;
            });
        }
    }

    // Validates and reserves a direct mapping under mMutex (in kMapping state) without invoking
    // VM or address-space ops while mMutex is held. Snapshot replay records
    // vkMapMemoryIntoAddressSpaceGOOGLE() keyed only by memory and never observes the guest's
    // DEALLOCATE_BLOCK, so a guest that deallocated a block and reused (part of) its GPA range
    // for another memory replays as overlapping maps. While loading, if the map is blocked only
    // by such stale replayed mappings and `outStaleStates` is non-null, this returns false without
    // changing any state and fills `*outStaleStates`; the caller must tear them down with
    // teardownDirectMapState() outside mMutex (replaying the missing DEALLOCATE_BLOCK) and retry.
    bool reserveDirectMappingLocked(
        VkDevice device, VkDeviceMemory memory, uint64_t physAddr,
        std::vector<std::shared_ptr<DirectMapState>>* outStaleStates,
        PendingDirectMap* outPending) REQUIRES(mMutex) {
        auto* info = gfxstream::base::find(mMemoryInfo, memory);
        if (!info) return false;

        if (info->device != device) {
            GFXSTREAM_ERROR("%s: refusing direct mapping for VkDeviceMemory:%p owned by "
                            "VkDevice:%p through mismatched VkDevice:%p",
                            __func__, memory, info->device, device);
            return false;
        }

        if (!info->ptr) {
            GFXSTREAM_ERROR("%s: refusing direct mapping for unmapped/non-host-visible memory %p",
                            __func__, memory);
            return false;
        }

        if (info->freeing) {
            GFXSTREAM_ERROR("%s: refusing direct mapping for freeing memory %p", __func__, memory);
            return false;
        }

        if (info->directMapped) {
            GFXSTREAM_ERROR("%s: memory %p is already direct mapped at gpa 0x%llx", __func__,
                            memory, (unsigned long long)info->guestPhysAddr);
            return false;
        }

        if (physAddr == 0 || info->size == 0) {
            GFXSTREAM_ERROR("%s: invalid direct map parameters (gpa=0x%llx size=0x%llx)",
                            __func__, (unsigned long long)physAddr, (unsigned long long)info->size);
            return false;
        }

        const size_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
        if (pageSize == 0 || (pageSize & (pageSize - 1)) != 0) {
            GFXSTREAM_ERROR("%s: invalid guest page size %zu", __func__, pageSize);
            return false;
        }
        const uint64_t pageOffsetMask = static_cast<uint64_t>(pageSize) - 1;
        if ((physAddr & pageOffsetMask) != 0) {
            GFXSTREAM_ERROR("%s: refusing unaligned direct map gpa 0x%llx (pageSize=%zu)",
                            __func__, (unsigned long long)physAddr, pageSize);
            return false;
        }

        const uintptr_t addr = reinterpret_cast<uintptr_t>(info->ptr);
        const uintptr_t pageOffset = addr & static_cast<uintptr_t>(pageOffsetMask);
        void* const pageAlignedHva = reinterpret_cast<void*>(addr - pageOffset);
        if (!pageAlignedHva) {
            GFXSTREAM_ERROR("%s: refusing direct mapping with null page-aligned host VA (ptr=%p)",
                            __func__, info->ptr);
            return false;
        }

        const uint64_t pageOffsetU64 = static_cast<uint64_t>(pageOffset);
        if (info->size > std::numeric_limits<uint64_t>::max() - pageOffsetU64 ||
            info->size + pageOffsetU64 > std::numeric_limits<uint64_t>::max() - pageOffsetMask) {
            GFXSTREAM_ERROR("%s: size overflow aligning direct map size 0x%llx (pageOffset=0x%llx)",
                            __func__, (unsigned long long)info->size,
                            (unsigned long long)pageOffsetU64);
            return false;
        }
        const uint64_t sizeToPage = (info->size + pageOffsetU64 + pageOffsetMask) & ~pageOffsetMask;
        if (sizeToPage == 0 ||
            (sizeToPage - 1) > std::numeric_limits<uint64_t>::max() - physAddr) {
            GFXSTREAM_ERROR("%s: gpa range overflow [0x%llx, +0x%llx)", __func__,
                            (unsigned long long)physAddr, (unsigned long long)sizeToPage);
            return false;
        }
        const uint64_t newLast = physAddr + (sizeToPage - 1);

        const auto& asOps = get_gfxstream_address_space_ops();
        const bool registerCallback =
            !mUseOldMemoryCleanupPath && asOps.register_deallocation_callback != nullptr;
        auto directMapState =
            std::make_shared<DirectMapState>(physAddr, sizeToPage, registerCallback);

        {
            std::lock_guard<std::mutex> gpaLock(mDirectMappedGpasMutex);
            std::vector<decltype(mDirectMappedGpas)::iterator> overlapping;
            auto it = mDirectMappedGpas.lower_bound(physAddr);
            if (it != mDirectMappedGpas.begin()) {
                auto prev = std::prev(it);
                if (prev->first + (prev->second->sizeToPage - 1) >= physAddr) {
                    overlapping.push_back(prev);
                }
            }
            for (; it != mDirectMappedGpas.end() && it->first <= newLast; ++it) {
                overlapping.push_back(it);
            }

            // Validate every overlapping entry before changing anything, so a rejected map
            // leaves all existing mappings untouched.
            const bool canTearDownStale =
                outStaleStates != nullptr && mSnapshotState == SnapshotState::Loading;
            std::vector<std::shared_ptr<DirectMapState>> staleStates;
            for (const auto& entry : overlapping) {
                const std::shared_ptr<DirectMapState>& state = entry->second;
                if (isDirectMapStateRetiredLocked(*state)) {
                    continue;
                }
                const uint64_t last = entry->first + (state->sizeToPage - 1);
                if (canTearDownStale && !state->cleanupInProgress &&
                    state->unmapState.load(std::memory_order_acquire) == DirectMapState::kMapped) {
                    GFXSTREAM_WARNING(
                        "%s: snapshot load: tearing down stale replayed mapping [0x%llx, 0x%llx] "
                        "overlapping [0x%llx, 0x%llx]",
                        __func__, (unsigned long long)entry->first, (unsigned long long)last,
                        (unsigned long long)physAddr, (unsigned long long)newLast);
                    staleStates.push_back(state);
                    continue;
                }
                GFXSTREAM_ERROR(
                    "%s: gpa range [0x%llx, 0x%llx] overlaps active mapping [0x%llx, 0x%llx]",
                    __func__, (unsigned long long)physAddr, (unsigned long long)newLast,
                    (unsigned long long)entry->first, (unsigned long long)last);
                return false;
            }
            if (!staleStates.empty()) {
                *outStaleStates = std::move(staleStates);
                return false;
            }

            // Only retired entries overlap at this point.
            for (const auto& entry : overlapping) {
                mDirectMappedGpas.erase(entry);
            }
            mDirectMappedGpas.emplace(physAddr, directMapState);
        }

        info->guestPhysAddr = physAddr;
        info->pageAlignedHva = pageAlignedHva;
        info->sizeToPage = sizeToPage;
        info->directMapped = true;
        info->directMapState = directMapState;

        outPending->state = std::move(directMapState);
        outPending->expectedBoxed = info->boxed;
        outPending->pageAlignedHva = pageAlignedHva;
        outPending->rawPtr = info->ptr;
        // Only the sub-page offset relative to `pageAlignedHva` is used by the guest
        // (`GoldfishAddressSpaceBlock::guestPtr()` adds `host_addr & (kPageSize - 1)`).
        // Return just that offset so upper host virtual address bits are never leaked.
        outPending->subPageOffset =
            static_cast<uint64_t>(addr - reinterpret_cast<uintptr_t>(pageAlignedHva));
        outPending->newLast = newLast;
        return true;
    }

    void unmapDirectMappedMemory(MemoryInfo& memoryInfo) {
        if (!memoryInfo.directMapped) {
            return;
        }

        std::shared_ptr<DirectMapState> state = std::move(memoryInfo.directMapState);
        if (!state) {
            // Fallback for synthetic MemoryInfo entries (e.g. unit tests) that mark
            // directMapped without going through reserveDirectMappingLocked.
            if (memoryInfo.guestPhysAddr != 0 && memoryInfo.sizeToPage != 0) {
                unmapMemoryAtGpa(memoryInfo.guestPhysAddr, memoryInfo.sizeToPage);
            }
            memoryInfo.directMapped = false;
            return;
        }

        teardownDirectMapState(state);
        memoryInfo.directMapped = false;
    }

    // Tears down `state`'s VM mapping, draining its pending deallocation callback (if any), and
    // removes it from mDirectMappedGpas. Safe to call concurrently and repeatedly for the same
    // state: it returns only once the mapping is unmapped and any in-flight callback drain for
    // `state` has completed. Must not be called with mMutex held while the mapping may still be
    // live: unmapping calls into VM / address-space ops which may take QEMU's VmLock (BQL).
    void teardownDirectMapState(const std::shared_ptr<DirectMapState>& state) {
        // Tear down the VM mapping BEFORE invoking run_deallocation_callbacks(state->gpa) so
        // state->unmapState is already kUnmapped outside any embedder address-space lock: even
        // if an embedder holds an internal context lock while running callbacks, the callback
        // sees kUnmapped and skips unmap_user_memory() (avoiding context-lock -> VmLock/BQL
        // lock-order inversion). This also cancels and waits for any in-flight kMapping to
        // settle before draining callbacks.
        unmapDirectMapState(*state, /*waitForCompletion=*/true);

        bool shouldRunCallbacks = false;
        if (state->hasDeallocationCallback) {
            std::lock_guard<std::mutex> gpaLock(mDirectMappedGpasMutex);
            auto it = mDirectMappedGpas.find(state->gpa);
            if (it != mDirectMappedGpas.end() && it->second == state &&
                !state->callbacksClaimed &&
                !state->callbackFinished.load(std::memory_order_acquire)) {
                state->callbacksClaimed = true;
                {
                    std::lock_guard<std::mutex> doneLock(state->doneMutex);
                    state->cleanupInProgress = true;
                }
                shouldRunCallbacks = true;
            }
        }

        if (shouldRunCallbacks) {
            const auto& asOps = get_gfxstream_address_space_ops();
            if (asOps.run_deallocation_callbacks) {
                asOps.run_deallocation_callbacks(state->gpa);
            }
            {
                std::lock_guard<std::mutex> gpaLock(mDirectMappedGpasMutex);
                {
                    std::lock_guard<std::mutex> doneLock(state->doneMutex);
                    state->cleanupInProgress = false;
                }
                auto it = mDirectMappedGpas.find(state->gpa);
                if (it != mDirectMappedGpas.end() && it->second == state) {
                    mDirectMappedGpas.erase(it);
                }
            }
            state->doneCv.notify_all();
            return;
        }

        // Another thread claimed callback draining for this state; wait for its
        // run_deallocation_callbacks(state->gpa) to complete before returning so callers such as
        // drainAllDirectMappings() cannot clear mDirectMappedGpas and allow GPA reuse while those
        // callbacks are still in flight.
        {
            std::unique_lock<std::mutex> doneLock(state->doneMutex);
            state->doneCv.wait(doneLock, [&state] { return !state->cleanupInProgress; });
        }

        {
            std::lock_guard<std::mutex> gpaLock(mDirectMappedGpasMutex);
            if (!state->cleanupInProgress) {
                auto it = mDirectMappedGpas.find(state->gpa);
                if (it != mDirectMappedGpas.end() && it->second == state) {
                    mDirectMappedGpas.erase(it);
                }
            }
        }
    }

    // Tears down every live direct mapping (e.g. before snapshot load resets all tracking).
    // Must be called without mMutex: unmapping calls into VM / address-space ops which may take
    // QEMU's VmLock (BQL).
    void drainAllDirectMappings() EXCLUDES(mMutex) {
        std::vector<MemoryInfo> directMappedMemories;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto it = mMemoryInfo.begin(); it != mMemoryInfo.end();) {
                if (it->second.directMapped) {
                    directMappedMemories.push_back(std::move(it->second));
                    it = mMemoryInfo.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& memoryInfo : directMappedMemories) {
            unmapDirectMappedMemory(memoryInfo);
        }

        // Any remaining states are no longer owned by a MemoryInfo. Erase already-retired entries
        // under mDirectMappedGpasMutex and tear down any still-live ones through
        // teardownDirectMapState() so callback claiming stays one-shot.
        std::vector<std::shared_ptr<DirectMapState>> liveStates;
        {
            std::lock_guard<std::mutex> gpaLock(mDirectMappedGpasMutex);
            for (auto it = mDirectMappedGpas.begin(); it != mDirectMappedGpas.end();) {
                if (!it->second || isDirectMapStateRetiredLocked(*it->second)) {
                    it = mDirectMappedGpas.erase(it);
                } else {
                    liveStates.push_back(it->second);
                    ++it;
                }
            }
        }
        for (const auto& state : liveStates) {
            teardownDirectMapState(state);
        }
    }

    void unmapMemoryAtGpa(uint64_t gpa, uint64_t size) {
        // DO NOT place any additional locks in here, as it may cause a deadlock due to mismatched
        // lock ordering, as VM operations will typically have its own mutex already.
        if (mVerbosePrints) {
            GFXSTREAM_INFO("VERBOSE:%s: deallocation callback for gpa 0x%llx", __func__,
                           (unsigned long long)gpa);
        }

        if (auto unmapUserMemory = get_gfxstream_vm_operations().unmap_user_memory) {
            unmapUserMemory(gpa, size);
        }
    }

    class EmulationExternalMemoryProvider final : public VkExternalMemoryProvider {
       public:
        EmulationExternalMemoryProvider(VkEmulation* emulation, VkDevice device, VulkanDispatch* vk)
            : mEmulation(emulation), mDevice(device), mVk(vk) {}

        std::optional<ExternalHandleInfo> dupColorBufferExtMemoryHandle(
            uint32_t colorBufferHandle) override {
#if defined(__ANDROID__)
            return mEmulation->acquireColorBufferExtMemoryHandle(colorBufferHandle);
#else
            return mEmulation->dupColorBufferExtMemoryHandle(colorBufferHandle);
#endif
        }
        void* getColorBufferHostPointer(uint32_t colorBufferHandle) override {
            return mEmulation->getColorBufferHostPointer(colorBufferHandle);
        }
        std::optional<ExternalHandleInfo> dupBufferExtMemoryHandle(
            uint32_t bufferHandle) override {
            return mEmulation->dupBufferExtMemoryHandle(bufferHandle);
        }
        void* getBufferHostPointer(uint32_t bufferHandle) override {
            return mEmulation->getBufferHostPointer(bufferHandle);
        }
#if defined(__APPLE__)
        MTLResource_id getColorBufferMetalMemoryHandle(uint32_t colorBufferHandle) override {
            return mEmulation->getColorBufferMetalMemoryHandle(colorBufferHandle);
        }
        MTLResource_id getBufferMetalMemoryHandle(uint32_t bufferHandle) override {
            return mEmulation->getBufferMetalMemoryHandle(bufferHandle);
        }
#endif
#if defined(__QNX__)
        screen_buffer_t getColorBufferScreenBufferQnxHandle(uint32_t colorBufferHandle) override {
            return mEmulation->getColorBufferScreenBufferQnxHandle(colorBufferHandle);
        }
#endif
        VkResult getMemoryHostPointerProperties(
            void* hostPtr, VkMemoryHostPointerPropertiesEXT* outProps) override {
            if (!mVk->vkGetMemoryHostPointerPropertiesEXT) {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            *outProps = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
                .pNext = nullptr,
                .memoryTypeBits = 0,
            };
            return mVk->vkGetMemoryHostPointerPropertiesEXT(
                mDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hostPtr, outProps);
        }
        std::optional<DescriptorType> removeBlobDescriptor(uint32_t virtioGpuContextId,
                                                           uint64_t blobId) override {
            auto descriptorInfoOpt =
                ExternalObjectManager::get()->removeBlobDescriptorInfo(virtioGpuContextId, blobId);
            if (!descriptorInfoOpt) {
                return std::nullopt;
            }
            auto* managed =
                std::get_if<ManagedDescriptor>(&descriptorInfoOpt->descriptorInfo.descriptor);
            if (!managed) {
                return std::nullopt;
            }
            auto rawDescriptorOpt = managed->release();
            if (!rawDescriptorOpt) {
                return std::nullopt;
            }
            return *rawDescriptorOpt;
        }
        std::optional<DescriptorType> createUdmabufHandle(
            gfxstream::base::SharedMemory& memory) override {
            auto* creator = mEmulation->getUdmabufCreator();
            if (!creator) {
                return std::nullopt;
            }
            return creator->handleFromSharedMemory(memory);
        }

       private:
        VkEmulation* const mEmulation;
        const VkDevice mDevice;
        VulkanDispatch* const mVk;
    };

    VkResult on_vkAllocateMemory(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, const VkMemoryAllocateInfo* pAllocateInfo,
                                 const VkAllocationCallbacks*, VkDeviceMemory* pMemory) {
        if (!pAllocateInfo) return VK_ERROR_INITIALIZATION_FAILED;
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        // Stage 1: Gather per-call device and imported resource inputs.
        VkMemoryAllocationInputs allocInputs = {
            .pAllocateInfo = pAllocateInfo,
        };
        const auto* dedicatedAllocInfoPtr =
            vk_find_struct<VkMemoryDedicatedAllocateInfo>(pAllocateInfo);
        const auto* importCbInfoPtr =
            vk_find_struct<VkImportColorBufferGOOGLE>(pAllocateInfo);
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) {
                GFXSTREAM_ERROR("Failed to find device info for device: %p", device);
                return VK_ERROR_DEVICE_LOST;
            }

            auto* physicalDeviceInfo =
                gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
            if (!physicalDeviceInfo) {
                GFXSTREAM_ERROR("Failed to find physical device info for device: %p", device);
                return VK_ERROR_DEVICE_LOST;
            }

            auto virtioGpuContextIdOpt = getContextIdForDeviceLocked(device);
            if (!virtioGpuContextIdOpt) {
                GFXSTREAM_ERROR("VkDevice:%p missing context id for vkAllocateMemory().");
                return VK_ERROR_DEVICE_LOST;
            }

            allocInputs.memoryProperties = physicalDeviceInfo->memoryPropertiesHelper.get();
            allocInputs.virtioGpuContextId = *virtioGpuContextIdOpt;
            allocInputs.deviceHasDmaBufExt =
                hasDeviceExtension(device, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
            allocInputs.deviceUsesAstcCpuDecompression =
                (deviceInfo->useAstcCpuDecompression && deviceInfo->emulateTextureAstc);
            allocInputs.isSnapshotLoading = (mSnapshotState == SnapshotState::Loading);

            if (dedicatedAllocInfoPtr && dedicatedAllocInfoPtr->image != VK_NULL_HANDLE) {
                if (const auto* imageInfo =
                        gfxstream::base::find(mImageInfo, dedicatedAllocInfoPtr->image);
                    imageInfo && imageInfo->device == device) {
                    allocInputs.dedicatedImageEligibleForShadowBind =
                        (imageInfo->compressInfo == nullptr && imageInfo->anbInfo == nullptr);
                    allocInputs.dedicatedImageTiling = imageInfo->imageCreateInfoShallow.tiling;
                    if (importCbInfoPtr && allocInputs.dedicatedImageEligibleForShadowBind &&
                        (vk->vkGetImageMemoryRequirements || vk->vkGetImageMemoryRequirements2 ||
                         vk->vkGetImageMemoryRequirements2KHR)) {
                        VkMemoryRequirements dedicatedImgReqs{};
                        getImageMemoryRequirements(vk, device, dedicatedAllocInfoPtr->image,
                                                   imageInfo->imageCreateInfoShallow.tiling,
                                                   &dedicatedImgReqs);
                        allocInputs.dedicatedImageMemoryTypeBits = dedicatedImgReqs.memoryTypeBits;
                    }
                }
            }
        }

        if (importCbInfoPtr) {
            ImportedColorBufferAllocationInfo info;
            // In render server workers, the guest ASG shared-memory ring can deliver
            // vkAllocateMemory ahead of the async controlq CTX_ATTACH_RESOURCE IPC that imports
            // the shared ColorBuffer into this worker.
            constexpr auto kAsyncColorBufferImportTimeout = std::chrono::milliseconds(100);
            const bool shouldWait =
                !allocInputs.isSnapshotLoading &&
                m_vkEmulation->getFeatures().VulkanAsyncColorBufferImport.enabled();
            const bool found =
                shouldWait
                    ? m_vkEmulation->waitForImportedColorBufferAllocationInfo(
                          importCbInfoPtr->colorBuffer, &info.allocationSize,
                          &info.hostMemoryTypeIndex, &info.dedicatedAllocation, &info.mappedPtr,
                          kAsyncColorBufferImportTimeout)
                    : m_vkEmulation->getColorBufferAllocationInfo(
                          importCbInfoPtr->colorBuffer, &info.allocationSize,
                          &info.hostMemoryTypeIndex, &info.dedicatedAllocation, &info.mappedPtr);
            if (found) {
                if (auto cbInfoOpt =
                        m_vkEmulation->getColorBufferInfo(importCbInfoPtr->colorBuffer)) {
                    info.usesDrmFormatModifier = cbInfoOpt->imageCreateInfoShallow.tiling ==
                                                 VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                    info.isLinearOrHostVisible =
                        (cbInfoOpt->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 ||
                        cbInfoOpt->imageCreateInfoShallow.tiling == VK_IMAGE_TILING_LINEAR ||
                        info.usesDrmFormatModifier;
                    info.isAndroidHardwareBuffer =
                        cbInfoOpt->memory.handleInfo.has_value() &&
                        cbInfoOpt->memory.handleInfo->streamHandleType ==
                            STREAM_HANDLE_TYPE_PLATFORM_AHB;
                }
                allocInputs.importedColorBufferInfo = info;
            }
        } else if (const auto* importBufInfoPtr =
                       vk_find_struct<VkImportBufferGOOGLE>(pAllocateInfo)) {
            ImportedBufferAllocationInfo info;
            if (m_vkEmulation->getBufferAllocationInfo(importBufInfoPtr->buffer,
                                                       &info.allocationSize,
                                                       &info.hostMemoryTypeIndex,
                                                       &info.dedicatedAllocation)) {
                allocInputs.importedBufferInfo = info;
            }
        }

        // Stage 2: Purely select the memory allocation strategy.
        VkMemoryAllocationPlan plan;
        VkResult planResult = mMemoryAllocationHelper.selectStrategy(allocInputs, &plan);
        if (planResult != VK_SUCCESS) {
            return planResult;
        }

        // Stage 3: Execute the chosen strategy (materialize OS backing/handles) and allocate.
        EmulationExternalMemoryProvider provider(m_vkEmulation, device, vk);
        VkResult execResult =
            mMemoryAllocationHelper.executeStrategy(allocInputs, &provider, &plan);
        if (execResult != VK_SUCCESS) {
            return execResult;
        }

        VkResult result =
            plan.WithVkMemoryAllocateInfo([&](const VkMemoryAllocateInfo& hostAllocInfo) {
                return vk->vkAllocateMemory(device, &hostAllocInfo, nullptr, pMemory);
            });
        if (result != VK_SUCCESS) {
            return result;
        }
#if !defined(_WIN32)
        // The driver takes ownership after a successful import.
        plan.externalMemoryNode.ownedDescriptor.release();
#endif

        // Stage 4: Commit post-allocation side effects, MemoryInfo, and optional host mapping.
        if (const auto* importCb = std::get_if<ImportColorBufferStrategy>(&plan.strategy);
            importCb && importCb->invalidateColorBuffer) {
            m_vkEmulation->getGlobalState()->invalidateColorBuffer(importCb->colorBufferHandle);
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mMemoryInfo, *pMemory);
        mMemoryInfo[*pMemory] = MemoryInfo();
        auto& memoryInfo = mMemoryInfo[*pMemory];
        memoryInfo.size = plan.allocationSize;
        memoryInfo.device = device;
        memoryInfo.memoryIndex = plan.hostMemoryInfo.index;
        memoryInfo.isHostVisible = plan.isHostVisible();
        memoryInfo.boundColorBuffer = plan.boundColorBuffer;
        memoryInfo.boundBuffer = plan.boundBuffer;
        memoryInfo.blobId = plan.blobId.value_or(0);

        if (auto* shmem = std::get_if<SharedMemory>(&plan.backing)) {
            memoryInfo.sharedMemory.emplace(std::move(*shmem));
        } else if (auto* heapMem = std::get_if<gfxstream::base::HeapMemory>(&plan.backing)) {
            memoryInfo.heapMemory.emplace(std::move(*heapMem));
        }

        if (!plan.isHostVisible()) {
            memoryInfo.boxed = new_boxed_non_dispatchable_VkDeviceMemory(*pMemory);
            *pMemory = memoryInfo.boxed.value();
            return result;
        }

        memoryInfo.caching = plan.computeCaching();

        // Some cases provide a pre-mapped pointer, so we only map if we still don't have one here.
        if (!plan.preMappedHostPtr && plan.shouldMapAfterAlloc) {
            memoryInfo.needUnmap = true;
            VkResult mapResult =
                vk->vkMapMemory(device, *pMemory, 0, memoryInfo.size, 0, &memoryInfo.ptr);
            if (mapResult != VK_SUCCESS) {
                freeMemoryLocked(device, vk, *pMemory);
                *pMemory = VK_NULL_HANDLE;
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        } else {
            // Since we didn't call vkMapMemory, unmapping is not needed (don't own preMappedHostPtr).
            memoryInfo.needUnmap = false;
            memoryInfo.ptr = plan.preMappedHostPtr;
        }

        if (getFeatures().VulkanDisableCoherentMemoryAndEmulate.enabled() &&
            memoryInfo.isHostVisible && !memoryInfo.boundColorBuffer.has_value() &&
            memoryInfo.ptr) {
            trackEmulatedCoherentMemoryLocked(device, *pMemory);
        }

        memoryInfo.boxed = new_boxed_non_dispatchable_VkDeviceMemory(*pMemory);
        *pMemory = memoryInfo.boxed.value();

        return result;
    }

    void destroyMemoryWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                        VkDeviceMemory memory, MemoryInfo& memoryInfo,
                                        DeviceOpTracker* deviceOpTracker) {
        // Never leave a direct-mapped VM slot referencing memoryInfo.ptr across
        // vkUnmapMemory()/vkFreeMemory(): tear down/drain our mapping before
        // releasing the host VA back to the Vulkan ICD.
        if (memoryInfo.directMapped) {
            unmapDirectMappedMemory(memoryInfo);
        }

        if (memoryInfo.needUnmap && memoryInfo.ptr) {
            deviceDispatch->vkUnmapMemory(device, memory);
        }

        prunePendingUses(memoryInfo.pendingUses);
        if (deviceOpTracker && !memoryInfo.pendingUses.empty()) {
            deviceOpTracker->AddPendingGarbage(std::move(memoryInfo.pendingUses), memory);
            deviceOpTracker->PollAndProcessGarbage();
            return;
        }

        deviceDispatch->vkFreeMemory(device, memory, nullptr);
    }

    bool ensureHostMappedForSyncLocked(VulkanDispatch* vk, VkDevice device, VkDeviceMemory memory,
                                       MemoryInfo* info) REQUIRES(mMutex) {
        if (!info) return false;
        if (info->ptr) return true;
        if (!info->isHostVisible || !vk || !vk->vkMapMemory || info->size == 0) {
            return false;
        }
        VkResult mapRes = vk->vkMapMemory(device, memory, 0, info->size, 0, &info->ptr);
        if (mapRes != VK_SUCCESS || !info->ptr) {
            GFXSTREAM_WARNING("Failed to map VkDeviceMemory:%p for coherent sync: %s", memory,
                              string_VkResult(mapRes));
            info->ptr = nullptr;
            return false;
        }
        info->needUnmap = true;
        return true;
    }

    void trackEmulatedCoherentMemoryLocked(VkDevice device, VkDeviceMemory memory)
        REQUIRES(mMutex) {
        if (auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device)) {
            deviceInfo->emulatedCoherentMemories.insert(memory);
        }
    }

    // Must not be called while `memory` still has a live direct mapping: that has to be torn down
    // outside mMutex first (see on_vkFreeMemory()).
    void freeMemoryLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkDeviceMemory memory)
        REQUIRES(mMutex) {
        auto memoryInfoIt = mMemoryInfo.find(memory);
        if (memoryInfoIt == mMemoryInfo.end()) return;
        auto& memoryInfo = memoryInfoIt->second;

        DeviceOpTracker* deviceOpTracker = nullptr;
        if (auto* deviceInfo = gfxstream::base::find(mDeviceInfo, memoryInfo.device)) {
            deviceInfo->emulatedCoherentMemories.erase(memory);
            deviceOpTracker = deviceInfo->deviceOpTracker.get();
        }

        destroyMemoryWithExclusiveInfo(device, deviceDispatch, memory, memoryInfo, deviceOpTracker);

        mMemoryInfo.erase(memoryInfoIt);
    }

    void on_vkFreeMemory(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                         Boxed<VkDevice> boxed_device, VkDeviceMemory memory,
                         const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        if (!device) return;

        // Tear down a direct mapping first, without mMutex: unmapping calls into VM /
        // address-space ops which may take QEMU's VmLock (BQL). Claim freeing ownership on
        // MemoryInfo before dropping mMutex so a concurrent free of the same handle only waits
        // for the teardown and driver free to complete (preserving on_vkFreeMemorySyncGOOGLE()
        // ordering) and cannot race into a reused raw VkDeviceMemory handle (ABA). The MemoryInfo
        // stays tracked meanwhile, so a concurrent vkDestroyDevice() / process cleanup still
        // extracts and owns it (waiting for this in-flight unmap through its DirectMapState)
        // instead of destroying the device underneath this thread.
        std::shared_ptr<DirectMapState> directMapState;
        Boxed<VkDeviceMemory> expectedBoxed;
        bool claimedFree = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) return;
            auto memoryInfoIt = mMemoryInfo.find(memory);
            if (memoryInfoIt == mMemoryInfo.end()) return;
            MemoryInfo& memoryInfo = memoryInfoIt->second;
            if (memoryInfo.device != device) {
                GFXSTREAM_ERROR(
                    "%s: refusing to free VkDeviceMemory:%p owned by VkDevice:%p through "
                    "mismatched VkDevice:%p",
                    __func__, memory, memoryInfo.device, device);
                return;
            }
            if (memoryInfo.freeing) {
                // Another on_vkFreeMemory() already owns freeing this entry. Wait for its
                // direct-map teardown and freeMemoryLocked() to finish (e.g. for
                // vkFreeMemorySyncGOOGLE) without re-entering mMemoryInfo, avoiding an ABA race
                // if the ICD reuses `memory`.
                directMapState = memoryInfo.directMapState;
            } else if (memoryInfo.directMapped && memoryInfo.directMapState) {
                memoryInfo.freeing = true;
                expectedBoxed = memoryInfo.boxed;
                directMapState = memoryInfo.directMapState;
                claimedFree = true;
            } else {
                auto* deviceDispatch = dispatch_VkDevice(deviceInfo->boxed);
                if (!deviceDispatch) return;
                freeMemoryLocked(device, deviceDispatch, memory);
                return;
            }
        }

        if (directMapState) {
            teardownDirectMapState(directMapState);
        }
        if (!claimedFree) {
            if (directMapState) {
                std::unique_lock<std::mutex> doneLock(directMapState->doneMutex);
                directMapState->doneCv.wait(
                    doneLock, [&directMapState] { return directMapState->memoryFreeFinished; });
            }
            return;
        }

        // Declared before the mMutex lock guard so mMutex is released before signaling waiters.
        struct ScopedFreeFinishedNotifier {
            DirectMapState* state;
            ~ScopedFreeFinishedNotifier() {
                if (!state) return;
                {
                    std::lock_guard<std::mutex> doneLock(state->doneMutex);
                    state->memoryFreeFinished = true;
                }
                state->doneCv.notify_all();
            }
        } freeFinishedNotifier{directMapState.get()};

        std::lock_guard<std::mutex> lock(mMutex);
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return;
        auto* deviceDispatch = dispatch_VkDevice(deviceInfo->boxed);
        if (!deviceDispatch) return;
        auto memoryInfoIt = mMemoryInfo.find(memory);
        if (memoryInfoIt == mMemoryInfo.end()) return;
        MemoryInfo& memoryInfo = memoryInfoIt->second;
        // Verify this is still the exact MemoryInfo we claimed before dropping mMutex (guards
        // against ABA if vkDestroyDevice()/snapshot load freed this entry and a new allocation
        // reused the raw VkDeviceMemory handle).
        if (memoryInfo.device != device || !memoryInfo.freeing ||
            memoryInfo.boxed != expectedBoxed || memoryInfo.directMapState != directMapState) {
            return;
        }
        // Already torn down above; nothing is unmapped under mMutex.
        memoryInfo.directMapState.reset();
        memoryInfo.directMapped = false;
        freeMemoryLocked(device, deviceDispatch, memory);
    }

    VkResult on_vkMapMemory(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice>,
                            VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                            VkMemoryMapFlags flags, void** ppData) {
        std::lock_guard<std::mutex> lock(mMutex);
        return on_vkMapMemoryLocked(0, memory, offset, size, flags, ppData);
    }
    VkResult on_vkMapMemoryLocked(VkDevice, VkDeviceMemory memory, VkDeviceSize offset,
                                  VkDeviceSize size, VkMemoryMapFlags flags, void** ppData)
        REQUIRES(mMutex) {
        if (!ppData) return VK_ERROR_MEMORY_MAP_FAILED;

        auto* info = gfxstream::base::find(mMemoryInfo, memory);
        if (!info || !info->ptr) return VK_ERROR_MEMORY_MAP_FAILED;  // Invalid usage.

        // offset is guest-controlled; do not hand back a pointer past the end of the allocation.
        if (offset > info->size) return VK_ERROR_MEMORY_MAP_FAILED;

        // The guest never dereferences this value (it uses its own GPA mapping
        // of the same memory).  Do NOT leak the host VA into the wire reply;
        // return a non-null sentinel so the guest's null-check still passes.
        *ppData = (void*)(uintptr_t)1;
        return VK_SUCCESS;
    }

    VkResult on_vkMapMemory2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
                             Boxed<VkDevice> boxed_device, const VkMemoryMapInfo* pMemoryMapInfo,
                             void** ppData) {
        if (!pMemoryMapInfo || !ppData) return VK_ERROR_MEMORY_MAP_FAILED;
        return on_vkMapMemory(pool, apiCallHandle, boxed_device, pMemoryMapInfo->memory,
                              pMemoryMapInfo->offset, pMemoryMapInfo->size, pMemoryMapInfo->flags,
                              ppData);
    }

    void on_vkUnmapMemory(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice>,
                          VkDeviceMemory) {
        // no-op; user-level mapping does not correspond
        // to any operation here.
    }

    VkResult on_vkUnmapMemory2(gfxstream::base::BumpPool* pool,
                               VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                               const VkMemoryUnmapInfo* pMemoryUnmapInfo) {
        if (!pMemoryUnmapInfo) return VK_ERROR_MEMORY_MAP_FAILED;
        on_vkUnmapMemory(pool, apiCallHandle, boxed_device, pMemoryUnmapInfo->memory);
        return VK_SUCCESS;
    }

    uint8_t* getMappedHostPointer(VkDeviceMemory memory) {
        std::lock_guard<std::mutex> lock(mMutex);

        auto* info = gfxstream::base::find(mMemoryInfo, memory);
        if (!info) return nullptr;

        return (uint8_t*)(info->ptr);
    }

    VkDeviceSize getDeviceMemorySize(VkDeviceMemory memory) {
        std::lock_guard<std::mutex> lock(mMutex);

        auto* info = gfxstream::base::find(mMemoryInfo, memory);
        if (!info) return 0;

        return info->size;
    }

    bool usingDirectMapping() const {
        return m_vkEmulation->getFeatures().GlDirectMem.enabled() ||
               m_vkEmulation->getFeatures().VirtioGpuNext.enabled();
    }

    HostFeatureSupport getHostFeatureSupport() const {
        HostFeatureSupport res;

        if (!m_vk) return res;

        res.supportsVulkan = m_vkEmulation != nullptr;

        if (!res.supportsVulkan) return res;

        const auto& props = m_vkEmulation->getPhysicalDeviceProperties();

        res.supportsVulkan1_1 = props.apiVersion >= VK_API_VERSION_1_1;
        res.useDeferredCommands = m_vkEmulation->deferredCommandsEnabled();
        res.useCreateResourcesWithRequirements =
            m_vkEmulation->createResourcesWithRequirementsEnabled();

        res.apiVersion = props.apiVersion;
        res.driverVersion = props.driverVersion;
        res.deviceID = props.deviceID;
        res.vendorID = props.vendorID;
        return res;
    }

    bool hasInstanceExtension(VkInstance instance, const std::string& name) REQUIRES(mMutex) {
        auto* info = gfxstream::base::find(mInstanceInfo, instance);
        if (!info) return false;

        for (const auto& enabledName : info->enabledExtensionNames) {
            if (name == enabledName) return true;
        }

        return false;
    }

    bool hasDeviceExtension(VkDevice device, const std::string& name) REQUIRES(mMutex) {
        auto* info = gfxstream::base::find(mDeviceInfo, device);
        if (!info) return false;

        for (const auto& enabledName : info->enabledExtensionNames) {
            if (name == enabledName) return true;
        }

        return false;
    }

    // Returns whether a vector of VkExtensionProperties contains a particular extension
    bool hasDeviceExtension(const std::vector<VkExtensionProperties>& properties,
                            const char* name) {
        for (const auto& prop : properties) {
            if (strcmp(prop.extensionName, name) == 0) return true;
        }
        return false;
    }

    // Convenience function to call vkEnumerateInstanceExtensionProperties and get the results as an
    // std::vector
    VkResult enumerateInstanceExtensionProperties(VulkanDispatch* vk, const char* pLayerName,
                                                  std::vector<VkExtensionProperties>& properties) {
        uint32_t propertyCount = 0;
        VkResult result =
            vk->vkEnumerateInstanceExtensionProperties(pLayerName, &propertyCount, nullptr);
        if (result != VK_SUCCESS) return result;

        properties.resize(propertyCount);
        return vk->vkEnumerateInstanceExtensionProperties(pLayerName, &propertyCount,
                                                          properties.data());
    }

    // Convenience function to call vkEnumerateDeviceExtensionProperties and get the results as an
    // std::vector
    VkResult enumerateDeviceExtensionProperties(VulkanDispatch* vk, VkPhysicalDevice physicalDevice,
                                                const char* pLayerName,
                                                std::vector<VkExtensionProperties>& properties) {
        uint32_t propertyCount = 0;
        VkResult result = vk->vkEnumerateDeviceExtensionProperties(physicalDevice, pLayerName,
                                                                   &propertyCount, nullptr);
        if (result != VK_SUCCESS) return result;

        properties.resize(propertyCount);
        return vk->vkEnumerateDeviceExtensionProperties(physicalDevice, pLayerName, &propertyCount,
                                                        properties.data());
    }

    // VK_ANDROID_native_buffer
    VkResult on_vkGetSwapchainGrallocUsageANDROID(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle, Boxed<VkDevice>, VkFormat format,
                                                  VkImageUsageFlags imageUsage, int* grallocUsage) {
        getGralloc0Usage(format, imageUsage, grallocUsage);
        return VK_SUCCESS;
    }

    VkResult on_vkGetSwapchainGrallocUsage2ANDROID(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice>, VkFormat format,
        VkImageUsageFlags imageUsage, VkSwapchainImageUsageFlagsANDROID swapchainImageUsage,
        uint64_t* grallocConsumerUsage, uint64_t* grallocProducerUsage) {
        getGralloc1Usage(format, imageUsage, swapchainImageUsage, grallocConsumerUsage,
                         grallocProducerUsage);
        return VK_SUCCESS;
    }

    VkResult on_vkAcquireImageANDROID(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                      Boxed<VkDevice> boxed_device, VkImage image, int nativeFenceFd,
                                      VkSemaphore semaphore, VkFence fence) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return VK_ERROR_INITIALIZATION_FAILED;
        if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
            return VK_ERROR_DEVICE_LOST;
        }

        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        if (!imageInfo) return VK_ERROR_INITIALIZATION_FAILED;

        VkQueue defaultQueue;
        uint32_t defaultQueueFamilyIndex;
        std::mutex* defaultQueueMutex;
        if (!getDefaultQueueForDeviceLocked(device, &defaultQueue, &defaultQueueFamilyIndex,
                                            &defaultQueueMutex)) {
            GFXSTREAM_INFO("%s: can't get the default q", __func__);
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        deviceInfo->deviceOpTracker->PollAndProcessGarbage();

        DeviceOpBuilder builder(*deviceInfo->deviceOpTracker);

        VkFence usedFence = fence;
        if (usedFence == VK_NULL_HANDLE) {
            usedFence = builder.CreateFenceForOp();
        }

        AndroidNativeBufferInfo* anbInfo = imageInfo->anbInfo.get();
        AndroidNativeBufferInfo::AcquireCommandBufferSubmission acquireSubmission;

        VkResult result = anbInfo->on_vkAcquireImageANDROID(
            m_vkEmulation, vk, device, defaultQueue, defaultQueueFamilyIndex, defaultQueueMutex,
            semaphore, usedFence, &acquireSubmission);
        if (result != VK_SUCCESS) {
            builder.OnQueueSubmissionAborted(usedFence);
            if (result == VK_ERROR_DEVICE_LOST) {
                markDeviceLostLocked(device);
            }
            return result;
        }

        std::weak_ptr<void> aniFenceLifetime = builder.GetCreatedFenceLifetime();
        DeviceOpWaitable aniCompletedWaitable = builder.OnQueueSubmittedWithFence(usedFence);
        if (usedFence != VK_NULL_HANDLE) {
            anbInfo->trackAcquireCommandBuffer(acquireSubmission, aniCompletedWaitable);
        }

        if (semaphore != VK_NULL_HANDLE) {
            auto semaphoreInfo = gfxstream::base::find(mSemaphoreInfo, semaphore);
            if (semaphoreInfo != nullptr) {
                auto* submittedFenceInfo = (usedFence != VK_NULL_HANDLE)
                                               ? gfxstream::base::find(mFenceInfo, usedFence)
                                               : nullptr;
                semaphoreInfo->latestUse = aniCompletedWaitable;
                semaphoreInfo->latestFence = usedFence;
                semaphoreInfo->latestFenceGeneration =
                    submittedFenceInfo ? submittedFenceInfo->generation : 0;
                semaphoreInfo->latestFenceLifetime = aniFenceLifetime;
                // From https://source.android.com/docs/core/graphics/implement-vulkan#acquire_image
                //
                //    vkAcquireImageANDROID() is called during vkAcquireNextImageKHR to import a
                //    native fence into the VkSemaphore and VkFence objects ...
                //
                //    This call puts the VkSemaphore and VkFence into the same pending state as if
                // signaled by vkQueueSubmit ...
                semaphoreInfo->onQueueSubmissionSignal();
            }
        }
        if (fence != VK_NULL_HANDLE) {
            auto fenceInfo = gfxstream::base::find(mFenceInfo, fence);
            if (fenceInfo != nullptr) {
                fenceInfo->setState(FenceInfo::State::kWaitable);
                fenceInfo->latestUse = aniCompletedWaitable;
            }
        }

        deviceInfo->deviceOpTracker->PollAndProcessGarbage();

        return VK_SUCCESS;
    }

    VkResult on_vkQueueSignalReleaseImageANDROID(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle, Boxed<VkQueue> boxed_queue,
                                                 uint32_t waitSemaphoreCount,
                                                 const VkSemaphore* pWaitSemaphores, VkImage image,
                                                 int* pNativeFenceFd) {
        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* queueInfo = gfxstream::base::find(mQueueInfo, queue);
        if (!queueInfo) return VK_ERROR_INITIALIZATION_FAILED;

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, queueInfo->device);
        if (!deviceInfo) return VK_ERROR_INITIALIZATION_FAILED;
        if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
            if (auto* imageInfo = gfxstream::base::find(mImageInfo, image);
                imageInfo && imageInfo->anbInfo) {
                imageInfo->anbInfo->signalQsriTimeline();
            }
            return VK_ERROR_DEVICE_LOST;
        }

        if (mRenderDocWithMultipleVkInstances) {
            auto* phyDeviceInfo = gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
            if (!phyDeviceInfo) return VK_ERROR_INITIALIZATION_FAILED;
            mRenderDocWithMultipleVkInstances->onFrameDelimiter(phyDeviceInfo->instance);
        }

        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        if (!imageInfo) return VK_ERROR_INITIALIZATION_FAILED;

        auto* anbInfo = imageInfo->anbInfo.get();
        if (anbInfo->isUsingNativeImage()) {
            // vkQueueSignalReleaseImageANDROID() is only called by the Android framework's
            // implementation of vkQueuePresentKHR(). The guest application is responsible for
            // transitioning the image layout of the image passed to vkQueuePresentKHR() to
            // the default guest image layout before the call. If the host is using native
            // Vulkan images where `image` is backed with the same memory as its ColorBuffer,
            // then we need to update the tracked layout for that ColorBuffer.
            m_vkEmulation->setColorBufferCurrentLayout(
                anbInfo->getColorBufferHandle(),
                m_vkEmulation->adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR));
        }

        if (snapshotsEnabled()) {
            for (uint32_t j = 0; j < waitSemaphoreCount; j++) {
                auto unboxed_semaphore = pWaitSemaphores[j];
                auto semaphoreInfoIt = mSemaphoreInfo.find(unboxed_semaphore);
                if (semaphoreInfoIt == mSemaphoreInfo.end()) {
                    GFXSTREAM_ERROR("Failed to find VkSemaphore:%p", unboxed_semaphore);
                    return VK_ERROR_VALIDATION_FAILED_EXT;
                }
                auto& semaphoreInfo = semaphoreInfoIt->second;
                if (semaphoreInfo.isTimelineSemaphore) {
                    // timeline semaphore is not handled yet
                    continue;
                }
                semaphoreInfo.onQueueSubmissionWait();
            }
        }
        std::shared_ptr<AsyncDeviceWaitState> waitState = deviceInfo->asyncWaitState;
        VkResult res = anbInfo->on_vkQueueSignalReleaseImageANDROID(
            m_vkEmulation, vk, queueInfo->queueFamilyIndex, queue, queueInfo->queueMutex.get(),
            waitSemaphoreCount, pWaitSemaphores, pNativeFenceFd,
            [waitState = std::move(waitState)]() {
                if (waitState) {
                    waitState->deviceLost.store(true, std::memory_order_release);
                }
            });
        if (res == VK_ERROR_DEVICE_LOST) {
            markDeviceLostLocked(queueInfo->device);
        }
        return res;
    }

    void on_vkTraceAsyncGOOGLE(gfxstream::base::BumpPool*, VkSnapshotApiCallHandle, uint64_t id) {
        GFXSTREAM_TRACE_EVENT_INSTANT(GFXSTREAM_TRACE_DECODER_CATEGORY, "vkTraceAsyncGOOGLE",
                                      GFXSTREAM_TRACE_FLOW_GLOBAL(id), "flow id", id);
    }

    void on_vkSetDebugMetadataAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                          VkSnapshotApiCallHandle apiCallHandle,
                                          const VkDebugMetadataGOOGLE* pMetadata) {
        std::vector<std::string> trackNameParts;

        const VkDebugMetadataGuestProcessNameGOOGLE* guestProcessNameInfo =
            vk_find_struct<VkDebugMetadataGuestProcessNameGOOGLE>(pMetadata);
        if (guestProcessNameInfo != nullptr) {
            trackNameParts.emplace_back(guestProcessNameInfo->pName);
        }

        const VkDebugMetadataGuestThreadNameGOOGLE* guestThreadNameInfo =
            vk_find_struct<VkDebugMetadataGuestThreadNameGOOGLE>(pMetadata);
        if (guestThreadNameInfo != nullptr) {
            trackNameParts.emplace_back(guestThreadNameInfo->pName);
        }

        const VkDebugMetadataGuestProcessIdGOOGLE* guestProcessIdInfo =
            vk_find_struct<VkDebugMetadataGuestProcessIdGOOGLE>(pMetadata);
        if (guestProcessIdInfo != nullptr) {
            trackNameParts.emplace_back(std::string("PID:") + std::to_string(guestProcessIdInfo->id));
        }

        const VkDebugMetadataGuestThreadIdGOOGLE* guestThreadIdInfo =
            vk_find_struct<VkDebugMetadataGuestThreadIdGOOGLE>(pMetadata);
        if (guestThreadIdInfo != nullptr) {
            trackNameParts.emplace_back(std::string("TID:") + std::to_string(guestThreadIdInfo->id));
        }

        if (!trackNameParts.empty()) {
            const std::string trackName = Join(trackNameParts, " ");
            GFXSTREAM_TRACE_NAME_THREAD(trackName);
        }
    }

    VkResult on_vkMapMemoryIntoAddressSpaceGOOGLE(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
                                                  VkDeviceMemory memory, uint64_t* pAddress) {
        if (!pAddress) return VK_ERROR_MEMORY_MAP_FAILED;

        auto device = unbox_VkDevice(boxed_device);
        if (!device) return VK_ERROR_OUT_OF_HOST_MEMORY;

        if (!getFeatures().GlDirectMem.enabled()) {
            GFXSTREAM_ERROR(
                "FATAL: Tried to use direct mapping "
                "while GlDirectMem is not enabled!");
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }

        // At most two attempts: during snapshot load the first one may hand back stale replayed
        // mappings that must be torn down without mMutex (unmapping may take QEMU's VmLock / BQL)
        // before retrying; on the retry any remaining overlap is an error.
        PendingDirectMap pending;
        std::vector<std::shared_ptr<DirectMapState>> staleStates;
        for (int attempt = 0;; ++attempt) {
            bool reserved = false;
            {
                std::lock_guard<std::mutex> lock(mMutex);

                if (mLogging && attempt == 0) {
                    GFXSTREAM_INFO("%s: deviceMemory: 0x%llx pAddress: 0x%llx", __func__,
                                   (unsigned long long)memory, (unsigned long long)(*pAddress));
                }

                reserved = reserveDirectMappingLocked(device, memory, *pAddress,
                                                      attempt == 0 ? &staleStates : nullptr,
                                                      &pending);
                if (!reserved && staleStates.empty()) {
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
            }

            if (reserved) {
                break;
            }

            for (const auto& state : staleStates) {
                teardownDirectMapState(state);
            }
            staleStates.clear();
        }

        // Perform address-space callback registration and map_user_memory() outside mMutex:
        // map_user_memory() acquires QEMU's VmLock (BQL) and register_deallocation_callback()
        // acquires the address-space context lock, while snapshot save/load and MMIO paths take
        // VmLock -> mMutex. Register the callback BEFORE map_user_memory() so a racing guest
        // DEALLOCATE_BLOCK observes the callback (cancelling kMapping -> kCancelPending) instead
        // of missing it and leaving an orphaned callback/mapping.
        auto finishCancelledMap = [&](bool callbackRegistered) {
            if (!callbackRegistered) {
                pending.state->callbackFinished.store(true, std::memory_order_release);
            }
            {
                std::lock_guard<std::mutex> doneLock(pending.state->doneMutex);
                pending.state->unmapState.store(DirectMapState::kUnmapped,
                                                std::memory_order_release);
            }
            pending.state->doneCv.notify_all();
            teardownDirectMapState(pending.state);
            {
                std::lock_guard<std::mutex> lock(mMutex);
                auto* info = gfxstream::base::find(mMemoryInfo, memory);
                if (info && info->device == device && info->boxed == pending.expectedBoxed &&
                    !info->freeing && info->directMapState == pending.state) {
                    info->directMapState.reset();
                    info->directMapped = false;
                    info->guestPhysAddr = 0;
                    info->pageAlignedHva = nullptr;
                    info->sizeToPage = 0;
                }
            }
        };

        if (pending.state->unmapState.load(std::memory_order_acquire) != DirectMapState::kMapping) {
            finishCancelledMap(/*callbackRegistered=*/false);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        bool callbackRegistered = false;
        if (pending.state->hasDeallocationCallback) {
            if (mLogging) {
                GFXSTREAM_VERBOSE("%s: registering gpa 0x%llx", __func__,
                                  (unsigned long long)pending.state->gpa);
            }
            const auto& asOps = get_gfxstream_address_space_ops();
            if (asOps.register_deallocation_callback) {
                auto* cbState = new std::shared_ptr<DirectMapState>(pending.state);
                asOps.register_deallocation_callback(
                    cbState, pending.state->gpa, [](void* thisPtr, uint64_t) {
                        std::unique_ptr<std::shared_ptr<DirectMapState>> statePtr(
                            static_cast<std::shared_ptr<DirectMapState>*>(thisPtr));
                        if (!statePtr || !(*statePtr)) {
                            return;
                        }
                        DirectMapState& state = *(*statePtr);
                        unmapDirectMapState(state, /*waitForCompletion=*/false);
                        state.callbackFinished.store(true, std::memory_order_release);
                    });
                callbackRegistered = true;
            }
        }

        if (pending.state->unmapState.load(std::memory_order_acquire) != DirectMapState::kMapping) {
            finishCancelledMap(callbackRegistered);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        if (mLogging) {
            GFXSTREAM_VERBOSE("%s: map: %p, %p -> [0x%llx, 0x%llx]", __func__, pending.rawPtr,
                              pending.pageAlignedHva, (unsigned long long)pending.state->gpa,
                              (unsigned long long)pending.newLast);
        }

        if (auto mapUserMemory = get_gfxstream_vm_operations().map_user_memory) {
            mapUserMemory(pending.state->gpa, pending.pageAlignedHva, pending.state->sizeToPage);
        }

        uint8_t expected = DirectMapState::kMapping;
        if (!pending.state->unmapState.compare_exchange_strong(
                expected, DirectMapState::kMapped, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            // Cancelled concurrently while map_user_memory() was in flight (e.g. racing guest
            // DEALLOCATE_BLOCK or vkFreeMemory/vkDestroyDevice): undo the VM mapping before
            // marking kUnmapped and waking waiters.
            pending.state->unmapState.store(DirectMapState::kUnmapping, std::memory_order_release);
            if (auto unmapUserMemory = get_gfxstream_vm_operations().unmap_user_memory) {
                unmapUserMemory(pending.state->gpa, pending.state->sizeToPage);
            }
            finishCancelledMap(callbackRegistered);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        *pAddress = pending.subPageOffset;
        return VK_SUCCESS;
    }

    VkResult vkGetBlobInternal(Boxed<VkDevice> boxed_device, VkDeviceMemory memory, uint64_t hostBlobId) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto virtioGpuContextIdOpt = getContextIdForDeviceLocked(device);
        if (!virtioGpuContextIdOpt) {
            GFXSTREAM_ERROR("VkDevice:%p missing context id for vkAllocateMemory().");
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const uint32_t virtioGpuContextId = *virtioGpuContextIdOpt;

        auto* info = gfxstream::base::find(mMemoryInfo, memory);
        if (!info || info->device != device) return VK_ERROR_OUT_OF_HOST_MEMORY;

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;

        if (hostBlobId) {
            info->hostmemId = hostBlobId;
        } else {
            hostBlobId = info->blobId;
        }

        const bool trackForCoherentSync =
            getFeatures().VulkanDisableCoherentMemoryAndEmulate.enabled() &&
            info->isHostVisible && !info->boundColorBuffer.has_value();
        if (trackForCoherentSync && !info->ptr) {
            if (!ensureHostMappedForSyncLocked(vk, device, memory, info)) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }

        if ((getFeatures().SystemBlob.enabled() ||
             getFeatures().VulkanAllocateHostVisibleAsUdmabuf.enabled()) &&
            info->sharedMemory.has_value()) {
            // We transfer ownership of the shared memory handle to the descriptor info.
            // The memory itself is destroyed only when all processes unmap / release their
            // handles.
            ExternalObjectManager::get()->addBlobDescriptorInfo(
                virtioGpuContextId, hostBlobId,
                ManagedDescriptor(info->sharedMemory->releaseHandle()),
                STREAM_HANDLE_TYPE_MEM_SHM, info->caching, std::nullopt);
        } else if (getFeatures().ExternalBlob.enabled() || info->boundColorBuffer.has_value()) {
            // A ColorBuffer's memory must always be exported for scanout, regardless of
            // ExternalBlob (which only governs the map_blob transport for non-scanout memory).
#ifdef __APPLE__
            if (m_vkEmulation &&
                m_vkEmulation->getExternalMemoryMode() == ExternalMemory::Mode::Metal) {
                GFXSTREAM_FATAL("ExternalBlob feature is not supported with external memory metal");
            }
#endif

            struct VulkanInfo vulkanInfo = {
                .memoryIndex = info->memoryIndex,
            };

            if (m_vkEmulation) {
                auto deviceUuidOpt = m_vkEmulation->getDeviceUuid();
                if (deviceUuidOpt) {
                    memcpy(vulkanInfo.deviceUUID, deviceUuidOpt->data(),
                           sizeof(vulkanInfo.deviceUUID));
                }
                auto driverUuidOpt = m_vkEmulation->getDriverUuid();
                if (driverUuidOpt) {
                    memcpy(vulkanInfo.driverUUID, driverUuidOpt->data(),
                           sizeof(vulkanInfo.driverUUID));
                }
            }

            if (snapshotsEnabled() && !info->needUnmap) {
                VkResult mapResult = vk->vkMapMemory(device, memory, 0, info->size, 0, &info->ptr);
                if (mapResult != VK_SUCCESS) {
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }

                info->needUnmap = true;
            }

            auto exportedMemoryOpt = exportMemoryHandle(deviceInfo, vk, device, memory, info);
            if (!exportedMemoryOpt) {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            auto& exportedMemory = *exportedMemoryOpt;
            ExternalObjectManager::get()->addBlobDescriptorInfo(
                virtioGpuContextId, hostBlobId, std::move(exportedMemory.descriptor),
                exportedMemory.streamHandleType, info->caching,
                std::optional<VulkanInfo>(vulkanInfo));
        } else {
            if (!info->needUnmap) {
                VkResult mapResult = vk->vkMapMemory(device, memory, 0, info->size, 0, &info->ptr);
                if (mapResult != VK_SUCCESS) {
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }

                info->needUnmap = true;
            }

            constexpr uint64_t kPageSizeforBlob = 4096;
            constexpr uint64_t kPageMaskForBlob = ~(0xfff);
            uint64_t hva = (uint64_t)(uintptr_t)(info->ptr);
            uint64_t alignedHva = hva & kPageMaskForBlob;

            if (hva != alignedHva) {
                GFXSTREAM_ERROR(
                    "%s: vkMapMemory failed, cannot map memory to a page-size (0x%" PRIx64
                    ") aligned host virtual address:%p "
                    "using the aligned host virtual address:%p. The underlying resources "
                    "using this blob may be corrupted/offset.",
                    __func__, kPageSizeforBlob, hva, alignedHva);

                // We cannot continue and add mapping for this unaligned mapping, better
                // to return an error here, as it may cause crashes otherwise.
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            ExternalObjectManager::get()->addMapping(virtioGpuContextId, hostBlobId,
                                                     (void*)(uintptr_t)alignedHva, info->caching);
            info->virtioGpuMapped = true;
            info->hostmemId = hostBlobId;
        }

        if (trackForCoherentSync && info->ptr) {
            trackEmulatedCoherentMemoryLocked(device, memory);
        }

        return VK_SUCCESS;
    }

    VkResult on_vkGetBlobGOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkDevice> boxed_device, VkDeviceMemory memory) {
        return vkGetBlobInternal(boxed_device, memory, 0);
    }

    VkResult on_vkGetMemoryHostAddressInfoGOOGLE(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
                                                 VkDeviceMemory memory, uint64_t* pAddress,
                                                 uint64_t* pSize, uint64_t* pHostmemId) {
        uint64_t hostBlobId = mNextHostBlobId++;
        *pHostmemId = hostBlobId;
        return vkGetBlobInternal(boxed_device, memory, hostBlobId);
    }

    VkResult on_vkFreeMemorySyncGOOGLE(gfxstream::base::BumpPool* pool,
                                       VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                       VkDeviceMemory memory, const VkAllocationCallbacks*) {
        on_vkFreeMemory(pool, apiCallHandle, boxed_device, memory, nullptr);

        return VK_SUCCESS;
    }

    VkResult on_vkAllocateCommandBuffers(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                         Boxed<VkDevice> boxed_device,
                                         const VkCommandBufferAllocateInfo* pAllocateInfo,
                                         VkCommandBuffer* pCommandBuffers) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkResult result = vk->vkAllocateCommandBuffers(device, pAllocateInfo, pCommandBuffers);

        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        auto* commandPoolInfo = gfxstream::base::find(mCommandPoolInfo, pAllocateInfo->commandPool);
        if (!deviceInfo || !commandPoolInfo) {
            GFXSTREAM_ERROR("Cannot allocate command buffers, dependency not found! (%p, %p)",
                            deviceInfo, commandPoolInfo);
            return VK_ERROR_UNKNOWN;
        }

        for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; i++) {
            VALIDATE_NEW_HANDLE_INFO_ENTRY(mCommandBufferInfo, pCommandBuffers[i]);
            mCommandBufferInfo[pCommandBuffers[i]] = CommandBufferInfo();
            mCommandBufferInfo[pCommandBuffers[i]].device = device;
            mCommandBufferInfo[pCommandBuffers[i]].debugUtilsHelper = deviceInfo->debugUtilsHelper;
            mCommandBufferInfo[pCommandBuffers[i]].cmdPool = pAllocateInfo->commandPool;
            auto boxed = new_boxed_VkCommandBuffer(pCommandBuffers[i], vk);
            mCommandBufferInfo[pCommandBuffers[i]].boxed = boxed;

            commandPoolInfo->cmdBuffers.insert(pCommandBuffers[i]);

            pCommandBuffers[i] = boxed.value();
        }
        return result;
    }

    VkResult on_vkCreateCommandPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkCommandPoolCreateInfo* pCreateInfo,
                                    const VkAllocationCallbacks*, VkCommandPool* pCommandPool) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        if (!pCreateInfo) {
            GFXSTREAM_WARNING("%s: Invalid parameter.", __func__);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        VkCommandPoolCreateInfo localCI = *pCreateInfo;
        if (localCI.flags & VK_COMMAND_POOL_CREATE_PROTECTED_BIT) {
            // Protected memory is not supported on emulators. Override feature
            // information to mark as unsupported (see b/329845987).
            localCI.flags &= ~VK_COMMAND_POOL_CREATE_PROTECTED_BIT;
            GFXSTREAM_VERBOSE("Changed VK_COMMAND_POOL_CREATE_PROTECTED_BIT, new flags = %d",
                              localCI.flags);
        }

        VkResult result = vk->vkCreateCommandPool(device, &localCI, nullptr, pCommandPool);
        if (result != VK_SUCCESS) {
            return result;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mCommandPoolInfo, *pCommandPool);
        mCommandPoolInfo[*pCommandPool] = CommandPoolInfo();
        auto& cmdPoolInfo = mCommandPoolInfo[*pCommandPool];
        cmdPoolInfo.device = device;

        cmdPoolInfo.boxed = new_boxed_non_dispatchable_VkCommandPool(*pCommandPool);
        *pCommandPool = cmdPoolInfo.boxed.value();

        return result;
    }

    void destroyCommandPoolWithExclusiveInfo(
        VkDevice device, VulkanDispatch* deviceDispatch, VkCommandPool commandPool,
        CommandPoolInfo& commandPoolInfo,
        std::unordered_map<VkCommandBuffer, CommandBufferInfo>& commandBufferInfos) {
        for (const VkCommandBuffer commandBuffer : commandPoolInfo.cmdBuffers) {
            auto commandBufferIt = commandBufferInfos.find(commandBuffer);
            if (commandBufferIt != commandBufferInfos.end()) {
                Boxed<VkCommandBuffer> boxedCommandBuffer = commandBufferIt->second.boxed;
                commandBufferInfos.erase(commandBufferIt);
                delete_VkCommandBuffer(boxedCommandBuffer);
            } else {
                GFXSTREAM_ERROR("Cannot find command buffer reference (%p).", commandBuffer);
            }
        }

        deviceDispatch->vkDestroyCommandPool(device, commandPool, nullptr);
    }

    void destroyCommandPoolLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                  VkCommandPool commandPool) REQUIRES(mMutex) {
        auto commandPoolInfoIt = mCommandPoolInfo.find(commandPool);
        if (commandPoolInfoIt == mCommandPoolInfo.end()) return;
        auto& commandPoolInfo = commandPoolInfoIt->second;

        destroyCommandPoolWithExclusiveInfo(device, deviceDispatch, commandPool, commandPoolInfo,
                                            mCommandBufferInfo);

        mCommandPoolInfo.erase(commandPoolInfoIt);
    }

    void on_vkDestroyCommandPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, VkCommandPool commandPool,
                                 const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyCommandPoolLocked(device, deviceDispatch, commandPool);
    }

    VkResult on_vkResetCommandPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device, VkCommandPool commandPool,
                                   VkCommandPoolResetFlags flags) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        VkResult result = vk->vkResetCommandPool(device, commandPool, flags);
        if (result != VK_SUCCESS) {
            return result;
        }
        return result;
    }

    void on_vkCmdExecuteCommands(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkCommandBuffer> boxed_commandBuffer, uint32_t commandBufferCount,
                                 const VkCommandBuffer* pCommandBuffers) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        vk->vkCmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
        std::lock_guard<std::mutex> lock(mMutex);
        CommandBufferInfo& cmdBuffer = mCommandBufferInfo[commandBuffer];
        cmdBuffer.subCmds.insert(cmdBuffer.subCmds.end(), pCommandBuffers,
                                 pCommandBuffers + commandBufferCount);
        const bool hasShadowedImages =
            mShadowedImageCount.load(std::memory_order_acquire) > 0;
        for (uint32_t i = 0; i < commandBufferCount; ++i) {
            const VkCommandBuffer subCmd = pCommandBuffers[i];
            cmdBuffer.shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::ExecuteSecondary(subCmd));
            const auto* subInfo = gfxstream::base::find(mCommandBufferInfo, subCmd);
            if (!subInfo) {
                continue;
            }
            if (!hasShadowedImages) {
                continue;
            }
            // Propagate any unflushed shadow writes from secondary command buffers (e.g.
            // RENDER_PASS_CONTINUE secondary CBs whose copy cannot run inside a render pass, or
            // compute secondary CBs whose target image was still UNDEFINED at secondary CB end)
            // so the executing primary CB flushes them outside the render pass / after transitions.
            for (VkImage img : subInfo->renderedShadowImages) {
                cmdBuffer.renderedShadowImages.insert(img);
                cmdBuffer.flushedShadowImages.erase(img);
            }
            for (VkImage img : subInfo->writtenShadowImages) {
                cmdBuffer.writtenShadowImages.insert(img);
                cmdBuffer.flushedShadowImages.erase(img);
            }
            for (VkImage img : subInfo->storageBoundShadowImages) {
                cmdBuffer.storageBoundShadowImages.insert(img);
                cmdBuffer.flushedShadowImages.erase(img);
            }
            for (VkDescriptorSet ds : subInfo->allDescriptorSets) {
                const auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, ds);
                if (!dsInfo || dsInfo->shadowedImageWrites.empty()) {
                    continue;
                }
                for (const auto& [slotKey, binding] : dsInfo->shadowedImageWrites) {
                    if (binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                        !binding.imageViewAlive.expired() &&
                        subInfo->flushedShadowImages.find(binding.image) ==
                            subInfo->flushedShadowImages.end()) {
                        cmdBuffer.storageBoundShadowImages.insert(binding.image);
                        cmdBuffer.flushedShadowImages.erase(binding.image);
                    }
                }
            }
        }
    }

    // Check if all wait semaphores can be signalled (caller holds `mMutex`).
    template <typename VkSubmitInfoType>
    bool safeToSubmitLocked(bool usingSharedPhysicalQueue, uint32_t submitCount,
                            const VkSubmitInfoType* pSubmits) REQUIRES(mMutex) {
        // TODO(b/379862480): also check if the timelinesemaphore feature is enabled on the device
        if (!usingSharedPhysicalQueue) {
            // When the physical queue is not shared, it's app's responsibility to ensure
            // correct signaling of the semaphores.
            return true;
        }

        // Check any of the waits are depending on signal_after_wait behavior and should be
        // deferred to avoid hangs when virtual queue is enabled with physical queue sharing.
        // TODO(b/379862480): optimize binary semaphore handling, remove `inSubmissionSignalValues`
        std::unordered_map<VkSemaphore, uint64_t> inSubmissionSignalValues;
        for (uint32_t submitIndex = 0; submitIndex < submitCount; submitIndex++) {
            const VkSubmitInfoType& submit = pSubmits[submitIndex];

            if (std::is_same<VkSubmitInfoType, VkSubmitInfo>::value) {
                // For VkSubmitInfo case, early out if there is no timeline semaphore info
                // attached to the submission info. This is not necessary with VkSubmitInfo2.
                // Below, functions like getWaitSemaphoreValue will do this pNext search again,
                // but we prefer leaving the optimization to the compiler to keep the code more
                // readable.
                const VkTimelineSemaphoreSubmitInfo* timelineSemInfo =
                    vk_find_struct<VkTimelineSemaphoreSubmitInfo>(pSubmits + submitIndex);
                if (!timelineSemInfo) {
                    continue;
                }
            }

            const uint32_t waitSemaphoreCount = getWaitSemaphoreCount(submit);
            for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
                VkSemaphore waitSemaphore = getWaitSemaphore(submit, i);

                auto semaphoreInfo = gfxstream::base::find(mSemaphoreInfo, waitSemaphore);
                if (semaphoreInfo == nullptr || !semaphoreInfo->isTimelineSemaphore) continue;

                const uint64_t waitSemaphoreValue = getWaitSemaphoreValue(submit, i);
                if (semaphoreInfo->lastSignalValue < waitSemaphoreValue) {
                    auto iter = inSubmissionSignalValues.find(waitSemaphore);
                    if (iter == inSubmissionSignalValues.end() ||
                        iter->second < waitSemaphoreValue) {
                        // The semaphore is not signalled yet, submitting the wait is not safe
                        return false;
                    }
                }
            }

            // Also check if it'll be signalled within this submission call
            const uint32_t signalSemaphoreCount = getSignalSemaphoreCount(submit);
            for (uint32_t i = 0; i < signalSemaphoreCount; i++) {
                VkSemaphore signalSemaphore = getSignalSemaphore(submit, i);

                auto semaphoreInfo = gfxstream::base::find(mSemaphoreInfo, signalSemaphore);
                if (semaphoreInfo == nullptr || !semaphoreInfo->isTimelineSemaphore) continue;

                const uint64_t signalSemaphoreValue = getSignalSemaphoreValue(submit, i);
                inSubmissionSignalValues[signalSemaphore] = signalSemaphoreValue;
            }
        }

        return true;
    }

    template <typename VkSubmitInfoType>
    bool submitInfoHasNonsignalledWaits(const VkSubmitInfoType& submitInfo) REQUIRES(mMutex) {
        const uint32_t numWaitSemaphores = getWaitSemaphoreCount(submitInfo);
        for (uint32_t i = 0; i < numWaitSemaphores; i++) {
            const VkSemaphore sem = getWaitSemaphore(submitInfo, i);
            SemaphoreInfo* semInfo = gfxstream::base::find(mSemaphoreInfo, sem);
            if (!semInfo) {
                GFXSTREAM_ERROR("%s:%d - semaphore %p not found!", __func__, __LINE__, sem);
                continue;
            }
            if (!semInfo->isTimelineSemaphore) {
                continue;
            }
            const uint64_t waitValue = getWaitSemaphoreValue(submitInfo, i);
            if (semInfo->lastSignalValue < waitValue) {
                return true;
            }
        }
        return false;
    }

    bool safeToSubmitLocked(const PhysicalQueuePendingOps::DeferredSubmitCall& pendingSubmitCall)
        REQUIRES(mMutex) {
        for (auto& pendingSubmit : pendingSubmitCall.mSubmitInfos) {
            if (submitInfoHasNonsignalledWaits(pendingSubmit)) {
                return false;
            }
        }
        for (auto& pendingSubmit : pendingSubmitCall.mSubmitInfo2s) {
            if (submitInfoHasNonsignalledWaits(pendingSubmit)) {
                return false;
            }
        }
        return true;
    }

    VkResult dispatchHostVkQueueSubmit(VulkanDispatch* vk, VkQueue unboxed_queue,
                                       uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                       VkFence fence) {
        VkResult res = vk->vkQueueSubmit(unboxed_queue, submitCount, pSubmits, fence);
        if (res != VK_SUCCESS) {
            GFXSTREAM_VERBOSE("vkQueueSubmit failed with %s [%d]", string_VkResult(res), res);
        }
        return res;
    }

    VkResult dispatchHostVkQueueSubmit(VulkanDispatch* vk, VkQueue unboxed_queue,
                                       uint32_t submitCount, const VkSubmitInfo2* pSubmits,
                                       VkFence fence) {
        VkResult res = VK_SUCCESS;
        if (vk->vkQueueSubmit2) {
            res = vk->vkQueueSubmit2(unboxed_queue, submitCount, pSubmits, fence);
        } else if (vk->vkQueueSubmit2KHR) {
            res = vk->vkQueueSubmit2KHR(unboxed_queue, submitCount, pSubmits, fence);
        } else {
            GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
        }
        if (res != VK_SUCCESS) {
            GFXSTREAM_VERBOSE("vkQueueSubmit2 failed with %s [%d]", string_VkResult(res), res);
        }
        return res;
    }

    template <typename VkSubmitInfoType>
    VkResult notifyVirtualQueueSignalSemaphores(VulkanDispatch* vk, uint32_t submitCount,
                                                const VkSubmitInfoType* pSubmits) EXCLUDES(mMutex) {
        if (!getFeatures().VulkanVirtualQueue.enabled()) {
            return VK_SUCCESS;
        }
        for (uint32_t submitIndex = 0; submitIndex < submitCount; submitIndex++) {
            const auto& submit = pSubmits[submitIndex];
            const uint32_t signalCount = getSignalSemaphoreCount(submit);
            for (uint32_t semaphoreIndex = 0; semaphoreIndex < signalCount; semaphoreIndex++) {
                VkSemaphore sem = getSignalSemaphore(submit, semaphoreIndex);
                VkResult res = onSemaphoreSignalledOnSharedQueue(
                    vk, sem, getSignalSemaphoreValue(submit, semaphoreIndex));
                if (res != VK_SUCCESS) {
                    return res;
                }
            }
        }
        return VK_SUCCESS;
    }

    int getCommandBufferCount(const VkSubmitInfo& submitInfo) {
        return submitInfo.commandBufferCount;
    }

    VkCommandBuffer getCommandBuffer(const VkSubmitInfo& submitInfo, int idx) {
        return submitInfo.pCommandBuffers[idx];
    }

    int getCommandBufferCount(const VkSubmitInfo2& submitInfo) {
        return submitInfo.commandBufferInfoCount;
    }

    VkCommandBuffer getCommandBuffer(const VkSubmitInfo2& submitInfo, int idx) {
        return submitInfo.pCommandBufferInfos[idx].commandBuffer;
    }

    static uint32_t getWaitSemaphoreCount(const VkSubmitInfo& pSubmit) {
        return pSubmit.waitSemaphoreCount;
    }
    static uint32_t getWaitSemaphoreCount(const VkSubmitInfo2& pSubmit) {
        return pSubmit.waitSemaphoreInfoCount;
    }
    static VkSemaphore getWaitSemaphore(const VkSubmitInfo& pSubmit, int i) {
        return pSubmit.pWaitSemaphores[i];
    }
    static VkSemaphore getWaitSemaphore(const VkSubmitInfo2& pSubmit, int i) {
        return pSubmit.pWaitSemaphoreInfos[i].semaphore;
    }
    static uint64_t getWaitSemaphoreValue(const VkSubmitInfo& pSubmit, int i) {
        const VkTimelineSemaphoreSubmitInfo* tsSi =
            vk_find_struct<VkTimelineSemaphoreSubmitInfo>(&pSubmit);
        if (!tsSi || !tsSi->pWaitSemaphoreValues || i < 0 ||
            static_cast<uint32_t>(i) >= tsSi->waitSemaphoreValueCount) {
            return 0;
        }
        return tsSi->pWaitSemaphoreValues[i];
    }
    uint64_t getWaitSemaphoreValue(const VkSubmitInfo2& pSubmit, int i) {
        return pSubmit.pWaitSemaphoreInfos[i].value;
    }

    static uint32_t getSignalSemaphoreCount(const VkSubmitInfo& pSubmit) {
        return pSubmit.signalSemaphoreCount;
    }
    static uint32_t getSignalSemaphoreCount(const VkSubmitInfo2& pSubmit) {
        return pSubmit.signalSemaphoreInfoCount;
    }
    static VkSemaphore getSignalSemaphore(const VkSubmitInfo& pSubmit, int i) {
        return pSubmit.pSignalSemaphores[i];
    }
    static VkSemaphore getSignalSemaphore(const VkSubmitInfo2& pSubmit, int i) {
        return pSubmit.pSignalSemaphoreInfos[i].semaphore;
    }
    static uint64_t getSignalSemaphoreValue(const VkSubmitInfo& pSubmit, int i) {
        const VkTimelineSemaphoreSubmitInfo* tsSi =
            vk_find_struct<VkTimelineSemaphoreSubmitInfo>(&pSubmit);
        if (!tsSi || !tsSi->pSignalSemaphoreValues || i < 0 ||
            static_cast<uint32_t>(i) >= tsSi->signalSemaphoreValueCount) {
            return 0;
        }
        return tsSi->pSignalSemaphoreValues[i];
    }
    static uint64_t getSignalSemaphoreValue(const VkSubmitInfo2& pSubmit, int i) {
        return pSubmit.pSignalSemaphoreInfos[i].value;
    }

    struct PendingShadowSync {
        VkImage img = VK_NULL_HANDLE;
        VkImage linearImage = VK_NULL_HANDLE;
        VkImage optimalImage = VK_NULL_HANDLE;
        VkImageLayout linearOldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        VkImageLayout optimalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent3D extent = {};
        bool isRelease = false;
    };

    static bool isProtectedSubmit(const VkSubmitInfo& submit) {
        for (const auto* next = reinterpret_cast<const VkBaseInStructure*>(submit.pNext);
             next != nullptr; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO) {
                return reinterpret_cast<const VkProtectedSubmitInfo*>(next)->protectedSubmit ==
                       VK_TRUE;
            }
        }
        return false;
    }

    static bool isProtectedSubmit(const VkSubmitInfo2& submit) {
        return (submit.flags & VK_SUBMIT_PROTECTED_BIT) != 0;
    }

    static void prunePendingUses(std::vector<DeviceOpWaitable>& pendingUses) {
        pendingUses.erase(
            std::remove_if(pendingUses.begin(), pendingUses.end(),
                           [](const DeviceOpWaitable& w) { return !w.valid() || IsDone(w); }),
            pendingUses.end());
    }

    static void addPendingUse(std::vector<DeviceOpWaitable>& pendingUses,
                              const DeviceOpWaitable& waitable) {
        prunePendingUses(pendingUses);
        if (waitable.valid() && !IsDone(waitable)) {
            pendingUses.push_back(waitable);
        }
    }

    void recordShadowedImageUseLocked(VkImage img, const DeviceOpWaitable& completion)
        REQUIRES(mMutex) {
        if (!completion.valid()) {
            return;
        }
        auto imageIte = mImageInfo.find(img);
        if (imageIte == mImageInfo.end()) {
            return;
        }
        auto* shadowed = std::get_if<ImageInfo::ShadowedImageMemory>(&imageIte->second.memoryState);
        if (!shadowed) {
            return;
        }
        addPendingUse(shadowed->pendingUses, completion);
        if (shadowed->linearImageMemory != VK_NULL_HANDLE) {
            if (auto* memInfo = gfxstream::base::find(mMemoryInfo, shadowed->linearImageMemory)) {
                addPendingUse(memInfo->pendingUses, completion);
            }
        }
    }

    // Iteratively traverses all primary and secondary command buffers in `submit` in recording /
    // execution order using a heap-allocated stack and active-stack cycle tracking (allowing
    // VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT re-executions while bounding cyclic/DAG
    // guest input). Collects:
    //  - `outAcquires`: pre-submit linearImage -> optimalImage copies for shadowed images read
    //    before any acquire barrier in this submit;
    //  - `outReleases`: post-submit optimalImage -> linearImage copies for shadowed storage images
    //    not followed by a subsequent `kReleaseFlush` event in this submit whose post-submit
    //    layout is valid;
    //  - `runningOptimalLayouts`: updated to post-submit layouts across primary/secondary CBs;
    //  - `runningInCbLinearLayouts`: updated ONLY for in-CB `kLinearLayout` events (not speculative
    //    pre-/post-submit sync CBs, which are committed only after sync CB recording succeeds);
    //  - `runningEffectiveLinearLayouts`: also tracks planned pre-/post-submit sync CB transitions
    //    across a multi-submit batch.
    template <typename VkSubmitInfoType>
    void collectShadowedOpsForSubmitLocked(
        const VkSubmitInfoType& submit,
        std::unordered_map<VkImage, VkImageLayout>& runningOptimalLayouts,
        std::unordered_map<VkImage, VkImageLayout>& runningInCbLinearLayouts,
        std::unordered_map<VkImage, VkImageLayout>& runningEffectiveLinearLayouts,
        std::vector<PendingShadowSync>& outAcquires, std::vector<PendingShadowSync>& outReleases,
        std::unordered_set<VkImage>& outTouchedShadowImages) REQUIRES(mMutex) {
        const int cmdCount = getCommandBufferCount(submit);
        if (cmdCount <= 0) {
            return;
        }
        const bool allowSyncCmdBuf = !isProtectedSubmit(submit);
        std::unordered_map<VkImage, VkImageLayout> preSubmitOptimalLayouts = runningOptimalLayouts;
        std::unordered_map<VkImage, VkImageLayout> preSubmitLinearLayouts =
            runningEffectiveLinearLayouts;
        std::unordered_set<VkCommandBuffer> activeCmdBufs;
        std::unordered_set<VkImage> acquiredInSubmit;
        std::unordered_set<VkImage> pendingStorageReleases;
        std::vector<VkImage> storageCandidates;
        std::unordered_set<VkImage> storageCandidatesSeen;

        auto maybeAddAcquire = [&](VkImage img) {
            if (!allowSyncCmdBuf || img == VK_NULL_HANDLE ||
                acquiredInSubmit.find(img) != acquiredInSubmit.end()) {
                return;
            }
            const auto* imageInfo = gfxstream::base::find(mImageInfo, img);
            if (!imageInfo) {
                return;
            }
            const auto* shadowed =
                std::get_if<ImageInfo::ShadowedImageMemory>(&imageInfo->memoryState);
            if (!shadowed) {
                return;
            }
            VkImageLayout optimalLayout = imageInfo->layout;
            if (auto it = preSubmitOptimalLayouts.find(img); it != preSubmitOptimalLayouts.end()) {
                optimalLayout = it->second;
            }
            // If optimalImage is still UNDEFINED/PREINITIALIZED before this submit, it cannot
            // legally be sampled prior to an in-command-buffer layout transition.
            if (optimalLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
                optimalLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
                return;
            }
            VkImageLayout linearLayout = shadowed->linearImageLayout;
            if (auto it = preSubmitLinearLayouts.find(img); it != preSubmitLinearLayouts.end()) {
                linearLayout = it->second;
            }
            outAcquires.push_back(PendingShadowSync{
                .img = img,
                .linearImage = shadowed->linearImage,
                .optimalImage = shadowed->optimalImage,
                .linearOldLayout = linearLayout,
                .optimalLayout = optimalLayout,
                .format = imageInfo->imageCreateInfoShallow.format,
                .extent = imageInfo->imageCreateInfoShallow.extent,
                .isRelease = false,
            });
            acquiredInSubmit.insert(img);
            preSubmitLinearLayouts[img] = VK_IMAGE_LAYOUT_GENERAL;
        };

        struct TraversalFrame {
            VkCommandBuffer cb;
            const CommandBufferInfo* cmdInfo;
            size_t nextEventIdx;
            std::unordered_set<VkImage> boundStorageImages;
        };
        std::vector<TraversalFrame> stack;
        constexpr size_t kMaxTraversalVisits = 65536;
        size_t totalVisits = 0;

        auto pushCmdBuffer = [&](VkCommandBuffer cb) {
            if (totalVisits >= kMaxTraversalVisits || !activeCmdBufs.insert(cb).second) {
                return;
            }
            const CommandBufferInfo* cmdInfo = gfxstream::base::find(mCommandBufferInfo, cb);
            if (!cmdInfo) {
                activeCmdBufs.erase(cb);
                return;
            }
            ++totalVisits;
            for (const auto& [img, layout] : cmdInfo->shadowLinearImageLayouts) {
                outTouchedShadowImages.insert(img);
            }
            stack.push_back(TraversalFrame{.cb = cb, .cmdInfo = cmdInfo, .nextEventIdx = 0});
        };

        for (int j = 0; j < cmdCount; ++j) {
            pushCmdBuffer(getCommandBuffer(submit, j));
            while (!stack.empty()) {
                TraversalFrame& frame = stack.back();
                if (frame.nextEventIdx >= frame.cmdInfo->shadowSyncEvents.size()) {
                    activeCmdBufs.erase(frame.cb);
                    stack.pop_back();
                    continue;
                }
                const CommandBufferInfo::ShadowSyncEvent ev =
                    frame.cmdInfo->shadowSyncEvents[frame.nextEventIdx++];
                switch (ev.type) {
                    case CommandBufferInfo::ShadowSyncEvent::Type::kAcquireBarrier:
                        acquiredInSubmit.insert(ev.image);
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kReleaseFlush:
                        pendingStorageReleases.erase(ev.image);
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kReadImage:
                        maybeAddAcquire(ev.image);
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kBindDescriptorSet: {
                        const auto* descriptorSetInfo =
                            gfxstream::base::find(mDescriptorSetInfo, ev.descriptorSet);
                        if (!descriptorSetInfo || descriptorSetInfo->shadowedImageWrites.empty()) {
                            break;
                        }
                        for (const auto& [slotKey, binding] :
                             descriptorSetInfo->shadowedImageWrites) {
                            if (binding.imageViewAlive.expired()) {
                                continue;
                            }
                            maybeAddAcquire(binding.image);
                            if (allowSyncCmdBuf &&
                                binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                                frame.boundStorageImages.insert(binding.image);
                                pendingStorageReleases.insert(binding.image);
                                if (storageCandidatesSeen.insert(binding.image).second) {
                                    storageCandidates.push_back(binding.image);
                                }
                            }
                        }
                        break;
                    }
                    case CommandBufferInfo::ShadowSyncEvent::Type::kExecuteSecondary:
                        pushCmdBuffer(ev.subCmd);
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kOptimalLayout:
                        runningOptimalLayouts[ev.image] = ev.layout;
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kLinearLayout:
                        runningInCbLinearLayouts[ev.image] = ev.layout;
                        runningEffectiveLinearLayouts[ev.image] = ev.layout;
                        outTouchedShadowImages.insert(ev.image);
                        break;
                    case CommandBufferInfo::ShadowSyncEvent::Type::kRearmStorageImage:
                        if (allowSyncCmdBuf &&
                            frame.boundStorageImages.find(ev.image) !=
                                frame.boundStorageImages.end()) {
                            pendingStorageReleases.insert(ev.image);
                        }
                        break;
                }
            }
        }

        // Reflect planned pre-submit acquires in `runningEffectiveLinearLayouts` for subsequent
        // submits in this batch (without prematurely advancing `runningInCbLinearLayouts`).
        for (const PendingShadowSync& acq : outAcquires) {
            if (runningEffectiveLinearLayouts.find(acq.img) ==
                runningEffectiveLinearLayouts.end()) {
                runningEffectiveLinearLayouts[acq.img] = VK_IMAGE_LAYOUT_GENERAL;
            }
        }

        // Emit post-submit release copies for storage images bound in this submit (including via
        // UPDATE_AFTER_BIND) that were not followed by an inline `kReleaseFlush` and whose
        // post-submit layout is initialized.
        for (VkImage img : storageCandidates) {
            if (pendingStorageReleases.find(img) == pendingStorageReleases.end()) {
                continue;
            }
            const auto* imageInfo = gfxstream::base::find(mImageInfo, img);
            if (!imageInfo) {
                continue;
            }
            const auto* shadowed =
                std::get_if<ImageInfo::ShadowedImageMemory>(&imageInfo->memoryState);
            if (!shadowed) {
                continue;
            }
            VkImageLayout postOptimalLayout = imageInfo->layout;
            if (auto it = runningOptimalLayouts.find(img); it != runningOptimalLayouts.end()) {
                postOptimalLayout = it->second;
            }
            if (postOptimalLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
                postOptimalLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
                continue;
            }
            VkImageLayout postLinearLayout = shadowed->linearImageLayout;
            if (auto it = runningEffectiveLinearLayouts.find(img);
                it != runningEffectiveLinearLayouts.end()) {
                postLinearLayout = it->second;
            }
            outReleases.push_back(PendingShadowSync{
                .img = img,
                .linearImage = shadowed->linearImage,
                .optimalImage = shadowed->optimalImage,
                .linearOldLayout = postLinearLayout,
                .optimalLayout = postOptimalLayout,
                .format = imageInfo->imageCreateInfoShallow.format,
                .extent = imageInfo->imageCreateInfoShallow.extent,
                .isRelease = true,
            });
            runningEffectiveLinearLayouts[img] = VK_IMAGE_LAYOUT_GENERAL;
        }
    }

    template <typename VkSubmitInfoType>
    void collectReferencedShadowedImagesLocked(
        uint32_t submitCount, const VkSubmitInfoType* pSubmits,
        std::unordered_set<VkImage>& outShadowImages) REQUIRES(mMutex) {
        std::unordered_set<VkCommandBuffer> visited;
        std::vector<VkCommandBuffer> worklist;
        auto enqueue = [&](VkCommandBuffer cb) {
            if (visited.insert(cb).second) {
                worklist.push_back(cb);
            }
        };
        for (uint32_t i = 0; i < submitCount; ++i) {
            const int cmdCount = getCommandBufferCount(pSubmits[i]);
            for (int j = 0; j < cmdCount; ++j) {
                enqueue(getCommandBuffer(pSubmits[i], j));
            }
        }
        while (!worklist.empty()) {
            VkCommandBuffer cb = worklist.back();
            worklist.pop_back();
            const CommandBufferInfo* cmdInfo = gfxstream::base::find(mCommandBufferInfo, cb);
            if (!cmdInfo) {
                continue;
            }
            for (const auto& [img, layout] : cmdInfo->shadowLinearImageLayouts) {
                outShadowImages.insert(img);
            }
            for (const auto& [img, layout] : cmdInfo->imageLayouts) {
                if (const auto* imgInfo = gfxstream::base::find(mImageInfo, img);
                    imgInfo && std::holds_alternative<ImageInfo::ShadowedImageMemory>(
                                   imgInfo->memoryState)) {
                    outShadowImages.insert(img);
                }
            }
            for (VkImage img : cmdInfo->acquiredShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkImage img : cmdInfo->readShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkImage img : cmdInfo->renderedShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkImage img : cmdInfo->writtenShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkImage img : cmdInfo->storageBoundShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkImage img : cmdInfo->flushedShadowImages) {
                outShadowImages.insert(img);
            }
            for (VkDescriptorSet ds : cmdInfo->allDescriptorSets) {
                const auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, ds);
                if (!dsInfo || dsInfo->shadowedImageWrites.empty()) {
                    continue;
                }
                for (const auto& [slotKey, binding] : dsInfo->shadowedImageWrites) {
                    if (!binding.imageViewAlive.expired() && binding.image != VK_NULL_HANDLE) {
                        outShadowImages.insert(binding.image);
                    }
                }
            }
            for (VkCommandBuffer subCmd : cmdInfo->subCmds) {
                enqueue(subCmd);
            }
        }
    }

    // Replays ordered layout events (`kOptimalLayout`, `kLinearLayout`, `kExecuteSecondary`)
    // across all primary and secondary command buffers in exact execution order using an
    // active-stack cycle guard so secondary CB transitions never clobber later primary CB
    // transitions and VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT re-executions are preserved.
    template <typename VkSubmitInfoType>
    void commitCommandBufferLayoutsLocked(
        uint32_t submitCount, const VkSubmitInfoType* pSubmits,
        const std::unordered_map<VkImage, VkImageLayout>* shadowLinearLayouts) REQUIRES(mMutex) {
        std::unordered_set<VkCommandBuffer> activeCmdBufs;
        struct LayoutFrame {
            VkCommandBuffer cb;
            const CommandBufferInfo* cmdInfo;
            size_t nextEventIdx;
        };
        std::vector<LayoutFrame> stack;
        constexpr size_t kMaxTraversalVisits = 65536;
        size_t totalVisits = 0;

        auto pushCmd = [&](VkCommandBuffer cb) {
            if (totalVisits >= kMaxTraversalVisits || !activeCmdBufs.insert(cb).second) {
                return;
            }
            const CommandBufferInfo* cmdInfo = gfxstream::base::find(mCommandBufferInfo, cb);
            if (!cmdInfo) {
                activeCmdBufs.erase(cb);
                return;
            }
            ++totalVisits;
            stack.push_back(LayoutFrame{.cb = cb, .cmdInfo = cmdInfo, .nextEventIdx = 0});
        };

        for (uint32_t i = 0; i < submitCount; ++i) {
            const int cmdCount = getCommandBufferCount(pSubmits[i]);
            for (int j = 0; j < cmdCount; ++j) {
                pushCmd(getCommandBuffer(pSubmits[i], j));
                while (!stack.empty()) {
                    LayoutFrame& frame = stack.back();
                    if (frame.nextEventIdx >= frame.cmdInfo->shadowSyncEvents.size()) {
                        activeCmdBufs.erase(frame.cb);
                        stack.pop_back();
                        continue;
                    }
                    const CommandBufferInfo::ShadowSyncEvent ev =
                        frame.cmdInfo->shadowSyncEvents[frame.nextEventIdx++];
                    switch (ev.type) {
                        case CommandBufferInfo::ShadowSyncEvent::Type::kExecuteSecondary:
                            pushCmd(ev.subCmd);
                            break;
                        case CommandBufferInfo::ShadowSyncEvent::Type::kOptimalLayout: {
                            auto imageIte = mImageInfo.find(ev.image);
                            if (imageIte != mImageInfo.end()) {
                                imageIte->second.layout = ev.layout;
                            }
                            break;
                        }
                        case CommandBufferInfo::ShadowSyncEvent::Type::kLinearLayout: {
                            auto imageIte = mImageInfo.find(ev.image);
                            if (imageIte != mImageInfo.end()) {
                                if (auto* shadowed = std::get_if<ImageInfo::ShadowedImageMemory>(
                                        &imageIte->second.memoryState)) {
                                    shadowed->linearImageLayout = ev.layout;
                                }
                            }
                            break;
                        }
                        default:
                            break;
                    }
                }
            }
        }

        // Apply linear image layouts from actually-recorded pre-/post-submit shadow sync CBs.
        if (shadowLinearLayouts) {
            for (const auto& [img, layout] : *shadowLinearLayouts) {
                auto imageIte = mImageInfo.find(img);
                if (imageIte == mImageInfo.end()) {
                    continue;
                }
                if (auto* shadowed = std::get_if<ImageInfo::ShadowedImageMemory>(
                        &imageIte->second.memoryState)) {
                    shadowed->linearImageLayout = layout;
                }
            }
        }
    }

    static bool recordShadowSyncCommandBuffers(
        VulkanDispatch* vk, VkDevice device, uint32_t queueFamilyIndex,
        ShadowSyncCommandPool* syncPool,
        const std::vector<std::vector<PendingShadowSync>>& opsBySubmit,
        const char* syncKind, std::vector<VkCommandBuffer>* outSyncCmdBufs) {
        if (!syncPool || !vk->vkCreateCommandPool || !vk->vkAllocateCommandBuffers ||
            !vk->vkBeginCommandBuffer || !vk->vkEndCommandBuffer || !vk->vkCmdPipelineBarrier ||
            !vk->vkCmdCopyImage) {
            return false;
        }
        outSyncCmdBufs->assign(opsBySubmit.size(), VK_NULL_HANDLE);
        std::lock_guard<std::mutex> poolLock(syncPool->mutex);
        if (syncPool->destroyed) {
            return false;
        }

        if (syncPool->pool == VK_NULL_HANDLE) {
            const VkCommandPoolCreateInfo poolCi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .pNext = nullptr,
                .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                         VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                .queueFamilyIndex = queueFamilyIndex,
            };
            VkResult res = vk->vkCreateCommandPool(device, &poolCi, nullptr, &syncPool->pool);
            if (res != VK_SUCCESS) {
                GFXSTREAM_WARNING(
                    "ShadowSyncCommandPool: vkCreateCommandPool failed for VkDevice:%p "
                    "queueFamilyIndex=%u: %s [%d]; skipping %s",
                    device, queueFamilyIndex, string_VkResult(res), res, syncKind);
                return false;
            }
        }

        for (auto it = syncPool->inFlight.begin(); it != syncPool->inFlight.end();) {
            if (IsDone(it->completion)) {
                syncPool->freeList.push_back(it->cmdBuf);
                it = syncPool->inFlight.erase(it);
            } else {
                ++it;
            }
        }

        auto rollbackAllocated = [&]() {
            for (VkCommandBuffer cmdBuf : *outSyncCmdBufs) {
                if (cmdBuf != VK_NULL_HANDLE) {
                    syncPool->freeList.push_back(cmdBuf);
                }
            }
            outSyncCmdBufs->clear();
        };

        bool anyRecorded = false;
        for (size_t i = 0; i < opsBySubmit.size(); ++i) {
            if (opsBySubmit[i].empty()) {
                continue;
            }
            VkCommandBuffer syncCmdBuf = VK_NULL_HANDLE;
            if (!syncPool->freeList.empty()) {
                syncCmdBuf = syncPool->freeList.back();
                syncPool->freeList.pop_back();
            } else {
                const VkCommandBufferAllocateInfo allocInfo = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                    .pNext = nullptr,
                    .commandPool = syncPool->pool,
                    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                    .commandBufferCount = 1,
                };
                VkResult allocRes = vk->vkAllocateCommandBuffers(device, &allocInfo, &syncCmdBuf);
                if (allocRes != VK_SUCCESS) {
                    GFXSTREAM_WARNING(
                        "ShadowSyncCommandPool: vkAllocateCommandBuffers failed for VkDevice:%p "
                        "queueFamilyIndex=%u: %s [%d]; skipping %s",
                        device, queueFamilyIndex, string_VkResult(allocRes), allocRes, syncKind);
                    rollbackAllocated();
                    return false;
                }
            }

            const VkCommandBufferBeginInfo beginInfo = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .pNext = nullptr,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                .pInheritanceInfo = nullptr,
            };
            VkResult beginRes = vk->vkBeginCommandBuffer(syncCmdBuf, &beginInfo);
            if (beginRes != VK_SUCCESS) {
                GFXSTREAM_WARNING(
                    "ShadowSyncCommandPool: vkBeginCommandBuffer failed for VkDevice:%p "
                    "queueFamilyIndex=%u: %s [%d]; skipping %s",
                    device, queueFamilyIndex, string_VkResult(beginRes), beginRes, syncKind);
                syncPool->freeList.push_back(syncCmdBuf);
                rollbackAllocated();
                return false;
            }

            for (const PendingShadowSync& op : opsBySubmit[i]) {
                recordShadowImageCopyCommands(vk, syncCmdBuf, op.linearImage, op.optimalImage,
                                              op.linearOldLayout, op.optimalLayout, op.format,
                                              op.extent, op.isRelease);
            }

            VkResult endRes = vk->vkEndCommandBuffer(syncCmdBuf);
            if (endRes != VK_SUCCESS) {
                GFXSTREAM_WARNING(
                    "ShadowSyncCommandPool: vkEndCommandBuffer failed for VkDevice:%p "
                    "queueFamilyIndex=%u: %s [%d]; skipping %s",
                    device, queueFamilyIndex, string_VkResult(endRes), endRes, syncKind);
                syncPool->freeList.push_back(syncCmdBuf);
                rollbackAllocated();
                return false;
            }

            (*outSyncCmdBufs)[i] = syncCmdBuf;
            anyRecorded = true;
        }
        return anyRecorded;
    }

    static void returnShadowSyncCmdBufsToFreeList(ShadowSyncCommandPool* syncPool,
                                                  const std::vector<VkCommandBuffer>& cmdBufs) {
        if (!syncPool || cmdBufs.empty()) {
            return;
        }
        std::lock_guard<std::mutex> poolLock(syncPool->mutex);
        if (syncPool->destroyed) {
            return;
        }
        for (VkCommandBuffer syncCmdBuf : cmdBufs) {
            if (syncCmdBuf != VK_NULL_HANDLE) {
                syncPool->freeList.push_back(syncCmdBuf);
            }
        }
    }

    template <typename VkSubmitInfoType>
    struct ModifiedShadowSubmits {
        std::vector<VkSubmitInfoType> submits;
        std::vector<std::vector<VkCommandBuffer>> cmdBufs;
        std::vector<std::vector<VkPipelineStageFlags>> waitStages;
        std::vector<std::vector<uint32_t>> deviceMasks;
        std::vector<std::vector<VkCommandBufferSubmitInfo>> cmdBufInfos;
        std::vector<std::vector<VkSemaphoreSubmitInfo>> waitSemInfos;
        gfxstream::base::BumpPool bumpPool;

        void build(uint32_t submitCount, const VkSubmitInfoType* pSubmits,
                   const std::vector<VkCommandBuffer>& acquireSyncCmdBufs,
                   const std::vector<VkCommandBuffer>& releaseSyncCmdBufs) {
            submits.resize(submitCount);
            if constexpr (std::is_same_v<VkSubmitInfoType, VkSubmitInfo>) {
                cmdBufs.resize(submitCount);
                waitStages.resize(submitCount);
                deviceMasks.resize(submitCount);
                for (uint32_t i = 0; i < submitCount; ++i) {
                    const VkCommandBuffer acquireCb =
                        (i < acquireSyncCmdBufs.size()) ? acquireSyncCmdBufs[i] : VK_NULL_HANDLE;
                    const VkCommandBuffer releaseCb =
                        (i < releaseSyncCmdBufs.size()) ? releaseSyncCmdBufs[i] : VK_NULL_HANDLE;
                    if (acquireCb == VK_NULL_HANDLE && releaseCb == VK_NULL_HANDLE) {
                        submits[i] = pSubmits[i];
                        continue;
                    }
                    auto findDeviceGroupSubmitInfo =
                        [](const void* pNext) -> const VkDeviceGroupSubmitInfo* {
                        for (const auto* next = reinterpret_cast<const VkBaseInStructure*>(pNext);
                             next != nullptr; next = next->pNext) {
                            if (next->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO) {
                                return reinterpret_cast<const VkDeviceGroupSubmitInfo*>(next);
                            }
                        }
                        return nullptr;
                    };
                    const auto* origDg = findDeviceGroupSubmitInfo(pSubmits[i].pNext);
                    if (origDg && origDg->commandBufferCount > 0 &&
                        origDg->pCommandBufferDeviceMasks) {
                        deepcopy_VkSubmitInfo(&bumpPool, VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                              &pSubmits[i], &submits[i]);
                        auto* copiedDg = const_cast<VkDeviceGroupSubmitInfo*>(
                            findDeviceGroupSubmitInfo(submits[i].pNext));
                        if (copiedDg) {
                            deviceMasks[i].reserve(origDg->commandBufferCount +
                                                   (acquireCb != VK_NULL_HANDLE ? 1 : 0) +
                                                   (releaseCb != VK_NULL_HANDLE ? 1 : 0));
                            if (acquireCb != VK_NULL_HANDLE) {
                                deviceMasks[i].push_back(origDg->pCommandBufferDeviceMasks[0]);
                            }
                            deviceMasks[i].insert(
                                deviceMasks[i].end(), origDg->pCommandBufferDeviceMasks,
                                origDg->pCommandBufferDeviceMasks + origDg->commandBufferCount);
                            if (releaseCb != VK_NULL_HANDLE) {
                                deviceMasks[i].push_back(
                                    origDg->pCommandBufferDeviceMasks[origDg->commandBufferCount -
                                                                      1]);
                            }
                            copiedDg->commandBufferCount =
                                static_cast<uint32_t>(deviceMasks[i].size());
                            copiedDg->pCommandBufferDeviceMasks = deviceMasks[i].data();
                        }
                    } else {
                        submits[i] = pSubmits[i];
                    }
                    cmdBufs[i].reserve(pSubmits[i].commandBufferCount +
                                       (acquireCb != VK_NULL_HANDLE ? 1 : 0) +
                                       (releaseCb != VK_NULL_HANDLE ? 1 : 0));
                    if (acquireCb != VK_NULL_HANDLE) {
                        cmdBufs[i].push_back(acquireCb);
                    }
                    if (pSubmits[i].commandBufferCount > 0 && pSubmits[i].pCommandBuffers) {
                        cmdBufs[i].insert(
                            cmdBufs[i].end(), pSubmits[i].pCommandBuffers,
                            pSubmits[i].pCommandBuffers + pSubmits[i].commandBufferCount);
                    }
                    if (releaseCb != VK_NULL_HANDLE) {
                        cmdBufs[i].push_back(releaseCb);
                    }
                    submits[i].commandBufferCount = static_cast<uint32_t>(cmdBufs[i].size());
                    submits[i].pCommandBuffers = cmdBufs[i].data();

                    if (acquireCb != VK_NULL_HANDLE && pSubmits[i].waitSemaphoreCount > 0 &&
                        pSubmits[i].pWaitDstStageMask) {
                        waitStages[i].assign(
                            pSubmits[i].pWaitDstStageMask,
                            pSubmits[i].pWaitDstStageMask + pSubmits[i].waitSemaphoreCount);
                        for (VkPipelineStageFlags& stage : waitStages[i]) {
                            stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                        }
                        submits[i].pWaitDstStageMask = waitStages[i].data();
                    }
                }
            } else {
                cmdBufInfos.resize(submitCount);
                waitSemInfos.resize(submitCount);
                for (uint32_t i = 0; i < submitCount; ++i) {
                    submits[i] = pSubmits[i];
                    const VkCommandBuffer acquireCb =
                        (i < acquireSyncCmdBufs.size()) ? acquireSyncCmdBufs[i] : VK_NULL_HANDLE;
                    const VkCommandBuffer releaseCb =
                        (i < releaseSyncCmdBufs.size()) ? releaseSyncCmdBufs[i] : VK_NULL_HANDLE;
                    if (acquireCb == VK_NULL_HANDLE && releaseCb == VK_NULL_HANDLE) {
                        continue;
                    }
                    const uint32_t firstDeviceMask =
                        (pSubmits[i].commandBufferInfoCount > 0 &&
                         pSubmits[i].pCommandBufferInfos != nullptr)
                            ? pSubmits[i].pCommandBufferInfos[0].deviceMask
                            : 0;
                    const uint32_t lastDeviceMask =
                        (pSubmits[i].commandBufferInfoCount > 0 &&
                         pSubmits[i].pCommandBufferInfos != nullptr)
                            ? pSubmits[i]
                                  .pCommandBufferInfos[pSubmits[i].commandBufferInfoCount - 1]
                                  .deviceMask
                            : 0;
                    cmdBufInfos[i].reserve(pSubmits[i].commandBufferInfoCount +
                                           (acquireCb != VK_NULL_HANDLE ? 1 : 0) +
                                           (releaseCb != VK_NULL_HANDLE ? 1 : 0));
                    if (acquireCb != VK_NULL_HANDLE) {
                        cmdBufInfos[i].push_back(VkCommandBufferSubmitInfo{
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                            .pNext = nullptr,
                            .commandBuffer = acquireCb,
                            .deviceMask = firstDeviceMask,
                        });
                    }
                    if (pSubmits[i].commandBufferInfoCount > 0 && pSubmits[i].pCommandBufferInfos) {
                        cmdBufInfos[i].insert(cmdBufInfos[i].end(), pSubmits[i].pCommandBufferInfos,
                                              pSubmits[i].pCommandBufferInfos +
                                                  pSubmits[i].commandBufferInfoCount);
                    }
                    if (releaseCb != VK_NULL_HANDLE) {
                        cmdBufInfos[i].push_back(VkCommandBufferSubmitInfo{
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                            .pNext = nullptr,
                            .commandBuffer = releaseCb,
                            .deviceMask = lastDeviceMask,
                        });
                    }
                    submits[i].commandBufferInfoCount = static_cast<uint32_t>(cmdBufInfos[i].size());
                    submits[i].pCommandBufferInfos = cmdBufInfos[i].data();

                    if (acquireCb != VK_NULL_HANDLE && pSubmits[i].waitSemaphoreInfoCount > 0 &&
                        pSubmits[i].pWaitSemaphoreInfos) {
                        waitSemInfos[i].assign(
                            pSubmits[i].pWaitSemaphoreInfos,
                            pSubmits[i].pWaitSemaphoreInfos + pSubmits[i].waitSemaphoreInfoCount);
                        for (VkSemaphoreSubmitInfo& waitInfo : waitSemInfos[i]) {
                            waitInfo.stageMask |= VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                        }
                        submits[i].pWaitSemaphoreInfos = waitSemInfos[i].data();
                    }
                }
            }
        }
    };

    struct DispatchedShadowSubmitState {
        std::shared_ptr<ShadowSyncCommandPool> shadowSyncPool;
        std::vector<VkCommandBuffer> recordedSyncCmdBufs;
        std::unordered_set<VkImage> touchedShadowImages;
        std::unordered_map<VkImage, VkImageLayout> committedLinearLayouts;
    };

    struct PlannedShadowSubmit {
        std::vector<std::vector<PendingShadowSync>> acquiresBySubmit;
        std::vector<std::vector<PendingShadowSync>> releasesBySubmit;
        bool hasAcquires = false;
        bool hasReleases = false;
        DispatchedShadowSubmitState state;

        bool touchesShadowImages() const {
            return hasAcquires || hasReleases || !state.touchedShadowImages.empty();
        }
    };

    // Collects all shadowed image references and pre-/post-submit sync operations under `mMutex`
    // without acquiring `*queueMutex`. Callers can inspect `outPlan->touchesShadowImages()` and
    // drop `mMutex` before locking `*queueMutex` when no shadowed image is touched.
    template <typename VkSubmitInfoType>
    void planShadowSubmitsLocked(uint32_t submitCount, const VkSubmitInfoType* pSubmits,
                                 PlannedShadowSubmit* outPlan) REQUIRES(mMutex) {
        outPlan->acquiresBySubmit.assign(submitCount, {});
        outPlan->releasesBySubmit.assign(submitCount, {});
        outPlan->hasAcquires = false;
        outPlan->hasReleases = false;
        std::unordered_map<VkImage, VkImageLayout> runningOptimalLayouts;
        std::unordered_map<VkImage, VkImageLayout> runningEffectiveLinearLayouts;

        if (mShadowedImageCount.load(std::memory_order_acquire) > 0 && submitCount > 0) {
            collectReferencedShadowedImagesLocked(submitCount, pSubmits,
                                                  outPlan->state.touchedShadowImages);
            for (uint32_t i = 0; i < submitCount; ++i) {
                collectShadowedOpsForSubmitLocked(
                    pSubmits[i], runningOptimalLayouts, outPlan->state.committedLinearLayouts,
                    runningEffectiveLinearLayouts, outPlan->acquiresBySubmit[i],
                    outPlan->releasesBySubmit[i], outPlan->state.touchedShadowImages);
                if (!outPlan->acquiresBySubmit[i].empty()) {
                    outPlan->hasAcquires = true;
                }
                if (!outPlan->releasesBySubmit[i].empty()) {
                    outPlan->hasReleases = true;
                }
            }
        }
    }

    // Records planned pre-/post-submit shadow sync command buffers and submits to the host queue
    // while holding `mMutex` (and caller holds `*queueMutex`). Serializing under `mMutex`
    // prevents multi-queue TOCTOU races on `linearImageLayout` / `optimalRestoreLayout` as well
    // as concurrent image/device teardown races against `ShadowedImageMemory` handles and
    // `shadowSyncPools`.
    template <typename VkSubmitInfoType>
    VkResult dispatchPlannedShadowSubmitsLocked(
        VulkanDispatch* vk, VkDevice device, VkQueue queue, uint32_t queueFamilyIndex,
        DeviceInfo& deviceInfo, uint32_t submitCount, const VkSubmitInfoType* pSubmits,
        VkFence usedFence, PlannedShadowSubmit* plan) REQUIRES(mMutex) {
        std::vector<VkCommandBuffer> acquireSyncCmdBufs;
        std::vector<VkCommandBuffer> releaseSyncCmdBufs;
        ModifiedShadowSubmits<VkSubmitInfoType> modifiedShadowSubmits;
        const VkSubmitInfoType* effectiveSubmits = pSubmits;

        if (plan->hasAcquires || plan->hasReleases) {
            auto& poolPtr = deviceInfo.shadowSyncPools[queueFamilyIndex];
            if (!poolPtr) {
                poolPtr = std::make_shared<ShadowSyncCommandPool>();
            }
            plan->state.shadowSyncPool = poolPtr;

            const bool acquiresOk =
                !plan->hasAcquires ||
                recordShadowSyncCommandBuffers(vk, device, queueFamilyIndex, poolPtr.get(),
                                               plan->acquiresBySubmit,
                                               "pre-submit shadow image acquire",
                                               &acquireSyncCmdBufs);
            const bool releasesOk =
                acquiresOk &&
                (!plan->hasReleases ||
                 recordShadowSyncCommandBuffers(vk, device, queueFamilyIndex, poolPtr.get(),
                                                plan->releasesBySubmit,
                                                "post-submit shadow image release",
                                                &releaseSyncCmdBufs));
            if (acquiresOk && releasesOk) {
                if (plan->hasAcquires) {
                    for (const auto& submitOps : plan->acquiresBySubmit) {
                        for (const PendingShadowSync& op : submitOps) {
                            plan->state.committedLinearLayouts[op.img] = VK_IMAGE_LAYOUT_GENERAL;
                            plan->state.touchedShadowImages.insert(op.img);
                        }
                    }
                }
                if (plan->hasReleases) {
                    for (const auto& submitOps : plan->releasesBySubmit) {
                        for (const PendingShadowSync& op : submitOps) {
                            plan->state.committedLinearLayouts[op.img] = VK_IMAGE_LAYOUT_GENERAL;
                            plan->state.touchedShadowImages.insert(op.img);
                        }
                    }
                }
                modifiedShadowSubmits.build(submitCount, pSubmits, acquireSyncCmdBufs,
                                            releaseSyncCmdBufs);
                effectiveSubmits = modifiedShadowSubmits.submits.data();
                for (VkCommandBuffer cb : acquireSyncCmdBufs) {
                    if (cb != VK_NULL_HANDLE) {
                        plan->state.recordedSyncCmdBufs.push_back(cb);
                    }
                }
                for (VkCommandBuffer cb : releaseSyncCmdBufs) {
                    if (cb != VK_NULL_HANDLE) {
                        plan->state.recordedSyncCmdBufs.push_back(cb);
                    }
                }
            } else {
                returnShadowSyncCmdBufsToFreeList(poolPtr.get(), acquireSyncCmdBufs);
                returnShadowSyncCmdBufsToFreeList(poolPtr.get(), releaseSyncCmdBufs);
            }
        }

        VkResult res =
            dispatchHostVkQueueSubmit(vk, queue, submitCount, effectiveSubmits, usedFence);
        if (res != VK_SUCCESS) {
            returnShadowSyncCmdBufsToFreeList(plan->state.shadowSyncPool.get(),
                                              plan->state.recordedSyncCmdBufs);
            plan->state.recordedSyncCmdBufs.clear();
        }
        return res;
    }

    template <typename VkSubmitInfoType>
    VkResult prepareAndDispatchShadowSubmitsLocked(
        VulkanDispatch* vk, VkDevice device, VkQueue queue, uint32_t queueFamilyIndex,
        DeviceInfo& deviceInfo, uint32_t submitCount, const VkSubmitInfoType* pSubmits,
        VkFence usedFence, DispatchedShadowSubmitState* outState) REQUIRES(mMutex) {
        PlannedShadowSubmit plan;
        planShadowSubmitsLocked(submitCount, pSubmits, &plan);
        VkResult res = dispatchPlannedShadowSubmitsLocked(vk, device, queue, queueFamilyIndex,
                                                          deviceInfo, submitCount, pSubmits,
                                                          usedFence, &plan);
        *outState = std::move(plan.state);
        return res;
    }

    template <typename VkSubmitInfoType>
    void finalizeDispatchedShadowSubmitLocked(const DispatchedShadowSubmitState& state,
                                              uint32_t submitCount,
                                              const VkSubmitInfoType* pSubmits,
                                              const DeviceOpWaitable& completion) REQUIRES(mMutex) {
        if (state.shadowSyncPool && !state.recordedSyncCmdBufs.empty() && completion.valid()) {
            std::lock_guard<std::mutex> poolLock(state.shadowSyncPool->mutex);
            if (!state.shadowSyncPool->destroyed) {
                for (VkCommandBuffer syncCmdBuf : state.recordedSyncCmdBufs) {
                    state.shadowSyncPool->inFlight.push_back(
                        ShadowSyncCommandPool::InFlightCommandBuffer{
                            .cmdBuf = syncCmdBuf,
                            .completion = completion,
                        });
                }
            }
        }
        if (completion.valid()) {
            for (VkImage img : state.touchedShadowImages) {
                recordShadowedImageUseLocked(img, completion);
            }
        }
        commitCommandBufferLayoutsLocked(submitCount, pSubmits, &state.committedLinearLayouts);
    }

    template <typename VkSubmitInfoType>
    void updateSubmitSyncObjectStatesLocked(uint32_t submitCount, const VkSubmitInfoType* pSubmits,
                                            VkFence fence, VkFence usedFence,
                                            const std::weak_ptr<void>& queueFenceLifetime,
                                            const DeviceOpWaitable& queueCompletedWaitable)
        REQUIRES(mMutex) {
        uint64_t usedFenceGeneration = 0;
        if (usedFence != VK_NULL_HANDLE) {
            if (auto* submittedFenceInfo = gfxstream::base::find(mFenceInfo, usedFence)) {
                usedFenceGeneration = submittedFenceInfo->generation;
            }
        }
        // Update latestUse for all wait/signal semaphores, to ensure that they
        // are never asynchronously destroyed before the queue submissions referencing
        // them have completed.
        for (uint32_t i = 0; i < submitCount; i++) {
            for (uint32_t j = 0; j < getWaitSemaphoreCount(pSubmits[i]); j++) {
                SemaphoreInfo* semaphoreInfo =
                    gfxstream::base::find(mSemaphoreInfo, getWaitSemaphore(pSubmits[i], j));
                if (semaphoreInfo) {
                    semaphoreInfo->latestUse = queueCompletedWaitable;
                }
            }
            for (uint32_t j = 0; j < getSignalSemaphoreCount(pSubmits[i]); j++) {
                SemaphoreInfo* semaphoreInfo =
                    gfxstream::base::find(mSemaphoreInfo, getSignalSemaphore(pSubmits[i], j));
                if (semaphoreInfo) {
                    semaphoreInfo->latestUse = queueCompletedWaitable;
                    semaphoreInfo->latestFence = usedFence;
                    semaphoreInfo->latestFenceGeneration = usedFenceGeneration;
                    semaphoreInfo->latestFenceLifetime = queueFenceLifetime;
                }
            }
        }

        // After vkQueueSubmit is called, we can signal the conditional variable
        // in FenceInfo, so that other threads (e.g. SyncThread) can call
        // waitForSyncFdFence() on this fence.
        auto* fenceInfo = gfxstream::base::find(mFenceInfo, fence);
        if (fenceInfo) {
            fenceInfo->setState(FenceInfo::State::kWaitable);
            // Also update the latestUse waitable for this fence, to ensure
            // it is not asynchronously destroyed before all the waitables
            // referencing it.
            fenceInfo->latestUse = queueCompletedWaitable;
        }
    }

    template <typename VkSubmitInfoType>
    VkResult on_vkQueueSubmit(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkQueue> boxed_queue, uint32_t submitCount,
                              const VkSubmitInfoType* pSubmits, VkFence fence) {
        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        std::unordered_set<HandleType> acquiredColorBuffers;
        std::unordered_set<HandleType> releasedColorBuffers;
        VkDevice device = VK_NULL_HANDLE;
        uint32_t queueFamilyIndex = 0;
        std::shared_ptr<std::mutex> queueMutex;
        std::shared_ptr<PhysicalQueuePendingOps> pendingOps;
        bool sharedQueue = false;
        DeviceOpTrackerPtr deviceOpTracker;

        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* queueInfo = gfxstream::base::find(mQueueInfo, queue);
            if (!queueInfo) {
                GFXSTREAM_ERROR("vkQueueSubmit cannot find queue info for %p", queue);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            device = queueInfo->device;
            queueFamilyIndex = queueInfo->queueFamilyIndex;
            queueMutex = queueInfo->queueMutex;
            pendingOps = queueInfo->pendingOps;
            sharedQueue = queueInfo->usingSharedPhysicalQueue;

            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) {
                GFXSTREAM_ERROR("vkQueueSubmit cannot find device info for %p", device);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                return VK_ERROR_DEVICE_LOST;
            }

            deviceOpTracker = deviceInfo->deviceOpTracker;

            if (!getFeatures().GuestVulkanOnly.enabled()) {
                for (uint32_t i = 0; i < submitCount; i++) {
                    for (int j = 0; j < getCommandBufferCount(pSubmits[i]); j++) {
                        VkCommandBuffer cmdBuffer = getCommandBuffer(pSubmits[i], j);
                        CommandBufferInfo* cmdBufferInfo =
                            gfxstream::base::find(mCommandBufferInfo, cmdBuffer);
                        if (!cmdBufferInfo) {
                            continue;
                        }
                        for (auto descriptorSet : cmdBufferInfo->allDescriptorSets) {
                            auto descriptorSetInfo =
                                gfxstream::base::find(mDescriptorSetInfo, descriptorSet);
                            if (!descriptorSetInfo) {
                                continue;
                            }
                            for (const auto& writes : descriptorSetInfo->allWrites) {
                                for (const auto& [elemIdx, write] : writes) {
                                    bool isValid = true;
                                    for (const auto& alive : write.alives) {
                                        isValid &= !alive.expired();
                                    }
                                    if (isValid && write.boundColorBuffer.has_value()) {
                                        acquiredColorBuffers.insert(write.boundColorBuffer.value());
                                    }
                                }
                            }
                        }

                        acquiredColorBuffers.merge(cmdBufferInfo->acquiredColorBuffers);
                        releasedColorBuffers.merge(cmdBufferInfo->releasedColorBuffers);
                        for (const auto& ite : cmdBufferInfo->cbLayouts) {
                            m_vkEmulation->setColorBufferCurrentLayout(ite.first, ite.second);
                        }
                    }
                }
            }

            if (mRenderDocWithMultipleVkInstances && m_vkEmulation->supportsFrameBoundary()) {
                // Check if this is a frame boundary submission, only the first submit call
                // will be searched to initiate the frame delimiter on renderdoc capture
                const VkFrameBoundaryEXT* frameBoundary =
                    vk_find_struct<VkFrameBoundaryEXT>(pSubmits);

                if (frameBoundary) {
                    auto* phyDeviceInfo =
                        gfxstream::base::find(mPhysdevInfo, deviceInfo->physicalDevice);
                    if (!phyDeviceInfo) {
                        GFXSTREAM_ERROR("vkQueueSubmit cannot find physical device info for %p",
                                        device);
                        return VK_ERROR_INITIALIZATION_FAILED;
                    }
                    mRenderDocWithMultipleVkInstances->onFrameDelimiter(phyDeviceInfo->instance);
                }
            }
        }

        if (m_vkEmulation) {
            for (HandleType cb : acquiredColorBuffers) {
                m_vkEmulation->getGlobalState()->invalidateColorBuffer(cb);
            }
        }

        bool needsCoherentFlush = false;
        for (uint32_t i = 0; i < submitCount; ++i) {
            if (getCommandBufferCount(pSubmits[i]) > 0 ||
                getSignalSemaphoreCount(pSubmits[i]) > 0) {
                needsCoherentFlush = true;
                break;
            }
        }
        if (needsCoherentFlush) {
            syncEmulatedCoherentMemory(device, vk, CoherentEmulationSyncDirection::kFlushToDevice);
        }

        VkFence usedFence = fence;
        DeviceOpBuilder builder(*deviceOpTracker);
        if (VK_NULL_HANDLE == usedFence) {
            // Note: This fence will be managed by the DeviceOpTracker after the
            // OnQueueSubmittedWithFence call, so it does not need to be destroyed in the scope
            // of this queueSubmit
            usedFence = builder.CreateFenceForOp();
        }

        bool canDispatch = true;
        VkResult postSubmitResult = VK_SUCCESS;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!deviceInfo) {
                GFXSTREAM_ERROR("vkQueueSubmit cannot find device info for %p", device);
                builder.OnQueueSubmissionAborted(usedFence);
                return VK_ERROR_DEVICE_LOST;
            }
            if (isWaitStateDeviceLost(deviceInfo->asyncWaitState)) {
                builder.OnQueueSubmissionAborted(usedFence);
                return VK_ERROR_DEVICE_LOST;
            }

            // Dispatch only if all timeline semaphore waits are already signalled.
            canDispatch = safeToSubmitLocked(sharedQueue, submitCount, pSubmits);
            const bool hasShadowedImages =
                mShadowedImageCount.load(std::memory_order_acquire) > 0;

            if (!canDispatch) {
                if (usedFence == VK_NULL_HANDLE) {
                    GFXSTREAM_WARNING(
                        "Cannot defer virtual-queue submission without a tracking fence on "
                        "VkDevice:%p VkQueue:%p (submitCount=%u)",
                        device, queue, submitCount);
                    builder.OnQueueSubmissionAborted(usedFence);
                    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                }
                // Special handling of submissions where the signalling will be done later.
                // (E.g. dEQP-VK.synchronization2.timeline_semaphore.wait_before_signal.*)
                // When a single physical queue is shared with VulkanVirtualQueue, signal
                // cannot be processed as the wait operation blocks the queue. Here we defer
                // the real submission until another queue submission with the necessary
                // semaphore signaling is made.
                // We cannot partially send some of the submissions, as that'd break the fence
                // signalling, so we defer all the operations for this call.
                // Shadow sync command buffer recording and layout commits are deferred until
                // actual GPU dispatch in `onSemaphoreSignalledOnSharedQueue` so subsequent
                // non-deferred submits observe accurate GPU layouts.
                LOG_CALLS_VERBOSE("Deferring dispatch on queue %p, with fence %p", queue,
                                  usedFence);

#if DEBUG_TIMELINE_SEMAPHORES
                GFXSTREAM_INFO("%s: on queue=%p, submitCount=%d", __func__, queue, submitCount);
                for (uint32_t i = 0; i < submitCount; i++) {
                    const auto& s = pSubmits[i];
                    for (uint32_t j = 0; j < getWaitSemaphoreCount(s); j++) {
                        GFXSTREAM_INFO("%s: %p[%d] : waits %p %llu", __func__, queue, i,
                                       getWaitSemaphore(s, j), getWaitSemaphoreValue(s, j));
                    }
                    for (uint32_t j = 0; j < getSignalSemaphoreCount(s); j++) {
                        GFXSTREAM_INFO("%s: %p[%d] : signals %p %llu", __func__, queue, i,
                                       getSignalSemaphore(s, j), getSignalSemaphoreValue(s, j));
                    }
                }
#endif

                std::lock_guard<std::mutex> queueLock(*queueMutex);
                auto result = pendingOps->queuePendingSubmission(submitCount, pSubmits, usedFence);
                if (result != VK_SUCCESS) {
                    GFXSTREAM_WARNING("queuePendingSubmission failed: %s [%d]",
                                      string_VkResult(result), result);
                    builder.OnQueueSubmissionAborted(usedFence);
                    if (result == VK_ERROR_DEVICE_LOST) {
                        markDeviceLostLocked(device);
                    }
                    return result;
                }
                std::weak_ptr<void> queueFenceLifetime = builder.GetCreatedFenceLifetime();
                std::function<void()> deferredAbortFn;
                DeviceOpWaitable queueCompletedWaitable =
                    builder.OnQueueDeferredWithFence(usedFence, &deferredAbortFn);
                pendingOps->mSubmitCalls.back()->mCompletion = queueCompletedWaitable;
                pendingOps->mSubmitCalls.back()->mOnAborted = std::move(deferredAbortFn);
                if (hasShadowedImages) {
                    std::unordered_set<VkImage> referencedShadowImages;
                    collectReferencedShadowedImagesLocked(submitCount, pSubmits,
                                                          referencedShadowImages);
                    for (VkImage img : referencedShadowImages) {
                        recordShadowedImageUseLocked(img, queueCompletedWaitable);
                    }
                }
                updateSubmitSyncObjectStatesLocked(submitCount, pSubmits, fence, usedFence,
                                                   queueFenceLifetime, queueCompletedWaitable);
            } else {
                PlannedShadowSubmit shadowPlan;
                bool needsSerializedShadowDispatch = false;
                if (hasShadowedImages) {
                    planShadowSubmitsLocked(submitCount, pSubmits, &shadowPlan);
                    needsSerializedShadowDispatch = shadowPlan.touchesShadowImages();
                }

                if (needsSerializedShadowDispatch) {
                    std::lock_guard<std::mutex> queueLock(*queueMutex);
                    auto result = dispatchPlannedShadowSubmitsLocked(
                        vk, device, queue, queueFamilyIndex, *deviceInfo, submitCount, pSubmits,
                        usedFence, &shadowPlan);
                    if (result != VK_SUCCESS) {
                        GFXSTREAM_WARNING("dispatchHostVkQueueSubmit failed: %s [%d]",
                                          string_VkResult(result), result);
                        builder.OnQueueSubmissionAborted(usedFence);
                        if (result == VK_ERROR_DEVICE_LOST) {
                            markDeviceLostLocked(device);
                        }
                        return result;
                    }
                    std::weak_ptr<void> queueFenceLifetime = builder.GetCreatedFenceLifetime();
                    DeviceOpWaitable queueCompletedWaitable =
                        builder.OnQueueSubmittedWithFence(usedFence);
                    finalizeDispatchedShadowSubmitLocked(shadowPlan.state, submitCount, pSubmits,
                                                         queueCompletedWaitable);
                    updateSubmitSyncObjectStatesLocked(submitCount, pSubmits, fence, usedFence,
                                                       queueFenceLifetime, queueCompletedWaitable);
                } else {
                    // Non-shadowed fast path (or no shadowed images touched by this submit):
                    // release `mMutex` before locking `*queueMutex` and host `vkQueueSubmit`.
                    lock.unlock();
                    VkResult submitResult = VK_SUCCESS;
                    {
                        std::lock_guard<std::mutex> queueLock(*queueMutex);
                        submitResult =
                            dispatchHostVkQueueSubmit(vk, queue, submitCount, pSubmits, usedFence);
                        if (submitResult != VK_SUCCESS) {
                            GFXSTREAM_WARNING("dispatchHostVkQueueSubmit failed: %s [%d]",
                                              string_VkResult(submitResult), submitResult);
                            builder.OnQueueSubmissionAborted(usedFence);
                        }
                    }
                    if (submitResult != VK_SUCCESS) {
                        if (submitResult == VK_ERROR_DEVICE_LOST) {
                            markDeviceLost(device);
                        }
                        return submitResult;
                    }
                    std::weak_ptr<void> queueFenceLifetime = builder.GetCreatedFenceLifetime();
                    DeviceOpWaitable queueCompletedWaitable =
                        builder.OnQueueSubmittedWithFence(usedFence);
                    lock.lock();
                    commitCommandBufferLayoutsLocked(submitCount, pSubmits,
                                                     /*shadowLinearLayouts=*/nullptr);
                    updateSubmitSyncObjectStatesLocked(submitCount, pSubmits, fence, usedFence,
                                                       queueFenceLifetime, queueCompletedWaitable);
                }
            }
        }

        // Notify virtual queue signal semaphores outside `mMutex` and `queueMutex`, AFTER the
        // host submission, fence waitable, and in-flight shadow sync command buffers have already
        // been recorded. A failure here must not abort `usedFence` or recycle submitted command
        // buffers.
        if (canDispatch) {
            postSubmitResult = notifyVirtualQueueSignalSemaphores(vk, submitCount, pSubmits);
            if (postSubmitResult != VK_SUCCESS) {
                GFXSTREAM_WARNING("notifyVirtualQueueSignalSemaphores failed: %s [%d]",
                                  string_VkResult(postSubmitResult), postSubmitResult);
            }
        }

        if (!releasedColorBuffers.empty()) {
            // Presentation images are not expected to use timeline semaphores. In case of this
            // warning when the virtual queue is active, special handling will be required to
            // finish the after-dispatch operations. vkWaitForFences is skipped, as it can deadlock.
            if (canDispatch) {
                VkResult result =
                    vk->vkWaitForFences(device, 1, &usedFence, VK_TRUE, /* 5 sec */ 5000000000L);
                if (result != VK_SUCCESS) {
                    // This may cause presentation issues, but no need to return a failure
                    GFXSTREAM_ERROR("Cannot sync colorbuffers, vkWaitForFences failed: %s [%d]",
                                    string_VkResult(result), result);
                    if (result == VK_ERROR_DEVICE_LOST) {
                        markDeviceLost(device);
                    }
                } else {
                    for (HandleType cb : releasedColorBuffers) {
                        m_vkEmulation->getGlobalState()->flushColorBuffer(cb);
                    }
                }
            } else {
                GFXSTREAM_ERROR(
                    "Waiting timeline semaphores on presentation images is not supported when "
                    "the virtual queue is active.");
            }
        }

        // Unsafe to release when snapshot enabled.
        // Snapshot load might fail to find the shader modules if we release them here.
        if (!snapshotsEnabled()) {
            processDelayedRemovesForDevice(device);
        }
        deviceOpTracker->PollAndProcessGarbage();

        if (snapshotsEnabled()) {
            for (uint32_t i = 0; i < submitCount; ++i) {
                const uint32_t cmdCount = getCommandBufferCount(pSubmits[i]);
                for (uint32_t j = 0; j < cmdCount; ++j) {
                    auto commandBuffer = getCommandBuffer(pSubmits[i], j);
                    processEventsForSubmittedCommandBuffer(queue, commandBuffer);
                }
            }

            std::lock_guard<std::mutex> lock(mMutex);
            for (uint32_t i = 0; i < submitCount; i++) {
                const auto& s = pSubmits[i];
                for (uint32_t j = 0; j < getWaitSemaphoreCount(s); j++) {
                    auto unboxed_semaphore = getWaitSemaphore(s, j);
                    auto semaphoreInfoIt = mSemaphoreInfo.find(unboxed_semaphore);
                    if (semaphoreInfoIt == mSemaphoreInfo.end()) {
                        GFXSTREAM_ERROR("Failed to find VkSemaphore:%p", unboxed_semaphore);
                        return VK_ERROR_VALIDATION_FAILED_EXT;
                    }
                    auto& semaphoreInfo = semaphoreInfoIt->second;
                    if (semaphoreInfo.isTimelineSemaphore) {
                        // timeline semaphore is not handled yet
                        continue;
                    }
                    semaphoreInfo.onQueueSubmissionWait();
                }
                for (uint32_t j = 0; j < getSignalSemaphoreCount(s); j++) {
                    auto unboxed_semaphore = getSignalSemaphore(s, j);
                    auto semaphoreInfoIt = mSemaphoreInfo.find(unboxed_semaphore);
                    if (semaphoreInfoIt == mSemaphoreInfo.end()) {
                        GFXSTREAM_ERROR("Failed to find VkSemaphore:%p", unboxed_semaphore);
                        return VK_ERROR_VALIDATION_FAILED_EXT;
                    }
                    auto& semaphoreInfo = semaphoreInfoIt->second;
                    if (semaphoreInfo.isTimelineSemaphore) {
                        // timeline semaphore is not handled yet
                        continue;
                    }
                    semaphoreInfo.onQueueSubmissionSignal();
                }
            }
        }
        return postSubmitResult;
    }

    VkResult on_vkQueueWaitIdle(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkQueue> boxed_queue) {
        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        if (!queue) return VK_SUCCESS;

        std::shared_ptr<std::mutex> queueMutex;
        VkDevice device = VK_NULL_HANDLE;
        std::shared_ptr<AsyncDeviceWaitState> waitState;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* queueInfo = gfxstream::base::find(mQueueInfo, queue);
            if (!queueInfo) return VK_SUCCESS;
            queueMutex = queueInfo->queueMutex;
            device = queueInfo->device;
            if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
                waitState = devInfo->asyncWaitState;
            }
        }
        if (isWaitStateDeviceLost(waitState)) {
            return VK_ERROR_DEVICE_LOST;
        }

        // TODO(b/379862480): register and track gpu workload to wait only for the
        // necessary work when the virtual graphics queue is enabled, ie. not any
        // other fences/work. It should not hold the queue lock/ql while waiting to allow
        // submissions and other operations on the virtualized queue

        VkResult res;
        {
            std::lock_guard<std::mutex> queueLock(*queueMutex);
            res = vk->vkQueueWaitIdle(queue);
        }
        if (res == VK_ERROR_DEVICE_LOST && device != VK_NULL_HANDLE) {
            markDeviceLost(device);
        } else if (res == VK_SUCCESS && device != VK_NULL_HANDLE) {
            syncEmulatedCoherentMemory(device, vk,
                                       CoherentEmulationSyncDirection::kInvalidateToHost);
        }
        return res;
    }

    VkResult on_vkResetCommandBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                     Boxed<VkCommandBuffer> boxed_commandBuffer,
                                     VkCommandBufferResetFlags flags) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        m_vkEmulation->getDeviceLostHelper().onResetCommandBuffer(commandBuffer);

        VkResult result = vk->vkResetCommandBuffer(commandBuffer, flags);
        if (VK_SUCCESS == result) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto& bufferInfo = mCommandBufferInfo[commandBuffer];
            bufferInfo.reset();
        }
        return result;
    }

    void freeCommandBufferWithExclusiveInfos(
        VkDevice device, VulkanDispatch* deviceDispatch, VkCommandBuffer commandBuffer,
        CommandBufferInfo& commandBufferInfo,
        std::unordered_map<VkCommandPool, CommandPoolInfo>& commandPoolInfos) {
        auto commandPool = commandBufferInfo.cmdPool;

        auto commandPoolInfoIt = commandPoolInfos.find(commandPool);
        if (commandPoolInfoIt == commandPoolInfos.end()) return;
        auto& commandPoolInfo = commandPoolInfoIt->second;

        auto iterInPool = commandPoolInfo.cmdBuffers.find(commandBuffer);
        if (iterInPool != commandPoolInfo.cmdBuffers.end()) {
            commandPoolInfo.cmdBuffers.erase(iterInPool);
        } else {
            GFXSTREAM_ERROR("Cannot find command buffer reference (%p) in the pool.",
                            commandBuffer);
        }

        // Note delete_VkCommandBuffer(cmdBufferInfoIt->second.boxed); currently done in decoder.

        deviceDispatch->vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
    }

    void freeCommandBufferLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                 VkCommandPool commandPool, VkCommandBuffer commandBuffer)
        REQUIRES(mMutex) {
        auto commandBufferInfoIt = mCommandBufferInfo.find(commandBuffer);
        if (commandBufferInfoIt == mCommandBufferInfo.end()) {
            GFXSTREAM_WARNING("freeCommandBufferLocked cannot find %p", commandBuffer);
            return;
        }
        auto& commandBufferInfo = commandBufferInfoIt->second;

        freeCommandBufferWithExclusiveInfos(device, deviceDispatch, commandBuffer,
                                            commandBufferInfo, mCommandPoolInfo);

        mCommandBufferInfo.erase(commandBufferInfoIt);
    }

    void on_vkFreeCommandBuffers(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, VkCommandPool commandPool,
                                 uint32_t commandBufferCount,
                                 const VkCommandBuffer* pCommandBuffers) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);
        if (!device || !deviceDispatch) return;

        for (uint32_t i = 0; i < commandBufferCount; i++) {
            m_vkEmulation->getDeviceLostHelper().onFreeCommandBuffer(pCommandBuffers[i]);
        }

        std::lock_guard<std::mutex> lock(mMutex);
        for (uint32_t i = 0; i < commandBufferCount; i++) {
            freeCommandBufferLocked(device, deviceDispatch, commandPool, pCommandBuffers[i]);
        }
    }

    void on_vkGetPhysicalDeviceExternalSemaphoreProperties(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
        Boxed<VkPhysicalDevice> boxed_physicalDevice,
        const VkPhysicalDeviceExternalSemaphoreInfo* pExternalSemaphoreInfo,
        VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
        auto physicalDevice = unbox_VkPhysicalDevice(boxed_physicalDevice);

        if (!physicalDevice) {
            return;
        }

        if (m_vkEmulation->getFeatures().VulkanExternalSync.enabled()) {
            // Cannot forward this call to driver because nVidia linux driver crashes on it.
            switch (pExternalSemaphoreInfo->handleType) {
                case VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT:
                    pExternalSemaphoreProperties->exportFromImportedHandleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
                    pExternalSemaphoreProperties->compatibleHandleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
                    pExternalSemaphoreProperties->externalSemaphoreFeatures =
                        VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
                        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
                    return;
                case VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT:
                    pExternalSemaphoreProperties->exportFromImportedHandleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                    pExternalSemaphoreProperties->compatibleHandleTypes =
                        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                    pExternalSemaphoreProperties->externalSemaphoreFeatures =
                        VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
                        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
                    return;
                default:
                    break;
            }
        }

        pExternalSemaphoreProperties->exportFromImportedHandleTypes = 0;
        pExternalSemaphoreProperties->compatibleHandleTypes = 0;
        pExternalSemaphoreProperties->externalSemaphoreFeatures = 0;
    }

    VkResult on_vkCreateDescriptorUpdateTemplate(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
        VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        auto descriptorUpdateTemplateInfo = calcLinearizedDescriptorUpdateTemplateInfo(pCreateInfo);

        VkResult res = vk->vkCreateDescriptorUpdateTemplate(
            device, &descriptorUpdateTemplateInfo.createInfo, nullptr, pDescriptorUpdateTemplate);

        if (res == VK_SUCCESS) {
            VkDescriptorUpdateTemplate unboxedTemplate = *pDescriptorUpdateTemplate;
            descriptorUpdateTemplateInfo.device = device;
            descriptorUpdateTemplateInfo.boxed =
                new_boxed_non_dispatchable_VkDescriptorUpdateTemplate(unboxedTemplate);
            *pDescriptorUpdateTemplate = descriptorUpdateTemplateInfo.boxed.value();
            registerDescriptorUpdateTemplate(unboxedTemplate, descriptorUpdateTemplateInfo);
        }

        return res;
    }

    VkResult on_vkCreateDescriptorUpdateTemplateKHR(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
        VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        auto descriptorUpdateTemplateInfo = calcLinearizedDescriptorUpdateTemplateInfo(pCreateInfo);

        VkResult res = vk->vkCreateDescriptorUpdateTemplateKHR(
            device, &descriptorUpdateTemplateInfo.createInfo, nullptr, pDescriptorUpdateTemplate);

        if (res == VK_SUCCESS) {
            VkDescriptorUpdateTemplate unboxedTemplate = *pDescriptorUpdateTemplate;
            descriptorUpdateTemplateInfo.device = device;
            descriptorUpdateTemplateInfo.boxed =
                new_boxed_non_dispatchable_VkDescriptorUpdateTemplate(unboxedTemplate);
            *pDescriptorUpdateTemplate = descriptorUpdateTemplateInfo.boxed.value();
            registerDescriptorUpdateTemplate(unboxedTemplate, descriptorUpdateTemplateInfo);
        }

        return res;
    }

    void on_vkDestroyDescriptorUpdateTemplate(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
                                              VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                              const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        vk->vkDestroyDescriptorUpdateTemplate(device, descriptorUpdateTemplate, nullptr);

        unregisterDescriptorUpdateTemplate(descriptorUpdateTemplate);
    }

    void on_vkDestroyDescriptorUpdateTemplateKHR(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        VkDescriptorUpdateTemplate descriptorUpdateTemplate, const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        vk->vkDestroyDescriptorUpdateTemplateKHR(device, descriptorUpdateTemplate, nullptr);

        unregisterDescriptorUpdateTemplate(descriptorUpdateTemplate);
    }

    void updateDescriptorShadowedImageBindingsFromTemplateLocked(
        VkDescriptorSet descriptorSet, const DescriptorUpdateTemplateInfo& templateInfo,
        uint32_t imageInfoCount, const VkDescriptorImageInfo* pImageInfos) REQUIRES(mMutex) {
        auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, descriptorSet);
        if (!dsInfo) {
            return;
        }
        if (mShadowedImageCount.load(std::memory_order_acquire) == 0 &&
            dsInfo->shadowedImageWrites.empty()) {
            return;
        }
        const uint32_t clampedImageCount = std::min(imageInfoCount, templateInfo.imageInfoCount);
        size_t imageIdx = 0;
        for (const VkDescriptorUpdateTemplateEntry& entry : templateInfo.linearizedTemplateEntries) {
            if (!isDescriptorTypeImageInfo(entry.descriptorType)) {
                continue;
            }
            const size_t entryImageStart = imageIdx;
            imageIdx += entry.descriptorCount;
            uint32_t dstBinding = entry.dstBinding;
            uint32_t dstArrayElement = entry.dstArrayElement;
            for (uint32_t k = 0;
                 k < entry.descriptorCount && (entryImageStart + k) < clampedImageCount;
                 ++k, ++dstArrayElement) {
                if (!ResolveDescriptorSetElementIndexWrapping(*dsInfo, dstBinding,
                                                              dstArrayElement)) {
                    break;
                }
                const ImageViewInfo* imageViewInfo =
                    (pImageInfos && descriptorTypeContainsImage(entry.descriptorType))
                        ? gfxstream::base::find(mImageViewInfo,
                                                pImageInfos[entryImageStart + k].imageView)
                        : nullptr;
                updateDescriptorShadowedImageBindingLocked(
                    *dsInfo, dstBinding, dstArrayElement, entry.descriptorType, imageViewInfo);
            }
        }
    }

    void on_vkUpdateDescriptorSetWithTemplateSizedGOOGLE(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate descriptorUpdateTemplate,
        uint32_t imageInfoCount, uint32_t bufferInfoCount, uint32_t bufferViewCount,
        const uint32_t* pImageInfoEntryIndices, const uint32_t* pBufferInfoEntryIndices,
        const uint32_t* pBufferViewEntryIndices, const VkDescriptorImageInfo* pImageInfos,
        const VkDescriptorBufferInfo* pBufferInfos, const VkBufferView* pBufferViews) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);

        auto infoIt = mDescriptorUpdateTemplateInfo.find(descriptorUpdateTemplate);
        if (infoIt == mDescriptorUpdateTemplateInfo.end()) return;
        DescriptorUpdateTemplateInfo& info = infoIt->second;

        std::memcpy(info.data.data() + info.imageInfoStart, pImageInfos,
                    std::min(imageInfoCount, info.imageInfoCount) * sizeof(VkDescriptorImageInfo));
        std::memcpy(
            info.data.data() + info.bufferInfoStart, pBufferInfos,
            std::min(bufferInfoCount, info.bufferInfoCount) * sizeof(VkDescriptorBufferInfo));
        std::memcpy(info.data.data() + info.bufferViewStart, pBufferViews,
                    std::min(bufferViewCount, info.bufferViewCount) * sizeof(VkBufferView));

        updateDescriptorShadowedImageBindingsFromTemplateLocked(descriptorSet, info, imageInfoCount,
                                                                pImageInfos);

        vk->vkUpdateDescriptorSetWithTemplate(device, descriptorSet, descriptorUpdateTemplate,
                                              info.data.data());
    }

    void on_vkUpdateDescriptorSetWithTemplateSized2GOOGLE(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate descriptorUpdateTemplate,
        uint32_t imageInfoCount, uint32_t bufferInfoCount, uint32_t bufferViewCount,
        uint32_t inlineUniformBlockCount, const uint32_t* pImageInfoEntryIndices,
        const uint32_t* pBufferInfoEntryIndices, const uint32_t* pBufferViewEntryIndices,
        const VkDescriptorImageInfo* pImageInfos, const VkDescriptorBufferInfo* pBufferInfos,
        const VkBufferView* pBufferViews, const uint8_t* pInlineUniformBlockData) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        auto infoIt = mDescriptorUpdateTemplateInfo.find(descriptorUpdateTemplate);
        if (infoIt == mDescriptorUpdateTemplateInfo.end()) return;
        DescriptorUpdateTemplateInfo& info = infoIt->second;

        std::memcpy(info.data.data() + info.imageInfoStart, pImageInfos,
                    std::min(imageInfoCount, info.imageInfoCount) * sizeof(VkDescriptorImageInfo));
        std::memcpy(
            info.data.data() + info.bufferInfoStart, pBufferInfos,
            std::min(bufferInfoCount, info.bufferInfoCount) * sizeof(VkDescriptorBufferInfo));
        std::memcpy(info.data.data() + info.bufferViewStart, pBufferViews,
                    std::min(bufferViewCount, info.bufferViewCount) * sizeof(VkBufferView));
        std::memcpy(info.data.data() + info.inlineUniformBlockStart, pInlineUniformBlockData,
                    std::min(inlineUniformBlockCount, info.inlineUniformBlockCount));

        updateDescriptorShadowedImageBindingsFromTemplateLocked(descriptorSet, info, imageInfoCount,
                                                                pImageInfos);

        vk->vkUpdateDescriptorSetWithTemplate(device, descriptorSet, descriptorUpdateTemplate,
                                              info.data.data());
    }

    void hostSyncCommandBuffer(const char* tag, Boxed<VkCommandBuffer> boxed_commandBuffer,
                               uint32_t needHostSync, uint32_t sequenceNumber) {
        auto nextDeadline = []() {
            return gfxstream::base::getUnixTimeUs() + 10000;  // 10 ms
        };

        auto timeoutDeadline = gfxstream::base::getUnixTimeUs() + 5000000;  // 5 s

        std::shared_ptr<OrderMaintenanceInfo> order =
            ordmaint_VkCommandBuffer(boxed_commandBuffer);
        if (!order) return;

        AutoLock lock(order->lock);

        if (needHostSync) {
            while (
                (sequenceNumber - __atomic_load_n(&order->sequenceNumber, __ATOMIC_ACQUIRE) != 1)) {
                auto waitUntilUs = nextDeadline();
                order->cv.timedWait(&order->lock, waitUntilUs);

                if (timeoutDeadline < gfxstream::base::getUnixTimeUs()) {
                    break;
                }
            }
        }

        __atomic_store_n(&order->sequenceNumber, sequenceNumber, __ATOMIC_RELEASE);
        order->cv.signal();
    }

    void on_vkCommandBufferHostSyncGOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkCommandBuffer> commandBuffer, uint32_t needHostSync,
                                          uint32_t sequenceNumber) {
        this->hostSyncCommandBuffer("hostSync", commandBuffer, needHostSync, sequenceNumber);
    }

    void hostSyncQueue(const char* tag, Boxed<VkQueue> boxed_queue, uint32_t needHostSync,
                       uint32_t sequenceNumber) {
        auto nextDeadline = []() {
            return gfxstream::base::getUnixTimeUs() + 10000;  // 10 ms
        };

        auto timeoutDeadline = gfxstream::base::getUnixTimeUs() + 5000000;  // 5 s

        std::shared_ptr<OrderMaintenanceInfo> order = ordmaint_VkQueue(boxed_queue);
        if (!order) return;

        AutoLock lock(order->lock);

        if (needHostSync) {
            while (
                (sequenceNumber - __atomic_load_n(&order->sequenceNumber, __ATOMIC_ACQUIRE) != 1)) {
                auto waitUntilUs = nextDeadline();
                order->cv.timedWait(&order->lock, waitUntilUs);

                if (timeoutDeadline < gfxstream::base::getUnixTimeUs()) {
                    break;
                }
            }
        }

        __atomic_store_n(&order->sequenceNumber, sequenceNumber, __ATOMIC_RELEASE);
        order->cv.signal();
    }

    void on_vkQueueHostSyncGOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkQueue> queue, uint32_t needHostSync, uint32_t sequenceNumber) {
        this->hostSyncQueue("hostSyncQueue", queue, needHostSync, sequenceNumber);
    }

    VkResult on_vkCreateImageWithRequirementsGOOGLE(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    Boxed<VkDevice> boxed_device,
                                                    const VkImageCreateInfo* pCreateInfo,
                                                    const VkAllocationCallbacks*, VkImage* pImage,
                                                    VkMemoryRequirements* pMemoryRequirements) {
        if (pMemoryRequirements) {
            memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
        }

        VkResult imageCreateRes =
            on_vkCreateImage(pool, apiCallHandle, boxed_device, pCreateInfo, nullptr, pImage);

        if (imageCreateRes != VK_SUCCESS) {
            return imageCreateRes;
        }

        VkImage image = try_unbox_VkImage(Boxed<VkImage>(*pImage));
        if (image == VK_NULL_HANDLE) {
            // This should not happen on valid Vulkan apps and the boxed image
            // should stay valid until the end of this call even after moving out
            // of the lock, but better to avoid crashes with invalid inputs.
            GFXSTREAM_ERROR("Failed to unbox VkImage %p when creating image with requirements.", *pImage);
            *pImage = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        on_vkGetImageMemoryRequirements(pool, apiCallHandle, boxed_device, image,
                                        pMemoryRequirements);

        return imageCreateRes;
    }

    VkResult on_vkCreateBufferWithRequirementsGOOGLE(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
        Boxed<VkDevice> boxed_device, const VkBufferCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
        VkBuffer* pBuffer, VkMemoryRequirements* pMemoryRequirements) {
        if (pMemoryRequirements) {
            memset(pMemoryRequirements, 0, sizeof(*pMemoryRequirements));
        }

        VkResult bufferCreateRes =
            on_vkCreateBuffer(pool, apiCallHandle, boxed_device, pCreateInfo, nullptr, pBuffer);

        if (bufferCreateRes != VK_SUCCESS) {
            return bufferCreateRes;
        }
        VkBuffer buffer = try_unbox_VkBuffer(Boxed<VkBuffer>(*pBuffer));
        if (buffer == VK_NULL_HANDLE) {
            // This should not happen on valid Vulkan apps and the boxed buffer
            // should stay valid until the end of this call even after moving out
            // of the lock, but better to avoid crashes with invalid inputs.
            GFXSTREAM_ERROR("Failed to unbox VkBuffer %p when creating buffer with requirements.", *pBuffer);
            *pBuffer = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        on_vkGetBufferMemoryRequirements(pool, apiCallHandle, boxed_device, buffer, pMemoryRequirements);

        return bufferCreateRes;
    }

    VkResult on_vkBeginCommandBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                     Boxed<VkCommandBuffer> boxed_commandBuffer,
                                     const VkCommandBufferBeginInfo* pBeginInfo,
                                     const VkDecoderContext& context) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        VkResult result = vk->vkBeginCommandBuffer(commandBuffer, pBeginInfo);

        if (result != VK_SUCCESS) {
            return result;
        }

        m_vkEmulation->getDeviceLostHelper().onBeginCommandBuffer(commandBuffer, vk);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* commandBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!commandBufferInfo) return VK_ERROR_UNKNOWN;
        commandBufferInfo->reset();
        commandBufferInfo->inRenderPassContinue =
            (pBeginInfo != nullptr &&
             (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0);

        if (context.processName) {
            commandBufferInfo->debugUtilsHelper.cmdBeginDebugLabel(commandBuffer, "Process %s",
                                                                   context.processName);
        }

        return VK_SUCCESS;
    }

    VkResult on_vkBeginCommandBufferAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                Boxed<VkCommandBuffer> boxed_commandBuffer,
                                                const VkCommandBufferBeginInfo* pBeginInfo,
                                                const VkDecoderContext& context) {
        return this->on_vkBeginCommandBuffer(pool, apiCallHandle, boxed_commandBuffer, pBeginInfo,
                                             context);
    }

    VkResult on_vkEndCommandBuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkCommandBuffer> boxed_commandBuffer,
                                   const VkDecoderContext& context) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        m_vkEmulation->getDeviceLostHelper().onEndCommandBuffer(commandBuffer, vk);

        std::lock_guard<std::mutex> lock(mMutex);

        auto* commandBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!commandBufferInfo) return VK_ERROR_UNKNOWN;

        syncShadowImageForCommandBufferLocked(vk, commandBuffer, commandBufferInfo);

        if (context.processName) {
            commandBufferInfo->debugUtilsHelper.cmdEndDebugLabel(commandBuffer);
        }

        return vk->vkEndCommandBuffer(commandBuffer);
    }

    void on_vkEndCommandBufferAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                          VkSnapshotApiCallHandle apiCallHandle,
                                          Boxed<VkCommandBuffer> boxed_commandBuffer,
                                          const VkDecoderContext& context) {
        on_vkEndCommandBuffer(pool, apiCallHandle, boxed_commandBuffer, context);
    }

    void on_vkResetCommandBufferAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                            VkSnapshotApiCallHandle apiCallHandle,
                                            Boxed<VkCommandBuffer> boxed_commandBuffer,
                                            VkCommandBufferResetFlags flags) {
        on_vkResetCommandBuffer(pool, apiCallHandle, boxed_commandBuffer, flags);
    }

    void on_vkCmdSetEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                          Boxed<VkCommandBuffer> boxed_commandBuffer, VkEvent event,
                          VkPipelineStageFlags stageMask) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        vk->vkCmdSetEvent(commandBuffer, event, stageMask);
        if (snapshotsEnabled()) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
            if (cmdBufferInfo == nullptr) {
                GFXSTREAM_ERROR("Failed to find VkCommandBuffer:%p", commandBuffer);
                return;
            }
            auto* eventInfo = gfxstream::base::find(mEventInfo, event);
            if (eventInfo == nullptr) {
                GFXSTREAM_ERROR("Failed to find VkEvent:%p", event);
                return;
            }
            cmdBufferInfo->eventsSet.insert(event);
            eventInfo->flags = stageMask;
        }
    }

    void on_vkCmdResetEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                            Boxed<VkCommandBuffer> boxed_commandBuffer, VkEvent event,
                            VkPipelineStageFlags stageMask) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        vk->vkCmdResetEvent(commandBuffer, event, stageMask);
        if (snapshotsEnabled()) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
            if (cmdBufferInfo == nullptr) {
                GFXSTREAM_ERROR("Failed to find VkCommandBuffer:%p", commandBuffer);
                return;
            }
            auto* eventInfo = gfxstream::base::find(mEventInfo, event);
            if (eventInfo == nullptr) {
                GFXSTREAM_ERROR("Failed to find VkEvent:%p", event);
                return;
            }
            cmdBufferInfo->eventsReset.insert(event);
        }
    }

    void on_vkCmdBindPipeline(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkCommandBuffer> boxed_commandBuffer,
                              VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        vk->vkCmdBindPipeline(commandBuffer, pipelineBindPoint, pipeline);
        if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
            if (cmdBufferInfo) {
                cmdBufferInfo->computePipeline = pipeline;
            }
        }
    }

    void trackBindDescriptorSets(VkCommandBuffer commandBuffer, bool needTrackComputeRebind,
                                 VkPipelineLayout layout, uint32_t firstSet,
                                 uint32_t descriptorSetCount,
                                 const VkDescriptorSet* pDescriptorSets,
                                 uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets)
        EXCLUDES(mMutex) {
        if (!descriptorSetCount || !pDescriptorSets) {
            return;
        }
        // Avoid tracking allDescriptorSets and mutex lock when neither GL/ColorBuffer interop
        // sync (!mGuestVulkanOnly) nor ShadowedImageMemory / UPDATE_AFTER_BIND tracking needs it,
        // while compute-rebind state is only needed for compute pipelines.
        const bool fastPathHasShadowedImages =
            mShadowedImageCount.load(std::memory_order_acquire) > 0;
        const bool fastPathHasUpdateAfterBind =
            mHasUpdateAfterBind.load(std::memory_order_acquire);
        const bool fastPathTrackAllSets =
            !mGuestVulkanOnly || fastPathHasShadowedImages || fastPathHasUpdateAfterBind;
        if (!fastPathTrackAllSets && !needTrackComputeRebind) {
            return;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        auto* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            return;
        }
        // Re-read atomics under mMutex to avoid TOCTOU races with concurrent ShadowedImageMemory
        // or UPDATE_AFTER_BIND layout creation.
        const bool hasShadowedImages = mShadowedImageCount.load(std::memory_order_acquire) > 0;
        const bool hasUpdateAfterBind = mHasUpdateAfterBind.load(std::memory_order_acquire);
        const bool needTrackAllSets = !mGuestVulkanOnly || hasShadowedImages || hasUpdateAfterBind;
        if (needTrackAllSets) {
            for (uint32_t i = 0; i < descriptorSetCount; ++i) {
                const VkDescriptorSet descriptorSet = pDescriptorSets[i];
                if (descriptorSet == VK_NULL_HANDLE) {
                    continue;
                }
                const auto* dsInfo = gfxstream::base::find(mDescriptorSetInfo, descriptorSet);
                const bool trackSetForShadow =
                    hasShadowedImages || (dsInfo && dsInfo->hasUpdateAfterBind);
                if (!mGuestVulkanOnly || trackSetForShadow) {
                    cmdBufferInfo->allDescriptorSets.insert(descriptorSet);
                }
                if (trackSetForShadow) {
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::BindDescriptorSet(descriptorSet));
                }
                if (dsInfo && dsInfo->hasUpdateAfterBindStorageImage) {
                    cmdBufferInfo->hasBoundUpdateAfterBindStorageImage = true;
                }
                if (hasShadowedImages && dsInfo && !dsInfo->shadowedImageWrites.empty()) {
                    for (const auto& [slotKey, binding] : dsInfo->shadowedImageWrites) {
                        if (binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                            !binding.imageViewAlive.expired()) {
                            cmdBufferInfo->storageBoundShadowImages.insert(binding.image);
                            cmdBufferInfo->flushedShadowImages.erase(binding.image);
                        }
                    }
                }
            }
        }
        if (needTrackComputeRebind) {
            cmdBufferInfo->descriptorLayout = layout;
            cmdBufferInfo->firstSet = firstSet;
            cmdBufferInfo->currentDescriptorSets.assign(pDescriptorSets,
                                                        pDescriptorSets + descriptorSetCount);
            if (dynamicOffsetCount && pDynamicOffsets) {
                cmdBufferInfo->dynamicOffsets.assign(pDynamicOffsets,
                                                     pDynamicOffsets + dynamicOffsetCount);
            } else {
                cmdBufferInfo->dynamicOffsets.clear();
            }
        }
    }

    void on_vkCmdBindDescriptorSets(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkCommandBuffer> boxed_commandBuffer,
                                    VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
                                    uint32_t firstSet, uint32_t descriptorSetCount,
                                    const VkDescriptorSet* pDescriptorSets,
                                    uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        vk->vkCmdBindDescriptorSets(commandBuffer, pipelineBindPoint, layout, firstSet,
                                    descriptorSetCount, pDescriptorSets, dynamicOffsetCount,
                                    pDynamicOffsets);
        trackBindDescriptorSets(commandBuffer,
                                pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE, layout,
                                firstSet, descriptorSetCount, pDescriptorSets, dynamicOffsetCount,
                                pDynamicOffsets);
    }

    VkResult on_vkCreateRenderPass(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                   Boxed<VkDevice> boxed_device, const VkRenderPassCreateInfo* pCreateInfo,
                                   const VkAllocationCallbacks*, VkRenderPass* pRenderPass) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkRenderPassCreateInfo createInfo;
        bool needReformat = false;
        std::lock_guard<std::mutex> lock(mMutex);

        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (deviceInfo->emulateTextureEtc2 || deviceInfo->emulateTextureAstc) {
            for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++) {
                if (deviceInfo->needEmulatedDecompression(pCreateInfo->pAttachments[i].format)) {
                    needReformat = true;
                    break;
                }
            }
        }

        std::vector<VkAttachmentDescription> attachments;
        std::vector<VkSubpassDescription> subpasses;
        // Pointers for subpass attachments to keep them alive until the vkCreateRenderPass call
        std::vector<std::vector<VkAttachmentReference>> inputAttachments;
        std::vector<std::vector<VkAttachmentReference>> colorAttachments;
        std::vector<std::vector<VkAttachmentReference>> resolveAttachments;

        if (needReformat || m_vkEmulation->needsImageLayoutAdjustment()) {
            createInfo = *pCreateInfo;
            attachments.assign(pCreateInfo->pAttachments,
                               pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
            for (auto& attachment : attachments) {
                if (needReformat && deviceInfo->needEmulatedDecompression(attachment.format)) {
                    attachment.format = CompressedImageInfo::getOutputFormat(attachment.format);
                }
                attachment.initialLayout =
                    m_vkEmulation->adjustImageLayout(attachment.initialLayout);
                attachment.finalLayout = m_vkEmulation->adjustImageLayout(attachment.finalLayout);
            }
            createInfo.pAttachments = attachments.data();

            if (m_vkEmulation->needsImageLayoutAdjustment()) {
                subpasses.assign(pCreateInfo->pSubpasses,
                                 pCreateInfo->pSubpasses + pCreateInfo->subpassCount);
                inputAttachments.resize(subpasses.size());
                colorAttachments.resize(subpasses.size());
                resolveAttachments.resize(subpasses.size());

                for (uint32_t i = 0; i < createInfo.subpassCount; i++) {
                    auto& subpass = subpasses[i];
                    if (subpass.pInputAttachments) {
                        inputAttachments[i].assign(
                            subpass.pInputAttachments,
                            subpass.pInputAttachments + subpass.inputAttachmentCount);
                        for (auto& ref : inputAttachments[i]) {
                            ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                        }
                        subpass.pInputAttachments = inputAttachments[i].data();
                    }
                    if (subpass.pColorAttachments) {
                        colorAttachments[i].assign(
                            subpass.pColorAttachments,
                            subpass.pColorAttachments + subpass.colorAttachmentCount);
                        for (auto& ref : colorAttachments[i]) {
                            ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                        }
                        subpass.pColorAttachments = colorAttachments[i].data();
                    }
                    if (subpass.pResolveAttachments) {
                        resolveAttachments[i].assign(
                            subpass.pResolveAttachments,
                            subpass.pResolveAttachments + subpass.colorAttachmentCount);
                        for (auto& ref : resolveAttachments[i]) {
                            ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                        }
                        subpass.pResolveAttachments = resolveAttachments[i].data();
                    }
                }
                createInfo.pSubpasses = subpasses.data();
            }

            pCreateInfo = &createInfo;
        }
        VkResult res = vk->vkCreateRenderPass(device, pCreateInfo, nullptr, pRenderPass);
        if (res != VK_SUCCESS) {
            return res;
        }

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mRenderPassInfo, *pRenderPass);
        auto& renderPassInfo = mRenderPassInfo[*pRenderPass];
        renderPassInfo.device = device;
        if (pCreateInfo->pAttachments) {
            renderPassInfo.attachmentFinalLayouts.reserve(pCreateInfo->attachmentCount);
            for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++) {
                renderPassInfo.attachmentFinalLayouts.push_back(
                    m_vkEmulation->adjustImageLayout(pCreateInfo->pAttachments[i].finalLayout));
            }
        }

        renderPassInfo.boxed = new_boxed_non_dispatchable_VkRenderPass(*pRenderPass);
        *pRenderPass = renderPassInfo.boxed.value();

        return res;
    }

    VkResult on_vkCreateRenderPass2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkRenderPassCreateInfo2* pCreateInfo,
                                    const VkAllocationCallbacks*, VkRenderPass* pRenderPass) {
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkRenderPassCreateInfo2 createInfo;
        std::lock_guard<std::mutex> lock(mMutex);

        std::vector<VkAttachmentDescription2> attachments;
        std::vector<VkSubpassDescription2> subpasses;
        std::vector<std::vector<VkAttachmentReference2>> inputAttachments;
        std::vector<std::vector<VkAttachmentReference2>> colorAttachments;
        std::vector<std::vector<VkAttachmentReference2>> resolveAttachments;

        if (m_vkEmulation->needsImageLayoutAdjustment()) {
            createInfo = *pCreateInfo;
            attachments.assign(pCreateInfo->pAttachments,
                               pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
            for (auto& attachment : attachments) {
                attachment.initialLayout =
                    m_vkEmulation->adjustImageLayout(attachment.initialLayout);
                attachment.finalLayout = m_vkEmulation->adjustImageLayout(attachment.finalLayout);
            }
            createInfo.pAttachments = attachments.data();

            subpasses.assign(pCreateInfo->pSubpasses,
                             pCreateInfo->pSubpasses + pCreateInfo->subpassCount);
            inputAttachments.resize(subpasses.size());
            colorAttachments.resize(subpasses.size());
            resolveAttachments.resize(subpasses.size());

            for (uint32_t i = 0; i < createInfo.subpassCount; i++) {
                auto& subpass = subpasses[i];
                if (subpass.pInputAttachments) {
                    inputAttachments[i].assign(
                        subpass.pInputAttachments,
                        subpass.pInputAttachments + subpass.inputAttachmentCount);
                    for (auto& ref : inputAttachments[i]) {
                        ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                    }
                    subpass.pInputAttachments = inputAttachments[i].data();
                }
                if (subpass.pColorAttachments) {
                    colorAttachments[i].assign(
                        subpass.pColorAttachments,
                        subpass.pColorAttachments + subpass.colorAttachmentCount);
                    for (auto& ref : colorAttachments[i]) {
                        ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                    }
                    subpass.pColorAttachments = colorAttachments[i].data();
                }
                if (subpass.pResolveAttachments) {
                    resolveAttachments[i].assign(
                        subpass.pResolveAttachments,
                        subpass.pResolveAttachments + subpass.colorAttachmentCount);
                    for (auto& ref : resolveAttachments[i]) {
                        ref.layout = m_vkEmulation->adjustImageLayout(ref.layout);
                    }
                    subpass.pResolveAttachments = resolveAttachments[i].data();
                }
            }
            createInfo.pSubpasses = subpasses.data();
            pCreateInfo = &createInfo;
        }

        VkResult res = vk->vkCreateRenderPass2(device, pCreateInfo, nullptr, pRenderPass);
        if (res != VK_SUCCESS) {
            return res;
        }

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mRenderPassInfo, *pRenderPass);
        auto& renderPassInfo = mRenderPassInfo[*pRenderPass];
        renderPassInfo.device = device;
        if (pCreateInfo->pAttachments) {
            renderPassInfo.attachmentFinalLayouts.reserve(pCreateInfo->attachmentCount);
            for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++) {
                renderPassInfo.attachmentFinalLayouts.push_back(
                    m_vkEmulation->adjustImageLayout(pCreateInfo->pAttachments[i].finalLayout));
            }
        }

        renderPassInfo.boxed = new_boxed_non_dispatchable_VkRenderPass(*pRenderPass);
        *pRenderPass = renderPassInfo.boxed.value();

        return res;
    }

    void destroyRenderPassWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                            VkRenderPass renderPass,
                                            RenderPassInfo& renderPassInfo) {
        deviceDispatch->vkDestroyRenderPass(device, renderPass, nullptr);
    }

    void destroyRenderPassLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                 VkRenderPass renderPass) REQUIRES(mMutex) {
        auto renderPassInfoIt = mRenderPassInfo.find(renderPass);
        if (renderPassInfoIt == mRenderPassInfo.end()) return;
        auto& renderPassInfo = renderPassInfoIt->second;

        destroyRenderPassWithExclusiveInfo(device, deviceDispatch, renderPass, renderPassInfo);

        mRenderPassInfo.erase(renderPass);
    }

    void on_vkDestroyRenderPass(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkDevice> boxed_device, VkRenderPass renderPass,
                                const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyRenderPassLocked(device, deviceDispatch, renderPass);
    }

    bool registerRenderPassBeginInfo(VkCommandBuffer commandBuffer,
                                     const VkRenderPassBeginInfo* pRenderPassBegin) {
        if (!pRenderPassBegin) {
            GFXSTREAM_ERROR("pRenderPassBegin is null");
            return false;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            GFXSTREAM_ERROR("VkCommandBuffer=%p not found in mCommandBufferInfo", commandBuffer);
            return false;
        }

        FramebufferInfo* fbInfo =
            gfxstream::base::find(mFramebufferInfo, pRenderPassBegin->framebuffer);
        if (!fbInfo) {
            GFXSTREAM_ERROR("pRenderPassBegin->framebuffer=%p not found in mFbInfo",
                            pRenderPassBegin->framebuffer);
            return false;
        }

        cmdBufferInfo->releasedColorBuffers.insert(fbInfo->attachedColorBuffers.begin(),
                                                   fbInfo->attachedColorBuffers.end());

        RenderPassInfo* rpInfo =
            gfxstream::base::find(mRenderPassInfo, pRenderPassBegin->renderPass);
        const VkRenderPassAttachmentBeginInfo* attachmentBeginInfo = nullptr;
        for (const auto* next =
                 reinterpret_cast<const VkBaseInStructure*>(pRenderPassBegin->pNext);
             next != nullptr; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                attachmentBeginInfo =
                    reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next);
                break;
            }
        }

        if (attachmentBeginInfo && attachmentBeginInfo->pAttachments) {
            for (uint32_t i = 0; i < attachmentBeginInfo->attachmentCount; i++) {
                auto* imageViewInfo =
                    gfxstream::base::find(mImageViewInfo, attachmentBeginInfo->pAttachments[i]);
                if (!imageViewInfo) {
                    continue;
                }
                if (imageViewInfo->boundColorBuffer.has_value()) {
                    cmdBufferInfo->releasedColorBuffers.insert(
                        imageViewInfo->boundColorBuffer.value());
                }
                VkImage image = imageViewInfo->image;
                if (image == VK_NULL_HANDLE) {
                    continue;
                }
                auto* imageInfo = gfxstream::base::find(mImageInfo, image);
                const bool isShadowed =
                    imageInfo &&
                    std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState);
                if (rpInfo && i < rpInfo->attachmentFinalLayouts.size() &&
                    rpInfo->attachmentFinalLayouts[i] != VK_IMAGE_LAYOUT_UNDEFINED) {
                    cmdBufferInfo->imageLayouts[image] = rpInfo->attachmentFinalLayouts[i];
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::OptimalLayout(
                            image, rpInfo->attachmentFinalLayouts[i]));
                }
                if (isShadowed) {
                    cmdBufferInfo->renderedShadowImages.insert(image);
                    cmdBufferInfo->flushedShadowImages.erase(image);
                }
            }
        } else {
            for (size_t i = 0; i < fbInfo->attachedImages.size(); i++) {
                VkImage image = fbInfo->attachedImages[i];
                if (image == VK_NULL_HANDLE) {
                    continue;
                }
                auto* imageInfo = gfxstream::base::find(mImageInfo, image);
                const bool isShadowed =
                    imageInfo &&
                    std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState);
                if (rpInfo && i < rpInfo->attachmentFinalLayouts.size() &&
                    rpInfo->attachmentFinalLayouts[i] != VK_IMAGE_LAYOUT_UNDEFINED) {
                    cmdBufferInfo->imageLayouts[image] = rpInfo->attachmentFinalLayouts[i];
                    cmdBufferInfo->shadowSyncEvents.push_back(
                        CommandBufferInfo::ShadowSyncEvent::OptimalLayout(
                            image, rpInfo->attachmentFinalLayouts[i]));
                }
                if (isShadowed) {
                    cmdBufferInfo->renderedShadowImages.insert(image);
                    cmdBufferInfo->flushedShadowImages.erase(image);
                }
            }
        }
        return true;
    }

    void on_vkCmdBeginRenderPass(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkCommandBuffer> boxed_commandBuffer,
                                 const VkRenderPassBeginInfo* pRenderPassBegin,
                                 VkSubpassContents contents) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        if (registerRenderPassBeginInfo(commandBuffer, pRenderPassBegin)) {
            vk->vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
        }
    }

    void on_vkCmdBeginRenderPass2(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkCommandBuffer> boxed_commandBuffer,
                                  const VkRenderPassBeginInfo* pRenderPassBegin,
                                  const VkSubpassBeginInfo* pSubpassBeginInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        if (registerRenderPassBeginInfo(commandBuffer, pRenderPassBegin)) {
            vk->vkCmdBeginRenderPass2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
        }
    }

    void on_vkCmdBeginRenderPass2KHR(gfxstream::base::BumpPool* pool,
                                     VkSnapshotApiCallHandle apiCallHandle,
                                     Boxed<VkCommandBuffer> boxed_commandBuffer,
                                     const VkRenderPassBeginInfo* pRenderPassBegin,
                                     const VkSubpassBeginInfo* pSubpassBeginInfo) {
        on_vkCmdBeginRenderPass2(pool, apiCallHandle, boxed_commandBuffer, pRenderPassBegin,
                                 pSubpassBeginInfo);
    }

    void registerRenderingImageViewLocked(CommandBufferInfo* cmdBufferInfo, VkImageView imageView,
                                          VkImageLayout imageLayout) REQUIRES(mMutex) {
        if (imageView == VK_NULL_HANDLE) {
            return;
        }
        auto* imageViewInfo = gfxstream::base::find(mImageViewInfo, imageView);
        if (!imageViewInfo) {
            return;
        }
        if (imageViewInfo->boundColorBuffer.has_value()) {
            cmdBufferInfo->releasedColorBuffers.insert(imageViewInfo->boundColorBuffer.value());
        }
        VkImage image = imageViewInfo->image;
        if (image == VK_NULL_HANDLE) {
            return;
        }
        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        const bool isShadowed =
            imageInfo &&
            std::holds_alternative<ImageInfo::ShadowedImageMemory>(imageInfo->memoryState);
        if (imageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
            const VkImageLayout adjustedLayout = m_vkEmulation->adjustImageLayout(imageLayout);
            cmdBufferInfo->imageLayouts[image] = adjustedLayout;
            cmdBufferInfo->shadowSyncEvents.push_back(
                CommandBufferInfo::ShadowSyncEvent::OptimalLayout(image, adjustedLayout));
        }
        if (isShadowed) {
            cmdBufferInfo->renderedShadowImages.insert(image);
            cmdBufferInfo->flushedShadowImages.erase(image);
        }
    }

    void registerRenderingAttachmentLocked(CommandBufferInfo* cmdBufferInfo,
                                           const VkRenderingAttachmentInfo* attachment)
        REQUIRES(mMutex) {
        if (!attachment) {
            return;
        }
        registerRenderingImageViewLocked(cmdBufferInfo, attachment->imageView,
                                         attachment->imageLayout);
        if (attachment->resolveMode != VK_RESOLVE_MODE_NONE) {
            registerRenderingImageViewLocked(cmdBufferInfo, attachment->resolveImageView,
                                             attachment->resolveImageLayout);
        }
    }

    bool registerRenderingInfo(VkCommandBuffer commandBuffer,
                               const VkRenderingInfo* pRenderingInfo) {
        if (!pRenderingInfo) {
            GFXSTREAM_ERROR("pRenderingInfo is null");
            return false;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        CommandBufferInfo* cmdBufferInfo = gfxstream::base::find(mCommandBufferInfo, commandBuffer);
        if (!cmdBufferInfo) {
            GFXSTREAM_ERROR("VkCommandBuffer=%p not found in mCommandBufferInfo", commandBuffer);
            return false;
        }

        if (pRenderingInfo->pColorAttachments) {
            for (uint32_t i = 0; i < pRenderingInfo->colorAttachmentCount; ++i) {
                registerRenderingAttachmentLocked(cmdBufferInfo,
                                                  &pRenderingInfo->pColorAttachments[i]);
            }
        }
        registerRenderingAttachmentLocked(cmdBufferInfo, pRenderingInfo->pDepthAttachment);
        registerRenderingAttachmentLocked(cmdBufferInfo, pRenderingInfo->pStencilAttachment);
        return true;
    }

    void on_vkCmdBeginRendering(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                Boxed<VkCommandBuffer> boxed_commandBuffer,
                                const VkRenderingInfo* pRenderingInfo) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        if (registerRenderingInfo(commandBuffer, pRenderingInfo)) {
            if (vk->vkCmdBeginRendering) {
                vk->vkCmdBeginRendering(commandBuffer, pRenderingInfo);
            } else if (vk->vkCmdBeginRenderingKHR) {
                vk->vkCmdBeginRenderingKHR(commandBuffer, pRenderingInfo);
            } else {
                GFXSTREAM_FATAL("%s: function implementation cannot be found!", __func__);
            }
        }
    }

    void on_vkCmdBeginRenderingKHR(gfxstream::base::BumpPool* pool,
                                   VkSnapshotApiCallHandle apiCallHandle,
                                   Boxed<VkCommandBuffer> boxed_commandBuffer,
                                   const VkRenderingInfo* pRenderingInfo) {
        on_vkCmdBeginRendering(pool, apiCallHandle, boxed_commandBuffer, pRenderingInfo);
    }

    void on_vkCmdCopyQueryPoolResults(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                      Boxed<VkCommandBuffer> boxed_commandBuffer, VkQueryPool queryPool,
                                      uint32_t firstQuery, uint32_t queryCount, VkBuffer dstBuffer,
                                      VkDeviceSize dstOffset, VkDeviceSize stride,
                                      VkQueryResultFlags flags) {
        auto commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        auto vk = dispatch_VkCommandBuffer(boxed_commandBuffer);

        {
            std::lock_guard<std::mutex> lock(mMutex);

            if (queryCount == 1 && stride == 0) {
                // Some drivers don't seem to handle stride==0 very well.
                // In fact, the spec does not say what should happen with stride==0.
                // So we just use the largest stride possible.
                // dstOffset is guest-controlled; look the buffer up without inserting a default
                // entry and avoid an unsigned underflow if it points past the end of the buffer.
                auto* dstBufferInfo = gfxstream::base::find(mBufferInfo, dstBuffer);
                if (dstBufferInfo && dstOffset <= dstBufferInfo->size) {
                    stride = dstBufferInfo->size - dstOffset;
                }
            }
        }

        vk->vkCmdCopyQueryPoolResults(commandBuffer, queryPool, firstQuery, queryCount, dstBuffer,
                                      dstOffset, stride, flags);
    }

    VkResult on_vkSetEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                           Boxed<VkDevice> boxed_device, VkEvent event) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);
        VkResult result = deviceDispatch->vkSetEvent(device, event);
        if (result != VK_SUCCESS) {
            return result;
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto eventInfoIt = mEventInfo.find(event);
            if (eventInfoIt != mEventInfo.end()) {
                auto& eventInfo = eventInfoIt->second;
                eventInfo.isSignaled = true;
                eventInfo.isFromHost = true;
            }
        }
        return result;
    }

    VkResult on_vkResetEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                             Boxed<VkDevice> boxed_device, VkEvent event) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);
        VkResult result = deviceDispatch->vkResetEvent(device, event);
        if (result != VK_SUCCESS) {
            return result;
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto eventInfoIt = mEventInfo.find(event);
            if (eventInfoIt != mEventInfo.end()) {
                auto& eventInfo = eventInfoIt->second;
                eventInfo.isSignaled = false;
                eventInfo.isFromHost = false;
                eventInfo.boxed_queue = Boxed<VkQueue>();
            }
        }
        return result;
    }

    VkResult on_vkCreateEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                              Boxed<VkDevice> boxed_device, const VkEventCreateInfo* pCreateInfo,
                              const VkAllocationCallbacks*, VkEvent* pEvent) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);
        VkResult result = deviceDispatch->vkCreateEvent(device, pCreateInfo, nullptr, pEvent);
        if (result != VK_SUCCESS) {
            return result;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mEventInfo, *pEvent);
        auto& eventInfo = mEventInfo[*pEvent];
        eventInfo.device = device;
        eventInfo.boxed = new_boxed_non_dispatchable_VkEvent(*pEvent);
        *pEvent = eventInfo.boxed.value();
        return result;
    }

    void on_vkDestroyEvent(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                           Boxed<VkDevice> boxed_device, VkEvent event, const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyEventLocked(device, deviceDispatch, event);
    }

    void destroyEventLocked(VkDevice device, VulkanDispatch* deviceDispatch, VkEvent event)
        REQUIRES(mMutex) {
        auto eventInfoIt = mEventInfo.find(event);
        if (eventInfoIt == mEventInfo.end()) return;
        auto& eventInfo = eventInfoIt->second;

        destroyEventWithExclusiveInfo(device, deviceDispatch, event, eventInfo);

        mEventInfo.erase(event);
    }

    VkResult on_vkCreateQueryPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkDevice> boxed_device,
                                  const VkQueryPoolCreateInfo* pCreateInfo,
                                  const VkAllocationCallbacks*, VkQueryPool* pQueryPool) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result =
            deviceDispatch->vkCreateQueryPool(device, pCreateInfo, nullptr, pQueryPool);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mQueryPoolInfo, *pQueryPool);
        auto& queryPoolInfo = mQueryPoolInfo[*pQueryPool];
        queryPoolInfo.device = device;
        queryPoolInfo.boxed = new_boxed_non_dispatchable_VkQueryPool(*pQueryPool);
        *pQueryPool = queryPoolInfo.boxed.value();

        return result;
    }

    void destroyQueryPoolLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                VkQueryPool queryPool) REQUIRES(mMutex) {
        auto queryPoolInfoIt = mQueryPoolInfo.find(queryPool);
        if (queryPoolInfoIt == mQueryPoolInfo.end()) return;
        auto& queryPoolInfo = queryPoolInfoIt->second;
        if (queryPoolInfo.device != device) {
            GFXSTREAM_ERROR(
                "%s: refusing to destroy VkQueryPool:%p owned by VkDevice:%p through "
                "mismatched VkDevice:%p",
                __func__, queryPool, queryPoolInfo.device, device);
            return;
        }

        destroyQueryPoolWithExclusiveInfo(device, deviceDispatch, queryPool, queryPoolInfo);

        mQueryPoolInfo.erase(queryPoolInfoIt);
    }

    void on_vkDestroyQueryPool(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                               Boxed<VkDevice> boxed_device, VkQueryPool queryPool,
                               const VkAllocationCallbacks*) {
        if (queryPool == VK_NULL_HANDLE) return;
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyQueryPoolLocked(device, deviceDispatch, queryPool);
    }

    VkResult on_vkCreateFramebuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                    Boxed<VkDevice> boxed_device,
                                    const VkFramebufferCreateInfo* pCreateInfo,
                                    const VkAllocationCallbacks*, VkFramebuffer* pFramebuffer) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        VkResult result =
            deviceDispatch->vkCreateFramebuffer(device, pCreateInfo, nullptr, pFramebuffer);
        if (result != VK_SUCCESS) {
            return result;
        }

        std::lock_guard<std::mutex> lock(mMutex);

        VALIDATE_NEW_HANDLE_INFO_ENTRY(mFramebufferInfo, *pFramebuffer);
        auto& framebufferInfo = mFramebufferInfo[*pFramebuffer];
        framebufferInfo.device = device;

        if ((pCreateInfo->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) == 0 &&
            pCreateInfo->pAttachments) {
            // b/327522469
            // Track the Colorbuffers that would be written to.
            // It might be better to check for VK_QUEUE_FAMILY_EXTERNAL in pipeline barrier.
            // But the guest does not always add it to pipeline barrier.
            framebufferInfo.attachedImages.reserve(pCreateInfo->attachmentCount);
            for (uint32_t i = 0; i < pCreateInfo->attachmentCount; i++) {
                auto* imageViewInfo = gfxstream::base::find(mImageViewInfo, pCreateInfo->pAttachments[i]);
                if (!imageViewInfo) {
                    framebufferInfo.attachedImages.push_back(VK_NULL_HANDLE);
                    continue;
                }
                framebufferInfo.attachedImages.push_back(imageViewInfo->image);
                if (imageViewInfo->boundColorBuffer.has_value()) {
                    framebufferInfo.attachedColorBuffers.push_back(
                        imageViewInfo->boundColorBuffer.value());
                }
            }
        }

        framebufferInfo.boxed = new_boxed_non_dispatchable_VkFramebuffer(*pFramebuffer);
        *pFramebuffer = framebufferInfo.boxed.value();

        return result;
    }

    void destroyFramebufferWithExclusiveInfo(VkDevice device, VulkanDispatch* deviceDispatch,
                                             VkFramebuffer framebuffer,
                                             FramebufferInfo& framebufferInfo) {
        deviceDispatch->vkDestroyFramebuffer(device, framebuffer, nullptr);
    }

    void destroyFramebufferLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                  VkFramebuffer framebuffer) REQUIRES(mMutex) {
        auto framebufferInfoIt = mFramebufferInfo.find(framebuffer);
        if (framebufferInfoIt == mFramebufferInfo.end()) return;
        auto& framebufferInfo = framebufferInfoIt->second;

        destroyFramebufferWithExclusiveInfo(device, deviceDispatch, framebuffer, framebufferInfo);

        mFramebufferInfo.erase(framebuffer);
    }

    void on_vkDestroyFramebuffer(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                 Boxed<VkDevice> boxed_device, VkFramebuffer framebuffer,
                                 const VkAllocationCallbacks*) {
        auto device = unbox_VkDevice(boxed_device);
        auto deviceDispatch = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroyFramebufferLocked(device, deviceDispatch, framebuffer);
    }

    VkResult on_vkQueueBindSparse(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkQueue> boxed_queue, uint32_t bindInfoCount,
                                  const VkBindSparseInfo* pBindInfo, VkFence fence) {
        (void)pool;
        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        std::shared_ptr<std::mutex> queueMutex;
        bool sharedQueue = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* queueInfo = gfxstream::base::find(mQueueInfo, queue);
            if (!queueInfo || !queueInfo->queueMutex) {
                GFXSTREAM_ERROR("vkQueueBindSparse cannot find queue info for %p", queue);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            queueMutex = queueInfo->queueMutex;
            sharedQueue = queueInfo->usingSharedPhysicalQueue;
        }

        VkResult res = VK_SUCCESS;
        {
            std::lock_guard<std::mutex> queueLock(*queueMutex);
            res = vk->vkQueueBindSparse(queue, bindInfoCount, pBindInfo, fence);
        }

        if (res == VK_SUCCESS && fence != VK_NULL_HANDLE) {
            std::lock_guard<std::mutex> lock(mMutex);
            if (auto* fenceInfo = gfxstream::base::find(mFenceInfo, fence)) {
                fenceInfo->setState(FenceInfo::State::kWaitable);
            }
        }

        if (res == VK_SUCCESS && (sharedQueue || getFeatures().VulkanVirtualQueue.enabled()) &&
            pBindInfo) {
            std::vector<std::pair<VkSemaphore, uint64_t>> signaledSemaphores;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                for (uint32_t i = 0; i < bindInfoCount; ++i) {
                    if (!pBindInfo[i].pSignalSemaphores) {
                        continue;
                    }
                    const auto* tsSi = vk_find_struct<VkTimelineSemaphoreSubmitInfo>(pBindInfo + i);
                    for (uint32_t j = 0; j < pBindInfo[i].signalSemaphoreCount; ++j) {
                        VkSemaphore sem = pBindInfo[i].pSignalSemaphores[j];
                        auto* semInfo = gfxstream::base::find(mSemaphoreInfo, sem);
                        if (!semInfo) {
                            continue;
                        }
                        if (semInfo->isTimelineSemaphore) {
                            if (tsSi && tsSi->pSignalSemaphoreValues &&
                                j < tsSi->signalSemaphoreValueCount) {
                                signaledSemaphores.emplace_back(sem,
                                                                tsSi->pSignalSemaphoreValues[j]);
                            }
                        } else {
                            // Binary semaphores use signal value 1 to match dispatchVkQueueSubmit /
                            // safeToSubmit tracking on shared virtual queues.
                            signaledSemaphores.emplace_back(sem, 1);
                        }
                    }
                }
            }
            for (const auto& [sem, val] : signaledSemaphores) {
                VkResult notifyRes = onSemaphoreSignalledOnSharedQueue(vk, sem, val);
                if (notifyRes != VK_SUCCESS) {
                    return notifyRes;
                }
            }
        }

        return res;
    }

    VkResult on_vkQueuePresentKHR(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                  Boxed<VkQueue> boxed_queue, const VkPresentInfoKHR* pPresentInfo) {
        // Note that on Android guests, this call will actually be handled
        // with vkQueueSignalReleaseImageANDROID
        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        if (snapshotsEnabled()) {
            std::lock_guard<std::mutex> lock(mMutex);
            for (uint32_t j = 0; j < pPresentInfo->waitSemaphoreCount; j++) {
                auto unboxed_semaphore = pPresentInfo->pWaitSemaphores[j];
                auto semaphoreInfoIt = mSemaphoreInfo.find(unboxed_semaphore);
                if (semaphoreInfoIt == mSemaphoreInfo.end()) {
                    GFXSTREAM_ERROR("Failed to find VkSemaphore:%p", unboxed_semaphore);
                    return VK_ERROR_VALIDATION_FAILED_EXT;
                }
                auto& semaphoreInfo = semaphoreInfoIt->second;
                if (semaphoreInfo.isTimelineSemaphore) {
                    // timeline semaphore is not handled yet
                    continue;
                }
                semaphoreInfo.onQueueSubmissionWait();
            }
        }

        return vk->vkQueuePresentKHR(queue, pPresentInfo);
    }

    void on_vkGetLinearImageLayoutGOOGLE(gfxstream::base::BumpPool* pool,
                                         VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> boxed_device,
                                         VkFormat format, VkDeviceSize* pOffset,
                                         VkDeviceSize* pRowPitchAlignment) {
        VkDeviceSize offset = 0u;
        VkDeviceSize rowPitchAlignment = UINT_MAX;

        bool needToPopulate = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto it = mPerFormatLinearImageProperties.find(format);
            if (it == mPerFormatLinearImageProperties.end()) {
                needToPopulate = true;
            } else {
                const auto& properties = it->second;
                offset = properties.offset;
                rowPitchAlignment = properties.rowPitchAlignment;
            }
        }

        if (needToPopulate) {
            for (uint32_t width = 64; width <= 256; width++) {
                LinearImageCreateInfo linearImageCreateInfo = {
                    .extent =
                        {
                            .width = width,
                            .height = 64,
                            .depth = 1,
                        },
                    .format = format,
                    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                };

                VkDeviceSize currOffset = 0u;
                VkDeviceSize currRowPitchAlignment = UINT_MAX;

                VkImageCreateInfo defaultVkImageCreateInfo = linearImageCreateInfo.toDefaultVk();
                on_vkGetLinearImageLayout2GOOGLE(pool, apiCallHandle, boxed_device,
                                                 &defaultVkImageCreateInfo, &currOffset,
                                                 &currRowPitchAlignment);

                offset = currOffset;
                rowPitchAlignment = std::min(currRowPitchAlignment, rowPitchAlignment);
            }

            std::lock_guard<std::mutex> lock(mMutex);

            mPerFormatLinearImageProperties[format] = LinearImageProperties{
                .offset = offset,
                .rowPitchAlignment = rowPitchAlignment,
            };
        }

        if (pOffset) {
            *pOffset = offset;
        }
        if (pRowPitchAlignment) {
            *pRowPitchAlignment = rowPitchAlignment;
        }
    }

    void on_vkGetLinearImageLayout2GOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                          Boxed<VkDevice> boxed_device,
                                          const VkImageCreateInfo* pCreateInfo,
                                          VkDeviceSize* pOffset, VkDeviceSize* pRowPitchAlignment)
        EXCLUDES(mMutex) {
        VkDeviceSize offset = 0u;
        VkDeviceSize rowPitchAlignment = UINT_MAX;

        LinearImageCreateInfo linearImageCreateInfo = {
            .extent = pCreateInfo->extent,
            .format = pCreateInfo->format,
            .usage = pCreateInfo->usage,
        };

        bool needToPopulate = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto it = mLinearImageProperties.find(linearImageCreateInfo);
            if (it == mLinearImageProperties.end()) {
                needToPopulate = true;
            } else {
                const auto& properties = it->second;
                offset = properties.offset;
                rowPitchAlignment = properties.rowPitchAlignment;
            }
        }

        if (needToPopulate) {
            auto device = unbox_VkDevice(boxed_device);
            auto vk = dispatch_VkDevice(boxed_device);

            VkImageSubresource subresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .arrayLayer = 0,
            };

            VkImage image;
            VkSubresourceLayout subresourceLayout;

            VkImageCreateInfo defaultVkImageCreateInfo = linearImageCreateInfo.toDefaultVk();
            VkResult result = vk->vkCreateImage(device, &defaultVkImageCreateInfo, nullptr, &image);
            if (result != VK_SUCCESS) {
                GFXSTREAM_INFO("vkCreateImage failed. size: (%u x %u) result: %d",
                               linearImageCreateInfo.extent.width,
                               linearImageCreateInfo.extent.height, result);
                return;
            }
            vk->vkGetImageSubresourceLayout(device, image, &subresource, &subresourceLayout);
            vk->vkDestroyImage(device, image, nullptr);

            offset = subresourceLayout.offset;
            uint64_t rowPitch = subresourceLayout.rowPitch;
            rowPitchAlignment = rowPitch & (~rowPitch + 1);

            std::lock_guard<std::mutex> lock(mMutex);

            mLinearImageProperties[linearImageCreateInfo] = {
                .offset = offset,
                .rowPitchAlignment = rowPitchAlignment,
            };
        }

        if (pOffset != nullptr) {
            *pOffset = offset;
        }
        if (pRowPitchAlignment != nullptr) {
            *pRowPitchAlignment = rowPitchAlignment;
        }
    }

#include "vk_sub_decoder.cpp"

    void on_vkQueueFlushCommandsGOOGLE(gfxstream::base::BumpPool* pool,
                                       VkSnapshotApiCallHandle apiCallHandle, Boxed<VkQueue> queue,
                                       Boxed<VkCommandBuffer> boxed_commandBuffer, VkDeviceSize dataSize,
                                       const void* pData, const VkDecoderContext& context) {
        (void)queue;

        VkCommandBuffer commandBuffer = unbox_VkCommandBuffer(boxed_commandBuffer);
        VulkanDispatch* vk = dispatch_VkCommandBuffer(boxed_commandBuffer);
        VulkanMemReadingStream* readStream = readstream_VkCommandBuffer(boxed_commandBuffer);
        subDecode(readStream, vk, apiCallHandle, boxed_commandBuffer.value(), commandBuffer, dataSize,
                  pData, context);
    }

    void on_vkQueueFlushCommandsFromAuxMemoryGOOGLE(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle, Boxed<VkQueue> queue,
                                                    VkCommandBuffer commandBuffer,
                                                    VkDeviceMemory deviceMemory,
                                                    VkDeviceSize dataOffset, VkDeviceSize dataSize,
                                                    const VkDecoderContext& context) {
        // TODO : implement
    }
    VkDescriptorSet getOrAllocateDescriptorSetFromPoolAndIdLocked(
        VulkanDispatch* vk, VkDevice device, VkDescriptorPool pool, VkDescriptorSetLayout setLayout,
        uint64_t poolId, uint32_t pendingAlloc, bool* didAlloc) REQUIRES(mMutex) {
        auto* poolInfo = gfxstream::base::find(mDescriptorPoolInfo, pool);
        if (!poolInfo) {
            GFXSTREAM_ERROR("VkDescriptorPool:%p not found.", pool);
            *didAlloc = false;
            return VK_NULL_HANDLE;
        }

        const Boxed<VkDescriptorSet> boxedPoolId = Boxed<VkDescriptorSet>::fromRaw(poolId);
        const std::optional<UnboxedHandle> underlying =
            sBoxedHandleManager.getUnderlying(boxedPoolId);
        if (!underlying.has_value()) {
            GFXSTREAM_ERROR("Invalid descriptor set poolId 0x%" PRIx64 " for VkDescriptorPool:%p",
                            poolId, pool);
            *didAlloc = false;
            return VK_NULL_HANDLE;
        }

        if (!pendingAlloc) {
            *didAlloc = false;
            if (*underlying != kNullUnboxedHandle) {
                return fromUnboxedHandle<VkDescriptorSet>(*underlying);
            }
            GFXSTREAM_ERROR("VkDescriptorPool:%p wanted to get set with id 0x%" PRIx64, pool,
                            poolId);
            return VK_NULL_HANDLE;
        }

        if (*underlying != kNullUnboxedHandle) {
            VkDescriptorSet oldSet = fromUnboxedHandle<VkDescriptorSet>(*underlying);
            auto* oldSetInfo = gfxstream::base::find(mDescriptorSetInfo, oldSet);
            if (oldSetInfo) {
                removeDescriptorSetAllocationLocked(*poolInfo, oldSetInfo->bindings);
                poolInfo->allocatedSetsUnboxedToBoxed.erase(oldSet);
                mDescriptorSetInfo.erase(oldSet);
            }
            vk->vkFreeDescriptorSets(device, pool, 1, &oldSet);
            set_boxed(boxedPoolId, VK_NULL_HANDLE);
        }

        uint32_t fallbackVarCount = 0;
        const uint32_t* pVarCount = nullptr;
        VkDescriptorSetVariableDescriptorCountAllocateInfo varAi = {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
            nullptr,
            1,
            &fallbackVarCount,
        };
        if (auto* layoutInfo = gfxstream::base::find(mDescriptorSetLayoutInfo, setLayout)) {
            for (size_t i = 0; i < layoutInfo->bindings.size(); ++i) {
                if (i < layoutInfo->bindingFlags.size() &&
                    (layoutInfo->bindingFlags[i] &
                     VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)) {
                    VkDescriptorType varType = layoutInfo->bindings[i].descriptorType;
                    uint32_t fixedSameType = 0;
                    for (size_t j = 0; j < layoutInfo->bindings.size(); ++j) {
                        if (j != i && layoutInfo->bindings[j].descriptorType == varType) {
                            fixedSameType += layoutInfo->bindings[j].descriptorCount;
                        }
                    }
                    uint32_t maxAvail = 0;
                    for (const auto& p : poolInfo->pools) {
                        if (p.type == varType && p.descriptorCount > p.used) {
                            maxAvail = std::max(maxAvail, p.descriptorCount - p.used);
                        }
                    }
                    uint32_t availForVar = maxAvail > fixedSameType ? maxAvail - fixedSameType : 0;
                    fallbackVarCount =
                        std::min(layoutInfo->bindings[i].descriptorCount, availForVar);
                    pVarCount = &fallbackVarCount;
                    break;
                }
            }
        }

        VkDescriptorSet allocedSet = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsAi = {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            pVarCount ? &varAi : nullptr,
            pool,
            1,
            &setLayout,
        };
        VkResult allocRes = vk->vkAllocateDescriptorSets(device, &dsAi, &allocedSet);
        if (allocRes != VK_SUCCESS || allocedSet == VK_NULL_HANDLE) {
            GFXSTREAM_ERROR("Failed to allocate descriptor set for poolId 0x%" PRIx64 ": %d",
                            poolId, allocRes);
            set_boxed(boxedPoolId, VK_NULL_HANDLE);
            *didAlloc = false;
            return VK_NULL_HANDLE;
        }
        set_boxed(boxedPoolId, allocedSet);
        initDescriptorSetInfoLocked(device, pool, setLayout, boxedPoolId, allocedSet, pVarCount);
        *didAlloc = true;
        return allocedSet;
    }

    void on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, Boxed<VkQueue> boxed_queue,
        uint32_t descriptorPoolCount, const VkDescriptorPool* pDescriptorPools,
        uint32_t descriptorSetCount, const VkDescriptorSetLayout* pDescriptorSetLayouts,
        const uint64_t* pDescriptorSetPoolIds, const uint32_t* pDescriptorSetWhichPool,
        const uint32_t* pDescriptorSetPendingAllocation,
        const uint32_t* pDescriptorWriteStartingIndices, uint32_t pendingDescriptorWriteCount,
        const VkWriteDescriptorSet* pPendingDescriptorWrites) {
        std::lock_guard<std::mutex> lock(mMutex);

        VkDevice device = VK_NULL_HANDLE;

        auto queue = unbox_VkQueue(boxed_queue);
        auto vk = dispatch_VkQueue(boxed_queue);

        auto* queueInfo = gfxstream::base::find(mQueueInfo, queue);
        if (queueInfo) {
            device = queueInfo->device;
        } else {
            GFXSTREAM_FATAL("VkQueue:%p (boxed-VkQueue:%p) with no device registered.",
                            queue, boxed_queue.value());
        }
        on_vkQueueCommitDescriptorSetUpdatesGOOGLELocked(
            pool, apiCallHandle, vk, device, descriptorPoolCount, pDescriptorPools,
            descriptorSetCount, pDescriptorSetLayouts, pDescriptorSetPoolIds,
            pDescriptorSetWhichPool, pDescriptorSetPendingAllocation,
            pDescriptorWriteStartingIndices, pendingDescriptorWriteCount, pPendingDescriptorWrites);
    }

    void on_vkQueueCommitDescriptorSetUpdatesGOOGLELocked(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VulkanDispatch* vk,
        VkDevice device, uint32_t descriptorPoolCount, const VkDescriptorPool* pDescriptorPools,
        uint32_t descriptorSetCount, const VkDescriptorSetLayout* pDescriptorSetLayouts,
        const uint64_t* pDescriptorSetPoolIds, const uint32_t* pDescriptorSetWhichPool,
        const uint32_t* pDescriptorSetPendingAllocation,
        const uint32_t* pDescriptorWriteStartingIndices, uint32_t pendingDescriptorWriteCount,
        const VkWriteDescriptorSet* pPendingDescriptorWrites, bool needToUnboxDescriptorSet = false)
        REQUIRES(mMutex) {
        std::vector<VkDescriptorSet> setsToUpdate(descriptorSetCount, nullptr);

        bool didAlloc = false;

        for (uint32_t i = 0; i < descriptorSetCount; ++i) {
            uint64_t poolId = pDescriptorSetPoolIds[i];

            uint32_t whichPool = pDescriptorSetWhichPool[i];
            if (whichPool >= descriptorPoolCount) {
                GFXSTREAM_ERROR("Invalid descriptor pool index: %" PRIu32, whichPool);
                return;
            }

            uint32_t pendingAlloc = pDescriptorSetPendingAllocation[i];
            bool didAllocThisTime = false;
            setsToUpdate[i] = getOrAllocateDescriptorSetFromPoolAndIdLocked(
                vk, device, pDescriptorPools[whichPool], pDescriptorSetLayouts[i], poolId,
                pendingAlloc, &didAllocThisTime);
            if (setsToUpdate[i] == VK_NULL_HANDLE) {
                return;
            }

            if (didAllocThisTime) didAlloc = true;
        }

        if (didAlloc || needToUnboxDescriptorSet) {
            std::vector<VkWriteDescriptorSet> writeDescriptorSetsForHostDriver(
                pendingDescriptorWriteCount);
            memcpy(writeDescriptorSetsForHostDriver.data(), pPendingDescriptorWrites,
                   pendingDescriptorWriteCount * sizeof(VkWriteDescriptorSet));

            for (uint32_t i = 0; i < descriptorSetCount; ++i) {
                uint32_t writeStartIndex = pDescriptorWriteStartingIndices[i];
                if (writeStartIndex > pendingDescriptorWriteCount) {
                    GFXSTREAM_ERROR("Invalid descriptor write index %" PRIu32, writeStartIndex);
                    return;
                }

                uint32_t writeEndIndex;
                if (i == descriptorSetCount - 1) {
                    writeEndIndex = pendingDescriptorWriteCount;
                } else {
                    writeEndIndex = pDescriptorWriteStartingIndices[i + 1];
                }
                if (writeEndIndex > pendingDescriptorWriteCount) {
                    GFXSTREAM_ERROR("Invalid descriptor write index %" PRIu32, writeEndIndex);
                    return;
                }

                for (uint32_t j = writeStartIndex; j < writeEndIndex; ++j) {
                    writeDescriptorSetsForHostDriver[j].dstSet = setsToUpdate[i];
                }
            }
            this->on_vkUpdateDescriptorSetsImpl(
                pool, apiCallHandle, vk, device, (uint32_t)writeDescriptorSetsForHostDriver.size(),
                writeDescriptorSetsForHostDriver.data(), 0, nullptr);
        } else {
            this->on_vkUpdateDescriptorSetsImpl(pool, apiCallHandle, vk, device,
                                                pendingDescriptorWriteCount,
                                                pPendingDescriptorWrites, 0, nullptr);
        }
    }

    void on_vkCollectDescriptorPoolIdsGOOGLE(gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle,
                                             Boxed<VkDevice> device, VkDescriptorPool descriptorPool,
                                             uint32_t* pPoolIdCount, uint64_t* pPoolIds) {


        std::lock_guard<std::mutex> lock(mMutex);

        auto it = mDescriptorPoolInfo.find(descriptorPool);
        if (it == mDescriptorPoolInfo.end()) {
            GFXSTREAM_ERROR("Failed to find VkDescriptorPool:%p", descriptorPool);
            if (pPoolIdCount) {
                *pPoolIdCount = 0;
            }
            return;
        }
        DescriptorPoolInfo& info = it->second;

        const uint32_t requestedCount = pPoolIdCount ? *pPoolIdCount : 0;
        const uint32_t availableCount = static_cast<uint32_t>(info.preallocatedBoxedSets.size());

        if (pPoolIdCount) {
            if (pPoolIds) {
                const uint32_t writtenCount = std::min(requestedCount, availableCount);
                for (uint32_t i = 0; i < writtenCount; ++i) {
                    pPoolIds[i] = info.preallocatedBoxedSets[i].toRaw();
                }
                *pPoolIdCount = writtenCount;
            } else {
                *pPoolIdCount = availableCount;
            }
        }
    }

    VkResult on_vkCreateSamplerYcbcrConversion(
        gfxstream::base::BumpPool*, VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
        const VkSamplerYcbcrConversionCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
        VkSamplerYcbcrConversion* pYcbcrConversion) {
        if (m_vkEmulation->isYcbcrEmulationEnabled() &&
            !m_vkEmulation->supportsSamplerYcbcrConversion()) {
            *pYcbcrConversion = new_boxed_non_dispatchable_VkSamplerYcbcrConversion(
                                    (VkSamplerYcbcrConversion)((uintptr_t)0xffff0000ull))
                                    .value();
            return VK_SUCCESS;
        }

        if (pCreateInfo->pNext == nullptr && pCreateInfo->format == VK_FORMAT_UNDEFINED) {
            // At this point we should have removed any external format structures on pNext for this
            // call, and the format must be valid. Creating conversion objects with invalid formats
            // might succeed on the driver call, but will cause crashes when used in descriptor set
            // layouts.
            // VUID-VkSamplerYcbcrConversionCreateInfo-format-04061 If an external format
            // conversion is not being created, format must represent unsigned normalized values
            // (i.e. the format must be a UNORM format)
            GFXSTREAM_ERROR("%s: Invalid format provided: %s", __func__,
                            string_VkFormat(pCreateInfo->format));
            return VK_ERROR_VALIDATION_FAILED_EXT;
        }

        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);
        VkResult res =
            vk->vkCreateSamplerYcbcrConversion(device, pCreateInfo, nullptr, pYcbcrConversion);
        if (res != VK_SUCCESS) {
            return res;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        VALIDATE_NEW_HANDLE_INFO_ENTRY(mSamplerYcbcrConversionInfo, *pYcbcrConversion);
        auto& ycbcrConversionInfo = mSamplerYcbcrConversionInfo[*pYcbcrConversion];
        ycbcrConversionInfo.device = device;

        ycbcrConversionInfo.boxed =
            new_boxed_non_dispatchable_VkSamplerYcbcrConversion(*pYcbcrConversion);
        *pYcbcrConversion = ycbcrConversionInfo.boxed.value();
        return VK_SUCCESS;
    }

    void destroySamplerYcbcrConversionWithExclusiveInfo(VkDevice device,
                                                        VulkanDispatch* deviceDispatch,
                                                        VkSamplerYcbcrConversion ycbcrConversion,
                                                        SamplerYcbcrConversionInfo&) {
        if (deviceDispatch->vkDestroySamplerYcbcrConversion) {
            deviceDispatch->vkDestroySamplerYcbcrConversion(device, ycbcrConversion, nullptr);
        } else if (deviceDispatch->vkDestroySamplerYcbcrConversionKHR) {
            deviceDispatch->vkDestroySamplerYcbcrConversionKHR(device, ycbcrConversion, nullptr);
        } else {
            GFXSTREAM_ERROR(
                "Failed to destroy VkSamplerYcbcrConversion %p on device %p: neither "
                "vkDestroySamplerYcbcrConversion nor vkDestroySamplerYcbcrConversionKHR is "
                "loaded, so the host object will leak. Enable Vulkan 1.1 or "
                "VK_KHR_sampler_ycbcr_conversion on the device.",
                ycbcrConversion, device);
        }
    }

    void destroyDescriptorUpdateTemplateWithExclusiveInfo(
        VkDevice device, VulkanDispatch* deviceDispatch,
        VkDescriptorUpdateTemplate descriptorUpdateTemplate, DescriptorUpdateTemplateInfo&) {
        if (deviceDispatch->vkDestroyDescriptorUpdateTemplate) {
            deviceDispatch->vkDestroyDescriptorUpdateTemplate(device, descriptorUpdateTemplate,
                                                              nullptr);
        } else if (deviceDispatch->vkDestroyDescriptorUpdateTemplateKHR) {
            deviceDispatch->vkDestroyDescriptorUpdateTemplateKHR(device, descriptorUpdateTemplate,
                                                                 nullptr);
        } else {
            GFXSTREAM_ERROR(
                "Failed to destroy VkDescriptorUpdateTemplate %p on device %p: neither "
                "vkDestroyDescriptorUpdateTemplate nor vkDestroyDescriptorUpdateTemplateKHR is "
                "loaded, so the host object will leak. Enable Vulkan 1.1 or "
                "VK_KHR_descriptor_update_template on the device.",
                descriptorUpdateTemplate, device);
        }
    }

    void destroySamplerYcbcrConversionLocked(VkDevice device, VulkanDispatch* deviceDispatch,
                                             VkSamplerYcbcrConversion ycbcrConversion)
        REQUIRES(mMutex) {
        auto ycbcrConversionInfoIt = mSamplerYcbcrConversionInfo.find(ycbcrConversion);
        if (ycbcrConversionInfoIt == mSamplerYcbcrConversionInfo.end()) return;
        auto& ycbcrConversionInfo = ycbcrConversionInfoIt->second;

        destroySamplerYcbcrConversionWithExclusiveInfo(device, deviceDispatch, ycbcrConversion,
                                                       ycbcrConversionInfo);

        mSamplerYcbcrConversionInfo.erase(ycbcrConversionInfoIt);
    }

    void on_vkDestroySamplerYcbcrConversion(gfxstream::base::BumpPool* pool,
                                            VkSnapshotApiCallHandle, Boxed<VkDevice> boxed_device,
                                            VkSamplerYcbcrConversion ycbcrConversion,
                                            const VkAllocationCallbacks*) {
        if (m_vkEmulation->isYcbcrEmulationEnabled() &&
            !m_vkEmulation->supportsSamplerYcbcrConversion()) {
            return;
        }
        auto device = unbox_VkDevice(boxed_device);
        auto vk = dispatch_VkDevice(boxed_device);

        std::lock_guard<std::mutex> lock(mMutex);
        destroySamplerYcbcrConversionLocked(device, vk, ycbcrConversion);
    }

    VkResult on_vkEnumeratePhysicalDeviceGroups(
        gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle, Boxed<VkInstance> boxed_instance,
        uint32_t* pPhysicalDeviceGroupCount,
        VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
        auto instance = unbox_VkInstance(boxed_instance);
        auto vk = dispatch_VkInstance(boxed_instance);

        std::vector<VkPhysicalDevice> physicalDevices;
        auto res = GetPhysicalDevices(instance, vk, physicalDevices);
        if (res != VK_SUCCESS) {
            return res;
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);
            FilterPhysicalDevicesLocked(instance, vk, physicalDevices);
        }

        const uint32_t requestedCount = pPhysicalDeviceGroupCount ? *pPhysicalDeviceGroupCount : 0;
        const uint32_t availableCount = static_cast<uint32_t>(physicalDevices.size());

        if (pPhysicalDeviceGroupCount) {
            *pPhysicalDeviceGroupCount = availableCount;
        }
        if (pPhysicalDeviceGroupCount && pPhysicalDeviceGroupProperties) {
            for (uint32_t i = 0; i < std::min(requestedCount, availableCount); ++i) {
                pPhysicalDeviceGroupProperties[i] = VkPhysicalDeviceGroupProperties{
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES,
                    .pNext = nullptr,
                    .physicalDeviceCount = 1,
                    .physicalDevices =
                        {
                            unboxed_to_boxed_VkPhysicalDevice(physicalDevices[i]).value(),
                        },
                    .subsetAllocation = VK_FALSE,
                };
            }
            if (requestedCount < availableCount) {
                return VK_INCOMPLETE;
            }
        }

        return VK_SUCCESS;
    }

    VkResult on_vkCreatePrivateDataSlotEXT(gfxstream::base::BumpPool* pool,
                                           VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> device,
                                           const VkPrivateDataSlotCreateInfo* pCreateInfo,
                                           const VkAllocationCallbacks* pAllocator,
                                           VkPrivateDataSlot* pPrivateDataSlot) {
        // Guest relies on the host to generate a handle.
        return on_vkCreatePrivateDataSlot(pool, apiCallHandle, device, pCreateInfo, pAllocator,
                                          pPrivateDataSlot);
    }

    void on_vkDestroyPrivateDataSlotEXT(gfxstream::base::BumpPool* pool,
                                        VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> device,
                                        VkPrivateDataSlot privateDataSlot,
                                        const VkAllocationCallbacks* pAllocator) {
        return on_vkDestroyPrivateDataSlot(pool, apiCallHandle, device, privateDataSlot,
                                           pAllocator);
    }

    void on_vkGetPrivateDataEXT(gfxstream::base::BumpPool* pool,
                                VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> device,
                                VkObjectType objectType, uint64_t objectHandle,
                                VkPrivateDataSlot privateDataSlot, uint64_t* pData) {
        on_vkGetPrivateData(pool, apiCallHandle, device, objectType, objectHandle, privateDataSlot,
                            pData);
    }

    VkResult on_vkSetPrivateDataEXT(gfxstream::base::BumpPool* pool,
                                    VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> device,
                                    VkObjectType objectType, uint64_t objectHandle,
                                    VkPrivateDataSlot privateDataSlot, uint64_t data) {
        return on_vkSetPrivateData(pool, apiCallHandle, device, objectType, objectHandle,
                                   privateDataSlot, data);
    }

    VkResult on_vkCreatePrivateDataSlot(gfxstream::base::BumpPool* pool,
                                        VkSnapshotApiCallHandle apiCallHandle, Boxed<VkDevice> device,
                                        const VkPrivateDataSlotCreateInfo* pCreateInfo,
                                        const VkAllocationCallbacks* pAllocator,
                                        VkPrivateDataSlot* pPrivateDataSlot) {
        // Private data slots are mostly handled in the guest so this is not forwarded to the host
        // driver. However, the guest historically relied on the host to generate a handle, so we do
        // that here.
        static std::atomic<uint64_t> nextHandle = 1;

        VkPrivateDataSlot handle = (VkPrivateDataSlot)(uintptr_t)nextHandle.fetch_add(1);

        *pPrivateDataSlot = new_boxed_non_dispatchable_VkPrivateDataSlot(handle).value();
        return VK_SUCCESS;
    }

    void on_vkDestroyPrivateDataSlot(gfxstream::base::BumpPool* /*pool*/,
                                     VkSnapshotApiCallHandle /*apiCallHandle*/, Boxed<VkDevice> /*device*/,
                                     VkPrivateDataSlot /*privateDataSlot*/,
                                     const VkAllocationCallbacks* /*pAllocator*/) {
        // No-op as `privateDataSlot` is just an arbitrary handle created by
        // `on_vkCreatePrivateDataSlot()`.
    }

    void on_vkGetPrivateData(gfxstream::base::BumpPool* /*pool*/,
                             VkSnapshotApiCallHandle /*apiCallHandle*/, Boxed<VkDevice> /*device*/,
                             VkObjectType /*objectType*/, uint64_t /*objectHandle*/,
                             VkPrivateDataSlot /*privateDataSlot*/, uint64_t* /*pData*/) {
        GFXSTREAM_VERBOSE(
            "Unexpected call to on_vkGetPrivateData() which should be handled in the guest.");
    }

    VkResult on_vkSetPrivateData(gfxstream::base::BumpPool* /*pool*/,
                                 VkSnapshotApiCallHandle /*apiCallHandle*/, Boxed<VkDevice> /*device*/,
                                 VkObjectType /*objectType*/, uint64_t /*objectHandle*/,
                                 VkPrivateDataSlot /*privateDataSlot*/, uint64_t /*data*/) {
        GFXSTREAM_VERBOSE(
            "Unexpected call to on_vkSetPrivateData() which should be handled in the guest.");
        return VK_ERROR_UNKNOWN;
    }

    VkResult on_vkSetDebugUtilsObjectNameEXT(gfxstream::base::BumpPool* /*pool*/,
                                             VkSnapshotApiCallHandle /*apiCallHandle*/,
                                             Boxed<VkDevice> /*device*/,
                                             const VkDebugUtilsObjectNameInfoEXT* /*pNameInfo*/) {
        return VK_SUCCESS;
    }

    VkResult on_vkSetDebugUtilsObjectTagEXT(gfxstream::base::BumpPool* /*pool*/,
                                            VkSnapshotApiCallHandle /*apiCallHandle*/,
                                            Boxed<VkDevice> /*device*/,
                                            const VkDebugUtilsObjectTagInfoEXT* /*pTagInfo*/) {
        return VK_SUCCESS;
    }

    void on_DeviceLost() {
#ifdef __ANDROID__
        if (!mDeviceLostLogged.exchange(true, std::memory_order_acq_rel)) {
            if (m_vkEmulation) {
                m_vkEmulation->getDeviceLostHelper().onDeviceLost();
            }
            GFXSTREAM_ERROR("Encountered device lost.");
        }
#else
        if (m_vkEmulation) {
            m_vkEmulation->getDeviceLostHelper().onDeviceLost();
        }
        GFXSTREAM_FATAL("Encountered device lost.");
#endif
    }

#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
    static uintptr_t getCpuCacheLineSize() {
        uint64_t ctr = 0;
        __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
        return static_cast<uintptr_t>(4u) << ((ctr >> 16) & 0xfu);
    }
#endif

    static void RawCpuFlush(void* ptr, VkDeviceSize size) {
#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
        if (!ptr || size == 0) {
            return;
        }
        const uintptr_t lineSize = getCpuCacheLineSize();
        if (lineSize == 0) {
            return;
        }
        const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~(lineSize - 1);
        const uintptr_t rawEnd = reinterpret_cast<uintptr_t>(ptr) + static_cast<uintptr_t>(size);
        const uintptr_t end = (rawEnd < start) ? std::numeric_limits<uintptr_t>::max() : rawEnd;
        for (uintptr_t addr = start; addr < end; addr += lineSize) {
            __asm__ __volatile__("dc cvac, %0" : : "r"(addr) : "memory");
            if (addr > std::numeric_limits<uintptr_t>::max() - lineSize) {
                break;
            }
        }
        __asm__ __volatile__("dsb sy" : : : "memory");
#else
        (void)ptr;
        (void)size;
#endif
    }

    static void RawCpuInvalidate(void* ptr, VkDeviceSize size) {
#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
        if (!ptr || size == 0) {
            return;
        }
        const uintptr_t lineSize = getCpuCacheLineSize();
        if (lineSize == 0) {
            return;
        }
        const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~(lineSize - 1);
        const uintptr_t rawEnd = reinterpret_cast<uintptr_t>(ptr) + static_cast<uintptr_t>(size);
        const uintptr_t end = (rawEnd < start) ? std::numeric_limits<uintptr_t>::max() : rawEnd;
        for (uintptr_t addr = start; addr < end; addr += lineSize) {
            __asm__ __volatile__("dc civac, %0" : : "r"(addr) : "memory");
            if (addr > std::numeric_limits<uintptr_t>::max() - lineSize) {
                break;
            }
        }
        __asm__ __volatile__("dsb sy" : : : "memory");
#else
        (void)ptr;
        (void)size;
#endif
    }

    bool useRawCpuCacheOps() const {
#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
        return m_vkEmulation && m_vkEmulation->isArm();
#else
        return false;
#endif
    }

    void syncEmulatedCoherentMemory(VkDevice unboxed_device, VulkanDispatch* vk,
                                    CoherentEmulationSyncDirection direction) {
        if (!getFeatures().VulkanDisableCoherentMemoryAndEmulate.enabled()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, unboxed_device);
        if (!deviceInfo || deviceInfo->emulatedCoherentMemories.empty()) {
            return;
        }

        if (useRawCpuCacheOps()) {
            for (VkDeviceMemory memory : deviceInfo->emulatedCoherentMemories) {
                const auto* mappedData = gfxstream::base::find(mMemoryInfo, memory);
                if (!mappedData || mappedData->device != unboxed_device || !mappedData->ptr) {
                    continue;
                }
                if (direction == CoherentEmulationSyncDirection::kFlushToDevice) {
                    RawCpuFlush(mappedData->ptr, mappedData->size);
                } else {
                    RawCpuInvalidate(mappedData->ptr, mappedData->size);
                }
            }
            return;
        }

        std::vector<VkMappedMemoryRange> driverRanges;
        driverRanges.reserve(deviceInfo->emulatedCoherentMemories.size());
        for (VkDeviceMemory memory : deviceInfo->emulatedCoherentMemories) {
            const auto* mappedData = gfxstream::base::find(mMemoryInfo, memory);
            if (!mappedData || mappedData->device != unboxed_device || !mappedData->needUnmap ||
                !mappedData->ptr) {
                continue;
            }
            driverRanges.push_back({
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .pNext = nullptr,
                .memory = memory,
                .offset = 0,
                .size = VK_WHOLE_SIZE,
            });
        }

        if (driverRanges.empty() || !vk) {
            return;
        }
        if (direction == CoherentEmulationSyncDirection::kFlushToDevice) {
            if (vk->vkFlushMappedMemoryRanges) {
                vk->vkFlushMappedMemoryRanges(unboxed_device,
                                              static_cast<uint32_t>(driverRanges.size()),
                                              driverRanges.data());
            }
        } else {
            // Flush pending host CPU writes before invalidating so a driver that implements
            // vkInvalidateMappedMemoryRanges via non-cleaning invalidate cannot discard dirty
            // lines belonging to unsubmitted writes on other tracked allocations.
            if (vk->vkFlushMappedMemoryRanges) {
                vk->vkFlushMappedMemoryRanges(unboxed_device,
                                              static_cast<uint32_t>(driverRanges.size()),
                                              driverRanges.data());
            }
            if (vk->vkInvalidateMappedMemoryRanges) {
                vk->vkInvalidateMappedMemoryRanges(unboxed_device,
                                                   static_cast<uint32_t>(driverRanges.size()),
                                                   driverRanges.data());
            }
        }
    }

    VkResult waitForFences(VkDevice unboxed_device, VulkanDispatch* vk, uint32_t fenceCount,
                           const VkFence* pFences, VkBool32 waitAll, uint64_t timeout,
                           bool checkWaitState, ScopedAsyncDeviceOp asyncOp = {}) {
        if (!fenceCount) {
            return VK_SUCCESS;
        }

        if (!asyncOp.hasState()) {
            std::lock_guard<std::mutex> lock(mMutex);
            if (auto* devInfo = gfxstream::base::find(mDeviceInfo, unboxed_device)) {
                asyncOp = ScopedAsyncDeviceOp(devInfo->asyncWaitState);
            }
        }
        if (asyncOp.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }

        const auto startTime = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < fenceCount; i++) {
            VkFence fence = pFences[i];
            {
                std::shared_ptr<FenceInfo::WaitState> waitState;
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    auto* fenceInfo = gfxstream::base::find(mFenceInfo, fence);
                    if (!fenceInfo) {
                        if (asyncOp.isClosing()) {
                            return VK_TIMEOUT;
                        }
                        GFXSTREAM_ERROR("%s: Invalid fence information! (%p)", __func__, fence);
                        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                    }

                    if (unboxed_device != fenceInfo->device || vk != fenceInfo->vk) {
                        GFXSTREAM_ERROR("%s: Invalid fence device! (%p, %p, %p)", __func__, fence,
                                        unboxed_device, fenceInfo->device);
                        return VK_ERROR_OUT_OF_HOST_MEMORY;
                    }

                    waitState = fenceInfo->waitState;
                }

                // Vulkan specs require fences of vkQueueSubmit to be *externally
                // synchronized*, i.e. we cannot submit a queue while waiting for the
                // fence in another thread. For threads that call this function, they
                // have to wait until a vkQueueSubmit() using this fence is called
                // before calling vkWaitForFences(). So we use a conditional variable
                // and mutex for thread synchronization.
                //
                // See:
                // https://www.khronos.org/registry/vulkan/specs/1.2/html/vkspec.html#fundamentals-threadingbehavior
                // https://github.com/KhronosGroup/Vulkan-LoaderAndValidationLayers/issues/519

                // Current implementation does not respect waitAll here.
                if (checkWaitState) {
                    const FenceInfo::State waitedState =
                        waitState->waitUntilWaitable(startTime, timeout);
                    if (waitedState == FenceInfo::State::kNotWaitable) {
                        return VK_TIMEOUT;
                    }
                    if (waitedState == FenceInfo::State::kDeviceLost) {
                        return VK_ERROR_DEVICE_LOST;
                    }
                    if (waitedState == FenceInfo::State::kDestroyed) {
                        return VK_SUCCESS;
                    }
                }
            }
        }

        const auto endTime = std::chrono::steady_clock::now();
        const uint64_t timePassed = std::chrono::nanoseconds(endTime - startTime).count();
        const uint64_t timeoutLeft =
            (timeout == UINT64_MAX) ? UINT64_MAX : ((timeout > timePassed) ? timeout - timePassed : 0);
        const uint64_t stepSliceNs =
            checkWaitState ? (100ULL * 1000ULL * 1000ULL) : (1ULL * 1000ULL * 1000ULL * 1000ULL);
        VkResult res = waitWithProcessDeathCheck(
            timeoutLeft,
            [&](uint64_t stepTimeoutNs) {
                return vk->vkWaitForFences(unboxed_device, fenceCount, pFences, waitAll,
                                           stepTimeoutNs);
            },
            [&]() { return asyncOp.isClosing() || asyncOp.isDeviceLost(); }, stepSliceNs);
        if (res == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(unboxed_device);
            return VK_ERROR_DEVICE_LOST;
        }
        if (asyncOp.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (res == VK_SUCCESS) {
            syncEmulatedCoherentMemory(unboxed_device, vk,
                                       CoherentEmulationSyncDirection::kInvalidateToHost);
        }
        return res;
    }

    // Called with mMutex held whenever an exportable host fence is bound to a boxed handle.
    void registerSyncFdFence(VkFence fence) {
        std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
        mSyncFdFencePins[fence] = SyncFdFencePin{.id = mNextSyncFdFencePinId++};
    }

    void cancelSyncFdFences(VkDevice device, std::unordered_map<VkFence, FenceInfo>& fenceInfos) {
        {
            std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
            for (const auto& [fence, fenceInfo] : fenceInfos) {
                if (fenceInfo.device != device) continue;
                auto it = mSyncFdFencePins.find(fence);
                if (it != mSyncFdFencePins.end()) {
                    it->second.closing = true;
                }
            }
        }
        for (auto& [fence, fenceInfo] : fenceInfos) {
            if (fenceInfo.device == device) {
                fenceInfo.setState(FenceInfo::State::kDestroyed);
            }
        }
    }

    void cancelAndDrainSyncFdFences(VkDevice device,
                                    std::unordered_map<VkFence, FenceInfo>& fenceInfos) {
        cancelSyncFdFences(device, fenceInfos);
        std::unique_lock<std::mutex> lock(mSyncFdFencesMutex);
        gfxstream::base::ScopedLockAssertion lockAssertion(mSyncFdFencesMutex);
        for (const auto& entry : fenceInfos) {
            const VkFence fence = entry.first;
            if (entry.second.device != device) continue;
            mSyncFdFencesCv.wait(lock, [&] {
                gfxstream::base::ScopedLockAssertion waitLockAssertion(mSyncFdFencesMutex);
                auto it = mSyncFdFencePins.find(fence);
                return it == mSyncFdFencePins.end() || it->second.activeWaits == 0;
            });
            mSyncFdFencePins.erase(fence);
        }
    }

    static ExternalFencePool<VulkanDispatch>::PooledFenceState pooledFenceState(
        const FenceInfo& fenceInfo) {
        return fenceInfo.isNotWaitable()
                   ? ExternalFencePool<VulkanDispatch>::PooledFenceState::kIdleUnsignaled
                   : ExternalFencePool<VulkanDispatch>::PooledFenceState::kPendingOrSignaled;
    }

    // The pool only returns a fence that has already signaled or was never submitted, so any
    // pending DeviceOpTracker ops polling it are complete. Completing them before vkResetFences()
    // prevents both a concurrent vkGetFenceStatus()/vkResetFences() race and stale polling of the
    // fence after reuse or destruction.
    static void completePendingOpsForRecycledFence(DeviceInfo& deviceInfo, VkFence fence) {
        if (fence != VK_NULL_HANDLE && deviceInfo.deviceOpTracker) {
            deviceInfo.deviceOpTracker->CompletePendingOpsForFence(fence);
        }
    }

    // Whether a pooled external fence can be bound to a new guest fence.
    bool canRecycleExternalFence(VkFence fence) {
        std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
        auto it = mSyncFdFencePins.find(fence);
        return it == mSyncFdFencePins.end() ||
               (!it->second.closing && it->second.pendingWaits == 0);
    }

    SyncFdFence acquireSyncFdFence(Boxed<VkFence> boxed_fence) EXCLUDES(mMutex) {
        if (!boxed_fence) {
            return {};
        }

        std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
        // Fails if the guest has already destroyed the fence: exports are sent through a
        // different channel than the Vulkan commands, and can be processed after them.
        VkFence fence = try_unbox_VkFence(boxed_fence);
        if (fence == VK_NULL_HANDLE) {
            return {};
        }
        // Exportable semaphores are sent through the same path, and are not waited on.
        auto it = mSyncFdFencePins.find(fence);
        if (it == mSyncFdFencePins.end() || it->second.closing) {
            return {};
        }
        ++it->second.pendingWaits;
        return {.fence = fence, .id = it->second.id};
    }

    VkResult waitForSyncFdFenceWithWaitState(
        VkDevice unboxed_device, VulkanDispatch* vk, VkFence fence,
        FenceInfo::WaitState& waitState,
        const std::shared_ptr<AsyncDeviceWaitState>& deviceWaitState,
        uint64_t timeout) EXCLUDES(mMutex) {
        if (isWaitStateDeviceLost(deviceWaitState) || waitState.isDeviceLost()) {
            return VK_ERROR_DEVICE_LOST;
        }
        const auto startTime = std::chrono::steady_clock::now();
        const FenceInfo::State waitedState = waitState.waitUntilWaitable(startTime, timeout);
        if (waitedState == FenceInfo::State::kNotWaitable) {
            return VK_TIMEOUT;
        }
        if (waitedState == FenceInfo::State::kDeviceLost) {
            return VK_ERROR_DEVICE_LOST;
        }
        if (waitedState == FenceInfo::State::kDestroyed) {
            return VK_SUCCESS;
        }

        const auto endTime = std::chrono::steady_clock::now();
        const uint64_t timePassed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count();
        const uint64_t timeoutLeft =
            (timeout == UINT64_MAX) ? UINT64_MAX
                                    : ((timeout > timePassed) ? timeout - timePassed : 0);

        constexpr uint64_t kStepTimeoutNs = 50ULL * 1000ULL * 1000ULL;  // 50ms
        uint64_t remainingTimeoutNs = timeoutLeft;
        auto lastTime = endTime;
        while (true) {
            if (waitState.isDestroyed()) {
                return VK_SUCCESS;
            }
            if (waitState.isDeviceLost() || isWaitStateDeviceLost(deviceWaitState)) {
                return VK_ERROR_DEVICE_LOST;
            }
            const uint64_t stepTimeoutNs = std::min(remainingTimeoutNs, kStepTimeoutNs);
            VkResult result =
                vk->vkWaitForFences(unboxed_device, 1, &fence, VK_TRUE, stepTimeoutNs);
            if (result == VK_ERROR_DEVICE_LOST) {
                if (deviceWaitState) {
                    deviceWaitState->deviceLost.store(true, std::memory_order_release);
                }
                return VK_ERROR_DEVICE_LOST;
            }
            if (result != VK_TIMEOUT) {
                return result;
            }
            if (waitState.isDestroyed()) {
                return VK_SUCCESS;
            }
            if (waitState.isDeviceLost() || isWaitStateDeviceLost(deviceWaitState)) {
                return VK_ERROR_DEVICE_LOST;
            }
            if (stepTimeoutNs == remainingTimeoutNs) {
                return VK_TIMEOUT;
            }
            if (timeoutLeft != UINT64_MAX) {
                const auto now = std::chrono::steady_clock::now();
                const uint64_t elapsedNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastTime).count();
                lastTime = now;
                if (elapsedNs >= remainingTimeoutNs) {
                    return VK_TIMEOUT;
                }
                remainingTimeoutNs -= elapsedNs;
            }
        }
    }

    VkResult waitForSyncFdFence(const SyncFdFence& syncFdFence, uint64_t timeout) EXCLUDES(mMutex) {
        const VkFence fence = syncFdFence.fence;
        if (fence == VK_NULL_HANDLE) {
            return VK_SUCCESS;
        }

        VkDevice device = VK_NULL_HANDLE;
        VulkanDispatch* vk = nullptr;
        std::shared_ptr<FenceInfo::WaitState> waitState;
        std::shared_ptr<AsyncDeviceWaitState> deviceWaitState;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            // Look up FenceInfo and mark the wait active in a single mMutex critical section so
            // we never re-lock mMutex (which on_vkDestroyDevice holds while draining activeWaits).
            auto* fenceInfo = gfxstream::base::find(mFenceInfo, fence);
            if (fenceInfo) {
                std::lock_guard<std::mutex> pinsLock(mSyncFdFencesMutex);
                auto it = mSyncFdFencePins.find(fence);
                if (it != mSyncFdFencePins.end() && it->second.id == syncFdFence.id &&
                    !it->second.closing) {
                    ++it->second.activeWaits;
                    device = fenceInfo->device;
                    vk = fenceInfo->vk;
                    waitState = fenceInfo->waitState;
                    if (auto* devInfo = gfxstream::base::find(mDeviceInfo, device)) {
                        deviceWaitState = devInfo->asyncWaitState;
                    }
                }
            }
        }

        if (device == VK_NULL_HANDLE) {
            std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
            auto it = mSyncFdFencePins.find(fence);
            if (it != mSyncFdFencePins.end() && it->second.id == syncFdFence.id &&
                it->second.pendingWaits > 0) {
                --it->second.pendingWaits;
            }
            return VK_SUCCESS;
        }

        VkResult result =
            waitForSyncFdFenceWithWaitState(device, vk, fence, *waitState, deviceWaitState, timeout);

        {
            std::lock_guard<std::mutex> lock(mSyncFdFencesMutex);
            auto it = mSyncFdFencePins.find(fence);
            if (it != mSyncFdFencePins.end() && it->second.id == syncFdFence.id) {
                if (it->second.pendingWaits > 0) {
                    --it->second.pendingWaits;
                }
                if (it->second.activeWaits > 0 && --it->second.activeWaits == 0 &&
                    it->second.closing) {
                    mSyncFdFencesCv.notify_all();
                }
            }
        }
        if (result == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(device);
        }
        return result;
    }

    VkResult waitForExportedSemaphoreSync(VkDevice device, uint64_t syncId, uint64_t timeout) {
        VulkanDispatch* vk = nullptr;
        VkFence underlyingFence = VK_NULL_HANDLE;
        std::shared_ptr<void> fenceLifetime;
        bool tracksOrigFenceWait = false;
        ScopedAsyncDeviceOp asyncOp;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            auto* devInfo = gfxstream::base::find(mDeviceInfo, device);
            if (!devInfo) {
                return VK_SUCCESS;
            }
            const ExportedSemaphoreSyncKey syncKey{
                .device = device,
                .syncId = syncId,
            };
            auto syncIt = mExportedSemaphoreSyncs.find(syncKey);
            if (syncIt == mExportedSemaphoreSyncs.end()) {
                return VK_SUCCESS;
            }
            ExportedSemaphoreSyncInfo syncInfo = std::move(syncIt->second);
            mExportedSemaphoreSyncs.erase(syncIt);

            if (syncInfo.underlying == VK_NULL_HANDLE) {
                return VK_SUCCESS;
            }
            vk = syncInfo.vk;
            underlyingFence = syncInfo.underlying;
            fenceLifetime = std::move(syncInfo.fenceLifetime);
            tracksOrigFenceWait = syncInfo.tracksOrigFenceWait;
            asyncOp = ScopedAsyncDeviceOp(devInfo->asyncWaitState);
        }

        constexpr uint64_t kSyncThreadStepSliceNs = 100ULL * 1000ULL * 1000ULL;
        VkResult res = asyncOp.isDeviceLost()
                           ? VK_ERROR_DEVICE_LOST
                           : waitWithProcessDeathCheck(
                                 timeout,
                                 [&](uint64_t stepTimeoutNs) {
                                     return vk->vkWaitForFences(device, 1, &underlyingFence, true,
                                                                stepTimeoutNs);
                                 },
                                 [&]() { return asyncOp.isClosing() || asyncOp.isDeviceLost(); },
                                 kSyncThreadStepSliceNs);
        if (res == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(device);
        } else if (asyncOp.isDeviceLost()) {
            res = VK_ERROR_DEVICE_LOST;
        }

        fenceLifetime.reset();

        if (tracksOrigFenceWait && !asyncOp.isClosing()) {
            std::lock_guard<std::mutex> lock(mMutex);
            releaseOrigFenceExportWaitLocked(device, underlyingFence);
        }
        return res;
    }

    void cleanupContextExportedSemaphoreSyncs(uint32_t contextId) {
        if (contextId == 0) {
            return;
        }
        struct PendingLifetimeCleanup {
            std::shared_ptr<void> fenceLifetime;
            ScopedAsyncDeviceOp asyncOp;
        };
        std::vector<PendingLifetimeCleanup> cleanups;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto it = mExportedSemaphoreSyncs.begin(); it != mExportedSemaphoreSyncs.end();) {
                if (it->second.contextId != contextId) {
                    ++it;
                    continue;
                }
                ExportedSemaphoreSyncInfo syncInfo = std::move(it->second);
                it = mExportedSemaphoreSyncs.erase(it);
                if (syncInfo.tracksOrigFenceWait && syncInfo.underlying != VK_NULL_HANDLE) {
                    releaseOrigFenceExportWaitLocked(syncInfo.device, syncInfo.underlying);
                }
                if (syncInfo.fenceLifetime) {
                    ScopedAsyncDeviceOp asyncOp;
                    if (auto* devInfo = gfxstream::base::find(mDeviceInfo, syncInfo.device)) {
                        asyncOp = ScopedAsyncDeviceOp(devInfo->asyncWaitState);
                    }
                    cleanups.push_back(PendingLifetimeCleanup{
                        .fenceLifetime = std::move(syncInfo.fenceLifetime),
                        .asyncOp = std::move(asyncOp),
                    });
                }
            }
        }
        for (auto& item : cleanups) {
            item.fenceLifetime.reset();
            item.asyncOp.reset();
        }
    }

    AsyncResult registerQsriCallback(Boxed<VkImage> boxed_image, VkQsriTimeline::Callback callback) {
        std::lock_guard<std::mutex> lock(mMutex);

        VkImage image = try_unbox_VkImage(boxed_image);
        if (image == VK_NULL_HANDLE) return AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;

        auto imageInfoIt = mImageInfo.find(image);
        if (imageInfoIt == mImageInfo.end()) return AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;
        auto& imageInfo = imageInfoIt->second;

        auto* anbInfo = imageInfo.anbInfo.get();
        if (!anbInfo) {
            GFXSTREAM_ERROR("Attempted to register QSRI callback on VkImage:%p without ANB info.",
                            image);
            return AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;
        }
        return anbInfo->registerQsriCallback(image, std::move(callback));
    }

#define GUEST_EXTERNAL_MEMORY_HANDLE_TYPES                                \
    (VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID | \
     VK_EXTERNAL_MEMORY_HANDLE_TYPE_ZIRCON_VMO_BIT_FUCHSIA | \
     VK_EXTERNAL_MEMORY_HANDLE_TYPE_SCREEN_BUFFER_BIT_QNX)

    // Transforms
    // If adding a new transform here, please check if it needs to be used in VkDecoderTestDispatch

    void transformImpl_VkAllocationCallbacks_tohost(const VkAllocationCallbacks* props,
                                                    uint32_t count) {
        VkAllocationCallbacks* callbacksArray = const_cast<VkAllocationCallbacks*>(props);
        for (uint32_t i = 0; i < count; i++) {
            VkAllocationCallbacks& callbacks = callbacksArray[i];
            callbacks.pUserData = nullptr;
            callbacks.pfnAllocation = nullptr;
            callbacks.pfnReallocation = nullptr;
            callbacks.pfnFree = nullptr;
            callbacks.pfnInternalAllocation = nullptr;
            callbacks.pfnInternalFree = nullptr;
        }
    }

    void transformImpl_VkAllocationCallbacks_fromhost(const VkAllocationCallbacks* props,
                                                      uint32_t count) {
        VkAllocationCallbacks* callbacksArray = const_cast<VkAllocationCallbacks*>(props);
        for (uint32_t i = 0; i < count; i++) {
            VkAllocationCallbacks& callbacks = callbacksArray[i];
            callbacks.pUserData = nullptr;
            callbacks.pfnAllocation = nullptr;
            callbacks.pfnReallocation = nullptr;
            callbacks.pfnFree = nullptr;
            callbacks.pfnInternalAllocation = nullptr;
            callbacks.pfnInternalFree = nullptr;
        }
    }

    void transformImpl_VkExternalMemoryProperties_tohost(const VkExternalMemoryProperties* props,
                                                         uint32_t count) {
        VkExternalMemoryProperties* mut = (VkExternalMemoryProperties*)props;
        for (uint32_t i = 0; i < count; ++i) {
            mut[i] = m_vkEmulation->transformExternalMemoryProperties_tohost(mut[i]);
        }
    }
    void transformImpl_VkExternalMemoryProperties_fromhost(const VkExternalMemoryProperties* props,
                                                           uint32_t count) {
        VkExternalMemoryProperties* mut = (VkExternalMemoryProperties*)props;
        for (uint32_t i = 0; i < count; ++i) {
            mut[i] = m_vkEmulation->transformExternalMemoryProperties_fromhost(
                mut[i], GUEST_EXTERNAL_MEMORY_HANDLE_TYPES);
        }
    }

    void transformImpl_VkImageCreateInfo_tohost(const VkImageCreateInfo* pImageCreateInfos,
                                                uint32_t count) {
        for (uint32_t i = 0; i < count; i++) {
            VkImageCreateInfo& imageCreateInfo =
                const_cast<VkImageCreateInfo&>(pImageCreateInfos[i]);
            VkExternalMemoryImageCreateInfo* pExternalMemoryImageCi =
                vk_find_struct<VkExternalMemoryImageCreateInfo>(&imageCreateInfo);
            const VkNativeBufferANDROID* pNativeBufferANDROID =
                vk_find_struct<VkNativeBufferANDROID>(&imageCreateInfo);

            if (pExternalMemoryImageCi) {
                imageCreateInfo.usage |=
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            }
            const bool useFormatDmaBuf = usesPerFormatDmaBufFallback(imageCreateInfo.format);
            if (pExternalMemoryImageCi && useFormatDmaBuf &&
                (pExternalMemoryImageCi->handleTypes &
                 (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID))) {
                pExternalMemoryImageCi->handleTypes &=
                    ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                      VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID);
                pExternalMemoryImageCi->handleTypes |=
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            }
            if (pExternalMemoryImageCi &&
                (pExternalMemoryImageCi->handleTypes &
                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) &&
                imageCreateInfo.tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
                !useFormatDmaBuf) {
                const VkExternalMemoryHandleTypeFlagBits defaultHandleType =
                    m_vkEmulation->getDefaultExternalMemoryHandleType();
                if (defaultHandleType ==
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) {
                    pExternalMemoryImageCi->handleTypes &=
                        ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                }
                pExternalMemoryImageCi->handleTypes |= defaultHandleType;
            }
            bool importAndroidHardwareBuffer =
                pExternalMemoryImageCi &&
                (pExternalMemoryImageCi->handleTypes &
                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID);

            // If the VkImage is going to bind to a ColorBuffer, we have to make sure the VkImage
            // that backs the ColorBuffer is created with identical parameters. From the spec: If
            // two aliases are both images that were created with identical creation parameters,
            // both were created with the VK_IMAGE_CREATE_ALIAS_BIT flag set, and both are bound
            // identically to memory except for VkBindImageMemoryDeviceGroupInfo::pDeviceIndices and
            // VkBindImageMemoryDeviceGroupInfo::pSplitInstanceBindRegions, then they interpret the
            // contents of the memory in consistent ways, and data written to one alias can be read
            // by the other alias. ... Aliases created by binding the same memory to resources in
            // multiple Vulkan instances or external APIs using external memory handle export and
            // import mechanisms interpret the contents of the memory in consistent ways, and data
            // written to one alias can be read by the other alias. Otherwise, the aliases interpret
            // the contents of the memory differently, ...
            std::unique_ptr<VkImageCreateInfo> colorBufferVkImageCi = nullptr;
            const char* importSourceDebug = "";
            VkFormat resolvedFormat = resolveAhbFormat(imageCreateInfo.format);
            if (importAndroidHardwareBuffer) {
                // For AHardwareBufferImage binding, we can't know which ColorBuffer this
                // to-be-created VkImage will bind to, so we try our best to infer the creation
                // parameters.
                colorBufferVkImageCi = m_vkEmulation->generateColorBufferVkImageCreateInfo(
                    imageCreateInfo.format, imageCreateInfo.extent.width, imageCreateInfo.extent.height,
                    imageCreateInfo.tiling, imageCreateInfo.mipLevels);
                importSourceDebug = "AHardwareBuffer";
            } else if (pNativeBufferANDROID) {
                // For native buffer binding, we can query the creation parameters from handle.
                uint32_t cbHandle = *static_cast<const uint32_t*>(pNativeBufferANDROID->handle);

                const auto colorBufferInfoOpt = m_vkEmulation->getColorBufferInfo(cbHandle);
                if (colorBufferInfoOpt) {
                    const auto& colorBufferInfo = *colorBufferInfoOpt;
                    colorBufferVkImageCi =
                        std::make_unique<VkImageCreateInfo>(colorBufferInfo.imageCreateInfoShallow);
                } else {
                    GFXSTREAM_ERROR("Unknown ColorBuffer handle: %" PRIu32 ".", cbHandle);
                }
                importSourceDebug = "NativeBufferANDROID";
            }
            if (!colorBufferVkImageCi) {
                continue;
            }
            imageCreateInfo.format = resolvedFormat;
            if (imageCreateInfo.flags & (~colorBufferVkImageCi->flags)) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unsupported VkImageCreateFlags. "
                    "All supported VkImageCreateFlags are %s, the input VkImageCreateInfo requires "
                    "support for %s.",
                    importSourceDebug,
                    string_VkImageCreateFlags(colorBufferVkImageCi->flags).c_str() ?: "",
                    string_VkImageCreateFlags(imageCreateInfo.flags).c_str() ?: "");
            }
            imageCreateInfo.flags |= colorBufferVkImageCi->flags;
            if (imageCreateInfo.imageType != colorBufferVkImageCi->imageType) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s has an unexpected VkImageType: %s, %s "
                    "expected.",
                    importSourceDebug, string_VkImageType(imageCreateInfo.imageType),
                    string_VkImageType(colorBufferVkImageCi->imageType));
            }
            if (imageCreateInfo.extent.depth != colorBufferVkImageCi->extent.depth) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s has an unexpected VkExtent::depth: %" PRIu32
                    ", %" PRIu32 " expected.",
                    importSourceDebug, imageCreateInfo.extent.depth,
                    colorBufferVkImageCi->extent.depth);
            }
            if (imageCreateInfo.mipLevels != colorBufferVkImageCi->mipLevels) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s has an unexpected mipLevels: %" PRIu32
                    ", %" PRIu32 " expected.",
                    importSourceDebug, imageCreateInfo.mipLevels, colorBufferVkImageCi->mipLevels);
            }
            if (imageCreateInfo.arrayLayers != colorBufferVkImageCi->arrayLayers) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s has an unexpected arrayLayers: %" PRIu32
                    ", %" PRIu32 " expected.",
                    importSourceDebug, imageCreateInfo.arrayLayers,
                    colorBufferVkImageCi->arrayLayers);
            }
            if (imageCreateInfo.samples != colorBufferVkImageCi->samples) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s has an unexpected VkSampleCountFlagBits: "
                    "%s, %s expected.",
                    importSourceDebug, string_VkSampleCountFlagBits(imageCreateInfo.samples),
                    string_VkSampleCountFlagBits(colorBufferVkImageCi->samples));
            }
            if (imageCreateInfo.usage & (~colorBufferVkImageCi->usage)) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unsupported VkImageUsageFlags. "
                    "All supported VkImageUsageFlags are %s, the input VkImageCreateInfo requires "
                    "support for %s.",
                    importSourceDebug,
                    string_VkImageUsageFlags(colorBufferVkImageCi->usage).c_str() ?: "",
                    string_VkImageUsageFlags(imageCreateInfo.usage).c_str() ?: "");
            }
            imageCreateInfo.usage |= colorBufferVkImageCi->usage;
            // For the AndroidHardwareBuffer binding case VkImageCreateInfo::sharingMode isn't
            // filled in generateColorBufferVkImageCreateInfo, and
            // VkImageCreateInfo::{format,extent::{width, height}, tiling, mipLevels} are guaranteed
            // to match.
            if (importAndroidHardwareBuffer) {
                continue;
            }
            if (resolvedFormat != colorBufferVkImageCi->format) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unexpected VkFormat:"
                    "%s [%d]. %s [%d] expected.",
                    importSourceDebug, string_VkFormat(imageCreateInfo.format),
                    imageCreateInfo.format, string_VkFormat(colorBufferVkImageCi->format),
                    colorBufferVkImageCi->format);
            }
            if (imageCreateInfo.extent.width != colorBufferVkImageCi->extent.width) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unexpected VkExtent::width: "
                    "%" PRIu32 ". %" PRIu32 " expected.",
                    importSourceDebug, imageCreateInfo.extent.width,
                    colorBufferVkImageCi->extent.width);
            }
            if (imageCreateInfo.extent.height != colorBufferVkImageCi->extent.height) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unexpected VkExtent::height: "
                    "%" PRIu32 ". %" PRIu32 " expected.",
                    importSourceDebug, imageCreateInfo.extent.height,
                    colorBufferVkImageCi->extent.height);
            }
            if (imageCreateInfo.tiling != colorBufferVkImageCi->tiling) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unexpected VkImageTiling: %s. %s "
                    "expected.",
                    importSourceDebug, string_VkImageTiling(imageCreateInfo.tiling),
                    string_VkImageTiling(colorBufferVkImageCi->tiling));
            }
            if (imageCreateInfo.sharingMode != colorBufferVkImageCi->sharingMode) {
                GFXSTREAM_ERROR(
                    "The VkImageCreateInfo to import %s contains unexpected VkSharingMode: %s. %s "
                    "expected.",
                    importSourceDebug, string_VkSharingMode(imageCreateInfo.sharingMode),
                    string_VkSharingMode(colorBufferVkImageCi->sharingMode));
            }
        }
    }

    void transformImpl_VkImageCreateInfo_fromhost(const VkImageCreateInfo*, uint32_t) {
        GFXSTREAM_FATAL("Not yet implemented.");
    }

    void transformImpl_VkMemoryToImageCopy_tohost(const VkMemoryToImageCopy* regions,
                                                  uint32_t count) {
        VkMemoryToImageCopy* mutRegions = const_cast<VkMemoryToImageCopy*>(regions);
        for (uint32_t i = 0; i < count; ++i) {
            VkMemoryToImageCopy& region = mutRegions[i];
            const VkHostPointerResolveGOOGLE* hostPtrResolve =
                vk_find_struct<VkHostPointerResolveGOOGLE>(&region);
            if (hostPtrResolve) {
                region.pHostPointer = hostPtrResolve->pHostPointer;
            }
        }
    }

    void transformImpl_VkMemoryToImageCopy_fromhost(const VkMemoryToImageCopy*, uint32_t) {}

    void transformImpl_VkImageToMemoryCopy_tohost(const VkImageToMemoryCopy* regions,
                                                  uint32_t count) {
        VkImageToMemoryCopy* mutRegions = const_cast<VkImageToMemoryCopy*>(regions);
        for (uint32_t i = 0; i < count; ++i) {
            VkImageToMemoryCopy& region = mutRegions[i];
            const VkHostPointerResolveGOOGLE* hostPtrResolve =
                vk_find_struct<VkHostPointerResolveGOOGLE>(&region);
            if (hostPtrResolve) {
                region.pHostPointer = hostPtrResolve->pHostPointer;
            }
        }
    }

    void transformImpl_VkImageToMemoryCopy_fromhost(const VkImageToMemoryCopy*, uint32_t) {}

#define DEFINE_EXTERNAL_HANDLE_TYPE_TRANSFORM(type, field)                                      \
    void transformImpl_##type##_tohost(const type* props, uint32_t count) {                     \
        type* mut = (type*)props;                                                               \
        for (uint32_t i = 0; i < count; ++i) {                                                  \
            mut[i].field =                                                                      \
                (VkExternalMemoryHandleTypeFlagBits)                                            \
                    m_vkEmulation->transformExternalMemoryHandleTypeFlags_tohost(mut[i].field); \
        }                                                                                       \
    }                                                                                           \
    void transformImpl_##type##_fromhost(const type* props, uint32_t count) {                   \
        type* mut = (type*)props;                                                               \
        for (uint32_t i = 0; i < count; ++i) {                                                  \
            mut[i].field = (VkExternalMemoryHandleTypeFlagBits)                                 \
                               m_vkEmulation->transformExternalMemoryHandleTypeFlags_fromhost(  \
                                   mut[i].field, GUEST_EXTERNAL_MEMORY_HANDLE_TYPES);           \
        }                                                                                       \
    }

#define DEFINE_EXTERNAL_HANDLE_TYPE_FLAGS_TRANSFORM(type, field)                                \
    void transformImpl_##type##_tohost(const type* props, uint32_t count) {                     \
        type* mut = (type*)props;                                                               \
        for (uint32_t i = 0; i < count; ++i) {                                                  \
            mut[i].field =                                                                      \
                m_vkEmulation->transformExternalMemoryHandleTypeFlags_tohost(mut[i].field);     \
            if (m_vkEmulation->supportsDmaBuf() &&                                              \
                (mut[i].field & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)) {                \
                mut[i].field |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;                 \
            }                                                                                   \
        }                                                                                       \
    }                                                                                           \
    void transformImpl_##type##_fromhost(const type* props, uint32_t count) {                   \
        type* mut = (type*)props;                                                               \
        for (uint32_t i = 0; i < count; ++i) {                                                  \
            mut[i].field = m_vkEmulation->transformExternalMemoryHandleTypeFlags_fromhost(      \
                mut[i].field, GUEST_EXTERNAL_MEMORY_HANDLE_TYPES);                              \
        }                                                                                       \
    }

#define DEFINE_EXTERNAL_MEMORY_PROPERTIES_TRANSFORM(type)                                 \
    void transformImpl_##type##_tohost(const type* props, uint32_t count) {               \
        type* mut = (type*)props;                                                         \
        for (uint32_t i = 0; i < count; ++i) {                                            \
            mut[i].externalMemoryProperties =                                             \
                m_vkEmulation->transformExternalMemoryProperties_tohost(                  \
                    mut[i].externalMemoryProperties);                                     \
        }                                                                                 \
    }                                                                                     \
    void transformImpl_##type##_fromhost(const type* props, uint32_t count) {             \
        type* mut = (type*)props;                                                         \
        for (uint32_t i = 0; i < count; ++i) {                                            \
            mut[i].externalMemoryProperties =                                             \
                m_vkEmulation->transformExternalMemoryProperties_fromhost(                \
                    mut[i].externalMemoryProperties, GUEST_EXTERNAL_MEMORY_HANDLE_TYPES); \
        }                                                                                 \
    }

    void transformImpl_VkPhysicalDeviceExternalImageFormatInfo_tohost(
        const VkPhysicalDeviceExternalImageFormatInfo*, uint32_t) {}
    void transformImpl_VkPhysicalDeviceExternalImageFormatInfo_fromhost(
        const VkPhysicalDeviceExternalImageFormatInfo*, uint32_t) {}
    DEFINE_EXTERNAL_HANDLE_TYPE_TRANSFORM(VkPhysicalDeviceExternalBufferInfo, handleType)
    DEFINE_EXTERNAL_HANDLE_TYPE_FLAGS_TRANSFORM(VkExternalMemoryImageCreateInfo, handleTypes)
    DEFINE_EXTERNAL_HANDLE_TYPE_FLAGS_TRANSFORM(VkExternalMemoryBufferCreateInfo, handleTypes)
    DEFINE_EXTERNAL_HANDLE_TYPE_FLAGS_TRANSFORM(VkExportMemoryAllocateInfo, handleTypes)
    DEFINE_EXTERNAL_MEMORY_PROPERTIES_TRANSFORM(VkExternalImageFormatProperties)
    DEFINE_EXTERNAL_MEMORY_PROPERTIES_TRANSFORM(VkExternalBufferProperties)

    BoxedHandle newGlobalHandle(BoxedHandleInfo item, BoxedHandleTypeTag typeTag) {
        return sBoxedHandleManager.add(std::move(item), typeTag);
    }

    VkDecoderSnapshot* snapshot() { return &mSnapshot; }

    bool isSnapshotCurrentlyLoading() const { return mSnapshotState == SnapshotState::Loading; }
    void setSnapshotLoadError() { mSnapshotLoadHasError = true; }
    bool hasSnapshotLoadError() const { return mSnapshotLoadHasError; }

   private:
    bool usesPerFormatDmaBufFallback(VkFormat format) const {
        return m_vkEmulation && m_vkEmulation->supportsExternalMemory() &&
               m_vkEmulation->getExternalMemoryHandleTypeForFormat(format) ==
                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
               m_vkEmulation->getDefaultExternalMemoryHandleType() !=
                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    }

    static void getImageMemoryRequirements(VulkanDispatch* vk, VkDevice device, VkImage image,
                                           VkImageTiling tiling, VkMemoryRequirements* outReqs) {
        auto getImgMemReqs2 = vk->vkGetImageMemoryRequirements2
                                  ? vk->vkGetImageMemoryRequirements2
                                  : vk->vkGetImageMemoryRequirements2KHR;
        if (tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT && getImgMemReqs2) {
            VkImageMemoryRequirementsInfo2 reqInfo2 = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                .pNext = nullptr,
                .image = image,
            };
            VkMemoryRequirements2 reqs2 = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
                .pNext = nullptr,
            };
            getImgMemReqs2(device, &reqInfo2, &reqs2);
            *outReqs = reqs2.memoryRequirements;
            return;
        }
        if (vk->vkGetImageMemoryRequirements) {
            vk->vkGetImageMemoryRequirements(device, image, outReqs);
        }
    }

    static void adjustSubresourceAspectForTiling(VkImageTiling tiling,
                                                 VkImageAspectFlags* aspectMask) {
        if (tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
            *aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) {
            *aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
        }
    }

    bool isEmulatedInstanceExtension(const char* name) const {
        for (auto emulatedExt : kEmulatedInstanceExtensions) {
            if (!strcmp(emulatedExt, name)) return true;
        }
        return false;
    }

    bool isEmulatedDeviceExtension(const char* name) const {
        for (auto emulatedExt : kEmulatedDeviceExtensions) {
            if (!strcmp(emulatedExt, name)) return true;
        }
        return false;
    }

    bool supportEmulatedCompressedImageFormatProperty(VkFormat compressedFormat, VkImageType type,
                                                      VkImageTiling tiling, VkImageUsageFlags usage,
                                                      VkImageCreateFlags flags) {
        // BUG: 139193497
        return !(usage & VK_IMAGE_USAGE_STORAGE_BIT) && !(usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(type == VK_IMAGE_TYPE_1D);
    }

    std::vector<const char*> filteredDeviceExtensionNames(VulkanDispatch* vk,
                                                          VkPhysicalDevice physicalDevice,
                                                          uint32_t count,
                                                          const char* const* extNames) {
        std::vector<const char*> res;
        std::vector<VkExtensionProperties> properties;
        VkResult result;

        for (uint32_t i = 0; i < count; ++i) {
            auto extName = extNames[i];
            if (!isEmulatedDeviceExtension(extName)) {
                res.push_back(extName);
                continue;
            }
        }

        result = enumerateDeviceExtensionProperties(vk, physicalDevice, nullptr, properties);
        if (result != VK_SUCCESS) {
            GFXSTREAM_ERROR("failed to enumerate device extensions");
            return res;
        }

        std::vector<const char*> hostAlwaysDeviceExtensions = {
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
            VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
        };

        const bool shouldSkipSwapchain =
            m_vkEmulation->getFeatures().Surfaceless.enabled() && m_vkEmulation->isLavapipe();
        if (!shouldSkipSwapchain) {
            hostAlwaysDeviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        }

        hostAlwaysDeviceExtensions.insert(
            hostAlwaysDeviceExtensions.end(),
            {
                // TODO(b/378686769): Enable private data extension where available to
                // mitigate the issues with duplicated vulkan handles. This should be
                // removed once the issue is properly resolved.
                VK_EXT_PRIVATE_DATA_EXTENSION_NAME,
                // It is not uncommon for a guest app flow to expect to use
                // VK_EXT_IMAGE_DRM_FORMAT_MODIFIER without actually enabling it in the
                // ppEnabledExtensionNames. Mesa WSI (in Linux) does this, because it has certain
                // assumptions about the Vulkan loader architecture it is using. However, depending
                // on
                // the host's Vulkan loader architecture, this could result in NULL function pointer access
                // (i.e. on vkGetImageDrmFormatModifierPropertiesEXT()). So just enable it if it's
                // available.
                VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
                VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
#ifdef _WIN32
                VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#elif defined(__QNX__) || defined(__unix__)
                VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
#endif
            });

        m_vkEmulation->appendExternalMemoryModeDeviceExtensions(hostAlwaysDeviceExtensions);

#if defined(__APPLE__)
        if (m_vkEmulation->supportsPortabilityEnumeration()) {
            hostAlwaysDeviceExtensions.push_back(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
        }
#endif

#if defined(__linux__)
        // A dma-buf is a Linux kernel construct, commonly used with open-source DRM drivers.
        // See https://docs.kernel.org/driver-api/dma-buf.html for details.
        hostAlwaysDeviceExtensions.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        hostAlwaysDeviceExtensions.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
#endif

        // Enable all the device extensions that should always be enabled on the host (if available)
        for (auto extName : hostAlwaysDeviceExtensions) {
            if (hasDeviceExtension(properties, extName)) {
                res.push_back(extName);
            }
        }

        return res;
    }

    std::vector<const char*> filteredInstanceExtensionNames(uint32_t count,
                                                            const char* const* extNames) {
        std::vector<const char*> res;
        for (uint32_t i = 0; i < count; ++i) {
            auto extName = extNames[i];
            if (!isEmulatedInstanceExtension(extName)) {
                res.push_back(extName);
            }
        }

        if (m_vkEmulation->supportsExternalMemoryCapabilities()) {
            res.push_back(VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME);
        }

        if (m_vkEmulation->supportsExternalSemaphoreCapabilities()) {
            res.push_back(VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME);
        }

        if (m_vkEmulation->supportsExternalFenceCapabilities()) {
            res.push_back(VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME);
        }

        if (m_vkEmulation->debugUtilsEnabled()) {
            res.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        if (m_vkEmulation->supportsSurfaces()) {
            res.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        }

#if defined(__APPLE__)
        if (m_vkEmulation->supportsPortabilityEnumeration()) {
            res.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        }
#endif

        return res;
    }

    bool getDefaultQueueForDeviceLocked(VkDevice device, VkQueue* queue, uint32_t* queueFamilyIndex,
                                        std::mutex** queueMutex) REQUIRES(mMutex) {
        auto* deviceInfo = gfxstream::base::find(mDeviceInfo, device);
        if (!deviceInfo) return false;

        auto zeroIt = deviceInfo->queues.find(0);
        if (zeroIt == deviceInfo->queues.end() || zeroIt->second.empty()) {
            // Get the first queue / queueFamilyIndex
            // that does show up.
            for (const auto& it : deviceInfo->queues) {
                if (it.second.empty()) continue;
                *queue = it.second[0];
                *queueFamilyIndex = it.first;
                *queueMutex = mQueueInfo.at(*queue).queueMutex.get();
                return true;
            }
            // Didn't find anything, fail.
            return false;
        } else {
            // Use queue family index 0.
            *queue = zeroIt->second[0];
            *queueFamilyIndex = 0;
            *queueMutex = mQueueInfo.at(zeroIt->second[0]).queueMutex.get();
            return true;
        }

        return false;
    }

    VkImageTiling imageTilingLocked(VkImage image) REQUIRES(mMutex) {
        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        return imageInfo ? imageInfo->imageCreateInfoShallow.tiling : VK_IMAGE_TILING_OPTIMAL;
    }

    void updateImageMemoryRequirementsLocked(VkDevice device, VkImage image,
                                             VkMemoryRequirements* pMemoryRequirements)
        REQUIRES(mMutex) {
        auto* imageInfo = gfxstream::base::find(mImageInfo, image);
        if (!imageInfo) return;

        if (imageInfo->compressInfo) {
            *pMemoryRequirements = imageInfo->compressInfo->getMemoryRequirements();
            return;
        }
#ifdef __ANDROID__
        // A driver that defers an AHB-external image's layout answers size=0 or memoryTypeBits=0
        // until bind. Answer with what the image's own AHB needs instead. Host memory type
        // indices here; the caller must still run transformToGuestMemoryRequirements afterwards.
        if (pMemoryRequirements &&
            (pMemoryRequirements->size == 0 || pMemoryRequirements->memoryTypeBits == 0) &&
            imageInfo->deferredLayout.size > 0) {
            pMemoryRequirements->size = imageInfo->deferredLayout.size;
            pMemoryRequirements->alignment = imageInfo->deferredLayout.alignment;
            pMemoryRequirements->memoryTypeBits = imageInfo->deferredLayout.memoryTypeBits;
        }
#endif
    }

    bool enableEmulatedEtc2() const { return m_vkEmulation->isEtc2EmulationEnabled(); }

    bool enableProtectedMemoryEmulation() const { return m_vkEmulation->isProtectedMemoryEmulationEnabled(); }

    bool enableEmulatedAstc() const {
        return (m_vkEmulation->getAstcLdrEmulationMode() != AstcEmulationMode::Disabled);
    }

    bool needEmulatedEtc2(VkPhysicalDevice physicalDevice, VulkanDispatch* vk) {
        if (!enableEmulatedEtc2()) {
            return false;
        }

        VkPhysicalDeviceFeatures feature;
        vk->vkGetPhysicalDeviceFeatures(physicalDevice, &feature);
        return !feature.textureCompressionETC2;
    }

    bool needEmulatedAstc(VkPhysicalDevice physicalDevice, VulkanDispatch* vk) EXCLUDES(mMutex) {
        if (!enableEmulatedAstc()) {
            return false;
        }

        VkPhysicalDeviceFeatures feature;
        vk->vkGetPhysicalDeviceFeatures(physicalDevice, &feature);
        if (!feature.textureCompressionASTC_LDR) {
            // Feature is not present, emulate
            return true;
        }

        // If the feature is present, check if it supports required features
        // on most commonly used formats.
        std::vector<VkFormat> formatsToCheck = {
            VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK,
            VK_FORMAT_ASTC_6x6_UNORM_BLOCK, VK_FORMAT_ASTC_6x6_SRGB_BLOCK,
            VK_FORMAT_ASTC_8x8_UNORM_BLOCK, VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
        const VkFormatFeatureFlags requiredTilingFeatures =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        for (auto format : formatsToCheck) {
            VkFormatProperties props;
            vk->vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &props);

            if ((props.linearTilingFeatures & requiredTilingFeatures) != requiredTilingFeatures ||
                (props.optimalTilingFeatures & requiredTilingFeatures) != requiredTilingFeatures) {
                // Linear tiling is not supported, emulate
                return true;
            }
        }
        return false;
    }

    bool needEmulatedProtectedMemory(VkPhysicalDevice /*physicalDevice*/, VulkanDispatch* /*vk*/) EXCLUDES(mMutex) {
        return m_vkEmulation->isProtectedMemoryEmulationEnabled();
    }

    void getSupportedFenceHandleTypes(VulkanDispatch* vk, VkPhysicalDevice physicalDevice,
                                      uint32_t* supportedFenceHandleTypes) {
        if (!m_vkEmulation->supportsExternalFenceCapabilities()) {
            return;
        }

        auto getPhysicalDeviceExternalFenceProperties =
            vk->vkGetPhysicalDeviceExternalFenceProperties
                ? vk->vkGetPhysicalDeviceExternalFenceProperties
                : vk->vkGetPhysicalDeviceExternalFencePropertiesKHR;
        if (!getPhysicalDeviceExternalFenceProperties) {
            return;
        }

        VkExternalFenceHandleTypeFlagBits handleTypes[] = {
            VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR,
            VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT,
            VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
        };

        for (auto handleType : handleTypes) {
            VkExternalFenceProperties externalFenceProps;
            externalFenceProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES;
            externalFenceProps.pNext = nullptr;

            VkPhysicalDeviceExternalFenceInfo externalFenceInfo = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO, nullptr, handleType};

            getPhysicalDeviceExternalFenceProperties(physicalDevice, &externalFenceInfo,
                                                     &externalFenceProps);

            if ((externalFenceProps.externalFenceFeatures &
                 (VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT)) == 0) {
                continue;
            }

            if ((externalFenceProps.externalFenceFeatures &
                 (VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT)) == 0) {
                continue;
            }

            *supportedFenceHandleTypes |= handleType;
        }
    }

    std::optional<BlobDescriptorType> exportMemoryHandle(struct DeviceInfo* deviceInfo,
                                                         VulkanDispatch* vk, VkDevice device,
                                                         VkDeviceMemory memory,
                                                         const MemoryInfo* info) {
        BlobDescriptorType ret;

        const auto extMemMode = m_vkEmulation->getExternalMemoryMode();
        switch (extMemMode) {
#if defined(__unix__) && !defined(__ANDROID__)
            case ExternalMemory::Mode::OpaqueFd:
            case ExternalMemory::Mode::DmaBuf: {
                if (!vk->vkGetMemoryFdKHR) {
                    GFXSTREAM_ERROR("%s: External memory function not supported.", __func__);
                    return std::nullopt;
                }
                VkMemoryGetFdInfoKHR memoryGetFdInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                    .pNext = nullptr,
                    .memory = memory,
                    .handleType = extMemMode == ExternalMemory::Mode::OpaqueFd
                                      ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                                      : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                };
                ret.streamHandleType = extMemMode == ExternalMemory::Mode::OpaqueFd
                                           ? STREAM_HANDLE_TYPE_MEM_OPAQUE_FD
                                           : STREAM_HANDLE_TYPE_MEM_DMABUF;

#if defined(__linux__)
                if (m_vkEmulation->supportsDmaBuf()) {
                    memoryGetFdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                    ret.streamHandleType = STREAM_HANDLE_TYPE_MEM_DMABUF;
                }
#endif

                int fd = -1;
                VkResult res = vk->vkGetMemoryFdKHR(device, &memoryGetFdInfo, &fd);
                if (res != VK_SUCCESS) {
                    GFXSTREAM_INFO("%s: vkGetMemoryFdKHR failed: %s", __func__,
                                   string_VkResult(res));
                    return std::nullopt;
                }

                ret.descriptor = ManagedDescriptor(fd);
                break;
            }
#endif
#ifdef _WIN32
            case ExternalMemory::Mode::OpaqueWin32: {
                if (!vk->vkGetMemoryWin32HandleKHR) {
                    GFXSTREAM_ERROR("%s: External memory function not supported.", __func__);
                    return std::nullopt;
                }
                VkMemoryGetWin32HandleInfoKHR memoryGetHandleInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
                    .pNext = nullptr,
                    .memory = memory,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                };
                ret.streamHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32;

                HANDLE handle;
                VkResult res = vk->vkGetMemoryWin32HandleKHR(device, &memoryGetHandleInfo, &handle);
                if (res != VK_SUCCESS) {
                    GFXSTREAM_INFO("%s: vkGetMemoryWin32HandleKHR failed: %s", __func__,
                                   string_VkResult(res));
                    return std::nullopt;
                }

                ret.descriptor = ManagedDescriptor(handle);
                break;
            }
#endif
#ifdef __ANDROID__
            case ExternalMemory::Mode::AndroidAHB: {
                if (info && info->boundColorBuffer.has_value()) {
                    auto dupHandleOpt =
                        m_vkEmulation->dupColorBufferExtMemoryHandle(*info->boundColorBuffer);
                    if (!dupHandleOpt) {
                        return std::nullopt;
                    }
                    return BlobDescriptorType{
                        .descriptor = dupHandleOpt->toBlobDescriptorValue(),
                        .streamHandleType = dupHandleOpt->streamHandleType,
                    };
                }
                if (!vk->vkGetMemoryAndroidHardwareBufferANDROID) {
                    GFXSTREAM_ERROR("%s: External memory function not supported.", __func__);
                    return std::nullopt;
                }
                VkMemoryGetAndroidHardwareBufferInfoANDROID getAhbInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                    .pNext = nullptr,
                    .memory = memory,
                };
                ret.streamHandleType = STREAM_HANDLE_TYPE_PLATFORM_AHB;

                AHardwareBuffer* exportHandle;
                VkResult res =
                    vk->vkGetMemoryAndroidHardwareBufferANDROID(device, &getAhbInfo, &exportHandle);
                if (res != VK_SUCCESS) {
                    GFXSTREAM_INFO("%s: vkGetMemoryAndroidHardwareBufferANDROID failed: %s",
                                   __func__, string_VkResult(res));
                    return std::nullopt;
                }

                ret.descriptor = reinterpret_cast<ExternalHandleType>(exportHandle);
                break;
            }
#endif
            default:
                GFXSTREAM_ERROR("%s: Unsupported external memory mode: %d", __func__, extMemMode);
                return std::nullopt;
        }

        return ret;
    }

    void getSupportedSemaphoreHandleTypes(VulkanDispatch* vk, VkPhysicalDevice physicalDevice,
                                          uint32_t* supportedBinarySemaphoreHandleTypes) {
        if (!m_vkEmulation->supportsExternalSemaphoreCapabilities()) {
            return;
        }

        auto getPhysicalDeviceExternalSemaphoreProperties =
            vk->vkGetPhysicalDeviceExternalSemaphoreProperties
                ? vk->vkGetPhysicalDeviceExternalSemaphoreProperties
                : vk->vkGetPhysicalDeviceExternalSemaphorePropertiesKHR;
        if (!getPhysicalDeviceExternalSemaphoreProperties) {
            return;
        }

        VkExternalSemaphoreHandleTypeFlagBits handleTypes[] = {
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR,
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };

        for (auto handleType : handleTypes) {
            VkExternalSemaphoreProperties externalSemaphoreProps;
            externalSemaphoreProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
            externalSemaphoreProps.pNext = nullptr;

            VkPhysicalDeviceExternalSemaphoreInfo externalSemaphoreInfo = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, nullptr, handleType};

            getPhysicalDeviceExternalSemaphoreProperties(
                physicalDevice, &externalSemaphoreInfo, &externalSemaphoreProps);

            if ((externalSemaphoreProps.externalSemaphoreFeatures &
                 (VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT)) == 0) {
                continue;
            }

            if ((externalSemaphoreProps.externalSemaphoreFeatures &
                 (VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) == 0) {
                continue;
            }

            *supportedBinarySemaphoreHandleTypes |= handleType;
        }
    }

    bool supportsSwapchainMaintenance1(VkPhysicalDevice physicalDevice, VulkanDispatch* vk) {
        bool hasGetPhysicalDeviceFeatures2 = false;
        bool hasGetPhysicalDeviceFeatures2KHR = false;

        {
            std::lock_guard<std::mutex> lock(mMutex);

            auto* physdevInfo = gfxstream::base::find(mPhysdevInfo, physicalDevice);
            if (!physdevInfo) {
                return false;
            }

            auto* instanceInfo = gfxstream::base::find(mInstanceInfo, physdevInfo->instance);
            if (!instanceInfo) {
                return false;
            }

            if (instanceInfo->apiVersion >= VK_MAKE_VERSION(1, 1, 0) &&
                physdevInfo->props.apiVersion >= VK_MAKE_VERSION(1, 1, 0)) {
                hasGetPhysicalDeviceFeatures2 = true;
            } else if (hasInstanceExtension(physdevInfo->instance,
                                            VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
                hasGetPhysicalDeviceFeatures2KHR = true;
            } else {
                return false;
            }
        }

        VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT swapchainMaintenance1Features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT,
            .pNext = nullptr,
            .swapchainMaintenance1 = VK_FALSE,
        };
        VkPhysicalDeviceFeatures2 features2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &swapchainMaintenance1Features,
        };
        if (hasGetPhysicalDeviceFeatures2 && vk->vkGetPhysicalDeviceFeatures2) {
            vk->vkGetPhysicalDeviceFeatures2(physicalDevice, &features2);
        } else if (hasGetPhysicalDeviceFeatures2KHR && vk->vkGetPhysicalDeviceFeatures2KHR) {
            vk->vkGetPhysicalDeviceFeatures2KHR(physicalDevice, &features2);
        } else {
            return false;
        }

        return swapchainMaintenance1Features.swapchainMaintenance1 == VK_TRUE;
    }

    bool isEmulatedCompressedTexture(VkFormat format, VkPhysicalDevice physicalDevice,
                                     VulkanDispatch* vk) EXCLUDES(mMutex) {
        return (isEtc2(format) && needEmulatedEtc2(physicalDevice, vk)) ||
               (isAstc(format) && needEmulatedAstc(physicalDevice, vk));
    }

    static const VkFormatFeatureFlags kEmulatedTextureBufferFeatureMask =
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

    static const VkFormatFeatureFlags kEmulatedTextureOptimalTilingMask =
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

    void maskFormatPropertiesForEmulatedTextures(VkFormatProperties* pFormatProp) {
        pFormatProp->linearTilingFeatures &= kEmulatedTextureBufferFeatureMask;
        pFormatProp->optimalTilingFeatures &= kEmulatedTextureOptimalTilingMask;
        pFormatProp->bufferFeatures &= kEmulatedTextureBufferFeatureMask;
    }

    void maskFormatPropertiesForEmulatedTextures(VkFormatProperties2* pFormatProp) {
        pFormatProp->formatProperties.linearTilingFeatures &= kEmulatedTextureBufferFeatureMask;
        pFormatProp->formatProperties.optimalTilingFeatures &= kEmulatedTextureOptimalTilingMask;
        pFormatProp->formatProperties.bufferFeatures &= kEmulatedTextureBufferFeatureMask;
    }

    static const VkFormatFeatureFlags kSupportedFormatFeatureFlags =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT |
        VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT |
        VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT |
        VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_CHROMA_RECONSTRUCTION_EXPLICIT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_CHROMA_RECONSTRUCTION_EXPLICIT_FORCEABLE_BIT |
        VK_FORMAT_FEATURE_DISJOINT_BIT |
        VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT |
        VK_FORMAT_FEATURE_FRAGMENT_DENSITY_MAP_BIT_EXT;

    static const VkFormatFeatureFlags2 kSupportedFormatFeatureFlags2 =
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT |
        VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_ATOMIC_BIT |
        VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_2_BLIT_DST_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_MINMAX_BIT |
        VK_FORMAT_FEATURE_2_MIDPOINT_CHROMA_SAMPLES_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_YCBCR_CONVERSION_SEPARATE_RECONSTRUCTION_FILTER_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_YCBCR_CONVERSION_CHROMA_RECONSTRUCTION_EXPLICIT_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_YCBCR_CONVERSION_CHROMA_RECONSTRUCTION_EXPLICIT_FORCEABLE_BIT |
        VK_FORMAT_FEATURE_2_DISJOINT_BIT |
        VK_FORMAT_FEATURE_2_COSITED_CHROMA_SAMPLES_BIT |
        VK_FORMAT_FEATURE_2_FRAGMENT_DENSITY_MAP_BIT_EXT |
        VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT |
        VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT;

    void maskFormatPropertiesForUnsupportedExtensions(VkFormatProperties* pFormatProp) {
        pFormatProp->linearTilingFeatures &= kSupportedFormatFeatureFlags;
        pFormatProp->optimalTilingFeatures &= kSupportedFormatFeatureFlags;
        pFormatProp->bufferFeatures &= kSupportedFormatFeatureFlags;
    }

    void maskFormatPropertiesForUnsupportedExtensions(VkFormatProperties2* pFormatProp) {
        maskFormatPropertiesForUnsupportedExtensions(&pFormatProp->formatProperties);
        VkFormatProperties3* formatProps3 = vk_find_struct<VkFormatProperties3>(pFormatProp);
        if (formatProps3) {
            formatProps3->linearTilingFeatures &= kSupportedFormatFeatureFlags2;
            formatProps3->optimalTilingFeatures &= kSupportedFormatFeatureFlags2;
            formatProps3->bufferFeatures &= kSupportedFormatFeatureFlags2;
        }
    }

    void clearFormatProperties(VkFormatProperties* pFormatProp) { *pFormatProp = {}; }

    void clearFormatProperties(VkFormatProperties2* pFormatProp) {
        pFormatProp->formatProperties = {};
        VkFormatProperties3* formatProps3 = vk_find_struct<VkFormatProperties3>(pFormatProp);
        if (formatProps3) {
            formatProps3->linearTilingFeatures = 0;
            formatProps3->optimalTilingFeatures = 0;
            formatProps3->bufferFeatures = 0;
        }
    }

    VkResult CheckImageFormatPropertiesForUnsupportedExtensions(
        VulkanDispatch* vk, VkPhysicalDevice physicalDevice, VkFormat format, VkImageTiling tiling,
        VkImageUsageFlags usage, VkImageCreateFlags flags,
        VkImageFormatProperties* pImageFormatProperties) {
        if (isAstcHdr(format) && needEmulatedAstc(physicalDevice, vk)) {
            memset(pImageFormatProperties, 0, sizeof(VkImageFormatProperties));
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        // vkGetPhysicalDeviceFormatProperties(2) and vkGetPhysicalDeviceImageFormatProperties(2)
        // are VkPhysicalDevice-level queries made before vkCreateDevice, so a host driver may
        // advertise format features and image format support for device extensions supported by the
        // host physical device (such as VK_NV_linear_color_attachment) even when those extensions
        // are not exposed to the guest or explicitly enabled on the host VkDevice.
        //
        // Specifically, host drivers supporting VK_NV_linear_color_attachment may return VK_SUCCESS
        // from vkGetPhysicalDeviceImageFormatProperties(2) for VK_IMAGE_TILING_LINEAR with
        // VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT while setting
        // VK_FORMAT_FEATURE_2_LINEAR_COLOR_ATTACHMENT_BIT_NV instead of
        // VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT in linearTilingFeatures (e.g. for
        // VK_FORMAT_R8G8B8A8_UNORM). Since Gfxstream does not expose VK_NV_linear_color_attachment
        // to the guest, reject linear color attachment usage when the core
        // VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT is not present in linearTilingFeatures.
        if (tiling == VK_IMAGE_TILING_LINEAR && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
            !(flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) {
            VkFormatProperties formatProps = {};
            vk->vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &formatProps);
            if (!(formatProps.linearTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
                memset(pImageFormatProperties, 0, sizeof(VkImageFormatProperties));
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
        }
        return VK_SUCCESS;
    }

    void maskImageFormatPropertiesForEmulatedTextures(VkImageFormatProperties* pProperties) {
        // dEQP-VK.api.info.image_format_properties.2d.optimal#etc2_r8g8b8_unorm_block
        pProperties->sampleCounts &= VK_SAMPLE_COUNT_1_BIT;
    }

    template <class VkFormatProperties1or2>
    void getPhysicalDeviceFormatPropertiesCore(
        std::function<void(VkPhysicalDevice, VkFormat, VkFormatProperties1or2*)>
            getPhysicalDeviceFormatPropertiesFunc,
        VulkanDispatch* vk, VkPhysicalDevice physicalDevice, VkFormat format,
        VkFormatProperties1or2* pFormatProperties) EXCLUDES(mMutex) {
        if (isAstcHdr(format) && needEmulatedAstc(physicalDevice, vk)) {
            clearFormatProperties(pFormatProperties);
            return;
        }
        if (isEmulatedCompressedTexture(format, physicalDevice, vk)) {
            getPhysicalDeviceFormatPropertiesFunc(
                physicalDevice, CompressedImageInfo::getOutputFormat(format),
                pFormatProperties);
            maskFormatPropertiesForEmulatedTextures(pFormatProperties);
            maskFormatPropertiesForUnsupportedExtensions(pFormatProperties);
            return;
        }
        getPhysicalDeviceFormatPropertiesFunc(physicalDevice, format, pFormatProperties);
        maskFormatPropertiesForUnsupportedExtensions(pFormatProperties);
    }

    template <typename VkHandleToInfoMap,
              typename VkHandleType = typename std::decay_t<VkHandleToInfoMap>::key_type>
    void extractInfosWithDeviceInto(VkDevice device, VkHandleToInfoMap& inputMap,
                                    VkHandleToInfoMap& outputMap) {
        for (auto it = inputMap.begin(); it != inputMap.end();) {
            // "Extracting a node invalidates only the iterators to the extracted element ..."
            auto current = it++;

            auto& info = current->second;
            if (info.device == device) {
                outputMap.insert(inputMap.extract(current));
            }
        }
    }

    void extractDeviceAndDependenciesLocked(VkDevice device,
                                            InstanceObjects::DeviceObjects& deviceObjects) REQUIRES(mMutex) {
        extractInfosWithDeviceInto(device, mBufferInfo, deviceObjects.buffers);
        extractInfosWithDeviceInto(device, mCommandBufferInfo, deviceObjects.commandBuffers);
        extractInfosWithDeviceInto(device, mCommandPoolInfo, deviceObjects.commandPools);
        extractInfosWithDeviceInto(device, mDescriptorPoolInfo, deviceObjects.descriptorPools);
        extractInfosWithDeviceInto(device, mDescriptorSetInfo, deviceObjects.descriptorSets);
        extractInfosWithDeviceInto(device, mDescriptorSetLayoutInfo,
                                   deviceObjects.descriptorSetLayouts);
        extractInfosWithDeviceInto(device, mDescriptorUpdateTemplateInfo,
                                   deviceObjects.descriptorUpdateTemplates);
        extractInfosWithDeviceInto(device, mMemoryInfo, deviceObjects.memories);
        extractInfosWithDeviceInto(device, mFenceInfo, deviceObjects.fences);
        extractInfosWithDeviceInto(device, mFramebufferInfo, deviceObjects.framebuffers);
        extractInfosWithDeviceInto(device, mImageInfo, deviceObjects.images);
        extractInfosWithDeviceInto(device, mImageViewInfo, deviceObjects.imageViews);
        extractInfosWithDeviceInto(device, mBufferViewInfo, deviceObjects.bufferViews);
        extractInfosWithDeviceInto(device, mPipelineCacheInfo, deviceObjects.pipelineCaches);
        extractInfosWithDeviceInto(device, mPipelineLayoutInfo, deviceObjects.pipelineLayouts);
        extractInfosWithDeviceInto(device, mPipelineInfo, deviceObjects.pipelines);
        extractInfosWithDeviceInto(device, mQueueInfo, deviceObjects.queues);
        extractInfosWithDeviceInto(device, mRenderPassInfo, deviceObjects.renderPasses);
        extractInfosWithDeviceInto(device, mSamplerInfo, deviceObjects.samplers);
        extractInfosWithDeviceInto(device, mEventInfo, deviceObjects.events);
        extractInfosWithDeviceInto(device, mQueryPoolInfo, deviceObjects.queryPools);
        extractInfosWithDeviceInto(device, mSemaphoreInfo, deviceObjects.semaphores);
        extractInfosWithDeviceInto(device, mShaderModuleInfo, deviceObjects.shaderModules);
        extractInfosWithDeviceInto(device, mSamplerYcbcrConversionInfo, deviceObjects.samplerYcbcrConversions);
        extractInfosWithDeviceInto(device, mExportedSemaphoreSyncs,
                                   deviceObjects.exportedSemaphoreSyncs);
        if (auto& waitState = deviceObjects.device.mapped().asyncWaitState) {
            std::lock_guard<std::mutex> waitLock(waitState->mutex);
            waitState->closing = true;
            waitState->cv.notify_all();
        }
    }

    void extractInstanceAndDependenciesLocked(VkInstance instance, InstanceObjects& objects)
        REQUIRES(mMutex) {
        auto instanceInfoIt = mInstanceInfo.find(instance);
        if (instanceInfoIt == mInstanceInfo.end()) return;

        objects.instance = mInstanceInfo.extract(instanceInfoIt);

        for (auto it = mDeviceInfo.begin(); it != mDeviceInfo.end();) {
            // "Extracting a node invalidates only the iterators to the extracted element ..."
            auto current = it++;
            VkDevice device = current->first;
            auto* physDevInfo = gfxstream::base::find(mPhysdevInfo, current->second.physicalDevice);
            if (physDevInfo && physDevInfo->instance == instance) {
                InstanceObjects::DeviceObjects& deviceObjects = objects.devices.emplace_back();
                deviceObjects.device = mDeviceInfo.extract(current);
                extractDeviceAndDependenciesLocked(device, deviceObjects);
            }
        }

        for (auto it = mPhysdevInfo.begin(); it != mPhysdevInfo.end();) {
            if (it->second.instance == instance) {
                it = mPhysdevInfo.erase(it);
            } else {
                // Only increment if not erased
                it++;
            }
        }
    }

    void destroyDeviceObjects(InstanceObjects::DeviceObjects& deviceObjects) {
            VkDevice device = deviceObjects.device.key();
            DeviceInfo& deviceInfo = deviceObjects.device.mapped();
            VulkanDispatch* deviceDispatch = dispatch_VkDevice(deviceInfo.boxed);

            cancelSyncFdFences(device, deviceObjects.fences);

            // https://bugs.chromium.org/p/chromium/issues/detail?id=1074600
            // it's important to idle the device before destroying it!
            VkResult res = deviceDispatch->vkDeviceWaitIdle(device);

            // cancelSyncFdFences() above marked this device's fences kDestroyed, which wakes
            // every waiter on their FenceInfo::WaitState. Wait for the async device waits.
            if (deviceInfo.asyncWaitState) {
                std::unique_lock<std::mutex> waitLock(deviceInfo.asyncWaitState->mutex);
                deviceInfo.asyncWaitState->cv.wait(
                    waitLock, [&] { return deviceInfo.asyncWaitState->activeOps == 0; });
            }

            if (res != VK_SUCCESS && res != VK_ERROR_DEVICE_LOST) {
                // Something went wrong.. Skip destroying the vulkan objects of the device
                // to avoid further issues, but keep global counters and pool guards consistent
                // since `deviceObjects` has already been extracted from global maps, and still
                // tear down any direct-mapped VM memory slots before ~DeviceObjects() frees owned
                // host backing and clean up mDirectMappedGpas.
                for (auto& [image, imageInfo] : deviceObjects.images) {
                    if (std::holds_alternative<ImageInfo::ShadowedImageMemory>(
                            imageInfo.memoryState)) {
                        imageInfo.memoryState = std::monostate{};
                        decrementShadowedImageCount();
                    }
                }
                for (auto& [queueFamilyIdx, syncPool] : deviceInfo.shadowSyncPools) {
                    if (!syncPool) {
                        continue;
                    }
                    std::lock_guard<std::mutex> poolLock(syncPool->mutex);
                    syncPool->destroyed = true;
                }
                GFXSTREAM_ERROR(
                    "Cannot destroy Vulkan device and objects. "
                    "vkDeviceWaitIdle failed with %s [%d].",
                    string_VkResult(res), res);
                for (auto& [memory, memoryInfo] : deviceObjects.memories) {
                    if (memoryInfo.directMapped) {
                        unmapDirectMappedMemory(memoryInfo);
                    }
                }
                return;
            }
            if (res == VK_ERROR_DEVICE_LOST) {
                // Per the Vulkan spec ("Loss of a Device"), all commands submitted to a lost
                // device are considered complete, so child objects and the VkDevice itself must
                // still be destroyed to release host and GPU memory.
                GFXSTREAM_WARNING(
                    "vkDeviceWaitIdle returned VK_ERROR_DEVICE_LOST; continuing cleanup of "
                    "VkDevice:%p and its objects.",
                    device);
            }

            LOG_CALLS_VERBOSE("%s: %zu semaphores.", __func__, deviceObjects.semaphores.size());
            for (auto& [semaphore, semaphoreInfo] : deviceObjects.semaphores) {
                destroySemaphoreWithExclusiveInfo(device, deviceDispatch, semaphore, deviceInfo,
                                                  semaphoreInfo);
                delete_VkSemaphore(semaphoreInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu samplers.", __func__, deviceObjects.samplers.size());
            for (auto& [sampler, samplerInfo] : deviceObjects.samplers) {
                destroySamplerWithExclusiveInfo(device, deviceDispatch, sampler, samplerInfo);
                delete_VkSampler(samplerInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu events.", __func__, deviceObjects.events.size());
            for (auto& [event, eventInfo] : deviceObjects.events) {
                destroyEventWithExclusiveInfo(device, deviceDispatch, event, eventInfo);
                delete_VkEvent(eventInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu buffers.", __func__, deviceObjects.buffers.size());
            for (auto& [buffer, bufferInfo] : deviceObjects.buffers) {
                destroyBufferWithExclusiveInfo(device, deviceDispatch, buffer, bufferInfo);
                delete_VkBuffer(bufferInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu imageViews.", __func__, deviceObjects.imageViews.size());
            for (auto& [imageView, imageViewInfo] : deviceObjects.imageViews) {
                destroyImageViewWithExclusiveInfo(device, deviceDispatch, imageView, imageViewInfo);
                delete_VkImageView(imageViewInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu bufferViews.", __func__, deviceObjects.bufferViews.size());
            for (auto& [bufferView, bufferViewInfo] : deviceObjects.bufferViews) {
                destroyBufferViewWithExclusiveInfo(device, deviceDispatch, bufferView,
                                                   bufferViewInfo);
                delete_VkBufferView(bufferViewInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu images.", __func__, deviceObjects.images.size());
            for (auto& [image, imageInfo] : deviceObjects.images) {
                destroyImageWithExclusiveInfo(device, deviceDispatch, image, imageInfo,
                                              /*deviceOpTracker=*/nullptr);
                delete_VkImage(imageInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu memories.", __func__, deviceObjects.memories.size());
            for (auto& [memory, memoryInfo] : deviceObjects.memories) {
                destroyMemoryWithExclusiveInfo(device, deviceDispatch, memory, memoryInfo,
                                               /*deviceOpTracker=*/nullptr);
                delete_VkDeviceMemory(memoryInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu commandBuffers.", __func__, deviceObjects.commandBuffers.size());
            for (auto& [commandBuffer, commandBufferInfo] : deviceObjects.commandBuffers) {
                freeCommandBufferWithExclusiveInfos(device, deviceDispatch, commandBuffer,
                                                    commandBufferInfo, deviceObjects.commandPools);
                delete_VkCommandBuffer(commandBufferInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu commandPools.", __func__, deviceObjects.commandPools.size());
            for (auto& [commandPool, commandPoolInfo] : deviceObjects.commandPools) {
                destroyCommandPoolWithExclusiveInfo(device, deviceDispatch, commandPool,
                                                    commandPoolInfo, deviceObjects.commandBuffers);
                delete_VkCommandPool(commandPoolInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu queryPools.", __func__, deviceObjects.queryPools.size());
            for (auto& [queryPool, queryPoolInfo] : deviceObjects.queryPools) {
                destroyQueryPoolWithExclusiveInfo(device, deviceDispatch, queryPool, queryPoolInfo);
                delete_VkQueryPool(queryPoolInfo.boxed);
            }

            for (auto& [queueFamilyIdx, syncPool] : deviceInfo.shadowSyncPools) {
                if (!syncPool) {
                    continue;
                }
                std::lock_guard<std::mutex> poolLock(syncPool->mutex);
                syncPool->destroyed = true;
                if (syncPool->pool != VK_NULL_HANDLE && deviceDispatch &&
                    deviceDispatch->vkDestroyCommandPool) {
                    deviceDispatch->vkDestroyCommandPool(device, syncPool->pool, nullptr);
                    syncPool->pool = VK_NULL_HANDLE;
                }
                syncPool->inFlight.clear();
                syncPool->freeList.clear();
            }
            deviceInfo.shadowSyncPools.clear();

            LOG_CALLS_VERBOSE("%s: %zu descriptorUpdateTemplates.", __func__,
                              deviceObjects.descriptorUpdateTemplates.size());
            for (auto& [descriptorUpdateTemplate, templateInfo] :
                 deviceObjects.descriptorUpdateTemplates) {
                destroyDescriptorUpdateTemplateWithExclusiveInfo(
                    device, deviceDispatch, descriptorUpdateTemplate, templateInfo);
                delete_VkDescriptorUpdateTemplate(templateInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu descriptorPools.", __func__, deviceObjects.descriptorPools.size());
            for (auto& [descriptorPool, descriptorPoolInfo] : deviceObjects.descriptorPools) {
                destroyDescriptorPoolWithExclusiveInfo(device, deviceDispatch, descriptorPool,
                                                       descriptorPoolInfo,
                                                       deviceObjects.descriptorSets);
                delete_VkDescriptorPool(descriptorPoolInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu descriptorSetLayouts.", __func__, deviceObjects.descriptorSetLayouts.size());
            for (auto& [descriptorSetLayout, descriptorSetLayoutInfo] :
                 deviceObjects.descriptorSetLayouts) {
                destroyDescriptorSetLayoutWithExclusiveInfo(
                    device, deviceDispatch, descriptorSetLayout, descriptorSetLayoutInfo);
                delete_VkDescriptorSetLayout(descriptorSetLayoutInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu samplerYcbcrConversions.", __func__,
                              deviceObjects.samplerYcbcrConversions.size());
            for (auto& [ycbcrConversion, ycbcrConversionInfo] :
                 deviceObjects.samplerYcbcrConversions) {
                destroySamplerYcbcrConversionWithExclusiveInfo(
                    device, deviceDispatch, ycbcrConversion, ycbcrConversionInfo);
                delete_VkSamplerYcbcrConversion(ycbcrConversionInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu shaderModules.", __func__, deviceObjects.shaderModules.size());
            for (auto& [shaderModule, shaderModuleInfo] : deviceObjects.shaderModules) {
                destroyShaderModuleWithExclusiveInfo(device, deviceDispatch, shaderModule,
                                                     shaderModuleInfo);
                delete_VkShaderModule(shaderModuleInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu pipelines.", __func__, deviceObjects.pipelines.size());
            for (auto& [pipeline, pipelineInfo] : deviceObjects.pipelines) {
                destroyPipelineWithExclusiveInfo(device, deviceDispatch, pipeline, pipelineInfo);
                delete_VkPipeline(pipelineInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu pipelineCaches.", __func__, deviceObjects.pipelineCaches.size());
            for (auto& [pipelineCache, pipelineCacheInfo] : deviceObjects.pipelineCaches) {
                destroyPipelineCacheWithExclusiveInfo(device, deviceDispatch, pipelineCache,
                                                      pipelineCacheInfo);
                delete_VkPipelineCache(pipelineCacheInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu pipelineLayouts.", __func__, deviceObjects.pipelineLayouts.size());
            for (auto& [pipelineLayout, pipelineLayoutInfo] : deviceObjects.pipelineLayouts) {
                destroyPipelineLayoutWithExclusiveInfo(device, deviceDispatch, pipelineLayout,
                                                       pipelineLayoutInfo);
                delete_VkPipelineLayout(pipelineLayoutInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu framebuffers.", __func__, deviceObjects.framebuffers.size());
            for (auto& [framebuffer, framebufferInfo] : deviceObjects.framebuffers) {
                destroyFramebufferWithExclusiveInfo(device, deviceDispatch, framebuffer,
                                                    framebufferInfo);
                delete_VkFramebuffer(framebufferInfo.boxed);
            }

            LOG_CALLS_VERBOSE("%s: %zu renderPasses.", __func__, deviceObjects.renderPasses.size());
            for (auto& [renderPass, renderPassInfo] : deviceObjects.renderPasses) {
                destroyRenderPassWithExclusiveInfo(device, deviceDispatch, renderPass,
                                                   renderPassInfo);
                delete_VkRenderPass(renderPassInfo.boxed);
            }

            deviceObjects.exportedSemaphoreSyncs.clear();

            destroyDeviceWithExclusiveInfo(device, deviceInfo, deviceObjects.fences,
                                           deviceObjects.queues);
            if (res == VK_ERROR_DEVICE_LOST || isWaitStateDeviceLost(deviceInfo.asyncWaitState)) {
                mDeviceLostLogged.store(false, std::memory_order_release);
            }
    }

    void destroyInstanceObjects(InstanceObjects& objects) {
        VkInstance instance = objects.instance.key();
        InstanceInfo& instanceInfo = objects.instance.mapped();
        LOG_CALLS_VERBOSE(
            "destroyInstanceObjects called for instance (application:'%s', engine:'%s') with %d "
            "devices.",
            instanceInfo.applicationName.c_str(), instanceInfo.engineName.c_str(),
            objects.devices.size());

        for (InstanceObjects::DeviceObjects& deviceObjects : objects.devices) {
            destroyDeviceObjects(deviceObjects);
        }

        auto* vk = dispatch_VkInstance(instanceInfo.boxed);
        if (instanceInfo.debugMessenger != VK_NULL_HANDLE) {
            if (vk && vk->vkDestroyDebugUtilsMessengerEXT) {
                vk->vkDestroyDebugUtilsMessengerEXT(instance, instanceInfo.debugMessenger, nullptr);
            }
        }

        if (vk && vk->vkDestroyInstance) {
            vk->vkDestroyInstance(instance, nullptr);
        } else if (m_vk && m_vk->vkDestroyInstance) {
            m_vk->vkDestroyInstance(instance, nullptr);
        }
        GFXSTREAM_INFO("Destroyed VkInstance:%p for application:'%s' engine:'%s'.", instance,
                       instanceInfo.applicationName.c_str(), instanceInfo.engineName.c_str());

#ifdef CONFIG_AEMU
        if (m_vkEmulation && m_vkEmulation->getGlobalState()) {
            m_vkEmulation->getGlobalState()->unregisterVulkanInstance((uint64_t)instance);
        }
#endif
        // The boxed physical devices are owned by the instance; release them
        // together with it.
        for (Boxed<VkPhysicalDevice> boxedPhysicalDevice : instanceInfo.boxedPhysicalDevices) {
            delete_VkPhysicalDevice(boxedPhysicalDevice);
        }
        delete_VkInstance(instanceInfo.boxed);
        LOG_CALLS_VERBOSE("destroyInstanceObjects: finished.");

        // Log handle count when call logging is enabled to be able to catch any leaks
        GFXSTREAM_VERBOSE("%s: Global boxed handles count = %llu", __func__,
                          sBoxedHandleManager.getHandlesCount());
    }

    bool descriptorTypeContainsImage(VkDescriptorType descType) {
        return (descType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
               (descType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) ||
               (descType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) ||
               (descType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT);
    }

    bool descriptorTypeContainsSampler(VkDescriptorType descType) {
        return (descType == VK_DESCRIPTOR_TYPE_SAMPLER) ||
               (descType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    }

    bool isDescriptorTypeInlineUniformBlock(VkDescriptorType descType) {
        return descType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK_EXT;
    }

    bool isDescriptorTypeAccelerationStructure(VkDescriptorType descType) {
        return descType == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    }

    int descriptorDependencyObjectCount(VkDescriptorType descType) {
        switch (descType) {
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                return 2;
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            case VK_DESCRIPTOR_TYPE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                return 1;
            default:
                return 0;
        }
    }

    void registerDescriptorUpdateTemplate(VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                          const DescriptorUpdateTemplateInfo& info) {
        std::lock_guard<std::mutex> lock(mMutex);
        mDescriptorUpdateTemplateInfo[descriptorUpdateTemplate] = info;
    }

    void unregisterDescriptorUpdateTemplate(VkDescriptorUpdateTemplate descriptorUpdateTemplate) {
        std::lock_guard<std::mutex> lock(mMutex);
        mDescriptorUpdateTemplateInfo.erase(descriptorUpdateTemplate);
    }

    VulkanDispatch* m_vk;
    VkEmulation* m_vkEmulation;
    VkMemoryAllocationHelper mMemoryAllocationHelper;
    gfxstream::host::RenderDocWithMultipleVkInstances* mRenderDocWithMultipleVkInstances = nullptr;
    bool mSnapshotsEnabled = false;
    bool mBatchedDescriptorSetUpdateEnabled = false;
    bool mGuestVulkanOnly = false;
    bool mDisableSparseBindingSupport = false;
    bool mVkCleanupEnabled = true;
    bool mLogging = false;
    bool mVerbosePrints = false;
    bool mUseOldMemoryCleanupPath = false;

    std::mutex mMutex;

    bool isBindingFeasibleForAlloc(const DescriptorPoolInfo::PoolState& poolState,
                                   const VkDescriptorSetLayoutBinding& binding) {
        if (binding.descriptorCount && (poolState.type != binding.descriptorType)) {
            return false;
        }

        uint32_t availDescriptorCount = poolState.descriptorCount - poolState.used;

        if (availDescriptorCount < binding.descriptorCount) {
            return false;
        }

        return true;
    }

    bool isBindingFeasibleForFree(const DescriptorPoolInfo::PoolState& poolState,
                                  const VkDescriptorSetLayoutBinding& binding) {
        if (poolState.type != binding.descriptorType) return false;
        if (poolState.used < binding.descriptorCount) return false;
        return true;
    }

    void allocBindingFeasible(const VkDescriptorSetLayoutBinding& binding,
                              DescriptorPoolInfo::PoolState& poolState) {
        poolState.used += binding.descriptorCount;
    }

    void freeBindingFeasible(const VkDescriptorSetLayoutBinding& binding,
                             DescriptorPoolInfo::PoolState& poolState) {
        poolState.used -= binding.descriptorCount;
    }

    VkResult validateDescriptorSetAllocLocked(const VkDescriptorSetAllocateInfo* pAllocateInfo)
        REQUIRES(mMutex) {
        auto* poolInfo = gfxstream::base::find(mDescriptorPoolInfo, pAllocateInfo->descriptorPool);
        if (!poolInfo) return VK_ERROR_INITIALIZATION_FAILED;

        // Check the number of sets available.
        auto setsAvailable = poolInfo->maxSets - poolInfo->usedSets;

        if (setsAvailable < pAllocateInfo->descriptorSetCount) {
            return VK_ERROR_OUT_OF_POOL_MEMORY;
        }

        // Perform simulated allocation and error out with
        // VK_ERROR_OUT_OF_POOL_MEMORY if it fails.
        std::vector<DescriptorPoolInfo::PoolState> poolCopy = poolInfo->pools;

        const auto* varDescCountAllocInfo =
            vk_find_struct<VkDescriptorSetVariableDescriptorCountAllocateInfo>(pAllocateInfo);

        for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; ++i) {
            auto setLayoutInfo =
                gfxstream::base::find(mDescriptorSetLayoutInfo, pAllocateInfo->pSetLayouts[i]);
            if (!setLayoutInfo) return VK_ERROR_INITIALIZATION_FAILED;

            const uint32_t* varCount =
                (varDescCountAllocInfo && varDescCountAllocInfo->descriptorSetCount > i &&
                 varDescCountAllocInfo->pDescriptorCounts)
                    ? &varDescCountAllocInfo->pDescriptorCounts[i]
                    : nullptr;
            auto effectiveBindings = getEffectiveLayoutBindings(*setLayoutInfo, varCount);

            for (const auto& binding : effectiveBindings) {
                if (binding.descriptorCount == 0) continue;
                bool success = false;
                for (auto& pool : poolCopy) {
                    if (!isBindingFeasibleForAlloc(pool, binding)) continue;

                    success = true;
                    allocBindingFeasible(binding, pool);
                    break;
                }

                if (!success) {
                    return VK_ERROR_OUT_OF_POOL_MEMORY;
                }
            }
        }
        return VK_SUCCESS;
    }

    void applyDescriptorSetAllocationLocked(
        DescriptorPoolInfo& poolInfo, const std::vector<VkDescriptorSetLayoutBinding>& bindings) {
        ++poolInfo.usedSets;
        for (const auto& binding : bindings) {
            if (binding.descriptorCount == 0) continue;
            for (auto& pool : poolInfo.pools) {
                if (!isBindingFeasibleForAlloc(pool, binding)) continue;
                allocBindingFeasible(binding, pool);
                break;
            }
        }
    }

    void removeDescriptorSetAllocationLocked(
        DescriptorPoolInfo& poolInfo, const std::vector<VkDescriptorSetLayoutBinding>& bindings) {
        --poolInfo.usedSets;
        for (const auto& binding : bindings) {
            if (binding.descriptorCount == 0) continue;
            for (auto& pool : poolInfo.pools) {
                if (!isBindingFeasibleForFree(pool, binding)) continue;
                freeBindingFeasible(binding, pool);
                break;
            }
        }
    }

    void decrementShadowedImageCount() {
        uint32_t current = mShadowedImageCount.load(std::memory_order_acquire);
        while (current > 0 && !mShadowedImageCount.compare_exchange_weak(
                                  current, current - 1, std::memory_order_acq_rel,
                                  std::memory_order_acquire)) {
        }
    }

    std::atomic<uint64_t> mNextHostBlobId{1};
    std::atomic<bool> mDeviceLostLogged{false};
    // Number of live VkImages currently backed by ImageInfo::ShadowedImageMemory.
    std::atomic<uint32_t> mShadowedImageCount{0};
    // Set to true once any descriptor set layout with UPDATE_AFTER_BIND has been created.
    std::atomic<bool> mHasUpdateAfterBind{false};

    // Info tracking for vulkan objects
    std::unordered_map<VkInstance, InstanceInfo> mInstanceInfo GUARDED_BY(mMutex);
    std::unordered_map<VkPhysicalDevice, PhysicalDeviceInfo> mPhysdevInfo GUARDED_BY(mMutex);
    std::unordered_map<VkDevice, DeviceInfo> mDeviceInfo GUARDED_BY(mMutex);

    // Device objects
    std::unordered_map<VkBuffer, BufferInfo> mBufferInfo GUARDED_BY(mMutex);
    std::unordered_map<VkCommandBuffer, CommandBufferInfo> mCommandBufferInfo GUARDED_BY(mMutex);
    std::unordered_map<VkCommandPool, CommandPoolInfo> mCommandPoolInfo GUARDED_BY(mMutex);
    std::unordered_map<VkDescriptorPool, DescriptorPoolInfo> mDescriptorPoolInfo GUARDED_BY(mMutex);
    std::unordered_map<VkDescriptorSet, DescriptorSetInfo> mDescriptorSetInfo GUARDED_BY(mMutex);
    std::unordered_map<VkDescriptorSetLayout, DescriptorSetLayoutInfo> mDescriptorSetLayoutInfo
        GUARDED_BY(mMutex);
    std::unordered_map<VkDescriptorUpdateTemplate, DescriptorUpdateTemplateInfo>
        mDescriptorUpdateTemplateInfo GUARDED_BY(mMutex);
    std::unordered_map<VkDeviceMemory, MemoryInfo> mMemoryInfo GUARDED_BY(mMutex);
    // Leaf lock protecting live/in-teardown direct-mapped GPA ranges. May be
    // taken inside or outside mMutex, and must never be held across VM or
    // address-space callbacks.
    std::mutex mDirectMappedGpasMutex;
    std::map<uint64_t, std::shared_ptr<DirectMapState>> mDirectMappedGpas
        GUARDED_BY(mDirectMappedGpasMutex);
    std::unordered_map<VkFence, FenceInfo> mFenceInfo GUARDED_BY(mMutex);
    std::unordered_map<VkFramebuffer, FramebufferInfo> mFramebufferInfo GUARDED_BY(mMutex);
    std::unordered_map<VkImage, ImageInfo> mImageInfo GUARDED_BY(mMutex);
    std::unordered_map<VkImageView, ImageViewInfo> mImageViewInfo GUARDED_BY(mMutex);
    std::unordered_map<VkBufferView, BufferViewInfo> mBufferViewInfo GUARDED_BY(mMutex);
    std::unordered_map<VkPipeline, PipelineInfo> mPipelineInfo GUARDED_BY(mMutex);
    std::unordered_map<VkPipelineCache, PipelineCacheInfo> mPipelineCacheInfo GUARDED_BY(mMutex);
    std::unordered_map<VkPipelineLayout, PipelineLayoutInfo> mPipelineLayoutInfo GUARDED_BY(mMutex);
    std::unordered_map<VkQueue, QueueInfo> mQueueInfo GUARDED_BY(mMutex);
    std::unordered_map<VkRenderPass, RenderPassInfo> mRenderPassInfo GUARDED_BY(mMutex);
    std::unordered_map<VkSampler, SamplerInfo> mSamplerInfo GUARDED_BY(mMutex);
    std::unordered_map<VkEvent, EventInfo> mEventInfo GUARDED_BY(mMutex);
    std::unordered_map<VkQueryPool, QueryPoolInfo> mQueryPoolInfo GUARDED_BY(mMutex);
    std::unordered_map<VkSemaphore, SemaphoreInfo> mSemaphoreInfo GUARDED_BY(mMutex);
    std::unordered_map<VkShaderModule, ShaderModuleInfo> mShaderModuleInfo GUARDED_BY(mMutex);
    std::unordered_map<VkSamplerYcbcrConversion, SamplerYcbcrConversionInfo> mSamplerYcbcrConversionInfo GUARDED_BY(mMutex);
    std::unordered_map<ExportedSemaphoreSyncKey, ExportedSemaphoreSyncInfo,
                       ExportedSemaphoreSyncKey::Hash>
        mExportedSemaphoreSyncs GUARDED_BY(mMutex);
    uint64_t mNextFenceGeneration GUARDED_BY(mMutex) = 0;

    // Exportable host fences, keyed by the unboxed VkFence, for resolving sync fd exports.
    //
    // mSyncFdFencesMutex is a leaf lock: it may be taken while holding mMutex or an
    // ExternalFencePool lock, but mMutex must never be taken while holding it, as
    // acquireSyncFdFence() runs on the VMM thread, which mMutex holders may wait for.
    struct SyncFdFencePin {
        // Changes each time the host fence is bound to a guest fence, so that waits acquired
        // for an earlier binding, or for a destroyed fence with the same handle, are ignored.
        uint64_t id = 0;
        // Acquired waits that have not been released yet. The host fence must not be recycled
        // while there are any.
        uint32_t pendingWaits = 0;
        // Waits currently executing waitForSyncFdFence() against the host fence/device. Device
        // teardown drains these before destroying the fences and VkDevice.
        uint32_t activeWaits = 0;
        bool closing = false;
    };
    std::mutex mSyncFdFencesMutex;
    std::condition_variable mSyncFdFencesCv;
    std::unordered_map<VkFence, SyncFdFencePin> mSyncFdFencePins GUARDED_BY(mSyncFdFencesMutex);
    uint64_t mNextSyncFdFencePinId GUARDED_BY(mSyncFdFencesMutex) = 1;

#ifdef _WIN32
    int mSemaphoreId = 1;
    int genSemaphoreId() {
        if (mSemaphoreId == -1) {
            mSemaphoreId = 1;
        }
        int res = mSemaphoreId;
        ++mSemaphoreId;
        return res;
    }
    std::unordered_map<int, VkSemaphore> mExternalSemaphoresById GUARDED_BY(mMutex);
#endif

    VkDecoderSnapshot mSnapshot;
    enum class SnapshotState {
        Normal,
        Saving,
        Loading,
    };
    SnapshotState mSnapshotState = SnapshotState::Normal;
    std::atomic<bool> mSnapshotLoadHasError = false;

    // NOTE: Only present during snapshot loading. This is needed to associate
    // `VkDevice`s with Virtio GPU context ids because API calls are not currently
    // replayed on the "same" RenderThread which originally made the API call so
    // RenderThreadInfoVk::ctx_id is not available.
    std::optional<std::unordered_map<Boxed<VkDevice>, uint32_t>>
        mSnapshotLoadVkDeviceToVirtioCpuContextId GUARDED_BY(mMutex);
    std::unordered_map<Boxed<VkInstance>, uint32_t> mSnapshotLoadBoxedInstance2ContextId
        GUARDED_BY(mMutex);

    struct LinearImageCreateInfo {
        VkExtent3D extent;
        VkFormat format;
        VkImageUsageFlags usage;

        VkImageCreateInfo toDefaultVk() const {
            return VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = {},
                .imageType = VK_IMAGE_TYPE_2D,
                .format = format,
                .extent = extent,
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_LINEAR,
                .usage = usage,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            };
        }

        struct Hash {
            std::size_t operator()(const LinearImageCreateInfo& ci) const {
                std::size_t s = 0;
                // Magic number used in boost::hash_combine().
                constexpr size_t kHashMagic = 0x9e3779b9;
                s ^= std::hash<uint32_t>{}(ci.extent.width) + kHashMagic + (s << 6) + (s >> 2);
                s ^= std::hash<uint32_t>{}(ci.extent.height) + kHashMagic + (s << 6) + (s >> 2);
                s ^= std::hash<uint32_t>{}(ci.extent.depth) + kHashMagic + (s << 6) + (s >> 2);
                s ^= std::hash<VkFormat>{}(ci.format) + kHashMagic + (s << 6) + (s >> 2);
                s ^= std::hash<VkImageUsageFlags>{}(ci.usage) + kHashMagic + (s << 6) + (s >> 2);
                return s;
            }
        };
    };

    friend bool operator==(const LinearImageCreateInfo& a, const LinearImageCreateInfo& b) {
        return a.extent.width == b.extent.width && a.extent.height == b.extent.height &&
               a.extent.depth == b.extent.depth && a.format == b.format && a.usage == b.usage;
    }

    struct LinearImageProperties {
        VkDeviceSize offset;
        VkDeviceSize rowPitchAlignment;
    };

    // TODO(liyl): Remove after removing the old vkGetLinearImageLayoutGOOGLE.
    std::unordered_map<VkFormat, LinearImageProperties> mPerFormatLinearImageProperties
        GUARDED_BY(mMutex);

    std::unordered_map<LinearImageCreateInfo, LinearImageProperties, LinearImageCreateInfo::Hash>
        mLinearImageProperties GUARDED_BY(mMutex);
};

VkDecoderGlobalState::VkDecoderGlobalState(VkEmulation* emulation)
    : mImpl(new VkDecoderGlobalState::Impl(emulation)) {}

VkDecoderGlobalState::~VkDecoderGlobalState() = default;

static VkDecoderGlobalState* sGlobalDecoderState = nullptr;

// static
void VkDecoderGlobalState::initialize(VkEmulation* emulation) {
    if (sGlobalDecoderState) {
        GFXSTREAM_FATAL("Attempted to re-initialize VkDecoderGlobalState.");
    }
    sGlobalDecoderState = new VkDecoderGlobalState(emulation);
}

// static
VkDecoderGlobalState* VkDecoderGlobalState::get() {
    if (!sGlobalDecoderState) {
        GFXSTREAM_FATAL("VkDecoderGlobalState not initialized.");
    }
    return sGlobalDecoderState;
}

// static
VkDecoderGlobalState* VkDecoderGlobalState::tryGet() { return sGlobalDecoderState; }

// static
void VkDecoderGlobalState::reset() {
    delete sGlobalDecoderState;
    sGlobalDecoderState = nullptr;
}

// Snapshots
bool VkDecoderGlobalState::snapshotsEnabled() const { return mImpl->snapshotsEnabled(); }
bool VkDecoderGlobalState::batchedDescriptorSetUpdateEnabled() const { return mImpl->batchedDescriptorSetUpdateEnabled(); }

uint64_t VkDecoderGlobalState::newGlobalVkGenericHandle(BoxedHandleTypeTag typeTag) {
    BoxedHandleInfo item;
    return toRaw(mImpl->newGlobalHandle(std::move(item), typeTag));
}

bool VkDecoderGlobalState::isSnapshotCurrentlyLoading() const {
    return mImpl->isSnapshotCurrentlyLoading();
}

void VkDecoderGlobalState::setSnapshotLoadError() {
    mImpl->setSnapshotLoadError();
}

bool VkDecoderGlobalState::hasSnapshotLoadError() const {
    return mImpl->hasSnapshotLoadError();
}

const gfxstream::host::FeatureSet& VkDecoderGlobalState::getFeatures() const { return mImpl->getFeatures(); }

bool VkDecoderGlobalState::vkCleanupEnabled() const { return mImpl->vkCleanupEnabled(); }

bool VkDecoderGlobalState::save(gfxstream::Stream* stream) {
    return mImpl->save(stream);
}

bool VkDecoderGlobalState::load(gfxstream::Stream* stream, GfxApiLogger& gfxLogger) {
    return mImpl->load(stream, gfxLogger);
}

PFN_vkVoidFunction VkDecoderGlobalState::on_vkGetInstanceProcAddr(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkInstance instance,
    const char* pName) {
    return mImpl->on_vkGetInstanceProcAddr(pool, apiCallHandle, Boxed<VkInstance>(instance), pName);
}
PFN_vkVoidFunction VkDecoderGlobalState::on_vkGetDeviceProcAddr(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const char* pName) {
    return mImpl->on_vkGetDeviceProcAddr(pool, apiCallHandle, Boxed<VkDevice>(device), pName);
}

VkResult VkDecoderGlobalState::on_vkEnumerateInstanceVersion(gfxstream::base::BumpPool* pool,
                                                             VkSnapshotApiCallHandle apiCallHandle,
                                                             uint32_t* pApiVersion) {
    return mImpl->on_vkEnumerateInstanceVersion(pool, apiCallHandle, pApiVersion);
}

VkResult VkDecoderGlobalState::on_vkEnumerateInstanceExtensionProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, const char* pLayerName,
    uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    return mImpl->on_vkEnumerateInstanceExtensionProperties(pool, apiCallHandle, pLayerName,
                                                            pPropertyCount, pProperties);
}

VkResult VkDecoderGlobalState::on_vkCreateInstance(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   const VkInstanceCreateInfo* pCreateInfo,
                                                   const VkAllocationCallbacks*,
                                                   VkInstance* pInstance) {
    return mImpl->on_vkCreateInstance(pool, apiCallHandle, pCreateInfo, nullptr, pInstance);
}

void VkDecoderGlobalState::on_vkDestroyInstance(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkInstance instance, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyInstance(pool, apiCallHandle, Boxed<VkInstance>(instance), nullptr);
}

VkResult VkDecoderGlobalState::on_vkEnumeratePhysicalDevices(gfxstream::base::BumpPool* pool,
                                                             VkSnapshotApiCallHandle apiCallHandle,
                                                             VkInstance instance,
                                                             uint32_t* physicalDeviceCount,
                                                             VkPhysicalDevice* physicalDevices) {
    return mImpl->on_vkEnumeratePhysicalDevices(pool, apiCallHandle, Boxed<VkInstance>(instance), physicalDeviceCount,
                                                physicalDevices);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFeatures(gfxstream::base::BumpPool* pool,
                                                          VkSnapshotApiCallHandle apiCallHandle,
                                                          VkPhysicalDevice physicalDevice,
                                                          VkPhysicalDeviceFeatures* pFeatures) {
    mImpl->on_vkGetPhysicalDeviceFeatures(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pFeatures);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFeatures2(gfxstream::base::BumpPool* pool,
                                                           VkSnapshotApiCallHandle apiCallHandle,
                                                           VkPhysicalDevice physicalDevice,
                                                           VkPhysicalDeviceFeatures2* pFeatures) {
    mImpl->on_vkGetPhysicalDeviceFeatures2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pFeatures);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFeatures2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2KHR* pFeatures) {
    mImpl->on_vkGetPhysicalDeviceFeatures2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pFeatures);
}

VkResult VkDecoderGlobalState::on_vkGetPhysicalDeviceImageFormatProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type, VkImageTiling tiling,
    VkImageUsageFlags usage, VkImageCreateFlags flags,
    VkImageFormatProperties* pImageFormatProperties) {
    return mImpl->on_vkGetPhysicalDeviceImageFormatProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                              format, type, tiling, usage, flags,
                                                              pImageFormatProperties);
}
VkResult VkDecoderGlobalState::on_vkGetPhysicalDeviceImageFormatProperties2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
    VkImageFormatProperties2* pImageFormatProperties) {
    return mImpl->on_vkGetPhysicalDeviceImageFormatProperties2(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pImageFormatInfo, pImageFormatProperties);
}
VkResult VkDecoderGlobalState::on_vkGetPhysicalDeviceImageFormatProperties2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
    VkImageFormatProperties2* pImageFormatProperties) {
    return mImpl->on_vkGetPhysicalDeviceImageFormatProperties2(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pImageFormatInfo, pImageFormatProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFormatProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties* pFormatProperties) {
    mImpl->on_vkGetPhysicalDeviceFormatProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), format,
                                                  pFormatProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFormatProperties2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties2* pFormatProperties) {
    mImpl->on_vkGetPhysicalDeviceFormatProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), format,
                                                   pFormatProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceFormatProperties2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties2* pFormatProperties) {
    mImpl->on_vkGetPhysicalDeviceFormatProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), format,
                                                   pFormatProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties) {
    mImpl->on_vkGetPhysicalDeviceProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceProperties2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties) {
    mImpl->on_vkGetPhysicalDeviceProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceQueueFamilyProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties* pQueueFamilyProperties) {
    mImpl->on_vkGetPhysicalDeviceQueueFamilyProperties(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pQueueFamilyPropertyCount, pQueueFamilyProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceQueueFamilyProperties2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2* pQueueFamilyProperties) {
    mImpl->on_vkGetPhysicalDeviceQueueFamilyProperties2(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pQueueFamilyPropertyCount, pQueueFamilyProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceQueueFamilyProperties2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2* pQueueFamilyProperties) {
    mImpl->on_vkGetPhysicalDeviceQueueFamilyProperties2(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pQueueFamilyPropertyCount,
        pQueueFamilyProperties);
}

VkResult VkDecoderGlobalState::on_vkQueuePresentKHR(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkQueue queue,
                                                    const VkPresentInfoKHR* pPresentInfo) {
    return mImpl->on_vkQueuePresentKHR(pool, apiCallHandle, Boxed<VkQueue>(queue), pPresentInfo);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceProperties2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties) {
    mImpl->on_vkGetPhysicalDeviceProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceMemoryProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
    mImpl->on_vkGetPhysicalDeviceMemoryProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                  pMemoryProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceMemoryProperties2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
    mImpl->on_vkGetPhysicalDeviceMemoryProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                   pMemoryProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceMemoryProperties2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
    mImpl->on_vkGetPhysicalDeviceMemoryProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                   pMemoryProperties);
}

VkResult VkDecoderGlobalState::on_vkEnumerateDeviceExtensionProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    return mImpl->on_vkEnumerateDeviceExtensionProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                          pLayerName, pPropertyCount, pProperties);
}

VkResult VkDecoderGlobalState::on_vkCreateDevice(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkPhysicalDevice physicalDevice,
                                                 const VkDeviceCreateInfo* pCreateInfo,
                                                 const VkAllocationCallbacks*, VkDevice* pDevice) {
    return mImpl->on_vkCreateDevice(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pCreateInfo, nullptr,
                                    pDevice);
}

void VkDecoderGlobalState::on_vkGetDeviceQueue(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                               uint32_t queueFamilyIndex, uint32_t queueIndex,
                                               VkQueue* pQueue) {
    mImpl->on_vkGetDeviceQueue(pool, apiCallHandle, Boxed<VkDevice>(device), queueFamilyIndex, queueIndex, pQueue);
}

void VkDecoderGlobalState::on_vkGetDeviceQueue2(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice device,
                                                const VkDeviceQueueInfo2* pQueueInfo,
                                                VkQueue* pQueue) {
    mImpl->on_vkGetDeviceQueue2(pool, apiCallHandle, Boxed<VkDevice>(device), pQueueInfo, pQueue);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceSparseImageFormatProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type,
    VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling,
    uint32_t* pPropertyCount, VkSparseImageFormatProperties* pProperties) {
    mImpl->on_vkGetPhysicalDeviceSparseImageFormatProperties(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice),
                                                             format, type, samples, usage, tiling,
                                                             pPropertyCount, pProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceSparseImageFormatProperties2(gfxstream::base::BumpPool* pool,
        VkSnapshotApiCallHandle apiCallHandle,
        VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2* pFormatInfo,
        uint32_t* pPropertyCount, VkSparseImageFormatProperties2* pProperties) {
    mImpl->on_vkGetPhysicalDeviceSparseImageFormatProperties2(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pFormatInfo, pPropertyCount, pProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceSparseImageFormatProperties2KHR(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
        VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2* pFormatInfo,
        uint32_t* pPropertyCount, VkSparseImageFormatProperties2* pProperties) {
    mImpl->on_vkGetPhysicalDeviceSparseImageFormatProperties2KHR(pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pFormatInfo, pPropertyCount, pProperties);
}

void VkDecoderGlobalState::on_vkGetDeviceBufferMemoryRequirements(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetDeviceBufferMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                                  pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetDeviceBufferMemoryRequirementsKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetDeviceBufferMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                                  pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetDeviceImageMemoryRequirements(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDeviceImageMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetDeviceImageMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                                 pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetDeviceImageMemoryRequirementsKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDeviceImageMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetDeviceImageMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                                 pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkDestroyDevice(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle apiCallHandle,
                                              VkDevice device, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyDevice(pool, apiCallHandle, Boxed<VkDevice>(device), nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateBuffer(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkDevice device,
                                                 const VkBufferCreateInfo* pCreateInfo,
                                                 const VkAllocationCallbacks*, VkBuffer* pBuffer) {
    return mImpl->on_vkCreateBuffer(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pBuffer);
}

void VkDecoderGlobalState::on_vkDestroyBuffer(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle apiCallHandle,
                                              VkDevice device, VkBuffer buffer,
                                              const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyBuffer(pool, apiCallHandle, Boxed<VkDevice>(device), buffer, nullptr);
}

VkResult VkDecoderGlobalState::on_vkBindBufferMemory(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice device, VkBuffer buffer,
                                                     VkDeviceMemory memory,
                                                     VkDeviceSize memoryOffset) {
    return mImpl->on_vkBindBufferMemory(pool, apiCallHandle, Boxed<VkDevice>(device), buffer, memory, memoryOffset);
}

VkResult VkDecoderGlobalState::on_vkBindBufferMemory2(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device, uint32_t bindInfoCount,
                                                      const VkBindBufferMemoryInfo* pBindInfos) {
    return mImpl->on_vkBindBufferMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), bindInfoCount, pBindInfos);
}

VkResult VkDecoderGlobalState::on_vkBindBufferMemory2KHR(gfxstream::base::BumpPool* pool,
                                                         VkSnapshotApiCallHandle apiCallHandle,
                                                         VkDevice device, uint32_t bindInfoCount,
                                                         const VkBindBufferMemoryInfo* pBindInfos) {
    return mImpl->on_vkBindBufferMemory2KHR(pool, apiCallHandle, Boxed<VkDevice>(device), bindInfoCount, pBindInfos);
}

VkResult VkDecoderGlobalState::on_vkCreateImage(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice device,
                                                const VkImageCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks*, VkImage* pImage) {
    return mImpl->on_vkCreateImage(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pImage);
}

void VkDecoderGlobalState::on_vkDestroyImage(gfxstream::base::BumpPool* pool,
                                             VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                             VkImage image, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyImage(pool, apiCallHandle, Boxed<VkDevice>(device), image, nullptr);
}

VkResult VkDecoderGlobalState::on_vkBindImageMemory(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkDevice device, VkImage image,
                                                    VkDeviceMemory memory,
                                                    VkDeviceSize memoryOffset) {
    return mImpl->on_vkBindImageMemory(pool, apiCallHandle, Boxed<VkDevice>(device), image, memory, memoryOffset);
}

VkResult VkDecoderGlobalState::on_vkBindImageMemory2(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice device, uint32_t bindInfoCount,
                                                     const VkBindImageMemoryInfo* pBindInfos) {
    return mImpl->on_vkBindImageMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), bindInfoCount, pBindInfos);
}

VkResult VkDecoderGlobalState::on_vkBindImageMemory2KHR(gfxstream::base::BumpPool* pool,
                                                        VkSnapshotApiCallHandle apiCallHandle,
                                                        VkDevice device, uint32_t bindInfoCount,
                                                        const VkBindImageMemoryInfo* pBindInfos) {
    return mImpl->on_vkBindImageMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), bindInfoCount, pBindInfos);
}

VkResult VkDecoderGlobalState::on_vkCreateImageView(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkImageView* pView) {
    return mImpl->on_vkCreateImageView(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pView);
}

void VkDecoderGlobalState::on_vkDestroyImageView(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkDevice device, VkImageView imageView,
                                                 const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyImageView(pool, apiCallHandle, Boxed<VkDevice>(device), imageView, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateBufferView(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkBufferViewCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkBufferView* pView) {
    return mImpl->on_vkCreateBufferView(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pView);
}

void VkDecoderGlobalState::on_vkDestroyBufferView(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice device, VkBufferView bufferView,
                                                  const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyBufferView(pool, apiCallHandle, Boxed<VkDevice>(device), bufferView, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateSampler(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkSamplerCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkSampler* pSampler) {
    return mImpl->on_vkCreateSampler(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pSampler);
}

void VkDecoderGlobalState::on_vkDestroySampler(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               VkDevice device, VkSampler sampler,
                                               const VkAllocationCallbacks*) {
    mImpl->on_vkDestroySampler(pool, apiCallHandle, Boxed<VkDevice>(device), sampler, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateSemaphore(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkDevice device,
                                                    const VkSemaphoreCreateInfo* pCreateInfo,
                                                    const VkAllocationCallbacks*,
                                                    VkSemaphore* pSemaphore) {
    return mImpl->on_vkCreateSemaphore(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr,
                                       pSemaphore);
}

VkResult VkDecoderGlobalState::on_vkImportSemaphoreFdKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImportSemaphoreFdInfoKHR* pImportSemaphoreFdInfo) {
    return mImpl->on_vkImportSemaphoreFdKHR(pool, apiCallHandle, Boxed<VkDevice>(device), pImportSemaphoreFdInfo);
}

VkResult VkDecoderGlobalState::on_vkGetSemaphoreFdKHR(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device,
                                                      const VkSemaphoreGetFdInfoKHR* pGetFdInfo,
                                                      int* pFd) {
    return mImpl->on_vkGetSemaphoreFdKHR(pool, apiCallHandle, Boxed<VkDevice>(device), pGetFdInfo, pFd);
}

VkResult VkDecoderGlobalState::on_vkGetSemaphoreGOOGLE(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkDevice device, VkSemaphore semaphore,
                                                       uint64_t syncId) {
    return mImpl->on_vkGetSemaphoreGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), semaphore, syncId);
}

void VkDecoderGlobalState::on_vkDestroySemaphore(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkDevice device, VkSemaphore semaphore,
                                                 const VkAllocationCallbacks*) {
    mImpl->on_vkDestroySemaphore(pool, apiCallHandle, Boxed<VkDevice>(device), semaphore, nullptr);
}

VkResult VkDecoderGlobalState::on_vkWaitSemaphores(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device,
                                                   const VkSemaphoreWaitInfo* pWaitInfo,
                                                   uint64_t timeout) {
    return mImpl->on_vkWaitSemaphores(pool, apiCallHandle, Boxed<VkDevice>(device), pWaitInfo, timeout);
}

VkResult VkDecoderGlobalState::on_vkSignalSemaphore(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device,
                                                   const VkSemaphoreSignalInfo* pSignalInfo) {
    return mImpl->on_vkSignalSemaphore(pool, apiCallHandle, Boxed<VkDevice>(device), pSignalInfo);
}

VkResult VkDecoderGlobalState::on_vkCreateFence(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice device,
                                                const VkFenceCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks*, VkFence* pFence) {
    return mImpl->on_vkCreateFence(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr, pFence);
}

VkResult VkDecoderGlobalState::on_vkGetFenceStatus(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device, VkFence fence) {
    return mImpl->on_vkGetFenceStatus(pool, apiCallHandle, Boxed<VkDevice>(device), fence);
}

VkResult VkDecoderGlobalState::on_vkWaitForFences(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice device, uint32_t fenceCount,
                                                  const VkFence* pFences, VkBool32 waitAll,
                                                  uint64_t timeout) {
    return mImpl->on_vkWaitForFences(pool, apiCallHandle, Boxed<VkDevice>(device), fenceCount, pFences, waitAll,
                                     timeout);
}

VkResult VkDecoderGlobalState::on_vkResetFences(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice device, uint32_t fenceCount,
                                                const VkFence* pFences) {
    return mImpl->on_vkResetFences(pool, apiCallHandle, Boxed<VkDevice>(device), fenceCount, pFences);
}

void VkDecoderGlobalState::on_vkDestroyFence(gfxstream::base::BumpPool* pool,
                                             VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                             VkFence fence, const VkAllocationCallbacks*) {
    return mImpl->on_vkDestroyFence(pool, apiCallHandle, Boxed<VkDevice>(device), fence, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateDescriptorSetLayout(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDescriptorSetLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkDescriptorSetLayout* pSetLayout) {
    return mImpl->on_vkCreateDescriptorSetLayout(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr,
                                                 pSetLayout);
}

void VkDecoderGlobalState::on_vkDestroyDescriptorSetLayout(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkDescriptorSetLayout descriptorSetLayout, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyDescriptorSetLayout(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorSetLayout,
                                           nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateDescriptorPool(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDescriptorPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkDescriptorPool* pDescriptorPool) {
    return mImpl->on_vkCreateDescriptorPool(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr,
                                            pDescriptorPool);
}

void VkDecoderGlobalState::on_vkDestroyDescriptorPool(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device,
                                                      VkDescriptorPool descriptorPool,
                                                      const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyDescriptorPool(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorPool, nullptr);
}

VkResult VkDecoderGlobalState::on_vkResetDescriptorPool(gfxstream::base::BumpPool* pool,
                                                        VkSnapshotApiCallHandle apiCallHandle,
                                                        VkDevice device,
                                                        VkDescriptorPool descriptorPool,
                                                        VkDescriptorPoolResetFlags flags) {
    return mImpl->on_vkResetDescriptorPool(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorPool, flags);
}

VkResult VkDecoderGlobalState::on_vkAllocateDescriptorSets(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pDescriptorSets) {
    return mImpl->on_vkAllocateDescriptorSets(pool, apiCallHandle, Boxed<VkDevice>(device), pAllocateInfo,
                                              pDescriptorSets);
}

VkResult VkDecoderGlobalState::on_vkFreeDescriptorSets(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkDevice device,
                                                       VkDescriptorPool descriptorPool,
                                                       uint32_t descriptorSetCount,
                                                       const VkDescriptorSet* pDescriptorSets) {
    return mImpl->on_vkFreeDescriptorSets(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorPool,
                                          descriptorSetCount, pDescriptorSets);
}

void VkDecoderGlobalState::on_vkUpdateDescriptorSets(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice device, uint32_t descriptorWriteCount,
                                                     const VkWriteDescriptorSet* pDescriptorWrites,
                                                     uint32_t descriptorCopyCount,
                                                     const VkCopyDescriptorSet* pDescriptorCopies) {
    mImpl->on_vkUpdateDescriptorSets(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorWriteCount,
                                     pDescriptorWrites, descriptorCopyCount, pDescriptorCopies);
}

VkResult VkDecoderGlobalState::on_vkCreateShaderModule(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkDevice boxed_device,
                                                       const VkShaderModuleCreateInfo* pCreateInfo,
                                                       const VkAllocationCallbacks*,
                                                       VkShaderModule* pShaderModule) {
    return mImpl->on_vkCreateShaderModule(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                          pShaderModule);
}

void VkDecoderGlobalState::on_vkDestroyShaderModule(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkDevice boxed_device,
                                                    VkShaderModule shaderModule,
                                                    const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyShaderModule(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), shaderModule, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreatePipelineCache(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    const VkPipelineCacheCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkPipelineCache* pPipelineCache) {
    return mImpl->on_vkCreatePipelineCache(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                           pPipelineCache);
}

void VkDecoderGlobalState::on_vkDestroyPipelineCache(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice boxed_device,
                                                     VkPipelineCache pipelineCache,
                                                     const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyPipelineCache(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pipelineCache, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreatePipelineLayout(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    const VkPipelineLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkPipelineLayout* pPipelineLayout) {
    return mImpl->on_vkCreatePipelineLayout(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                            pPipelineLayout);
}

void VkDecoderGlobalState::on_vkDestroyPipelineLayout(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice boxed_device,
                                                      VkPipelineLayout pipelineLayout,
                                                      const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyPipelineLayout(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pipelineLayout, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateGraphicsPipelines(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks*,
    VkPipeline* pPipelines) {
    return mImpl->on_vkCreateGraphicsPipelines(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pipelineCache,
                                               createInfoCount, pCreateInfos, nullptr, pPipelines);
}

VkResult VkDecoderGlobalState::on_vkCreateComputePipelines(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkComputePipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks*,
    VkPipeline* pPipelines) {
    return mImpl->on_vkCreateComputePipelines(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pipelineCache,
                                              createInfoCount, pCreateInfos, nullptr, pPipelines);
}

void VkDecoderGlobalState::on_vkDestroyPipeline(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice boxed_device, VkPipeline pipeline,
                                                const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyPipeline(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pipeline, nullptr);
}

void VkDecoderGlobalState::on_vkCmdCopyBufferToImage(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage,
    VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy* pRegions,
    const VkDecoderContext& context) {
    mImpl->on_vkCmdCopyBufferToImage(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), srcBuffer, dstImage,
                                     dstImageLayout, regionCount, pRegions, context);
}

void VkDecoderGlobalState::on_vkCmdCopyImage(gfxstream::base::BumpPool* pool,
                                             VkSnapshotApiCallHandle apiCallHandle,
                                             VkCommandBuffer commandBuffer, VkImage srcImage,
                                             VkImageLayout srcImageLayout, VkImage dstImage,
                                             VkImageLayout dstImageLayout, uint32_t regionCount,
                                             const VkImageCopy* pRegions) {
    mImpl->on_vkCmdCopyImage(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), srcImage, srcImageLayout, dstImage,
                             dstImageLayout, regionCount, pRegions);
}
void VkDecoderGlobalState::on_vkCmdCopyImageToBuffer(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkCommandBuffer commandBuffer,
                                                     VkImage srcImage, VkImageLayout srcImageLayout,
                                                     VkBuffer dstBuffer, uint32_t regionCount,
                                                     const VkBufferImageCopy* pRegions) {
    mImpl->on_vkCmdCopyImageToBuffer(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), srcImage, srcImageLayout,
                                     dstBuffer, regionCount, pRegions);
}

void VkDecoderGlobalState::on_vkCmdCopyBufferToImage2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo,
    const VkDecoderContext& context) {
    mImpl->on_vkCmdCopyBufferToImage2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyBufferToImageInfo,
                                      context);
}

void VkDecoderGlobalState::on_vkCmdCopyImage2(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle apiCallHandle,
                                              VkCommandBuffer commandBuffer,
                                              const VkCopyImageInfo2* pCopyImageInfo) {
    mImpl->on_vkCmdCopyImage2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyImageInfo);
}

void VkDecoderGlobalState::on_vkCmdCopyImageToBuffer2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo) {
    mImpl->on_vkCmdCopyImageToBuffer2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyImageToBufferInfo);
}

void VkDecoderGlobalState::on_vkCmdCopyBufferToImage2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2KHR* pCopyBufferToImageInfo,
    const VkDecoderContext& context) {
    mImpl->on_vkCmdCopyBufferToImage2KHR(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyBufferToImageInfo,
                                         context);
}

void VkDecoderGlobalState::on_vkCmdCopyImage2KHR(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkCommandBuffer commandBuffer,
                                                 const VkCopyImageInfo2KHR* pCopyImageInfo) {
    mImpl->on_vkCmdCopyImage2KHR(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyImageInfo);
}

void VkDecoderGlobalState::on_vkCmdCopyImageToBuffer2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2KHR* pCopyImageToBufferInfo) {
    mImpl->on_vkCmdCopyImageToBuffer2KHR(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pCopyImageToBufferInfo);
}

void VkDecoderGlobalState::on_vkGetImageSubresourceLayout(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkImage image, const VkImageSubresource* pSubresource, VkSubresourceLayout* pLayout) {
    mImpl->on_vkGetImageSubresourceLayout(pool, apiCallHandle, Boxed<VkDevice>(device), image, pSubresource,
                                          pLayout);
}

void VkDecoderGlobalState::on_vkGetImageSubresourceLayout2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkImage image, const VkImageSubresource2* pSubresource, VkSubresourceLayout2* pLayout) {
    mImpl->on_vkGetImageSubresourceLayout2(pool, apiCallHandle, Boxed<VkDevice>(device), image,
                                           pSubresource, pLayout);
}

void VkDecoderGlobalState::on_vkGetImageSubresourceLayout2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkImage image, const VkImageSubresource2* pSubresource, VkSubresourceLayout2* pLayout) {
    mImpl->on_vkGetImageSubresourceLayout2(pool, apiCallHandle, Boxed<VkDevice>(device), image,
                                           pSubresource, pLayout);
}

void VkDecoderGlobalState::on_vkGetImageSubresourceLayout2EXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkImage image, const VkImageSubresource2* pSubresource, VkSubresourceLayout2* pLayout) {
    mImpl->on_vkGetImageSubresourceLayout2(pool, apiCallHandle, Boxed<VkDevice>(device), image,
                                           pSubresource, pLayout);
}

VkResult VkDecoderGlobalState::on_vkCopyMemoryToImage(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
    return mImpl->on_vkCopyMemoryToImage(pool, apiCallHandle, Boxed<VkDevice>(device),
                                         pCopyMemoryToImageInfo);
}

VkResult VkDecoderGlobalState::on_vkCopyMemoryToImageEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo) {
    return mImpl->on_vkCopyMemoryToImageEXT(pool, apiCallHandle, Boxed<VkDevice>(device),
                                            pCopyMemoryToImageInfo);
}

VkResult VkDecoderGlobalState::on_vkCopyImageToMemory(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
    return mImpl->on_vkCopyImageToMemory(pool, apiCallHandle, Boxed<VkDevice>(device),
                                         pCopyImageToMemoryInfo);
}

VkResult VkDecoderGlobalState::on_vkCopyImageToMemoryEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo) {
    return mImpl->on_vkCopyImageToMemoryEXT(pool, apiCallHandle, Boxed<VkDevice>(device),
                                            pCopyImageToMemoryInfo);
}

VkResult VkDecoderGlobalState::on_vkCopyImageToImage(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
    return mImpl->on_vkCopyImageToImage(pool, apiCallHandle, Boxed<VkDevice>(device),
                                        pCopyImageToImageInfo);
}

VkResult VkDecoderGlobalState::on_vkCopyImageToImageEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCopyImageToImageInfo* pCopyImageToImageInfo) {
    return mImpl->on_vkCopyImageToImageEXT(pool, apiCallHandle, Boxed<VkDevice>(device),
                                           pCopyImageToImageInfo);
}

VkResult VkDecoderGlobalState::on_vkTransitionImageLayout(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    uint32_t transitionCount, const VkHostImageLayoutTransitionInfo* pTransitions) {
    return mImpl->on_vkTransitionImageLayout(pool, apiCallHandle, Boxed<VkDevice>(device),
                                             transitionCount, pTransitions);
}

VkResult VkDecoderGlobalState::on_vkTransitionImageLayoutEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    uint32_t transitionCount, const VkHostImageLayoutTransitionInfo* pTransitions) {
    return mImpl->on_vkTransitionImageLayoutEXT(pool, apiCallHandle, Boxed<VkDevice>(device),
                                                transitionCount, pTransitions);
}

void VkDecoderGlobalState::on_vkGetImageMemoryRequirements(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkImage image, VkMemoryRequirements* pMemoryRequirements) {
    mImpl->on_vkGetImageMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), image, pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetImageMemoryRequirements2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImageMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetImageMemoryRequirements2(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo, pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetImageMemoryRequirements2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImageMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetImageMemoryRequirements2(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo, pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetBufferMemoryRequirements(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkBuffer buffer, VkMemoryRequirements* pMemoryRequirements) {
    mImpl->on_vkGetBufferMemoryRequirements(pool, apiCallHandle, Boxed<VkDevice>(device), buffer,
                                            pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetBufferMemoryRequirements2(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkBufferMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetBufferMemoryRequirements2(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                             pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkGetBufferMemoryRequirements2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkBufferMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    mImpl->on_vkGetBufferMemoryRequirements2(pool, apiCallHandle, Boxed<VkDevice>(device), pInfo,
                                             pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkCmdPipelineBarrier(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask,
    VkPipelineStageFlags dstStageMask, VkDependencyFlags dependencyFlags,
    uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
    mImpl->on_vkCmdPipelineBarrier(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), srcStageMask, dstStageMask,
                                   dependencyFlags, memoryBarrierCount, pMemoryBarriers,
                                   bufferMemoryBarrierCount, pBufferMemoryBarriers,
                                   imageMemoryBarrierCount, pImageMemoryBarriers);
}

void VkDecoderGlobalState::on_vkCmdPipelineBarrier2(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkCommandBuffer commandBuffer,
                                                    const VkDependencyInfo* pDependencyInfo) {
    mImpl->on_vkCmdPipelineBarrier2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pDependencyInfo);
}

void VkDecoderGlobalState::on_vkCmdPipelineBarrier2KHR(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkCommandBuffer commandBuffer,
                                                       const VkDependencyInfo* pDependencyInfo) {
    mImpl->on_vkCmdPipelineBarrier2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer),
                                    pDependencyInfo);
}

void VkDecoderGlobalState::on_vkCmdWaitEvents(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents,
    VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
    uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
    mImpl->on_vkCmdWaitEvents(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), eventCount, pEvents, srcStageMask,
                              dstStageMask, memoryBarrierCount, pMemoryBarriers,
                              bufferMemoryBarrierCount, pBufferMemoryBarriers,
                              imageMemoryBarrierCount, pImageMemoryBarriers);
}

void VkDecoderGlobalState::on_vkCmdWaitEvents2(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               VkCommandBuffer commandBuffer, uint32_t eventCount,
                                               const VkEvent* pEvents,
                                               const VkDependencyInfo* pDependencyInfos) {
    mImpl->on_vkCmdWaitEvents2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), eventCount, pEvents,
                               pDependencyInfos);
}

void VkDecoderGlobalState::on_vkCmdWaitEvents2KHR(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkCommandBuffer commandBuffer,
                                                  uint32_t eventCount, const VkEvent* pEvents,
                                                  const VkDependencyInfo* pDependencyInfos) {
    mImpl->on_vkCmdWaitEvents2KHR(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), eventCount, pEvents,
                                  pDependencyInfos);
}

VkResult VkDecoderGlobalState::on_vkAllocateMemory(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device,
                                                   const VkMemoryAllocateInfo* pAllocateInfo,
                                                   const VkAllocationCallbacks*,
                                                   VkDeviceMemory* pMemory) {
    return mImpl->on_vkAllocateMemory(pool, apiCallHandle, Boxed<VkDevice>(device), pAllocateInfo, nullptr, pMemory);
}

void VkDecoderGlobalState::on_vkFreeMemory(gfxstream::base::BumpPool* pool,
                                           VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                           VkDeviceMemory memory, const VkAllocationCallbacks*) {
    mImpl->on_vkFreeMemory(pool, apiCallHandle, Boxed<VkDevice>(device), memory, nullptr);
}

VkResult VkDecoderGlobalState::on_vkMapMemory(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                              VkDeviceMemory memory, VkDeviceSize offset,
                                              VkDeviceSize size, VkMemoryMapFlags flags,
                                              void** ppData) {
    return mImpl->on_vkMapMemory(pool, apiCallHandle, Boxed<VkDevice>(device), memory, offset, size, flags, ppData);
}

VkResult VkDecoderGlobalState::on_vkMapMemory2(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               VkDevice device,
                                               const VkMemoryMapInfo* pMemoryMapInfo,
                                               void** ppData) {
    return mImpl->on_vkMapMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), pMemoryMapInfo,
                                  ppData);
}

VkResult VkDecoderGlobalState::on_vkMapMemory2KHR(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice device,
                                                  const VkMemoryMapInfo* pMemoryMapInfo,
                                                  void** ppData) {
    return mImpl->on_vkMapMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), pMemoryMapInfo,
                                  ppData);
}

void VkDecoderGlobalState::on_vkUnmapMemory(gfxstream::base::BumpPool* pool,
                                            VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
                                            VkDeviceMemory memory) {
    mImpl->on_vkUnmapMemory(pool, apiCallHandle, Boxed<VkDevice>(device), memory);
}

VkResult VkDecoderGlobalState::on_vkUnmapMemory2(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkDevice device,
                                                 const VkMemoryUnmapInfo* pMemoryUnmapInfo) {
    return mImpl->on_vkUnmapMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), pMemoryUnmapInfo);
}

VkResult VkDecoderGlobalState::on_vkUnmapMemory2KHR(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkDevice device,
                                                    const VkMemoryUnmapInfo* pMemoryUnmapInfo) {
    return mImpl->on_vkUnmapMemory2(pool, apiCallHandle, Boxed<VkDevice>(device), pMemoryUnmapInfo);
}

uint8_t* VkDecoderGlobalState::getMappedHostPointer(VkDeviceMemory memory) {
    return mImpl->getMappedHostPointer(memory);
}

VkDeviceSize VkDecoderGlobalState::getDeviceMemorySize(VkDeviceMemory memory) {
    return mImpl->getDeviceMemorySize(memory);
}

bool VkDecoderGlobalState::usingDirectMapping() const { return mImpl->usingDirectMapping(); }

VkDecoderGlobalState::HostFeatureSupport VkDecoderGlobalState::getHostFeatureSupport() const {
    return mImpl->getHostFeatureSupport();
}

// VK_ANDROID_native_buffer
VkResult VkDecoderGlobalState::on_vkGetSwapchainGrallocUsageANDROID(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkFormat format, VkImageUsageFlags imageUsage, int* grallocUsage) {
    return mImpl->on_vkGetSwapchainGrallocUsageANDROID(pool, apiCallHandle, Boxed<VkDevice>(device), format,
                                                       imageUsage, grallocUsage);
}

VkResult VkDecoderGlobalState::on_vkGetSwapchainGrallocUsage2ANDROID(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkFormat format, VkImageUsageFlags imageUsage,
    VkSwapchainImageUsageFlagsANDROID swapchainImageUsage, uint64_t* grallocConsumerUsage,
    uint64_t* grallocProducerUsage) {
    return mImpl->on_vkGetSwapchainGrallocUsage2ANDROID(pool, apiCallHandle, Boxed<VkDevice>(device), format,
                                                        imageUsage, swapchainImageUsage,
                                                        grallocConsumerUsage, grallocProducerUsage);
}

VkResult VkDecoderGlobalState::on_vkAcquireImageANDROID(gfxstream::base::BumpPool* pool,
                                                        VkSnapshotApiCallHandle apiCallHandle,
                                                        VkDevice device, VkImage image,
                                                        int nativeFenceFd, VkSemaphore semaphore,
                                                        VkFence fence) {
    return mImpl->on_vkAcquireImageANDROID(pool, apiCallHandle, Boxed<VkDevice>(device), image, nativeFenceFd,
                                           semaphore, fence);
}

VkResult VkDecoderGlobalState::on_vkQueueSignalReleaseImageANDROID(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
    uint32_t waitSemaphoreCount, const VkSemaphore* pWaitSemaphores, VkImage image,
    int* pNativeFenceFd) {
    return mImpl->on_vkQueueSignalReleaseImageANDROID(pool, apiCallHandle, Boxed<VkQueue>(queue), waitSemaphoreCount,
                                                      pWaitSemaphores, image, pNativeFenceFd);
}

// VK_GOOGLE_gfxstream
VkResult VkDecoderGlobalState::on_vkMapMemoryIntoAddressSpaceGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkDeviceMemory memory, uint64_t* pAddress) {
    return mImpl->on_vkMapMemoryIntoAddressSpaceGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), memory,
                                                       pAddress);
}

VkResult VkDecoderGlobalState::on_vkGetMemoryHostAddressInfoGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkDeviceMemory memory, uint64_t* pAddress, uint64_t* pSize, uint64_t* pHostmemId) {
    return mImpl->on_vkGetMemoryHostAddressInfoGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), memory, pAddress,
                                                      pSize, pHostmemId);
}

VkResult VkDecoderGlobalState::on_vkGetBlobGOOGLE(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice device, VkDeviceMemory memory) {
    return mImpl->on_vkGetBlobGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), memory);
}

VkResult VkDecoderGlobalState::on_vkFreeMemorySyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                         VkSnapshotApiCallHandle apiCallHandle,
                                                         VkDevice device, VkDeviceMemory memory,
                                                         const VkAllocationCallbacks*) {
    return mImpl->on_vkFreeMemorySyncGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), memory, nullptr);
}

VkResult VkDecoderGlobalState::on_vkAllocateCommandBuffers(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers) {
    return mImpl->on_vkAllocateCommandBuffers(pool, apiCallHandle, Boxed<VkDevice>(device), pAllocateInfo,
                                              pCommandBuffers);
}

VkResult VkDecoderGlobalState::on_vkCreateCommandPool(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device,
                                                      const VkCommandPoolCreateInfo* pCreateInfo,
                                                      const VkAllocationCallbacks*,
                                                      VkCommandPool* pCommandPool) {
    return mImpl->on_vkCreateCommandPool(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, nullptr,
                                         pCommandPool);
}

void VkDecoderGlobalState::on_vkDestroyCommandPool(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device, VkCommandPool commandPool,
                                                   const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyCommandPool(pool, apiCallHandle, Boxed<VkDevice>(device), commandPool, nullptr);
}

VkResult VkDecoderGlobalState::on_vkResetCommandPool(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice device, VkCommandPool commandPool,
                                                     VkCommandPoolResetFlags flags) {
    return mImpl->on_vkResetCommandPool(pool, apiCallHandle, Boxed<VkDevice>(device), commandPool, flags);
}

void VkDecoderGlobalState::on_vkCmdExecuteCommands(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkCommandBuffer commandBuffer,
                                                   uint32_t commandBufferCount,
                                                   const VkCommandBuffer* pCommandBuffers) {
    return mImpl->on_vkCmdExecuteCommands(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), commandBufferCount,
                                          pCommandBuffers);
}

VkResult VkDecoderGlobalState::on_vkQueueSubmit(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
                                                uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                                VkFence fence) {
    return mImpl->on_vkQueueSubmit(pool, apiCallHandle, Boxed<VkQueue>(queue), submitCount, pSubmits, fence);
}

VkResult VkDecoderGlobalState::on_vkQueueSubmit2(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
                                                 uint32_t submitCount,
                                                 const VkSubmitInfo2* pSubmits, VkFence fence) {
    return mImpl->on_vkQueueSubmit(pool, apiCallHandle, Boxed<VkQueue>(queue), submitCount, pSubmits, fence);
}

VkResult VkDecoderGlobalState::on_vkQueueSubmit2KHR(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkQueue queue, uint32_t submitCount,
                                                    const VkSubmitInfo2* pSubmits, VkFence fence) {
    return mImpl->on_vkQueueSubmit(pool, apiCallHandle, Boxed<VkQueue>(queue), submitCount,
                                   pSubmits, fence);
}

VkResult VkDecoderGlobalState::on_vkQueueWaitIdle(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkQueue queue) {
    return mImpl->on_vkQueueWaitIdle(pool, apiCallHandle, Boxed<VkQueue>(queue));
}

VkResult VkDecoderGlobalState::on_vkResetCommandBuffer(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkCommandBuffer commandBuffer,
                                                       VkCommandBufferResetFlags flags) {
    return mImpl->on_vkResetCommandBuffer(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), flags);
}

void VkDecoderGlobalState::on_vkFreeCommandBuffers(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device, VkCommandPool commandPool,
                                                   uint32_t commandBufferCount,
                                                   const VkCommandBuffer* pCommandBuffers) {
    return mImpl->on_vkFreeCommandBuffers(pool, apiCallHandle, Boxed<VkDevice>(device), commandPool,
                                          commandBufferCount, pCommandBuffers);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceExternalSemaphoreProperties(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalSemaphoreInfo* pExternalSemaphoreInfo,
    VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
    return mImpl->on_vkGetPhysicalDeviceExternalSemaphoreProperties(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pExternalSemaphoreInfo, pExternalSemaphoreProperties);
}

void VkDecoderGlobalState::on_vkGetPhysicalDeviceExternalSemaphorePropertiesKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalSemaphoreInfo* pExternalSemaphoreInfo,
    VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
    return mImpl->on_vkGetPhysicalDeviceExternalSemaphoreProperties(
        pool, apiCallHandle, Boxed<VkPhysicalDevice>(physicalDevice), pExternalSemaphoreInfo, pExternalSemaphoreProperties);
}

// Descriptor update templates
VkResult VkDecoderGlobalState::on_vkCreateDescriptorUpdateTemplate(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
    return mImpl->on_vkCreateDescriptorUpdateTemplate(
        pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr, pDescriptorUpdateTemplate);
}

VkResult VkDecoderGlobalState::on_vkCreateDescriptorUpdateTemplateKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
    return mImpl->on_vkCreateDescriptorUpdateTemplateKHR(
        pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr, pDescriptorUpdateTemplate);
}

void VkDecoderGlobalState::on_vkDestroyDescriptorUpdateTemplate(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyDescriptorUpdateTemplate(pool, apiCallHandle, Boxed<VkDevice>(boxed_device),
                                                descriptorUpdateTemplate, nullptr);
}

void VkDecoderGlobalState::on_vkDestroyDescriptorUpdateTemplateKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyDescriptorUpdateTemplateKHR(pool, apiCallHandle, Boxed<VkDevice>(boxed_device),
                                                   descriptorUpdateTemplate, nullptr);
}

void VkDecoderGlobalState::on_vkUpdateDescriptorSetWithTemplateSizedGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    uint32_t imageInfoCount, uint32_t bufferInfoCount, uint32_t bufferViewCount,
    const uint32_t* pImageInfoEntryIndices, const uint32_t* pBufferInfoEntryIndices,
    const uint32_t* pBufferViewEntryIndices, const VkDescriptorImageInfo* pImageInfos,
    const VkDescriptorBufferInfo* pBufferInfos, const VkBufferView* pBufferViews) {
    mImpl->on_vkUpdateDescriptorSetWithTemplateSizedGOOGLE(
        pool, apiCallHandle, Boxed<VkDevice>(boxed_device), descriptorSet, descriptorUpdateTemplate, imageInfoCount,
        bufferInfoCount, bufferViewCount, pImageInfoEntryIndices, pBufferInfoEntryIndices,
        pBufferViewEntryIndices, pImageInfos, pBufferInfos, pBufferViews);
}

void VkDecoderGlobalState::on_vkUpdateDescriptorSetWithTemplateSized2GOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    uint32_t imageInfoCount, uint32_t bufferInfoCount, uint32_t bufferViewCount,
    uint32_t inlineUniformBlockCount, const uint32_t* pImageInfoEntryIndices,
    const uint32_t* pBufferInfoEntryIndices, const uint32_t* pBufferViewEntryIndices,
    const VkDescriptorImageInfo* pImageInfos, const VkDescriptorBufferInfo* pBufferInfos,
    const VkBufferView* pBufferViews, const uint8_t* pInlineUniformBlockData) {
    mImpl->on_vkUpdateDescriptorSetWithTemplateSized2GOOGLE(
        pool, apiCallHandle, Boxed<VkDevice>(boxed_device), descriptorSet, descriptorUpdateTemplate, imageInfoCount,
        bufferInfoCount, bufferViewCount, inlineUniformBlockCount, pImageInfoEntryIndices,
        pBufferInfoEntryIndices, pBufferViewEntryIndices, pImageInfos, pBufferInfos, pBufferViews,
        pInlineUniformBlockData);
}

VkResult VkDecoderGlobalState::on_vkBeginCommandBuffer(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkCommandBuffer commandBuffer,
                                                       const VkCommandBufferBeginInfo* pBeginInfo,
                                                       const VkDecoderContext& context) {
    return mImpl->on_vkBeginCommandBuffer(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pBeginInfo, context);
}

void VkDecoderGlobalState::on_vkBeginCommandBufferAsyncGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo,
    const VkDecoderContext& context) {
    mImpl->on_vkBeginCommandBuffer(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pBeginInfo, context);
}

VkResult VkDecoderGlobalState::on_vkEndCommandBuffer(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkCommandBuffer commandBuffer,
                                                     const VkDecoderContext& context) {
    return mImpl->on_vkEndCommandBuffer(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), context);
}

void VkDecoderGlobalState::on_vkEndCommandBufferAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                            VkSnapshotApiCallHandle apiCallHandle,
                                                            VkCommandBuffer commandBuffer,
                                                            const VkDecoderContext& context) {
    mImpl->on_vkEndCommandBufferAsyncGOOGLE(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), context);
}

void VkDecoderGlobalState::on_vkResetCommandBufferAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                              VkSnapshotApiCallHandle apiCallHandle,
                                                              VkCommandBuffer commandBuffer,
                                                              VkCommandBufferResetFlags flags) {
    mImpl->on_vkResetCommandBufferAsyncGOOGLE(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), flags);
}

void VkDecoderGlobalState::on_vkCommandBufferHostSyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                            VkSnapshotApiCallHandle apiCallHandle,
                                                            VkCommandBuffer commandBuffer,
                                                            uint32_t needHostSync,
                                                            uint32_t sequenceNumber) {
    mImpl->hostSyncCommandBuffer("hostSync", Boxed<VkCommandBuffer>(commandBuffer), needHostSync, sequenceNumber);
}

VkResult VkDecoderGlobalState::on_vkCreateImageWithRequirementsGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkImage* pImage,
    VkMemoryRequirements* pMemoryRequirements) {
    return mImpl->on_vkCreateImageWithRequirementsGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo,
                                                         nullptr, pImage, pMemoryRequirements);
}

VkResult VkDecoderGlobalState::on_vkCreateBufferWithRequirementsGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkBufferCreateInfo* pCreateInfo, const VkAllocationCallbacks*, VkBuffer* pBuffer,
    VkMemoryRequirements* pMemoryRequirements) {
    return mImpl->on_vkCreateBufferWithRequirementsGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo,
                                                          nullptr, pBuffer, pMemoryRequirements);
}

void VkDecoderGlobalState::on_vkCmdSetEvent(gfxstream::base::BumpPool* pool,
                                            VkSnapshotApiCallHandle apiCallHandle,
                                            VkCommandBuffer commandBuffer, VkEvent event,
                                            VkPipelineStageFlags stageMask) {
    mImpl->on_vkCmdSetEvent(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), event, stageMask);
}

void VkDecoderGlobalState::on_vkCmdResetEvent(gfxstream::base::BumpPool* pool,
                                              VkSnapshotApiCallHandle apiCallHandle,
                                              VkCommandBuffer commandBuffer, VkEvent event,
                                              VkPipelineStageFlags stageMask) {
    mImpl->on_vkCmdResetEvent(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), event, stageMask);
}

void VkDecoderGlobalState::on_vkCmdBindPipeline(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkCommandBuffer commandBuffer,
                                                VkPipelineBindPoint pipelineBindPoint,
                                                VkPipeline pipeline) {
    mImpl->on_vkCmdBindPipeline(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pipelineBindPoint, pipeline);
}

void VkDecoderGlobalState::on_vkCmdBindDescriptorSets(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets,
    uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets) {
    mImpl->on_vkCmdBindDescriptorSets(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pipelineBindPoint, layout,
                                      firstSet, descriptorSetCount, pDescriptorSets,
                                      dynamicOffsetCount, pDynamicOffsets);
}

VkResult VkDecoderGlobalState::on_vkCreateRenderPass(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkDevice boxed_device,
                                                     const VkRenderPassCreateInfo* pCreateInfo,
                                                     const VkAllocationCallbacks*,
                                                     VkRenderPass* pRenderPass) {
    return mImpl->on_vkCreateRenderPass(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                        pRenderPass);
}

VkResult VkDecoderGlobalState::on_vkCreateRenderPass2(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice boxed_device,
                                                      const VkRenderPassCreateInfo2* pCreateInfo,
                                                      const VkAllocationCallbacks*,
                                                      VkRenderPass* pRenderPass) {
    return mImpl->on_vkCreateRenderPass2(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                         pRenderPass);
}

VkResult VkDecoderGlobalState::on_vkCreateRenderPass2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice boxed_device,
    const VkRenderPassCreateInfo2KHR* pCreateInfo, const VkAllocationCallbacks*,
    VkRenderPass* pRenderPass) {
    return mImpl->on_vkCreateRenderPass2(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                         pRenderPass);
}

void VkDecoderGlobalState::on_vkDestroyRenderPass(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice boxed_device, VkRenderPass renderPass,
                                                  const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyRenderPass(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), renderPass, nullptr);
}

void VkDecoderGlobalState::on_vkCmdBeginRenderPass(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkCommandBuffer commandBuffer,
                                                   const VkRenderPassBeginInfo* pRenderPassBegin,
                                                   VkSubpassContents contents) {
    return mImpl->on_vkCmdBeginRenderPass(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pRenderPassBegin,
                                          contents);
}

void VkDecoderGlobalState::on_vkCmdBeginRenderPass2(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkCommandBuffer commandBuffer,
                                                    const VkRenderPassBeginInfo* pRenderPassBegin,
                                                    const VkSubpassBeginInfo* pSubpassBeginInfo) {
    return mImpl->on_vkCmdBeginRenderPass2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pRenderPassBegin,
                                           pSubpassBeginInfo);
}

void VkDecoderGlobalState::on_vkCmdBeginRenderPass2KHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin,
    const VkSubpassBeginInfo* pSubpassBeginInfo) {
    return mImpl->on_vkCmdBeginRenderPass2(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), pRenderPassBegin,
                                           pSubpassBeginInfo);
}

void VkDecoderGlobalState::on_vkCmdBeginRendering(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkCommandBuffer commandBuffer,
                                                  const VkRenderingInfo* pRenderingInfo) {
    mImpl->on_vkCmdBeginRendering(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer),
                                  pRenderingInfo);
}

void VkDecoderGlobalState::on_vkCmdBeginRenderingKHR(gfxstream::base::BumpPool* pool,
                                                     VkSnapshotApiCallHandle apiCallHandle,
                                                     VkCommandBuffer commandBuffer,
                                                     const VkRenderingInfo* pRenderingInfo) {
    mImpl->on_vkCmdBeginRenderingKHR(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer),
                                     pRenderingInfo);
}

VkResult VkDecoderGlobalState::on_vkCreateFramebuffer(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice boxed_device,
                                                      const VkFramebufferCreateInfo* pCreateInfo,
                                                      const VkAllocationCallbacks*,
                                                      VkFramebuffer* pFramebuffer) {
    return mImpl->on_vkCreateFramebuffer(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr,
                                         pFramebuffer);
}

VkResult VkDecoderGlobalState::on_vkSetEvent(gfxstream::base::BumpPool* pool,
                                             VkSnapshotApiCallHandle apiCallHandle,
                                             VkDevice boxed_device, VkEvent event) {
    return mImpl->on_vkSetEvent(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), event);
}

VkResult VkDecoderGlobalState::on_vkResetEvent(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               VkDevice boxed_device, VkEvent event) {
    return mImpl->on_vkResetEvent(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), event);
}

VkResult VkDecoderGlobalState::on_vkCreateEvent(gfxstream::base::BumpPool* pool,
                                                VkSnapshotApiCallHandle apiCallHandle,
                                                VkDevice boxed_device,
                                                const VkEventCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks*, VkEvent* pEvent) {
    return mImpl->on_vkCreateEvent(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), pCreateInfo, nullptr, pEvent);
}

void VkDecoderGlobalState::on_vkDestroyFramebuffer(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice boxed_device, VkFramebuffer framebuffer,
                                                   const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyFramebuffer(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), framebuffer, nullptr);
}

void VkDecoderGlobalState::on_vkDestroyEvent(gfxstream::base::BumpPool* pool,
                                             VkSnapshotApiCallHandle apiCallHandle,
                                             VkDevice boxed_device, VkEvent event,
                                             const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyEvent(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), event, nullptr);
}

VkResult VkDecoderGlobalState::on_vkCreateQueryPool(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkDevice boxed_device,
                                                    const VkQueryPoolCreateInfo* pCreateInfo,
                                                    const VkAllocationCallbacks*,
                                                    VkQueryPool* pQueryPool) {
    return mImpl->on_vkCreateQueryPool(pool, apiCallHandle, Boxed<VkDevice>(boxed_device),
                                       pCreateInfo, nullptr, pQueryPool);
}

void VkDecoderGlobalState::on_vkDestroyQueryPool(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle,
                                                 VkDevice boxed_device, VkQueryPool queryPool,
                                                 const VkAllocationCallbacks*) {
    mImpl->on_vkDestroyQueryPool(pool, apiCallHandle, Boxed<VkDevice>(boxed_device), queryPool,
                                 nullptr);
}

void VkDecoderGlobalState::on_vkQueueHostSyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkQueue queue, uint32_t needHostSync,
                                                    uint32_t sequenceNumber) {
    mImpl->hostSyncQueue("hostSyncQueue", Boxed<VkQueue>(queue), needHostSync, sequenceNumber);
}

void VkDecoderGlobalState::on_vkCmdCopyQueryPoolResults(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle,
    VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount,
    VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize stride, VkQueryResultFlags flags) {
    mImpl->on_vkCmdCopyQueryPoolResults(pool, apiCallHandle, Boxed<VkCommandBuffer>(commandBuffer), queryPool, firstQuery,
                                        queryCount, dstBuffer, dstOffset, stride, flags);
}

void VkDecoderGlobalState::on_vkQueueSubmitAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkQueue queue, uint32_t submitCount,
                                                       const VkSubmitInfo* pSubmits,
                                                       VkFence fence) {
    mImpl->on_vkQueueSubmit(pool, apiCallHandle, Boxed<VkQueue>(queue), submitCount, pSubmits, fence);
}

void VkDecoderGlobalState::on_vkQueueSubmitAsync2GOOGLE(gfxstream::base::BumpPool* pool,
                                                        VkSnapshotApiCallHandle apiCallHandle,
                                                        VkQueue queue, uint32_t submitCount,
                                                        const VkSubmitInfo2* pSubmits,
                                                        VkFence fence) {
    mImpl->on_vkQueueSubmit(pool, apiCallHandle, Boxed<VkQueue>(queue), submitCount, pSubmits, fence);
}

void VkDecoderGlobalState::on_vkQueueWaitIdleAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                         VkSnapshotApiCallHandle apiCallHandle,
                                                         VkQueue queue) {
    mImpl->on_vkQueueWaitIdle(pool, apiCallHandle, Boxed<VkQueue>(queue));
}

// The following are the same as the synchronous reset calls, but the guest does not wait for the
// result. Only sent by guests when the host advertises vulkanCapset::hasAsyncResets.
void VkDecoderGlobalState::on_vkResetFencesAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkDevice device, uint32_t fenceCount,
                                                       const VkFence* pFences) {
    VkResult result =
        mImpl->on_vkResetFences(pool, apiCallHandle, Boxed<VkDevice>(device), fenceCount, pFences);
    if (result != VK_SUCCESS) {
        GFXSTREAM_ERROR("vkResetFencesAsyncGOOGLE failed: %s (%d), device=%p, fenceCount=%u",
                        string_VkResult(result), result, device, fenceCount);
        if (result == VK_ERROR_DEVICE_LOST) {
            mImpl->markDeviceLost(unbox_VkDevice(Boxed<VkDevice>(device)));
            mImpl->on_DeviceLost();
        }
    }
}

void VkDecoderGlobalState::on_vkResetCommandPoolAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                            VkSnapshotApiCallHandle apiCallHandle,
                                                            VkDevice device,
                                                            VkCommandPool commandPool,
                                                            VkCommandPoolResetFlags flags) {
    VkResult result = mImpl->on_vkResetCommandPool(pool, apiCallHandle, Boxed<VkDevice>(device),
                                                   commandPool, flags);
    if (result != VK_SUCCESS) {
        GFXSTREAM_ERROR(
            "vkResetCommandPoolAsyncGOOGLE failed: %s (%d), device=%p, commandPool=%p, flags=0x%x",
            string_VkResult(result), result, device, commandPool, flags);
        if (result == VK_ERROR_DEVICE_LOST) {
            mImpl->markDeviceLost(unbox_VkDevice(Boxed<VkDevice>(device)));
            mImpl->on_DeviceLost();
        }
    }
}

void VkDecoderGlobalState::on_vkResetDescriptorPoolAsyncGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkDescriptorPool descriptorPool, VkDescriptorPoolResetFlags flags) {
    VkResult result = mImpl->on_vkResetDescriptorPool(pool, apiCallHandle, Boxed<VkDevice>(device),
                                                      descriptorPool, flags);
    if (result != VK_SUCCESS) {
        GFXSTREAM_ERROR(
            "vkResetDescriptorPoolAsyncGOOGLE failed: %s (%d), device=%p, descriptorPool=%p, "
            "flags=0x%x",
            string_VkResult(result), result, device, descriptorPool, flags);
        if (result == VK_ERROR_DEVICE_LOST) {
            mImpl->markDeviceLost(unbox_VkDevice(Boxed<VkDevice>(device)));
            mImpl->on_DeviceLost();
        }
    }
}

void VkDecoderGlobalState::on_vkResetEventAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device, VkEvent event) {
    VkResult result = mImpl->on_vkResetEvent(pool, apiCallHandle, Boxed<VkDevice>(device), event);
    if (result != VK_SUCCESS) {
        GFXSTREAM_ERROR("vkResetEventAsyncGOOGLE failed: %s (%d), device=%p, event=%p",
                        string_VkResult(result), result, device, event);
        if (result == VK_ERROR_DEVICE_LOST) {
            mImpl->markDeviceLost(unbox_VkDevice(Boxed<VkDevice>(device)));
            mImpl->on_DeviceLost();
        }
    }
}

void VkDecoderGlobalState::on_vkQueueBindSparseAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                           VkSnapshotApiCallHandle apiCallHandle,
                                                           VkQueue queue, uint32_t bindInfoCount,
                                                           const VkBindSparseInfo* pBindInfo,
                                                           VkFence fence) {
    VkResult res =
        mImpl->on_vkQueueBindSparse(pool, apiCallHandle, Boxed<VkQueue>(queue), bindInfoCount, pBindInfo, fence);
    if (res != VK_SUCCESS) {
        // Report an error here as we don't use the result after this call
        GFXSTREAM_ERROR("vkQueueBindSparse failed with: %s [%d], bindInfoCount=%d, fence=%p",
                        string_VkResult(res), res, bindInfoCount, fence);
        if (res == VK_ERROR_DEVICE_LOST) {
            mImpl->markQueueDeviceLost(unbox_VkQueue(Boxed<VkQueue>(queue)));
        }
    }
}

void VkDecoderGlobalState::on_vkGetLinearImageLayoutGOOGLE(gfxstream::base::BumpPool* pool,
                                                           VkSnapshotApiCallHandle apiCallHandle,
                                                           VkDevice device, VkFormat format,
                                                           VkDeviceSize* pOffset,
                                                           VkDeviceSize* pRowPitchAlignment) {
    mImpl->on_vkGetLinearImageLayoutGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), format, pOffset,
                                           pRowPitchAlignment);
}

void VkDecoderGlobalState::on_vkGetLinearImageLayout2GOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkImageCreateInfo* pCreateInfo, VkDeviceSize* pOffset, VkDeviceSize* pRowPitchAlignment) {
    mImpl->on_vkGetLinearImageLayout2GOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, pOffset,
                                            pRowPitchAlignment);
}

void VkDecoderGlobalState::on_vkQueueFlushCommandsGOOGLE(gfxstream::base::BumpPool* pool,
                                                         VkSnapshotApiCallHandle apiCallHandle,
                                                         VkQueue queue,
                                                         VkCommandBuffer commandBuffer,
                                                         VkDeviceSize dataSize, const void* pData,
                                                         const VkDecoderContext& context) {
    mImpl->on_vkQueueFlushCommandsGOOGLE(pool, apiCallHandle, Boxed<VkQueue>(queue), Boxed<VkCommandBuffer>(commandBuffer), dataSize, pData,
                                         context);
}

void VkDecoderGlobalState::on_vkQueueFlushCommandsFromAuxMemoryGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
    VkCommandBuffer commandBuffer, VkDeviceMemory deviceMemory, VkDeviceSize dataOffset,
    VkDeviceSize dataSize, const VkDecoderContext& context) {
    mImpl->on_vkQueueFlushCommandsFromAuxMemoryGOOGLE(pool, apiCallHandle, Boxed<VkQueue>(queue), commandBuffer,
                                                      deviceMemory, dataOffset, dataSize, context);
}

void VkDecoderGlobalState::on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
    uint32_t descriptorPoolCount, const VkDescriptorPool* pDescriptorPools,
    uint32_t descriptorSetCount, const VkDescriptorSetLayout* pDescriptorSetLayouts,
    const uint64_t* pDescriptorSetPoolIds, const uint32_t* pDescriptorSetWhichPool,
    const uint32_t* pDescriptorSetPendingAllocation,
    const uint32_t* pDescriptorWriteStartingIndices, uint32_t pendingDescriptorWriteCount,
    const VkWriteDescriptorSet* pPendingDescriptorWrites) {
    mImpl->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        pool, apiCallHandle, Boxed<VkQueue>(queue), descriptorPoolCount, pDescriptorPools, descriptorSetCount,
        pDescriptorSetLayouts, pDescriptorSetPoolIds, pDescriptorSetWhichPool,
        pDescriptorSetPendingAllocation, pDescriptorWriteStartingIndices,
        pendingDescriptorWriteCount, pPendingDescriptorWrites);
}

void VkDecoderGlobalState::on_vkCollectDescriptorPoolIdsGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkDescriptorPool descriptorPool, uint32_t* pPoolIdCount, uint64_t* pPoolIds) {
    mImpl->on_vkCollectDescriptorPoolIdsGOOGLE(pool, apiCallHandle, Boxed<VkDevice>(device), descriptorPool,
                                               pPoolIdCount, pPoolIds);
}

VkResult VkDecoderGlobalState::on_vkQueueBindSparse(gfxstream::base::BumpPool* pool,
                                                    VkSnapshotApiCallHandle apiCallHandle,
                                                    VkQueue queue, uint32_t bindInfoCount,
                                                    const VkBindSparseInfo* pBindInfo,
                                                    VkFence fence) {
    return mImpl->on_vkQueueBindSparse(pool, apiCallHandle, Boxed<VkQueue>(queue), bindInfoCount, pBindInfo, fence);
}

void VkDecoderGlobalState::on_vkQueueSignalReleaseImageANDROIDAsyncGOOGLE(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkQueue queue,
    uint32_t waitSemaphoreCount, const VkSemaphore* pWaitSemaphores, VkImage image) {
    int fenceFd;
    mImpl->on_vkQueueSignalReleaseImageANDROID(pool, apiCallHandle, Boxed<VkQueue>(queue), waitSemaphoreCount,
                                               pWaitSemaphores, image, &fenceFd);
}

void VkDecoderGlobalState::on_vkTraceAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                 VkSnapshotApiCallHandle apiCallHandle, uint64_t id) {
    mImpl->on_vkTraceAsyncGOOGLE(pool, apiCallHandle, id);
}

void VkDecoderGlobalState::on_vkSetDebugMetadataAsyncGOOGLE(gfxstream::base::BumpPool* pool,
                                                            VkSnapshotApiCallHandle apiCallHandle,
                                                            const VkDebugMetadataGOOGLE* pMetadata) {
    mImpl->on_vkSetDebugMetadataAsyncGOOGLE(pool, apiCallHandle, pMetadata);
}

VkResult VkDecoderGlobalState::on_vkCreateSamplerYcbcrConversion(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkSamplerYcbcrConversionCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkSamplerYcbcrConversion* pYcbcrConversion) {
    return mImpl->on_vkCreateSamplerYcbcrConversion(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo,
                                                    nullptr, pYcbcrConversion);
}

VkResult VkDecoderGlobalState::on_vkCreateSamplerYcbcrConversionKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkSamplerYcbcrConversionCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
    VkSamplerYcbcrConversion* pYcbcrConversion) {
    return mImpl->on_vkCreateSamplerYcbcrConversion(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo,
                                                    nullptr, pYcbcrConversion);
}

void VkDecoderGlobalState::on_vkDestroySamplerYcbcrConversion(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkSamplerYcbcrConversion ycbcrConversion, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroySamplerYcbcrConversion(pool, apiCallHandle, Boxed<VkDevice>(device), ycbcrConversion,
                                              nullptr);
}

void VkDecoderGlobalState::on_vkDestroySamplerYcbcrConversionKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    VkSamplerYcbcrConversion ycbcrConversion, const VkAllocationCallbacks*) {
    mImpl->on_vkDestroySamplerYcbcrConversion(pool, apiCallHandle, Boxed<VkDevice>(device), ycbcrConversion,
                                              nullptr);
}

VkResult VkDecoderGlobalState::on_vkEnumeratePhysicalDeviceGroups(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkInstance instance,
    uint32_t* pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
    return mImpl->on_vkEnumeratePhysicalDeviceGroups(
        pool, apiCallHandle, Boxed<VkInstance>(instance), pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
}

VkResult VkDecoderGlobalState::on_vkEnumeratePhysicalDeviceGroupsKHR(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkInstance instance,
    uint32_t* pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
    return mImpl->on_vkEnumeratePhysicalDeviceGroups(
        pool, apiCallHandle, Boxed<VkInstance>(instance), pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
}

VkResult VkDecoderGlobalState::on_vkCreatePrivateDataSlotEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkPrivateDataSlotCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
    VkPrivateDataSlot* pPrivateDataSlot) {
    return mImpl->on_vkCreatePrivateDataSlotEXT(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo,
                                                pAllocator, pPrivateDataSlot);
}

void VkDecoderGlobalState::on_vkDestroyPrivateDataSlotEXT(gfxstream::base::BumpPool* pool,
                                                          VkSnapshotApiCallHandle apiCallHandle,
                                                          VkDevice device,
                                                          VkPrivateDataSlot privateDataSlot,
                                                          const VkAllocationCallbacks* pAllocator) {
    mImpl->on_vkDestroyPrivateDataSlotEXT(pool, apiCallHandle, Boxed<VkDevice>(device), privateDataSlot, pAllocator);
}

void VkDecoderGlobalState::on_vkGetPrivateDataEXT(gfxstream::base::BumpPool* pool,
                                                  VkSnapshotApiCallHandle apiCallHandle,
                                                  VkDevice device, VkObjectType objectType,
                                                  uint64_t objectHandle,
                                                  VkPrivateDataSlot privateDataSlot,
                                                  uint64_t* pData) {
    mImpl->on_vkGetPrivateDataEXT(pool, apiCallHandle, Boxed<VkDevice>(device), objectType, objectHandle,
                                  privateDataSlot, pData);
}

VkResult VkDecoderGlobalState::on_vkSetPrivateDataEXT(gfxstream::base::BumpPool* pool,
                                                      VkSnapshotApiCallHandle apiCallHandle,
                                                      VkDevice device, VkObjectType objectType,
                                                      uint64_t objectHandle,
                                                      VkPrivateDataSlot privateDataSlot,
                                                      uint64_t data) {
    return mImpl->on_vkSetPrivateDataEXT(pool, apiCallHandle, Boxed<VkDevice>(device), objectType, objectHandle,
                                         privateDataSlot, data);
}

VkResult VkDecoderGlobalState::on_vkCreatePrivateDataSlot(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkPrivateDataSlotCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
    VkPrivateDataSlot* pPrivateDataSlot) {
    return mImpl->on_vkCreatePrivateDataSlot(pool, apiCallHandle, Boxed<VkDevice>(device), pCreateInfo, pAllocator,
                                             pPrivateDataSlot);
}

void VkDecoderGlobalState::on_vkDestroyPrivateDataSlot(gfxstream::base::BumpPool* pool,
                                                       VkSnapshotApiCallHandle apiCallHandle,
                                                       VkDevice device,
                                                       VkPrivateDataSlot privateDataSlot,
                                                       const VkAllocationCallbacks* pAllocator) {
    mImpl->on_vkDestroyPrivateDataSlot(pool, apiCallHandle, Boxed<VkDevice>(device), privateDataSlot, pAllocator);
}

void VkDecoderGlobalState::on_vkGetPrivateData(gfxstream::base::BumpPool* pool,
                                               VkSnapshotApiCallHandle apiCallHandle,
                                               VkDevice device, VkObjectType objectType,
                                               uint64_t objectHandle,
                                               VkPrivateDataSlot privateDataSlot, uint64_t* pData) {
    mImpl->on_vkGetPrivateData(pool, apiCallHandle, Boxed<VkDevice>(device), objectType, objectHandle,
                               privateDataSlot, pData);
}

VkResult VkDecoderGlobalState::on_vkSetPrivateData(gfxstream::base::BumpPool* pool,
                                                   VkSnapshotApiCallHandle apiCallHandle,
                                                   VkDevice device, VkObjectType objectType,
                                                   uint64_t objectHandle,
                                                   VkPrivateDataSlot privateDataSlot,
                                                   uint64_t data) {
    return mImpl->on_vkSetPrivateData(pool, apiCallHandle, Boxed<VkDevice>(device), objectType, objectHandle,
                                      privateDataSlot, data);
}

VkResult VkDecoderGlobalState::on_vkSetDebugUtilsObjectNameEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDebugUtilsObjectNameInfoEXT* pNameInfo) {
    return mImpl->on_vkSetDebugUtilsObjectNameEXT(pool, apiCallHandle, Boxed<VkDevice>(device), pNameInfo);
}

VkResult VkDecoderGlobalState::on_vkSetDebugUtilsObjectTagEXT(
    gfxstream::base::BumpPool* pool, VkSnapshotApiCallHandle apiCallHandle, VkDevice device,
    const VkDebugUtilsObjectTagInfoEXT* pTagInfo) {
    return mImpl->on_vkSetDebugUtilsObjectTagEXT(pool, apiCallHandle, Boxed<VkDevice>(device), pTagInfo);
}

void VkDecoderGlobalState::on_DeviceLost() { mImpl->on_DeviceLost(); }

VkDecoderGlobalState::SyncFdFence VkDecoderGlobalState::acquireSyncFdFence(
    Boxed<VkFence> boxed_fence) {
    return mImpl->acquireSyncFdFence(boxed_fence);
}

VkResult VkDecoderGlobalState::waitForSyncFdFence(const SyncFdFence& fence, uint64_t timeout) {
    return mImpl->waitForSyncFdFence(fence, timeout);
}

VkResult VkDecoderGlobalState::waitForExportedSemaphoreSync(Boxed<VkDevice> boxed_device,
                                                            uint64_t syncId, uint64_t timeout) {
    // A boxed VkFence is never a sync id: on_vkGetSemaphoreGOOGLE() rejects those, and
    // VkFence exports are waited on with acquireSyncFdFence() / waitForSyncFdFence().
    if (syncId == 0 || BoxedHandleManager::Store::EM::getHandleType(syncId) == Tag_VkFence) {
        return VK_SUCCESS;
    }
    if (!boxed_device ||
        BoxedHandleManager::Store::EM::getHandleType(boxed_device.toRaw()) != Tag_VkDevice) {
        return VK_SUCCESS;
    }
    VkDevice device = try_unbox_VkDevice(boxed_device);
    if (device == VK_NULL_HANDLE) {
        return VK_SUCCESS;
    }
    return mImpl->waitForExportedSemaphoreSync(device, syncId, timeout);
}

void VkDecoderGlobalState::cleanupContextExportedSemaphoreSyncs(uint32_t contextId) {
    mImpl->cleanupContextExportedSemaphoreSyncs(contextId);
}

AsyncResult VkDecoderGlobalState::registerQsriCallback(Boxed<VkImage> image,
                                                       VkQsriTimeline::Callback callback) {
    return mImpl->registerQsriCallback(image, std::move(callback));
}

void VkDecoderGlobalState::deviceMemoryTransform_tohost(VkDeviceMemory* memory,
                                                        uint32_t memoryCount, VkDeviceSize* offset,
                                                        uint32_t offsetCount, VkDeviceSize* size,
                                                        uint32_t sizeCount, uint32_t* typeIndex,
                                                        uint32_t typeIndexCount, uint32_t* typeBits,
                                                        uint32_t typeBitsCount) {
    // Not used currently
    (void)memory;
    (void)memoryCount;
    (void)offset;
    (void)offsetCount;
    (void)size;
    (void)sizeCount;
    (void)typeIndex;
    (void)typeIndexCount;
    (void)typeBits;
    (void)typeBitsCount;
}

void VkDecoderGlobalState::deviceMemoryTransform_fromhost(
    VkDeviceMemory* memory, uint32_t memoryCount, VkDeviceSize* offset, uint32_t offsetCount,
    VkDeviceSize* size, uint32_t sizeCount, uint32_t* typeIndex, uint32_t typeIndexCount,
    uint32_t* typeBits, uint32_t typeBitsCount) {
    // Not used currently
    (void)memory;
    (void)memoryCount;
    (void)offset;
    (void)offsetCount;
    (void)size;
    (void)sizeCount;
    (void)typeIndex;
    (void)typeIndexCount;
    (void)typeBits;
    (void)typeBitsCount;
}

VkDecoderSnapshot* VkDecoderGlobalState::snapshot() { return mImpl->snapshot(); }

#define DEFINE_TRANSFORMED_TYPE_IMPL(type)                                                        \
    void VkDecoderGlobalState::transformImpl_##type##_tohost(const type* val, uint32_t count) {   \
        mImpl->transformImpl_##type##_tohost(val, count);                                         \
    }                                                                                             \
    void VkDecoderGlobalState::transformImpl_##type##_fromhost(const type* val, uint32_t count) { \
        mImpl->transformImpl_##type##_fromhost(val, count);                                       \
    }

LIST_TRANSFORMED_TYPES(DEFINE_TRANSFORMED_TYPE_IMPL)

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
