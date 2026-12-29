// Copyright 2024 The Android Open Source Project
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

#pragma once

#include <vulkan/vulkan.h>

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

#include <stdlib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "vk_vvl_configuration.h"

#include "common/goldfish_vk_deepcopy.h"
#include "debug_utils_helper.h"
#include "device_op_tracker.h"
#include "emulated_textures/compressed_image_info.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/handle.h"
#include "gfxstream/memory/SharedMemory.h"
#include "gfxstream/memory/heap_memory.h"
#include "gfxstream/synchronization/ConditionVariable.h"
#include "gfxstream/synchronization/Lock.h"
#include "render-utils/stream.h"
#include "vk_android_native_buffer_operations.h"
#include "vk_emulated_physical_device_memory.h"
#include "vk_emulated_physical_device_queue.h"
#include "vk_format_utils.h"
#include "vulkan_boxed_handles.h"

namespace gfxstream {
namespace host {
class ProcessResources;
namespace vk {

template <class TDispatch>
class ExternalFencePool {
   public:
    enum class PooledFenceState {
        // Fence may have pending GPU work or be signaled; vkGetFenceStatus must confirm VK_SUCCESS.
        kPendingOrSignaled,
        // Fence is known to be unsignaled with no pending GPU work (never submitted since
        // creation or last reset).
        kIdleUnsignaled,
    };

    ExternalFencePool(TDispatch* dispatch, VkDevice device)
        : m_vk(dispatch), mDevice(device), mMaxSize(5) {}

    ~ExternalFencePool() {
        if (!mPool.empty()) {
            GFXSTREAM_FATAL(
                "External fence pool for VkDevice:%p destroyed but %zu fences still not destroyed.",
                mDevice, mPool.size());
        }
    }

    void add(VkFence fence, PooledFenceState state = PooledFenceState::kPendingOrSignaled) {
        gfxstream::base::AutoLock lock(mLock);
        mPool.push_back({fence, state});
        if (mPool.size() > mMaxSize) {
            GFXSTREAM_INFO("External fence pool for %p has increased to size %d", mDevice,
                           mPool.size());
            mMaxSize = mPool.size();
        }
    }

    // Returns a reusable fence from the pool matching `pCreateInfo` via `outFence`, skipping fences
    // for which `canReuse` returns false. If `onBeforeReuse` is provided, it is invoked after
    // removing the fence from the pool and before resetting it. Propagates driver errors (such as
    // VK_ERROR_DEVICE_LOST) instead of aborting.
    VkResult pop(const VkFenceCreateInfo* pCreateInfo, VkFence* outFence,
                 const std::function<bool(VkFence)>& canReuse = nullptr,
                 const std::function<void(VkFence)>& onBeforeReuse = nullptr) {
        *outFence = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool needsReset = false;
        const bool wantSignaled = (pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT) != 0;
        {
            gfxstream::base::AutoLock lock(mLock);
            auto it = mPool.end();
            if (!wantSignaled) {
                it = std::find_if(mPool.begin(), mPool.end(), [&](const PooledFence& entry) {
                    return entry.state == PooledFenceState::kIdleUnsignaled &&
                           (!canReuse || canReuse(entry.fence));
                });
            }
            VkResult error = VK_SUCCESS;
            if (it == mPool.end()) {
                it = std::find_if(mPool.begin(), mPool.end(), [&](const PooledFence& entry) {
                    if (entry.state != PooledFenceState::kPendingOrSignaled) {
                        return false;
                    }
                    if (canReuse && !canReuse(entry.fence)) {
                        return false;
                    }
                    VkResult status = m_vk->vkGetFenceStatus(mDevice, entry.fence);
                    if (status != VK_SUCCESS) {
                        if (status != VK_NOT_READY) {
                            error = status;
                            return true;
                        }

                        // Status is valid, but fence is not yet signaled
                        return false;
                    }
                    return true;
                });
                needsReset = !wantSignaled;
            }
            if (error != VK_SUCCESS) {
                return error;
            }
            if (it == mPool.end()) {
                return VK_SUCCESS;
            }

            fence = it->fence;
            mPool.erase(it);
        }

        if (onBeforeReuse) {
            onBeforeReuse(fence);
        }

        if (needsReset) {
            VkResult res = m_vk->vkResetFences(mDevice, 1, &fence);
            if (res != VK_SUCCESS) {
                add(fence, PooledFenceState::kPendingOrSignaled);
                return res;
            }
        }

        *outFence = fence;
        return VK_SUCCESS;
    }

    bool remove(VkFence fence) {
        gfxstream::base::AutoLock lock(mLock);
        auto it = std::find_if(mPool.begin(), mPool.end(),
                               [fence](const PooledFence& entry) { return entry.fence == fence; });
        if (it == mPool.end()) {
            return false;
        }
        mPool.erase(it);
        return true;
    }

    std::vector<VkFence> popAll() {
        gfxstream::base::AutoLock lock(mLock);
        std::vector<VkFence> popped;
        popped.reserve(mPool.size());
        for (const auto& entry : mPool) {
            popped.push_back(entry.fence);
        }
        mPool.clear();
        return popped;
    }

   private:
    struct PooledFence {
        VkFence fence;
        PooledFenceState state;
    };

    TDispatch* m_vk;
    VkDevice mDevice;
    gfxstream::base::Lock mLock;
    std::vector<PooledFence> mPool;
    size_t mMaxSize;
};

struct BoundMemoryRange {
   VkDeviceSize offset;
   VkDeviceSize size;
};

// Coordinates one-shot, thread-safe publication and teardown of a direct-mapped
// KVM/hypervisor memory region shared between MemoryInfo and the
// goldfish_address_space deallocation callback.
struct DirectMapState {
    enum State : uint8_t {
        kMapping = 0,
        kCancelPending = 1,
        kMapped = 2,
        kUnmapping = 3,
        kUnmapped = 4,
    };

    const uint64_t gpa;
    const uint64_t sizeToPage;
    const bool hasDeallocationCallback;

    std::atomic<uint8_t> unmapState{kMapping};
    std::atomic<bool> callbackFinished{false};
    // Guarded by VkDecoderGlobalState::Impl::mDirectMappedGpasMutex.
    bool callbacksClaimed = false;
    // Written only while holding both VkDecoderGlobalState::Impl::mDirectMappedGpasMutex and
    // doneMutex (in that order); may be read while holding either mutex.
    bool cleanupInProgress = false;
    // Guarded by doneMutex. Set once the claiming on_vkFreeMemory() finishes freeMemoryLocked()
    // (or observes the entry already extracted), so concurrent on_vkFreeMemorySyncGOOGLE()
    // callers wait until the Vulkan driver free has completed.
    bool memoryFreeFinished = false;
    std::mutex doneMutex;
    std::condition_variable doneCv;

    DirectMapState(uint64_t gpa, uint64_t sizeToPage, bool hasDeallocationCallback)
        : gpa(gpa),
          sizeToPage(sizeToPage),
          hasDeallocationCallback(hasDeallocationCallback) {}
};

// Virtio-gpu host-memory resources (ExternalMemoryMapping) may outlive the
// decoder's Vulkan objects when the guest frees/destroys Vulkan handles on the
// render stream before the VMM unmaps/unrefs the virtio resource on controlq.
// Keep native Vulkan handles, imported host heaps, validation callbacks, and
// driver entry points alive independently of boxed handles and
// VkDecoderGlobalState.
struct VirtioInstance {
    // Declared before destroy callbacks so it is destroyed after the callback
    // members and stays alive throughout destroyDebugMessenger() and destroy().
    std::unique_ptr<VVLContext> debugContext;
    std::function<void()> destroyDebugMessenger;
    std::function<void()> destroy;
    std::atomic<bool> abandoned{false};

    ~VirtioInstance() {
        if (abandoned.load(std::memory_order_acquire)) {
            // The leaked native instance/messenger may still invoke vk_debug_callback
            // with pUserData pointing to debugContext.
            (void)debugContext.release();
            return;
        }
        if (destroyDebugMessenger) {
            destroyDebugMessenger();
        }
        if (destroy) {
            destroy();
        }
    }
};

struct VirtioDevice {
    std::shared_ptr<VirtioInstance> instance;
    std::function<void()> destroy;
    std::atomic<bool> abandoned{false};

    void abandon() {
        abandoned.store(true, std::memory_order_release);
        if (instance) {
            instance->abandoned.store(true, std::memory_order_release);
        }
    }

    ~VirtioDevice() {
        if (!abandoned.load(std::memory_order_acquire) && destroy) {
            destroy();
        }
    }
};

struct VirtioAllocation {
    std::shared_ptr<VirtioDevice> device;
    std::unique_ptr<gfxstream::base::HeapMemory> heap;
    std::function<void()> release;

    ~VirtioAllocation() {
        if (!release) {
            return;  // Registration failed; MemoryInfo still owns the allocation.
        }
        if (device && device->abandoned.load(std::memory_order_acquire)) {
            // The driver may still be using imported pages after a failed wait.
            (void)heap.release();
            return;
        }
        release();  // Free imported device memory before releasing its host heap.
    }
};

// We always map the whole size on host.
// This makes it much easier to implement
// the memory map API.
struct MemoryInfo {
    // This indicates whether the VkDecoderGlobalState needs to clean up
    // and unmap the mapped memory; only the owner of the mapped memory
    // should call unmap.
    bool needUnmap = false;
    bool isHostVisible = false;
    // When ptr is null, it means the VkDeviceMemory object
    // is not currently mapped on the host (either non-HOST_VISIBLE or lazily unmapped).
    void* ptr = nullptr;
    VkDeviceSize size;
    // GLDirectMem info
    bool directMapped = false;
    // Set under mMutex when on_vkFreeMemory() claims freeing ownership across an out-of-lock
    // direct-map teardown, preventing concurrent frees from racing into a reused raw handle (ABA).
    bool freeing = false;
    std::shared_ptr<DirectMapState> directMapState;
    bool virtioGpuMapped = false;
    // When non-null, native unmap/free and any imported heapMemory ownership have moved
    // to virtioAllocation so they outlive guest teardown until the virtio resource drops.
    std::shared_ptr<VirtioAllocation> virtioAllocation;
    uint32_t caching = 0;
    uint64_t guestPhysAddr = 0;
    void* pageAlignedHva = nullptr;
    uint64_t sizeToPage = 0;
    uint64_t hostmemId = 0;
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkDeviceMemory> boxed;
    uint32_t memoryIndex = 0;
    // Set if the memory is backed by shared memory.
    std::optional<gfxstream::base::SharedMemory> sharedMemory;

    std::optional<gfxstream::base::HeapMemory> heapMemory;
    // virtio-gpu blobs
    uint64_t blobId = 0;
    // Non-zero VkExportMemoryAllocateInfo::handleTypes when allocated for ExternalBlob export.
    VkExternalMemoryHandleTypeFlags exportedExternalMemoryHandleTypes = 0;

    // Buffer, provided via vkAllocateMemory().
    std::optional<HandleType> boundBuffer;
    // ColorBuffer, provided via vkAllocateMemory().
    std::optional<HandleType> boundColorBuffer;
    std::unordered_map<VkImage, BoundMemoryRange> optimalImageMemoryRanges;
    // Waitables for in-flight submissions using a ShadowedImageMemory's linearImage backed by
    // this VkDeviceMemory, so vkFreeMemory is deferred until those submissions complete.
    std::vector<DeviceOpWaitable> pendingUses;
};

// to track VkEvent states
struct EventInfo {
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkEvent> boxed;
    // Tracks the most recently used queue for signaling. From
    // https://registry.khronos.org/vulkan/specs/latest/man/html/VkEvent.html
    //
    // Events must not be used to insert a dependency between commands submitted to different
    // queues.
    //
    // so snapshot loading must potentially use the same queue.

    Boxed<VkQueue> boxed_queue;
    bool isSignaled{false};
    bool isFromHost{false};
    VkPipelineStageFlags flags{0};
};

struct QueryPoolInfo {
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkQueryPool> boxed;
};

struct InstanceInfo {
    std::vector<std::string> enabledExtensionNames;
    uint32_t apiVersion = VK_MAKE_VERSION(1, 0, 0);
    uint32_t clientApiVersion = VK_MAKE_VERSION(1, 0, 0);
    Boxed<VkInstance> boxed;
    bool isAngle = false;
    std::string applicationName;
    std::string engineName;
    std::string processName;
    uint64_t guestPid = 0;
    uint32_t contextId = 0;
    std::weak_ptr<const ProcessResources> processResources;
    bool snapshottable = true;
    std::string nonSnapshottableReason;
    std::unique_ptr<VVLContext> debugContext;
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    // Always allocated up front so concurrent destroyDevice() retains the parent
    // owner across vkDeviceWaitIdle() even before the first raw virtio mapping
    // populates its native teardown callbacks (debugContext, debugMessenger,
    // vkDestroyInstance).
    std::shared_ptr<VirtioInstance> virtioInstance = std::make_shared<VirtioInstance>();
    VkGuestCapabilityFlagsGOOGLE guestCapabilities = 0;
    // Boxed handles of the physical devices exposed to the guest for this
    // instance, in enumeration order. Populated on the first
    // vkEnumeratePhysicalDevices call, returned as-is on later calls, and
    // released when the instance is destroyed.
    std::vector<Boxed<VkPhysicalDevice>> boxedPhysicalDevices;

    bool hasGuestCapability(VkGuestCapabilityFlagBitsGOOGLE capability) const {
        return (guestCapabilities & capability) != 0;
    }
};

struct PhysicalDeviceInfo {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props;
    std::unique_ptr<EmulatedPhysicalDeviceMemoryProperties> memoryPropertiesHelper;
    std::unique_ptr<EmulatedPhysicalDeviceQueueProperties> queuePropertiesHelper;
};

struct ExternalFenceInfo {
    VkExternalSemaphoreHandleTypeFlagBits supportedBinarySemaphoreHandleTypes;
    VkExternalFenceHandleTypeFlagBits supportedFenceHandleTypes;
};

struct AsyncDeviceWaitState {
    std::mutex mutex;
    std::condition_variable cv;
    uint32_t activeOps = 0;
    bool closing = false;
    std::atomic<bool> deviceLost{false};
};

// Per-queue-family pool of one-time command buffers used to prepend/append ShadowedImageMemory
// acquire/release copies (linearImage <-> optimalImage) in on_vkQueueSubmit() when a consumer
// reads or writes a shadowed image without an inline pipeline barrier.
struct ShadowSyncCommandPool {
    struct InFlightCommandBuffer {
        VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
        DeviceOpWaitable completion;
    };

    std::mutex mutex;
    bool destroyed = false;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::deque<InFlightCommandBuffer> inFlight;
    std::vector<VkCommandBuffer> freeList;
};

struct DeviceInfo {
    std::shared_ptr<VirtioDevice> virtioDevice;
    std::unordered_map<uint32_t, std::vector<VkQueue>> queues;
    std::vector<std::string> enabledExtensionNames;
    bool emulateTextureEtc2 = false;
    bool emulateTextureAstc = false;
    bool useAstcCpuDecompression = false;
    bool emulateProtectedMemory = false;

    ExternalFenceInfo externalFenceInfo;
    VkPhysicalDevice physicalDevice;
    Boxed<VkDevice> boxed;
    DebugUtilsHelper debugUtilsHelper = DebugUtilsHelper::withUtilsDisabled();
    std::unique_ptr<ExternalFencePool<VulkanDispatch>> externalFencePool = nullptr;
    std::unique_ptr<GpuDecompressionPipelineManager> decompPipelines = nullptr;
    DeviceOpTrackerPtr deviceOpTracker = nullptr;
    std::shared_ptr<AsyncDeviceWaitState> asyncWaitState = std::make_shared<AsyncDeviceWaitState>();
    // Keyed by queueFamilyIndex; lazily created on demand when shadowed images are synced.
    std::unordered_map<uint32_t, std::shared_ptr<ShadowSyncCommandPool>> shadowSyncPools;
    std::optional<uint32_t> virtioGpuContextId;
    bool snapshottable = true;
    uint32_t maxImageDimension2D = 0;  // Physical device limit cached for efficient validation
    // Host-mapped allocations tracked for emulated-coherent cache maintenance.
    std::unordered_set<VkDeviceMemory> emulatedCoherentMemories;

    bool needEmulatedDecompression(VkFormat format) {
        return (emulateTextureEtc2 && isEtc2(format)) ||
               (emulateTextureAstc && isAstc(format));
    }
};

struct PhysicalQueuePendingOps {
    // Wrapper structure to defer queue submission calls, e.g. VkSubmitInfo2
    // Pending operations will be checked and executed when the conditions are
    // met, e.g. the valid timeline semaphore point is signalled.
    // Normally, application should make safe submissions that'd avoid deadlock
    // conditions, but when the virtual queue is active, we have to manually block
    // the submissions until they can be executed safely, without blocking the
    // signalling submissions.
    struct DeferredSubmitCall {
        std::vector<VkSubmitInfo> mSubmitInfos;
        std::vector<VkSubmitInfo2> mSubmitInfo2s;
        VkFence mFence;
        DeviceOpWaitable mCompletion;
        // Invoked if this deferred call is discarded/aborted before reaching host vkQueueSubmit,
        // so its DeviceOpWaitable completes and any tracker-owned fence is destroyed.
        std::function<void()> mOnAborted;

        ~DeferredSubmitCall() {
            if (mOnAborted) {
                mOnAborted();
            }
        }

        bool addSubmitInfo(const VkSubmitInfo& submit) {
            VkSubmitInfo submitInfoCopied;
            deepcopy_VkSubmitInfo(&mPool, VK_STRUCTURE_TYPE_SUBMIT_INFO, &submit,
                                  &submitInfoCopied);
            mSubmitInfos.push_back(submitInfoCopied);
            return true;
        }

        bool addSubmitInfo2(const VkSubmitInfo2& submit) {
            VkSubmitInfo2 submitInfoCopied;
            deepcopy_VkSubmitInfo2(&mPool, VK_STRUCTURE_TYPE_SUBMIT_INFO_2, &submit,
                                   &submitInfoCopied);
            mSubmitInfo2s.push_back(submitInfoCopied);
            return true;
        }

        gfxstream::base::BumpPool mPool = gfxstream::base::BumpPool();
    };

    VkResult queuePendingSubmission(uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                    VkFence fence) {
        auto deferredCall = std::make_unique<PhysicalQueuePendingOps::DeferredSubmitCall>();
        for (uint32_t i = 0; i < submitCount; i++) {
            if (!deferredCall->addSubmitInfo(pSubmits[i])) {
                GFXSTREAM_ERROR("Unsupported submission type detected on virtual queue!");
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        deferredCall->mFence = fence;
        mSubmitCalls.push_back(std::move(deferredCall));
        return VK_SUCCESS;
    }

    VkResult queuePendingSubmission(uint32_t submitCount, const VkSubmitInfo2* pSubmits,
                                    VkFence fence) {
        auto deferredCall = std::make_unique<PhysicalQueuePendingOps::DeferredSubmitCall>();
        for (uint32_t i = 0; i < submitCount; i++) {
            if (!deferredCall->addSubmitInfo2(pSubmits[i])) {
                GFXSTREAM_ERROR("Unsupported submission type detected on virtual queue!");
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        deferredCall->mFence = fence;
        mSubmitCalls.push_back(std::move(deferredCall));
        return VK_SUCCESS;
    }

    // Using heap allocation for submit calls storage, to ensure that the deep copied vulkan
    // submit info structures and pointers in them will stay valid after add/erase operations
    std::vector<std::unique_ptr<DeferredSubmitCall>> mSubmitCalls;
};

struct QueueInfo {
    std::shared_ptr<std::mutex> queueMutex;
    std::shared_ptr<PhysicalQueuePendingOps> pendingOps;  // Only used if virtually shared
    VkDevice device;
    uint32_t queueFamilyIndex;
    Boxed<VkQueue> boxed;
    bool usingSharedPhysicalQueue = false;

    // In order to create a virtual queue handle, we use an offset to the physical
    // queue handle value. This assumes the new generated virtual handle value will
    // be unique and won't be generated by the actual GPU. This is expected to be
    // true since most implementations will use a pointer for the handle value and
    // they will be at least 4-byte aligned. Using a small value allows us to check
    // if a given 'unboxed' queue handle value is virtual and convert into the actual
    // physical one easily, without locking for mQueueInfo.
    static const uint64_t kVirtualQueueBit = 0x1;
};

struct BufferInfo {
    VkDevice device;
    Boxed<VkBuffer> boxed;
    VkBufferUsageFlags usage;
    VkDeviceMemory memory = 0;
    VkDeviceSize memoryOffset = 0;
    VkDeviceSize size;
    // External handle types passed in VkExternalMemoryBufferCreateInfo to host vkCreateBuffer().
    VkExternalMemoryHandleTypeFlags hostExternalMemoryHandleTypes = 0;
    std::shared_ptr<bool> alive{new bool(true)};
};

struct BufferViewInfo {
    VkDevice device;
    Boxed<VkBufferView> boxed;
    std::shared_ptr<bool> alive{new bool(true)};
};

struct ImageInfo {
    VkDevice device;
    Boxed<VkImage> boxed;
    VkImageCreateInfo imageCreateInfoShallow;
    // Usage requested before snapshot transfer usage (`kSnapshotTransferUsage`) was injected on
    // the original optimal-tiling image.
    std::optional<VkImageUsageFlags> preSnapshotUsage;
    std::unique_ptr<AndroidNativeBufferInfo> anbInfo;
    // Compression info, only valid if texture needs emulated decompression
    std::unique_ptr<CompressedImageInfo> compressInfo;
    // ColorBuffer, provided via vkAllocateMemory().
    std::optional<HandleType> boundColorBuffer;
    // TODO: might need to use an array of layouts to represent each sub resource
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkDeviceSize memoryOffset = 0;
    VkDeviceSize memorySize = 0;

    // Android guests allocate AHBs that combine GPU rendering/sampling with
    // CPU access or scanout:
    //
    // * GRALLOC_USAGE_HW_COMPOSER
    // * GRALLOC_USAGE_HW_RENDER
    // * GRALLOC_USAGE_HW_TEXTURE
    // * GRALLOC_USAGE_SW_READ_* / GRALLOC_USAGE_SW_WRITE_*
    //
    // In the guest Vulkan driver, these images are created with:
    //
    // * VK_IMAGE_TILING_OPTIMAL
    // * VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
    // * VK_IMAGE_USAGE_SAMPLED_BIT
    //
    // while the backing virtio-gpu resource / ColorBuffer memory is allocated
    // for host/CPU or display access with:
    //
    // * VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
    // * VK_IMAGE_USAGE_TRANSFER_SRC_BIT
    // * VK_IMAGE_TILING_LINEAR
    //
    // Nvidia does not natively support the COLOR_ATTACHMENT usage for images
    // with HOST_VISIBLE + TILING_LINEAR without VK_NV_linear_color_attachment,
    // and does not allow binding a TILING_OPTIMAL image to HOST_VISIBLE memory.
    //
    // To support this flow, we bind the guest's VK_IMAGE_TILING_OPTIMAL image
    // (`optimalImage`) to newly allocated device-local `optimalImageMemory`
    // (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), introduce a `linearImage` with
    // VK_IMAGE_TILING_LINEAR bound to `linearImageMemory` (the guest-supplied
    // HOST_VISIBLE memory backing the ColorBuffer / virtio-gpu resource), and
    // insert the appropriate `vkCmdCopyImage()`s during:
    //
    //  * vkCmdPipelineBarrier()
    //  * vkCmdPipelineBarrier2() / vkCmdPipelineBarrier2KHR()
    //  * vkEndCommandBuffer()
    //
    // to sync the contents between `linearImage` (backed by `linearImageMemory`)
    // and `optimalImage` (backed by `optimalImageMemory`).
    struct ShadowedImageMemory {
        // The Gfxstream-created VkImage with VK_IMAGE_TILING_LINEAR for vkCmdCopyImage
        // transfers which is bound to `linearImageMemory`.
        VkImage linearImage = VK_NULL_HANDLE;

        // The guest-supplied VkDeviceMemory bound to `linearImage` which is backed
        // by the underlying ColorBuffer / virtio gpu resource memory.
        VkDeviceMemory linearImageMemory = VK_NULL_HANDLE;

        // Current layout of `linearImage` (starts as VK_IMAGE_LAYOUT_PREINITIALIZED,
        // transitioned to VK_IMAGE_LAYOUT_GENERAL after transfer copies).
        VkImageLayout linearImageLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

        // The guest-created VkImage (VK_IMAGE_TILING_OPTIMAL, key of mImageInfo) used for
        // rendering and sampling.
        VkImage optimalImage = VK_NULL_HANDLE;

        // The Gfxstream-created VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT memory bound to
        // `optimalImage` used for rendering-to and sampling-from.
        VkDeviceMemory optimalImageMemory = VK_NULL_HANDLE;

        // Waitables for all in-flight host queue submissions (or deferred virtual-queue submits)
        // that referenced `linearImage` or `optimalImage` in a shadow sync or guest command buffer.
        std::vector<DeviceOpWaitable> pendingUses;
    };
    struct NormalImageMemory {
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
    std::variant<std::monostate, NormalImageMemory, ShadowedImageMemory> memoryState;

    VkDeviceMemory getBoundMemory() const {
        if (const auto* normal = std::get_if<NormalImageMemory>(&memoryState)) {
            return normal->memory;
        }
        if (const auto* shadowed = std::get_if<ShadowedImageMemory>(&memoryState)) {
            return shadowed->linearImageMemory;
        }
        return VK_NULL_HANDLE;
    }
    // From VkExternalMemoryImageCreateInfo; imageCreateInfoShallow drops pNext.
    VkExternalMemoryHandleTypeFlags externalHandleTypes = 0;
    // External handle types passed in VkExternalMemoryImageCreateInfo to host vkCreateImage().
    VkExternalMemoryHandleTypeFlags hostExternalMemoryHandleTypes = 0;
#ifdef __ANDROID__
    // Set when a driver defers an AHB-external image's layout to vkBindImageMemory and reports
    // size=0 or memoryTypeBits=0 until then. Populated from VkEmulation's deferred-layout cache
    // or a one-time probe AHB stashed in VkEmulation for ColorBuffer adoption.
    struct DeferredLayoutInfo {
        VkDeviceSize size = 0;
        VkDeviceSize alignment = 0;
        uint32_t memoryTypeBits = 0;
        VkDeviceSize rowPitch = 0;
    };
    DeferredLayoutInfo deferredLayout;
#endif
};

struct ImageViewInfo {
    VkDevice device;
    VkImage image = VK_NULL_HANDLE;
    bool needEmulatedAlpha = false;
    Boxed<VkImageView> boxed;

    // Color buffer, provided via vkAllocateMemory().
    std::optional<HandleType> boundColorBuffer;
    std::shared_ptr<bool> alive{new bool(true)};
};

struct SamplerInfo {
    VkDevice device;
    bool needEmulatedAlpha = false;
    Boxed<VkSampler> boxed;
    VkSamplerCreateInfo createInfo = {};
    VkSampler emulatedborderSampler = VK_NULL_HANDLE;
    gfxstream::base::BumpPool pool = gfxstream::base::BumpPool(256);
    SamplerInfo() = default;
    SamplerInfo& operator=(const SamplerInfo& other) {
        deepcopy_VkSamplerCreateInfo(&pool, VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                     &other.createInfo, &createInfo);
        device = other.device;
        needEmulatedAlpha = other.needEmulatedAlpha;
        boxed = other.boxed;
        emulatedborderSampler = other.emulatedborderSampler;
        return *this;
    }
    SamplerInfo(const SamplerInfo& other) { *this = other; }
    SamplerInfo(SamplerInfo&& other) = delete;
    SamplerInfo& operator=(SamplerInfo&& other) = delete;
    std::shared_ptr<bool> alive{new bool(true)};
};

struct FenceInfo {
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkFence> boxed;
    VulkanDispatch* vk = nullptr;

    enum class State {
        kNotWaitable,   // Newly created or reset
        kWaitable,      // A submission is made, or created as signaled
        kWaiting,       // Fence waitable status is acknowledged
        kDestroyed,     // Owning device is being destroyed
        kDeviceLost,    // Owning device was lost
    };

    // Shared with waiters, so that they can wait for the fence to become waitable without
    // holding the global state lock, even if this FenceInfo is erased in the meantime.
    struct WaitState {
        mutable std::mutex mutex;
        std::condition_variable cv;
        State state = State::kNotWaitable;

        bool isDestroyed() const {
            std::lock_guard<std::mutex> lock(mutex);
            return state == State::kDestroyed;
        }

        bool isDeviceLost() const {
            std::lock_guard<std::mutex> lock(mutex);
            return state == State::kDeviceLost;
        }

        // Blocks until `state` leaves `kNotWaitable` (or `startTime + timeoutNs` elapses).
        // Transitions `kWaitable` to `kWaiting` and returns the observed state, or `kNotWaitable`
        // on timeout.
        State waitUntilWaitable(std::chrono::steady_clock::time_point startTime,
                                uint64_t timeoutNs) {
            std::unique_lock<std::mutex> lock(mutex);
            auto isReady = [this] { return state != State::kNotWaitable; };
            const auto maxTimeout = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::time_point::max() - startTime);
            if (timeoutNs >= static_cast<uint64_t>(maxTimeout.count())) {
                cv.wait(lock, isReady);
            } else if (!cv.wait_until(lock, startTime + std::chrono::nanoseconds(timeoutNs),
                                      isReady)) {
                return State::kNotWaitable;
            }
            if (state == State::kDestroyed || state == State::kDeviceLost) {
                return state;
            }
            state = State::kWaiting;
            return State::kWaiting;
        }
    };
    std::shared_ptr<WaitState> waitState = std::make_shared<WaitState>();

    bool isNotWaitable() const {
        std::lock_guard<std::mutex> lock(waitState->mutex);
        return waitState->state == State::kNotWaitable;
    }

    void setState(State state) {
        {
            std::lock_guard<std::mutex> lock(waitState->mutex);
            if (waitState->state == State::kDestroyed) {
                return;
            }
            if (waitState->state == State::kDeviceLost && state != State::kDestroyed) {
                return;
            }
            waitState->state = state;
        }
        waitState->cv.notify_all();
    }

    bool external = false;
    uint64_t generation = 0;
    uint32_t pendingExportWaits = 0;
    bool recycleWhenExportWaitsDone = false;

    // If this fence was used in an additional host operation that must be waited
    // upon before destruction (e.g. as part of a vkAcquireImageANDROID() call),
    // the waitable that tracking that host operation.
    std::optional<DeviceOpWaitable> latestUse;
};

struct ExportedSemaphoreSyncKey {
    VkDevice device = VK_NULL_HANDLE;
    uint64_t syncId = 0;

    bool operator==(const ExportedSemaphoreSyncKey& other) const {
        return device == other.device && syncId == other.syncId;
    }

    struct Hash {
        size_t operator()(const ExportedSemaphoreSyncKey& k) const {
            return std::hash<VkDevice>{}(k.device) ^
                   (std::hash<uint64_t>{}(k.syncId) + 0x9e3779b97f4a7c15ULL +
                    (std::hash<VkDevice>{}(k.device) << 6) +
                    (std::hash<VkDevice>{}(k.device) >> 2));
        }
    };
};

struct ExportedSemaphoreSyncInfo {
    VkDevice device = VK_NULL_HANDLE;
    uint32_t contextId = 0;
    VulkanDispatch* vk = nullptr;
    VkFence underlying = VK_NULL_HANDLE;
    std::shared_ptr<void> fenceLifetime;
    bool tracksOrigFenceWait = false;
};

struct SemaphoreInfo {
    VkDevice device;
    Boxed<VkSemaphore> boxed;
    int externalHandleId = 0;
    VK_EXT_SYNC_HANDLE externalHandle = VK_EXT_SYNC_HANDLE_INVALID;
    // If this fence was used in an additional host operation that must be waited
    // upon before destruction (e.g. as part of a vkAcquireImageANDROID() call),
    // the waitable that tracking that host operation.
    std::optional<DeviceOpWaitable> latestUse;
    VkFence latestFence = VK_NULL_HANDLE;
    uint64_t latestFenceGeneration = 0;
    std::weak_ptr<void> latestFenceLifetime;

    bool isSignaled{false};        // only valid for binary semaphore
    uint64_t lastSignalValue = 0;  // Only valid when the virtual queue feature is enabled
    bool isTimelineSemaphore = false;

    void onQueueSubmissionSignal() {
        // From
        // https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html#synchronization-semaphores-signaling
        //
        //    When a batch is submitted to a queue via a queue submission and it
        //    includes semaphores to be signaled, ... and defines semaphore
        //    signal operations which set the semaphores to the signaled state.
        //
        // Track that here for snapshot handling:
        if (!isTimelineSemaphore) {
            isSignaled = true;
        }
    }

    void onQueueSubmissionWait() {
        // From
        // https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html#synchronization-semaphores-waiting
        //
        //    When a batch is submitted to a queue via a queue submission, and
        //    it includes semaphores to be waited on, ... and defines semaphore
        //    wait operations.
        //
        //    Such semaphore wait operations set the semaphores created with a
        //    VkSemaphoreType of VK_SEMAPHORE_TYPE_BINARY to the unsignaled state.
        //
        // Track that here for snapshot handling:
        if (!isTimelineSemaphore) {
            isSignaled = false;
        }
    }
};

struct DescriptorSetLayoutInfo {
    VkDevice device = 0;
    Boxed<VkDescriptorSetLayout> boxed;
    VkDescriptorSetLayoutCreateInfo createInfo;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    std::vector<VkDescriptorBindingFlags> bindingFlags;
    bool hasUpdateAfterBind = false;
    bool hasUpdateAfterBindStorageImage = false;
};

struct DescriptorUpdateTemplateInfo {
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkDescriptorUpdateTemplate> boxed;
    VkDescriptorUpdateTemplateCreateInfo createInfo;
    std::vector<VkDescriptorUpdateTemplateEntry> linearizedTemplateEntries;
    // Preallocated pData
    std::vector<uint8_t> data;

    // Offset into `data` for the `VkDescriptorImageInfo`s.
    size_t imageInfoStart = 0;
    uint32_t imageInfoCount = 0;

    // Offset into `data` for the `VkDescriptorBufferInfo`s.
    size_t bufferInfoStart = 0;
    uint32_t bufferInfoCount = 0;

    // Offset into `data` for the `VkBufferView`s.
    size_t bufferViewStart = 0;
    uint32_t bufferViewCount = 0;

    // Offset into `data` for the `VkWriteDescriptorSetInlineUniformBlockEXT`
    size_t inlineUniformBlockStart = 0;
    uint32_t inlineUniformBlockCount = 0;
};

DescriptorUpdateTemplateInfo calcLinearizedDescriptorUpdateTemplateInfo(
    const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo);

struct DescriptorPoolInfo {
    VkDevice device = 0;
    Boxed<VkDescriptorPool> boxed;
    struct PoolState {
        VkDescriptorType type;
        uint32_t descriptorCount;
        uint32_t used;
    };

    VkDescriptorPoolCreateInfo createInfo;
    uint32_t maxSets;
    uint32_t usedSets;
    std::vector<PoolState> pools;

    // Unboxed VkDescriptorSet -> boxed VkDescriptorSet for every set currently
    // allocated from this pool.
    std::unordered_map<VkDescriptorSet, Boxed<VkDescriptorSet>> allocatedSetsUnboxedToBoxed;
    // Only used when VulkanBatchedDescriptorSetUpdate is enabled: boxed
    // VkDescriptorSet handles pre-minted at vkCreateDescriptorPool time (one per
    // maxSets slot) and handed to the guest through
    // vkCollectDescriptorPoolIdsGOOGLE, so that the guest can "allocate" sets
    // without a host round trip. A slot is free while its boxed handle's
    // underlying host set is VK_NULL_HANDLE. The guest-facing API calls these
    // "pool ids"; they are descriptor set handles, not descriptor pool handles.
    std::vector<Boxed<VkDescriptorSet>> preallocatedBoxedSets;
    // Boxed VkDescriptorSet handles allocated synchronously via
    // vkAllocateDescriptorSets (e.g. variable descriptor count layouts) while
    // VulkanBatchedDescriptorSetUpdate is enabled. Unlike preallocatedBoxedSets,
    // these handles must be deleted when freed or when the pool is reset/destroyed.
    std::unordered_set<Boxed<VkDescriptorSet>> nonPreallocatedBoxedSets;
};

struct DescriptorSetInfo {
    enum DescriptorWriteType {
        Empty = 0,
        ImageInfo = 1,
        BufferInfo = 2,
        BufferView = 3,
        InlineUniformBlock = 4,
        AccelerationStructure = 5,
    };

    struct DescriptorWrite {
        VkDescriptorType descriptorType;
        DescriptorWriteType writeType = DescriptorWriteType::Empty;
        uint32_t dstArrayElement;  // Only used for inlineUniformBlock and accelerationStructure.

        union {
            VkDescriptorImageInfo imageInfo;
            VkDescriptorBufferInfo bufferInfo;
            VkBufferView bufferView;
            VkWriteDescriptorSetInlineUniformBlockEXT inlineUniformBlock;
            VkWriteDescriptorSetAccelerationStructureKHR accelerationStructure;
        };

        std::vector<uint8_t> inlineUniformBlockBuffer;
        // Weak pointer(s) to detect if all objects on dependency chain are alive.
        std::vector<std::weak_ptr<bool>> alives;
        std::optional<HandleType> boundColorBuffer;
    };

    struct ShadowedImageBinding {
        VkImage image = VK_NULL_HANDLE;
        VkDescriptorType descriptorType = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        std::weak_ptr<bool> imageViewAlive;
    };

    VkDevice device;
    VkDescriptorPool pool;
    VkDescriptorSetLayout unboxedLayout = 0;
    uint64_t generation = 0;
    bool hasUpdateAfterBind = false;
    bool hasUpdateAfterBindStorageImage = false;
    std::vector<std::unordered_map<uint32_t, DescriptorWrite>> allWrites;
    std::vector<uint32_t> bindingDescriptorCounts;
    std::vector<VkDescriptorType> bindingDescriptorTypes;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    // Keyed by ((uint64_t)bindingIndex << 32) | arrayElementIndex; only populated for
    // ShadowedImageMemory targets so vkQueueSubmit does not scan bindless descriptor arrays.
    std::unordered_map<uint64_t, ShadowedImageBinding> shadowedImageWrites;
};

struct ShaderModuleInfo {
    VkDevice device;
    Boxed<VkShaderModule> boxed;
};

struct SamplerYcbcrConversionInfo {
    VkDevice device;
    Boxed<VkSamplerYcbcrConversion> boxed;
};

struct PipelineCacheInfo {
    VkDevice device;
    Boxed<VkPipelineCache> boxed;
};

struct PipelineLayoutInfo {
    VkDevice device;
    Boxed<VkPipelineLayout> boxed;
    uint64_t generation = 0;
};

struct PipelineInfo {
    VkDevice device;
    Boxed<VkPipeline> boxed;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_MAX_ENUM;
    uint64_t generation = 0;
};

struct RenderPassInfo {
    VkDevice device;
    Boxed<VkRenderPass> boxed;
    std::vector<VkImageLayout> attachmentFinalLayouts;
};

struct FramebufferInfo {
    VkDevice device;
    Boxed<VkFramebuffer> boxed;
    std::vector<HandleType> attachedColorBuffers;
    std::vector<VkImage> attachedImages;
};

typedef std::function<void()> PreprocessFunc;
struct CommandBufferInfo {
    struct ShadowSyncEvent {
        enum class Type : uint8_t {
            kAcquireBarrier,
            kReleaseFlush,
            kReadImage,
            kBindDescriptorSet,
            kExecuteSecondary,
            kOptimalLayout,
            kLinearLayout,
            kRearmStorageImage,
        };
        Type type = Type::kAcquireBarrier;
        union {
            VkImage image;
            VkDescriptorSet descriptorSet;
            VkCommandBuffer subCmd;
        };
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;

        static ShadowSyncEvent AcquireBarrier(VkImage img) {
            ShadowSyncEvent ev{};
            ev.type = Type::kAcquireBarrier;
            ev.image = img;
            return ev;
        }
        static ShadowSyncEvent ReleaseFlush(VkImage img) {
            ShadowSyncEvent ev{};
            ev.type = Type::kReleaseFlush;
            ev.image = img;
            return ev;
        }
        static ShadowSyncEvent ReadImage(VkImage img) {
            ShadowSyncEvent ev{};
            ev.type = Type::kReadImage;
            ev.image = img;
            return ev;
        }
        static ShadowSyncEvent BindDescriptorSet(VkDescriptorSet ds) {
            ShadowSyncEvent ev{};
            ev.type = Type::kBindDescriptorSet;
            ev.descriptorSet = ds;
            return ev;
        }
        static ShadowSyncEvent ExecuteSecondary(VkCommandBuffer cb) {
            ShadowSyncEvent ev{};
            ev.type = Type::kExecuteSecondary;
            ev.subCmd = cb;
            return ev;
        }
        static ShadowSyncEvent OptimalLayout(VkImage img, VkImageLayout newLayout) {
            ShadowSyncEvent ev{};
            ev.type = Type::kOptimalLayout;
            ev.image = img;
            ev.layout = newLayout;
            return ev;
        }
        static ShadowSyncEvent LinearLayout(VkImage img, VkImageLayout newLayout) {
            ShadowSyncEvent ev{};
            ev.type = Type::kLinearLayout;
            ev.image = img;
            ev.layout = newLayout;
            return ev;
        }
        static ShadowSyncEvent RearmStorageImage(VkImage img) {
            ShadowSyncEvent ev{};
            ev.type = Type::kRearmStorageImage;
            ev.image = img;
            return ev;
        }
    };

    std::vector<PreprocessFunc> preprocessFuncs = {};
    std::vector<VkCommandBuffer> subCmds = {};
    VkDevice device = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    Boxed<VkCommandBuffer> boxed;
    DebugUtilsHelper debugUtilsHelper = DebugUtilsHelper::withUtilsDisabled();
    bool inRenderPassContinue = false;
    bool hasBoundUpdateAfterBindStorageImage = false;

    // Most recently bound compute pipeline and descriptor sets. We save it here so that we can
    // restore it after doing emulated texture decompression.
    VkPipeline computePipeline = VK_NULL_HANDLE;
    uint64_t computePipelineGeneration = 0;
    uint32_t firstSet = 0;
    VkPipelineLayout descriptorLayout = VK_NULL_HANDLE;
    uint64_t descriptorLayoutGeneration = 0;
    std::vector<VkDescriptorSet> currentDescriptorSets;
    std::vector<uint64_t> currentDescriptorSetGenerations;
    std::unordered_set<VkDescriptorSet> allDescriptorSets;
    std::vector<uint32_t> dynamicOffsets;
    std::unordered_set<HandleType> acquiredColorBuffers;
    std::unordered_set<HandleType> releasedColorBuffers;
    // Shadowed images rendered as color attachments in a render pass / dynamic rendering.
    std::unordered_set<VkImage> renderedShadowImages;
    // Shadowed images written by transfer copy ops.
    std::unordered_set<VkImage> writtenShadowImages;
    // Shadowed images bound via VK_DESCRIPTOR_TYPE_STORAGE_IMAGE descriptors.
    std::unordered_set<VkImage> storageBoundShadowImages;
    // Shadowed images already flushed (optimalImage -> linearImage) in this command buffer.
    std::unordered_set<VkImage> flushedShadowImages;
    std::unordered_set<VkImage> acquiredShadowImages;
    std::unordered_set<VkImage> readShadowImages;
    std::vector<ShadowSyncEvent> shadowSyncEvents;
    std::unordered_map<HandleType, VkImageLayout> cbLayouts;
    std::unordered_map<VkImage, VkImageLayout> imageLayouts;
    std::unordered_map<VkImage, VkImageLayout> shadowLinearImageLayouts;

    std::unordered_set<VkEvent> eventsSet;
    std::unordered_set<VkEvent> eventsReset;

    void clearComputePipelineBinding() {
        computePipeline = VK_NULL_HANDLE;
        computePipelineGeneration = 0;
    }

    void clearComputeDescriptorBindings() {
        firstSet = 0;
        descriptorLayout = VK_NULL_HANDLE;
        descriptorLayoutGeneration = 0;
        currentDescriptorSets.clear();
        currentDescriptorSetGenerations.clear();
        dynamicOffsets.clear();
    }

    void reset() {
        subCmds.clear();
        inRenderPassContinue = false;
        hasBoundUpdateAfterBindStorageImage = false;
        clearComputePipelineBinding();
        clearComputeDescriptorBindings();
        allDescriptorSets.clear();
        acquiredColorBuffers.clear();
        releasedColorBuffers.clear();
        renderedShadowImages.clear();
        writtenShadowImages.clear();
        storageBoundShadowImages.clear();
        flushedShadowImages.clear();
        acquiredShadowImages.clear();
        readShadowImages.clear();
        shadowSyncEvents.clear();
        cbLayouts.clear();
        imageLayouts.clear();
        shadowLinearImageLayouts.clear();
    }
};

struct CommandPoolInfo {
    VkDevice device = VK_NULL_HANDLE;
    Boxed<VkCommandPool> boxed;
    std::unordered_set<VkCommandBuffer> cmdBuffers = {};
};

struct InstanceObjects {
    std::unordered_map<VkInstance, InstanceInfo>::node_type instance;
    std::unordered_map<VkPhysicalDevice, PhysicalDeviceInfo> physicalDevices;
    struct DeviceObjects {
        std::unordered_map<VkDevice, DeviceInfo>::node_type device;

        std::unordered_map<VkBuffer, BufferInfo> buffers;
        std::unordered_map<VkCommandBuffer, CommandBufferInfo> commandBuffers;
        std::unordered_map<VkCommandPool, CommandPoolInfo> commandPools;
        std::unordered_map<VkDescriptorPool, DescriptorPoolInfo> descriptorPools;
        std::unordered_map<VkDescriptorSet, DescriptorSetInfo> descriptorSets;
        std::unordered_map<VkDescriptorSetLayout, DescriptorSetLayoutInfo> descriptorSetLayouts;
        std::unordered_map<VkDescriptorUpdateTemplate, DescriptorUpdateTemplateInfo>
            descriptorUpdateTemplates;
        std::unordered_map<VkDeviceMemory, MemoryInfo> memories;
        std::unordered_map<VkFence, FenceInfo> fences;
        std::unordered_map<VkFramebuffer, FramebufferInfo> framebuffers;
        std::unordered_map<VkImage, ImageInfo> images;
        std::unordered_map<VkImageView, ImageViewInfo> imageViews;
        std::unordered_map<VkBufferView, BufferViewInfo> bufferViews;
        std::unordered_map<VkPipeline, PipelineInfo> pipelines;
        std::unordered_map<VkPipelineCache, PipelineCacheInfo> pipelineCaches;
        std::unordered_map<VkPipelineLayout, PipelineLayoutInfo> pipelineLayouts;
        std::unordered_map<VkQueue, QueueInfo> queues;
        std::unordered_map<VkRenderPass, RenderPassInfo> renderPasses;
        std::unordered_map<VkSampler, SamplerInfo> samplers;
        std::unordered_map<VkEvent, EventInfo> events;
        std::unordered_map<VkQueryPool, QueryPoolInfo> queryPools;
        std::unordered_map<VkSemaphore, SemaphoreInfo> semaphores;
        std::unordered_map<VkShaderModule, ShaderModuleInfo> shaderModules;
        std::unordered_map<VkSamplerYcbcrConversion, SamplerYcbcrConversionInfo> samplerYcbcrConversions;
        std::unordered_map<ExportedSemaphoreSyncKey, ExportedSemaphoreSyncInfo,
                           ExportedSemaphoreSyncKey::Hash>
            exportedSemaphoreSyncs;
    };
    std::vector<DeviceObjects> devices;
};

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
