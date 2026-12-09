// copyright (c) 2022 the android open source project
//
// licensed under the apache license, version 2.0 (the "license");
// you may not use this file except in compliance with the license.
// you may obtain a copy of the license at
//
// http://www.apache.org/licenses/license-2.0
//
// unless required by applicable law or agreed to in writing, software
// distributed under the license is distributed on an "as is" basis,
// without warranties or conditions of any kind, either express or implied.
// see the license for the specific language governing permissions and
// limitations under the license.

#include "vk_decoder_global_state.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "gfxstream/BumpPool.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/mem_stream.h"
#include "gfxstream/host/GfxApiLogger.h"
#include "gfxstream/host/address_space_operations.h"
#include "gfxstream/host/external_object_manager.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/host/global_state.h"
#include "gfxstream/host/process_resources.h"
#include "gfxstream/host/vm_operations.h"
#include "gfxstream/system/System.h"
#include "gfxstream/testing/TestUtils.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "goldfish_vk_marshaling.h"
#include "render_thread_info_vk.h"
#include "trivial_stream.h"
#include "vk_android_native_buffer_gfxstream.h"
#include "vk_android_native_buffer_operations.h"
#include "vk_common_operations.h"
#include "vk_decoder.h"
#include "vk_decoder_snapshot.h"
#include "vk_reconstruction.h"
#include "vk_snapshot_handles.h"
#include "vk_utils.h"
#include "vulkan_boxed_handles.h"
#include "vulkan_dispatch.h"
#include "vulkan_gfxstream.h"
#include "vulkan_gfxstream_structure_type.h"
#include "vulkan_stream.h"

namespace gfxstream {
namespace host {
namespace vk {

struct AndroidNativeBufferInfoTestPeer {
    static std::unique_ptr<AndroidNativeBufferInfo> createForTest(
        VulkanDispatch* vk, VkDevice device, VkImage image, bool useVulkanNativeImage = false) {
        std::unique_ptr<AndroidNativeBufferInfo> info(new AndroidNativeBufferInfo());
        info->mDeviceDispatch = vk;
        info->mDevice = device;
        info->mImage = image;
        info->mUseVulkanNativeImage = useVulkanNativeImage;
        info->mQsriWaitFencePool =
            std::make_unique<AndroidNativeBufferInfo::QsriWaitFencePool>(vk, device);
        info->mQsriTimeline = std::make_unique<VkQsriTimeline>();
        return info;
    }

    static std::unique_ptr<VkEmulation> createEmulationForTest(
        gfxstream::host::GlobalState* globalState) {
        std::unique_ptr<VkEmulation> emu(new VkEmulation());
        emu->m_globalState = globalState;
        emu->mDeviceInfo.externalMemoryMode = ExternalMemory::Mode::NotSupported;
        return emu;
    }

    static VkResult getFenceFromPool(AndroidNativeBufferInfo& info, VkFence* outFence) {
        return info.mQsriWaitFencePool->getFenceFromPool(outFence);
    }

    static void returnFenceToPool(AndroidNativeBufferInfo& info, VkFence fence) {
        info.mQsriWaitFencePool->returnFence(fence);
    }
};

namespace {

class RecordingGlobalState : public gfxstream::host::GlobalState {
   public:
    IColorBufferRef findColorBuffer(uint32_t) override { return nullptr; }
    void openColorBufferByWindow(uint32_t) override {}
    bool closeColorBufferByWindow(uint32_t) override { return false; }
    uint32_t genHandleLocked() override { return ++mNextHandle; }

    bool registerProcessCleanupCallback(void*, uint64_t, std::function<void()>) override {
        return true;
    }
    bool unregisterProcessCleanupCallback(void*) override { return true; }
    std::shared_ptr<const ProcessResources> getProcessResources(uint64_t) override {
        return nullptr;
    }

    gfxstream::base::Lock& getGlobalLock() override { return mGlobalLock; }
    void lockGlobalState() override ACQUIRE(getGlobalLock()) { mGlobalLock.lock(); }
    void unlockGlobalState() override RELEASE(getGlobalLock()) { mGlobalLock.unlock(); }

    int getColorBufferScreenshot(IColorBuffer*, int, int, int, GfxstreamFormat, void*, const Rect&,
                                 const std::optional<std::array<float, 16>>&) override {
        return -1;
    }

    float getDpr() const override { return 1.0f; }
    int windowWidth() const override { return 0; }
    int windowHeight() const override { return 0; }
    float getPx() const override { return 0.0f; }
    float getPy() const override { return 0.0f; }
    int getZrot() const override { return 0; }

    bool bindContext(uint32_t, uint32_t, uint32_t) override { return false; }

    void invalidateColorBuffer(uint32_t colorBufferHandle) override {
        std::lock_guard<std::mutex> lock(mRecordMutex);
        mInvalidatedColorBuffers.push_back(colorBufferHandle);
    }
    void flushColorBuffer(uint32_t) override {}
    void flushColorBufferFromBytes(uint32_t, const void*, size_t) override {}

    CancelableFuture scheduleAsyncWork(std::function<void()> work, std::string_view) override {
        AutoCancelingPromise promise;
        CancelableFuture future = promise.GetFuture();
        if (work) {
            work();
        }
        promise.MarkComplete();
        return future;
    }

    void clearInvalidatedColorBuffers() {
        std::lock_guard<std::mutex> lock(mRecordMutex);
        mInvalidatedColorBuffers.clear();
    }

    std::vector<uint32_t> invalidatedColorBuffers() const {
        std::lock_guard<std::mutex> lock(mRecordMutex);
        return mInvalidatedColorBuffers;
    }

   private:
    gfxstream::base::Lock mGlobalLock;
    uint32_t mNextHandle = 0;
    mutable std::mutex mRecordMutex;
    std::vector<uint32_t> mInvalidatedColorBuffers;
};

// Minimal SPIR-V compute shader: `#version 450 void main() {}`
constexpr uint32_t kEmptyComputeShader[] = {
    0x07230203, 0x00010300, 0x000d000b, 0x00000006, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
    0x00000001, 0x00000001, 0x00000001, 0x00030003, 0x00000002, 0x000001c2, 0x000a0004, 0x475f4c47,
    0x4c474f4f, 0x70635f45, 0x74735f70, 0x5f656c79, 0x656e696c, 0x7269645f, 0x69746365, 0x00006576,
    0x00080004, 0x475f4c47, 0x4c474f4f, 0x6e695f45, 0x64756c63, 0x69645f65, 0x74636572, 0x00657669,
    0x00040005, 0x00000004, 0x6e69616d, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003,
    0x00000002, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005,
    0x000100fd, 0x00010038,
};

class VkDecoderGlobalStateTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    void SetUp() override {
        mVk = vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(mVk, nullptr);

        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VulkanBatchedDescriptorSetUpdate.setEnabled(true);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        mVkEmu = VkEmulation::create(mVk, {}, features);
        ASSERT_NE(mVkEmu, nullptr);

        VkDecoderGlobalState::initialize(mVkEmu.get());
        mState = VkDecoderGlobalState::get();
        ASSERT_NE(mState, nullptr);

        mThreadInfo = std::make_unique<RenderThreadInfoVk>();
        mThreadInfo->ctx_id = 1;
    }

    void TearDown() override {
        if (mBoxedDevice != VK_NULL_HANDLE) {
            mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
            mBoxedDevice = VK_NULL_HANDLE;
        }
        if (mBoxedInstance != VK_NULL_HANDLE) {
            mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                         nullptr);
            mBoxedInstance = VK_NULL_HANDLE;
        }
        mThreadInfo.reset();
        VkDecoderGlobalState::reset();
        mVkEmu.reset();
    }

    void createInstanceAndDevice() {
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "VkDecoderGlobalStateTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                          &instanceCi, nullptr, &mBoxedInstance));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedInstance);

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
        ASSERT_NE(VK_NULL_HANDLE, mBoxedPhysDev);

        VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
            .samplerYcbcrConversion = VK_TRUE,
        };
        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = &ycbcrFeatures,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                            &deviceCi, nullptr, &mBoxedDevice));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedDevice);

        mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                    &mBoxedQueue);
        ASSERT_NE(VK_NULL_HANDLE, mBoxedQueue);
    }

    VkDescriptorPool createDescriptorPool(uint32_t maxSets) {
        const VkDescriptorPoolSize poolSize = {
            .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = maxSets,
        };
        const VkDescriptorPoolCreateInfo poolCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = maxSets,
            .poolSizeCount = 1,
            .pPoolSizes = &poolSize,
        };
        VkDescriptorPool boxedPool = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, &poolCi, nullptr, &boxedPool));
        return boxedPool;
    }

    VkDescriptorSetLayout createDescriptorSetLayout() {
        const VkDescriptorSetLayoutBinding binding = {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
        const VkDescriptorSetLayoutCreateInfo layoutCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &binding,
        };
        VkDescriptorSetLayout boxedLayout = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorSetLayout(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &layoutCi,
                                  nullptr, &boxedLayout));
        return boxedLayout;
    }

    VulkanDispatch* mVk = nullptr;
    std::unique_ptr<VkEmulation> mVkEmu;
    VkDecoderGlobalState* mState = nullptr;
    std::unique_ptr<RenderThreadInfoVk> mThreadInfo;
    gfxstream::base::BumpPool mPool;
    VkInstance mBoxedInstance = VK_NULL_HANDLE;
    VkPhysicalDevice mBoxedPhysDev = VK_NULL_HANDLE;
    VkDevice mBoxedDevice = VK_NULL_HANDLE;
    VkQueue mBoxedQueue = VK_NULL_HANDLE;
};

using VkDecoderGlobalStateDescriptorSetPoolIdTest = VkDecoderGlobalStateTest;
using VkDecoderGlobalStateProcessCleanupLeakTest = VkDecoderGlobalStateTest;

TEST_F(VkDecoderGlobalStateDescriptorSetPoolIdTest, BogusPoolIdReturnsNullWithoutCrash) {
    createInstanceAndDevice();

    VkDescriptorPool boxedPool = createDescriptorPool(/*maxSets=*/1);
    ASSERT_NE(VK_NULL_HANDLE, boxedPool);
    VkDescriptorSetLayout boxedSetLayout = createDescriptorSetLayout();
    ASSERT_NE(VK_NULL_HANDLE, boxedSetLayout);

    constexpr uint64_t kBogusPoolId = 0xdeadbeef'cafebabeULL;
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>::fromRaw(kBogusPoolId)));

    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));
    VkDescriptorSetLayout unboxedSetLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 1;
    uint32_t writeStartIndex = 0;
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    };
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue,
        /*descriptorPoolCount=*/1, &unboxedPool,
        /*descriptorSetCount=*/1, &unboxedSetLayout, &kBogusPoolId, &whichPool, &pendingAlloc,
        &writeStartIndex, /*pendingDescriptorWriteCount=*/1, &write);
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>::fromRaw(kBogusPoolId)));

    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedSetLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));
    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));
}

TEST_F(VkDecoderGlobalStateDescriptorSetPoolIdTest, UnallocatedAndAllocatedPoolIdHandling) {
    createInstanceAndDevice();

    VkDescriptorPool boxedPool = createDescriptorPool(/*maxSets=*/1);
    ASSERT_NE(VK_NULL_HANDLE, boxedPool);
    VkDescriptorSetLayout boxedSetLayout = createDescriptorSetLayout();
    ASSERT_NE(VK_NULL_HANDLE, boxedSetLayout);

    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));
    VkDescriptorSetLayout unboxedSetLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));

    uint32_t poolIdCount = 1;
    uint64_t poolId = 0;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, &poolId);
    ASSERT_EQ(1u, poolIdCount);
    const Boxed<VkDescriptorSet> boxedSet = Boxed<VkDescriptorSet>::fromRaw(poolId);
    std::optional<UnboxedHandle> underlying = sBoxedHandleManager.getUnderlying(boxedSet);
    ASSERT_TRUE(underlying.has_value());
    EXPECT_EQ(kNullUnboxedHandle, *underlying);

    // Referencing an unallocated preallocated poolId with pendingAlloc=0 must not allocate.
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 0;
    uint32_t writeStartIndex = 0;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue,
        /*descriptorPoolCount=*/1, &unboxedPool,
        /*descriptorSetCount=*/1, &unboxedSetLayout, &poolId, &whichPool, &pendingAlloc,
        &writeStartIndex, /*pendingDescriptorWriteCount=*/0, nullptr);
    underlying = sBoxedHandleManager.getUnderlying(boxedSet);
    ASSERT_TRUE(underlying.has_value());
    EXPECT_EQ(kNullUnboxedHandle, *underlying);

    // Committing with pendingAlloc=1 allocates the underlying host VkDescriptorSet.
    pendingAlloc = 1;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue,
        /*descriptorPoolCount=*/1, &unboxedPool,
        /*descriptorSetCount=*/1, &unboxedSetLayout, &poolId, &whichPool, &pendingAlloc,
        &writeStartIndex, /*pendingDescriptorWriteCount=*/0, nullptr);
    underlying = sBoxedHandleManager.getUnderlying(boxedSet);
    ASSERT_TRUE(underlying.has_value());
    const UnboxedHandle allocatedUnderlying = *underlying;
    EXPECT_NE(kNullUnboxedHandle, allocatedUnderlying);

    // Subsequent commits with pendingAlloc=0 reuse the already-allocated underlying handle.
    pendingAlloc = 0;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue,
        /*descriptorPoolCount=*/1, &unboxedPool,
        /*descriptorSetCount=*/1, &unboxedSetLayout, &poolId, &whichPool, &pendingAlloc,
        &writeStartIndex, /*pendingDescriptorWriteCount=*/0, nullptr);
    underlying = sBoxedHandleManager.getUnderlying(boxedSet);
    ASSERT_TRUE(underlying.has_value());
    EXPECT_EQ(allocatedUnderlying, *underlying);

    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedSetLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));
    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));
}

TEST_F(VkDecoderGlobalStateDescriptorSetPoolIdTest, CollectDescriptorPoolIdsClampsCount) {
    createInstanceAndDevice();

    VkDescriptorPool boxedPool = createDescriptorPool(/*maxSets=*/4);
    ASSERT_NE(VK_NULL_HANDLE, boxedPool);
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));

    uint32_t count = 0;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &count, nullptr);
    EXPECT_EQ(4u, count);

    uint64_t expectedIds[4] = {0, 0, 0, 0};
    count = 4;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &count, expectedIds);
    ASSERT_EQ(4u, count);
    for (uint64_t id : expectedIds) {
        EXPECT_NE(0u, id);
    }

    uint64_t outIds[4] = {0, 0, 0, 0};
    count = 1;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &count, outIds);
    EXPECT_EQ(1u, count);
    EXPECT_EQ(expectedIds[0], outIds[0]);
    EXPECT_EQ(0u, outIds[1]);

    count = 10;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &count, outIds);
    EXPECT_EQ(4u, count);
    EXPECT_EQ(expectedIds[0], outIds[0]);
    EXPECT_EQ(expectedIds[1], outIds[1]);
    EXPECT_EQ(expectedIds[2], outIds[2]);
    EXPECT_EQ(expectedIds[3], outIds[3]);

    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));
}

TEST(VkDecoderGlobalStateBoxedHandleTest, OrderMaintenanceInfoOutlivesDeletedHandle) {
    Boxed<VkCommandBuffer> boxed =
        new_boxed_VkCommandBuffer(reinterpret_cast<VkCommandBuffer>(0x5555'0000), nullptr);
    std::shared_ptr<OrderMaintenanceInfo> order = ordmaint_VkCommandBuffer(boxed);
    ASSERT_NE(nullptr, order);
    EXPECT_EQ(order, ordmaint_VkCommandBuffer(boxed));

    delete_VkCommandBuffer(boxed);
    EXPECT_EQ(nullptr, ordmaint_VkCommandBuffer(boxed));
    EXPECT_EQ(1, order.use_count());
}

TEST(VkDecoderGlobalStateBoxedHandleTest, ConcurrentOrderMaintenanceInfoLookupAndDelete) {
    constexpr int kIterations = 20000;
    std::atomic<uint64_t> currentHandle{0};
    std::atomic<bool> done{false};

    std::thread reader([&]() {
        while (!done.load(std::memory_order_acquire)) {
            Boxed<VkCommandBuffer> boxed =
                Boxed<VkCommandBuffer>::fromRaw(currentHandle.load(std::memory_order_acquire));
            std::shared_ptr<OrderMaintenanceInfo> order = ordmaint_VkCommandBuffer(boxed);
            if (order) {
                EXPECT_EQ(0u, __atomic_load_n(&order->sequenceNumber, __ATOMIC_ACQUIRE));
            }
        }
    });

    for (int i = 0; i < kIterations; ++i) {
        Boxed<VkCommandBuffer> boxed =
            new_boxed_VkCommandBuffer(reinterpret_cast<VkCommandBuffer>(0x5555'0000), nullptr);
        currentHandle.store(boxed.toRaw(), std::memory_order_release);
        delete_VkCommandBuffer(boxed);
    }

    done.store(true, std::memory_order_release);
    reader.join();
}

// Regression test for b/573373414: the host driver can hand out the same unboxed handle value
// for a new object right after the previous object was destroyed, and the new boxed handle may be
// registered before the old boxed handle is removed. Removing the old boxed handle must not drop
// the reverse mapping owned by the new boxed handle, otherwise unboxed_to_boxed_* lookups fail
// and (among other things) snapshot dependency tracking for dedicated allocations breaks.
TEST(BoxedHandleManagerReverseMapTest, RemoveOldBoxedHandleKeepsReusedUnboxedMapping) {
    VkImage underlying = reinterpret_cast<VkImage>(0x5555'0000);

    Boxed<VkImage> boxedOld = new_boxed_non_dispatchable_VkImage(underlying);
    ASSERT_NE(Boxed<VkImage>(), boxedOld);
    EXPECT_EQ(boxedOld, unboxed_to_boxed_non_dispatchable_VkImage(underlying));

    // Host destroys the old image and immediately reuses the handle value for a new image, whose
    // boxed handle gets registered before the old boxed handle is deleted.
    Boxed<VkImage> boxedNew = new_boxed_non_dispatchable_VkImage(underlying);
    ASSERT_NE(Boxed<VkImage>(), boxedNew);
    ASSERT_NE(boxedOld, boxedNew);
    EXPECT_EQ(boxedNew, unboxed_to_boxed_non_dispatchable_VkImage(underlying));

    delete_VkImage(boxedOld);
    EXPECT_FALSE(sBoxedHandleManager.isLive(boxedOld));
    // The new boxed handle must still be reachable from the (reused) unboxed handle.
    EXPECT_EQ(boxedNew, unboxed_to_boxed_non_dispatchable_VkImage(underlying));

    delete_VkImage(boxedNew);
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(underlying));
}

TEST(BoxedHandleManagerReverseMapTest, UpdateOldUnboxedDoesNotDropReusedMapping) {
    VkImage underlyingA = reinterpret_cast<VkImage>(0x6666'0000);
    VkImage underlyingB = reinterpret_cast<VkImage>(0x7777'0000);

    Boxed<VkImage> boxed1 = new_boxed_non_dispatchable_VkImage(underlyingA);
    // Another boxed handle takes over underlyingA (reuse) before boxed1 is re-pointed.
    Boxed<VkImage> boxed2 = new_boxed_non_dispatchable_VkImage(underlyingA);
    EXPECT_EQ(boxed2, unboxed_to_boxed_non_dispatchable_VkImage(underlyingA));

    set_boxed_non_dispatchable_VkImage(boxed1, underlyingB);
    EXPECT_EQ(boxed1, unboxed_to_boxed_non_dispatchable_VkImage(underlyingB));
    // boxed2's mapping for underlyingA must survive boxed1's update.
    EXPECT_EQ(boxed2, unboxed_to_boxed_non_dispatchable_VkImage(underlyingA));

    delete_VkImage(boxed1);
    delete_VkImage(boxed2);
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(underlyingA));
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(underlyingB));
}

TEST(BoxedHandleManagerReverseMapTest, NullUnboxedHandleIsNeverReverseMapped) {
    // Boxing VK_NULL_HANDLE must not register key 0 in the reverse map: it could never be erased
    // (eraseReverseMappingLocked skips 0) and would make lookups of VK_NULL_HANDLE return a
    // stale boxed handle.
    Boxed<VkImage> boxedNull = new_boxed_non_dispatchable_VkImage(VK_NULL_HANDLE);
    ASSERT_NE(Boxed<VkImage>(), boxedNull);
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(VK_NULL_HANDLE));

    VkImage underlying = reinterpret_cast<VkImage>(0x9999'0000);
    set_boxed_non_dispatchable_VkImage(boxedNull, underlying);
    EXPECT_EQ(boxedNull, unboxed_to_boxed_non_dispatchable_VkImage(underlying));
    set_boxed_non_dispatchable_VkImage(boxedNull, VK_NULL_HANDLE);
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(underlying));
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(VK_NULL_HANDLE));

    delete_VkImage(boxedNull);
    EXPECT_EQ(Boxed<VkImage>(), unboxed_to_boxed_non_dispatchable_VkImage(VK_NULL_HANDLE));
}

TEST(BoxedHandleManagerReverseMapTest, DelayedRemoveClearsReverseMapping) {
    VkDevice device = reinterpret_cast<VkDevice>(0x1111'0000);
    VkSampler underlying = reinterpret_cast<VkSampler>(0x8888'0000);

    Boxed<VkSampler> boxed = new_boxed_non_dispatchable_VkSampler(underlying);
    EXPECT_EQ(boxed, unboxed_to_boxed_non_dispatchable_VkSampler(underlying));

    delayed_delete_VkSampler(boxed, device, nullptr);
    // Still alive until the delayed removes for the device are processed.
    EXPECT_EQ(boxed, unboxed_to_boxed_non_dispatchable_VkSampler(underlying));

    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(sBoxedHandleManager.isLive(boxed));
    EXPECT_EQ(Boxed<VkSampler>(), unboxed_to_boxed_non_dispatchable_VkSampler(underlying));
}

TEST(BoxedHandleTypeTagValidationTest, RejectsCrossTypeLookupUpdateAndDelete) {
    VkDevice device = reinterpret_cast<VkDevice>(0x1234'0000ULL);
    VkBuffer unboxedBuffer = reinterpret_cast<VkBuffer>(0x4444'1111ULL);
    Boxed<VkBuffer> boxedBuffer = new_boxed(unboxedBuffer);
    ASSERT_TRUE(static_cast<bool>(boxedBuffer));

    // Reinterpret a live VkBuffer's raw handle bits as VkImage (simulating a cross-type handle
    // arriving on the wire via fromRaw).
    Boxed<VkImage> wrongTypeImage = Boxed<VkImage>::fromRaw(boxedBuffer.toRaw());
    EXPECT_FALSE(sBoxedHandleManager.isLive(wrongTypeImage));
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(wrongTypeImage));
    EXPECT_EQ(Boxed<VkImage>(),
              unboxed_to_boxed(reinterpret_cast<VkImage>(unboxedBuffer)));

    // Cross-type update, delete, and delayed delete must not corrupt or remove the live VkBuffer.
    set_boxed(wrongTypeImage, reinterpret_cast<VkImage>(0x9999'1111ULL));
    EXPECT_EQ(unboxedBuffer, unbox(boxedBuffer));

    delete_boxed(wrongTypeImage);
    EXPECT_EQ(unboxedBuffer, unbox(boxedBuffer));

    bool delayedCbCalled = false;
    delayed_delete_boxed(wrongTypeImage, device, [&]() { delayedCbCalled = true; });
    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(delayedCbCalled);
    EXPECT_EQ(unboxedBuffer, unbox(boxedBuffer));

    // Dispatchable cross-type lookup, dispatch, and ordmaint must also be rejected.
    VulkanDispatch cmdVk = {};
    VkCommandBuffer unboxedCmd = reinterpret_cast<VkCommandBuffer>(0x4444'2222ULL);
    Boxed<VkCommandBuffer> boxedCmd = new_boxed(unboxedCmd, &cmdVk);
    Boxed<VkQueue> wrongTypeQueue = Boxed<VkQueue>::fromRaw(boxedCmd.toRaw());
    EXPECT_FALSE(sBoxedHandleManager.isLive(wrongTypeQueue));
    EXPECT_EQ(nullptr, sBoxedHandleManager.getDispatch(wrongTypeQueue));
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(wrongTypeQueue));
    EXPECT_EQ(nullptr, ordmaint(wrongTypeQueue));
    delete_boxed(wrongTypeQueue);
    EXPECT_EQ(unboxedCmd, unbox(boxedCmd));
    EXPECT_EQ(&cmdVk, dispatch(boxedCmd));
    EXPECT_NE(nullptr, ordmaint(boxedCmd));

    delete_boxed(boxedCmd);
    delete_boxed(boxedBuffer);
}

TEST(BoxedHandleTypeTagValidationTest, RejectsForgedTypeTagOnLiveSlot) {
    VkBuffer unboxedBuffer = reinterpret_cast<VkBuffer>(0x4444'3333ULL);
    Boxed<VkBuffer> boxedBuffer = new_boxed(unboxedBuffer);
    ASSERT_TRUE(static_cast<bool>(boxedBuffer));

    // Forge a handle with Tag_VkImage in the upper 16 bits pointing at boxedBuffer's live slot.
    const uint64_t forgedRaw =
        BoxedHandleManager::Store::EM::withType(boxedBuffer.toRaw(), Tag_VkImage);
    Boxed<VkImage> forgedImage = Boxed<VkImage>::fromRaw(forgedRaw);

    EXPECT_FALSE(sBoxedHandleManager.isLive(forgedImage));
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(forgedImage));

    set_boxed(forgedImage, reinterpret_cast<VkImage>(0x9999'3333ULL));
    EXPECT_EQ(unboxedBuffer, unbox(boxedBuffer));

    VkDevice device = reinterpret_cast<VkDevice>(0x1234'3333ULL);
    bool forgedLinearDelayedCalled = false;
    delayed_delete_boxed(forgedImage, device, [&]() { forgedLinearDelayedCalled = true; });
    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(forgedLinearDelayedCalled);

    delete_boxed(forgedImage);
    EXPECT_EQ(unboxedBuffer, unbox(boxedBuffer));

    // If a live handle is queued for delayed delete and then deleted directly before
    // processDelayedRemoves runs, processDelayedRemoves must re-check liveness and skip the
    // callback.
    bool alreadyDeletedDelayedCalled = false;
    delayed_delete_boxed(boxedBuffer, device, [&]() { alreadyDeletedDelayedCalled = true; });
    delete_boxed(boxedBuffer);
    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(alreadyDeletedDelayedCalled);

    // Dead handle passed to delayed_delete_boxed must also not run the callback.
    bool deadDelayedCalled = false;
    delayed_delete_boxed(boxedBuffer, device, [&]() { deadDelayedCalled = true; });
    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(deadDelayedCalled);

    // Overflow-map slot (index >= 16000) where HybridEntityManager::mMap keys only on index_u64,
    // exercising BoxedHandleInfo::tag checks directly.
    const uint64_t overflowBufferRaw =
        BoxedHandleManager::Store::EM::makeHandle(16000, /*generation=*/1, Tag_VkBuffer);
    sBoxedHandleManager.replayHandles({overflowBufferRaw});
    VkBuffer overflowUnboxedBuffer = reinterpret_cast<VkBuffer>(0x4444'3334ULL);
    Boxed<VkBuffer> overflowBoxedBuffer = new_boxed(overflowUnboxedBuffer);
    ASSERT_EQ(overflowBufferRaw, overflowBoxedBuffer.toRaw());

    const uint64_t forgedOverflowRaw =
        BoxedHandleManager::Store::EM::withType(overflowBoxedBuffer.toRaw(), Tag_VkImage);
    Boxed<VkImage> forgedOverflowImage = Boxed<VkImage>::fromRaw(forgedOverflowRaw);
    const Boxed<VkQueue> forgedOverflowQueue = Boxed<VkQueue>::fromRaw(
        BoxedHandleManager::Store::EM::withType(overflowBoxedBuffer.toRaw(), Tag_VkQueue));

    EXPECT_FALSE(sBoxedHandleManager.isLive(forgedOverflowImage));
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(forgedOverflowImage));
    EXPECT_EQ(nullptr, sBoxedHandleManager.getDispatch(forgedOverflowQueue));
    EXPECT_EQ(nullptr, ordmaint(forgedOverflowQueue));

    set_boxed(forgedOverflowImage, reinterpret_cast<VkImage>(0x9999'3334ULL));
    EXPECT_EQ(overflowUnboxedBuffer, unbox(overflowBoxedBuffer));

    bool forgedOverflowDelayedCalled = false;
    delayed_delete_boxed(forgedOverflowImage, device,
                         [&]() { forgedOverflowDelayedCalled = true; });
    sBoxedHandleManager.processDelayedRemoves(device);
    EXPECT_FALSE(forgedOverflowDelayedCalled);

    delete_boxed(forgedOverflowImage);
    EXPECT_EQ(overflowUnboxedBuffer, unbox(overflowBoxedBuffer));

    delete_boxed(overflowBoxedBuffer);
    EXPECT_FALSE(sBoxedHandleManager.isLive(overflowBoxedBuffer));
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(overflowBoxedBuffer));
}

TEST(BoxedHandleTypeTagValidationTest, ConcurrentLookupUpdateAndDeleteLinearAndOverflow) {
    for (bool useOverflowSlot : {false, true}) {
        constexpr int kIterations = 2000;
        constexpr int kReaderCount = 2;
        std::atomic<bool> start{false};
        std::atomic<bool> done{false};
        std::atomic<uint64_t> publishedRaw{0};

        std::vector<std::thread> readers;
        readers.reserve(kReaderCount);
        for (int r = 0; r < kReaderCount; ++r) {
            readers.emplace_back([&]() {
                while (!start.load(std::memory_order_acquire)) {
                }
                while (!done.load(std::memory_order_acquire)) {
                    const uint64_t raw = publishedRaw.load(std::memory_order_acquire);
                    if (!raw) continue;
                    const Boxed<VkFence> candidate = Boxed<VkFence>::fromRaw(raw);
                    const std::optional<UnboxedHandle> underlying =
                        sBoxedHandleManager.getUnderlying(candidate);
                    if (underlying.has_value()) {
                        const uint64_t val = toRaw(*underlying);
                        EXPECT_TRUE(val == 0x5555'1111ULL || val == 0x5555'2222ULL);
                    }
                    const Boxed<VkImage> forgedImage = Boxed<VkImage>::fromRaw(
                        BoxedHandleManager::Store::EM::withType(raw, Tag_VkImage));
                    EXPECT_FALSE(sBoxedHandleManager.isLive(forgedImage));
                    const Boxed<VkQueue> forgedQueue = Boxed<VkQueue>::fromRaw(
                        BoxedHandleManager::Store::EM::withType(raw, Tag_VkQueue));
                    EXPECT_EQ(nullptr, sBoxedHandleManager.getDispatch(forgedQueue));
                    EXPECT_EQ(nullptr, sBoxedHandleManager.getOrderMaintenanceInfo(forgedQueue));
                }
            });
        }

        start.store(true, std::memory_order_release);
        for (int i = 0; i < kIterations; ++i) {
            if (useOverflowSlot) {
                const uint64_t replayRaw = BoxedHandleManager::Store::EM::makeHandle(
                    16000 + (i % 4), /*generation=*/1, Tag_VkFence);
                sBoxedHandleManager.replayHandles({replayRaw});
            }
            Boxed<VkFence> boxed = new_boxed(reinterpret_cast<VkFence>(0x5555'1111ULL));
            publishedRaw.store(boxed.toRaw(), std::memory_order_release);
            set_boxed(boxed, reinterpret_cast<VkFence>(0x5555'2222ULL));
            delete_boxed(boxed);
        }

        done.store(true, std::memory_order_release);
        for (auto& reader : readers) {
            reader.join();
        }
    }
}

TEST(BoxedHandleTypeTagValidationTest, ReverseMapSeparatesSameNumericHostHandlesByTypeTag) {
    constexpr uint64_t kSharedHostHandleA = 0x4444'4444ULL;
    constexpr uint64_t kSharedHostHandleB = 0x4444'4445ULL;

    VkFence fenceA = reinterpret_cast<VkFence>(kSharedHostHandleA);
    VkFence fenceB = reinterpret_cast<VkFence>(kSharedHostHandleB);
    VkSemaphore semaphoreA = reinterpret_cast<VkSemaphore>(kSharedHostHandleA);

    Boxed<VkFence> boxedFence = new_boxed(fenceA);
    Boxed<VkSemaphore> boxedSemaphore = new_boxed(semaphoreA);

    EXPECT_EQ(boxedFence, unboxed_to_boxed(fenceA));
    EXPECT_EQ(boxedSemaphore, unboxed_to_boxed(semaphoreA));

    // Updating or deleting one type must not disturb the other type's reverse mapping.
    set_boxed(boxedFence, fenceB);
    EXPECT_EQ(Boxed<VkFence>(), unboxed_to_boxed(fenceA));
    EXPECT_EQ(boxedFence, unboxed_to_boxed(fenceB));
    EXPECT_EQ(boxedSemaphore, unboxed_to_boxed(semaphoreA));

    set_boxed(boxedFence, fenceA);
    delete_boxed(boxedSemaphore);
    EXPECT_EQ(Boxed<VkSemaphore>(), unboxed_to_boxed(semaphoreA));
    EXPECT_EQ(boxedFence, unboxed_to_boxed(fenceA));

    delete_boxed(boxedFence);
    EXPECT_EQ(Boxed<VkFence>(), unboxed_to_boxed(fenceA));
}

TEST(BoxedHandleTypeTagValidationTest, PoolIdAllocationRejectsNonDescriptorSetHandle) {
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* vk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(vk, nullptr);

    {
        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VulkanBatchedDescriptorSetUpdate.setEnabled(true);
        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");

        std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(vk, {}, features);
        ASSERT_NE(vkEmu, nullptr);
        VkDecoderGlobalState::initialize(vkEmu.get());
        VkDecoderGlobalState* state = VkDecoderGlobalState::get();
        ASSERT_NE(state, nullptr);

        auto threadInfo = std::make_unique<RenderThreadInfoVk>();
        threadInfo->ctx_id = 1;
        gfxstream::base::BumpPool pool;

        VkInstance boxedInstance = VK_NULL_HANDLE;
        VkDevice boxedDevice = VK_NULL_HANDLE;
        VkDescriptorPool boxedPool = VK_NULL_HANDLE;
        VkDescriptorSetLayout boxedLayout = VK_NULL_HANDLE;
        VkDescriptorPool unboxedPool = VK_NULL_HANDLE;
        VkDescriptorSetLayout unboxedLayout = VK_NULL_HANDLE;

        struct CleanupGuard {
            VkDecoderGlobalState* mState;
            gfxstream::base::BumpPool* mPool;
            VkInstance* mBoxedInstance;
            VkDevice* mBoxedDevice;
            VkDescriptorPool* mBoxedPool;
            VkDescriptorPool* mUnboxedPool;
            VkDescriptorSetLayout* mBoxedLayout;
            VkDescriptorSetLayout* mUnboxedLayout;
            std::unique_ptr<RenderThreadInfoVk>* mThreadInfo;
            std::unique_ptr<VkEmulation>* mVkEmu;
            ~CleanupGuard() {
                if (*mBoxedLayout != VK_NULL_HANDLE) {
                    mState->on_vkDestroyDescriptorSetLayout(mPool, kInvalidSnapshotApiCallHandle,
                                                            *mBoxedDevice, *mUnboxedLayout,
                                                            nullptr);
                    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(*mBoxedLayout));
                }
                if (*mBoxedPool != VK_NULL_HANDLE) {
                    mState->on_vkDestroyDescriptorPool(mPool, kInvalidSnapshotApiCallHandle,
                                                       *mBoxedDevice, *mUnboxedPool, nullptr);
                    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(*mBoxedPool));
                }
                if (*mBoxedDevice != VK_NULL_HANDLE) {
                    mState->on_vkDestroyDevice(mPool, kInvalidSnapshotApiCallHandle, *mBoxedDevice,
                                               nullptr);
                }
                if (*mBoxedInstance != VK_NULL_HANDLE) {
                    mState->on_vkDestroyInstance(mPool, kInvalidSnapshotApiCallHandle,
                                                 *mBoxedInstance, nullptr);
                }
                mThreadInfo->reset();
                VkDecoderGlobalState::reset();
                mVkEmu->reset();
            }
        } cleanup{state,        &pool,        &boxedInstance, &boxedDevice, &boxedPool,
                  &unboxedPool, &boxedLayout, &unboxedLayout, &threadInfo,  &vkEmu};
        (void)cleanup;

        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "BoxedHandleTypeTagValidationTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                         &instanceCi, nullptr, &boxedInstance));
        ASSERT_NE(VK_NULL_HANDLE, boxedInstance);

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, state->on_vkEnumeratePhysicalDevices(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedInstance,
                                  &physDevCount, physDevs.data()));

        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle, physDevs[0],
                                           &deviceCi, nullptr, &boxedDevice));
        ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

        VkQueue boxedQueue = VK_NULL_HANDLE;
        state->on_vkGetDeviceQueue(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, 0, 0,
                                   &boxedQueue);
        ASSERT_NE(VK_NULL_HANDLE, boxedQueue);

        const VkDescriptorPoolSize poolSize = {
            .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
        };
        const VkDescriptorPoolCreateInfo poolCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = 1,
            .poolSizeCount = 1,
            .pPoolSizes = &poolSize,
        };
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkCreateDescriptorPool(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &poolCi, nullptr, &boxedPool));
        ASSERT_NE(VK_NULL_HANDLE, boxedPool);
        unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedPool));

        const VkDescriptorSetLayoutBinding binding = {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
        const VkDescriptorSetLayoutCreateInfo layoutCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &binding,
        };
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDescriptorSetLayout(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &layoutCi,
                                  nullptr, &boxedLayout));
        ASSERT_NE(VK_NULL_HANDLE, boxedLayout);
        unboxedLayout = unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedLayout));

        static int sAllocCalls = 0;
        static int sFreeCalls = 0;
        static int sUpdateCalls = 0;
        sAllocCalls = 0;
        sFreeCalls = 0;
        sUpdateCalls = 0;
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo*,
                                                VkDescriptorSet*) -> VkResult {
            ++sAllocCalls;
            return VK_SUCCESS;
        };
        deviceVk->vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t,
                                            const VkDescriptorSet*) -> VkResult {
            ++sFreeCalls;
            return VK_SUCCESS;
        };
        deviceVk->vkUpdateDescriptorSets = [](VkDevice, uint32_t, const VkWriteDescriptorSet*,
                                              uint32_t,
                                              const VkCopyDescriptorSet*) { ++sUpdateCalls; };

        VkImage unboxedImage = reinterpret_cast<VkImage>(0x4444'9999ULL);
        Boxed<VkImage> boxedImage = new_boxed(unboxedImage);
        const uint64_t rawImageId = boxedImage.toRaw();
        uint32_t whichPool = 0;
        uint32_t pendingAlloc = 1;
        uint32_t writeStartIndex = 0;
        VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        };
        state->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
            &pool, kInvalidSnapshotApiCallHandle, boxedQueue,
            /*descriptorPoolCount=*/1, &unboxedPool,
            /*descriptorSetCount=*/1, &unboxedLayout, &rawImageId, &whichPool, &pendingAlloc,
            &writeStartIndex, /*pendingDescriptorWriteCount=*/1, &write);

        EXPECT_EQ(0, sAllocCalls);
        EXPECT_EQ(0, sFreeCalls);
        EXPECT_EQ(0, sUpdateCalls);
        // The live VkImage must remain untouched.
        EXPECT_EQ(unboxedImage, unbox(boxedImage));

        delete_boxed(boxedImage);
    }

    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST(BoxedHandleTypeTagValidationTest, GenericOverloadedApiRoundTrip) {
    VkDevice unboxedDevice = reinterpret_cast<VkDevice>(0x4444'aaaaULL);
    VulkanDispatch devVk = {};
    Boxed<VkDevice> boxedDevice = new_boxed(unboxedDevice, &devVk);
    EXPECT_EQ(unboxedDevice, unbox(boxedDevice));
    EXPECT_EQ(unboxedDevice, try_unbox(boxedDevice));
    EXPECT_EQ(&devVk, dispatch(boxedDevice));
    EXPECT_NE(nullptr, ordmaint(boxedDevice));
    EXPECT_EQ(boxedDevice, unboxed_to_boxed(unboxedDevice));

    VkBuffer unboxedBufferA = reinterpret_cast<VkBuffer>(0x4444'bbbbULL);
    VkBuffer unboxedBufferB = reinterpret_cast<VkBuffer>(0x4444'ccccULL);
    Boxed<VkBuffer> boxedBuffer = new_boxed(unboxedBufferA);
    EXPECT_EQ(unboxedBufferA, unbox(boxedBuffer));
    EXPECT_EQ(boxedBuffer, unboxed_to_boxed(unboxedBufferA));

    set_boxed(boxedBuffer, unboxedBufferB);
    EXPECT_EQ(unboxedBufferB, unbox(boxedBuffer));
    EXPECT_EQ(Boxed<VkBuffer>(), unboxed_to_boxed(unboxedBufferA));
    EXPECT_EQ(boxedBuffer, unboxed_to_boxed(unboxedBufferB));

    bool delayedCalled = false;
    delayed_delete_boxed(boxedBuffer, unboxedDevice, [&]() { delayedCalled = true; });
    EXPECT_FALSE(delayedCalled);
    sBoxedHandleManager.processDelayedRemoves(unboxedDevice);
    EXPECT_TRUE(delayedCalled);
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(boxedBuffer));

    delete_boxed(boxedDevice);
    EXPECT_EQ(VK_NULL_HANDLE, try_unbox(boxedDevice));
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest, DestroyCommandPoolDeletesBoxedCommandBuffers) {
    createInstanceAndDevice();
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkCommandPoolCreateInfo poolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedDevice, &poolCi, nullptr,
                                                         &boxedPool));
    ASSERT_NE(VK_NULL_HANDLE, boxedPool);
    VkCommandPool unboxedPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedPool));

    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    ASSERT_NE(VK_NULL_HANDLE, boxedCmdBuf);

    ASSERT_NE(nullptr, sBoxedHandleManager.getOrCreateReadStream(
                           Boxed<VkCommandBuffer>(boxedCmdBuf), gfxstream::host::FeatureSet{}));
    std::shared_ptr<OrderMaintenanceInfo> cmdBufOrder =
        ordmaint_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    ASSERT_NE(nullptr, cmdBufOrder);
    EXPECT_EQ(2, cmdBufOrder.use_count());

    mState->on_vkDestroyCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                    unboxedPool, nullptr);
    delete_VkCommandPool(Boxed<VkCommandPool>(boxedPool));

    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkCommandBuffer>(boxedCmdBuf)));
    EXPECT_EQ(1, cmdBufOrder.use_count());
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest, DeviceCleanupDeletesAllExtractedBoxedHandles) {
    createInstanceAndDevice();

    // Baseline is after instance + physical device, before mBoxedDevice was created.
    // mBoxedDevice + mBoxedQueue are 2 handles owned by the device.
    const uint64_t baselineBeforeDevice = sBoxedHandleManager.getHandlesCount() - 2;

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedDevice, &cmdPoolCi, nullptr,
                                                         &boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool)),
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    ASSERT_NE(nullptr, sBoxedHandleManager.getOrCreateReadStream(
                           Boxed<VkCommandBuffer>(boxedCmdBuf), gfxstream::host::FeatureSet{}));
    std::shared_ptr<OrderMaintenanceInfo> cmdBufOrder =
        ordmaint_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    ASSERT_NE(nullptr, cmdBufOrder);

    const VkBufferCreateInfo bufCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer boxedBuffer = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, &bufCi, nullptr, &boxedBuffer));

    const VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 256,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      mBoxedDevice, &memAllocInfo, nullptr,
                                                      &boxedMem));

    VkDescriptorPool boxedDescPool = createDescriptorPool(/*maxSets=*/1);
    ASSERT_NE(VK_NULL_HANDLE, boxedDescPool);
    VkDescriptorSetLayout boxedSetLayout = createDescriptorSetLayout();
    ASSERT_NE(VK_NULL_HANDLE, boxedSetLayout);
    VkDescriptorSetLayout unboxedSetLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));

    const VkPipelineLayoutCreateInfo layoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedSetLayout,
    };
    VkPipelineLayout boxedLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedDevice, &layoutCi, nullptr,
                                                            &boxedLayout));

    const VkDescriptorUpdateTemplateEntry templateEntry = {
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .offset = 0,
        .stride = sizeof(VkDescriptorBufferInfo),
    };
    const VkDescriptorUpdateTemplateCreateInfo templateCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .descriptorUpdateEntryCount = 1,
        .pDescriptorUpdateEntries = &templateEntry,
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
        .descriptorSetLayout = unboxedSetLayout,
    };
    VkDescriptorUpdateTemplate boxedTemplate = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorUpdateTemplate(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &templateCi,
                              nullptr, &boxedTemplate));

    const VkSamplerYcbcrConversionCreateInfo ycbcrCi = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .format = VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM,
        .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
        .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
        .components =
            {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT,
        .yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT,
        .chromaFilter = VK_FILTER_NEAREST,
        .forceExplicitReconstruction = VK_FALSE,
    };
    VkSamplerYcbcrConversion boxedYcbcr = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSamplerYcbcrConversion(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &ycbcrCi,
                              nullptr, &boxedYcbcr));

    const VkShaderModuleCreateInfo shaderCi = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(kEmptyComputeShader),
        .pCode = kEmptyComputeShader,
    };
    VkShaderModule boxedShader = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateShaderModule(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, &shaderCi, nullptr,
                                                          &boxedShader));

    const VkPipelineCacheCreateInfo cacheCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
    };
    VkPipelineCache boxedCache = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreatePipelineCache(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, &cacheCi, nullptr,
                                                           &boxedCache));

    const VkComputePipelineCreateInfo pipelineCi = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage =
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = unbox_VkShaderModule(Boxed<VkShaderModule>(boxedShader)),
                .pName = "main",
            },
        .layout = unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedLayout)),
    };
    VkPipeline boxedPipeline = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateComputePipelines(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                              unbox_VkPipelineCache(Boxed<VkPipelineCache>(boxedCache)), 1,
                              &pipelineCi, nullptr, &boxedPipeline));

    const VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    };
    const VkRenderPassCreateInfo rpCi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    };
    VkRenderPass boxedRp = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateRenderPass(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedDevice, &rpCi, nullptr, &boxedRp));

    const VkFramebufferCreateInfo fbCi = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = unbox_VkRenderPass(Boxed<VkRenderPass>(boxedRp)),
        .width = 1,
        .height = 1,
        .layers = 1,
    };
    VkFramebuffer boxedFb = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateFramebuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedDevice, &fbCi, nullptr, &boxedFb));

    const VkQueryPoolCreateInfo queryPoolCi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
    };
    VkQueryPool boxedQueryPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateQueryPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &queryPoolCi, nullptr,
                                                       &boxedQueryPool));

    // Destroy the device directly without destroying its child objects first;
    // extractDeviceAndDependenciesLocked + destroyDeviceObjects must release
    // every extracted child object and its boxed handle.
    VkDevice destroyedBoxedDevice = mBoxedDevice;
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;

    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDevice>(destroyedBoxedDevice)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkCommandPool>(boxedCmdPool)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkCommandBuffer>(boxedCmdBuf)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkBuffer>(boxedBuffer)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDeviceMemory>(boxedMem)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorPool>(boxedDescPool)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSetLayout>(boxedSetLayout)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorUpdateTemplate>(boxedTemplate)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkSamplerYcbcrConversion>(boxedYcbcr)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkShaderModule>(boxedShader)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkPipeline>(boxedPipeline)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkPipelineCache>(boxedCache)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkPipelineLayout>(boxedLayout)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkFramebuffer>(boxedFb)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkRenderPass>(boxedRp)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedQueryPool)));
    EXPECT_EQ(1, cmdBufOrder.use_count());
    EXPECT_EQ(baselineBeforeDevice, sBoxedHandleManager.getHandlesCount());
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest, InstanceCleanupDestroysLostDeviceBeforeInstance) {
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    createInstanceAndDevice();

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedDevice, &cmdPoolCi, nullptr,
                                                         &boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool)),
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    ASSERT_NE(nullptr, sBoxedHandleManager.getOrCreateReadStream(
                           Boxed<VkCommandBuffer>(boxedCmdBuf), gfxstream::host::FeatureSet{}));
    std::shared_ptr<OrderMaintenanceInfo> cmdBufOrder =
        ordmaint_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    ASSERT_NE(nullptr, cmdBufOrder);

    const VkBufferCreateInfo bufCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer boxedBuffer = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, &bufCi, nullptr, &boxedBuffer));

    const VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 256,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      mBoxedDevice, &memAllocInfo, nullptr,
                                                      &boxedMem));

    const VkQueryPoolCreateInfo queryPoolCi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
    };
    VkQueryPool boxedQueryPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateQueryPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &queryPoolCi, nullptr,
                                                       &boxedQueryPool));

    struct LostCleanupState {
        PFN_vkDeviceWaitIdle realWaitIdle = nullptr;
        PFN_vkFreeMemory realFreeMemory = nullptr;
        PFN_vkDestroyQueryPool realDestroyQueryPool = nullptr;
        PFN_vkDestroyDevice realDestroyDevice = nullptr;
        PFN_vkDestroyInstance realDestroyInstance = nullptr;
        int nextOrder = 1;
        int freeMemoryOrder = 0;
        int destroyQueryPoolOrder = 0;
        int destroyDeviceOrder = 0;
        int destroyInstanceOrder = 0;
    };
    static LostCleanupState* sState = nullptr;
    LostCleanupState state;
    sState = &state;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    ASSERT_NE(deviceVk, nullptr);
    ASSERT_NE(instanceVk, nullptr);
    state.realWaitIdle = deviceVk->vkDeviceWaitIdle;
    state.realFreeMemory = deviceVk->vkFreeMemory;
    state.realDestroyQueryPool = deviceVk->vkDestroyQueryPool;
    state.realDestroyDevice =
        deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;
    state.realDestroyInstance =
        instanceVk->vkDestroyInstance ? instanceVk->vkDestroyInstance : mVk->vkDestroyInstance;

    deviceVk->vkDeviceWaitIdle = [](VkDevice dev) -> VkResult {
        if (sState->realWaitIdle) {
            (void)sState->realWaitIdle(dev);
        }
        return VK_ERROR_DEVICE_LOST;
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        sState->freeMemoryOrder = sState->nextOrder++;
        if (sState->realFreeMemory) {
            sState->realFreeMemory(dev, mem, alloc);
        }
    };
    deviceVk->vkDestroyQueryPool = [](VkDevice dev, VkQueryPool queryPool,
                                      const VkAllocationCallbacks* alloc) {
        sState->destroyQueryPoolOrder = sState->nextOrder++;
        if (sState->realDestroyQueryPool) {
            sState->realDestroyQueryPool(dev, queryPool, alloc);
        }
    };
    deviceVk->vkDestroyDevice = [](VkDevice dev, const VkAllocationCallbacks* alloc) {
        sState->destroyDeviceOrder = sState->nextOrder++;
        if (sState->realDestroyDevice) {
            sState->realDestroyDevice(dev, alloc);
        }
    };
    instanceVk->vkDestroyInstance = [](VkInstance inst, const VkAllocationCallbacks* alloc) {
        sState->destroyInstanceOrder = sState->nextOrder++;
        if (sState->realDestroyInstance) {
            sState->realDestroyInstance(inst, alloc);
        }
    };

    VkDevice destroyedBoxedDevice = mBoxedDevice;
    VkInstance destroyedBoxedInstance = mBoxedInstance;
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedInstance = VK_NULL_HANDLE;
    sState = nullptr;

    EXPECT_GT(state.freeMemoryOrder, 0);
    EXPECT_GT(state.destroyQueryPoolOrder, 0);
    EXPECT_GT(state.destroyDeviceOrder, state.freeMemoryOrder);
    EXPECT_GT(state.destroyDeviceOrder, state.destroyQueryPoolOrder);
    EXPECT_GT(state.destroyInstanceOrder, state.destroyDeviceOrder);
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkInstance>(destroyedBoxedInstance)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDevice>(destroyedBoxedDevice)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkCommandPool>(boxedCmdPool)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkCommandBuffer>(boxedCmdBuf)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkBuffer>(boxedBuffer)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDeviceMemory>(boxedMem)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedQueryPool)));
    EXPECT_EQ(1, cmdBufOrder.use_count());
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       DeviceCleanupSkipsDestructionOnNonDeviceLostWaitIdleError) {
    createInstanceAndDevice();
    const uint64_t baselineBeforeDevice = sBoxedHandleManager.getHandlesCount() - 2;

    const VkBufferCreateInfo bufCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer boxedBuffer = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, &bufCi, nullptr, &boxedBuffer));

    const VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 256,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      mBoxedDevice, &memAllocInfo, nullptr,
                                                      &boxedMem));

    const VkQueryPoolCreateInfo queryPoolCi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
    };
    VkQueryPool boxedQueryPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateQueryPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &queryPoolCi, nullptr,
                                                       &boxedQueryPool));

    VkDevice unboxedDevice = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VkBuffer unboxedBuffer = unbox_VkBuffer(Boxed<VkBuffer>(boxedBuffer));
    VkDeviceMemory unboxedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));
    VkQueryPool unboxedQueryPool = unbox_VkQueryPool(Boxed<VkQueryPool>(boxedQueryPool));

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    PFN_vkDeviceWaitIdle realWaitIdle = deviceVk->vkDeviceWaitIdle;
    PFN_vkDestroyBuffer realDestroyBuffer = deviceVk->vkDestroyBuffer;
    PFN_vkFreeMemory realFreeMemory = deviceVk->vkFreeMemory;
    PFN_vkDestroyQueryPool realDestroyQueryPool = deviceVk->vkDestroyQueryPool;
    PFN_vkDestroyDevice realDestroyDevice =
        deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;

    static int sDestroyCalls = 0;
    sDestroyCalls = 0;
    deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    deviceVk->vkDestroyBuffer = [](VkDevice, VkBuffer, const VkAllocationCallbacks*) {
        ++sDestroyCalls;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
        ++sDestroyCalls;
    };
    deviceVk->vkDestroyQueryPool = [](VkDevice, VkQueryPool, const VkAllocationCallbacks*) {
        ++sDestroyCalls;
    };
    deviceVk->vkDestroyDevice = [](VkDevice, const VkAllocationCallbacks*) { ++sDestroyCalls; };

    VkDevice skippedBoxedDevice = mBoxedDevice;
    VkQueue skippedBoxedQueue = mBoxedQueue;
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedQueue = VK_NULL_HANDLE;

    EXPECT_EQ(0, sDestroyCalls);
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkDevice>(skippedBoxedDevice)));
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkBuffer>(boxedBuffer)));
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkDeviceMemory>(boxedMem)));
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedQueryPool)));

    // Release the real Vulkan objects and boxed handles skipped above so Lavapipe and
    // sBoxedHandleManager remain leak-free.
    if (realWaitIdle) {
        (void)realWaitIdle(unboxedDevice);
    }
    if (realDestroyQueryPool) {
        realDestroyQueryPool(unboxedDevice, unboxedQueryPool, nullptr);
    }
    if (realDestroyBuffer) {
        realDestroyBuffer(unboxedDevice, unboxedBuffer, nullptr);
    }
    if (realFreeMemory) {
        realFreeMemory(unboxedDevice, unboxedMem, nullptr);
    }
    if (realDestroyDevice) {
        realDestroyDevice(unboxedDevice, nullptr);
    }
    delete_VkQueryPool(Boxed<VkQueryPool>(boxedQueryPool));
    delete_VkBuffer(Boxed<VkBuffer>(boxedBuffer));
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));
    delete_VkQueue(Boxed<VkQueue>(skippedBoxedQueue));
    delete_VkDevice(Boxed<VkDevice>(skippedBoxedDevice));
    EXPECT_EQ(baselineBeforeDevice, sBoxedHandleManager.getHandlesCount());
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       DecoderQueryPoolCreateDestroyAndProcessTeardownCleanup) {
    struct ReplyStream : public TrivialStream {
        int writeFully(const void* buf, size_t len) override {
            const auto* bytes = static_cast<const uint8_t*>(buf);
            mBytes.insert(mBytes.end(), bytes, bytes + len);
            return 0;
        }
        std::vector<uint8_t> mBytes;
    };

    struct QueryPoolLifecycleRecorder {
        VulkanDispatch realVk = {};
        PFN_vkDestroyDevice realDestroyDevice = nullptr;
        int nextOrder = 1;
        int destroyDeviceOrder = 0;
        VkQueryPool lastCreatedDriverPool = VK_NULL_HANDLE;
        std::unordered_set<uint64_t> liveDriverPools;
        std::unordered_map<uint64_t, int> destroyOrders;
        std::unordered_map<uint64_t, int> destroyCounts;

        static uint64_t key(VkQueryPool pool) {
            uint64_t value = 0;
            static_assert(sizeof(pool) <= sizeof(value));
            std::memcpy(&value, &pool, sizeof(pool));
            return value;
        }
    };
    static QueryPoolLifecycleRecorder sRecorder;
    sRecorder = QueryPoolLifecycleRecorder{};

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    VkDecoder decoder;
    auto resources = ProcessResources::create();
    ASSERT_NE(resources, nullptr);
    GfxApiLogger logger;
    std::atomic<bool> shouldExit{false};
    VkDecoderContext ctx = {
        .processName = "query-pool-cleanup-test",
        .gfxApiLogger = &logger,
        .shouldExit = &shouldExit,
    };

    auto sendPacket = [&](uint32_t opcode,
                          const std::function<void(VulkanStream&)>& writePayload)
        -> std::vector<uint8_t> {
        ReplyStream payloadIo;
        VulkanStream payloadStream(&payloadIo, mState->getFeatures());
        writePayload(payloadStream);
        payloadStream.commitWrite();

        const uint32_t packetLen = static_cast<uint32_t>(8 + payloadIo.mBytes.size());
        std::vector<uint8_t> pkt(packetLen);
        std::memcpy(pkt.data(), &opcode, 4);
        std::memcpy(pkt.data() + 4, &packetLen, 4);
        if (!payloadIo.mBytes.empty()) {
            std::memcpy(pkt.data() + 8, payloadIo.mBytes.data(), payloadIo.mBytes.size());
        }

        ReplyStream replyIo;
        const size_t consumed =
            decoder.decode(pkt.data(), pkt.size(), &replyIo, resources.get(), ctx);
        EXPECT_EQ(pkt.size(), consumed);
        return replyIo.mBytes;
    };

    auto installRecorder = [&](VulkanDispatch* deviceVk) {
        sRecorder.realVk = *deviceVk;
        sRecorder.realDestroyDevice =
            deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;
        sRecorder.destroyDeviceOrder = 0;
        sRecorder.destroyCounts.clear();
        sRecorder.destroyOrders.clear();
        deviceVk->vkCreateQueryPool = [](VkDevice device,
                                         const VkQueryPoolCreateInfo* pCreateInfo,
                                         const VkAllocationCallbacks* pAllocator,
                                         VkQueryPool* pQueryPool) -> VkResult {
            VkResult res =
                sRecorder.realVk.vkCreateQueryPool(device, pCreateInfo, pAllocator, pQueryPool);
            if (res == VK_SUCCESS) {
                sRecorder.lastCreatedDriverPool = *pQueryPool;
                sRecorder.liveDriverPools.insert(QueryPoolLifecycleRecorder::key(*pQueryPool));
            }
            return res;
        };
        deviceVk->vkDestroyQueryPool = [](VkDevice device, VkQueryPool queryPool,
                                          const VkAllocationCallbacks* pAllocator) {
            const uint64_t k = QueryPoolLifecycleRecorder::key(queryPool);
            sRecorder.destroyOrders[k] = sRecorder.nextOrder++;
            ++sRecorder.destroyCounts[k];
            sRecorder.liveDriverPools.erase(k);
            sRecorder.realVk.vkDestroyQueryPool(device, queryPool, pAllocator);
        };
        deviceVk->vkDestroyDevice = [](VkDevice device, const VkAllocationCallbacks* pAllocator) {
            sRecorder.destroyDeviceOrder = sRecorder.nextOrder++;
            sRecorder.realDestroyDevice(device, pAllocator);
        };
    };

    const VkQueryPoolCreateInfo timestampPoolCi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
    };

    // Simulate 4 guest process lifecycles (like consecutive adb reboots):
    // cycle 0 exercises explicit OP_vkDestroyQueryPool plus a leaked pool on teardown;
    // cycles 1..3 leak timestamp query pools and rely on instance/device teardown cleanup.
    for (int cycle = 0; cycle < 4; ++cycle) {
        createInstanceAndDevice();
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(nullptr, deviceVk);
        installRecorder(deviceVk);

        const uint64_t devRaw = Boxed<VkDevice>(mBoxedDevice).toRaw();

        if (cycle == 0) {
            auto reply = sendPacket(OP_vkCreateQueryPool, [&](VulkanStream& s) {
                s.write(&devRaw, sizeof(devRaw));
                marshal_VkQueryPoolCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &timestampPoolCi);
                s.putBe64(0);  // pAllocator
                s.putBe64(0);  // pQueryPool
            });
            ASSERT_EQ(sizeof(uint64_t) + sizeof(VkResult), reply.size());
            uint64_t boxedPoolRaw = 0;
            VkResult res = VK_ERROR_UNKNOWN;
            std::memcpy(&boxedPoolRaw, reply.data(), sizeof(boxedPoolRaw));
            std::memcpy(&res, reply.data() + sizeof(boxedPoolRaw), sizeof(res));
            ASSERT_EQ(VK_SUCCESS, res);
            ASSERT_NE(0u, boxedPoolRaw);

            const Boxed<VkQueryPool> boxedPool = Boxed<VkQueryPool>::fromRaw(boxedPoolRaw);
            const VkQueryPool unboxedPool = unbox_VkQueryPool(boxedPool);
            // Must unbox directly to the driver handle (no double boxing).
            EXPECT_EQ(sRecorder.lastCreatedDriverPool, unboxedPool);
            EXPECT_EQ(1u, sRecorder.liveDriverPools.size());

            sendPacket(OP_vkDestroyQueryPool, [&](VulkanStream& s) {
                s.write(&devRaw, sizeof(devRaw));
                s.write(&boxedPoolRaw, sizeof(boxedPoolRaw));
                s.putBe64(0);  // pAllocator
            });
            EXPECT_FALSE(sBoxedHandleManager.isLive(boxedPool));
            EXPECT_EQ(1, sRecorder.destroyCounts[QueryPoolLifecycleRecorder::key(unboxedPool)]);
            EXPECT_TRUE(sRecorder.liveDriverPools.empty());
            sRecorder.destroyCounts.clear();
            sRecorder.destroyOrders.clear();
        }

        // Create a timestamp VkQueryPool via wire OP_vkCreateQueryPool and intentionally skip
        // OP_vkDestroyQueryPool before tearing down the instance.
        auto reply = sendPacket(OP_vkCreateQueryPool, [&](VulkanStream& s) {
            s.write(&devRaw, sizeof(devRaw));
            marshal_VkQueryPoolCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &timestampPoolCi);
            s.putBe64(0);  // pAllocator
            s.putBe64(0);  // pQueryPool
        });
        ASSERT_EQ(sizeof(uint64_t) + sizeof(VkResult), reply.size());
        uint64_t leakedBoxedRaw = 0;
        VkResult res = VK_ERROR_UNKNOWN;
        std::memcpy(&leakedBoxedRaw, reply.data(), sizeof(leakedBoxedRaw));
        std::memcpy(&res, reply.data() + sizeof(leakedBoxedRaw), sizeof(res));
        ASSERT_EQ(VK_SUCCESS, res);
        ASSERT_NE(0u, leakedBoxedRaw);

        const Boxed<VkQueryPool> leakedBoxed = Boxed<VkQueryPool>::fromRaw(leakedBoxedRaw);
        const VkQueryPool leakedDriverPool = unbox_VkQueryPool(leakedBoxed);
        EXPECT_EQ(sRecorder.lastCreatedDriverPool, leakedDriverPool);
        EXPECT_EQ(1u, sRecorder.liveDriverPools.size());

        // Tear down the instance directly (matches cleanupGuestProcess -> vkDestroyInstanceImpl ->
        // destroyDeviceObjects).
        mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                     nullptr);
        mBoxedDevice = VK_NULL_HANDLE;
        mBoxedInstance = VK_NULL_HANDLE;
        mBoxedPhysDev = VK_NULL_HANDLE;
        mBoxedQueue = VK_NULL_HANDLE;

        const uint64_t k = QueryPoolLifecycleRecorder::key(leakedDriverPool);
        EXPECT_EQ(1, sRecorder.destroyCounts[k]);
        EXPECT_GT(sRecorder.destroyOrders[k], 0);
        EXPECT_LT(sRecorder.destroyOrders[k], sRecorder.destroyDeviceOrder);
        EXPECT_TRUE(sRecorder.liveDriverPools.empty());
        EXPECT_FALSE(sBoxedHandleManager.isLive(leakedBoxed));
        EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
    }
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       QueryPoolCreateFailureNullAndMismatchedDeviceDestroy) {
    createInstanceAndDevice();

    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    VkDevice secondBoxedDevice = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedPhysDev, &deviceCi, nullptr,
                                                    &secondBoxedDevice));
    ASSERT_NE(VK_NULL_HANDLE, secondBoxedDevice);

    VulkanDispatch* dev1Vk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VulkanDispatch* dev2Vk = dispatch_VkDevice(Boxed<VkDevice>(secondBoxedDevice));
    ASSERT_NE(nullptr, dev1Vk);
    ASSERT_NE(nullptr, dev2Vk);

    struct EdgeCaseHooks {
        VulkanDispatch realDev1Vk = {};
        VulkanDispatch realDev2Vk = {};
        bool failCreate = false;
        int dev1DestroyCalls = 0;
        int dev2DestroyCalls = 0;
    };
    static EdgeCaseHooks sHooks;
    sHooks = EdgeCaseHooks{
        .realDev1Vk = *dev1Vk,
        .realDev2Vk = *dev2Vk,
    };

    dev1Vk->vkCreateQueryPool = [](VkDevice device, const VkQueryPoolCreateInfo* pCreateInfo,
                                   const VkAllocationCallbacks* pAllocator,
                                   VkQueryPool* pQueryPool) -> VkResult {
        if (sHooks.failCreate) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        return sHooks.realDev1Vk.vkCreateQueryPool(device, pCreateInfo, pAllocator, pQueryPool);
    };
    dev1Vk->vkDestroyQueryPool = [](VkDevice device, VkQueryPool queryPool,
                                    const VkAllocationCallbacks* pAllocator) {
        ++sHooks.dev1DestroyCalls;
        sHooks.realDev1Vk.vkDestroyQueryPool(device, queryPool, pAllocator);
    };
    dev2Vk->vkDestroyQueryPool = [](VkDevice device, VkQueryPool queryPool,
                                    const VkAllocationCallbacks* pAllocator) {
        ++sHooks.dev2DestroyCalls;
        sHooks.realDev2Vk.vkDestroyQueryPool(device, queryPool, pAllocator);
    };

    const VkQueryPoolCreateInfo queryPoolCi = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 1,
    };

    // 1. Driver failure must not leak boxed handles or register tracking entries.
    const uint64_t handlesBeforeFail = sBoxedHandleManager.getHandlesCount();
    sHooks.failCreate = true;
    VkQueryPool failedPool = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_DEVICE_MEMORY,
              mState->on_vkCreateQueryPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                           &queryPoolCi, nullptr, &failedPool));
    EXPECT_EQ(VK_NULL_HANDLE, failedPool);
    EXPECT_EQ(handlesBeforeFail, sBoxedHandleManager.getHandlesCount());
    sHooks.failCreate = false;

    // 2. VK_NULL_HANDLE destroy is a no-op.
    mState->on_vkDestroyQueryPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                  VK_NULL_HANDLE, nullptr);
    EXPECT_EQ(0, sHooks.dev1DestroyCalls);

    // 3. Create a pool on device 1 and verify mismatched-device destroy via device 2 is rejected.
    VkQueryPool boxedPool1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateQueryPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &queryPoolCi, nullptr,
                                                       &boxedPool1));
    const VkQueryPool unboxedPool1 = unbox_VkQueryPool(Boxed<VkQueryPool>(boxedPool1));

    mState->on_vkDestroyQueryPool(&mPool, kInvalidSnapshotApiCallHandle, secondBoxedDevice,
                                  unboxedPool1, nullptr);
    EXPECT_EQ(0, sHooks.dev1DestroyCalls);
    EXPECT_EQ(0, sHooks.dev2DestroyCalls);
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedPool1)));

    // Destroying device 2 leaves device 1's query pool untouched.
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, secondBoxedDevice, nullptr);
    EXPECT_EQ(0, sHooks.dev1DestroyCalls);
    EXPECT_EQ(0, sHooks.dev2DestroyCalls);
    EXPECT_TRUE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedPool1)));

    // Explicit destroy on the owning device destroys it once; repeated destroy is a no-op.
    mState->on_vkDestroyQueryPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedPool1,
                                  nullptr);
    delete_VkQueryPool(Boxed<VkQueryPool>(boxedPool1));
    EXPECT_EQ(1, sHooks.dev1DestroyCalls);

    mState->on_vkDestroyQueryPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedPool1,
                                  nullptr);
    EXPECT_EQ(1, sHooks.dev1DestroyCalls);
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkQueryPool>(boxedPool1)));
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       EnumeratePhysicalDevicesReturnsInstanceOwnedHandlesUntilInstanceDestroyed) {
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "EnumeratePhysicalDevicesTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &boxedInstance));
    ASSERT_NE(VK_NULL_HANDLE, boxedInstance);

    // Count-only query reports the physical devices without writing handles.
    uint32_t totalCount = 0;
    EXPECT_EQ(VK_SUCCESS,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    boxedInstance, &totalCount, nullptr));
    ASSERT_GE(totalCount, 1u);

    // An array that is too small gets only as many handles as it can hold,
    // the count is updated to the number written and VK_INCOMPLETE returned.
    VkPhysicalDevice sentinel = reinterpret_cast<VkPhysicalDevice>(0xdeadbeefULL);
    uint32_t count = 0;
    EXPECT_EQ(VK_INCOMPLETE,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    boxedInstance, &count, &sentinel));
    EXPECT_EQ(0u, count);
    EXPECT_EQ(reinterpret_cast<VkPhysicalDevice>(0xdeadbeefULL), sentinel);

    std::vector<VkPhysicalDevice> firstPass(totalCount, VK_NULL_HANDLE);
    count = totalCount;
    EXPECT_EQ(VK_SUCCESS,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    boxedInstance, &count, firstPass.data()));
    EXPECT_EQ(totalCount, count);

    // Repeated enumeration on the same instance returns the same boxed
    // handles and does not box new ones.
    for (int i = 0; i < 2; ++i) {
        std::vector<VkPhysicalDevice> out(totalCount, VK_NULL_HANDLE);
        count = totalCount;
        EXPECT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedInstance, &count, out.data()));
        EXPECT_EQ(totalCount, count);
        EXPECT_EQ(firstPass, out);
    }
    EXPECT_EQ(baselineHandles + 1 + totalCount, sBoxedHandleManager.getHandlesCount());

    // Destroying the instance releases its physical devices with it.
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);

    for (VkPhysicalDevice boxedPhysicalDevice : firstPass) {
        EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkPhysicalDevice>(boxedPhysicalDevice)));
    }
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkInstance>(boxedInstance)));
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

// A gate between a test and a driver entry it replaced: waitOpen() blocks until open().
class DeviceLostTestGate {
   public:
    void open() {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mOpen = true;
        }
        mCv.notify_all();
    }

    void waitOpen() {
        std::unique_lock<std::mutex> lock(mMutex);
        mCv.wait(lock, [this] { return mOpen; });
    }

    bool waitOpenFor(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [this] { return mOpen; });
    }

   private:
    std::mutex mMutex;
    std::condition_variable mCv;
    bool mOpen = false;
};

// Runs `fn` when it goes out of scope, also when an ASSERT_* returns from the test early.
class DeviceLostTestScopeExit {
   public:
    explicit DeviceLostTestScopeExit(std::function<void()> fn) : mFn(std::move(fn)) {}
    ~DeviceLostTestScopeExit() { mFn(); }

   private:
    std::function<void()> mFn;
};

struct DeviceLostTestDevice {
    VkDevice boxedDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue boxedQueue = VK_NULL_HANDLE;
    VulkanDispatch* vk = nullptr;
};

// Creates one more device on `boxedPhysDev`, the way createInstanceAndDevice() creates the first
// one. The caller destroys it with on_vkDestroyDevice().
DeviceLostTestDevice createDeviceLostTestDevice(VkDecoderGlobalState* state,
                                                gfxstream::base::BumpPool* pool,
                                                VkPhysicalDevice boxedPhysDev) {
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    DeviceLostTestDevice dev;
    EXPECT_EQ(VK_SUCCESS,
              state->on_vkCreateDevice(pool, kInvalidSnapshotApiCallHandle, boxedPhysDev, &deviceCi,
                                       nullptr, &dev.boxedDevice));
    if (dev.boxedDevice == VK_NULL_HANDLE) {
        return dev;
    }
    dev.device = unbox_VkDevice(Boxed<VkDevice>(dev.boxedDevice));
    state->on_vkGetDeviceQueue(pool, kInvalidSnapshotApiCallHandle, dev.boxedDevice, 0, 0,
                               &dev.boxedQueue);
    dev.vk = dispatch_VkDevice(Boxed<VkDevice>(dev.boxedDevice));
    return dev;
}

// Creates a fence the way the guest does. `outBoxedFence` receives the boxed handle.
VkResult createDeviceLostTestFence(VkDecoderGlobalState* state, gfxstream::base::BumpPool* pool,
                                   VkDevice boxedDevice, bool exportSyncFd, bool signaled,
                                   VkFence* outBoxedFence) {
    VkExportFenceCreateInfo exportCi = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkFenceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = exportSyncFd ? &exportCi : nullptr,
        .flags = signaled ? VK_FENCE_CREATE_SIGNALED_BIT : 0u,
    };
    return state->on_vkCreateFence(pool, kInvalidSnapshotApiCallHandle, boxedDevice, &createInfo,
                                   nullptr, outBoxedFence);
}

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       WaitForSyncFdFenceDeviceLostDoesNotPoisonRecycledVkDeviceHandle) {
    // A driver handle can be given to a new device as soon as vkDestroyDevice() has returned.
    // waitForSyncFdFence() marks the device of its fence lost when the driver says so, and has
    // to do that while it still keeps on_vkDestroyDevice() from destroying that device: once
    // the handle can be recycled, the mark would land on whichever device has it by then.
    createInstanceAndDevice();
    ASSERT_NE(VK_NULL_HANDLE, mBoxedQueue);

    // The device of the fixture is only used to keep the state lock of the decoder taken:
    // resetting an exportable fence creates its replacement in the driver under that lock.
    VkFence boxedHolderFence = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              createDeviceLostTestFence(mState, &mPool, mBoxedDevice, /*exportSyncFd=*/true,
                                        /*signaled=*/false, &boxedHolderFence));
    const VkFence holderFence = unbox_VkFence(Boxed<VkFence>(boxedHolderFence));
    VulkanDispatch* holderVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(nullptr, holderVk);
    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    // The device that gets lost, with a signaled exportable fence and a sync fd exported from it.
    DeviceLostTestDevice lost = createDeviceLostTestDevice(mState, &mPool, mBoxedPhysDev);
    ASSERT_NE(VK_NULL_HANDLE, lost.boxedDevice);
    ASSERT_NE(nullptr, lost.vk);
    VkFence boxedLostFence = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              createDeviceLostTestFence(mState, &mPool, lost.boxedDevice, /*exportSyncFd=*/true,
                                        /*signaled=*/true, &boxedLostFence));
    const VkDecoderGlobalState::SyncFdFence syncFdFence =
        mState->acquireSyncFdFence(Boxed<VkFence>(boxedLostFence));
    ASSERT_NE(VK_NULL_HANDLE, syncFdFence.fence);

    struct Gates {
        // The sync fd wait is in vkWaitForFences() of the driver, which then waits for
        // allowWaitReturn and returns VK_ERROR_DEVICE_LOST.
        DeviceLostTestGate enteredWait;
        DeviceLostTestGate allowWaitReturn;
        // on_vkDestroyDevice() has taken the device out of the decoder and canceled its fences.
        DeviceLostTestGate enteredWaitIdle;
        // The driver has destroyed the device.
        DeviceLostTestGate deviceDestroyed;
        // on_vkResetFences() is in vkCreateFence() of the driver with the state lock taken,
        // where it waits for releaseStateLock.
        DeviceLostTestGate holdingStateLock;
        DeviceLostTestGate releaseStateLock;
    };
    // Static and shared, not a local: the replaced entries of the lost device are still called
    // by TearDown() when the test returns before it has destroyed that device.
    static std::shared_ptr<Gates> sGates;
    static PFN_vkDestroyDevice sRealDestroyDevice = nullptr;
    static VulkanDispatch sRealHolderVk;
    sGates = std::make_shared<Gates>();
    Gates& gates = *sGates;
    sRealDestroyDevice = lost.vk->vkDestroyDevice ? lost.vk->vkDestroyDevice : mVk->vkDestroyDevice;
    sRealHolderVk = *holderVk;
    // Declared before the threads below, so that it runs after they are joined.
    DeviceLostTestScopeExit restoreHolderDispatch([&] { *holderVk = sRealHolderVk; });

    lost.vk->vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                  uint64_t) -> VkResult {
        sGates->enteredWait.open();
        sGates->allowWaitReturn.waitOpen();
        return VK_ERROR_DEVICE_LOST;
    };
    lost.vk->vkDeviceWaitIdle = [](VkDevice) -> VkResult {
        sGates->enteredWaitIdle.open();
        return VK_ERROR_DEVICE_LOST;
    };
    lost.vk->vkDestroyDevice = [](VkDevice device, const VkAllocationCallbacks* allocator) {
        sRealDestroyDevice(device, allocator);
        sGates->deviceDestroyed.open();
    };
    holderVk->vkCreateFence = [](VkDevice device, const VkFenceCreateInfo* createInfo,
                                 const VkAllocationCallbacks* allocator,
                                 VkFence* outFence) -> VkResult {
        sGates->holdingStateLock.open();
        sGates->releaseStateLock.waitOpen();
        return sRealHolderVk.vkCreateFence(device, createInfo, allocator, outFence);
    };

    gfxstream::base::BumpPool destroyPool;
    gfxstream::base::BumpPool resetPool;
    std::future<VkResult> waitFuture;
    std::future<void> destroyFuture;
    std::future<VkResult> resetFuture;
    // Declared after the futures, so that it runs before they join their threads: nothing may
    // stay blocked in a replaced driver entry when the test returns early.
    DeviceLostTestScopeExit openGates([&] {
        gates.allowWaitReturn.open();
        gates.releaseStateLock.open();
    });

    waitFuture = std::async(std::launch::async, [&] {
        return mState->waitForSyncFdFence(syncFdFence, 5'000'000'000ULL);
    });
    ASSERT_TRUE(gates.enteredWait.waitOpenFor(std::chrono::seconds(2)));

    // Destroy the device while the wait is in the driver. The destroy cannot finish before the
    // wait has returned.
    destroyFuture = std::async(std::launch::async, [&] {
        mState->on_vkDestroyDevice(&destroyPool, kInvalidSnapshotApiCallHandle, lost.boxedDevice,
                                   nullptr);
    });
    ASSERT_TRUE(gates.enteredWaitIdle.waitOpenFor(std::chrono::seconds(2)));

    // Take the state lock, then let the driver report the lost device to the waiter.
    resetFuture = std::async(std::launch::async, [&] {
        return mState->on_vkResetFences(&resetPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                        &holderFence);
    });
    ASSERT_TRUE(gates.holdingStateLock.waitOpenFor(std::chrono::seconds(2)));
    gates.allowWaitReturn.open();

    // The waiter needs the state lock to mark the device lost. Until it has done so, the device
    // must stay in the driver, so that its handle cannot be recycled yet.
    EXPECT_FALSE(gates.deviceDestroyed.waitOpenFor(std::chrono::milliseconds(150)));

    gates.releaseStateLock.open();
    ASSERT_EQ(std::future_status::ready, resetFuture.wait_for(std::chrono::seconds(2)));
    EXPECT_EQ(VK_SUCCESS, resetFuture.get());
    ASSERT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::seconds(2)));
    destroyFuture.get();
    ASSERT_EQ(std::future_status::ready, waitFuture.wait_for(std::chrono::seconds(2)));
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, waitFuture.get());
    EXPECT_TRUE(gates.deviceDestroyed.waitOpenFor(std::chrono::milliseconds(0)));

    // A device created afterwards, which the driver may give the handle of the lost one, is not
    // lost: the status of its fence comes from the driver.
    DeviceLostTestDevice fresh = createDeviceLostTestDevice(mState, &mPool, mBoxedPhysDev);
    ASSERT_NE(VK_NULL_HANDLE, fresh.boxedDevice);
    VkFence boxedFreshFence = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              createDeviceLostTestFence(mState, &mPool, fresh.boxedDevice, /*exportSyncFd=*/false,
                                        /*signaled=*/false, &boxedFreshFence));
    const VkFence freshFence = unbox_VkFence(Boxed<VkFence>(boxedFreshFence));
    EXPECT_EQ(VK_NOT_READY, mState->on_vkGetFenceStatus(&mPool, kInvalidSnapshotApiCallHandle,
                                                        fresh.boxedDevice, freshFence));
    mState->on_vkDestroyFence(&mPool, kInvalidSnapshotApiCallHandle, fresh.boxedDevice, freshFence,
                              nullptr);
    delete_VkFence(Boxed<VkFence>(boxedFreshFence));
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, fresh.boxedDevice, nullptr);

    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

class VkDecoderGlobalStateSnapshotImageFlagsTest : public VkDecoderGlobalStateTest {
   protected:
    static constexpr VkImageUsageFlags kTransferUsage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    void initState(bool enableSnapshots, bool enableEtc2Emulation = false) {
        mVk = vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(mVk, nullptr);

        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VulkanBatchedDescriptorSetUpdate.setEnabled(true);
        features.VulkanSnapshots.setEnabled(enableSnapshots);
        features.VulkanEtc2Emulation.setEnabled(enableEtc2Emulation);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        mVkEmu = VkEmulation::create(mVk, &mGlobalState, features);
        ASSERT_NE(mVkEmu, nullptr);

        VkDecoderGlobalState::initialize(mVkEmu.get());
        mState = VkDecoderGlobalState::get();
        ASSERT_NE(mState, nullptr);

        mThreadInfo = std::make_unique<RenderThreadInfoVk>();
        mThreadInfo->ctx_id = 1;
    }

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        sLastCreatedUsage = 0;
        sLastCreatedStencilUsage = 0;
        sLastMemReqUsage = 0;
        sLastMemReqStencilUsage = 0;
        sFormatProps1Calls = 0;
        sFormatProps2Calls = 0;
        sFormatProps2KhrCalls = 0;
        sAllowTransferUsage = true;
        sTransferUnsupportedDrmModifier.reset();
        sFormatProps = {
            .maxExtent = {4096, 4096, 256},
            .maxMipLevels = 12,
            .maxArrayLayers = 256,
            .sampleCounts = VK_SAMPLE_COUNT_1_BIT,
            .maxResourceSize = 1ULL << 30,
        };
        sExternalFeatures =
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
        sCompatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        sObservedExternalHandleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
        sObservedFormatListViewCount = 0;
        sObservedDrmModifier = 0;
        sObservedStencilUsage = 0;
        sNextImageId = 0xe100'0000ULL;

        initState(/*enableSnapshots=*/true);
    }

    void TearDown() override {
        VkDecoderGlobalStateTest::TearDown();
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    void createSnapshotRig(uint32_t apiVersion, const std::vector<std::string>& exts,
                           bool forceDisableEtc2Feature = false) {
        struct ScopedEnumVersionOverride {
            VulkanDispatch* vk = nullptr;
            PFN_vkEnumerateInstanceVersion saved = nullptr;
            ScopedEnumVersionOverride(VulkanDispatch* dispatch, bool disable)
                : vk(disable ? dispatch : nullptr),
                  saved(vk ? vk->vkEnumerateInstanceVersion : nullptr) {
                if (vk) {
                    vk->vkEnumerateInstanceVersion = nullptr;
                }
            }
            ~ScopedEnumVersionOverride() {
                if (vk) {
                    vk->vkEnumerateInstanceVersion = saved;
                }
            }
        };

        std::vector<const char*> extPtrs;
        extPtrs.reserve(exts.size());
        for (const std::string& ext : exts) {
            extPtrs.push_back(ext.c_str());
        }
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "VkDecoderGlobalStateSnapshotImageFlagsTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = apiVersion,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
            .enabledExtensionCount = static_cast<uint32_t>(extPtrs.size()),
            .ppEnabledExtensionNames = extPtrs.empty() ? nullptr : extPtrs.data(),
        };
        {
            ScopedEnumVersionOverride overrideEnumVersion(mVk, apiVersion < VK_API_VERSION_1_1);
            ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                              &instanceCi, nullptr,
                                                              &mBoxedInstance));
        }
        ASSERT_NE(VK_NULL_HANDLE, mBoxedInstance);

        VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
        ASSERT_NE(instanceVk, nullptr);
        if (apiVersion < VK_API_VERSION_1_1) {
            // Strict Vulkan 1.0 loaders (such as MoltenVK) return nullptr from
            // vkGetInstanceProcAddr for Vulkan 1.1 core physical-device entry points.
            instanceVk->vkGetPhysicalDeviceFeatures2 = nullptr;
            instanceVk->vkGetPhysicalDeviceProperties2 = nullptr;
            instanceVk->vkGetPhysicalDeviceImageFormatProperties2 = nullptr;
            instanceVk->vkGetPhysicalDeviceExternalFenceProperties = nullptr;
            instanceVk->vkGetPhysicalDeviceExternalSemaphoreProperties = nullptr;
        }

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
        ASSERT_NE(VK_NULL_HANDLE, mBoxedPhysDev);

        if (forceDisableEtc2Feature) {
            static PFN_vkGetPhysicalDeviceFeatures sRealGetPhysDevFeatures = nullptr;
            sRealGetPhysDevFeatures = instanceVk->vkGetPhysicalDeviceFeatures;
            instanceVk->vkGetPhysicalDeviceFeatures = [](VkPhysicalDevice pd,
                                                         VkPhysicalDeviceFeatures* pFeatures) {
                if (sRealGetPhysDevFeatures) {
                    sRealGetPhysDevFeatures(pd, pFeatures);
                } else {
                    *pFeatures = {};
                }
                pFeatures->textureCompressionETC2 = VK_FALSE;
            };
        }

        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                            &deviceCi, nullptr, &mBoxedDevice));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedDevice);

        instanceVk->vkGetPhysicalDeviceImageFormatProperties =
            [](VkPhysicalDevice, VkFormat, VkImageType, VkImageTiling, VkImageUsageFlags usage,
               VkImageCreateFlags, VkImageFormatProperties* pProps) -> VkResult {
            ++sFormatProps1Calls;
            if (!sAllowTransferUsage && (usage & kTransferUsage) != 0) {
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
            *pProps = sFormatProps;
            return VK_SUCCESS;
        };
        instanceVk->vkGetPhysicalDeviceImageFormatProperties2 = &onGetImageFormatProperties2;
        instanceVk->vkGetPhysicalDeviceImageFormatProperties2KHR = &onGetImageFormatProperties2Khr;

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        // Device dispatch intentionally leaves physical-device entry points null, matching
        // vkGetDeviceProcAddr behavior per the Vulkan specification.
        deviceVk->vkGetPhysicalDeviceImageFormatProperties = nullptr;
        deviceVk->vkGetPhysicalDeviceImageFormatProperties2 = nullptr;
        deviceVk->vkGetPhysicalDeviceImageFormatProperties2KHR = nullptr;
        deviceVk->vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
                                     const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
            sLastCreatedUsage = pCreateInfo->usage;
            sLastCreatedStencilUsage = getStencilUsage(pCreateInfo);
            *pImage = reinterpret_cast<VkImage>(sNextImageId++);
            return VK_SUCCESS;
        };
        deviceVk->vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};
        deviceVk->vkGetDeviceImageMemoryRequirements =
            [](VkDevice, const VkDeviceImageMemoryRequirements* pInfo,
               VkMemoryRequirements2* pMemoryRequirements) {
                sLastMemReqUsage = pInfo->pCreateInfo->usage;
                sLastMemReqStencilUsage = getStencilUsage(pInfo->pCreateInfo);
                pMemoryRequirements->memoryRequirements.size =
                    (pInfo->pCreateInfo->usage & kTransferUsage) == kTransferUsage ? 8192 : 4096;
                pMemoryRequirements->memoryRequirements.alignment = 256;
                pMemoryRequirements->memoryRequirements.memoryTypeBits = 0x1;
            };
    }

    VkDevice registerRig(uint32_t apiVersion = VK_API_VERSION_1_1,
                         std::vector<std::string> exts = {},
                         bool forceDisableEtc2Feature = false) {
        createSnapshotRig(apiVersion, exts, forceDisableEtc2Feature);
        return mBoxedDevice;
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

    static VkImageUsageFlags getStencilUsage(const VkImageCreateInfo* pCreateInfo) {
        const auto* stencilUsageCi = vk_find_struct<VkImageStencilUsageCreateInfo>(pCreateInfo);
        return stencilUsageCi ? stencilUsageCi->stencilUsage : 0;
    }

    static VkResult handleImageFormatProperties2(const VkPhysicalDeviceImageFormatInfo2* pInfo,
                                                 VkImageFormatProperties2* pProps) {
        std::optional<uint64_t> drmModifier;
        for (const auto* node = reinterpret_cast<const VkBaseInStructure*>(pInfo->pNext); node;
             node = node->pNext) {
            // VkExternalMemoryImageCreateInfo is only valid on VkImageCreateInfo, never on
            // VkPhysicalDeviceImageFormatInfo2.
            EXPECT_NE(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, node->sType);
            if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO) {
                sObservedExternalHandleType =
                    reinterpret_cast<const VkPhysicalDeviceExternalImageFormatInfo*>(node)
                        ->handleType;
            } else if (node->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
                sObservedFormatListViewCount =
                    reinterpret_cast<const VkImageFormatListCreateInfo*>(node)->viewFormatCount;
            } else if (node->sType ==
                       VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT) {
                drmModifier =
                    reinterpret_cast<const VkPhysicalDeviceImageDrmFormatModifierInfoEXT*>(node)
                        ->drmFormatModifier;
                sObservedDrmModifier = *drmModifier;
            } else if (node->sType == VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO) {
                sObservedStencilUsage =
                    reinterpret_cast<const VkImageStencilUsageCreateInfo*>(node)->stencilUsage;
            }
        }
        const bool rejectTransferUsage =
            !sAllowTransferUsage ||
            (drmModifier.has_value() && drmModifier == sTransferUnsupportedDrmModifier);
        if (rejectTransferUsage && (pInfo->usage & kTransferUsage) != 0) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        pProps->imageFormatProperties = sFormatProps;
        if (auto* extProps = vk_find_struct<VkExternalImageFormatProperties>(pProps)) {
            extProps->externalMemoryProperties.externalMemoryFeatures = sExternalFeatures;
            extProps->externalMemoryProperties.compatibleHandleTypes = sCompatibleHandleTypes;
        }
        return VK_SUCCESS;
    }

    static VkResult onGetImageFormatProperties2(VkPhysicalDevice,
                                                const VkPhysicalDeviceImageFormatInfo2* pInfo,
                                                VkImageFormatProperties2* pProps) {
        ++sFormatProps2Calls;
        return handleImageFormatProperties2(pInfo, pProps);
    }

    static VkResult onGetImageFormatProperties2Khr(VkPhysicalDevice,
                                                   const VkPhysicalDeviceImageFormatInfo2* pInfo,
                                                   VkImageFormatProperties2* pProps) {
        ++sFormatProps2KhrCalls;
        return handleImageFormatProperties2(pInfo, pProps);
    }

    RecordingGlobalState mGlobalState;
    uint64_t mBaselineHandles = 0;

    static inline VkImageUsageFlags sLastCreatedUsage = 0;
    static inline VkImageUsageFlags sLastCreatedStencilUsage = 0;
    static inline VkImageUsageFlags sLastMemReqUsage = 0;
    static inline VkImageUsageFlags sLastMemReqStencilUsage = 0;
    static inline int sFormatProps1Calls = 0;
    static inline int sFormatProps2Calls = 0;
    static inline int sFormatProps2KhrCalls = 0;
    static inline bool sAllowTransferUsage = true;
    static inline std::optional<uint64_t> sTransferUnsupportedDrmModifier;
    static inline VkImageFormatProperties sFormatProps = {};
    static inline VkExternalMemoryFeatureFlags sExternalFeatures = 0;
    static inline VkExternalMemoryHandleTypeFlags sCompatibleHandleTypes = 0;
    static inline VkExternalMemoryHandleTypeFlagBits sObservedExternalHandleType =
        static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    static inline uint32_t sObservedFormatListViewCount = 0;
    static inline uint64_t sObservedDrmModifier = 0;
    static inline VkImageUsageFlags sObservedStencilUsage = 0;
    static inline uint64_t sNextImageId = 0xe100'0000ULL;
};

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       UsesInstanceDispatchAndAddsTransferFlagsWhenSupported) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);
    ASSERT_EQ(nullptr,
              dispatch_VkDevice(Boxed<VkDevice>(boxedDevice))
                  ->vkGetPhysicalDeviceImageFormatProperties);

    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                   VK_IMAGE_USAGE_SAMPLED_BIT);
    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage));
    EXPECT_EQ(1, sFormatProps1Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage,
              sLastCreatedUsage);

    // If transfer usage only supports 1x samples, 4x MSAA images must keep their original usage.
    VkImageCreateInfo msaaCi = ci;
    msaaCi.samples = VK_SAMPLE_COUNT_4_BIT;
    VkImage boxedMsaaImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &msaaCi, nullptr, &boxedMsaaImage));
    EXPECT_EQ(2, sFormatProps1Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);

    sAllowTransferUsage = false;
    VkImage boxedImageUnsupported = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice, &ci,
                                       nullptr, &boxedImageUnsupported));
    EXPECT_EQ(3, sFormatProps1Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       SkipsRedundantFormatQueryWhenTransferFlagsAlreadySet) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);
    VkImageCreateInfo ci =
        makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage);

    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(0, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       QueriesExternalImageFormatProperties2WhenExternalMemoryPresent) {
    VkDevice boxedDevice = registerRig(VK_API_VERSION_1_1);
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    VkExternalMemoryImageCreateInfo extMemCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    ci.pNext = &extMemCi;

    // Driver reports format unsupported for transfer usage with this external handle type.
    sAllowTransferUsage = false;
    VkImage boxedImage1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage1));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(1, sFormatProps2Calls);
    EXPECT_EQ(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, sObservedExternalHandleType);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);

    // Driver returns VK_SUCCESS, but externalMemoryFeatures == 0 (handle type not usable with
    // transfer usage).
    sAllowTransferUsage = true;
    sExternalFeatures = 0;
    VkImage boxedImage2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage2));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(2, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);

    // Driver reports external handle type is importable/exportable and compatible with transfer
    // usage.
    sExternalFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    sCompatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImage boxedImage3 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage3));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(3, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       UsesImageFormatProperties2KHRAndForwardsCompatiblePNextStructs) {
    VkDevice boxedDevice =
        registerRig(VK_API_VERSION_1_0, {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME});
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    const VkFormat viewFormats[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    VkExternalMemoryImageCreateInfo extMemCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkImageFormatListCreateInfo formatListCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = &extMemCi,
        .viewFormatCount = 2,
        .pViewFormats = viewFormats,
    };
    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ci.pNext = &formatListCi;

    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(0, sFormatProps2Calls);
    EXPECT_EQ(1, sFormatProps2KhrCalls);
    EXPECT_EQ(2u, sObservedFormatListViewCount);
    EXPECT_EQ(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, sObservedExternalHandleType);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);
    // Original guest pNext chain must remain intact.
    EXPECT_EQ(&extMemCi, formatListCi.pNext);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       MirrorsTransferUsageAdjustmentInGetDeviceImageMemoryRequirements) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    VkDeviceImageMemoryRequirements reqInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
        .pNext = nullptr,
        .pCreateInfo = &ci,
        .planeAspect = VK_IMAGE_ASPECT_NONE,
    };
    VkMemoryRequirements2 memReqs = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
    };

    mState->on_vkGetDeviceImageMemoryRequirements(&mPool, kInvalidSnapshotApiCallHandle,
                                                  boxedDevice, &reqInfo, &memReqs);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastMemReqUsage);
    EXPECT_EQ(8192u, memReqs.memoryRequirements.size);

    // When driver rejects transfer usage, memory requirements query uses original usage too.
    sAllowTransferUsage = false;
    mState->on_vkGetDeviceImageMemoryRequirements(&mPool, kInvalidSnapshotApiCallHandle,
                                                  boxedDevice, &reqInfo, &memReqs);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastMemReqUsage);
    EXPECT_EQ(4096u, memReqs.memoryRequirements.size);

    // When snapshots are disabled, no transfer flags are added.
    VkDecoderGlobalStateTest::TearDown();
    mState = nullptr;
    mBoxedPhysDev = VK_NULL_HANDLE;
    sAllowTransferUsage = true;
    ASSERT_NO_FATAL_FAILURE(initState(/*enableSnapshots=*/false));
    boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);
    mState->on_vkGetDeviceImageMemoryRequirements(&mPool, kInvalidSnapshotApiCallHandle,
                                                  boxedDevice, &reqInfo, &memReqs);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastMemReqUsage);
    EXPECT_EQ(4096u, memReqs.memoryRequirements.size);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       HandlesDrmFormatModifiersAndSkipsUnrecognizedPNextStructs) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    constexpr uint64_t kModifier = 0x0100000000000001ULL;
    VkImageDrmFormatModifierListCreateInfoEXT drmListCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .pNext = nullptr,
        .drmFormatModifierCount = 1,
        .pDrmFormatModifiers = &kModifier,
    };
    VkImageCreateInfo drmCi = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    drmCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    drmCi.pNext = &drmListCi;

    VkImage boxedDrmImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &drmCi, nullptr, &boxedDrmImage));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(1, sFormatProps2Calls);
    EXPECT_EQ(kModifier, sObservedDrmModifier);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);

    // Unrecognized VkImageCreateInfo-only structs (e.g. VkImageSwapchainCreateInfoKHR) fall back
    // conservatively without querying or mutating usage.
    VkImageSwapchainCreateInfoKHR swapchainCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR,
        .pNext = nullptr,
        .swapchain = VK_NULL_HANDLE,
    };
    VkImageCreateInfo swapImgCi = makeBaseImageCreateInfo(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    swapImgCi.pNext = &swapchainCi;

    VkImage boxedSwapImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                       &swapImgCi, nullptr, &boxedSwapImage));
    EXPECT_EQ(0, sFormatProps1Calls);
    EXPECT_EQ(1, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest, AddsTransferFlagsToSeparateStencilUsage) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    constexpr VkImageUsageFlags kDepthStencilUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    VkImageStencilUsageCreateInfo stencilUsageCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .stencilUsage = kDepthStencilUsage,
    };
    VkImageCreateInfo ci = makeBaseImageCreateInfo(kDepthStencilUsage);
    ci.format = VK_FORMAT_D24_UNORM_S8_UINT;
    ci.pNext = &stencilUsageCi;

    VkImage boxedImage1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage1));
    EXPECT_EQ(1, sFormatProps2Calls);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sObservedStencilUsage);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastCreatedUsage);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastCreatedStencilUsage);
    // Original guest pNext chain must remain intact.
    EXPECT_EQ(kDepthStencilUsage, stencilUsageCi.stencilUsage);

    VkDeviceImageMemoryRequirements reqInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
        .pNext = nullptr,
        .pCreateInfo = &ci,
        .planeAspect = VK_IMAGE_ASPECT_NONE,
    };
    VkMemoryRequirements2 memReqs = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
    };
    mState->on_vkGetDeviceImageMemoryRequirements(&mPool, kInvalidSnapshotApiCallHandle,
                                                  boxedDevice, &reqInfo, &memReqs);
    EXPECT_EQ(2, sFormatProps2Calls);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastMemReqUsage);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastMemReqStencilUsage);

    // The stencil usage still needs the transfer flags when only the depth usage has them.
    ci.usage = kDepthStencilUsage | kTransferUsage;
    VkImage boxedImage2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage2));
    EXPECT_EQ(3, sFormatProps2Calls);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastCreatedUsage);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastCreatedStencilUsage);

    // No driver query is needed once all aspects already request the transfer flags.
    stencilUsageCi.stencilUsage = kDepthStencilUsage | kTransferUsage;
    VkImage boxedImage3 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage3));
    EXPECT_EQ(3, sFormatProps2Calls);
    EXPECT_EQ(kDepthStencilUsage | kTransferUsage, sLastCreatedStencilUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest, SkipsSparseImagesRequestedWithCreateFlags2) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    VkImageCreateFlags2CreateInfoKHR flags2Ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_FLAGS_2_CREATE_INFO_KHR,
        .pNext = nullptr,
        .flags = VK_IMAGE_CREATE_2_SPARSE_BINDING_BIT_KHR,
    };
    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    ci.pNext = &flags2Ci;

    VkImage boxedSparseImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice, &ci,
                                       nullptr, &boxedSparseImage));
    EXPECT_EQ(0, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);

    // Non-sparse 64-bit create flags do not prevent adding the transfer flags.
    flags2Ci.flags = VK_IMAGE_CREATE_2_MUTABLE_FORMAT_BIT_KHR;
    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage));
    EXPECT_EQ(1, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       RequiresAllListedDrmFormatModifiersToSupportTransferFlags) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    const uint64_t modifiers[2] = {0x0100000000000001ULL, 0x0100000000000002ULL};
    VkImageDrmFormatModifierListCreateInfoEXT drmListCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .pNext = nullptr,
        .drmFormatModifierCount = 2,
        .pDrmFormatModifiers = modifiers,
    };
    VkImageCreateInfo ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT);
    ci.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ci.pNext = &drmListCi;

    // The driver may select any listed modifier, so a single modifier without transfer support
    // keeps the original usage.
    sTransferUnsupportedDrmModifier = modifiers[1];
    VkImage boxedImage1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage1));
    EXPECT_EQ(2, sFormatProps2Calls);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT, sLastCreatedUsage);

    sTransferUnsupportedDrmModifier.reset();
    VkImage boxedImage2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &boxedImage2));
    EXPECT_EQ(4, sFormatProps2Calls);
    EXPECT_EQ(modifiers[1], sObservedDrmModifier);
    EXPECT_EQ(VK_IMAGE_USAGE_SAMPLED_BIT | kTransferUsage, sLastCreatedUsage);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       ShadowImageBindReplacesOptimalWithLinearWhenSnapshotsEnabled) {
    VkDevice boxedDevice = registerRig();
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    constexpr uint32_t kCbHandle = 4101;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                            /*vulkanOnly=*/false,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, /*mipLevels=*/1));
    struct CbCleanup {
        VkEmulation* emu;
        uint32_t handle;
        ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
    } cbCleanup{mVkEmu.get(), kCbHandle};

    auto cbInfoOpt = mVkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfoOpt.has_value());

    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    ASSERT_NE(instanceVk, nullptr);
    instanceVk->vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat,
                                                         VkFormatProperties* pFormatProperties) {
        *pFormatProperties = {};
        pFormatProperties->linearTilingFeatures =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    };

    static VkImageUsageFlags sLastLinearCreatedUsage = 0;
    static VkImageUsageFlags sDisallowedLinearUsage = 0;
    static std::unordered_set<VkImage> sLinearImages;
    static std::unordered_set<VkImage> sDestroyedImages;
    static VkImage sBoundImage = VK_NULL_HANDLE;
    static uint64_t sNextMemId = 0xe200'0000ULL;
    static uint32_t sCbMemTypeIndex = 0;
    static VkDeviceSize sCbMemSize = 4096;
    static int sAllocCount = 0;
    alignas(64) static uint8_t sDummyMapBuf[65536] = {};

    sLastLinearCreatedUsage = 0;
    sDisallowedLinearUsage = kTransferUsage;
    sLinearImages.clear();
    sDestroyedImages.clear();
    sBoundImage = VK_NULL_HANDLE;
    sNextMemId = 0xe200'0000ULL;
    sCbMemTypeIndex = cbInfoOpt->memory.typeIndex;
    sCbMemSize = std::min<VkDeviceSize>(cbInfoOpt->memory.size, 4096);
    sAllocCount = 0;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
    deviceVk->vkGetImageMemoryRequirements2 = nullptr;
    deviceVk->vkGetImageMemoryRequirements2KHR = nullptr;
    deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocateInfo,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
#if !defined(_WIN32)
        if (const auto* importFd = vk_find_struct<VkImportMemoryFdInfoKHR>(pAllocateInfo);
            importFd && importFd->fd >= 0) {
            close(importFd->fd);
        }
#endif
        ++sAllocCount;
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextMemId++);
        return VK_SUCCESS;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                               VkMemoryMapFlags, void** ppData) -> VkResult {
        *ppData = sDummyMapBuf;
        return VK_SUCCESS;
    };
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    deviceVk->vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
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
        if (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR) {
            sLinearImages.insert(*pImage);
        }
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) {
        sDestroyedImages.insert(image);
    };
    deviceVk->vkGetImageMemoryRequirements = [](VkDevice, VkImage image,
                                                VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = sCbMemSize;
        pMemoryRequirements->alignment = 256;
        // Force needsShadowImageBindLocked() to trigger for optimal images even on drivers whose
        // ColorBuffer wasn't linearly tiled, while allowing linear replacement images to bind.
        pMemoryRequirements->memoryTypeBits =
            sLinearImages.count(image) ? 0xFFFFFFFFu : ~(1u << sCbMemTypeIndex);
    };
    deviceVk->vkBindImageMemory = [](VkDevice, VkImage image, VkDeviceMemory,
                                     VkDeviceSize) -> VkResult {
        sBoundImage = image;
        return VK_SUCCESS;
    };

    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = nullptr,
        .colorBuffer = kCbHandle,
    };
    VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = cbInfoOpt->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, &memAllocInfo, nullptr,
                                                      &boxedMem));
    VkDeviceMemory unboxedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));
    const int allocsBeforeBind = sAllocCount;

    const VkImageUsageFlags guestUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageCreateInfo ci = makeBaseImageCreateInfo(guestUsage);
    VkImage rawBoxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ci, nullptr, &rawBoxedImage));
    EXPECT_EQ(guestUsage | kTransferUsage, sLastCreatedUsage);
    Boxed<VkImage> boxedImage(rawBoxedImage);
    VkImage originalUnboxedImage = unbox_VkImage(boxedImage);
    ASSERT_NE(VK_NULL_HANDLE, originalUnboxedImage);
    EXPECT_EQ(0u, sLinearImages.count(originalUnboxedImage));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDevice, originalUnboxedImage,
                                                       unboxedMem, /*memoryOffset=*/0));
    VkImage currentUnboxedImage = unbox_VkImage(boxedImage);
    EXPECT_NE(originalUnboxedImage, currentUnboxedImage);
    EXPECT_EQ(1u, sDestroyedImages.count(originalUnboxedImage));
    EXPECT_EQ(currentUnboxedImage, sBoundImage);
    EXPECT_EQ(boxedImage, unboxed_to_boxed_non_dispatchable_VkImage(currentUnboxedImage));
    EXPECT_EQ(1u, sLinearImages.count(currentUnboxedImage));
    EXPECT_EQ(guestUsage, sLastLinearCreatedUsage);
    // Linear replacement binds directly without allocating shadow optimal memory.
    EXPECT_EQ(allocsBeforeBind, sAllocCount);

    // Guest-requested TRANSFER_SRC_BIT must be preserved while snapshot-injected TRANSFER_DST_BIT
    // is omitted on the linear replacement image.
    sDisallowedLinearUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags guestUsageWithTransferSrc =
        guestUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageCreateInfo ciWithTransferSrc = makeBaseImageCreateInfo(guestUsageWithTransferSrc);
    VkImage rawBoxedImage2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &ciWithTransferSrc, nullptr,
                                                   &rawBoxedImage2));
    EXPECT_EQ(guestUsage | kTransferUsage, sLastCreatedUsage);
    Boxed<VkImage> boxedImage2(rawBoxedImage2);
    VkImage originalUnboxedImage2 = unbox_VkImage(boxedImage2);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDevice, originalUnboxedImage2,
                                                       unboxedMem, /*memoryOffset=*/0));
    VkImage currentUnboxedImage2 = unbox_VkImage(boxedImage2);
    EXPECT_NE(originalUnboxedImage2, currentUnboxedImage2);
    EXPECT_EQ(1u, sLinearImages.count(currentUnboxedImage2));
    EXPECT_EQ(guestUsageWithTransferSrc, sLastLinearCreatedUsage);
    EXPECT_EQ(allocsBeforeBind, sAllocCount);
}

TEST_F(VkDecoderGlobalStateSnapshotImageFlagsTest,
       ShadowImageBindSkipsLinearReplacementWhenCompressInfoOrAnbInfoPresent) {
    VkDecoderGlobalStateTest::TearDown();
    mState = nullptr;
    mBoxedPhysDev = VK_NULL_HANDLE;
    ASSERT_NO_FATAL_FAILURE(initState(/*enableSnapshots=*/true, /*enableEtc2Emulation=*/true));

    VkDevice boxedDevice =
        registerRig(VK_API_VERSION_1_1, {}, /*forceDisableEtc2Feature=*/true);
    ASSERT_NE(VK_NULL_HANDLE, boxedDevice);

    constexpr uint32_t kCbHandle = 4102;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                            /*vulkanOnly=*/false,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, /*mipLevels=*/1));
    struct CbCleanup {
        VkEmulation* emu;
        uint32_t handle;
        ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
    } cbCleanup{mVkEmu.get(), kCbHandle};

    auto cbInfoOpt = mVkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfoOpt.has_value());

    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    ASSERT_NE(instanceVk, nullptr);
    instanceVk->vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat,
                                                         VkFormatProperties* pFormatProperties) {
        *pFormatProperties = {};
        pFormatProperties->linearTilingFeatures =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    };

    static uint64_t sNextAllocMemId = 0xe300'0000ULL;
    static uint64_t sNextBufId = 0xe310'0000ULL;
    static VkDeviceSize sCbMemSize = 4096;
    static std::unordered_map<VkImage, int> sDestroyCounts;
    static int sLinearCreateCalls = 0;
    alignas(64) static uint8_t sDummyMapBuf[65536] = {};

    sNextAllocMemId = 0xe300'0000ULL;
    sNextBufId = 0xe310'0000ULL;
    sCbMemSize = cbInfoOpt->memory.size;
    sDestroyCounts.clear();
    sLinearCreateCalls = 0;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
    deviceVk->vkGetImageMemoryRequirements2 = nullptr;
    deviceVk->vkGetImageMemoryRequirements2KHR = nullptr;
    deviceVk->vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
        if (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR) {
            ++sLinearCreateCalls;
        }
        *pImage = reinterpret_cast<VkImage>(sNextImageId++);
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) {
        ++sDestroyCounts[image];
    };
    deviceVk->vkGetImageMemoryRequirements = [](VkDevice, VkImage,
                                                VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = sCbMemSize;
        pMemoryRequirements->alignment = 256;
        pMemoryRequirements->memoryTypeBits = 0xFFFFFFFFu;
    };
    deviceVk->vkCreateBuffer = [](VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*,
                                  VkBuffer* pBuffer) -> VkResult {
        *pBuffer = reinterpret_cast<VkBuffer>(sNextBufId++);
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyBuffer = [](VkDevice, VkBuffer, const VkAllocationCallbacks*) {};
    deviceVk->vkGetBufferMemoryRequirements = [](VkDevice, VkBuffer,
                                                 VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = sCbMemSize;
        pMemoryRequirements->alignment = 256;
        pMemoryRequirements->memoryTypeBits = 0xFFFFFFFFu;
    };
    deviceVk->vkBindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) -> VkResult {
        return VK_SUCCESS;
    };
    deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocateInfo,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
#if !defined(_WIN32)
        if (const auto* importFd = vk_find_struct<VkImportMemoryFdInfoKHR>(pAllocateInfo);
            importFd && importFd->fd >= 0) {
            close(importFd->fd);
        }
#endif
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextAllocMemId++);
        return VK_SUCCESS;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                               VkMemoryMapFlags, void** ppData) -> VkResult {
        *ppData = sDummyMapBuf;
        return VK_SUCCESS;
    };
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    deviceVk->vkBindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult {
        return VK_SUCCESS;
    };

    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = nullptr,
        .colorBuffer = kCbHandle,
    };
    VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = cbInfoOpt->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, &memAllocInfo, nullptr,
                                                      &boxedMem));
    VkDeviceMemory unboxedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));

    // 1. Image owning CompressedImageInfo must be excluded from shadow-image bind and must never
    // have its output image destroyed or replaced with a linear image.
    VkImageCreateInfo etc2Ci = makeBaseImageCreateInfo(VK_IMAGE_USAGE_SAMPLED_BIT |
                                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    etc2Ci.format = VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
    VkImage rawCompressedBoxed = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &etc2Ci, nullptr,
                                                   &rawCompressedBoxed));
    Boxed<VkImage> boxedCompressed(rawCompressedBoxed);
    const VkImage compressedOutputImage = unbox_VkImage(boxedCompressed);

    sLinearCreateCalls = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDevice, compressedOutputImage,
                                                       unboxedMem, /*memoryOffset=*/0));
    EXPECT_EQ(compressedOutputImage, unbox_VkImage(boxedCompressed));
    EXPECT_EQ(0, sDestroyCounts[compressedOutputImage]);
    EXPECT_EQ(0, sLinearCreateCalls);

    // 2. Image owning AndroidNativeBufferInfo must also be excluded from shadow-image bind and
    // linear replacement.
    uint32_t anbCbHandle = kCbHandle;
    VkNativeBufferANDROID nativeBufferInfo = {
        .sType = VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID,
        .pNext = nullptr,
        .handle = &anbCbHandle,
        .stride = 64,
        .format = 1,  // HAL_PIXEL_FORMAT_RGBA_8888
        .usage = 0,
    };
    VkImageCreateInfo anbCi =
        makeBaseImageCreateInfo(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    anbCi.pNext = &nativeBufferInfo;
    VkImage rawAnbBoxed = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   boxedDevice, &anbCi, nullptr, &rawAnbBoxed));
    Boxed<VkImage> boxedAnb(rawAnbBoxed);
    const VkImage anbImage = unbox_VkImage(boxedAnb);

    sLinearCreateCalls = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDevice, anbImage, unboxedMem,
                                                       /*memoryOffset=*/0));
    EXPECT_EQ(anbImage, unbox_VkImage(boxedAnb));
    EXPECT_EQ(0, sDestroyCounts[anbImage]);
    EXPECT_EQ(0, sLinearCreateCalls);
}

class VkDecoderGlobalStateSyncFdFenceTest : public VkDecoderGlobalStateTest {
   protected:
    static constexpr uint64_t kWaitTimeoutNs = 1000ULL * 1000ULL * 1000ULL;

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        VkDecoderGlobalStateTest::SetUp();
        createInstanceAndDevice();
        mUnboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sNextFence = 0xf100'0000ULL;
            sNextSemaphore = 0xf200'0000ULL;
            sSignaledFences.clear();
            sWaitedFences.clear();
            sDestroyedFences.clear();
            sStatusQueriesOnDestroyedFences.clear();
            sDestroyedSemaphores.clear();
            sDestroyedDevices.clear();
            sFakeWaitHook = nullptr;
            sFakeGetFenceStatusHook = nullptr;
            sRealDestroyDevice =
                deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;
        }

        deviceVk->vkDestroyDevice = &fakeDestroyDevice;
        deviceVk->vkCreateFence = &fakeCreateFence;
        deviceVk->vkDestroyFence = &fakeDestroyFence;
        deviceVk->vkResetFences = &fakeResetFences;
        deviceVk->vkGetFenceStatus = &fakeGetFenceStatus;
        deviceVk->vkWaitForFences = &fakeWaitForFences;
        deviceVk->vkCreateSemaphore = &fakeCreateSemaphore;
        deviceVk->vkDestroySemaphore = &fakeDestroySemaphore;
        deviceVk->vkQueueSubmit = &fakeQueueSubmit;
    }

    void TearDown() override {
        VkDecoderGlobalStateTest::TearDown();
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sRealDestroyDevice = nullptr;
        }
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    Boxed<VkFence> createFence(bool exportable, bool signaled) {
        VkExportFenceCreateInfo exportInfo = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkFenceCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = exportable ? &exportInfo : nullptr,
            .flags = signaled ? VK_FENCE_CREATE_SIGNALED_BIT : 0u,
        };
        VkFence boxedFence = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &createInfo, nullptr,
                                                       &boxedFence));
        return Boxed<VkFence>(boxedFence);
    }

    // Runs only on_vkDestroyFence, leaving the boxed handle live until delete_VkFence() runs,
    // matching the window in OP_vkDestroyFence after mMutex is released.
    void destroyFenceWithoutDeletingBoxedHandle(Boxed<VkFence> boxedFence) {
        mState->on_vkDestroyFence(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                  try_unbox_VkFence(boxedFence), nullptr);
    }

    // Like the decoder, deletes the boxed handle after the fence is destroyed.
    void destroyFence(Boxed<VkFence> boxedFence) {
        destroyFenceWithoutDeletingBoxedHandle(boxedFence);
        delete_VkFence(boxedFence);
    }

    void destroyDevice() {
        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;
    }

    void destroyInstance() {
        mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                     nullptr);
        mBoxedDevice = VK_NULL_HANDLE;
        mBoxedInstance = VK_NULL_HANDLE;
    }

    Boxed<VkSemaphore> createSemaphore() {
        VkSemaphoreCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        };
        VkSemaphore boxedSemaphore = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS,
                  mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               &createInfo, nullptr, &boxedSemaphore));
        return Boxed<VkSemaphore>(boxedSemaphore);
    }

    void destroySemaphore(Boxed<VkSemaphore> boxedSemaphore) {
        mState->on_vkDestroySemaphore(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                      unbox_VkSemaphore(boxedSemaphore), nullptr);
        delete_VkSemaphore(boxedSemaphore);
    }

    VkResult resetFence(Boxed<VkFence> boxedFence) {
        VkFence fence = unbox_VkFence(boxedFence);
        return mState->on_vkResetFences(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                        &fence);
    }

    void markFenceSubmitted(Boxed<VkFence> boxedFence) {
        VkFence fence = unbox_VkFence(boxedFence);
        signalFence(fence);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedQueue, 0, nullptr, fence));
    }

    VkDecoderGlobalState::SyncFdFence acquireSyncFdFence(Boxed<VkFence> boxedFence) {
        return mState->acquireSyncFdFence(boxedFence);
    }

    VkResult waitForSyncFdFence(const VkDecoderGlobalState::SyncFdFence& fence, uint64_t timeout) {
        return mState->waitForSyncFdFence(fence, timeout);
    }

    // Waits on another thread, to fail instead of hanging if the wait does not return.
    VkResult waitWithDeadline(const VkDecoderGlobalState::SyncFdFence& fence, uint64_t timeoutNs) {
        std::promise<VkResult> promise;
        std::future<VkResult> result = promise.get_future();
        std::thread waiter([&] { promise.set_value(waitForSyncFdFence(fence, timeoutNs)); });
        if (result.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
            GFXSTREAM_FATAL("waitForSyncFdFence() did not return.");
        }
        waiter.join();
        return result.get();
    }

    static void signalFence(VkFence fence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sSignaledFences.insert(fence);
    }

    static void setFakeWaitHook(std::function<VkResult(VkFence)> hook) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sFakeWaitHook = std::move(hook);
    }

    static void setFakeGetFenceStatusHook(std::function<VkResult(VkFence)> hook) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sFakeGetFenceStatusHook = std::move(hook);
    }

    static std::vector<VkFence> waitedFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sWaitedFences;
    }

    static std::vector<VkFence> destroyedFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sDestroyedFences;
    }

    static std::vector<VkFence> statusQueriesOnDestroyedFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sStatusQueriesOnDestroyedFences;
    }

    static std::vector<VkSemaphore> destroyedSemaphores() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sDestroyedSemaphores;
    }

    static std::vector<VkDevice> destroyedDevices() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sDestroyedDevices;
    }

    static void fakeDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
        PFN_vkDestroyDevice realDestroy = nullptr;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sDestroyedDevices.push_back(device);
            realDestroy = sRealDestroyDevice;
        }
        if (realDestroy) {
            realDestroy(device, pAllocator);
        }
    }

    static VkResult fakeCreateFence(VkDevice, const VkFenceCreateInfo* pCreateInfo,
                                    const VkAllocationCallbacks*, VkFence* pFence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        *pFence = reinterpret_cast<VkFence>(sNextFence++);
        if (pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT) {
            sSignaledFences.insert(*pFence);
        }
        return VK_SUCCESS;
    }

    static void fakeDestroyFence(VkDevice, VkFence fence, const VkAllocationCallbacks*) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sSignaledFences.erase(fence);
        sDestroyedFences.push_back(fence);
    }

    static VkResult fakeResetFences(VkDevice, uint32_t fenceCount, const VkFence* pFences) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        for (uint32_t i = 0; i < fenceCount; ++i) {
            sSignaledFences.erase(pFences[i]);
        }
        return VK_SUCCESS;
    }

    static VkResult fakeGetFenceStatus(VkDevice, VkFence fence) {
        std::function<VkResult(VkFence)> statusHook;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            if (std::find(sDestroyedFences.begin(), sDestroyedFences.end(), fence) !=
                sDestroyedFences.end()) {
                sStatusQueriesOnDestroyedFences.push_back(fence);
            }
            statusHook = sFakeGetFenceStatusHook;
            if (!statusHook) {
                return sSignaledFences.count(fence) ? VK_SUCCESS : VK_NOT_READY;
            }
        }
        return statusHook(fence);
    }

    static VkResult fakeCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*,
                                        const VkAllocationCallbacks*, VkSemaphore* pSemaphore) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        *pSemaphore = reinterpret_cast<VkSemaphore>(sNextSemaphore++);
        return VK_SUCCESS;
    }

    static void fakeDestroySemaphore(VkDevice, VkSemaphore semaphore,
                                     const VkAllocationCallbacks*) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sDestroyedSemaphores.push_back(semaphore);
    }

    static VkResult fakeWaitForFences(VkDevice, uint32_t fenceCount, const VkFence* pFences,
                                      VkBool32, uint64_t) {
        std::function<VkResult(VkFence)> waitHook;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            for (uint32_t i = 0; i < fenceCount; ++i) {
                sWaitedFences.push_back(pFences[i]);
            }
            waitHook = sFakeWaitHook;
        }
        if (waitHook && fenceCount > 0) {
            return waitHook(pFences[0]);
        }
        return VK_SUCCESS;
    }

    static VkResult fakeQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence) {
        return VK_SUCCESS;
    }

    uint64_t mBaselineHandles = 0;
    VkDevice mUnboxedDev = VK_NULL_HANDLE;

    static inline std::mutex sFakeMutex;
    static inline uint64_t sNextFence = 0xf100'0000ULL;
    static inline uint64_t sNextSemaphore = 0xf200'0000ULL;
    static inline std::unordered_set<VkFence> sSignaledFences;
    static inline std::vector<VkFence> sWaitedFences;
    static inline std::vector<VkFence> sDestroyedFences;
    static inline std::vector<VkFence> sStatusQueriesOnDestroyedFences;
    static inline std::vector<VkSemaphore> sDestroyedSemaphores;
    static inline std::vector<VkDevice> sDestroyedDevices;
    static inline std::function<VkResult(VkFence)> sFakeWaitHook;
    static inline std::function<VkResult(VkFence)> sFakeGetFenceStatusHook;
    static inline PFN_vkDestroyDevice sRealDestroyDevice = nullptr;
};

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, ExportedFenceIsNotRecycledUntilItsWaitsComplete) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence exportedFence = unbox_VkFence(boxedFence);

    // Exported twice before the guest destroys it, which puts it into the recycling pool.
    const auto syncFdFence1 = acquireSyncFdFence(boxedFence);
    const auto syncFdFence2 = acquireSyncFdFence(boxedFence);
    EXPECT_EQ(exportedFence, syncFdFence1.fence);
    EXPECT_EQ(exportedFence, syncFdFence2.fence);
    destroyFence(boxedFence);

    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/true);
    EXPECT_NE(exportedFence, unbox_VkFence(boxedFence2));

    EXPECT_EQ(VK_SUCCESS, waitWithDeadline(syncFdFence1, kWaitTimeoutNs));
    Boxed<VkFence> boxedFence3 = createFence(/*exportable=*/true, /*signaled=*/true);
    EXPECT_NE(exportedFence, unbox_VkFence(boxedFence3));

    EXPECT_EQ(VK_SUCCESS, waitWithDeadline(syncFdFence2, kWaitTimeoutNs));
    EXPECT_THAT(waitedFences(), ::testing::ElementsAre(exportedFence, exportedFence));

    Boxed<VkFence> boxedFence4 = createFence(/*exportable=*/true, /*signaled=*/true);
    EXPECT_EQ(exportedFence, unbox_VkFence(boxedFence4));

    destroyFence(boxedFence2);
    destroyFence(boxedFence3);
    destroyFence(boxedFence4);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, WaitUsesExportedFenceWhenGuestResetsIt) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    markFenceSubmitted(boxedFence);

    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    // Resetting an exportable fence points its boxed handle at a replacement fence, which is not
    // waitable until it is submitted.
    ASSERT_EQ(VK_SUCCESS, resetFence(boxedFence));
    ASSERT_NE(exportedFence, unbox_VkFence(boxedFence));
    signalFence(exportedFence);

    EXPECT_EQ(VK_SUCCESS, waitWithDeadline(syncFdFence, kWaitTimeoutNs));
    EXPECT_THAT(waitedFences(), ::testing::ElementsAre(exportedFence));

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, WaitForFenceThatIsNeverSubmittedTimesOut) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_NE(VK_NULL_HANDLE, syncFdFence.fence);

    EXPECT_EQ(VK_TIMEOUT, waitWithDeadline(syncFdFence, /*timeoutNs=*/10'000'000));
    EXPECT_THAT(waitedFences(), ::testing::IsEmpty());

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, WaitStartsWhenFenceIsSubmittedAfterExport) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_NE(VK_NULL_HANDLE, syncFdFence.fence);

    // The export can be processed before the submission that signals the fence.
    std::promise<VkResult> promise;
    std::future<VkResult> result = promise.get_future();
    std::thread waiter(
        [&] { promise.set_value(waitForSyncFdFence(syncFdFence, 30 * kWaitTimeoutNs)); });
    EXPECT_EQ(std::future_status::timeout, result.wait_for(std::chrono::milliseconds(50)));

    markFenceSubmitted(boxedFence);
    EXPECT_EQ(std::future_status::ready, result.wait_for(std::chrono::seconds(10)));
    waiter.join();
    EXPECT_EQ(VK_SUCCESS, result.get());
    EXPECT_THAT(waitedFences(), ::testing::ElementsAre(syncFdFence.fence));

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, FencesThatCannotBeResolvedAreNotWaitedOn) {
    auto syncFdFence = acquireSyncFdFence(Boxed<VkFence>());
    EXPECT_EQ(VK_NULL_HANDLE, syncFdFence.fence);
    EXPECT_EQ(VK_SUCCESS, waitForSyncFdFence(syncFdFence, kWaitTimeoutNs));

    Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/true);
    syncFdFence = acquireSyncFdFence(boxedFence);
    EXPECT_EQ(VK_NULL_HANDLE, syncFdFence.fence);
    EXPECT_EQ(VK_SUCCESS, waitForSyncFdFence(syncFdFence, kWaitTimeoutNs));
    destroyFence(boxedFence);

    // Destroyed by the guest before the export was processed.
    boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    destroyFence(boxedFence);
    syncFdFence = acquireSyncFdFence(boxedFence);
    EXPECT_EQ(VK_NULL_HANDLE, syncFdFence.fence);
    EXPECT_EQ(VK_SUCCESS, waitForSyncFdFence(syncFdFence, kWaitTimeoutNs));

    EXPECT_THAT(waitedFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, PendingWaitSkipsFenceOfDestroyedDevice) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);
    destroyFence(boxedFence);

    destroyDevice();
    EXPECT_THAT(destroyedFences(), ::testing::Contains(exportedFence));

    EXPECT_EQ(VK_SUCCESS, waitForSyncFdFence(syncFdFence, kWaitTimeoutNs));
    EXPECT_THAT(waitedFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, ConcurrentWaitsWhileGuestRecyclesFences) {
    constexpr int kIterations = 200;
    constexpr int kWaiterCount = 2;

    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<VkDecoderGlobalState::SyncFdFence> queue;
    bool exportsDone = false;

    // Exported host fences whose wait has not started yet. Their pins are held for longer than
    // this, so new guest fences must never get one of them.
    std::mutex queuedMutex;
    std::unordered_map<VkFence, int> queuedFences;
    std::atomic<int> recycledWhileQueued{0};
    std::atomic<int> failedWaits{0};

    std::atomic<bool> start{false};
    std::vector<std::thread> waiters;
    for (int i = 0; i < kWaiterCount; ++i) {
        waiters.emplace_back([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            while (true) {
                VkDecoderGlobalState::SyncFdFence syncFdFence;
                {
                    std::unique_lock<std::mutex> lock(queueMutex);
                    queueCv.wait(lock, [&] { return exportsDone || !queue.empty(); });
                    if (queue.empty()) {
                        return;
                    }
                    syncFdFence = queue.front();
                    queue.pop_front();
                }
                {
                    std::lock_guard<std::mutex> lock(queuedMutex);
                    if (--queuedFences[syncFdFence.fence] == 0) {
                        queuedFences.erase(syncFdFence.fence);
                    }
                }
                if (waitForSyncFdFence(syncFdFence, kWaitTimeoutNs) != VK_SUCCESS) {
                    ++failedWaits;
                }
            }
        });
    }

    start = true;
    for (int i = 0; i < kIterations; ++i) {
        Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
        {
            std::lock_guard<std::mutex> lock(queuedMutex);
            if (queuedFences.count(unbox_VkFence(boxedFence))) {
                ++recycledWhileQueued;
            }
        }

        const auto syncFdFence = acquireSyncFdFence(boxedFence);
        EXPECT_NE(VK_NULL_HANDLE, syncFdFence.fence);
        {
            std::lock_guard<std::mutex> lock(queuedMutex);
            ++queuedFences[syncFdFence.fence];
        }
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            queue.push_back(syncFdFence);
        }
        queueCv.notify_one();

        if (i % 2) {
            // Reset, then resubmitted and completed before being destroyed.
            EXPECT_EQ(VK_SUCCESS, resetFence(boxedFence));
            {
                std::lock_guard<std::mutex> lock(queuedMutex);
                if (queuedFences.count(unbox_VkFence(boxedFence))) {
                    ++recycledWhileQueued;
                }
            }
            markFenceSubmitted(boxedFence);
            signalFence(unbox_VkFence(boxedFence));
        }
        destroyFence(boxedFence);
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        exportsDone = true;
    }
    queueCv.notify_all();
    for (auto& waiter : waiters) {
        waiter.join();
    }

    EXPECT_EQ(0, recycledWhileQueued.load());
    EXPECT_EQ(0, failedWaits.load());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DestroyedFenceCannotBeAcquiredBeforeBoxedHandleIsDeleted) {
    Boxed<VkFence> boxedFence1 = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence hostFence = unbox_VkFence(boxedFence1);

    // OP_vkDestroyFence releases mMutex inside on_vkDestroyFence before calling delete_VkFence.
    destroyFenceWithoutDeletingBoxedHandle(boxedFence1);

    EXPECT_EQ(VK_NULL_HANDLE, acquireSyncFdFence(boxedFence1).fence);

    // Another thread can recycle hostFence for a new guest fence before boxedFence1 is deleted.
    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/true);
    EXPECT_EQ(hostFence, unbox_VkFence(boxedFence2));
    EXPECT_EQ(VK_NULL_HANDLE, acquireSyncFdFence(boxedFence1).fence);

    delete_VkFence(boxedFence1);
    EXPECT_EQ(boxedFence2, unboxed_to_boxed_non_dispatchable_VkFence(hostFence));

    const auto syncFdFence2 = acquireSyncFdFence(boxedFence2);
    EXPECT_EQ(hostFence, syncFdFence2.fence);
    EXPECT_EQ(VK_SUCCESS, waitWithDeadline(syncFdFence2, kWaitTimeoutNs));

    destroyFence(boxedFence2);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DeviceDestroyCancelsInFlightUnsubmittedFenceWait) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    std::promise<VkResult> promise;
    std::future<VkResult> result = promise.get_future();
    std::thread waiter(
        [&] { promise.set_value(waitForSyncFdFence(syncFdFence, 30 * kWaitTimeoutNs)); });
    EXPECT_EQ(std::future_status::timeout, result.wait_for(std::chrono::milliseconds(50)));

    destroyDevice();

    EXPECT_EQ(std::future_status::ready, result.wait_for(std::chrono::seconds(5)));
    waiter.join();
    EXPECT_EQ(VK_SUCCESS, result.get());
    EXPECT_THAT(waitedFences(), ::testing::IsEmpty());
    EXPECT_THAT(destroyedFences(), ::testing::Contains(exportedFence));
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DeviceDestroyDrainsInFlightDriverFenceWait) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    std::promise<void> enteredDriverWait;
    std::future<void> enteredDriverWaitFuture = enteredDriverWait.get_future();
    std::promise<void> allowDriverWaitToReturn;
    std::shared_future<void> allowDriverWaitFuture = allowDriverWaitToReturn.get_future().share();
    setFakeWaitHook([&](VkFence) {
        enteredDriverWait.set_value();
        allowDriverWaitFuture.wait();
        return VK_SUCCESS;
    });

    std::promise<VkResult> waitResultPromise;
    std::future<VkResult> waitResult = waitResultPromise.get_future();
    std::thread waiter(
        [&] { waitResultPromise.set_value(waitForSyncFdFence(syncFdFence, kWaitTimeoutNs)); });
    EXPECT_EQ(std::future_status::ready,
              enteredDriverWaitFuture.wait_for(std::chrono::seconds(5)));

    const VkDevice boxedDevice = mBoxedDevice;
    std::promise<void> destroyDonePromise;
    std::future<void> destroyDone = destroyDonePromise.get_future();
    std::thread destroyer([&] {
        destroyDevice();
        destroyDonePromise.set_value();
    });

    // While vkWaitForFences is in flight, neither the fence, device, nor dispatch may be destroyed.
    EXPECT_EQ(std::future_status::timeout, destroyDone.wait_for(std::chrono::milliseconds(50)));
    EXPECT_THAT(destroyedFences(), ::testing::IsEmpty());
    EXPECT_THAT(destroyedDevices(), ::testing::IsEmpty());
    EXPECT_NE(nullptr, dispatch_VkDevice(Boxed<VkDevice>(boxedDevice)));

    allowDriverWaitToReturn.set_value();

    EXPECT_EQ(std::future_status::ready, waitResult.wait_for(std::chrono::seconds(5)));
    EXPECT_EQ(std::future_status::ready, destroyDone.wait_for(std::chrono::seconds(5)));
    waiter.join();
    destroyer.join();

    EXPECT_EQ(VK_SUCCESS, waitResult.get());
    EXPECT_THAT(destroyedFences(), ::testing::Contains(exportedFence));
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DeviceDestroyCancelsStepPollingDriverFenceWait) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    markFenceSubmitted(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    std::atomic<bool> enteredDriverWait{false};
    setFakeWaitHook([&](VkFence) {
        enteredDriverWait = true;
        return VK_TIMEOUT;
    });

    std::promise<VkResult> waitResultPromise;
    std::future<VkResult> waitResult = waitResultPromise.get_future();
    std::thread waiter([&] {
        waitResultPromise.set_value(waitForSyncFdFence(syncFdFence, 30 * kWaitTimeoutNs));
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!enteredDriverWait.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_TRUE(enteredDriverWait.load());

    destroyDevice();

    EXPECT_EQ(std::future_status::ready, waitResult.wait_for(std::chrono::seconds(5)));
    waiter.join();
    EXPECT_EQ(VK_SUCCESS, waitResult.get());
    EXPECT_THAT(destroyedFences(), ::testing::Contains(exportedFence));
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, AcquireSyncFdFenceRejectsSemaphoreHandle) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence exportedFence = unbox_VkFence(boxedFence);

    // Positive control: the exportable fence is registered in mSyncFdFencePins and resolves.
    const auto validSyncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, validSyncFdFence.fence);
    EXPECT_EQ(VK_SUCCESS, waitWithDeadline(validSyncFdFence, kWaitTimeoutNs));

    // Mint a VkSemaphore sharing the exact same numeric host handle value as the still-pinned
    // VkFence (as can happen on index-based Vulkan drivers).
    Boxed<VkSemaphore> boxedSemaphore = new_boxed(reinterpret_cast<VkSemaphore>(exportedFence));
    EXPECT_EQ(boxedFence, unboxed_to_boxed(exportedFence));
    EXPECT_EQ(boxedSemaphore, unboxed_to_boxed(reinterpret_cast<VkSemaphore>(exportedFence)));

    // Passing the semaphore's raw boxed bits down the fence export path must be rejected by its
    // runtime type tag without acquiring a pin or queuing a wait.
    const auto wrongTypeSyncFdFence =
        acquireSyncFdFence(Boxed<VkFence>::fromRaw(boxedSemaphore.toRaw()));
    EXPECT_EQ(VK_NULL_HANDLE, wrongTypeSyncFdFence.fence);

    delete_boxed(boxedSemaphore);
    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, UnsubmittedFenceIsReusedAcrossRepeatedResets) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence fence1 = unbox_VkFence(boxedFence);

    // First reset swaps out fence1 (pool is empty) and pools it as idle unsignaled.
    ASSERT_EQ(VK_SUCCESS, resetFence(boxedFence));
    const VkFence fence2 = unbox_VkFence(boxedFence);
    EXPECT_NE(fence1, fence2);

    // Subsequent resets ping-pong between fence1 and fence2 without allocating new host fences.
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(VK_SUCCESS, resetFence(boxedFence));
        EXPECT_EQ((i % 2 == 0) ? fence1 : fence2, unbox_VkFence(boxedFence));
    }

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DestroyedUnsubmittedFenceReusedOnlyForUnsignaledCreate) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence unsubmittedFence = unbox_VkFence(boxedFence);
    destroyFence(boxedFence);

    // Signaled create cannot reuse an unsignaled fence.
    Boxed<VkFence> signaledFence = createFence(/*exportable=*/true, /*signaled=*/true);
    EXPECT_NE(unsubmittedFence, unbox_VkFence(signaledFence));

    // Unsignaled create reuses the pooled idle unsignaled fence.
    Boxed<VkFence> unsignaledFence = createFence(/*exportable=*/true, /*signaled=*/false);
    EXPECT_EQ(unsubmittedFence, unbox_VkFence(unsignaledFence));

    destroyFence(signaledFence);
    destroyFence(unsignaledFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, UnsubmittedFenceWithPendingWaitNotRecycledEarly) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    // Destroy while unsubmitted and pinned by an outstanding sync fd wait.
    destroyFence(boxedFence);

    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/false);
    EXPECT_NE(exportedFence, unbox_VkFence(boxedFence2));

    // Once the wait finishes (times out because never submitted), the fence can be reused.
    EXPECT_EQ(VK_TIMEOUT, waitWithDeadline(syncFdFence, /*timeoutNs=*/10'000'000));
    Boxed<VkFence> boxedFence3 = createFence(/*exportable=*/true, /*signaled=*/false);
    EXPECT_EQ(exportedFence, unbox_VkFence(boxedFence3));

    destroyFence(boxedFence2);
    destroyFence(boxedFence3);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest,
       AsyncQueueSubmitDeviceLostWakesBlockedWaiterAndShortCircuits) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence unboxedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(unboxedFence, syncFdFence.fence);

    static std::atomic<int> sSubmitCalls{0};
    static std::atomic<int> sWaitOrStatusCalls{0};
    sSubmitCalls.store(0);
    sWaitOrStatusCalls.store(0);

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        sSubmitCalls.fetch_add(1);
        return VK_ERROR_DEVICE_LOST;
    };
    deviceVk->vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                   uint64_t) -> VkResult {
        sWaitOrStatusCalls.fetch_add(1);
        return VK_TIMEOUT;
    };
    deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult {
        sWaitOrStatusCalls.fetch_add(1);
        return VK_NOT_READY;
    };
    deviceVk->vkQueueWaitIdle = [](VkQueue) -> VkResult {
        sWaitOrStatusCalls.fetch_add(1);
        return VK_SUCCESS;
    };
    deviceVk->vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo*, uint64_t) -> VkResult {
        sWaitOrStatusCalls.fetch_add(1);
        return VK_TIMEOUT;
    };
    deviceVk->vkSignalSemaphore = [](VkDevice, const VkSemaphoreSignalInfo*) -> VkResult {
        sWaitOrStatusCalls.fetch_add(1);
        return VK_SUCCESS;
    };

    // Block a waiter inside waitForSyncFdFence on an unsubmitted (kNotWaitable) fence before
    // the queue submission fails with VK_ERROR_DEVICE_LOST.
    std::promise<VkResult> waitPromise;
    std::future<VkResult> waitFuture = waitPromise.get_future();
    std::thread waiter(
        [&] { waitPromise.set_value(waitForSyncFdFence(syncFdFence, 5 * kWaitTimeoutNs)); });
    EXPECT_EQ(std::future_status::timeout, waitFuture.wait_for(std::chrono::milliseconds(50)));

    VkSubmitInfo submitInfo = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &submitInfo, unboxedFence));

    ASSERT_EQ(std::future_status::ready, waitFuture.wait_for(std::chrono::seconds(5)));
    waiter.join();
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, waitFuture.get());

    // Subsequent submissions and wait/status calls must short-circuit without hitting the driver.
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &submitInfo, unboxedFence));
    EXPECT_EQ(1, sSubmitCalls.load());
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkWaitForFences(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                         &unboxedFence, VK_TRUE, 10'000'000ULL));
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkGetFenceStatus(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          unboxedFence));
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue));
    VkSemaphoreWaitInfo semWaitInfo = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkWaitSemaphores(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          &semWaitInfo, 10'000'000ULL));
    VkSemaphoreSignalInfo semSignalInfo = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkSignalSemaphore(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                           &semSignalInfo));
    const auto syncFdFence2 = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(unboxedFence, syncFdFence2.fence);
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, waitWithDeadline(syncFdFence2, 10'000'000ULL));
    EXPECT_EQ(0, sWaitOrStatusCalls.load());

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, StepPollingSyncFdWaitExitsOnDeviceLost) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    markFenceSubmitted(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    std::atomic<bool> enteredDriverWait{false};
    setFakeWaitHook([&](VkFence) {
        enteredDriverWait = true;
        return VK_TIMEOUT;
    });

    std::promise<VkResult> waitResultPromise;
    std::future<VkResult> waitResult = waitResultPromise.get_future();
    std::thread waiter([&] {
        waitResultPromise.set_value(waitForSyncFdFence(syncFdFence, 30 * kWaitTimeoutNs));
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!enteredDriverWait.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(enteredDriverWait.load());

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        return VK_ERROR_DEVICE_LOST;
    };
    VkSubmitInfo submitInfo = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &submitInfo, VK_NULL_HANDLE));

    ASSERT_EQ(std::future_status::ready, waitResult.wait_for(std::chrono::seconds(5)));
    waiter.join();
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, waitResult.get());

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, WaitForSyncFdFenceDriverDeviceLostMarksDevice) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/true);
    const VkFence exportedFence = unbox_VkFence(boxedFence);
    const auto syncFdFence = acquireSyncFdFence(boxedFence);
    ASSERT_EQ(exportedFence, syncFdFence.fence);

    setFakeWaitHook([](VkFence) { return VK_ERROR_DEVICE_LOST; });

    static std::atomic<int> sStatusCalls{0};
    sStatusCalls.store(0);
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult {
        sStatusCalls.fetch_add(1);
        return VK_NOT_READY;
    };

    EXPECT_EQ(VK_ERROR_DEVICE_LOST, waitWithDeadline(syncFdFence, kWaitTimeoutNs));
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkGetFenceStatus(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          exportedFence));
    EXPECT_EQ(0, sStatusCalls.load());

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, WaitForFencesDeviceLostWakesConcurrentWaitSemaphores) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/false);
    const VkFence unboxedFence = unbox_VkFence(boxedFence);

    static std::promise<void>* sEnteredSemWait = nullptr;
    std::promise<void> enteredSemWait;
    sEnteredSemWait = &enteredSemWait;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo*, uint64_t) -> VkResult {
        if (sEnteredSemWait) {
            sEnteredSemWait->set_value();
            sEnteredSemWait = nullptr;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return VK_TIMEOUT;
    };
    deviceVk->vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                   uint64_t) -> VkResult { return VK_ERROR_DEVICE_LOST; };

    VkSemaphoreWaitInfo semWaitInfo = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    auto semWaitFuture = std::async(std::launch::async, [&]() {
        return mState->on_vkWaitSemaphores(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                           &semWaitInfo, 5 * kWaitTimeoutNs);
    });
    ASSERT_EQ(std::future_status::ready,
              enteredSemWait.get_future().wait_for(std::chrono::seconds(5)));

    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->on_vkWaitForFences(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                         &unboxedFence, VK_TRUE, 10'000'000ULL));

    ASSERT_EQ(std::future_status::ready, semWaitFuture.wait_for(std::chrono::seconds(5)));
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, semWaitFuture.get());

    destroyFence(boxedFence);
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, RecycledFenceViaCreateIsNotPolledAfterDeviceDestroy) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence recycledFence = unbox_VkFence(boxedFence);

    // The submission completes after the initial poll in on_vkQueueSubmit, and the guest destroys
    // the fence, pooling it while its DeviceOpTracker poll op is still queued.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, recycledFence));
    signalFence(recycledFence);
    destroyFence(boxedFence);

    // Creating a new exportable fence pops and resets the signaled fence, binding it to a new
    // guest fence that is never submitted before teardown.
    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/false);
    ASSERT_EQ(recycledFence, unbox_VkFence(boxedFence2));

    destroyDevice();

    EXPECT_THAT(destroyedFences(), ::testing::Contains(recycledFence));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, RecycledFenceViaResetIsNotPolledAfterInstanceDestroy) {
    Boxed<VkFence> boxedFence1 = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence recycledFence = unbox_VkFence(boxedFence1);
    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/false);
    ASSERT_NE(recycledFence, unbox_VkFence(boxedFence2));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, recycledFence));
    signalFence(recycledFence);
    destroyFence(boxedFence1);

    // Resetting another exportable fence swaps out its host fence and pops `recycledFence` from
    // ExternalFencePool as its replacement (resetting it to unsignaled).
    ASSERT_EQ(VK_SUCCESS, resetFence(boxedFence2));
    ASSERT_EQ(recycledFence, unbox_VkFence(boxedFence2));

    // Matches cleanupGuestProcess -> vkDestroyInstanceImpl -> destroyDeviceWithExclusiveInfo.
    destroyInstance();

    EXPECT_THAT(destroyedFences(), ::testing::Contains(recycledFence));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest,
       RecycledFenceCompletesPendingDependentSemaphoreGarbage) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/true, /*signaled=*/false);
    const VkFence recycledFence = unbox_VkFence(boxedFence);
    Boxed<VkSemaphore> boxedSemaphore = createSemaphore();
    const VkSemaphore unboxedSemaphore = unbox_VkSemaphore(boxedSemaphore);

    VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 0,
        .pCommandBuffers = nullptr,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &unboxedSemaphore,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submitInfo, recycledFence));
    // Destroy semaphore while submission is still pending: deferred to DeviceOpTracker garbage.
    destroySemaphore(boxedSemaphore);
    EXPECT_THAT(destroyedSemaphores(), ::testing::Not(::testing::Contains(unboxedSemaphore)));

    // Submission finishes and fence is destroyed (pooled) then recycled and reset to unsignaled.
    signalFence(recycledFence);
    destroyFence(boxedFence);
    Boxed<VkFence> boxedFence2 = createFence(/*exportable=*/true, /*signaled=*/false);
    ASSERT_EQ(recycledFence, unbox_VkFence(boxedFence2));

    // Trigger PollAndProcessGarbage (e.g. via another submission or teardown): the pending
    // semaphore garbage must be destroyed rather than stuck waiting on the reset fence.
    destroyDevice();

    EXPECT_THAT(destroyedSemaphores(), ::testing::Contains(unboxedSemaphore));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest, DoubleSubmittedFenceIsNotDestroyedWhileOlderOpPending) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/false);
    const VkFence fence = unbox_VkFence(boxedFence);

    // Submit the same non-external fence twice without waiting/resetting so mPollFunctions holds
    // two pending poll ops for `fence`.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, fence));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, fence));

    // During destroyFence()'s PollAndProcessGarbage(), simulate the fence signaling between
    // polling the older op (VK_NOT_READY) and the newer op (VK_SUCCESS).
    int statusCalls = 0;
    setFakeGetFenceStatusHook([&](VkFence) {
        ++statusCalls;
        return statusCalls == 1 ? VK_NOT_READY : VK_SUCCESS;
    });
    destroyFence(boxedFence);
    EXPECT_THAT(destroyedFences(), ::testing::Not(::testing::Contains(fence)));

    // Trigger another poll (via device teardown) so the older op finishes and destroys `fence`
    // without ever polling a destroyed fence handle.
    destroyDevice();

    EXPECT_THAT(destroyedFences(), ::testing::Contains(fence));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest,
       DestroyFenceDefersWhenLatestUseDoneButOlderOpRemainsQueued) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/false);
    const VkFence fence = unbox_VkFence(boxedFence);

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, fence));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, fence));

    // Poll via an unrelated submit where op1 returns VK_NOT_READY and op2 (fenceInfo.latestUse)
    // completes, leaving only op1 in mPollFunctions while IsDone(*fenceInfo.latestUse) is true.
    std::atomic<int> fenceStatusCalls{0};
    std::atomic<bool> allowOp1Done{false};
    struct HookReset {
        ~HookReset() { setFakeGetFenceStatusHook({}); }
    } hookReset;
    setFakeGetFenceStatusHook([&](VkFence queried) {
        if (queried != fence) {
            return VK_SUCCESS;
        }
        const int call = ++fenceStatusCalls;
        if (call == 2) {
            return VK_SUCCESS;
        }
        return allowOp1Done.load(std::memory_order_acquire) ? VK_SUCCESS : VK_NOT_READY;
    });
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));

    // destroyFence() must fall back to GetPendingOpWaitableForFence() and keep `fence` alive while
    // op1 remains pending.
    destroyFence(boxedFence);
    EXPECT_THAT(destroyedFences(), ::testing::Not(::testing::Contains(fence)));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());

    // Once op1 finishes, `fence` is destroyed cleanly without ever polling a destroyed handle.
    allowOp1Done.store(true, std::memory_order_release);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
    EXPECT_THAT(destroyedFences(), ::testing::Contains(fence));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest,
       ConcurrentPollAndDestroyDoubleSubmittedFenceNeverPollsDestroyedFence) {
    // Race unlocked PollAndProcessGarbage() (in on_vkQueueSubmit) completing the newer op2 while
    // older op1 remains pending against on_vkDestroyFence() resolving `pendingUse`.
    constexpr int kIterations = 256;
    for (int iter = 0; iter < kIterations; ++iter) {
        Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/false);
        const VkFence fence = unbox_VkFence(boxedFence);

        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedQueue, 0, nullptr, fence));
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedQueue, 0, nullptr, fence));

        std::atomic<int> fenceStatusCalls{0};
        std::atomic<bool> startDestroy{false};
        std::atomic<bool> allowOp1Done{false};
        struct HookReset {
            ~HookReset() { setFakeGetFenceStatusHook({}); }
        } hookReset;
        setFakeGetFenceStatusHook([&](VkFence queried) {
            if (queried != fence) {
                return VK_SUCCESS;
            }
            const int call = ++fenceStatusCalls;
            if (call == 1) {
                // Leave op1 pending in mPollFunctions and release destroyFence so it races op2's
                // completion across the two IsDone() checks in destroyFenceWithExclusiveInfo().
                startDestroy.store(true, std::memory_order_release);
                return VK_NOT_READY;
            }
            if (call == 2) {
                for (volatile int spin = 0; spin < (iter % 64) * 32; ++spin) {
                }
                return VK_SUCCESS;
            }
            return allowOp1Done.load(std::memory_order_acquire) ? VK_SUCCESS : VK_NOT_READY;
        });

        std::thread submitter([&] {
            gfxstream::base::BumpPool threadPool;
            EXPECT_EQ(VK_SUCCESS,
                      mState->on_vkQueueSubmit(&threadPool, kInvalidSnapshotApiCallHandle,
                                               mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
        });
        std::thread destroyer([&] {
            while (!startDestroy.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            gfxstream::base::BumpPool threadPool;
            mState->on_vkDestroyFence(&threadPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                      fence, nullptr);
            delete_VkFence(boxedFence);
        });

        submitter.join();
        destroyer.join();

        ASSERT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty()) << "iter=" << iter;

        allowOp1Done.store(true, std::memory_order_release);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));

        ASSERT_THAT(destroyedFences(), ::testing::Contains(fence)) << "iter=" << iter;
        ASSERT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty()) << "iter=" << iter;
    }
}

TEST_F(VkDecoderGlobalStateSyncFdFenceTest,
       LiveSubmittedUnsignaledFenceIsDestroyedCleanlyOnDeviceTeardown) {
    Boxed<VkFence> boxedFence = createFence(/*exportable=*/false, /*signaled=*/false);
    const VkFence fence = unbox_VkFence(boxedFence);

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, fence));

    // Device teardown must run OnDestroyDevice() before destroying fences so the pending op is
    // dropped first and `fence` is destroyed directly rather than deferred and leaked.
    destroyDevice();

    EXPECT_THAT(destroyedFences(), ::testing::Contains(fence));
    EXPECT_THAT(statusQueriesOnDestroyedFences(), ::testing::IsEmpty());
    EXPECT_THAT(destroyedDevices(), ::testing::ElementsAre(mUnboxedDev));
}

std::vector<uint8_t> makeBindImageMemoryPacket(bool withSeqno, uint64_t boxedDevice,
                                               uint64_t boxedImage, uint64_t boxedMemory,
                                               uint64_t memoryOffset, uint32_t seqno = 42) {
    const uint32_t opcode = OP_vkBindImageMemory;
    const uint32_t packetLen = static_cast<uint32_t>(
        2 * sizeof(uint32_t) + (withSeqno ? sizeof(uint32_t) : 0) + 4 * sizeof(uint64_t));
    std::vector<uint8_t> packet(packetLen);
    size_t offset = 0;
    auto append = [&](const auto& val) {
        std::memcpy(packet.data() + offset, &val, sizeof(val));
        offset += sizeof(val);
    };
    append(opcode);
    append(packetLen);
    if (withSeqno) {
        append(seqno);
    }
    append(boxedDevice);
    append(boxedImage);
    append(boxedMemory);
    append(memoryOffset);
    EXPECT_EQ(packetLen, offset);
    return packet;
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     BindImageMemoryPacketRecordsBoxedImageDependencyWhenUnboxedImageReplaced) {
    for (const bool withSeqno : {false, true}) {
        SCOPED_TRACE(withSeqno ? "with_seqno" : "without_seqno");
        VkReconstruction reconstruction;
        const uint8_t dummyPacket = 1;

        const uint64_t boxedDevice =
            BoxedHandleManager::Store::EM::makeHandle(1, /*generation=*/1, Tag_VkDevice);
        const uint64_t boxedImage =
            BoxedHandleManager::Store::EM::makeHandle(2, /*generation=*/1, Tag_VkImage);
        const uint64_t boxedMemory =
            BoxedHandleManager::Store::EM::makeHandle(3, /*generation=*/1, Tag_VkDeviceMemory);
        const uint64_t bindHandle =
            BoxedHandleManager::Store::EM::makeHandle(4, /*generation=*/1, Tag_VkBindMemory);

        const auto createImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedImage, 1);
        reconstruction.setApiTrace(createImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedImage, 1, createImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall, &boxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall);

        const auto allocMemCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedMemory, 1);
        reconstruction.setApiTrace(allocMemCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedMemory, 1, allocMemCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(allocMemCall, &boxedMemory, 1);
        reconstruction.destroyApiCallInfoIfUnused(allocMemCall);

        const std::vector<uint8_t> packet =
            makeBindImageMemoryPacket(withSeqno, boxedDevice, boxedImage, boxedMemory,
                                      /*memoryOffset=*/0);

        // Simulate VkDecoderSnapshot::vkBindImageMemory when the old unboxed VkImage was replaced
        // during on_vkBindImageMemory (so unboxed_to_boxed_non_dispatchable_VkImage returns 0).
        const auto bindImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&bindHandle, 1);
        reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
        reconstruction.setApiTrace(bindImageCall, packet.data(), packet.size());
        reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
        reconstruction.addHandleDependency(&bindHandle, 1, /*unboxed_to_boxed(oldImage)=*/0);
        reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

        EXPECT_TRUE(reconstruction.hasApiCall(createImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(allocMemCall));
        EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

        reconstruction.removeHandles(&boxedImage, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(createImageCall));
        EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(allocMemCall));

        // Also verify the Tag_VkDeviceMemory parent dependency is still recorded when the
        // authoritative boxedImage is extracted from the OP_vkBindImageMemory packet.
        const uint64_t boxedImage2 =
            BoxedHandleManager::Store::EM::makeHandle(5, /*generation=*/1, Tag_VkImage);
        const uint64_t bindHandle2 =
            BoxedHandleManager::Store::EM::makeHandle(6, /*generation=*/1, Tag_VkBindMemory);

        const auto createImageCall2 = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedImage2, 1);
        reconstruction.setApiTrace(createImageCall2, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedImage2, 1, createImageCall2,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall2, &boxedImage2, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall2);

        const std::vector<uint8_t> packet2 =
            makeBindImageMemoryPacket(withSeqno, boxedDevice, boxedImage2, boxedMemory,
                                      /*memoryOffset=*/0);
        const auto bindImageCall2 = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&bindHandle2, 1);
        reconstruction.forEachHandleAddApi(&bindHandle2, 1, bindImageCall2,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(bindImageCall2, &bindHandle2, 1);
        reconstruction.setApiTrace(bindImageCall2, packet2.data(), packet2.size());
        reconstruction.addHandleDependency(&bindHandle2, 1, boxedMemory);
        reconstruction.addHandleDependency(&bindHandle2, 1, /*unboxed_to_boxed(oldImage)=*/0);
        reconstruction.destroyApiCallInfoIfUnused(bindImageCall2);

        EXPECT_TRUE(reconstruction.hasApiCall(createImageCall2));
        EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall2));

        reconstruction.removeHandles(&boxedMemory, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(allocMemCall));
        EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall2));
        EXPECT_TRUE(reconstruction.hasApiCall(createImageCall2));
    }
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     BindImageMemoryPacketIgnoresReusedStaleUnboxedImageHandle) {
    for (const bool withSeqno : {false, true}) {
        SCOPED_TRACE(withSeqno ? "with_seqno" : "without_seqno");
        VkReconstruction reconstruction;
        const uint8_t dummyPacket = 1;

        const uint64_t boxedDevice =
            BoxedHandleManager::Store::EM::makeHandle(1, /*generation=*/1, Tag_VkDevice);
        const uint64_t bindHandle =
            BoxedHandleManager::Store::EM::makeHandle(2, /*generation=*/1, Tag_VkBindMemory);
        const VkDeviceMemory unboxedMemory = reinterpret_cast<VkDeviceMemory>(0xf101'0000ULL);
        const VkImage originalUnboxedImage = reinterpret_cast<VkImage>(0xf102'0000ULL);
        const VkImage replacementUnboxedImage = reinterpret_cast<VkImage>(0xf103'0000ULL);

        const Boxed<VkDeviceMemory> boxedMemory =
            new_boxed_non_dispatchable_VkDeviceMemory(unboxedMemory);
        const Boxed<VkImage> boxedImage = new_boxed_non_dispatchable_VkImage(originalUnboxedImage);
        Boxed<VkImage> unrelatedBoxedImage;
        struct Cleanup {
            Boxed<VkDeviceMemory> memory;
            Boxed<VkImage> image;
            Boxed<VkImage>* unrelatedImage;
            ~Cleanup() {
                if (*unrelatedImage) {
                    delete_VkImage(*unrelatedImage);
                }
                if (image) {
                    delete_VkImage(image);
                }
                if (memory) {
                    delete_VkDeviceMemory(memory);
                }
            }
        } cleanup{boxedMemory, boxedImage, &unrelatedBoxedImage};

        const uint64_t rawBoxedMemory = boxedMemory.toRaw();
        const auto allocMemCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&rawBoxedMemory, 1);
        reconstruction.setApiTrace(allocMemCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&rawBoxedMemory, 1, allocMemCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(allocMemCall, &rawBoxedMemory, 1);
        reconstruction.destroyApiCallInfoIfUnused(allocMemCall);

        const uint64_t rawBoxedImage = boxedImage.toRaw();
        const auto createImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&rawBoxedImage, 1);
        reconstruction.setApiTrace(createImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&rawBoxedImage, 1, createImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall, &rawBoxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall);

        // Simulate performShadowImageBindLocked replacing originalUnboxedImage with
        // replacementUnboxedImage, followed by another thread's vkCreateImage receiving the
        // destroyed originalUnboxedImage handle before VkDecoderSnapshot::vkBindImageMemory runs.
        set_boxed_non_dispatchable_VkImage(boxedImage, replacementUnboxedImage);
        unrelatedBoxedImage = new_boxed_non_dispatchable_VkImage(originalUnboxedImage);
        ASSERT_EQ(unrelatedBoxedImage,
                  unboxed_to_boxed_non_dispatchable_VkImage(originalUnboxedImage));

        const uint64_t rawUnrelatedBoxedImage = unrelatedBoxedImage.toRaw();
        const auto createUnrelatedImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&rawUnrelatedBoxedImage, 1);
        reconstruction.setApiTrace(createUnrelatedImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&rawUnrelatedBoxedImage, 1, createUnrelatedImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createUnrelatedImageCall, &rawUnrelatedBoxedImage,
                                               1);
        reconstruction.destroyApiCallInfoIfUnused(createUnrelatedImageCall);

        const std::vector<uint8_t> packet = makeBindImageMemoryPacket(
            withSeqno, boxedDevice, rawBoxedImage, rawBoxedMemory, /*memoryOffset=*/0);

        // Mirror VkDecoderSnapshot::Impl::vkBindImageMemory's exact call sequence with the stale
        // originalUnboxedImage handle.
        const auto bindImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&bindHandle, 1);
        reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
        reconstruction.setApiTrace(bindImageCall, packet.data(), packet.size());
        reconstruction.addHandleDependency(
            &bindHandle, 1,
            unboxed_to_boxed_non_dispatchable_VkDeviceMemory(unboxedMemory).toRaw());
        reconstruction.addHandleDependency(
            &bindHandle, 1,
            unboxed_to_boxed_non_dispatchable_VkImage(originalUnboxedImage).toRaw());
        reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

        EXPECT_TRUE(reconstruction.hasApiCall(createImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(createUnrelatedImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

        // Destroying the unrelated image that reused originalUnboxedImage must NOT drop
        // boxedImage's bind call.
        reconstruction.removeHandles(&rawUnrelatedBoxedImage, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(createUnrelatedImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

        // Destroying boxedImage itself must reclaim both createImageCall and bindImageCall.
        reconstruction.removeHandles(&rawBoxedImage, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(createImageCall));
        EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(allocMemCall));
    }
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     BindImageMemoryPacketValidatesLiveImageNodeAndHandlesTrailingBytes) {
    const uint8_t dummyPacket = 1;
    const uint64_t boxedDevice =
        BoxedHandleManager::Store::EM::makeHandle(1, /*generation=*/1, Tag_VkDevice);
    const uint64_t boxedImage =
        BoxedHandleManager::Store::EM::makeHandle(2, /*generation=*/1, Tag_VkImage);
    const uint64_t unknownBoxedImage =
        BoxedHandleManager::Store::EM::makeHandle(99, /*generation=*/1, Tag_VkImage);
    const uint64_t boxedMemory =
        BoxedHandleManager::Store::EM::makeHandle(3, /*generation=*/1, Tag_VkDeviceMemory);
    const uint64_t bindHandle =
        BoxedHandleManager::Store::EM::makeHandle(4, /*generation=*/1, Tag_VkBindMemory);

    // 1. Padded OP_vkBindImageMemory packets (both 40-byte no-seqno + 4 trailing bytes = 44 bytes
    // and 44-byte with-seqno + 4 trailing bytes = 48 bytes) must resolve boxedImage from the
    // forward header offset rather than reading trailing-shifted bytes or rejecting trailing data.
    for (const bool withSeqno : {false, true}) {
        SCOPED_TRACE(withSeqno ? "padded_with_seqno" : "padded_without_seqno");
        VkReconstruction reconstruction;

        const auto createImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedImage, 1);
        reconstruction.setApiTrace(createImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedImage, 1, createImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall, &boxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall);

        const auto allocMemCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedMemory, 1);
        reconstruction.setApiTrace(allocMemCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedMemory, 1, allocMemCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(allocMemCall, &boxedMemory, 1);
        reconstruction.destroyApiCallInfoIfUnused(allocMemCall);

        std::vector<uint8_t> paddedPacket = makeBindImageMemoryPacket(
            withSeqno, boxedDevice, boxedImage, boxedMemory, /*memoryOffset=*/0);
        paddedPacket.resize(paddedPacket.size() + sizeof(uint32_t), 0);
        const uint32_t paddedLen = static_cast<uint32_t>(paddedPacket.size());
        std::memcpy(paddedPacket.data() + sizeof(uint32_t), &paddedLen, sizeof(paddedLen));

        const auto bindImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&bindHandle, 1);
        reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
        reconstruction.setApiTrace(bindImageCall, paddedPacket.data(), paddedPacket.size());
        reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
        reconstruction.addHandleDependency(&bindHandle, 1, /*unboxed_to_boxed(oldImage)=*/0);
        reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

        reconstruction.removeHandles(&boxedImage, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(createImageCall));
        EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(allocMemCall));
    }

    // 2. If the packet carries an unknown/non-live image handle, setApiTrace must NOT arm
    // mAuthoritativeBindImageHandle to suppress a valid Tag_VkImage dependency passed afterward.
    {
        VkReconstruction reconstruction;

        const auto createImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedImage, 1);
        reconstruction.setApiTrace(createImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedImage, 1, createImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall, &boxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall);

        const auto allocMemCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedMemory, 1);
        reconstruction.setApiTrace(allocMemCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedMemory, 1, allocMemCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(allocMemCall, &boxedMemory, 1);
        reconstruction.destroyApiCallInfoIfUnused(allocMemCall);

        const std::vector<uint8_t> unknownImgPacket = makeBindImageMemoryPacket(
            /*withSeqno=*/true, boxedDevice, unknownBoxedImage, boxedMemory, /*memoryOffset=*/0);

        const auto bindImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&bindHandle, 1);
        reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
        reconstruction.setApiTrace(bindImageCall, unknownImgPacket.data(), unknownImgPacket.size());
        reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
        reconstruction.addHandleDependency(&bindHandle, 1, boxedImage);
        reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

        reconstruction.removeHandles(&boxedImage, 1, true);
        EXPECT_FALSE(reconstruction.hasApiCall(createImageCall));
        EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        EXPECT_TRUE(reconstruction.hasApiCall(allocMemCall));
    }
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     BindImageMemoryPacketUsesGlobalStateFeatureFlagWhenInitialized) {
    const uint8_t dummyPacket = 1;
    const uint64_t boxedDevice =
        BoxedHandleManager::Store::EM::makeHandle(1, /*generation=*/1, Tag_VkDevice);
    const uint64_t boxedImage =
        BoxedHandleManager::Store::EM::makeHandle(2, /*generation=*/1, Tag_VkImage);
    const uint64_t fallbackBoxedImage =
        BoxedHandleManager::Store::EM::makeHandle(5, /*generation=*/1, Tag_VkImage);
    const uint64_t unknownBoxedImage =
        BoxedHandleManager::Store::EM::makeHandle(99, /*generation=*/1, Tag_VkImage);
    const uint64_t boxedMemory =
        BoxedHandleManager::Store::EM::makeHandle(3, /*generation=*/1, Tag_VkDeviceMemory);
    const uint64_t bindHandle =
        BoxedHandleManager::Store::EM::makeHandle(4, /*generation=*/1, Tag_VkBindMemory);

    auto seedBaseHandles = [&](VkReconstruction& reconstruction) {
        const auto createImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedImage, 1);
        reconstruction.setApiTrace(createImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedImage, 1, createImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createImageCall, &boxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createImageCall);

        const auto createFallbackImageCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&fallbackBoxedImage, 1);
        reconstruction.setApiTrace(createFallbackImageCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&fallbackBoxedImage, 1, createFallbackImageCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(createFallbackImageCall, &fallbackBoxedImage, 1);
        reconstruction.destroyApiCallInfoIfUnused(createFallbackImageCall);

        const auto allocMemCall = reconstruction.createApiCallInfo();
        reconstruction.addHandles(&boxedMemory, 1);
        reconstruction.setApiTrace(allocMemCall, &dummyPacket, sizeof(dummyPacket));
        reconstruction.forEachHandleAddApi(&boxedMemory, 1, allocMemCall,
                                           VkReconstruction::CREATED);
        reconstruction.setCreatedHandlesForApi(allocMemCall, &boxedMemory, 1);
        reconstruction.destroyApiCallInfoIfUnused(allocMemCall);
        return createImageCall;
    };

    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* vk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(vk, nullptr);

    struct ScopedInitializedGlobalState {
        std::unique_ptr<VkEmulation> vkEmu;
        ScopedInitializedGlobalState(VulkanDispatch* dispatch,
                                     bool queueSubmitWithCommandsEnabled) {
            EXPECT_EQ(nullptr, VkDecoderGlobalState::tryGet());
            gfxstream::host::FeatureSet features;
            features.GlDirectMem.setEnabled(true);
            features.VulkanQueueSubmitWithCommands.setEnabled(queueSubmitWithCommandsEnabled);
            gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
            vkEmu = VkEmulation::create(dispatch, {}, features);
            EXPECT_NE(nullptr, vkEmu);
            if (vkEmu) {
                VkDecoderGlobalState::initialize(vkEmu.get());
            }
        }
        ~ScopedInitializedGlobalState() {
            if (VkDecoderGlobalState::tryGet() != nullptr) {
                VkDecoderGlobalState::reset();
            }
            vkEmu.reset();
        }
    };

    for (const bool queueSubmitWithCommands : {false, true}) {
        SCOPED_TRACE(queueSubmitWithCommands ? "queue_submit_with_commands_enabled"
                                             : "queue_submit_with_commands_disabled");
        ScopedInitializedGlobalState scopedGlobal(vk, queueSubmitWithCommands);
        ASSERT_NE(nullptr, VkDecoderGlobalState::tryGet());
        ASSERT_EQ(
            queueSubmitWithCommands,
            VkDecoderGlobalState::tryGet()->getFeatures().VulkanQueueSubmitWithCommands.enabled());

        // 1. Matching packet layout (including trailing bytes) resolves boxedImage via tryGet() and
        // arms mAuthoritativeBindImageHandle to ignore any subsequent Tag_VkImage parent.
        for (const bool withTrailingBytes : {false, true}) {
            VkReconstruction reconstruction;
            const auto createImageCall = seedBaseHandles(reconstruction);

            std::vector<uint8_t> packet = makeBindImageMemoryPacket(
                /*withSeqno=*/queueSubmitWithCommands, boxedDevice, boxedImage, boxedMemory,
                /*memoryOffset=*/0);
            if (withTrailingBytes) {
                packet.resize(packet.size() + sizeof(uint32_t), 0);
                const uint32_t paddedLen = static_cast<uint32_t>(packet.size());
                std::memcpy(packet.data() + sizeof(uint32_t), &paddedLen, sizeof(paddedLen));
            }

            const auto bindImageCall = reconstruction.createApiCallInfo();
            reconstruction.addHandles(&bindHandle, 1);
            reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                               VkReconstruction::CREATED);
            reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
            reconstruction.setApiTrace(bindImageCall, packet.data(), packet.size());
            reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
            // Must be ignored because setApiTrace recorded boxedImage authoritatively.
            reconstruction.addHandleDependency(&bindHandle, 1, fallbackBoxedImage);
            reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

            reconstruction.removeHandles(&fallbackBoxedImage, 1, true);
            EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

            reconstruction.removeHandles(&boxedImage, 1, true);
            EXPECT_FALSE(reconstruction.hasApiCall(createImageCall));
            EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        }

        // 2. Opposite seqno layout packet is rejected on the tryGet() != nullptr path (unlike the
        // standalone fallback), and does NOT arm mAuthoritativeBindImageHandle.
        {
            VkReconstruction reconstruction;
            seedBaseHandles(reconstruction);

            const std::vector<uint8_t> mismatchedPacket = makeBindImageMemoryPacket(
                /*withSeqno=*/!queueSubmitWithCommands, boxedDevice, boxedImage, boxedMemory,
                /*memoryOffset=*/0);

            const auto bindImageCall = reconstruction.createApiCallInfo();
            reconstruction.addHandles(&bindHandle, 1);
            reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                               VkReconstruction::CREATED);
            reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
            reconstruction.setApiTrace(bindImageCall, mismatchedPacket.data(),
                                       mismatchedPacket.size());
            reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
            reconstruction.addHandleDependency(&bindHandle, 1, fallbackBoxedImage);
            reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

            // Removing boxedImage must NOT reclaim bindImageCall because mismatchedPacket was
            // rejected; removing fallbackBoxedImage MUST reclaim bindImageCall.
            reconstruction.removeHandles(&boxedImage, 1, true);
            EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

            reconstruction.removeHandles(&fallbackBoxedImage, 1, true);
            EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        }

        // 3. Unknown/non-live Tag_VkImage node on the tryGet() != nullptr path is rejected and
        // does NOT arm mAuthoritativeBindImageHandle.
        {
            VkReconstruction reconstruction;
            seedBaseHandles(reconstruction);

            const std::vector<uint8_t> unknownImgPacket = makeBindImageMemoryPacket(
                /*withSeqno=*/queueSubmitWithCommands, boxedDevice, unknownBoxedImage, boxedMemory,
                /*memoryOffset=*/0);

            const auto bindImageCall = reconstruction.createApiCallInfo();
            reconstruction.addHandles(&bindHandle, 1);
            reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                               VkReconstruction::CREATED);
            reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
            reconstruction.setApiTrace(bindImageCall, unknownImgPacket.data(),
                                       unknownImgPacket.size());
            reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
            reconstruction.addHandleDependency(&bindHandle, 1, fallbackBoxedImage);
            reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

            reconstruction.removeHandles(&fallbackBoxedImage, 1, true);
            EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        }

        // 4. Truncated payload length (< headerBytes + kBindImageMemoryPayloadBytes, even with a
        // live boxedImage at headerBytes + sizeof(uint64_t)) is rejected and does NOT arm
        // mAuthoritativeBindImageHandle.
        {
            VkReconstruction reconstruction;
            seedBaseHandles(reconstruction);

            std::vector<uint8_t> truncatedPacket = makeBindImageMemoryPacket(
                /*withSeqno=*/queueSubmitWithCommands, boxedDevice, boxedImage, boxedMemory,
                /*memoryOffset=*/0);
            truncatedPacket.resize(truncatedPacket.size() - sizeof(uint32_t));
            const uint32_t truncatedLen = static_cast<uint32_t>(truncatedPacket.size());
            std::memcpy(truncatedPacket.data() + sizeof(uint32_t), &truncatedLen,
                        sizeof(truncatedLen));

            const auto bindImageCall = reconstruction.createApiCallInfo();
            reconstruction.addHandles(&bindHandle, 1);
            reconstruction.forEachHandleAddApi(&bindHandle, 1, bindImageCall,
                                               VkReconstruction::CREATED);
            reconstruction.setCreatedHandlesForApi(bindImageCall, &bindHandle, 1);
            reconstruction.setApiTrace(bindImageCall, truncatedPacket.data(),
                                       truncatedPacket.size());
            reconstruction.addHandleDependency(&bindHandle, 1, boxedMemory);
            reconstruction.addHandleDependency(&bindHandle, 1, fallbackBoxedImage);
            reconstruction.destroyApiCallInfoIfUnused(bindImageCall);

            reconstruction.removeHandles(&boxedImage, 1, true);
            EXPECT_TRUE(reconstruction.hasApiCall(bindImageCall));

            reconstruction.removeHandles(&fallbackBoxedImage, 1, true);
            EXPECT_FALSE(reconstruction.hasApiCall(bindImageCall));
        }
    }
    EXPECT_EQ(nullptr, VkDecoderGlobalState::tryGet());
}

TEST(VkDecoderGlobalStateShadowImageBarrierTest,
     PostRenderBarrierFromUndefinedIsTreatedAsReleaseInsteadOfAcquire) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* globalVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(globalVk, nullptr);

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    RecordingGlobalState globalState;
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.VulkanBatchedDescriptorSetUpdate.setEnabled(true);
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
    auto vkEmu = VkEmulation::create(globalVk, &globalState, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct StateResetGuard {
        ~StateResetGuard() { VkDecoderGlobalState::reset(); }
    } stateResetGuard;
    VkDecoderGlobalState* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    RenderThreadInfoVk threadInfo;
    threadInfo.ctx_id = 1;
    gfxstream::base::BumpPool pool;

    constexpr uint32_t kCbHandle = 4201;
    ASSERT_TRUE(vkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                           /*vulkanOnly=*/false,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, /*mipLevels=*/1));
    struct CbCleanup {
        VkEmulation* emu;
        uint32_t handle;
        ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
    } cbCleanup{vkEmu.get(), kCbHandle};
    auto cbInfoOpt = vkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfoOpt.has_value());

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ShadowImageBarrierTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    VkDevice boxedDevice = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                     &instanceCi, nullptr, &boxedInstance));
    struct InstanceCleanup {
        VkDecoderGlobalState* state;
        gfxstream::base::BumpPool* pool;
        VkInstance* boxedInstance;
        VkDevice* boxedDevice;
        ~InstanceCleanup() {
            if (*boxedDevice != VK_NULL_HANDLE) {
                state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                          nullptr);
            }
            if (*boxedInstance != VK_NULL_HANDLE) {
                state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                            nullptr);
            }
        }
    } cleanup{state, &pool, &boxedInstance, &boxedDevice};

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, physDevs.data()));
    VkPhysicalDevice boxedPhysDev = physDevs[0];

    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedPhysDev, &deviceCi, nullptr, &boxedDevice));

    // Disable linear color attachment support so performShadowImageBindLocked creates a
    // ShadowedImageMemory pair (linearImage + optimalImage) instead of replacing with linear.
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(boxedInstance));
    ASSERT_NE(instanceVk, nullptr);
    instanceVk->vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat,
                                                         VkFormatProperties* pFormatProperties) {
        *pFormatProperties = {};
    };

    struct RecordedEvent {
        enum class Kind { ImageBarrier, CopyImage } kind;
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage copySrc = VK_NULL_HANDLE;
        VkImage copyDst = VK_NULL_HANDLE;
    };
    static std::vector<RecordedEvent> sEvents;
    static uint64_t sNextHandle = 0xf010'0000ULL;
    static VkImage sShadowLinearImage = VK_NULL_HANDLE;
    static VkDeviceSize sCbMemSize = 4096;
    static uint32_t sCbMemTypeIndex = 0;
    alignas(64) static uint8_t sDummyMapBuf[65536] = {};

    sEvents.clear();
    sNextHandle = 0xf010'0000ULL;
    sShadowLinearImage = VK_NULL_HANDLE;
    sCbMemSize = std::min<VkDeviceSize>(cbInfoOpt->memory.size, 4096);
    sCbMemTypeIndex = cbInfoOpt->memory.typeIndex;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
    deviceVk->vkGetImageMemoryRequirements2 = nullptr;
    deviceVk->vkGetImageMemoryRequirements2KHR = nullptr;
    deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocateInfo,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
#if !defined(_WIN32)
        if (const auto* importFd = vk_find_struct<VkImportMemoryFdInfoKHR>(pAllocateInfo);
            importFd && importFd->fd >= 0) {
            close(importFd->fd);
        }
#endif
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextHandle++);
        return VK_SUCCESS;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                               VkMemoryMapFlags, void** ppData) -> VkResult {
        *ppData = sDummyMapBuf;
        return VK_SUCCESS;
    };
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    deviceVk->vkCreateImage = [](VkDevice, const VkImageCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
        *pImage = reinterpret_cast<VkImage>(sNextHandle++);
        if (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR) {
            sShadowLinearImage = *pImage;
        }
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};
    deviceVk->vkGetImageMemoryRequirements = [](VkDevice, VkImage image,
                                                VkMemoryRequirements* pMemoryRequirements) {
        pMemoryRequirements->size = sCbMemSize;
        pMemoryRequirements->alignment = 256;
        pMemoryRequirements->memoryTypeBits =
            (image == sShadowLinearImage) ? 0xFFFFFFFFu : ~(1u << sCbMemTypeIndex);
    };
    deviceVk->vkBindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult {
        return VK_SUCCESS;
    };
    deviceVk->vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo*,
                                     const VkAllocationCallbacks*,
                                     VkImageView* pView) -> VkResult {
        *pView = reinterpret_cast<VkImageView>(sNextHandle++);
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks*) {};
    deviceVk->vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*,
                                       const VkAllocationCallbacks*,
                                       VkCommandPool* pPool) -> VkResult {
        *pPool = reinterpret_cast<VkCommandPool>(sNextHandle++);
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks*) {};
    deviceVk->vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo* pInfo,
                                            VkCommandBuffer* pCmdBufs) -> VkResult {
        for (uint32_t i = 0; i < pInfo->commandBufferCount; ++i) {
            pCmdBufs[i] = reinterpret_cast<VkCommandBuffer>(sNextHandle++);
        }
        return VK_SUCCESS;
    };
    deviceVk->vkFreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t,
                                        const VkCommandBuffer*) {};
    deviceVk->vkCmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo*) {};
    deviceVk->vkCmdPipelineBarrier =
        [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t,
           const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
           uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
            for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
                sEvents.push_back({
                    .kind = RecordedEvent::Kind::ImageBarrier,
                    .image = pImageMemoryBarriers[i].image,
                    .oldLayout = pImageMemoryBarriers[i].oldLayout,
                    .newLayout = pImageMemoryBarriers[i].newLayout,
                });
            }
        };
    deviceVk->vkCmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo* pDependencyInfo) {
        for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
            sEvents.push_back({
                .kind = RecordedEvent::Kind::ImageBarrier,
                .image = pDependencyInfo->pImageMemoryBarriers[i].image,
                .oldLayout = pDependencyInfo->pImageMemoryBarriers[i].oldLayout,
                .newLayout = pDependencyInfo->pImageMemoryBarriers[i].newLayout,
            });
        }
    };
    deviceVk->vkCmdCopyImage = [](VkCommandBuffer, VkImage srcImage, VkImageLayout,
                                  VkImage dstImage, VkImageLayout, uint32_t, const VkImageCopy*) {
        sEvents.push_back({
            .kind = RecordedEvent::Kind::CopyImage,
            .copySrc = srcImage,
            .copyDst = dstImage,
        });
    };

    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = nullptr,
        .colorBuffer = kCbHandle,
    };
    VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = cbInfoOpt->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &memAllocInfo, nullptr,
                                                     &boxedMem));
    VkDeviceMemory unboxedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));

    VkImageCreateInfo imageCi = {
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
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage boxedOptimalImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateImage(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                  &imageCi, nullptr, &boxedOptimalImage));
    VkImage optimalImage = unbox_VkImage(Boxed<VkImage>(boxedOptimalImage));
    ASSERT_EQ(VK_SUCCESS, state->on_vkBindImageMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, optimalImage, unboxedMem, 0));
    VkImage linearImage = sShadowLinearImage;
    ASSERT_NE(VK_NULL_HANDLE, linearImage);
    ASSERT_NE(optimalImage, linearImage);

    VkImageViewCreateInfo viewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = optimalImage,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView boxedView = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateImageView(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, &viewCi, nullptr, &boxedView));
    VkImageView unboxedView = unbox_VkImageView(Boxed<VkImageView>(boxedView));

    VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateCommandPool(&pool, kInvalidSnapshotApiCallHandle,
                                                        boxedDevice, &cmdPoolCi, nullptr,
                                                        &boxedCmdPool));
    VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));

    auto allocCmdBuf = [&]() -> VkCommandBuffer {
        VkCommandBufferAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = unboxedCmdPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, state->on_vkAllocateCommandBuffers(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &allocInfo,
                                  &boxedCmdBuf));
        return boxedCmdBuf;
    };

    auto runBarrier = [&](VkCommandBuffer boxedCmdBuf, bool useSync2) {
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
            VkDependencyInfo depInfo = {
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = 1,
                .pImageMemoryBarriers = &barrier2,
            };
            state->on_vkCmdPipelineBarrier2(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                            &depInfo);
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
            state->on_vkCmdPipelineBarrier(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                           nullptr, 1, &barrier);
        }
    };

    for (const bool useSync2 : {false, true}) {
        SCOPED_TRACE(useSync2 ? "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier");

        // When optimalImage has NOT been rendered to in this command buffer, transitioning from
        // UNDEFINED to SHADER_READ_ONLY_OPTIMAL acquires from linearImage -> optimalImage and
        // keeps oldLayout = VK_IMAGE_LAYOUT_UNDEFINED on the initial host barrier.
        VkCommandBuffer acquireCmdBuf = allocCmdBuf();
        ASSERT_NE(VK_NULL_HANDLE, acquireCmdBuf);
        sEvents.clear();
        runBarrier(acquireCmdBuf, useSync2);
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
        // 3. Clear optimalImage from renderedShadowImages so a subsequent UNDEFINED barrier in the
        //    same command buffer acts as an acquire again.
        for (const VkImageLayout preBarrierLayout :
             {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL}) {
            SCOPED_TRACE(preBarrierLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                             ? "pre_layout_color_attachment"
                             : "pre_layout_general");
            VkCommandBuffer renderCmdBuf = allocCmdBuf();
            ASSERT_NE(VK_NULL_HANDLE, renderCmdBuf);

            VkRenderingAttachmentInfo colorAttachment = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = unboxedView,
                .imageLayout = preBarrierLayout,
            };
            VkRenderingInfo renderingInfo = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = {{0, 0}, {64, 64}},
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &colorAttachment,
            };
            state->on_vkCmdBeginRendering(&pool, kInvalidSnapshotApiCallHandle, renderCmdBuf,
                                          &renderingInfo);

            sEvents.clear();
            runBarrier(renderCmdBuf, useSync2);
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

            // Second UNDEFINED -> SHADER_READ_ONLY_OPTIMAL barrier in the same command buffer
            // must now acquire linearImage -> optimalImage (renderedShadowImages was cleared).
            sEvents.clear();
            runBarrier(renderCmdBuf, useSync2);
            ASSERT_GE(sEvents.size(), 4u);
            EXPECT_EQ(VK_IMAGE_LAYOUT_UNDEFINED, sEvents[0].oldLayout);
            copyIt = std::find_if(sEvents.begin(), sEvents.end(), [](const RecordedEvent& e) {
                return e.kind == RecordedEvent::Kind::CopyImage;
            });
            ASSERT_NE(sEvents.end(), copyIt);
            EXPECT_EQ(linearImage, copyIt->copySrc);
            EXPECT_EQ(optimalImage, copyIt->copyDst);
        }
    }

    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    boxedDevice = VK_NULL_HANDLE;
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
    boxedInstance = VK_NULL_HANDLE;
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

struct SavedDescriptorWriteRecord {
    uint32_t binding = 0;
    uint32_t arrayElement = 0;
    uint32_t writeType = 0;
    VkDescriptorType descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    VkDescriptorImageInfo imageInfo = {};
};

// Reads the descriptor-set section from a VkDecoderGlobalState::save() snapshot stream
// (assuming no saved buffer or image contents).
std::unordered_map<uint64_t, std::vector<SavedDescriptorWriteRecord>> parseSavedDescriptorSets(
    gfxstream::host::MemStream& stream, uint32_t expectedBufferCount, uint32_t expectedImageCount,
    uint32_t expectedPoolCount) {
    const uint64_t devCount = stream.getBe64();
    for (uint64_t i = 0; i < devCount; ++i) {
        stream.getBe64();
        stream.getBe32();
    }
    const uint64_t instCount = stream.getBe64();
    for (uint64_t i = 0; i < instCount; ++i) {
        stream.getBe64();
        stream.getBe32();
    }
    stream.getBe64();  // mNextHostBlobId
    std::vector<uint64_t> handleReplayBuffer;
    std::vector<uint8_t> decoderReplayBuffer;
    VkDecoderSnapshot::loadReplayBuffers(&stream, &handleReplayBuffer, &decoderReplayBuffer);

    const uint32_t memoryCount = stream.getBe32();
    for (uint32_t i = 0; i < memoryCount; ++i) {
        stream.getBe64();
        if (stream.getByte() != 0) {
            const uint64_t size = stream.getBe64();
            std::vector<uint8_t> discard(size);
            stream.read(discard.data(), size);
        }
        stream.getBe64();
        stream.getBe64();
    }
    for (uint32_t i = 0; i < expectedBufferCount; ++i) {
        EXPECT_EQ(0u, stream.getBe32());
    }
    for (uint32_t i = 0; i < expectedImageCount; ++i) {
        EXPECT_EQ(0u, stream.getBe32());
    }

    std::unordered_map<uint64_t, std::vector<SavedDescriptorWriteRecord>> result;
    for (uint32_t p = 0; p < expectedPoolCount; ++p) {
        const uint64_t savedSetCount = stream.getBe64();
        for (uint64_t s = 0; s < savedSetCount; ++s) {
            const uint64_t boxedSetRaw = stream.getBe64();
            const uint8_t allocated = stream.getByte();
            if (!allocated) {
                continue;
            }
            stream.getBe64();  // boxedLayout
            const uint64_t validWriteCount = stream.getBe64();
            auto& writes = result[boxedSetRaw];
            for (uint64_t w = 0; w < validWriteCount; ++w) {
                SavedDescriptorWriteRecord rec;
                rec.binding = stream.getBe32();
                rec.arrayElement = stream.getBe32();
                rec.writeType = stream.getBe32();
                rec.descriptorType = static_cast<VkDescriptorType>(stream.getBe32());
                if (rec.writeType == 1 /* ImageInfo */) {
                    stream.read(&rec.imageInfo, sizeof(rec.imageInfo));
                } else if (rec.writeType == 2 /* BufferInfo */) {
                    VkDescriptorBufferInfo dummy = {};
                    stream.read(&dummy, sizeof(dummy));
                } else if (rec.writeType == 3 /* BufferView */) {
                    VkBufferView dummy = VK_NULL_HANDLE;
                    stream.read(&dummy, sizeof(dummy));
                } else if (rec.writeType == 4 /* InlineUniformBlock */) {
                    const uint32_t dataSize = stream.getBe32();
                    std::vector<uint8_t> discard(dataSize);
                    stream.read(discard.data(), dataSize);
                }
                writes.push_back(rec);
            }
        }
    }
    return result;
}

class RecordingIOStream : public TrivialStream {
   public:
    int writeFully(const void* buf, size_t len) override {
        const auto* bytes = static_cast<const uint8_t*>(buf);
        mBytes.insert(mBytes.end(), bytes, bytes + len);
        return 0;
    }

    void clear() { mBytes.clear(); }
    const std::vector<uint8_t>& bytes() const { return mBytes; }

   private:
    std::vector<uint8_t> mBytes;
};

class VkDecoderGlobalStateBindlessDescriptorTest : public VkDecoderGlobalStateTest {
   protected:
    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        VkDecoderGlobalStateTest::SetUp();
        createInstanceAndDevice();

        sNextHandle = 0xe100'0000ULL;
        sFailNextAlloc = false;
        sLastSeenDriverVarCount = 0;

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
        deviceVk->vkCreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo*,
                                              const VkAllocationCallbacks*,
                                              VkDescriptorPool* pPool) -> VkResult {
            *pPool = reinterpret_cast<VkDescriptorPool>(++sNextHandle);
            return VK_SUCCESS;
        };
        deviceVk->vkDestroyDescriptorPool = [](VkDevice, VkDescriptorPool,
                                               const VkAllocationCallbacks*) {};
        deviceVk->vkResetDescriptorPool = [](VkDevice, VkDescriptorPool,
                                             VkDescriptorPoolResetFlags) -> VkResult {
            return VK_SUCCESS;
        };
        deviceVk->vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                                   const VkAllocationCallbacks*,
                                                   VkDescriptorSetLayout* pSetLayout) -> VkResult {
            *pSetLayout = reinterpret_cast<VkDescriptorSetLayout>(++sNextHandle);
            return VK_SUCCESS;
        };
        deviceVk->vkDestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout,
                                                    const VkAllocationCallbacks*) {};
        deviceVk->vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* ci,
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
        deviceVk->vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t,
                                            const VkDescriptorSet*) -> VkResult {
            return VK_SUCCESS;
        };
        deviceVk->vkUpdateDescriptorSets = [](VkDevice, uint32_t, const VkWriteDescriptorSet*,
                                              uint32_t, const VkCopyDescriptorSet*) {};
        deviceVk->vkCreateImage = [](VkDevice, const VkImageCreateInfo*,
                                     const VkAllocationCallbacks*, VkImage* pImage) -> VkResult {
            *pImage = reinterpret_cast<VkImage>(++sNextHandle);
            return VK_SUCCESS;
        };
        deviceVk->vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};
        deviceVk->vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo*,
                                         const VkAllocationCallbacks*,
                                         VkImageView* pView) -> VkResult {
            *pView = reinterpret_cast<VkImageView>(++sNextHandle);
            return VK_SUCCESS;
        };
        deviceVk->vkDestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks*) {};
    }

    void TearDown() override {
        VkDecoderGlobalStateTest::TearDown();
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    uint64_t mBaselineHandles = 0;
    static inline uint64_t sNextHandle = 0xe100'0000ULL;
    static inline bool sFailNextAlloc = false;
    static inline uint32_t sLastSeenDriverVarCount = 0;
};

TEST_F(VkDecoderGlobalStateBindlessDescriptorTest,
       VariableDescriptorCountPoolValidationAndDefaultZero) {
    VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64};
    VkDescriptorPoolCreateInfo poolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 3,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool rawBoxedPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedDevice, &poolCi, nullptr,
                                                            &rawBoxedPool));
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));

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
    VkDescriptorSetLayout rawBoxedLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &layoutCi, nullptr,
                                                     &rawBoxedLayout));
    VkDescriptorSetLayout unboxedLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedLayout));

    // Exceeding pool capacity via explicit variable count fails validation without consuming sets.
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
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &allocCi, &boxedSet1));

    // Requesting 16 descriptors from a 500k max-bound layout succeeds and charges exactly 16.
    uint32_t validCount = 16;
    varAi.pDescriptorCounts = &validCount;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSet1));

    // Confirm only 48 descriptors remain (49 fails).
    uint32_t fortyNine = 49;
    varAi.pDescriptorCounts = &fortyNine;
    VkDescriptorSet boxedOverflow = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_POOL_MEMORY,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &allocCi, &boxedOverflow));

    // Omitting VkDescriptorSetVariableDescriptorCountAllocateInfo defaults the variable count to 0.
    allocCi.pNext = nullptr;
    VkDescriptorSet boxedSet2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSet2));

    // All 48 remaining descriptors are still available for the 3rd set (proving default-0 charged
    // 0 descriptors), and a 4th set fails maxSets=3 validation.
    uint32_t fortyEight = 48;
    varAi.pDescriptorCounts = &fortyEight;
    allocCi.pNext = &varAi;
    VkDescriptorSet boxedSet3 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSet3));

    allocCi.pNext = nullptr;
    VkDescriptorSet boxedSet4 = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_POOL_MEMORY,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &allocCi, &boxedSet4));

    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedLayout));
}

TEST_F(VkDecoderGlobalStateBindlessDescriptorTest,
       NonPreallocatedBoxedSetsDoNotLeakUnderBatchedMode) {
    VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64};
    VkDescriptorPoolCreateInfo poolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 4,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool rawBoxedPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedDevice, &poolCi, nullptr,
                                                            &rawBoxedPool));
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));

    uint32_t poolIdCount = 0;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, nullptr);
    ASSERT_EQ(4u, poolIdCount);
    std::vector<uint64_t> poolIds(poolIdCount, 0);
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, poolIds.data());
    const uint64_t preallocId = poolIds[0];
    const Boxed<VkDescriptorSet> preallocSlot = Boxed<VkDescriptorSet>::fromRaw(preallocId);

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
    VkDescriptorSetLayout rawBoxedLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &layoutCi, nullptr,
                                                     &rawBoxedLayout));
    VkDescriptorSetLayout unboxedLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedLayout));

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

    // 1. Individual free deletes non-preallocated boxed handle and restores full pool capacity.
    VkDescriptorSet boxedSync1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSync1));
    VkDescriptorSet unboxedSync1 = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSync1));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkFreeDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, unboxedPool, 1,
                                                          &unboxedSync1));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync1)));
    EXPECT_TRUE(sBoxedHandleManager.isLive(preallocSlot));

    // Verify all 64 descriptors are free again by allocating & freeing a 64-descriptor set.
    uint32_t fullCap = 64;
    varAi.pDescriptorCounts = &fullCap;
    VkDescriptorSet boxedFull = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedFull));
    VkDescriptorSet unboxedFull = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedFull));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkFreeDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, unboxedPool, 1,
                                                          &unboxedFull));
    varAi.pDescriptorCounts = &varCount;

    // 2. Pool reset deletes non-preallocated boxed handle while keeping preallocated slot alive.
    VkDescriptorSet boxedSync2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSync2));
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 1;
    uint32_t writeStartIdx = 0;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, /*descriptorPoolCount=*/1, &unboxedPool,
        /*descriptorSetCount=*/1, &unboxedLayout, &preallocId, &whichPool, &pendingAlloc,
        &writeStartIdx, /*pendingDescriptorWriteCount=*/0, nullptr);
    auto preallocUnderlying = sBoxedHandleManager.getUnderlying(preallocSlot);
    ASSERT_TRUE(preallocUnderlying.has_value());
    ASSERT_NE(kNullUnboxedHandle, *preallocUnderlying);
    VkDescriptorSet preallocUnboxed = fromUnboxedHandle<VkDescriptorSet>(*preallocUnderlying);
    EXPECT_EQ(preallocSlot, unboxed_to_boxed(preallocUnboxed));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, unboxedPool, 0));
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync2)));
    EXPECT_EQ(std::optional<UnboxedHandle>{kNullUnboxedHandle},
              sBoxedHandleManager.getUnderlying(preallocSlot));
    EXPECT_EQ(Boxed<VkDescriptorSet>(), unboxed_to_boxed(preallocUnboxed));

    // 3. Pool destroy deletes both non-preallocated and preallocated boxed handles.
    VkDescriptorSet boxedSync3 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, &boxedSync3));
    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    EXPECT_FALSE(sBoxedHandleManager.isLive(Boxed<VkDescriptorSet>(boxedSync3)));
    EXPECT_FALSE(sBoxedHandleManager.isLive(preallocSlot));

    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedLayout));
}

TEST_F(VkDecoderGlobalStateBindlessDescriptorTest, ReallocatingPoolIdAndSparseDescriptorCopy) {
    VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 500000};
    VkDescriptorPoolCreateInfo poolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 4,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool rawBoxedPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedDevice, &poolCi, nullptr,
                                                            &rawBoxedPool));
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));

    uint32_t poolIdCount = 0;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, nullptr);
    ASSERT_EQ(4u, poolIdCount);
    std::vector<uint64_t> poolIds(poolIdCount, 0);
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, poolIds.data());
    const uint64_t preallocId = poolIds[0];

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
    VkDescriptorSetLayout rawBoxedFixedLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &fixedLayoutCi, nullptr,
                                                     &rawBoxedFixedLayout));
    VkDescriptorSetLayout unboxedFixedLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedFixedLayout));

    // Re-realizing the same poolId releases previous pool accounting instead of double-charging.
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 1;
    uint32_t writeStartIdx = 0;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1, &unboxedPool, 1, &unboxedFixedLayout,
        &preallocId, &whichPool, &pendingAlloc, &writeStartIdx, 0, nullptr);
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1, &unboxedPool, 1, &unboxedFixedLayout,
        &preallocId, &whichPool, &pendingAlloc, &writeStartIdx, 0, nullptr);
    auto realizedUnderlying =
        sBoxedHandleManager.getUnderlying(Boxed<VkDescriptorSet>::fromRaw(preallocId));
    ASSERT_TRUE(realizedUnderlying.has_value());
    ASSERT_NE(kNullUnboxedHandle, *realizedUnderlying);

    // Sparse high-index write and copy keep per-binding storage O(written descriptors).
    VkDescriptorSetLayoutBinding bindlessBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 500000,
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
    VkDescriptorSetLayout rawBoxedBindlessLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &bindlessLayoutCi, nullptr,
                                                     &rawBoxedBindlessLayout));
    VkDescriptorSetLayout unboxedBindlessLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedBindlessLayout));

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
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                              mBoxedDevice, &allocCi, boxedSets));

    // Pool has 500000 - 4 - 400000 = 99996 descriptors and 1 set remaining (proving re-realizing
    // preallocId charged only 1 set and 4 descriptors, not 2 sets / 8 descriptors).
    uint32_t tooLarge = 99997;
    VkDescriptorSetVariableDescriptorCountAllocateInfo varAi1 = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pDescriptorCounts = &tooLarge,
    };
    VkDescriptorSetAllocateInfo allocCi1 = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = &varAi1,
        .descriptorPool = unboxedPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedBindlessLayout,
    };
    VkDescriptorSet boxedProbe = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_POOL_MEMORY,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &allocCi1, &boxedProbe));
    uint32_t exactRemaining = 99996;
    varAi1.pDescriptorCounts = &exactRemaining;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &allocCi1, &boxedProbe));

    VkDescriptorSet srcSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[0]));
    VkDescriptorSet dstSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[1]));

    VkImageCreateInfo imgCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {64, 64, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage rawBoxedImg = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &imgCi, nullptr, &rawBoxedImg));
    VkImage unboxedImg = unbox_VkImage(Boxed<VkImage>(rawBoxedImg));

    VkImageViewCreateInfo viewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = unboxedImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView rawBoxedView = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImageView(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &viewCi, nullptr,
                                                       &rawBoxedView));
    VkImageView unboxedView = unbox_VkImageView(Boxed<VkImageView>(rawBoxedView));

    VkDescriptorImageInfo imgInfo = {
        .imageView = unboxedView,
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
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &write, 1, &copy);

    gfxstream::host::MemStream savedStream;
    ASSERT_TRUE(mState->save(&savedStream));
    auto savedSets = parseSavedDescriptorSets(savedStream, /*expectedBufferCount=*/0,
                                              /*expectedImageCount=*/1, /*expectedPoolCount=*/1);
    const uint64_t boxedSrcRaw = Boxed<VkDescriptorSet>(boxedSets[0]).toRaw();
    const uint64_t boxedDstRaw = Boxed<VkDescriptorSet>(boxedSets[1]).toRaw();
    ASSERT_EQ(1u, savedSets[boxedSrcRaw].size());
    EXPECT_EQ(0u, savedSets[boxedSrcRaw][0].binding);
    EXPECT_EQ(123456u, savedSets[boxedSrcRaw][0].arrayElement);
    EXPECT_EQ(rawBoxedView, savedSets[boxedSrcRaw][0].imageInfo.imageView);
    ASSERT_EQ(1u, savedSets[boxedDstRaw].size());
    EXPECT_EQ(0u, savedSets[boxedDstRaw][0].binding);
    EXPECT_EQ(199999u, savedSets[boxedDstRaw][0].arrayElement);
    EXPECT_EQ(rawBoxedView, savedSets[boxedDstRaw][0].imageInfo.imageView);

    mState->on_vkDestroyImageView(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedView,
                                  nullptr);
    delete_VkImageView(Boxed<VkImageView>(rawBoxedView));
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedImg,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(rawBoxedImg));
    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedFixedLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedFixedLayout));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedBindlessLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedBindlessLayout));

    // Snapshot load replays non-preallocated boxed descriptor sets with pendingAlloc = 0 and
    // needToUnboxDescriptorSet = true; verify end-to-end save()+load() unboxes dstSet to the
    // newly created host VkDescriptorSet and preserves the restored descriptor write.
    VkDecoderGlobalStateTest::TearDown();
    mState = nullptr;
    mBoxedPhysDev = VK_NULL_HANDLE;
    mBoxedQueue = VK_NULL_HANDLE;

    gfxstream::host::FeatureSet snapFeatures;
    snapFeatures.GlDirectMem.setEnabled(true);
    snapFeatures.VulkanBatchedDescriptorSetUpdate.setEnabled(true);
    snapFeatures.VulkanSnapshots.setEnabled(true);
    snapFeatures.VulkanQueueSubmitWithCommands.setEnabled(false);
    mVkEmu = VkEmulation::create(mVk, {}, snapFeatures);
    ASSERT_NE(mVkEmu, nullptr);
    VkDecoderGlobalState::initialize(mVkEmu.get());
    mState = VkDecoderGlobalState::get();
    ASSERT_NE(mState, nullptr);
    mThreadInfo = std::make_unique<RenderThreadInfoVk>();
    mThreadInfo->ctx_id = 1;

    VkDecoder decoder;
    auto resources = ProcessResources::create();
    ASSERT_NE(resources, nullptr);
    GfxApiLogger logger;
    std::atomic<bool> shouldExit{false};
    VkDecoderContext ctx = {
        .processName = "descriptor-snapshot-load-test",
        .gfxApiLogger = &logger,
        .shouldExit = &shouldExit,
    };

    auto sendPacket = [&](uint32_t opcode,
                          const std::function<void(VulkanStream&)>& writePayload)
        -> std::vector<uint8_t> {
        RecordingIOStream payloadIo;
        VulkanStream payloadStream(&payloadIo, snapFeatures);
        writePayload(payloadStream);
        payloadStream.commitWrite();

        const uint32_t packetLen = static_cast<uint32_t>(8 + payloadIo.bytes().size());
        std::vector<uint8_t> pkt(packetLen);
        std::memcpy(pkt.data(), &opcode, 4);
        std::memcpy(pkt.data() + 4, &packetLen, 4);
        if (!payloadIo.bytes().empty()) {
            std::memcpy(pkt.data() + 8, payloadIo.bytes().data(), payloadIo.bytes().size());
        }

        RecordingIOStream replyIo;
        const size_t consumed =
            decoder.decode(pkt.data(), pkt.size(), &replyIo, resources.get(), ctx);
        EXPECT_EQ(pkt.size(), consumed);
        return replyIo.bytes();
    };

    // 1. vkCreateInstance
    VkApplicationInfo snapAppInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "SnapshotDescriptorTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo snapInstCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &snapAppInfo,
    };
    auto reply = sendPacket(OP_vkCreateInstance, [&](VulkanStream& s) {
        marshal_VkInstanceCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &snapInstCi);
        s.putBe64(0);  // pAllocator
        s.putBe64(0);  // pInstance
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t instRaw = 0;
    VkResult vkRes = VK_ERROR_UNKNOWN;
    std::memcpy(&instRaw, reply.data(), sizeof(instRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(instRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);
    mBoxedInstance = reinterpret_cast<VkInstance>(instRaw);

    // 2. vkEnumeratePhysicalDevices (1 device)
    reply = sendPacket(OP_vkEnumeratePhysicalDevices, [&](VulkanStream& s) {
        s.write(&instRaw, sizeof(instRaw));
        s.putBe64(1);  // non-null pPhysicalDeviceCount
        uint32_t one = 1;
        s.write(&one, sizeof(one));
        s.putBe64(1);  // non-null pPhysicalDevices
        s.putBe64(0);  // placeholder
    });
    ASSERT_GE(reply.size(), 8 + 4 + 8 + 8 + sizeof(VkResult));
    uint64_t physDevRaw = 0;
    std::memcpy(&physDevRaw, reply.data() + 8 + 4 + 8, sizeof(physDevRaw));
    std::memcpy(&vkRes, reply.data() + 8 + 4 + 8 + 8, sizeof(vkRes));
    ASSERT_TRUE(vkRes == VK_SUCCESS || vkRes == VK_INCOMPLETE);

    // 3. vkCreateDevice
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo devCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qCi,
    };
    reply = sendPacket(OP_vkCreateDevice, [&](VulkanStream& s) {
        s.write(&physDevRaw, sizeof(physDevRaw));
        marshal_VkDeviceCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &devCi);
        s.putBe64(0);  // pAllocator
        s.putBe64(0);  // pDevice
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t devRaw = 0;
    std::memcpy(&devRaw, reply.data(), sizeof(devRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(devRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);
    mBoxedDevice = reinterpret_cast<VkDevice>(devRaw);

    // 4. vkCreateSampler
    VkSamplerCreateInfo samplerCi = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = 1.0f,
    };
    reply = sendPacket(OP_vkCreateSampler, [&](VulkanStream& s) {
        s.write(&devRaw, sizeof(devRaw));
        marshal_VkSamplerCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &samplerCi);
        s.putBe64(0);
        s.putBe64(0);
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t samplerRaw = 0;
    std::memcpy(&samplerRaw, reply.data(), sizeof(samplerRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(samplerRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);
    VkSampler boxedSampler = reinterpret_cast<VkSampler>(samplerRaw);

    // 5. vkCreateDescriptorSetLayout (1 sampler)
    VkDescriptorSetLayoutBinding samplerBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo samplerLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &samplerBinding,
    };
    reply = sendPacket(OP_vkCreateDescriptorSetLayout, [&](VulkanStream& s) {
        s.write(&devRaw, sizeof(devRaw));
        marshal_VkDescriptorSetLayoutCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &samplerLayoutCi);
        s.putBe64(0);
        s.putBe64(0);
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t layoutRaw = 0;
    std::memcpy(&layoutRaw, reply.data(), sizeof(layoutRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(layoutRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);

    // 6. vkCreateDescriptorPool (1 sampler, maxSets = 1)
    VkDescriptorPoolSize samplerPoolSize = {VK_DESCRIPTOR_TYPE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo samplerPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &samplerPoolSize,
    };
    reply = sendPacket(OP_vkCreateDescriptorPool, [&](VulkanStream& s) {
        s.write(&devRaw, sizeof(devRaw));
        marshal_VkDescriptorPoolCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &samplerPoolCi);
        s.putBe64(0);
        s.putBe64(0);
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t poolRaw = 0;
    std::memcpy(&poolRaw, reply.data(), sizeof(poolRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(poolRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);

    // 7. vkAllocateDescriptorSets (non-preallocated boxed set under batched mode -> pendingAlloc=0
    // on snapshot load!)
    VkDescriptorSetLayout boxedLayoutHandle = reinterpret_cast<VkDescriptorSetLayout>(layoutRaw);
    VkDescriptorSetAllocateInfo samplerAllocCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = reinterpret_cast<VkDescriptorPool>(poolRaw),
        .descriptorSetCount = 1,
        .pSetLayouts = &boxedLayoutHandle,
    };
    reply = sendPacket(OP_vkAllocateDescriptorSets, [&](VulkanStream& s) {
        s.write(&devRaw, sizeof(devRaw));
        marshal_VkDescriptorSetAllocateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &samplerAllocCi);
        s.putBe64(0);
    });
    ASSERT_GE(reply.size(), sizeof(uint64_t) + sizeof(VkResult));
    uint64_t setRaw = 0;
    std::memcpy(&setRaw, reply.data(), sizeof(setRaw));
    std::memcpy(&vkRes, reply.data() + sizeof(setRaw), sizeof(vkRes));
    ASSERT_EQ(VK_SUCCESS, vkRes);
    Boxed<VkDescriptorSet> boxedNonPreallocSet = Boxed<VkDescriptorSet>::fromRaw(setRaw);

    VkDescriptorImageInfo samplerWriteInfo = {
        .sampler = unbox_VkSampler(Boxed<VkSampler>(boxedSampler)),
    };
    VkWriteDescriptorSet samplerWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unbox_VkDescriptorSet(boxedNonPreallocSet),
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = &samplerWriteInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &samplerWrite, 0, nullptr);

    gfxstream::host::MemStream snapshotStream;
    ASSERT_TRUE(mState->save(&snapshotStream));

    // Destroy original objects cleanly before snapshot load (mirroring FrameBuffer::onLoad).
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
    mBoxedInstance = VK_NULL_HANDLE;

    ASSERT_TRUE(mState->load(&snapshotStream, logger));
    mBoxedDevice = reinterpret_cast<VkDevice>(devRaw);
    mBoxedInstance = reinterpret_cast<VkInstance>(instRaw);

    // Re-saving after load confirms the non-preallocated descriptor set write was unboxed and
    // restored onto the newly replayed host VkDescriptorSet.
    gfxstream::host::MemStream resavedStream;
    ASSERT_TRUE(mState->save(&resavedStream));
    auto resavedSets = parseSavedDescriptorSets(resavedStream, /*expectedBufferCount=*/0,
                                                /*expectedImageCount=*/0, /*expectedPoolCount=*/1);
    ASSERT_EQ(1u, resavedSets[setRaw].size());
    EXPECT_EQ(0u, resavedSets[setRaw][0].binding);
    EXPECT_EQ(0u, resavedSets[setRaw][0].arrayElement);
    EXPECT_EQ(boxedSampler, resavedSets[setRaw][0].imageInfo.sampler);
}

TEST_F(VkDecoderGlobalStateBindlessDescriptorTest,
       BatchedPoolCreateUnpatchedFallbackAndInlineUniformBlock) {
    // 1. on_vkCreateDescriptorPool mints preallocatedBoxedSets under batched mode.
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
    VkDescriptorPool rawBoxedPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedDevice, &poolCi, nullptr,
                                                            &rawBoxedPool));
    VkDescriptorPool unboxedPool = unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));

    uint32_t poolIdCount = 0;
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, nullptr);
    ASSERT_EQ(3u, poolIdCount);
    std::vector<uint64_t> poolIds(poolIdCount, 0);
    mState->on_vkCollectDescriptorPoolIdsGOOGLE(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                unboxedPool, &poolIdCount, poolIds.data());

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
    VkDescriptorSetLayout rawBoxedMixedLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &mixedLayoutCi, nullptr,
                                                     &rawBoxedMixedLayout));
    VkDescriptorSetLayout unboxedMixedLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedMixedLayout));

    // 3. Driver allocation failure does not corrupt pool accounting or boxed set mapping.
    uint32_t whichPool = 0;
    uint32_t pendingAlloc = 1;
    uint32_t writeStartIdx = 0;
    sFailNextAlloc = true;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1, &unboxedPool, 1, &unboxedMixedLayout,
        &poolIds[0], &whichPool, &pendingAlloc, &writeStartIdx, 0, nullptr);
    EXPECT_EQ(std::optional<UnboxedHandle>{kNullUnboxedHandle},
              sBoxedHandleManager.getUnderlying(Boxed<VkDescriptorSet>::fromRaw(poolIds[0])));

    sFailNextAlloc = false;
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1, &unboxedPool, 1, &unboxedMixedLayout,
        &poolIds[0], &whichPool, &pendingAlloc, &writeStartIdx, 0, nullptr);
    auto fallbackUnderlying =
        sBoxedHandleManager.getUnderlying(Boxed<VkDescriptorSet>::fromRaw(poolIds[0]));
    ASSERT_TRUE(fallbackUnderlying.has_value());
    ASSERT_NE(kNullUnboxedHandle, *fallbackUnderlying);
    VkDescriptorSet fallbackSet = fromUnboxedHandle<VkDescriptorSet>(*fallbackUnderlying);
    EXPECT_EQ(12u, sLastSeenDriverVarCount);

    // All 16 SAMPLED_IMAGE descriptors are now consumed (4 fixed + 12 variable); allocating 1 more
    // must fail with VK_ERROR_OUT_OF_POOL_MEMORY.
    uint32_t zeroVar = 0;
    VkDescriptorSetVariableDescriptorCountAllocateInfo varAi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pDescriptorCounts = &zeroVar,
    };
    VkDescriptorSetAllocateInfo checkAllocCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = &varAi,
        .descriptorPool = unboxedPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedMixedLayout,
    };
    VkDescriptorSet overflowSet = VK_NULL_HANDLE;
    EXPECT_EQ(VK_ERROR_OUT_OF_POOL_MEMORY,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &checkAllocCi, &overflowSet));

    // 4. Zero-count InlineUniformBlock write does not wrap into a higher binding or abort the
    // remaining writes in the batch.
    VkDescriptorSetLayoutBinding iubBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 0, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo iubLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = iubBindings,
    };
    VkDescriptorSetLayout rawBoxedIubLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &iubLayoutCi, nullptr,
                                                     &rawBoxedIubLayout));
    VkDescriptorSetLayout unboxedIubLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedIubLayout));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkFreeDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, unboxedPool, 1,
                                                          &fallbackSet));
    mState->on_vkQueueCommitDescriptorSetUpdatesGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1, &unboxedPool, 1, &unboxedIubLayout,
        &poolIds[0], &whichPool, &pendingAlloc, &writeStartIdx, 0, nullptr);
    auto iubUnderlying =
        sBoxedHandleManager.getUnderlying(Boxed<VkDescriptorSet>::fromRaw(poolIds[0]));
    ASSERT_TRUE(iubUnderlying.has_value());
    ASSERT_NE(kNullUnboxedHandle, *iubUnderlying);
    VkDescriptorSet iubSet = fromUnboxedHandle<VkDescriptorSet>(*iubUnderlying);

    VkImageCreateInfo imgCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {64, 64, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage rawBoxedImg = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &imgCi, nullptr, &rawBoxedImg));
    VkImage unboxedImg = unbox_VkImage(Boxed<VkImage>(rawBoxedImg));
    VkImageViewCreateInfo viewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = unboxedImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView rawBoxedView = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImageView(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &viewCi, nullptr,
                                                       &rawBoxedView));
    VkImageView unboxedView = unbox_VkImageView(Boxed<VkImageView>(rawBoxedView));

    uint8_t iubBytes[4] = {1, 2, 3, 4};
    VkWriteDescriptorSetInlineUniformBlock iubWriteNext = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK,
        .dataSize = 4,
        .pData = iubBytes,
    };
    VkDescriptorImageInfo imgInfo = {
        .imageView = unboxedView,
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
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 2,
                                      batchWrites, 0, nullptr);

    gfxstream::host::MemStream savedStream;
    ASSERT_TRUE(mState->save(&savedStream));
    auto savedSets = parseSavedDescriptorSets(savedStream, /*expectedBufferCount=*/0,
                                              /*expectedImageCount=*/1, /*expectedPoolCount=*/1);
    ASSERT_EQ(1u, savedSets[poolIds[0]].size());
    EXPECT_EQ(1u, savedSets[poolIds[0]][0].binding);
    EXPECT_EQ(1u, savedSets[poolIds[0]][0].arrayElement);
    EXPECT_EQ(rawBoxedView, savedSets[poolIds[0]][0].imageInfo.imageView);

    mState->on_vkDestroyImageView(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedView,
                                  nullptr);
    delete_VkImageView(Boxed<VkImageView>(rawBoxedView));
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedImg,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(rawBoxedImg));
    mState->on_vkDestroyDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                       unboxedPool, nullptr);
    delete_VkDescriptorPool(Boxed<VkDescriptorPool>(rawBoxedPool));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedMixedLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedMixedLayout));
    mState->on_vkDestroyDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedIubLayout, nullptr);
    delete_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(rawBoxedIubLayout));
}

class VkDecoderGlobalStateCmdBindDescriptorSetsTest : public ::testing::Test {
   protected:
    struct RecordedBind {
        VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        uint32_t firstSet = 0;
        std::vector<VkDescriptorSet> sets;
        std::vector<uint32_t> dynamicOffsets;
    };

    void runTrackingScenario(bool guestVulkanOnly, uint32_t graphicsFirstSet,
                             uint32_t computeFirstSet, uint32_t dynamicOffset) {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
        VulkanDispatch* globalVk =
            vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(globalVk, nullptr);

        const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

        RecordingGlobalState globalState;
        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VulkanEtc2Emulation.setEnabled(true);
        features.GuestVulkanOnly.setEnabled(guestVulkanOnly);
        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        auto vkEmu = VkEmulation::create(globalVk, &globalState, features);
        ASSERT_NE(vkEmu, nullptr);

        VkDecoderGlobalState::initialize(vkEmu.get());
        struct StateResetGuard {
            ~StateResetGuard() { VkDecoderGlobalState::reset(); }
        } stateResetGuard;
        VkDecoderGlobalState* state = VkDecoderGlobalState::get();
        ASSERT_NE(state, nullptr);

        RenderThreadInfoVk threadInfo;
        threadInfo.ctx_id = 1;
        gfxstream::base::BumpPool pool;

        constexpr uint32_t kGraphicsCb = 4301;
        constexpr uint32_t kComputeCb = 4302;
        ASSERT_TRUE(vkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kGraphicsCb,
                                               /*vulkanOnly=*/false,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1));
        ASSERT_TRUE(vkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kComputeCb,
                                               /*vulkanOnly=*/false,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1));
        struct CbCleanup {
            VkEmulation* emu;
            uint32_t cb1;
            uint32_t cb2;
            ~CbCleanup() {
                emu->teardownVkColorBuffer(cb2);
                emu->teardownVkColorBuffer(cb1);
            }
        } cbCleanup{vkEmu.get(), kGraphicsCb, kComputeCb};

        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "CmdBindDescriptorSetsTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        VkInstance boxedInstance = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                         &instanceCi, nullptr, &boxedInstance));
        VkDevice boxedDevice = VK_NULL_HANDLE;
        struct Cleanup {
            VkDecoderGlobalState* state;
            gfxstream::base::BumpPool* pool;
            VkInstance* boxedInstance;
            VkDevice* boxedDevice;
            ~Cleanup() {
                if (*boxedDevice != VK_NULL_HANDLE) {
                    state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                              nullptr);
                }
                if (*boxedInstance != VK_NULL_HANDLE) {
                    state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                                nullptr);
                }
            }
        } cleanup{state, &pool, &boxedInstance, &boxedDevice};

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, state->on_vkEnumeratePhysicalDevices(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedInstance,
                                  &physDevCount, physDevs.data()));
        VkPhysicalDevice boxedPhysDev = physDevs[0];

        // Force ETC2 GPU decompression emulation on even if the host ICD natively supports ETC2.
        VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(boxedInstance));
        ASSERT_NE(instanceVk, nullptr);
        static PFN_vkGetPhysicalDeviceFeatures sRealGetFeatures = nullptr;
        sRealGetFeatures = instanceVk->vkGetPhysicalDeviceFeatures;
        instanceVk->vkGetPhysicalDeviceFeatures = [](VkPhysicalDevice pd,
                                                     VkPhysicalDeviceFeatures* pFeatures) {
            if (sRealGetFeatures) {
                sRealGetFeatures(pd, pFeatures);
            } else {
                *pFeatures = {};
            }
            pFeatures->textureCompressionETC2 = VK_FALSE;
        };

        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedPhysDev, &deviceCi, nullptr,
                                                       &boxedDevice));

        VkQueue boxedQueue = VK_NULL_HANDLE;
        state->on_vkGetDeviceQueue(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, 0, 0,
                                   &boxedQueue);
        ASSERT_NE(VK_NULL_HANDLE, boxedQueue);

        static std::vector<RecordedBind> sBindCalls;
        sBindCalls.clear();

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkCmdBindDescriptorSets =
            [](VkCommandBuffer, VkPipelineBindPoint bindPoint, VkPipelineLayout layout,
               uint32_t firstSet, uint32_t descriptorSetCount,
               const VkDescriptorSet* pDescriptorSets, uint32_t dynamicOffsetCount,
               const uint32_t* pDynamicOffsets) {
                RecordedBind rec;
                rec.bindPoint = bindPoint;
                rec.layout = layout;
                rec.firstSet = firstSet;
                rec.sets.assign(pDescriptorSets, pDescriptorSets + descriptorSetCount);
                rec.dynamicOffsets.assign(pDynamicOffsets, pDynamicOffsets + dynamicOffsetCount);
                sBindCalls.push_back(std::move(rec));
            };
        deviceVk->vkCmdBindPipeline = [](VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {};
        deviceVk->vkCmdPipelineBarrier =
            [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
               uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t,
               const VkImageMemoryBarrier*) {};
        deviceVk->vkCmdPushConstants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags,
                                          uint32_t, uint32_t, const void*) {};
        deviceVk->vkCmdDispatch = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t) {};
        deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
            return VK_SUCCESS;
        };

        // Helper to create a real ColorBuffer-backed VkImageView.
        auto createColorBufferImageView = [&](uint32_t cbHandle) -> VkImageView {
            auto cbInfoOpt = vkEmu->getColorBufferInfo(cbHandle);
            EXPECT_TRUE(cbInfoOpt.has_value());
            VkExternalMemoryImageCreateInfo extImageCi = {
                .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                .handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(
                    vkEmu->getDefaultExternalMemoryHandleType()),
            };
            VkImageCreateInfo imgCi = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = (vkEmu->supportsExternalMemoryImport() && extImageCi.handleTypes != 0)
                             ? &extImageCi
                             : nullptr,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .extent = {64, 64, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = cbInfoOpt ? cbInfoOpt->imageCreateInfoShallow.tiling
                                    : VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            };
            VkImage boxedImg = VK_NULL_HANDLE;
            EXPECT_EQ(VK_SUCCESS, state->on_vkCreateImage(&pool, kInvalidSnapshotApiCallHandle,
                                                          boxedDevice, &imgCi, nullptr, &boxedImg));
            VkImage unboxedImg = unbox_VkImage(Boxed<VkImage>(boxedImg));

            VkMemoryDedicatedAllocateInfo dedicatedAi = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                .image = unboxedImg,
            };
            VkImportColorBufferGOOGLE importCb = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
                .pNext = (cbInfoOpt && cbInfoOpt->memory.dedicatedAllocation) ? &dedicatedAi
                                                                              : nullptr,
                .colorBuffer = cbHandle,
            };
            VkMemoryAllocateInfo memAi = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = &importCb,
                .allocationSize = cbInfoOpt ? cbInfoOpt->memory.size : 4096,
                .memoryTypeIndex = 0,
            };
            VkDeviceMemory boxedMem = VK_NULL_HANDLE;
            EXPECT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                             boxedDevice, &memAi, nullptr,
                                                             &boxedMem));
            EXPECT_EQ(VK_SUCCESS,
                      state->on_vkBindImageMemory(
                          &pool, kInvalidSnapshotApiCallHandle, boxedDevice, unboxedImg,
                          unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem)), 0));
            VkImageViewCreateInfo viewCi = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = unbox_VkImage(Boxed<VkImage>(boxedImg)),
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            VkImageView boxedView = VK_NULL_HANDLE;
            EXPECT_EQ(VK_SUCCESS, state->on_vkCreateImageView(&pool, kInvalidSnapshotApiCallHandle,
                                                              boxedDevice, &viewCi, nullptr,
                                                              &boxedView));
            return unbox_VkImageView(Boxed<VkImageView>(boxedView));
        };

        VkImageView graphicsView = createColorBufferImageView(kGraphicsCb);
        VkImageView computeView = createColorBufferImageView(kComputeCb);

        // Create and back an emulated ETC2 image whose barrier triggers GPU decompression +
        // compute pipeline/descriptor rebinding.
        VkImageCreateInfo etc2Ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
            .extent = {4, 4, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage boxedEtc2Img = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateImage(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, &etc2Ci, nullptr,
                                                      &boxedEtc2Img));
        VkImage unboxedEtc2Img = unbox_VkImage(Boxed<VkImage>(boxedEtc2Img));
        VkMemoryRequirements etc2MemReqs = {};
        state->on_vkGetImageMemoryRequirements(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                               unboxedEtc2Img, &etc2MemReqs);
        uint32_t etc2MemTypeIdx = UINT32_MAX;
        for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; ++i) {
            if (etc2MemReqs.memoryTypeBits & (1u << i)) {
                etc2MemTypeIdx = i;
                break;
            }
        }
        ASSERT_NE(UINT32_MAX, etc2MemTypeIdx);
        VkMemoryAllocateInfo etc2MemAi = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = etc2MemReqs.size,
            .memoryTypeIndex = etc2MemTypeIdx,
        };
        VkDeviceMemory boxedEtc2Mem = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                         boxedDevice, &etc2MemAi, nullptr,
                                                         &boxedEtc2Mem));
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkBindImageMemory(
                      &pool, kInvalidSnapshotApiCallHandle, boxedDevice, unboxedEtc2Img,
                      unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedEtc2Mem)), 0));

        // Create descriptor sets bound to the two ColorBuffer image views.
        VkDescriptorSetLayoutBinding binding = {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_ALL,
        };
        VkDescriptorSetLayoutCreateInfo setLayoutCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &binding,
        };
        VkDescriptorSetLayout boxedSetLayout = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDescriptorSetLayout(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &setLayoutCi,
                                  nullptr, &boxedSetLayout));
        VkDescriptorSetLayout unboxedSetLayout =
            unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSetLayout));

        VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2};
        VkDescriptorPoolCreateInfo poolCi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 2,
            .poolSizeCount = 1,
            .pPoolSizes = &poolSize,
        };
        VkDescriptorPool boxedDescPool = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDescriptorPool(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &poolCi,
                                  nullptr, &boxedDescPool));
        VkDescriptorPool unboxedDescPool =
            unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDescPool));

        VkDescriptorSetLayout setLayouts[2] = {unboxedSetLayout, unboxedSetLayout};
        VkDescriptorSetAllocateInfo setAi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = unboxedDescPool,
            .descriptorSetCount = 2,
            .pSetLayouts = setLayouts,
        };
        VkDescriptorSet boxedSets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateDescriptorSets(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &setAi,
                                  boxedSets));
        VkDescriptorSet graphicsSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[0]));
        VkDescriptorSet computeSet = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[1]));

        VkDescriptorImageInfo imgInfos[2] = {
            {.imageView = graphicsView, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {.imageView = computeView, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        VkWriteDescriptorSet writes[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = graphicsSet,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &imgInfos[0],
            },
            {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = computeSet,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &imgInfos[1],
            },
        };
        state->on_vkUpdateDescriptorSets(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, 2,
                                         writes, 0, nullptr);

        // Create two pipeline layouts and a compute pipeline so ETC2 rebinding is active.
        VkPipelineLayoutCreateInfo pipeLayoutCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        };
        VkPipelineLayout boxedGraphicsLayout = VK_NULL_HANDLE;
        VkPipelineLayout boxedComputeLayout = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreatePipelineLayout(&pool, kInvalidSnapshotApiCallHandle,
                                                               boxedDevice, &pipeLayoutCi, nullptr,
                                                               &boxedGraphicsLayout));
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreatePipelineLayout(&pool, kInvalidSnapshotApiCallHandle,
                                                               boxedDevice, &pipeLayoutCi, nullptr,
                                                               &boxedComputeLayout));
        VkPipelineLayout graphicsLayout =
            unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedGraphicsLayout));
        VkPipelineLayout computeLayout =
            unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedComputeLayout));

        VkShaderModuleCreateInfo shaderCi = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(kEmptyComputeShader),
            .pCode = kEmptyComputeShader,
        };
        VkShaderModule boxedShader = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateShaderModule(&pool, kInvalidSnapshotApiCallHandle,
                                                             boxedDevice, &shaderCi, nullptr,
                                                             &boxedShader));
        VkComputePipelineCreateInfo computePipeCi = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage =
                {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = unbox_VkShaderModule(Boxed<VkShaderModule>(boxedShader)),
                    .pName = "main",
                },
            .layout = computeLayout,
        };
        VkPipeline boxedComputePipeline = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateComputePipelines(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, VK_NULL_HANDLE,
                                  1, &computePipeCi, nullptr, &boxedComputePipeline));
        VkPipeline computePipeline = unbox_VkPipeline(Boxed<VkPipeline>(boxedComputePipeline));

        VkCommandPoolCreateInfo cmdPoolCi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = 0,
        };
        VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateCommandPool(&pool, kInvalidSnapshotApiCallHandle,
                                                            boxedDevice, &cmdPoolCi, nullptr,
                                                            &boxedCmdPool));
        VkCommandBufferAllocateInfo cmdBufAi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool)),
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateCommandBuffers(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedDevice, &cmdBufAi,
                                  &boxedCmdBuf));
        VkCommandBuffer unboxedCmdBuf =
            unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));

        state->on_vkCmdBindPipeline(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);

        // 1. Bind graphics descriptor set: forwarded to driver, NEVER saved as compute state for
        // ETC2 rebind, tracked in allDescriptorSets ONLY when !GuestVulkanOnly.
        state->on_vkCmdBindDescriptorSets(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                          VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsLayout,
                                          graphicsFirstSet, /*descriptorSetCount=*/1, &graphicsSet,
                                          /*dynamicOffsetCount=*/1, &dynamicOffset);
        ASSERT_EQ(1u, sBindCalls.size());
        EXPECT_EQ(VK_PIPELINE_BIND_POINT_GRAPHICS, sBindCalls[0].bindPoint);
        EXPECT_EQ(graphicsLayout, sBindCalls[0].layout);

        sBindCalls.clear();
        VkImageMemoryBarrier etc2Barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = unboxedEtc2Img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        state->on_vkCmdPipelineBarrier(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                       nullptr, 1, &etc2Barrier);
        // ETC2 decompression ran (calling vkCmdBindDescriptorSets internally for its own layout),
        // and did NOT rebind graphicsLayout/graphicsSet.
        ASSERT_FALSE(sBindCalls.empty());
        for (const auto& call : sBindCalls) {
            EXPECT_NE(graphicsLayout, call.layout);
            EXPECT_THAT(call.sets, ::testing::Not(::testing::Contains(graphicsSet)));
        }

        // 2. Bind compute descriptor set: forwarded to driver AND saved for ETC2 rebind in BOTH
        // modes.
        sBindCalls.clear();
        state->on_vkCmdBindDescriptorSets(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                          VK_PIPELINE_BIND_POINT_COMPUTE, computeLayout,
                                          computeFirstSet, /*descriptorSetCount=*/1, &computeSet,
                                          /*dynamicOffsetCount=*/1, &dynamicOffset);
        ASSERT_EQ(1u, sBindCalls.size());
        EXPECT_EQ(VK_PIPELINE_BIND_POINT_COMPUTE, sBindCalls[0].bindPoint);
        EXPECT_EQ(computeLayout, sBindCalls[0].layout);

        sBindCalls.clear();
        state->on_vkCmdPipelineBarrier(&pool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                       nullptr, 1, &etc2Barrier);
        ASSERT_GE(sBindCalls.size(), 2u);
        const RecordedBind& rebind = sBindCalls.back();
        EXPECT_EQ(VK_PIPELINE_BIND_POINT_COMPUTE, rebind.bindPoint);
        EXPECT_EQ(computeLayout, rebind.layout);
        EXPECT_EQ(computeFirstSet, rebind.firstSet);
        EXPECT_THAT(rebind.sets, ::testing::ElementsAre(computeSet));
        EXPECT_THAT(rebind.dynamicOffsets, ::testing::ElementsAre(dynamicOffset));

        // 3. Submit command buffer to observe allDescriptorSets ColorBuffer tracking.
        globalState.clearInvalidatedColorBuffers();
        VkSubmitInfo submitInfo = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &unboxedCmdBuf,
        };
        ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedQueue, 1, &submitInfo, VK_NULL_HANDLE));
        if (guestVulkanOnly) {
            EXPECT_THAT(globalState.invalidatedColorBuffers(), ::testing::IsEmpty());
        } else {
            EXPECT_THAT(globalState.invalidatedColorBuffers(),
                        ::testing::UnorderedElementsAre(kGraphicsCb, kComputeCb));
        }

        state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
        boxedDevice = VK_NULL_HANDLE;
        state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
        boxedInstance = VK_NULL_HANDLE;
        EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
    }
};

TEST_F(VkDecoderGlobalStateCmdBindDescriptorSetsTest,
       GuestVulkanOnlySkipsAllDescriptorSetsAndGraphicsTracking) {
    runTrackingScenario(/*guestVulkanOnly=*/true, /*graphicsFirstSet=*/0, /*computeFirstSet=*/2,
                        /*dynamicOffset=*/64);
}

TEST_F(VkDecoderGlobalStateCmdBindDescriptorSetsTest,
       DefaultModeTracksAllDescriptorSetsForGraphicsAndCompute) {
    runTrackingScenario(/*guestVulkanOnly=*/false, /*graphicsFirstSet=*/1, /*computeFirstSet=*/3,
                        /*dynamicOffset=*/128);
}

class VkDecoderGlobalStateMemoryMapRedactionTest : public VkDecoderGlobalStateTest {
   protected:
    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        VkDecoderGlobalStateTest::SetUp();
        createInstanceAndDevice();

        VkPhysicalDeviceMemoryProperties memProps = {};
        mState->on_vkGetPhysicalDeviceMemoryProperties(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedPhysDev, &memProps);
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                mHostVisibleMemTypeIdx = i;
                break;
            }
        }
        ASSERT_NE(UINT32_MAX, mHostVisibleMemTypeIdx);

        sNextMemId = 0xb001'0000ULL;
        sNextMappedPtr = nullptr;

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
        deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*,
                                        const VkAllocationCallbacks*,
                                        VkDeviceMemory* pMemory) -> VkResult {
            *pMemory = reinterpret_cast<VkDeviceMemory>(sNextMemId++);
            return VK_SUCCESS;
        };
        deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
        deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                                   VkMemoryMapFlags, void** ppData) -> VkResult {
            *ppData = sNextMappedPtr;
            return VK_SUCCESS;
        };
        deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    }

    void TearDown() override {
        VkDecoderGlobalStateTest::TearDown();
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    VkDeviceMemory allocateMockMemory(VkDeviceSize size, void* hostPtr, bool createUnmapped) {
        sNextMappedPtr = hostPtr;
        VkCreateBlobGOOGLE blobInfo = {
            .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
            .pNext = nullptr,
            .blobMem = STREAM_BLOB_MEM_HOST3D,
            .blobFlags = 0,
            .blobId = ++mNextBlobId,
        };
        VkMemoryAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = createUnmapped ? &blobInfo : nullptr,
            .allocationSize = size,
            .memoryTypeIndex = mHostVisibleMemTypeIdx,
        };
        VkDeviceMemory boxedMem = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, &allocInfo, nullptr,
                                                          &boxedMem));
        return unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMem));
    }

    uint64_t mBaselineHandles = 0;
    uint32_t mHostVisibleMemTypeIdx = UINT32_MAX;
    uint64_t mNextBlobId = 8000;
    static inline uint64_t sNextMemId = 0xb001'0000ULL;
    static inline void* sNextMappedPtr = nullptr;
};

TEST_F(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemoryReturnsSentinelInsteadOfHostVa) {
    constexpr VkDeviceSize kMemorySize = 256;
    alignas(16) uint8_t backing[kMemorySize] = {};
    const VkDeviceMemory mappedMemory =
        allocateMockMemory(kMemorySize, backing, /*createUnmapped=*/false);
    const VkDeviceMemory unmappedMemory =
        allocateMockMemory(kMemorySize, nullptr, /*createUnmapped=*/true);
    const VkDeviceMemory unknownMemory = reinterpret_cast<VkDeviceMemory>(0xb099'0000ULL);
    void* const expectedSentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(1));

    // Offset 0 returns a non-null sentinel instead of the backing host pointer.
    void* outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                 mBoxedDevice, mappedMemory, /*offset=*/0,
                                                 kMemorySize, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing), outData);

    // Non-zero offsets within [0, kMemorySize] also return the sentinel.
    outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                 mBoxedDevice, mappedMemory, /*offset=*/64,
                                                 /*size=*/64, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing + 64), outData);

    outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                 mBoxedDevice, mappedMemory, kMemorySize,
                                                 /*size=*/0, /*flags=*/0, &outData));
    EXPECT_EQ(expectedSentinel, outData);

    // Internal host pointer lookup must remain intact for host-side consumers.
    EXPECT_EQ(backing, mState->getMappedHostPointer(mappedMemory));

    // Invalid inputs fail without overwriting *ppData.
    void* const untouched = reinterpret_cast<void*>(static_cast<uintptr_t>(0xdead));
    outData = untouched;
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                     mappedMemory, kMemorySize + 1, /*size=*/1, /*flags=*/0,
                                     &outData));
    EXPECT_EQ(untouched, outData);

    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                     mappedMemory, /*offset=*/0, kMemorySize, /*flags=*/0,
                                     nullptr));
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                     unmappedMemory, /*offset=*/0, kMemorySize, /*flags=*/0,
                                     &outData));
    EXPECT_EQ(untouched, outData);
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                     unknownMemory, /*offset=*/0, kMemorySize, /*flags=*/0,
                                     &outData));
    EXPECT_EQ(untouched, outData);
}

TEST_F(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemory2ReturnsSentinelInsteadOfHostVa) {
    constexpr VkDeviceSize kMemorySize = 256;
    alignas(16) uint8_t backing[kMemorySize] = {};
    const VkDeviceMemory mappedMemory =
        allocateMockMemory(kMemorySize, backing, /*createUnmapped=*/false);
    void* const expectedSentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(1));

    VkMemoryMapInfo mapInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO,
        .pNext = nullptr,
        .flags = 0,
        .memory = mappedMemory,
        .offset = 32,
        .size = 64,
    };
    void* outData = nullptr;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemory2(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &mapInfo, &outData));
    EXPECT_EQ(expectedSentinel, outData);
    EXPECT_NE(static_cast<void*>(backing + 32), outData);

    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory2(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr,
                                      &outData));
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory2(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &mapInfo,
                                      nullptr));

    mapInfo.offset = kMemorySize + 1;
    void* const untouched = reinterpret_cast<void*>(static_cast<uintptr_t>(0xbeef));
    outData = untouched;
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemory2(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &mapInfo,
                                      &outData));
    EXPECT_EQ(untouched, outData);
}

TEST_F(VkDecoderGlobalStateMemoryMapRedactionTest, MapMemoryIntoAddressSpaceStripsUpperHostVaBits) {
    struct DeallocEntry {
        void* context;
        uint64_t gpa;
        address_space_device_deallocation_callback_t cb;
    };
    static std::unordered_map<uint64_t, void*> sMappedHvas;
    static std::vector<DeallocEntry> sDeallocCallbacks;
    sMappedHvas.clear();
    sDeallocCallbacks.clear();

    const gfxstream_vm_ops prevVmOps = get_gfxstream_vm_operations();
    const address_space_device_control_ops prevAsgOps = get_gfxstream_address_space_ops();
    struct OpsRestoreGuard {
        gfxstream_vm_ops vmOps;
        address_space_device_control_ops asgOps;
        ~OpsRestoreGuard() {
            for (const auto& entry : sDeallocCallbacks) {
                if (entry.cb) {
                    entry.cb(entry.context, entry.gpa);
                }
            }
            sDeallocCallbacks.clear();
            sMappedHvas.clear();
            set_gfxstream_address_space_ops(asgOps);
            set_gfxstream_vm_operations(vmOps);
        }
    } opsRestoreGuard{prevVmOps, prevAsgOps};

    gfxstream_vm_ops testVmOps = prevVmOps;
    testVmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t) { sMappedHvas[gpa] = hva; };
    testVmOps.unmap_user_memory = [](uint64_t, uint64_t) {};
    set_gfxstream_vm_operations(testVmOps);

    address_space_device_control_ops testAsgOps = prevAsgOps;
    testAsgOps.register_deallocation_callback =
        [](void* context, uint64_t gpa, address_space_device_deallocation_callback_t cb) {
            sDeallocCallbacks.push_back({context, gpa, cb});
        };
    set_gfxstream_address_space_ops(testAsgOps);

    constexpr uintptr_t kBaseA = sizeof(uintptr_t) >= 8
                                     ? static_cast<uintptr_t>(0x7f12'3456'0000ULL)
                                     : static_cast<uintptr_t>(0x1234'0000ULL);
    constexpr uintptr_t kBaseB = sizeof(uintptr_t) >= 8
                                     ? static_cast<uintptr_t>(0x5555'abcd'0000ULL)
                                     : static_cast<uintptr_t>(0x5678'0000ULL);
    void* const alignedHostPtr = reinterpret_cast<void*>(kBaseA);
    void* const unalignedHostPtrA = reinterpret_cast<void*>(kBaseA + 0x240);
    void* const unalignedHostPtrB = reinterpret_cast<void*>(kBaseB + 0x240);

    const VkDeviceMemory alignedMem =
        allocateMockMemory(4096, alignedHostPtr, /*createUnmapped=*/false);
    const VkDeviceMemory unalignedMemA =
        allocateMockMemory(4096, unalignedHostPtrA, /*createUnmapped=*/false);
    const VkDeviceMemory unalignedMemB =
        allocateMockMemory(4096, unalignedHostPtrB, /*createUnmapped=*/false);

    // Null pAddress fails safely without crashing.
    EXPECT_EQ(VK_ERROR_MEMORY_MAP_FAILED,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, alignedMem, nullptr));

    // Page-aligned memory returns sub-page offset 0 with all upper host VA bits stripped.
    constexpr uint64_t kGpaAligned = 0x2000'0000ULL;
    uint64_t address = kGpaAligned;
    EXPECT_EQ(VK_SUCCESS,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, alignedMem, &address));
    EXPECT_EQ(0ULL, address);
    EXPECT_EQ(alignedHostPtr, sMappedHvas[kGpaAligned]);

    // Unaligned memories with different upper host VAs and the same sub-page offset return only
    // that offset relative to pageAlignedHva (no upper host VA bits leaked).
    constexpr uint64_t kGpaA = 0x3000'0000ULL;
    constexpr uint64_t kGpaB = 0x3100'0000ULL;
    uint64_t unalignedAddressA = kGpaA;
    uint64_t unalignedAddressB = kGpaB;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unalignedMemA,
                              &unalignedAddressA));
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unalignedMemB,
                              &unalignedAddressB));
    EXPECT_EQ(0x240ULL, unalignedAddressA);
    EXPECT_EQ(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(unalignedHostPtrA) -
                                    reinterpret_cast<uintptr_t>(sMappedHvas[kGpaA])),
              unalignedAddressA);
    EXPECT_EQ(unalignedAddressA, unalignedAddressB);

    // Unknown memory returns error and leaves *pAddress untouched.
    const VkDeviceMemory unknownMem = reinterpret_cast<VkDeviceMemory>(0xb099'0000ULL);
    uint64_t unknownAddress = 0x4000'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, unknownMem,
                                                           &unknownAddress));
    EXPECT_EQ(0x4000'0000ULL, unknownAddress);
}

TEST(VkDecoderSeqnoBackoffTest, WaitsWithSleepBackoffAndResumesWhenSeqnoAdvances) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* vk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(vk, nullptr);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.VulkanQueueSubmitWithCommands.setEnabled(true);
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
    auto vkEmu = VkEmulation::create(vk, {}, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct StateResetGuard {
        ~StateResetGuard() { VkDecoderGlobalState::reset(); }
    } stateResetGuard;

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

class VkDecoderGlobalStateExportFenceRecycleTest : public VkDecoderGlobalStateTest {
   protected:
    struct DeviceRig {
        VkDevice boxedDevice = VK_NULL_HANDLE;
        VkDevice unboxedDevice = VK_NULL_HANDLE;
        VkQueue boxedQueue = VK_NULL_HANDLE;
    };

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        VkDecoderGlobalStateTest::SetUp();
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sNextFence = 0x4210'0000ULL;
            sNextSemaphore = 0x4220'0000ULL;
            sForcedNextFence = VK_NULL_HANDLE;
            sSignaledFences.clear();
            sCreatedFences.clear();
            sDestroyedFences.clear();
            sDestroyedSemaphores.clear();
            sWaitedDeviceFences.clear();
            sRealDestroyDevice.clear();
            sDeviceDestroyed.store(false);
            sUsedAfterDeviceDestroy.store(false);
            sWaitHook = nullptr;
        }
    }

    void TearDown() override {
        for (auto& rig : mExtraDevices) {
            if (rig.boxedDevice != VK_NULL_HANDLE) {
                mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice,
                                           nullptr);
                rig.boxedDevice = VK_NULL_HANDLE;
            }
        }
        mExtraDevices.clear();
        VkDecoderGlobalStateTest::TearDown();
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sRealDestroyDevice.clear();
            sWaitHook = nullptr;
        }
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    void ensureInstanceAndPhysDev() {
        if (mBoxedInstance != VK_NULL_HANDLE) {
            return;
        }
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "ExportFenceRecycleTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                          &instanceCi, nullptr, &mBoxedInstance));
        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
    }

    DeviceRig createMockedDevice(uint32_t contextId) {
        ensureInstanceAndPhysDev();
        mThreadInfo->ctx_id = contextId;

        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        DeviceRig rig;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedPhysDev, &deviceCi, nullptr,
                                                        &rig.boxedDevice));
        rig.unboxedDevice = unbox_VkDevice(Boxed<VkDevice>(rig.boxedDevice));
        mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, 0, 0,
                                    &rig.boxedQueue);

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(rig.boxedDevice));
        EXPECT_NE(nullptr, deviceVk);
        if (deviceVk) {
            {
                std::lock_guard<std::mutex> lock(sFakeMutex);
                sRealDestroyDevice[rig.unboxedDevice] =
                    deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;
            }
            deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
            deviceVk->vkDestroyDevice = &fakeDestroyDevice;
            deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
            deviceVk->vkCreateFence = &fakeCreateFence;
            deviceVk->vkDestroyFence = &fakeDestroyFence;
            deviceVk->vkGetFenceStatus = &fakeGetFenceStatus;
            deviceVk->vkResetFences = &fakeResetFences;
            deviceVk->vkWaitForFences = &fakeWaitForFences;
            deviceVk->vkCreateSemaphore = &fakeCreateSemaphore;
            deviceVk->vkDestroySemaphore = &fakeDestroySemaphore;
            deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*,
                                         VkFence) -> VkResult { return VK_SUCCESS; };
        }
        return rig;
    }

    Boxed<VkFence> createFence(VkDevice boxedDevice, bool exportSyncFd, bool signaled = false) {
        VkExportFenceCreateInfo exportCi = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkFenceCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = exportSyncFd ? &exportCi : nullptr,
            .flags = signaled ? VK_FENCE_CREATE_SIGNALED_BIT : 0u,
        };
        VkFence rawFence = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDevice, &createInfo, nullptr,
                                                       &rawFence));
        return Boxed<VkFence>(rawFence);
    }

    void destroyFence(VkDevice boxedDevice, Boxed<VkFence> boxedFence) {
        mState->on_vkDestroyFence(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                  try_unbox_VkFence(boxedFence), nullptr);
        delete_VkFence(boxedFence);
    }

    Boxed<VkSemaphore> createSemaphore(VkDevice boxedDevice) {
        VkSemaphoreCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        };
        VkSemaphore rawSem = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                           boxedDevice, &ci, nullptr, &rawSem));
        return Boxed<VkSemaphore>(rawSem);
    }

    void destroySemaphore(VkDevice boxedDevice, Boxed<VkSemaphore> boxedSem) {
        mState->on_vkDestroySemaphore(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                      try_unbox_VkSemaphore(boxedSem), nullptr);
        delete_VkSemaphore(boxedSem);
    }

    void submitSignalSemaphore(VkQueue boxedQueue, VkSemaphore unboxedSem,
                               VkFence unboxedFence = VK_NULL_HANDLE) {
        VkSubmitInfo submitInfo = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &unboxedSem,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       boxedQueue, 1, &submitInfo, unboxedFence));
    }

    // Triggers DeviceOpTracker::PollAndProcessGarbage() via public semaphore destroy so completed
    // op entries drop their internal fenceLifetime references.
    void pollDeviceOpTracker(VkDevice boxedDevice, VkQueue boxedQueue) {
        Boxed<VkSemaphore> dummySem = createSemaphore(boxedDevice);
        destroySemaphore(boxedDevice, dummySem);
        // If no pending ops were on dummySem, submit+destroy ensures PollAndProcessGarbage ran.
        Boxed<VkSemaphore> dummySem2 = createSemaphore(boxedDevice);
        Boxed<VkFence> dummyFence = createFence(boxedDevice, /*exportSyncFd=*/false,
                                                /*signaled=*/false);
        VkFence unboxedDummyFence = unbox_VkFence(dummyFence);
        submitSignalSemaphore(boxedQueue, unbox_VkSemaphore(dummySem2), unboxedDummyFence);
        destroySemaphore(boxedDevice, dummySem2);
        signalFence(unboxedDummyFence);
        destroyFence(boxedDevice, dummyFence);
    }

    static void signalFence(VkFence fence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sSignaledFences.insert(fence);
    }

    static VkFence lastCreatedFence() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sCreatedFences.empty() ? VK_NULL_HANDLE : sCreatedFences.back();
    }

    static void clearWaitedFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sWaitedDeviceFences.clear();
    }

    static std::vector<std::pair<VkDevice, VkFence>> waitedDeviceFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sWaitedDeviceFences;
    }

    static std::vector<VkFence> destroyedFences() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sDestroyedFences;
    }

    static std::vector<VkSemaphore> destroyedSemaphores() {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sDestroyedSemaphores;
    }

    static void fakeDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
        PFN_vkDestroyDevice realDestroy = nullptr;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            auto it = sRealDestroyDevice.find(device);
            if (it != sRealDestroyDevice.end()) {
                realDestroy = it->second;
                sRealDestroyDevice.erase(it);
            }
        }
        sDeviceDestroyed.store(true, std::memory_order_seq_cst);
        if (realDestroy) {
            realDestroy(device, pAllocator);
        }
    }

    static VkResult fakeCreateFence(VkDevice, const VkFenceCreateInfo* pCreateInfo,
                                    const VkAllocationCallbacks*, VkFence* pFence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        if (sForcedNextFence != VK_NULL_HANDLE) {
            *pFence = sForcedNextFence;
            sForcedNextFence = VK_NULL_HANDLE;
        } else {
            *pFence = reinterpret_cast<VkFence>(sNextFence++);
        }
        sCreatedFences.push_back(*pFence);
        if (pCreateInfo && (pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT)) {
            sSignaledFences.insert(*pFence);
        }
        return VK_SUCCESS;
    }

    static void fakeDestroyFence(VkDevice, VkFence fence, const VkAllocationCallbacks*) {
        if (sDeviceDestroyed.load(std::memory_order_seq_cst)) {
            sUsedAfterDeviceDestroy.store(true, std::memory_order_seq_cst);
        }
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sDestroyedFences.push_back(fence);
        sSignaledFences.erase(fence);
    }

    static VkResult fakeGetFenceStatus(VkDevice, VkFence fence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        return sSignaledFences.count(fence) ? VK_SUCCESS : VK_NOT_READY;
    }

    static VkResult fakeResetFences(VkDevice, uint32_t count, const VkFence* pFences) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        for (uint32_t i = 0; i < count; ++i) {
            sSignaledFences.erase(pFences[i]);
        }
        return VK_SUCCESS;
    }

    static VkResult fakeWaitForFences(VkDevice device, uint32_t count, const VkFence* pFences,
                                      VkBool32, uint64_t) {
        std::function<VkResult(VkDevice, VkFence)> hook;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            for (uint32_t i = 0; i < count; ++i) {
                sWaitedDeviceFences.emplace_back(device, pFences[i]);
            }
            hook = sWaitHook;
        }
        if (hook && count > 0) {
            return hook(device, pFences[0]);
        }
        return VK_SUCCESS;
    }

    static VkResult fakeCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*,
                                        const VkAllocationCallbacks*, VkSemaphore* pSemaphore) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        *pSemaphore = reinterpret_cast<VkSemaphore>(sNextSemaphore++);
        return VK_SUCCESS;
    }

    static void fakeDestroySemaphore(VkDevice, VkSemaphore sem, const VkAllocationCallbacks*) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sDestroyedSemaphores.push_back(sem);
    }

    uint64_t mBaselineHandles = 0;
    std::vector<DeviceRig> mExtraDevices;

    static inline std::mutex sFakeMutex;
    static inline uint64_t sNextFence = 0x4210'0000ULL;
    static inline uint64_t sNextSemaphore = 0x4220'0000ULL;
    static inline VkFence sForcedNextFence = VK_NULL_HANDLE;
    static inline std::unordered_set<VkFence> sSignaledFences;
    static inline std::vector<VkFence> sCreatedFences;
    static inline std::vector<VkFence> sDestroyedFences;
    static inline std::vector<VkSemaphore> sDestroyedSemaphores;
    static inline std::vector<std::pair<VkDevice, VkFence>> sWaitedDeviceFences;
    static inline std::unordered_map<VkDevice, PFN_vkDestroyDevice> sRealDestroyDevice;
    static inline std::atomic<bool> sDeviceDestroyed{false};
    static inline std::atomic<bool> sUsedAfterDeviceDestroy{false};
    static inline std::function<VkResult(VkDevice, VkFence)> sWaitHook;
};

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest, DefersRecycleUntilExportWaitCompletes) {
    DeviceRig rig = createMockedDevice(/*contextId=*/1u);
    mBoxedDevice = rig.boxedDevice;

    constexpr int kExtraDeferredFences = 32;
    constexpr uint64_t kSyncId = 0x4202'0000ULL;

    std::vector<Boxed<VkFence>> boxedFences;
    std::vector<VkFence> resetList;
    std::vector<Boxed<VkSemaphore>> boxedSems;

    Boxed<VkFence> boxedOrigFence = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence origFence = unbox_VkFence(boxedOrigFence);
    Boxed<VkSemaphore> origSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(origSem), origFence);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(origSem), kSyncId));
    boxedFences.push_back(boxedOrigFence);
    resetList.push_back(origFence);
    boxedSems.push_back(origSem);

    for (int i = 0; i < kExtraDeferredFences; ++i) {
        Boxed<VkFence> extraBoxed = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
        VkFence extraFence = unbox_VkFence(extraBoxed);
        Boxed<VkSemaphore> extraSem = createSemaphore(rig.boxedDevice);
        submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(extraSem), extraFence);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice,
                                  unbox_VkSemaphore(extraSem), kSyncId + 1 + i));
        boxedFences.push_back(extraBoxed);
        resetList.push_back(extraFence);
        boxedSems.push_back(extraSem);
    }

    Boxed<VkFence> boxedNormalFence =
        createFence(rig.boxedDevice, /*exportSyncFd=*/true, /*signaled=*/true);
    VkFence normalFence = unbox_VkFence(boxedNormalFence);
    boxedFences.push_back(boxedNormalFence);
    resetList.push_back(normalFence);

    // Mark origFence and all extra fences signaled before reset so any pooled fence would be
    // immediately reusable if not deferred.
    for (VkFence f : resetList) {
        signalFence(f);
    }

    // Reset all external fences in one call so inserting replacements forces mFenceInfo to rehash.
    EXPECT_EQ(VK_SUCCESS, mState->on_vkResetFences(&mPool, kInvalidSnapshotApiCallHandle,
                                                   rig.boxedDevice,
                                                   static_cast<uint32_t>(resetList.size()),
                                                   resetList.data()));

    // First exportable fence create pops normalFence (which had 0 pending export waits).
    Boxed<VkFence> recycled1 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(normalFence, unbox_VkFence(recycled1));

    // Second exportable fence create must NOT reuse origFence while its export wait is pending.
    Boxed<VkFence> recycled2 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_NE(origFence, unbox_VkFence(recycled2));

    // Once the exported semaphore sync wait completes, origFence is recycled into the pool.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::ElementsAre(std::make_pair(rig.unboxedDevice,
                                                                            origFence)));

    Boxed<VkFence> recycled3 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(origFence, unbox_VkFence(recycled3));

    destroyFence(rig.boxedDevice, recycled1);
    destroyFence(rig.boxedDevice, recycled2);
    destroyFence(rig.boxedDevice, recycled3);
    for (auto sem : boxedSems) {
        destroySemaphore(rig.boxedDevice, sem);
    }
    for (auto fence : boxedFences) {
        destroyFence(rig.boxedDevice, fence);
    }
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       CleanupContextExportedSemaphoreSyncsRecyclesDeferredUnderlyingFence) {
    constexpr uint32_t kContextId = 7u;
    constexpr uint64_t kSyncId = 1ULL;
    DeviceRig rig = createMockedDevice(kContextId);
    mBoxedDevice = rig.boxedDevice;

    Boxed<VkFence> boxedOrigFence = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence origFence = unbox_VkFence(boxedOrigFence);
    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), origFence);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));

    // Destroy origFence while export wait is still pending -> marked recycleWhenExportWaitsDone.
    destroyFence(rig.boxedDevice, boxedOrigFence);
    signalFence(origFence);

    // Must not be reusable yet while pendingExportWaits == 1.
    Boxed<VkFence> probeBefore = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_NE(origFence, unbox_VkFence(probeBefore));

    mState->cleanupContextExportedSemaphoreSyncs(kContextId);

    // Export entry is gone (waitForExportedSemaphoreSync does not wait on the driver).
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    // origFence was returned to externalFencePool and is immediately reused.
    Boxed<VkFence> probeAfter = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(origFence, unbox_VkFence(probeAfter));

    destroyFence(rig.boxedDevice, probeBefore);
    destroyFence(rig.boxedDevice, probeAfter);
    destroySemaphore(rig.boxedDevice, boxedSem);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest, PullsAlreadyPooledFenceBackOutOnSemaphoreExport) {
    DeviceRig rig = createMockedDevice(/*contextId=*/3u);
    mBoxedDevice = rig.boxedDevice;

    constexpr uint64_t kSyncId = 0x4207'0000ULL;
    Boxed<VkFence> boxedOrigFence = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence origFence = unbox_VkFence(boxedOrigFence);
    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), origFence);

    // Guest destroys origFence before vkGetSemaphoreGOOGLE, pushing it into externalFencePool.
    destroyFence(rig.boxedDevice, boxedOrigFence);

    // Exporting the semaphore while its submission is still pending must pull origFence back out
    // of externalFencePool so pop() cannot reset and reuse it before the wait for the exported
    // sync completes.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));
    signalFence(origFence);
    Boxed<VkFence> probeWhilePending = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_NE(origFence, unbox_VkFence(probeWhilePending));

    // Once that wait finishes, origFence is returned to externalFencePool.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::ElementsAre(std::make_pair(rig.unboxedDevice,
                                                                            origFence)));

    Boxed<VkFence> probeAfterWait = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(origFence, unbox_VkFence(probeAfterWait));

    destroyFence(rig.boxedDevice, probeWhilePending);
    destroyFence(rig.boxedDevice, probeAfterWait);
    destroySemaphore(rig.boxedDevice, boxedSem);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       SameSyncIdAcrossContextsAndIntegerFenceHandleDoNotCollide) {
    DeviceRig devA = createMockedDevice(/*contextId=*/0u);
    DeviceRig devB = createMockedDevice(/*contextId=*/20u);
    DeviceRig devZeroCtx = createMockedDevice(/*contextId=*/0u);
    mExtraDevices.push_back(devA);
    mExtraDevices.push_back(devB);
    mExtraDevices.push_back(devZeroCtx);

    // Integer VkFence handle 1 in mFenceInfo on devA + identical syncId = 1 across both different
    // Virtio-GPU contexts AND multiple devices sharing contextId = 0.
    constexpr uint64_t kSyncId = 1ULL;
    {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sForcedNextFence = reinterpret_cast<VkFence>(kSyncId);
    }
    Boxed<VkFence> boxedFenceA = createFence(devA.boxedDevice, /*exportSyncFd=*/true);
    VkFence fenceA = unbox_VkFence(boxedFenceA);
    ASSERT_EQ(reinterpret_cast<VkFence>(kSyncId), fenceA);
    Boxed<VkFence> boxedFenceB = createFence(devB.boxedDevice, /*exportSyncFd=*/true);
    VkFence fenceB = unbox_VkFence(boxedFenceB);
    Boxed<VkFence> boxedFenceZeroCtx = createFence(devZeroCtx.boxedDevice, /*exportSyncFd=*/true);
    VkFence fenceZeroCtx = unbox_VkFence(boxedFenceZeroCtx);

    Boxed<VkSemaphore> boxedSemA = createSemaphore(devA.boxedDevice);
    Boxed<VkSemaphore> boxedSemB = createSemaphore(devB.boxedDevice);
    Boxed<VkSemaphore> boxedSemZeroCtx = createSemaphore(devZeroCtx.boxedDevice);

    submitSignalSemaphore(devA.boxedQueue, unbox_VkSemaphore(boxedSemA), fenceA);
    submitSignalSemaphore(devB.boxedQueue, unbox_VkSemaphore(boxedSemB), fenceB);
    submitSignalSemaphore(devZeroCtx.boxedQueue, unbox_VkSemaphore(boxedSemZeroCtx), fenceZeroCtx);

    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          devA.boxedDevice,
                                                          unbox_VkSemaphore(boxedSemA), kSyncId));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          devB.boxedDevice,
                                                          unbox_VkSemaphore(boxedSemB), kSyncId));
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                              devZeroCtx.boxedDevice,
                                              unbox_VkSemaphore(boxedSemZeroCtx), kSyncId));

    // Context 0 cleanup must be a no-op so shared-zero-context transports cannot wipe other
    // devices' exports.
    mState->cleanupContextExportedSemaphoreSyncs(0u);

    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(devA.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(),
                ::testing::ElementsAre(std::make_pair(devA.unboxedDevice, fenceA)));

    // Second wait on devA is a no-op (already consumed), while devB and devZeroCtx remain intact.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(devA.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(devB.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_EQ(VK_SUCCESS,
              mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(devZeroCtx.boxedDevice), kSyncId,
                                                   1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(),
                ::testing::ElementsAre(std::make_pair(devB.unboxedDevice, fenceB),
                                       std::make_pair(devZeroCtx.unboxedDevice, fenceZeroCtx)));

    signalFence(fenceA);
    signalFence(fenceB);
    signalFence(fenceZeroCtx);
    destroySemaphore(devA.boxedDevice, boxedSemA);
    destroySemaphore(devB.boxedDevice, boxedSemB);
    destroySemaphore(devZeroCtx.boxedDevice, boxedSemZeroCtx);
    destroyFence(devA.boxedDevice, boxedFenceA);
    destroyFence(devB.boxedDevice, boxedFenceB);
    destroyFence(devZeroCtx.boxedDevice, boxedFenceZeroCtx);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       DestroyDeviceDestroysUnpooledPooledAndDeferredExternalFencesOnce) {
    DeviceRig rig = createMockedDevice(/*contextId=*/30u);
    mBoxedDevice = rig.boxedDevice;

    // 1. Unpooled external fence (still live).
    Boxed<VkFence> boxedUnpooled = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence unpooledFence = unbox_VkFence(boxedUnpooled);

    // 2. Pooled external fence (destroyed -> moved to externalFencePool).
    Boxed<VkFence> boxedPooled = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence pooledFence = unbox_VkFence(boxedPooled);
    destroyFence(rig.boxedDevice, boxedPooled);

    // 3. Deferred external fence (pending export wait + destroyed -> recycleWhenExportWaitsDone).
    Boxed<VkFence> boxedDeferred = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence deferredFence = unbox_VkFence(boxedDeferred);
    Boxed<VkSemaphore> boxedDeferredSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedDeferredSem), deferredFence);
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                              rig.boxedDevice,
                                              unbox_VkSemaphore(boxedDeferredSem), /*syncId=*/54ULL));
    destroyFence(rig.boxedDevice, boxedDeferred);

    // 4. Unconsumed vkGetSemaphoreGOOGLE export holding a fenceLifetime deleter (fence-less submit
    // creates an internal DeviceOpTracker fence).
    Boxed<VkSemaphore> boxedOpSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedOpSem), VK_NULL_HANDLE);
    VkFence unconsumedOpFence = lastCreatedFence();
    ASSERT_NE(VK_NULL_HANDLE, unconsumedOpFence);
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                              rig.boxedDevice, unbox_VkSemaphore(boxedOpSem),
                                              /*syncId=*/55ULL));

    signalFence(unpooledFence);
    signalFence(pooledFence);
    signalFence(deferredFence);
    signalFence(unconsumedOpFence);

    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;

    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               55ULL, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    const auto destroyed = destroyedFences();
    EXPECT_EQ(1, std::count(destroyed.begin(), destroyed.end(), unpooledFence));
    EXPECT_EQ(1, std::count(destroyed.begin(), destroyed.end(), pooledFence));
    EXPECT_EQ(1, std::count(destroyed.begin(), destroyed.end(), deferredFence));
    EXPECT_EQ(1, std::count(destroyed.begin(), destroyed.end(), unconsumedOpFence));
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       DestroyDeviceWaitsForConcurrentSyncThreadWaitAndFenceLifetime) {
    DeviceRig rig = createMockedDevice(/*contextId=*/40u);
    mBoxedDevice = rig.boxedDevice;

    std::promise<void> enteredWait;
    std::promise<void> unblockWaitPromise;
    std::shared_future<void> unblockWait = unblockWaitPromise.get_future().share();
    std::atomic<bool> signaledEntered{false};
    bool unblockedWait = false;
    struct UnblockGuard {
        std::promise<void>& promise;
        bool& fulfilled;
        ~UnblockGuard() {
            if (!fulfilled) {
                promise.set_value();
                fulfilled = true;
            }
        }
    } unblockGuard{unblockWaitPromise, unblockedWait};

    {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sWaitHook = [&](VkDevice, VkFence) -> VkResult {
            if (!signaledEntered.exchange(true)) {
                enteredWait.set_value();
            }
            unblockWait.wait();
            if (sDeviceDestroyed.load(std::memory_order_seq_cst)) {
                sUsedAfterDeviceDestroy.store(true, std::memory_order_seq_cst);
            }
            return VK_SUCCESS;
        };
    }

    // Fence-less submit creates an internal op fence with a fenceLifetime deleter.
    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), VK_NULL_HANDLE);
    VkFence createdOpFence = lastCreatedFence();
    ASSERT_NE(VK_NULL_HANDLE, createdOpFence);

    constexpr uint64_t kSyncId = 77ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));

    // Poll DeviceOpTracker after marking createdOpFence signaled so SyncThread holds the sole
    // remaining fenceLifetime reference during waitForExportedSemaphoreSync().
    signalFence(createdOpFence);
    pollDeviceOpTracker(rig.boxedDevice, rig.boxedQueue);

    auto waitFuture = std::async(std::launch::async, [&]() {
        return mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice), kSyncId,
                                                    1'000'000'000ULL);
    });

    ASSERT_EQ(std::future_status::ready,
              enteredWait.get_future().wait_for(std::chrono::seconds(5)));

    auto destroyFuture = std::async(std::launch::async, [&]() {
        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, nullptr);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    unblockWaitPromise.set_value();
    unblockedWait = true;

    ASSERT_EQ(std::future_status::ready, waitFuture.wait_for(std::chrono::seconds(5)));
    ASSERT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::seconds(5)));
    mBoxedDevice = VK_NULL_HANDLE;

    EXPECT_EQ(VK_SUCCESS, waitFuture.get());
    EXPECT_TRUE(sDeviceDestroyed.load());
    EXPECT_FALSE(sUsedAfterDeviceDestroy.load());
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       IgnoresRecycledExternalFenceReusedBeforeSemaphoreExport) {
    DeviceRig rig = createMockedDevice(/*contextId=*/60u);
    mBoxedDevice = rig.boxedDevice;

    Boxed<VkFence> boxedF1 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence origFence = unbox_VkFence(boxedF1);
    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), origFence);

    // Destroy F1 (moves origFence to externalFencePool), mark it signaled, then create external
    // fence F2 which pops the same origFence handle (bumping its generation) before
    // vkGetSemaphoreGOOGLE runs.
    destroyFence(rig.boxedDevice, boxedF1);
    signalFence(origFence);
    Boxed<VkFence> boxedF2 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    ASSERT_EQ(origFence, unbox_VkFence(boxedF2));

    constexpr uint64_t kSyncId = 600ULL;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));

    // Export must NOT have registered origFence (generation mismatch) or blocked its recycling.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    destroyFence(rig.boxedDevice, boxedF2);
    Boxed<VkFence> boxedF3 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(origFence, unbox_VkFence(boxedF3));

    destroyFence(rig.boxedDevice, boxedF3);
    destroySemaphore(rig.boxedDevice, boxedSem);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest, RejectsCrossDeviceSemaphoreExport) {
    DeviceRig devA = createMockedDevice(/*contextId=*/71u);
    DeviceRig devB = createMockedDevice(/*contextId=*/72u);
    mExtraDevices.push_back(devA);
    mExtraDevices.push_back(devB);

    Boxed<VkFence> boxedFenceA = createFence(devA.boxedDevice, /*exportSyncFd=*/true);
    VkFence fenceA = unbox_VkFence(boxedFenceA);
    Boxed<VkSemaphore> boxedSemA = createSemaphore(devA.boxedDevice);
    VkSemaphore semA = unbox_VkSemaphore(boxedSemA);
    submitSignalSemaphore(devA.boxedQueue, semA, fenceA);

    constexpr uint64_t kSyncId = 700ULL;
    EXPECT_EQ(VK_ERROR_INVALID_EXTERNAL_HANDLE,
              mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                              devB.boxedDevice, semA, kSyncId));

    const auto destroyedSems = destroyedSemaphores();
    EXPECT_EQ(0, std::count(destroyedSems.begin(), destroyedSems.end(), semA));
    // Replacement semaphore allocated on devB during the rejected export must have been destroyed.
    EXPECT_EQ(1u, destroyedSems.size());

    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(devB.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    // fenceA must still have 0 pending export waits and recycle immediately upon destroy.
    destroyFence(devA.boxedDevice, boxedFenceA);
    signalFence(fenceA);
    Boxed<VkFence> reusedFence = createFence(devA.boxedDevice, /*exportSyncFd=*/true);
    EXPECT_EQ(fenceA, unbox_VkFence(reusedFence));

    destroyFence(devA.boxedDevice, reusedFence);
    destroySemaphore(devA.boxedDevice, boxedSemA);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest, ClearLockedClearsExportedSemaphoreSyncs) {
    // Capture an empty snapshot before creating any instance/device so mState->load() executes
    // clearLocked().
    gfxstream::host::MemStream emptySnapshot;
    ASSERT_TRUE(mState->save(&emptySnapshot));

    DeviceRig rig = createMockedDevice(/*contextId=*/80u);
    const VkDevice unboxedDev = rig.unboxedDevice;
    const VkInstance unboxedInst = unbox_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    PFN_vkDestroyDevice realDestroyDev = nullptr;
    {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        auto it = sRealDestroyDevice.find(unboxedDev);
        if (it != sRealDestroyDevice.end()) {
            realDestroyDev = it->second;
            sRealDestroyDevice.erase(it);
        }
    }
    PFN_vkDestroyInstance realDestroyInst =
        dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance))->vkDestroyInstance;

    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), VK_NULL_HANDLE);
    VkFence opFence = lastCreatedFence();
    ASSERT_NE(VK_NULL_HANDLE, opFence);

    constexpr uint64_t kSyncId = 88ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));
    // Drop DeviceOpTracker's reference so mExportedSemaphoreSyncs holds the sole fenceLifetime ref.
    signalFence(opFence);
    pollDeviceOpTracker(rig.boxedDevice, rig.boxedQueue);
    EXPECT_THAT(destroyedFences(), ::testing::Not(::testing::Contains(opFence)));

    // Keep real host Vulkan handles clean after clearLocked() wipes tracking maps.
    struct RealHostCleanup {
        PFN_vkDestroyDevice destroyDev;
        PFN_vkDestroyInstance destroyInst;
        VkDevice dev;
        VkInstance inst;
        ~RealHostCleanup() {
            if (destroyDev && dev != VK_NULL_HANDLE) {
                destroyDev(dev, nullptr);
            }
            if (destroyInst && inst != VK_NULL_HANDLE) {
                destroyInst(inst, nullptr);
            }
        }
    } realHostCleanup{realDestroyDev, realDestroyInst, unboxedDev, unboxedInst};

    GfxApiLogger logger;
    ASSERT_TRUE(mState->load(&emptySnapshot, logger));
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedInstance = VK_NULL_HANDLE;

    // clearLocked() cleared mExportedSemaphoreSyncs, dropping the sole fenceLifetime deleter.
    EXPECT_THAT(destroyedFences(), ::testing::Contains(opFence));
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       WaitForExportedSemaphoreSyncRejectsUnboxedRawDeviceHandle) {
    DeviceRig rig = createMockedDevice(/*contextId=*/90u);
    mBoxedDevice = rig.boxedDevice;

    Boxed<VkFence> boxedOrigFence = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    VkFence origFence = unbox_VkFence(boxedOrigFence);
    Boxed<VkSemaphore> boxedSem = createSemaphore(rig.boxedDevice);
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem), origFence);

    constexpr uint64_t kSyncId = 99ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem), kSyncId));

    // Passing the raw unboxed VkDevice value instead of the boxed VkDevice handle must be ignored
    // without consuming the exported sync entry.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(
                              Boxed<VkDevice>::fromRaw(
                                  reinterpret_cast<uint64_t>(rig.unboxedDevice)),
                              kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    // Passing the real boxed VkDevice handle finds and consumes the entry.
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(),
                ::testing::ElementsAre(std::make_pair(rig.unboxedDevice, origFence)));

    // Subsequent wait is a no-op since the entry was consumed.
    clearWaitedFences();
    EXPECT_EQ(VK_SUCCESS, mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice),
                                                               kSyncId, 1'000'000ULL));
    EXPECT_THAT(waitedDeviceFences(), ::testing::IsEmpty());

    signalFence(origFence);
    destroySemaphore(rig.boxedDevice, boxedSem);
    destroyFence(rig.boxedDevice, boxedOrigFence);
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       ResetFencesAndExternalFencePoolPropagateDeviceLost) {
    // Case 1: vkResetFences on regular fences propagates VK_ERROR_DEVICE_LOST and marks device.
    {
        DeviceRig rig = createMockedDevice(/*contextId=*/91u);
        mExtraDevices.push_back(rig);
        Boxed<VkFence> boxedFence = createFence(rig.boxedDevice, /*exportSyncFd=*/false);
        VkFence unboxedFence = unbox_VkFence(boxedFence);

        static std::atomic<int> sStatusCalls{0};
        sStatusCalls.store(0);
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(rig.boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult {
            return VK_ERROR_DEVICE_LOST;
        };
        deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult {
            sStatusCalls.fetch_add(1);
            return VK_NOT_READY;
        };

        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkResetFences(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, 1,
                                           &unboxedFence));
        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkGetFenceStatus(&mPool, kInvalidSnapshotApiCallHandle,
                                              rig.boxedDevice, unboxedFence));
        EXPECT_EQ(0, sStatusCalls.load());
        destroyFence(rig.boxedDevice, boxedFence);
    }

    // Case 2: ExternalFencePool::pop observing VK_ERROR_DEVICE_LOST during on_vkCreateFence
    // propagates the error instead of aborting via VK_CHECK and retains the pooled fence.
    {
        DeviceRig rig = createMockedDevice(/*contextId=*/92u);
        mExtraDevices.push_back(rig);
        Boxed<VkFence> boxedPooled =
            createFence(rig.boxedDevice, /*exportSyncFd=*/true, /*signaled=*/true);
        const VkFence pooledFence = unbox_VkFence(boxedPooled);
        destroyFence(rig.boxedDevice, boxedPooled);

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(rig.boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult {
            return VK_ERROR_DEVICE_LOST;
        };

        VkExportFenceCreateInfo exportCi = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkFenceCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = &exportCi,
            .flags = 0,
        };
        VkFence outFence = VK_NULL_HANDLE;
        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice,
                                           &createInfo, nullptr, &outFence));
        EXPECT_EQ(VK_NULL_HANDLE, outFence);

        // Destroying the device still destroys the retained pooled fence.
        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, nullptr);
        mExtraDevices.back().boxedDevice = VK_NULL_HANDLE;
        EXPECT_THAT(destroyedFences(), ::testing::Contains(pooledFence));
    }

    // Case 3: vkCreateFence failing during external fence reset propagates VK_ERROR_DEVICE_LOST
    // and marks the device lost so subsequent resets short-circuit.
    {
        DeviceRig rig = createMockedDevice(/*contextId=*/93u);
        mExtraDevices.push_back(rig);
        Boxed<VkFence> boxedExtFence = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
        VkFence extFence = unbox_VkFence(boxedExtFence);

        static std::atomic<int> sCreateFenceCalls{0};
        sCreateFenceCalls.store(0);
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(rig.boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkCreateFence = [](VkDevice, const VkFenceCreateInfo*,
                                     const VkAllocationCallbacks*, VkFence*) -> VkResult {
            sCreateFenceCalls.fetch_add(1);
            return VK_ERROR_DEVICE_LOST;
        };

        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkResetFences(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, 1,
                                           &extFence));
        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkResetFences(&mPool, kInvalidSnapshotApiCallHandle, rig.boxedDevice, 1,
                                           &extFence));
        EXPECT_EQ(1, sCreateFenceCalls.load());
        destroyFence(rig.boxedDevice, boxedExtFence);
    }
}

TEST_F(VkDecoderGlobalStateExportFenceRecycleTest,
       WaitForExportedSemaphoreSyncPropagatesDeviceLostAndShortCircuits) {
    DeviceRig rig = createMockedDevice(/*contextId=*/95u);
    mBoxedDevice = rig.boxedDevice;

    Boxed<VkFence> boxedFence1 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    Boxed<VkFence> boxedFence2 = createFence(rig.boxedDevice, /*exportSyncFd=*/true);
    Boxed<VkSemaphore> boxedSem1 = createSemaphore(rig.boxedDevice);
    Boxed<VkSemaphore> boxedSem2 = createSemaphore(rig.boxedDevice);

    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem1), unbox_VkFence(boxedFence1));
    submitSignalSemaphore(rig.boxedQueue, unbox_VkSemaphore(boxedSem2), unbox_VkFence(boxedFence2));

    constexpr uint64_t kSyncId1 = 101ULL;
    constexpr uint64_t kSyncId2 = 102ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem1), kSyncId1));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkGetSemaphoreGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                          rig.boxedDevice,
                                                          unbox_VkSemaphore(boxedSem2), kSyncId2));

    std::atomic<int> waitCalls{0};
    {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        sWaitHook = [&](VkDevice, VkFence) {
            waitCalls.fetch_add(1);
            return VK_ERROR_DEVICE_LOST;
        };
    }

    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice), kSyncId1,
                                                   10'000'000ULL));
    EXPECT_EQ(1, waitCalls.load());

    // Second exported semaphore wait on the same lost device must short-circuit without calling
    // vkWaitForFences again.
    EXPECT_EQ(VK_ERROR_DEVICE_LOST,
              mState->waitForExportedSemaphoreSync(Boxed<VkDevice>(rig.boxedDevice), kSyncId2,
                                                   10'000'000ULL));
    EXPECT_EQ(1, waitCalls.load());

    destroySemaphore(rig.boxedDevice, boxedSem1);
    destroySemaphore(rig.boxedDevice, boxedSem2);
    destroyFence(rig.boxedDevice, boxedFence1);
    destroyFence(rig.boxedDevice, boxedFence2);
}

TEST(VkDecoderAsyncResetsTest, DecodesReplyLessResetOpcodes) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* globalVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(globalVk, nullptr);

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.VulkanQueueSubmitWithCommands.setEnabled(true);
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
    auto vkEmu = VkEmulation::create(globalVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct StateResetGuard {
        ~StateResetGuard() { VkDecoderGlobalState::reset(); }
    } stateResetGuard;
    VkDecoderGlobalState* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    RenderThreadInfoVk threadInfo;
    threadInfo.ctx_id = 1;
    gfxstream::base::BumpPool pool;

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "AsyncResetsTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                     &instanceCi, nullptr, &boxedInstance));
    VkDevice boxedDevice = VK_NULL_HANDLE;
    struct Cleanup {
        VkDecoderGlobalState* state;
        gfxstream::base::BumpPool* pool;
        VkInstance* boxedInstance;
        VkDevice* boxedDevice;
        ~Cleanup() {
            if (*boxedDevice != VK_NULL_HANDLE) {
                state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                          nullptr);
            }
            if (*boxedInstance != VK_NULL_HANDLE) {
                state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                            nullptr);
            }
        }
    } cleanup{state, &pool, &boxedInstance, &boxedDevice};

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, physDevs.data()));
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle, physDevs[0],
                                                   &deviceCi, nullptr, &boxedDevice));

    VkFenceCreateInfo fenceCi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence rawBoxedFence = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateFence(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                  &fenceCi, nullptr, &rawBoxedFence));
    Boxed<VkFence> boxedFence(rawBoxedFence);
    VkFence unboxedFence = unbox_VkFence(boxedFence);

    VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = 0,
    };
    VkCommandPool rawBoxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateCommandPool(&pool, kInvalidSnapshotApiCallHandle,
                                                        boxedDevice, &cmdPoolCi, nullptr,
                                                        &rawBoxedCmdPool));
    Boxed<VkCommandPool> boxedCmdPool(rawBoxedCmdPool);
    VkCommandPool unboxedCmdPool = unbox_VkCommandPool(boxedCmdPool);

    VkDescriptorPoolSize descPoolSize = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
    VkDescriptorPoolCreateInfo descPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &descPoolSize,
    };
    VkDescriptorPool rawBoxedDescPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDescriptorPool(&pool, kInvalidSnapshotApiCallHandle,
                                                           boxedDevice, &descPoolCi, nullptr,
                                                           &rawBoxedDescPool));
    Boxed<VkDescriptorPool> boxedDescPool(rawBoxedDescPool);
    VkDescriptorPool unboxedDescPool = unbox_VkDescriptorPool(boxedDescPool);

    VkEventCreateInfo eventCi = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent rawBoxedEvent = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateEvent(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                  &eventCi, nullptr, &rawBoxedEvent));
    Boxed<VkEvent> boxedEvent(rawBoxedEvent);
    VkEvent unboxedEvent = unbox_VkEvent(boxedEvent);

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

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkResetFences = [](VkDevice, uint32_t count, const VkFence* pFences) -> VkResult {
        if (count == 1) {
            lastResetFence = pFences[0];
        }
        return VK_SUCCESS;
    };
    deviceVk->vkResetCommandPool = [](VkDevice, VkCommandPool cmdPool,
                                      VkCommandPoolResetFlags flags) -> VkResult {
        lastResetCmdPool = cmdPool;
        lastResetCmdPoolFlags = flags;
        return VK_SUCCESS;
    };
    deviceVk->vkResetDescriptorPool = [](VkDevice, VkDescriptorPool descPool,
                                         VkDescriptorPoolResetFlags flags) -> VkResult {
        lastResetDescPool = descPool;
        lastResetDescPoolFlags = flags;
        return VK_SUCCESS;
    };
    deviceVk->vkResetEvent = [](VkDevice, VkEvent event) -> VkResult {
        lastResetEvent = event;
        return VK_SUCCESS;
    };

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
    const uint64_t devRaw = Boxed<VkDevice>(boxedDevice).toRaw();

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

    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    boxedDevice = VK_NULL_HANDLE;
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
    boxedInstance = VK_NULL_HANDLE;
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

#if defined(__linux__)
// Reads (boxedMemRaw -> (hostmemId, blobId)) from a VkDecoderGlobalState::save() snapshot stream.
std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> parseSavedMemoryBlobIds(
    gfxstream::host::MemStream& stream) {
    const uint64_t devCount = stream.getBe64();
    for (uint64_t i = 0; i < devCount; ++i) {
        stream.getBe64();
        stream.getBe32();
    }
    const uint64_t instCount = stream.getBe64();
    for (uint64_t i = 0; i < instCount; ++i) {
        stream.getBe64();
        stream.getBe32();
    }
    stream.getBe64();  // mNextHostBlobId
    std::vector<uint64_t> handleReplayBuffer;
    std::vector<uint8_t> decoderReplayBuffer;
    VkDecoderSnapshot::loadReplayBuffers(&stream, &handleReplayBuffer, &decoderReplayBuffer);

    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> result;
    const uint32_t memoryCount = stream.getBe32();
    for (uint32_t i = 0; i < memoryCount; ++i) {
        const uint64_t boxedMemRaw = stream.getBe64();
        if (stream.getByte() != 0) {
            const uint64_t size = stream.getBe64();
            std::vector<uint8_t> discard(size);
            stream.read(discard.data(), size);
        }
        const uint64_t hostmemId = stream.getBe64();
        const uint64_t blobId = stream.getBe64();
        result[boxedMemRaw] = {hostmemId, blobId};
    }
    return result;
}
#endif

TEST(VkDecoderGlobalStateCoherentEmulationTest,
     FlushesOnSubmitAndInvalidatesOnWaitsForTrackedDriverMappedMemory) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* globalVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(globalVk, nullptr);

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();

    RecordingGlobalState globalState;
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.VulkanDisableCoherentMemoryAndEmulate.setEnabled(true);
    features.VulkanAllocateHostMemory.setEnabled(true);
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
    auto vkEmu = VkEmulation::create(globalVk, &globalState, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct StateResetGuard {
        ~StateResetGuard() { VkDecoderGlobalState::reset(); }
    } stateResetGuard;
    VkDecoderGlobalState* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    RenderThreadInfoVk threadInfo;
    threadInfo.ctx_id = 1;
    gfxstream::base::BumpPool pool;

    constexpr uint32_t kCbHandle = 4400;
    ASSERT_TRUE(vkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                           /*vulkanOnly=*/false,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 1));
    struct CbCleanup {
        VkEmulation* emu;
        uint32_t handle;
        ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
    } cbCleanup{vkEmu.get(), kCbHandle};
    auto cbInfoOpt = vkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfoOpt.has_value());

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "CoherentEmulationTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                     &instanceCi, nullptr, &boxedInstance));
    VkDevice boxedDevice = VK_NULL_HANDLE;
    struct Cleanup {
        VkDecoderGlobalState* state;
        gfxstream::base::BumpPool* pool;
        VkInstance* boxedInstance;
        VkDevice* boxedDevice;
        ~Cleanup() {
            if (*boxedDevice != VK_NULL_HANDLE) {
                state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                          nullptr);
            }
            if (*boxedInstance != VK_NULL_HANDLE) {
                state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                            nullptr);
            }
        }
    } cleanup{state, &pool, &boxedInstance, &boxedDevice};

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, physDevs.data()));
    VkPhysicalDevice boxedPhysDev = physDevs[0];

    VkPhysicalDeviceMemoryProperties memProps = {};
    state->on_vkGetPhysicalDeviceMemoryProperties(&pool, kInvalidSnapshotApiCallHandle,
                                                  boxedPhysDev, &memProps);
    uint32_t hostVisibleMemIdx = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            hostVisibleMemIdx = i;
            break;
        }
    }
    ASSERT_NE(UINT32_MAX, hostVisibleMemIdx);

    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedPhysDev, &deviceCi, nullptr, &boxedDevice));
    VkQueue boxedQueue = VK_NULL_HANDLE;
    state->on_vkGetDeviceQueue(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, 0, 0,
                               &boxedQueue);

    static std::vector<VkDeviceMemory> sFlushedMemories;
    static std::vector<VkDeviceMemory> sInvalidatedMemories;
    static std::vector<std::string> sSyncOrder;
    static uint64_t sNextHandle = 0xf010'0001ULL;
    alignas(64) static uint8_t sDriverMappedBuf[128] = {};
    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    sNextHandle = 0xf010'0001ULL;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
    deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocateInfo,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
#if !defined(_WIN32)
        if (const auto* importFd = vk_find_struct<VkImportMemoryFdInfoKHR>(pAllocateInfo);
            importFd && importFd->fd >= 0) {
            close(importFd->fd);
        }
#endif
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextHandle++);
        return VK_SUCCESS;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                               VkMemoryMapFlags, void** ppData) -> VkResult {
        *ppData = sDriverMappedBuf;
        return VK_SUCCESS;
    };
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    deviceVk->vkGetMemoryHostPointerPropertiesEXT =
        [](VkDevice, VkExternalMemoryHandleTypeFlagBits, const void*,
           VkMemoryHostPointerPropertiesEXT* pProps) -> VkResult {
        pProps->memoryTypeBits = 0xFFFFFFFFu;
        return VK_SUCCESS;
    };
    deviceVk->vkFlushMappedMemoryRanges = [](VkDevice, uint32_t rangeCount,
                                             const VkMappedMemoryRange* pRanges) -> VkResult {
        for (uint32_t i = 0; i < rangeCount; ++i) {
            sFlushedMemories.push_back(pRanges[i].memory);
        }
        sSyncOrder.push_back("flush");
        return VK_SUCCESS;
    };
    deviceVk->vkInvalidateMappedMemoryRanges = [](VkDevice, uint32_t rangeCount,
                                                  const VkMappedMemoryRange* pRanges) -> VkResult {
        for (uint32_t i = 0; i < rangeCount; ++i) {
            sInvalidatedMemories.push_back(pRanges[i].memory);
        }
        sSyncOrder.push_back("invalidate");
        return VK_SUCCESS;
    };
    deviceVk->vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                                 VkFence* pFence) -> VkResult {
        *pFence = reinterpret_cast<VkFence>(sNextHandle++);
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};
    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        return VK_SUCCESS;
    };
    deviceVk->vkQueueWaitIdle = [](VkQueue) -> VkResult { return VK_SUCCESS; };
    deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
    deviceVk->vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                   uint64_t) -> VkResult { return VK_SUCCESS; };

    VkFenceCreateInfo fenceCi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence rawBoxedFence = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateFence(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                  &fenceCi, nullptr, &rawBoxedFence));
    VkFence unboxedFence = unbox_VkFence(Boxed<VkFence>(rawBoxedFence));

    // 1. Driver-mapped host-visible memory (chained VkMemoryAllocateFlagsInfo forces
    // DriverAllocatedStrategy -> vkMapMemory -> needUnmap = true, tracked).
    VkMemoryAllocateFlagsInfo allocFlags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = 0,
    };
    VkMemoryAllocateInfo driverAllocCi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &allocFlags,
        .allocationSize = sizeof(sDriverMappedBuf),
        .memoryTypeIndex = hostVisibleMemIdx,
    };
    VkDeviceMemory boxedDriverMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &driverAllocCi, nullptr,
                                                     &boxedDriverMem));
    VkDeviceMemory driverMappedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedDriverMem));

    // 2. Pre-mapped host-pointer memory (when host supports VK_EXT_external_memory_host ->
    // HeapMemoryStrategy -> preMappedHostPtr != nullptr, needUnmap = false, tracked but skipped
    // by driver range flush/invalidate).
    if (vkEmu->supportsExternalMemoryHostProperties()) {
        VkMemoryAllocateInfo heapAllocCi = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = nullptr,
            .allocationSize = 4096,
            .memoryTypeIndex = hostVisibleMemIdx,
        };
        VkDeviceMemory boxedHeapMem = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                         boxedDevice, &heapAllocCi, nullptr,
                                                         &boxedHeapMem));
        EXPECT_NE(nullptr,
                  state->getMappedHostPointer(unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedHeapMem))));
    }

    // 3. Unmapped host-visible blob memory (blobId suppresses map after alloc -> ptr == nullptr).
    VkCreateBlobGOOGLE unmappedBlob = {
        .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
        .blobMem = STREAM_BLOB_MEM_HOST3D,
        .blobId = 9001u,
    };
    VkMemoryAllocateInfo unmappedAllocCi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &allocFlags,
        .allocationSize = 128,
        .memoryTypeIndex = hostVisibleMemIdx,
    };
    allocFlags.pNext = &unmappedBlob;
    VkDeviceMemory boxedUnmappedMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &unmappedAllocCi, nullptr,
                                                     &boxedUnmappedMem));
    allocFlags.pNext = nullptr;

    // 4. Bound ColorBuffer memory (not tracked for coherent emulation).
    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .colorBuffer = kCbHandle,
    };
    VkMemoryAllocateInfo cbAllocCi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = cbInfoOpt->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedCbMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &cbAllocCi, nullptr,
                                                     &boxedCbMem));

    // Empty fence-only submit has no GPU work or signal semaphores and skips flushing.
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  0, nullptr, unboxedFence));
    EXPECT_TRUE(sFlushedMemories.empty());
    EXPECT_TRUE(sInvalidatedMemories.empty());

    // Empty submit with a signal semaphore still flushes for cross-queue host->device ordering.
    VkSemaphore dummySignalSem = reinterpret_cast<VkSemaphore>(0xf010'9003ULL);
    VkSubmitInfo signalOnlySubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &dummySignalSem,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  1, &signalOnlySubmit, VK_NULL_HANDLE));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_TRUE(sInvalidatedMemories.empty());
    EXPECT_EQ((std::vector<std::string>{"flush"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    VkCommandBuffer dummyCmdBuf = reinterpret_cast<VkCommandBuffer>(0xf010'9004ULL);
    VkSubmitInfo cmdSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &dummyCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  1, &cmdSubmit, unboxedFence));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_TRUE(sInvalidatedMemories.empty());
    EXPECT_EQ((std::vector<std::string>{"flush"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkQueueWaitIdle(&pool, kInvalidSnapshotApiCallHandle, boxedQueue));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS, state->on_vkGetFenceStatus(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, unboxedFence));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    sFlushedMemories.clear();
    sInvalidatedMemories.clear();
    sSyncOrder.clear();
    ASSERT_EQ(VK_SUCCESS, state->on_vkWaitForFences(&pool, kInvalidSnapshotApiCallHandle,
                                                    boxedDevice, 1, &unboxedFence, VK_TRUE, 0));
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sFlushedMemories);
    EXPECT_EQ((std::vector<VkDeviceMemory>{driverMappedMem}), sInvalidatedMemories);
    EXPECT_EQ((std::vector<std::string>{"flush", "invalidate"}), sSyncOrder);

    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    boxedDevice = VK_NULL_HANDLE;
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
    boxedInstance = VK_NULL_HANDLE;
    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

#if defined(__linux__)
TEST(VkDecoderGlobalStateCoherentEmulationTest,
     GetBlobSkipsDuplicateHostMappingOnDescriptorExportAndAssignsHostmemIdOnMappingPath) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* globalVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(globalVk, nullptr);

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    constexpr uint32_t kContextId = 7u;

    auto runSubcase = [&](bool systemBlobEnabled, uint64_t blobId, void* mockMapPtr,
                          bool expectDescriptorExport) {
        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VirtioGpuNext.setEnabled(true);
        features.SystemBlob.setEnabled(systemBlobEnabled);
        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        auto vkEmu = VkEmulation::create(globalVk, {}, features);
        ASSERT_NE(vkEmu, nullptr);

        VkDecoderGlobalState::initialize(vkEmu.get());
        struct StateResetGuard {
            ~StateResetGuard() { VkDecoderGlobalState::reset(); }
        } stateResetGuard;
        VkDecoderGlobalState* state = VkDecoderGlobalState::get();
        ASSERT_NE(state, nullptr);

        RenderThreadInfoVk threadInfo;
        threadInfo.ctx_id = kContextId;
        gfxstream::base::BumpPool pool;

        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "GetBlobTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        VkInstance boxedInstance = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                         &instanceCi, nullptr, &boxedInstance));
        VkDevice boxedDevice = VK_NULL_HANDLE;
        struct Cleanup {
            VkDecoderGlobalState* state;
            gfxstream::base::BumpPool* pool;
            VkInstance* boxedInstance;
            VkDevice* boxedDevice;
            ~Cleanup() {
                if (*boxedDevice != VK_NULL_HANDLE) {
                    state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                              nullptr);
                }
                if (*boxedInstance != VK_NULL_HANDLE) {
                    state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                                nullptr);
                }
            }
        } cleanup{state, &pool, &boxedInstance, &boxedDevice};

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, state->on_vkEnumeratePhysicalDevices(
                                  &pool, kInvalidSnapshotApiCallHandle, boxedInstance,
                                  &physDevCount, physDevs.data()));
        VkPhysicalDevice boxedPhysDev = physDevs[0];

        VkPhysicalDeviceMemoryProperties memProps = {};
        state->on_vkGetPhysicalDeviceMemoryProperties(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedPhysDev, &memProps);
        uint32_t hostVisibleMemIdx = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                hostVisibleMemIdx = i;
                break;
            }
        }
        ASSERT_NE(UINT32_MAX, hostVisibleMemIdx);

        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedPhysDev, &deviceCi, nullptr,
                                                       &boxedDevice));

        static uint64_t sNextMemId = 0xf010'1001ULL;
        static void* sMapPtr = nullptr;
        sMapPtr = mockMapPtr;

        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
        deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*,
                                        const VkAllocationCallbacks*,
                                        VkDeviceMemory* pMemory) -> VkResult {
            *pMemory = reinterpret_cast<VkDeviceMemory>(sNextMemId++);
            return VK_SUCCESS;
        };
        deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
        deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                                   VkMemoryMapFlags, void** ppData) -> VkResult {
            *ppData = sMapPtr;
            return VK_SUCCESS;
        };
        deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
        deviceVk->vkGetMemoryHostPointerPropertiesEXT =
            [](VkDevice, VkExternalMemoryHandleTypeFlagBits, const void*,
               VkMemoryHostPointerPropertiesEXT* pProps) -> VkResult {
            pProps->memoryTypeBits = 0xFFFFFFFFu;
            return VK_SUCCESS;
        };

        VkCreateBlobGOOGLE createBlob = {
            .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
            .blobMem = STREAM_BLOB_MEM_HOST3D,
            .blobId = blobId,
        };
        VkMemoryAllocateInfo allocCi = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &createBlob,
            .allocationSize = 4096,
            .memoryTypeIndex = hostVisibleMemIdx,
        };
        VkDeviceMemory rawBoxedMem = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                         boxedDevice, &allocCi, nullptr,
                                                         &rawBoxedMem));
        VkDeviceMemory unboxedMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(rawBoxedMem));

        ASSERT_EQ(VK_SUCCESS, state->on_vkGetBlobGOOGLE(&pool, kInvalidSnapshotApiCallHandle,
                                                        boxedDevice, unboxedMem));

        gfxstream::host::MemStream savedStream;
        ASSERT_TRUE(state->save(&savedStream));
        auto savedIds = parseSavedMemoryBlobIds(savedStream);
        const uint64_t boxedMemRaw = Boxed<VkDeviceMemory>(rawBoxedMem).toRaw();
        ASSERT_TRUE(savedIds.count(boxedMemRaw) > 0);

        if (expectDescriptorExport) {
            EXPECT_TRUE(ExternalObjectManager::get()
                            ->removeBlobDescriptorInfo(kContextId, blobId)
                            .has_value());
            EXPECT_FALSE(
                ExternalObjectManager::get()->removeMapping(kContextId, blobId).has_value());
            EXPECT_EQ(std::make_pair(uint64_t{0}, blobId), savedIds[boxedMemRaw]);
        } else {
            auto removedMap = ExternalObjectManager::get()->removeMapping(kContextId, blobId);
            ASSERT_TRUE(removedMap.has_value());
            EXPECT_EQ(mockMapPtr, removedMap->addr);
            EXPECT_EQ(std::make_pair(blobId, blobId), savedIds[boxedMemRaw]);
        }

        state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
        boxedDevice = VK_NULL_HANDLE;
        state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
        boxedInstance = VK_NULL_HANDLE;
    };

    // 1. Descriptor-export path (SystemBlob with sharedMemory): registers blob descriptor without
    // adding a duplicate ExternalObjectManager mapping or setting hostmemId.
    alignas(4096) uint8_t buf1[4096] = {};
    ASSERT_NO_FATAL_FAILURE(runSubcase(/*systemBlobEnabled=*/true, /*blobId=*/501u, buf1,
                                       /*expectDescriptorExport=*/true));

    // 2. Host-mapping else path (no sharedMemory, no ExternalBlob): registers mapping and records
    // hostmemId = blobId.
    alignas(4096) uint8_t buf2[4096] = {};
    ASSERT_NO_FATAL_FAILURE(runSubcase(/*systemBlobEnabled=*/false, /*blobId=*/502u, buf2,
                                       /*expectDescriptorExport=*/false));

    EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
}

TEST(VkDecoderGlobalStateCoherentEmulationTest,
     GetBlobLazilyMapsHostVisibleBlobAndSkipsBoundColorBuffer) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";
    VulkanDispatch* globalVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(globalVk, nullptr);

    const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();
    constexpr uint32_t kContextId = 9u;
    constexpr uint32_t kCbHandle = 4401;

    RecordingGlobalState globalState;
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.VirtioGpuNext.setEnabled(true);
    features.ExternalBlob.setEnabled(true);
    features.VulkanDisableCoherentMemoryAndEmulate.setEnabled(true);
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
    auto vkEmu = VkEmulation::create(globalVk, &globalState, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct StateResetGuard {
        ~StateResetGuard() { VkDecoderGlobalState::reset(); }
    } stateResetGuard;
    VkDecoderGlobalState* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    RenderThreadInfoVk threadInfo;
    threadInfo.ctx_id = kContextId;
    gfxstream::base::BumpPool pool;

    ASSERT_TRUE(vkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                           /*vulkanOnly=*/false,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 1));
    struct CbCleanup {
        VkEmulation* emu;
        uint32_t handle;
        ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
    } cbCleanup{vkEmu.get(), kCbHandle};
    auto cbInfoOpt = vkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfoOpt.has_value());

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "GetBlobLazyMapTest",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "gfxstream",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                     &instanceCi, nullptr, &boxedInstance));
    VkDevice boxedDevice = VK_NULL_HANDLE;
    struct Cleanup {
        VkDecoderGlobalState* state;
        gfxstream::base::BumpPool* pool;
        VkInstance* boxedInstance;
        VkDevice* boxedDevice;
        ~Cleanup() {
            if (*boxedDevice != VK_NULL_HANDLE) {
                state->on_vkDestroyDevice(pool, kInvalidSnapshotApiCallHandle, *boxedDevice,
                                          nullptr);
            }
            if (*boxedInstance != VK_NULL_HANDLE) {
                state->on_vkDestroyInstance(pool, kInvalidSnapshotApiCallHandle, *boxedInstance,
                                            nullptr);
            }
        }
    } cleanup{state, &pool, &boxedInstance, &boxedDevice};

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, physDevs.data()));
    VkPhysicalDevice boxedPhysDev = physDevs[0];

    VkPhysicalDeviceMemoryProperties memProps = {};
    state->on_vkGetPhysicalDeviceMemoryProperties(&pool, kInvalidSnapshotApiCallHandle,
                                                  boxedPhysDev, &memProps);
    uint32_t hostVisibleMemIdx = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            hostVisibleMemIdx = i;
            break;
        }
    }
    ASSERT_NE(UINT32_MAX, hostVisibleMemIdx);

    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedPhysDev, &deviceCi, nullptr, &boxedDevice));
    VkQueue boxedQueue = VK_NULL_HANDLE;
    state->on_vkGetDeviceQueue(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, 0, 0,
                               &boxedQueue);

    alignas(64) static uint8_t sBlobBuf[4096] = {};
    static std::vector<VkDeviceMemory> sMappedMemories;
    static std::vector<VkDeviceMemory> sFlushedMemories;
    static uint64_t sNextMemId = 0xf010'2001ULL;
    sMappedMemories.clear();
    sFlushedMemories.clear();
    sNextMemId = 0xf010'2001ULL;

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
    ASSERT_NE(deviceVk, nullptr);
    deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
    deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocateInfo,
                                    const VkAllocationCallbacks*,
                                    VkDeviceMemory* pMemory) -> VkResult {
        if (const auto* importFd = vk_find_struct<VkImportMemoryFdInfoKHR>(pAllocateInfo);
            importFd && importFd->fd >= 0) {
            close(importFd->fd);
        }
        *pMemory = reinterpret_cast<VkDeviceMemory>(sNextMemId++);
        return VK_SUCCESS;
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {};
    deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory mem, VkDeviceSize, VkDeviceSize,
                               VkMemoryMapFlags, void** ppData) -> VkResult {
        sMappedMemories.push_back(mem);
        *ppData = sBlobBuf;
        return VK_SUCCESS;
    };
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
    deviceVk->vkGetMemoryFdKHR = [](VkDevice, const VkMemoryGetFdInfoKHR*, int* pFd) -> VkResult {
        int pipeFds[2] = {-1, -1};
        if (pipe(pipeFds) != 0) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        close(pipeFds[1]);
        *pFd = pipeFds[0];
        return VK_SUCCESS;
    };
    deviceVk->vkFlushMappedMemoryRanges = [](VkDevice, uint32_t rangeCount,
                                             const VkMappedMemoryRange* pRanges) -> VkResult {
        for (uint32_t i = 0; i < rangeCount; ++i) {
            sFlushedMemories.push_back(pRanges[i].memory);
        }
        return VK_SUCCESS;
    };
    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        return VK_SUCCESS;
    };

    VkCreateBlobGOOGLE blobCi1 = {
        .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
        .blobMem = STREAM_BLOB_MEM_HOST3D,
        .blobId = 601u,
    };
    VkMemoryAllocateInfo allocCi1 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &blobCi1,
        .allocationSize = 4096,
        .memoryTypeIndex = hostVisibleMemIdx,
    };
    VkDeviceMemory boxedBlobMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &allocCi1, nullptr,
                                                     &boxedBlobMem));
    VkDeviceMemory blobMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedBlobMem));

    VkCreateBlobGOOGLE blobCi2 = {
        .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
        .blobMem = STREAM_BLOB_MEM_HOST3D,
        .blobId = 602u,
    };
    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = &blobCi2,
        .colorBuffer = kCbHandle,
    };
    VkMemoryAllocateInfo allocCi2 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = cbInfoOpt->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedCbMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                     boxedDevice, &allocCi2, nullptr,
                                                     &boxedCbMem));
    VkDeviceMemory cbMem = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedCbMem));
    EXPECT_TRUE(sMappedMemories.empty());

    // Regular host-visible blob lazily maps on vkGetBlobGOOGLE and enters per-device tracking.
    ASSERT_EQ(VK_SUCCESS, state->on_vkGetBlobGOOGLE(&pool, kInvalidSnapshotApiCallHandle,
                                                    boxedDevice, blobMem));
    EXPECT_TRUE(
        ExternalObjectManager::get()->removeBlobDescriptorInfo(kContextId, 601u).has_value());
    EXPECT_EQ((std::vector<VkDeviceMemory>{blobMem}), sMappedMemories);

    sFlushedMemories.clear();
    VkCommandBuffer dummyCmdBuf = reinterpret_cast<VkCommandBuffer>(0xf010'9005ULL);
    VkSubmitInfo cmdSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &dummyCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  1, &cmdSubmit, VK_NULL_HANDLE));
    EXPECT_EQ((std::vector<VkDeviceMemory>{blobMem}), sFlushedMemories);

    // Bound ColorBuffer scanout allocation is not host-mapped or tracked for coherent sync.
    sMappedMemories.clear();
    ASSERT_EQ(VK_SUCCESS, state->on_vkGetBlobGOOGLE(&pool, kInvalidSnapshotApiCallHandle,
                                                    boxedDevice, cbMem));
    EXPECT_TRUE(
        ExternalObjectManager::get()->removeBlobDescriptorInfo(kContextId, 602u).has_value());
    EXPECT_TRUE(sMappedMemories.empty());

    sFlushedMemories.clear();
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  1, &cmdSubmit, VK_NULL_HANDLE));
    EXPECT_EQ((std::vector<VkDeviceMemory>{blobMem}), sFlushedMemories);

    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    boxedDevice = VK_NULL_HANDLE;
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
    boxedInstance = VK_NULL_HANDLE;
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

class FakeAnbGlobalState : public gfxstream::host::GlobalState {
   public:
    IColorBufferRef findColorBuffer(uint32_t) override { return nullptr; }
    void openColorBufferByWindow(uint32_t) override {}
    bool closeColorBufferByWindow(uint32_t) override { return false; }
    uint32_t genHandleLocked() override { return ++mNextHandle; }

    bool registerProcessCleanupCallback(void*, uint64_t, std::function<void()>) override {
        return true;
    }
    bool unregisterProcessCleanupCallback(void*) override { return true; }
    std::shared_ptr<const ProcessResources> getProcessResources(uint64_t) override {
        return nullptr;
    }

    gfxstream::base::Lock& getGlobalLock() override { return mGlobalLock; }
    void lockGlobalState() override ACQUIRE(getGlobalLock()) {
        ++lockCount;
        mGlobalLock.lock();
    }
    void unlockGlobalState() override RELEASE(getGlobalLock()) {
        ++unlockCount;
        mGlobalLock.unlock();
    }

    int getColorBufferScreenshot(IColorBuffer*, int, int, int, GfxstreamFormat, void*, const Rect&,
                                 const std::optional<std::array<float, 16>>&) override {
        return -1;
    }

    float getDpr() const override { return 1.0f; }
    int windowWidth() const override { return 0; }
    int windowHeight() const override { return 0; }
    float getPx() const override { return 0.0f; }
    float getPy() const override { return 0.0f; }
    int getZrot() const override { return 0; }

    bool bindContext(uint32_t, uint32_t, uint32_t) override { return false; }

    void invalidateColorBuffer(uint32_t) override {}
    void flushColorBuffer(uint32_t) override {}
    void flushColorBufferFromBytes(uint32_t, const void*, size_t) override {}

    CancelableFuture scheduleAsyncWork(std::function<void()> work, std::string_view) override {
        auto promise = std::make_shared<AutoCancelingPromise>();
        CancelableFuture future = promise->GetFuture();
        pendingTasks.push_back({std::move(work), std::move(promise)});
        return future;
    }

    void runPendingAsyncWork() {
        auto tasks = std::move(pendingTasks);
        pendingTasks.clear();
        for (auto& task : tasks) {
            if (task.work) {
                task.work();
            }
            task.promise->MarkComplete();
        }
    }

    struct PendingAsyncTask {
        std::function<void()> work;
        std::shared_ptr<AutoCancelingPromise> promise;
    };

    int lockCount = 0;
    int unlockCount = 0;
    std::vector<PendingAsyncTask> pendingTasks;

   private:
    gfxstream::base::Lock mGlobalLock;
    uint32_t mNextHandle = 0;
};

TEST_F(VkDecoderGlobalStateProcessCleanupLeakTest,
       AnbAcquireAndQsriPropagateDeviceLostAndSignalTimeline) {
    // Part 1: QsriWaitFencePool::getFenceFromPool propagates VK_ERROR_DEVICE_LOST on both
    // vkCreateFence and vkResetFences and retains the fence for destructor cleanup.
    {
        static std::atomic<VkResult> sCreateFenceResult{VK_ERROR_DEVICE_LOST};
        static std::atomic<VkResult> sResetFencesResult{VK_ERROR_DEVICE_LOST};
        static std::atomic<int> sDestroyedFences{0};
        sCreateFenceResult.store(VK_ERROR_DEVICE_LOST);
        sResetFencesResult.store(VK_ERROR_DEVICE_LOST);
        sDestroyedFences.store(0);

        VulkanDispatch vk = {};
        vk.vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                              VkFence* outFence) -> VkResult {
            VkResult res = sCreateFenceResult.load();
            if (res == VK_SUCCESS) {
                *outFence = reinterpret_cast<VkFence>(0xc002'6010ULL);
            }
            return res;
        };
        vk.vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult {
            return sResetFencesResult.load();
        };
        vk.vkDestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {
            sDestroyedFences.fetch_add(1);
        };
        vk.vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};

        VkDevice dev = reinterpret_cast<VkDevice>(0xc002'6000ULL);
        VkImage img = reinterpret_cast<VkImage>(0xc002'6001ULL);
        {
            auto anbInfo = AndroidNativeBufferInfoTestPeer::createForTest(&vk, dev, img);
            VkFence fence = reinterpret_cast<VkFence>(0xdead'beefULL);
            EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                      AndroidNativeBufferInfoTestPeer::getFenceFromPool(*anbInfo, &fence));
            EXPECT_EQ(VK_NULL_HANDLE, fence);

            sCreateFenceResult.store(VK_SUCCESS);
            EXPECT_EQ(VK_SUCCESS,
                      AndroidNativeBufferInfoTestPeer::getFenceFromPool(*anbInfo, &fence));
            ASSERT_EQ(reinterpret_cast<VkFence>(0xc002'6010ULL), fence);
            AndroidNativeBufferInfoTestPeer::returnFenceToPool(*anbInfo, fence);

            // Second pop hits vkResetFences == VK_ERROR_DEVICE_LOST; fence must remain tracked
            // in the pool and be destroyed by ~QsriWaitFencePool().
            fence = reinterpret_cast<VkFence>(0xdead'beefULL);
            EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                      AndroidNativeBufferInfoTestPeer::getFenceFromPool(*anbInfo, &fence));
            EXPECT_EQ(VK_NULL_HANDLE, fence);
        }
        EXPECT_EQ(1, sDestroyedFences.load());
    }

    // Part 2: on_vkAcquireImageANDROID propagates VK_ERROR_DEVICE_LOST, marks the device lost,
    // short-circuits subsequent acquire calls, and on_vkQueueSignalReleaseImageANDROID
    // short-circuits while signaling registered QSRI timeline callbacks.
    {
        const uint64_t baselineHandles = sBoxedHandleManager.getHandlesCount();
        createInstanceAndDevice();

        constexpr uint32_t kCbHandle = 4501;
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(64, 64, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                                /*vulkanOnly=*/false,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                                /*mipLevels=*/1));
        struct CbCleanup {
            VkEmulation* emu;
            uint32_t handle;
            ~CbCleanup() { emu->teardownVkColorBuffer(handle); }
        } cbCleanup{mVkEmu.get(), kCbHandle};

        uint32_t anbCbHandle = kCbHandle;
        VkNativeBufferANDROID nativeBufferInfo = {
            .sType = VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID,
            .pNext = nullptr,
            .handle = &anbCbHandle,
            .stride = 64,
            .format = 1,  // HAL_PIXEL_FORMAT_RGBA_8888
            .usage = 0,
        };
        VkImageCreateInfo anbCi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &nativeBufferInfo,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {64, 64, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage rawBoxedAnbImage = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &anbCi, nullptr,
                                                       &rawBoxedAnbImage));
        VkImage unboxedAnbImage = unbox_VkImage(Boxed<VkImage>(rawBoxedAnbImage));

        VkFenceCreateInfo fenceCi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence rawBoxedFence = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &fenceCi, nullptr,
                                                       &rawBoxedFence));
        VkFence unboxedFence = unbox_VkFence(Boxed<VkFence>(rawBoxedFence));

        bool qsriCallbackFired = false;
        ASSERT_TRUE(mState->registerQsriCallback(Boxed<VkImage>(rawBoxedAnbImage),
                                                 [&]() { qsriCallbackFired = true; })
                        .CallbackScheduledOrFired());

        static std::atomic<int> sSubmitCalls{0};
        sSubmitCalls.store(0);
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(deviceVk, nullptr);
        PFN_vkQueueSubmit realSubmit = deviceVk->vkQueueSubmit;
        deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
            sSubmitCalls.fetch_add(1);
            return VK_ERROR_DEVICE_LOST;
        };

        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkAcquireImageANDROID(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, unboxedAnbImage,
                                                   /*nativeFenceFd=*/-1, VK_NULL_HANDLE,
                                                   unboxedFence));
        EXPECT_EQ(1, sSubmitCalls.load());

        // Second acquire short-circuits without hitting vkQueueSubmit again.
        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkAcquireImageANDROID(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, unboxedAnbImage,
                                                   /*nativeFenceFd=*/-1, VK_NULL_HANDLE,
                                                   unboxedFence));
        EXPECT_EQ(1, sSubmitCalls.load());

        // QSRI on the lost device short-circuits and signals mQsriTimeline so callbacks fire.
        int fenceFd = 0;
        EXPECT_EQ(VK_ERROR_DEVICE_LOST,
                  mState->on_vkQueueSignalReleaseImageANDROID(
                      &mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 0, nullptr,
                      unboxedAnbImage, &fenceFd));
        EXPECT_TRUE(qsriCallbackFired);

        deviceVk->vkQueueSubmit = realSubmit;
        mState->on_vkDestroyFence(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedFence,
                                  nullptr);
        delete_VkFence(Boxed<VkFence>(rawBoxedFence));
        mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                  unboxedAnbImage, nullptr);
        delete_VkImage(Boxed<VkImage>(rawBoxedAnbImage));
        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;
        mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
        mBoxedInstance = VK_NULL_HANDLE;
        EXPECT_EQ(baselineHandles, sBoxedHandleManager.getHandlesCount());
    }
}

TEST(VkAndroidNativeBufferDeviceLostTest, AnbQsriRuntimeDeviceLostPathsRecoverAndSignalTimeline) {
    struct QsriScenario {
        bool useVulkanNativeImage;
        VkResult qsriCreateFenceResult;
        VkResult submitResult;
        VkResult waitResult;
        VkResult expectedQsriResult;
        int expectedDestroyedQsriFences;
        bool expectAsyncTask;
    };

    const QsriScenario scenarios[] = {
        // 1. getFenceFromPool() returns VK_ERROR_DEVICE_LOST.
        {false, VK_ERROR_DEVICE_LOST, VK_SUCCESS, VK_SUCCESS, VK_ERROR_DEVICE_LOST, 0, false},
        // 2. vkQueueSubmit() returns VK_ERROR_DEVICE_LOST; qsriFence is returned to pool.
        {false, VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_SUCCESS, VK_ERROR_DEVICE_LOST, 1, false},
        // 3. mUseVulkanNativeImage async wait returns VK_ERROR_DEVICE_LOST; onDeviceLost runs.
        {true, VK_SUCCESS, VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_SUCCESS, 1, true},
        // 4. Non-native synchronous wait returns VK_ERROR_DEVICE_LOST; skips staging readback.
        {false, VK_SUCCESS, VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_ERROR_DEVICE_LOST, 1, false},
    };

    static const VkFence kQueueFence = reinterpret_cast<VkFence>(0xc002'7010ULL);
    static const VkFence kQsriFence = reinterpret_cast<VkFence>(0xc002'7020ULL);

    for (size_t i = 0; i < std::size(scenarios); ++i) {
        const auto& sc = scenarios[i];
        SCOPED_TRACE(i);

        static std::atomic<int> sCreateFenceCalls{0};
        static std::atomic<VkResult> sQsriCreateFenceResult{VK_SUCCESS};
        static std::atomic<VkResult> sSubmitResult{VK_SUCCESS};
        static std::atomic<VkResult> sWaitResult{VK_SUCCESS};
        static std::atomic<int> sDestroyedQsriFences{0};
        static std::atomic<int> sInvalidateCalls{0};
        sCreateFenceCalls.store(0);
        sQsriCreateFenceResult.store(sc.qsriCreateFenceResult);
        sSubmitResult.store(sc.submitResult);
        sWaitResult.store(sc.waitResult);
        sDestroyedQsriFences.store(0);
        sInvalidateCalls.store(0);

        VulkanDispatch vk = {};
        vk.vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*,
                                    const VkAllocationCallbacks*,
                                    VkCommandPool* outPool) -> VkResult {
            *outPool = reinterpret_cast<VkCommandPool>(0xc002'7001ULL);
            return VK_SUCCESS;
        };
        vk.vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*,
                                         VkCommandBuffer* outCb) -> VkResult {
            *outCb = reinterpret_cast<VkCommandBuffer>(0xc002'7002ULL);
            return VK_SUCCESS;
        };
        vk.vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                              VkFence* outFence) -> VkResult {
            const int callIdx = sCreateFenceCalls.fetch_add(1);
            if (callIdx == 0) {
                // QueueState::setup() fence.
                *outFence = kQueueFence;
                return VK_SUCCESS;
            }
            const VkResult res = sQsriCreateFenceResult.load();
            if (res == VK_SUCCESS) {
                *outFence = kQsriFence;
            }
            return res;
        };
        vk.vkBeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) -> VkResult {
            return VK_SUCCESS;
        };
        vk.vkCmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                     VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                     const VkBufferMemoryBarrier*, uint32_t,
                                     const VkImageMemoryBarrier*) {};
        vk.vkCmdCopyImageToBuffer = [](VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, uint32_t,
                                       const VkBufferImageCopy*) {};
        vk.vkEndCommandBuffer = [](VkCommandBuffer) -> VkResult { return VK_SUCCESS; };
        vk.vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
            return sSubmitResult.load();
        };
        vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                uint64_t) -> VkResult { return sWaitResult.load(); };
        vk.vkInvalidateMappedMemoryRanges = [](VkDevice, uint32_t,
                                               const VkMappedMemoryRange*) -> VkResult {
            sInvalidateCalls.fetch_add(1);
            return VK_SUCCESS;
        };
        vk.vkQueueWaitIdle = [](VkQueue) -> VkResult { return VK_SUCCESS; };
        vk.vkFreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*) {};
        vk.vkDestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks*) {};
        vk.vkDestroyFence = [](VkDevice, VkFence fence, const VkAllocationCallbacks*) {
            if (fence == kQsriFence) {
                sDestroyedQsriFences.fetch_add(1);
            }
        };
        vk.vkDestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks*) {};

        FakeAnbGlobalState fakeGlobalState;
        auto fakeEmu = AndroidNativeBufferInfoTestPeer::createEmulationForTest(&fakeGlobalState);
        VkDevice dev = reinterpret_cast<VkDevice>(0xc002'7100ULL + i * 0x10);
        VkQueue queue = reinterpret_cast<VkQueue>(0xc002'7101ULL + i * 0x10);
        VkImage img = reinterpret_cast<VkImage>(0xc002'7102ULL + i * 0x10);
        std::mutex queueMutex;

        bool qsriCallbackFired = false;
        bool onDeviceLostFired = false;
        {
            auto anbInfo = AndroidNativeBufferInfoTestPeer::createForTest(
                &vk, dev, img, sc.useVulkanNativeImage);
            ASSERT_TRUE(anbInfo->registerQsriCallback(img, [&]() { qsriCallbackFired = true; })
                            .CallbackScheduledOrFired());

            int fenceFd = 0;
            EXPECT_EQ(sc.expectedQsriResult,
                      anbInfo->on_vkQueueSignalReleaseImageANDROID(
                          fakeEmu.get(), &vk, /*queueFamilyIndex=*/0, queue, &queueMutex, 0,
                          nullptr, &fenceFd, [&]() { onDeviceLostFired = true; }));
            EXPECT_EQ(-1, fenceFd);
            EXPECT_EQ(1, fakeGlobalState.lockCount);
            EXPECT_EQ(1, fakeGlobalState.unlockCount);
            EXPECT_EQ(0, sInvalidateCalls.load());

            if (sc.expectAsyncTask) {
                ASSERT_EQ(1u, fakeGlobalState.pendingTasks.size());
                EXPECT_FALSE(qsriCallbackFired);
                EXPECT_FALSE(onDeviceLostFired);
                fakeGlobalState.runPendingAsyncWork();
                EXPECT_TRUE(onDeviceLostFired);
            } else {
                EXPECT_TRUE(fakeGlobalState.pendingTasks.empty());
                EXPECT_FALSE(onDeviceLostFired);
            }
            EXPECT_TRUE(qsriCallbackFired);
        }
        EXPECT_EQ(sc.expectedDestroyedQsriFences, sDestroyedQsriFences.load());
    }
}

class VkDecoderGlobalStateVirtualQueueTimelineTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();

        mVk = vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(mVk, nullptr);

        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.VulkanBatchedDescriptorSetUpdate.setEnabled(true);
        features.VulkanVirtualQueue.setEnabled(true);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        mVkEmu = VkEmulation::create(mVk, {}, features);
        ASSERT_NE(mVkEmu, nullptr);

        VkDecoderGlobalState::initialize(mVkEmu.get());
        mState = VkDecoderGlobalState::get();
        ASSERT_NE(mState, nullptr);

        mThreadInfo = std::make_unique<RenderThreadInfoVk>();
        mThreadInfo->ctx_id = 1;

        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sNextFence = 0x4310'0000ULL;
            sNextSemaphore = 0x4320'0000ULL;
            sSubmitCount.store(0);
            sRealDestroyDevice.clear();
        }
    }

    void TearDown() override {
        for (const auto& boxedSem : mSemaphores) {
            mState->on_vkDestroySemaphore(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          try_unbox_VkSemaphore(boxedSem), nullptr);
            delete_VkSemaphore(boxedSem);
        }
        mSemaphores.clear();
        for (const auto& boxedFence : mFences) {
            mState->on_vkDestroyFence(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                      try_unbox_VkFence(boxedFence), nullptr);
            delete_VkFence(boxedFence);
        }
        mFences.clear();
        if (mBoxedDevice != VK_NULL_HANDLE) {
            mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
            mBoxedDevice = VK_NULL_HANDLE;
        }
        if (mBoxedInstance != VK_NULL_HANDLE) {
            mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                         nullptr);
            mBoxedInstance = VK_NULL_HANDLE;
        }
        mThreadInfo.reset();
        VkDecoderGlobalState::reset();
        mVkEmu.reset();
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sRealDestroyDevice.clear();
        }
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    void createVirtualQueueDevice() {
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "VkDecoderGlobalStateVirtualQueueTimelineTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_2,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                          &instanceCi, nullptr, &mBoxedInstance));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedInstance);

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
        ASSERT_NE(VK_NULL_HANDLE, mBoxedPhysDev);

        uint32_t qfCount = 0;
        mState->on_vkGetPhysicalDeviceQueueFamilyProperties(&mPool, kInvalidSnapshotApiCallHandle,
                                                            mBoxedPhysDev, &qfCount, nullptr);
        ASSERT_GT(qfCount, 0u);
        std::vector<VkQueueFamilyProperties> qfProps(qfCount);
        mState->on_vkGetPhysicalDeviceQueueFamilyProperties(
            &mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &qfCount, qfProps.data());

        uint32_t graphicsFamily = 0;
        bool foundVirtualGraphicsFamily = false;
        for (uint32_t i = 0; i < qfCount; ++i) {
            if ((qfProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qfProps[i].queueCount >= 2) {
                graphicsFamily = i;
                foundVirtualGraphicsFamily = true;
                break;
            }
        }
        ASSERT_TRUE(foundVirtualGraphicsFamily);

        const float queuePriorities[2] = {1.0f, 1.0f};
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = graphicsFamily,
            .queueCount = 2,
            .pQueuePriorities = queuePriorities,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                            &deviceCi, nullptr, &mBoxedDevice));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedDevice);

        mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                    graphicsFamily, 0, &mBoxedQueue0);
        ASSERT_NE(VK_NULL_HANDLE, mBoxedQueue0);

        VkDevice unboxedDevice = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(nullptr, deviceVk);
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            sRealDestroyDevice[unboxedDevice] =
                deviceVk->vkDestroyDevice ? deviceVk->vkDestroyDevice : mVk->vkDestroyDevice;
        }
        deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
        deviceVk->vkDestroyDevice = &fakeDestroyDevice;
        deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
        deviceVk->vkCreateFence = &fakeCreateFence;
        deviceVk->vkDestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};
        deviceVk->vkGetFenceStatus = [](VkDevice, VkFence) -> VkResult { return VK_SUCCESS; };
        deviceVk->vkResetFences = [](VkDevice, uint32_t, const VkFence*) -> VkResult {
            return VK_SUCCESS;
        };
        deviceVk->vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                                       uint64_t) -> VkResult { return VK_SUCCESS; };
        deviceVk->vkCreateSemaphore = &fakeCreateSemaphore;
        deviceVk->vkDestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
        deviceVk->vkSignalSemaphore = [](VkDevice, const VkSemaphoreSignalInfo*) -> VkResult {
            return VK_SUCCESS;
        };
        deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
            sSubmitCount.fetch_add(1, std::memory_order_seq_cst);
            return VK_SUCCESS;
        };
        deviceVk->vkQueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2*,
                                      VkFence) -> VkResult {
            sSubmitCount.fetch_add(1, std::memory_order_seq_cst);
            return VK_SUCCESS;
        };
    }

    VkSemaphore createSemaphore(bool timeline, uint64_t initialValue = 0) {
        VkSemaphoreTypeCreateInfo typeCi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = timeline ? VK_SEMAPHORE_TYPE_TIMELINE : VK_SEMAPHORE_TYPE_BINARY,
            .initialValue = initialValue,
        };
        VkSemaphoreCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = timeline ? &typeCi : nullptr,
        };
        VkSemaphore rawBoxed = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, &ci, nullptr, &rawBoxed));
        Boxed<VkSemaphore> boxed(rawBoxed);
        mSemaphores.push_back(boxed);
        return unbox_VkSemaphore(boxed);
    }

    VkFence createFence() {
        VkFenceCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        };
        VkFence rawBoxed = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &ci, nullptr, &rawBoxed));
        Boxed<VkFence> boxed(rawBoxed);
        mFences.push_back(boxed);
        return unbox_VkFence(boxed);
    }

    static void fakeDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
        PFN_vkDestroyDevice realDestroy = nullptr;
        {
            std::lock_guard<std::mutex> lock(sFakeMutex);
            auto it = sRealDestroyDevice.find(device);
            if (it != sRealDestroyDevice.end()) {
                realDestroy = it->second;
                sRealDestroyDevice.erase(it);
            }
        }
        if (realDestroy) {
            realDestroy(device, pAllocator);
        }
    }

    static VkResult fakeCreateFence(VkDevice, const VkFenceCreateInfo*,
                                    const VkAllocationCallbacks*, VkFence* pFence) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        *pFence = reinterpret_cast<VkFence>(sNextFence++);
        return VK_SUCCESS;
    }

    static VkResult fakeCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*,
                                        const VkAllocationCallbacks*, VkSemaphore* pSemaphore) {
        std::lock_guard<std::mutex> lock(sFakeMutex);
        *pSemaphore = reinterpret_cast<VkSemaphore>(sNextSemaphore++);
        return VK_SUCCESS;
    }

    VulkanDispatch* mVk = nullptr;
    std::unique_ptr<VkEmulation> mVkEmu;
    VkDecoderGlobalState* mState = nullptr;
    std::unique_ptr<RenderThreadInfoVk> mThreadInfo;
    gfxstream::base::BumpPool mPool;
    VkInstance mBoxedInstance = VK_NULL_HANDLE;
    VkPhysicalDevice mBoxedPhysDev = VK_NULL_HANDLE;
    VkDevice mBoxedDevice = VK_NULL_HANDLE;
    VkQueue mBoxedQueue0 = VK_NULL_HANDLE;
    uint64_t mBaselineHandles = 0;
    std::vector<Boxed<VkSemaphore>> mSemaphores;
    std::vector<Boxed<VkFence>> mFences;

    static inline std::mutex sFakeMutex;
    static inline uint64_t sNextFence = 0x4310'0000ULL;
    static inline uint64_t sNextSemaphore = 0x4320'0000ULL;
    static inline std::atomic<int> sSubmitCount{0};
    static inline std::unordered_map<VkDevice, PFN_vkDestroyDevice> sRealDestroyDevice;
};

TEST_F(VkDecoderGlobalStateVirtualQueueTimelineTest,
       SubmitWaitTimelineSignalBinaryWithNullSignalValues) {
    createVirtualQueueDevice();

    VkSemaphore waitTimeline = createSemaphore(/*timeline=*/true, /*initialValue=*/1);
    VkSemaphore signalBinary = createSemaphore(/*timeline=*/false);
    VkFence fence = createFence();

    uint64_t waitValue = 1;
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo timelineSi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitValue,
        .signalSemaphoreValueCount = 0,
        .pSignalSemaphoreValues = nullptr,
    };
    VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timelineSi,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &waitTimeline,
        .pWaitDstStageMask = &waitStage,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &signalBinary,
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue0, 1, &submitInfo, fence));
    EXPECT_EQ(1, sSubmitCount.load());
}

TEST_F(VkDecoderGlobalStateVirtualQueueTimelineTest,
       SubmitWaitBinarySignalTimelineWithNullWaitValues) {
    createVirtualQueueDevice();

    VkSemaphore waitBinary = createSemaphore(/*timeline=*/false);
    VkSemaphore signalTimeline = createSemaphore(/*timeline=*/true, /*initialValue=*/0);
    VkFence fence1 = createFence();
    VkFence fence2 = createFence();

    uint64_t signalValue = 2;
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo timelineSi1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 0,
        .pWaitSemaphoreValues = nullptr,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signalValue,
    };
    VkSubmitInfo submit1 = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timelineSi1,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &waitBinary,
        .pWaitDstStageMask = &waitStage,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &signalTimeline,
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue0, 1, &submit1, fence1));
    EXPECT_EQ(1, sSubmitCount.load());

    uint64_t waitValue = 2;
    VkTimelineSemaphoreSubmitInfo timelineSi2 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitValue,
    };
    VkSubmitInfo submit2 = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timelineSi2,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &signalTimeline,
        .pWaitDstStageMask = &waitStage,
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue0, 1, &submit2, fence2));
    EXPECT_EQ(2, sSubmitCount.load());
}

TEST_F(VkDecoderGlobalStateVirtualQueueTimelineTest,
       DeferredWaitBeforeSignalWithMixedBinaryAndNullSignalValues) {
    createVirtualQueueDevice();

    VkSemaphore waitTimeline = createSemaphore(/*timeline=*/true, /*initialValue=*/0);
    VkSemaphore waitBinary = createSemaphore(/*timeline=*/false);
    VkSemaphore signalBinary = createSemaphore(/*timeline=*/false);
    VkFence fence = createFence();

    VkSemaphore waitSemaphores[2] = {waitTimeline, waitBinary};
    uint64_t waitValues[2] = {5, 0xdeadbeefULL};
    VkPipelineStageFlags waitStages[2] = {
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    };
    VkTimelineSemaphoreSubmitInfo timelineSi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 2,
        .pWaitSemaphoreValues = waitValues,
        .signalSemaphoreValueCount = 0,
        .pSignalSemaphoreValues = nullptr,
    };
    VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timelineSi,
        .waitSemaphoreCount = 2,
        .pWaitSemaphores = waitSemaphores,
        .pWaitDstStageMask = waitStages,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &signalBinary,
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue0, 1, &submitInfo, fence));
    EXPECT_EQ(0, sSubmitCount.load());

    VkSemaphoreSignalInfo signalInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = waitTimeline,
        .value = 5,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkSignalSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &signalInfo));
    EXPECT_EQ(1, sSubmitCount.load());
}

class VkDecoderGlobalStateShadowedConsumerTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    void SetUp() override {
        mVk = vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(mVk, nullptr);

        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(true);
        features.GuestVulkanOnly.setEnabled(true);
        features.VulkanBatchedDescriptorSetUpdate.setEnabled(false);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        mVkEmu = VkEmulation::create(mVk, {}, features);
        ASSERT_NE(mVkEmu, nullptr);

        VkDecoderGlobalState::initialize(mVkEmu.get());
        mState = VkDecoderGlobalState::get();
        ASSERT_NE(mState, nullptr);

        mThreadInfo = std::make_unique<RenderThreadInfoVk>();
        mThreadInfo->ctx_id = 1;
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
    }

    void TearDown() override {
        if (mBoxedDevice != VK_NULL_HANDLE) {
            mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
            mBoxedDevice = VK_NULL_HANDLE;
        }
        if (mBoxedInstance != VK_NULL_HANDLE) {
            mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                         nullptr);
            mBoxedInstance = VK_NULL_HANDLE;
        }
        for (uint32_t cb : mCreatedColorBuffers) {
            mVkEmu->teardownVkColorBuffer(cb);
        }
        mCreatedColorBuffers.clear();
        mThreadInfo.reset();
        VkDecoderGlobalState::reset();
        mVkEmu.reset();
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    void createInstanceAndDevice(uint32_t apiVersion = VK_API_VERSION_1_3,
                                 bool enableSync2 = false) {
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "VkDecoderGlobalStateShadowedConsumerTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = apiVersion,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                          &instanceCi, nullptr, &mBoxedInstance));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedInstance);

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
        ASSERT_NE(VK_NULL_HANDLE, mBoxedPhysDev);

        VkPhysicalDeviceSynchronization2Features sync2Features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
            .pNext = nullptr,
            .synchronization2 = VK_TRUE,
        };
        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = enableSync2 ? static_cast<const void*>(&sync2Features) : nullptr,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                            &deviceCi, nullptr, &mBoxedDevice));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedDevice);

        mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                    &mBoxedQueue);
        ASSERT_NE(VK_NULL_HANDLE, mBoxedQueue);
    }

    struct ShadowedImageBundle {
        VkImage boxedImage = VK_NULL_HANDLE;
        VkImage unboxedImage = VK_NULL_HANDLE;
        VkDeviceMemory boxedMemory = VK_NULL_HANDLE;
        VkDeviceMemory unboxedMemory = VK_NULL_HANDLE;
        VkImageView boxedView = VK_NULL_HANDLE;
        VkImageView unboxedView = VK_NULL_HANDLE;
    };

    struct ScopedStripLinearColorAttachment {
        VulkanDispatch* instanceVk = nullptr;
        inline static PFN_vkGetPhysicalDeviceFormatProperties sReal = nullptr;

        explicit ScopedStripLinearColorAttachment(VulkanDispatch* instVk) : instanceVk(instVk) {
            sReal = instanceVk->vkGetPhysicalDeviceFormatProperties;
            instanceVk->vkGetPhysicalDeviceFormatProperties =
                [](VkPhysicalDevice physDev, VkFormat format, VkFormatProperties* pProps) {
                    if (sReal) {
                        sReal(physDev, format, pProps);
                    } else {
                        *pProps = {};
                    }
                    pProps->linearTilingFeatures &= ~VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
                };
        }
        ~ScopedStripLinearColorAttachment() {
            if (instanceVk) {
                instanceVk->vkGetPhysicalDeviceFormatProperties = sReal;
            }
        }
    };

    ShadowedImageBundle createShadowedImage(
        uint32_t cbHandle,
        VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
        ShadowedImageBundle out;
        EXPECT_TRUE(mVkEmu->createVkColorBuffer(
            4, 4, GfxstreamFormat::R8G8B8A8_UNORM, cbHandle, /*vulkanOnly=*/true,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            /*mipLevels=*/1));
        mCreatedColorBuffers.push_back(cbHandle);

        const VkImageCreateInfo imageCi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {4, 4, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &imageCi, nullptr,
                                                       &out.boxedImage));
        out.unboxedImage = unbox_VkImage(Boxed<VkImage>(out.boxedImage));

        VkImportColorBufferGOOGLE importCb = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
            .colorBuffer = cbHandle,
        };
        const VkMemoryAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &importCb,
            .allocationSize = 4096,
            .memoryTypeIndex = 0,
        };
        EXPECT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, &allocInfo, nullptr,
                                                          &out.boxedMemory));
        out.unboxedMemory = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(out.boxedMemory));

        EXPECT_EQ(VK_SUCCESS,
                  mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               out.unboxedImage, out.unboxedMemory, 0));

        const VkImageViewCreateInfo viewCi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = out.unboxedImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        EXPECT_EQ(VK_SUCCESS, mState->on_vkCreateImageView(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, &viewCi, nullptr,
                                                           &out.boxedView));
        out.unboxedView = unbox_VkImageView(Boxed<VkImageView>(out.boxedView));
        return out;
    }

    VulkanDispatch* mVk = nullptr;
    std::unique_ptr<VkEmulation> mVkEmu;
    VkDecoderGlobalState* mState = nullptr;
    std::unique_ptr<RenderThreadInfoVk> mThreadInfo;
    gfxstream::base::BumpPool mPool;
    VkInstance mBoxedInstance = VK_NULL_HANDLE;
    VkPhysicalDevice mBoxedPhysDev = VK_NULL_HANDLE;
    VkDevice mBoxedDevice = VK_NULL_HANDLE;
    VkQueue mBoxedQueue = VK_NULL_HANDLE;
    std::vector<uint32_t> mCreatedColorBuffers;
    uint64_t mBaselineHandles = 0;
};

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       ConsumerSubmitWithoutBarrierAcquiresLinearContentsAndStripsDedicatedImport) {
    // Check whether the host Vulkan driver supports Vulkan 1.3 synchronization2.
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    const bool useSync2 = (hostApiVersion >= VK_API_VERSION_1_3);
    createInstanceAndDevice(hostApiVersion, /*enableSync2=*/useSync2);

    constexpr uint32_t kWidth = 4;
    constexpr uint32_t kHeight = 4;
    constexpr uint32_t kColorBufferHandle = 9101;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(
        kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM, kColorBufferHandle, /*vulkanOnly=*/true,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        /*mipLevels=*/1));
    mCreatedColorBuffers.push_back(kColorBufferHandle);

    // Initialize ColorBuffer memory to zero (simulating newly allocated swapchain buffer).
    std::vector<uint8_t> zeros(kWidth * kHeight * 4, 0);
    ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(kColorBufferHandle, zeros));

    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);

    // Strip VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT from linearTilingFeatures so
    // performShadowImageBindLocked() takes the ShadowedImageMemory path even on Lavapipe
    // (reproducing KosmicKrisp / MoltenVK / NVIDIA behavior).
    static PFN_vkGetPhysicalDeviceFormatProperties sRealGetFormatProps = nullptr;
    sRealGetFormatProps = instanceVk->vkGetPhysicalDeviceFormatProperties;
    instanceVk->vkGetPhysicalDeviceFormatProperties =
        [](VkPhysicalDevice physDev, VkFormat format, VkFormatProperties* pProps) {
            if (sRealGetFormatProps) {
                sRealGetFormatProps(physDev, format, pProps);
            } else {
                *pProps = {};
            }
            pProps->linearTilingFeatures &= ~VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        };

    // Intercept vkAllocateMemory, vkQueueSubmit, vkQueueSubmit2, and vkDestroyCommandPool to
    // observe host calls while forwarding to the real driver.
    static PFN_vkAllocateMemory sRealAllocMemory = nullptr;
    static bool sObservedDedicatedOnColorBufferImport = false;
    static int sAllocMemoryCalls = 0;
    sRealAllocMemory = deviceVk->vkAllocateMemory;
    sObservedDedicatedOnColorBufferImport = false;
    sAllocMemoryCalls = 0;
    deviceVk->vkAllocateMemory = [](VkDevice dev, const VkMemoryAllocateInfo* pAi,
                                    const VkAllocationCallbacks* pAlloc,
                                    VkDeviceMemory* pMem) -> VkResult {
        ++sAllocMemoryCalls;
        if (sAllocMemoryCalls == 1) {
            // First allocation is the guest ColorBuffer import: VkMemoryDedicatedAllocateInfo
            // referencing the optimal image must have been stripped.
            sObservedDedicatedOnColorBufferImport =
                (vk_find_struct<VkMemoryDedicatedAllocateInfo>(pAi) != nullptr);
        }
        return sRealAllocMemory(dev, pAi, pAlloc, pMem);
    };

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    static VkPipelineStageFlags sLastSubmitWaitStage = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
            sLastSubmitWaitStage =
                (pSubmits[0].waitSemaphoreCount > 0 && pSubmits[0].pWaitDstStageMask)
                    ? pSubmits[0].pWaitDstStageMask[0]
                    : 0;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    static PFN_vkQueueSubmit2 sRealQueueSubmit2 = nullptr;
    static uint32_t sLastSubmit2CmdCount = 0;
    static VkPipelineStageFlags2 sLastSubmit2WaitStage = 0;
    sRealQueueSubmit2 = deviceVk->vkQueueSubmit2;
    if (sRealQueueSubmit2) {
        deviceVk->vkQueueSubmit2 = [](VkQueue q, uint32_t submitCount,
                                      const VkSubmitInfo2* pSubmits, VkFence fence) -> VkResult {
            if (submitCount > 0) {
                sLastSubmit2CmdCount = pSubmits[0].commandBufferInfoCount;
                sLastSubmit2WaitStage =
                    (pSubmits[0].waitSemaphoreInfoCount > 0 && pSubmits[0].pWaitSemaphoreInfos)
                        ? pSubmits[0].pWaitSemaphoreInfos[0].stageMask
                        : 0;
            }
            return sRealQueueSubmit2(q, submitCount, pSubmits, fence);
        };
    }

    static PFN_vkDestroyCommandPool sRealDestroyCmdPool = nullptr;
    static int sDestroyCmdPoolCount = 0;
    sRealDestroyCmdPool = deviceVk->vkDestroyCommandPool;
    sDestroyCmdPoolCount = 0;
    deviceVk->vkDestroyCommandPool = [](VkDevice dev, VkCommandPool pool,
                                        const VkAllocationCallbacks* pAlloc) {
        ++sDestroyCmdPoolCount;
        sRealDestroyCmdPool(dev, pool, pAlloc);
    };

    // Create an OPTIMAL VkImage with COLOR_ATTACHMENT + SAMPLED + TRANSFER_SRC (matching XR
    // SpaceFlinger/CPM imported AHB images).
    const VkImageCreateInfo imageCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {kWidth, kHeight, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &imageCi, nullptr, &boxedImage));
    const VkImage unboxedImage = unbox_VkImage(Boxed<VkImage>(boxedImage));

    // Import ColorBuffer with VkMemoryDedicatedAllocateInfo pointing to the optimal image.
    VkMemoryDedicatedAllocateInfo dedicatedAi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = unboxedImage,
        .buffer = VK_NULL_HANDLE,
    };
    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = &dedicatedAi,
        .colorBuffer = kColorBufferHandle,
    };
    const VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = 4096,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMemory = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          &allocInfo, nullptr, &boxedMemory));
    EXPECT_FALSE(sObservedDedicatedOnColorBufferImport);
    const VkDeviceMemory unboxedMemory = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMemory));

    // Bind memory -> creates ShadowedImageMemory (allocating optimalImageMemory as 2nd alloc).
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                           unboxedImage, unboxedMemory, 0));
    EXPECT_EQ(2, sAllocMemoryCalls);

    // Create image view, descriptor set layout, pipeline layout, pool, and descriptor set.
    const VkImageViewCreateInfo viewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = unboxedImage,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .components = {},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView boxedView = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImageView(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &viewCi, nullptr, &boxedView));
    const VkImageView unboxedView = unbox_VkImageView(Boxed<VkImageView>(boxedView));

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));

    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));

    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkDescriptorImageInfo descImgInfo = {
        .sampler = VK_NULL_HANDLE,
        .imageView = unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &descImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    // Allocate host-visible staging buffer directly on the real device to read back `optimalImage`.
    const VkDevice unboxedDevice = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    const VkPhysicalDevice unboxedPhysDev =
        unbox_VkPhysicalDevice(Boxed<VkPhysicalDevice>(mBoxedPhysDev));
    const VkDeviceSize readbackSize = kWidth * kHeight * 4;
    const VkBufferCreateInfo bufCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = readbackSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer readbackBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, deviceVk->vkCreateBuffer(unboxedDevice, &bufCi, nullptr, &readbackBuf));
    VkMemoryRequirements bufReqs = {};
    deviceVk->vkGetBufferMemoryRequirements(unboxedDevice, readbackBuf, &bufReqs);
    VkPhysicalDeviceMemoryProperties memProps = {};
    instanceVk->vkGetPhysicalDeviceMemoryProperties(unboxedPhysDev, &memProps);
    uint32_t hostMemType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((bufReqs.memoryTypeBits & (1u << i)) != 0 &&
            (memProps.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            hostMemType = i;
            break;
        }
    }
    ASSERT_NE(UINT32_MAX, hostMemType);
    const VkMemoryAllocateInfo bufAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bufReqs.size,
        .memoryTypeIndex = hostMemType,
    };
    VkDeviceMemory readbackMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              sRealAllocMemory(unboxedDevice, &bufAllocInfo, nullptr, &readbackMem));
    ASSERT_EQ(VK_SUCCESS, deviceVk->vkBindBufferMemory(unboxedDevice, readbackBuf, readbackMem, 0));
    void* readbackPtr = nullptr;
    ASSERT_EQ(VK_SUCCESS,
              deviceVk->vkMapMemory(unboxedDevice, readbackMem, 0, readbackSize, 0, &readbackPtr));

    // Create command pool and command buffer via VkDecoderGlobalState.
    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));

    const VkSemaphoreCreateInfo semCi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore boxedSem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &semCi, nullptr, &boxedSem));
    const VkSemaphore unboxedSem = unbox_VkSemaphore(Boxed<VkSemaphore>(boxedSem));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Submit 1 (initial one-time import transition, like CPM's ImportedImageCache):
    // Transition UNDEFINED -> GENERAL while ColorBuffer is empty (zeros).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &unboxedSem,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Producer writes frame 1 pixels (0xFF112233) into the shared linear ColorBuffer.
    std::vector<uint8_t> frame1(kWidth * kHeight * 4);
    for (size_t i = 0; i < frame1.size(); i += 4) {
        frame1[i + 0] = 0x33;
        frame1[i + 1] = 0x22;
        frame1[i + 2] = 0x11;
        frame1[i + 3] = 0xFF;
    }
    ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(kColorBufferHandle, frame1));

    // Submit 2 (consumer frame via vkQueueSubmit with NO barrier on `unboxedImage`, only
    // vkCmdBindDescriptorSets): directly copy `optimalImage` via driver dispatch to prove the
    // descriptor-set pre-submit acquire populated `optimalImage`.
    std::memset(readbackPtr, 0, readbackSize);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    const VkBufferImageCopy copyRegion = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {0, 0, 0},
        .imageExtent = {kWidth, kHeight, 1},
    };
    deviceVk->vkCmdCopyImageToBuffer(unboxedCmdBuf, unboxedImage, VK_IMAGE_LAYOUT_GENERAL,
                                     readbackBuf, 1, &copyRegion);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    const VkSubmitInfo frame1Submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &unboxedSem,
    };
    sLastSubmitCmdCount = 0;
    sLastSubmitWaitStage = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &frame1Submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    EXPECT_NE(0u, sLastSubmitWaitStage & VK_PIPELINE_STAGE_TRANSFER_BIT);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(0, std::memcmp(readbackPtr, frame1.data(), readbackSize));

    // Submit 3 (vkQueueSubmit2 with updated frame 2 pixels, still no barrier):
    if (useSync2 && sRealQueueSubmit2 != nullptr) {
        std::vector<uint8_t> frame2(kWidth * kHeight * 4);
        for (size_t i = 0; i < frame2.size(); i += 4) {
            frame2[i + 0] = 0x66;
            frame2[i + 1] = 0x55;
            frame2[i + 2] = 0x44;
            frame2[i + 3] = 0xFF;
        }
        ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(kColorBufferHandle, frame2));
        std::memset(readbackPtr, 0, readbackSize);

        const VkSemaphoreSubmitInfo waitSem2 = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = unboxedSem,
            .stageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        };
        const VkCommandBufferSubmitInfo cmdInfo2 = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = unboxedCmdBuf,
        };
        const VkSubmitInfo2 frame2Submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = 1,
            .pWaitSemaphoreInfos = &waitSem2,
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &cmdInfo2,
        };
        sLastSubmit2CmdCount = 0;
        sLastSubmit2WaitStage = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkQueueSubmit2(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                            &frame2Submit, VK_NULL_HANDLE));
        EXPECT_EQ(2u, sLastSubmit2CmdCount);
        EXPECT_NE(0u, sLastSubmit2WaitStage & VK_PIPELINE_STAGE_2_TRANSFER_BIT);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedQueue));
        EXPECT_EQ(0, std::memcmp(readbackPtr, frame2.data(), readbackSize));
    }

    // Submit 4 (when guest command buffer already emits an external acquire barrier, no redundant
    // pre-submit sync command buffer is prepended).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    VkImageMemoryBarrier acqBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .dstQueueFamilyIndex = 0,
        .image = unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &acqBarrier);
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo explicitAcqSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &explicitAcqSubmit, VK_NULL_HANDLE));
    EXPECT_EQ(1u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Clean up direct staging buffer before device destruction.
    deviceVk->vkUnmapMemory(unboxedDevice, readbackMem);
    deviceVk->vkDestroyBuffer(unboxedDevice, readbackBuf, nullptr);
    deviceVk->vkFreeMemory(unboxedDevice, readbackMem, nullptr);

    // Destroy device and verify both guest command pool and internal ShadowSyncCommandPool were
    // destroyed cleanly.
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    EXPECT_GE(sDestroyCmdPoolCount, 2);

    // Restore instance dispatch pointer.
    instanceVk->vkGetPhysicalDeviceFormatProperties = sRealGetFormatProps;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       ShadowImageBindPrefersPureDeviceLocalOverHostCoherentMemory) {
    // Create instance, then intercept vkGetPhysicalDeviceMemoryProperties before
    // vkEnumeratePhysicalDevices so PhysicalDeviceInfo caches a MoltenVK-like memory layout:
    //   type 0: DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT | HOST_CACHED
    //   type 1: DEVICE_LOCAL (pure)
    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ShadowMemTypeSelectionTest",
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    ASSERT_NE(instanceVk, nullptr);

    static PFN_vkGetPhysicalDeviceMemoryProperties sRealGetMemProps = nullptr;
    sRealGetMemProps = instanceVk->vkGetPhysicalDeviceMemoryProperties;
    instanceVk->vkGetPhysicalDeviceMemoryProperties =
        [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* pProps) {
            *pProps = {};
            pProps->memoryHeapCount = 2;
            pProps->memoryHeaps[0] = {64ULL * 1024 * 1024, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
            pProps->memoryHeaps[1] = {64ULL * 1024 * 1024, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
            pProps->memoryTypeCount = 2;
            pProps->memoryTypes[0] = {
                .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                .heapIndex = 0,
            };
            pProps->memoryTypes[1] = {
                .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                .heapIndex = 1,
            };
        };

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];
    instanceVk->vkGetPhysicalDeviceMemoryProperties = sRealGetMemProps;

    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                        &deviceCi, nullptr, &mBoxedDevice));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(deviceVk, nullptr);

    constexpr uint32_t kColorBufferHandle = 9102;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(
        4, 4, GfxstreamFormat::R8G8B8A8_UNORM, kColorBufferHandle, /*vulkanOnly=*/true,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        /*mipLevels=*/1));
    mCreatedColorBuffers.push_back(kColorBufferHandle);

    // Strip linear color attachment support so ShadowedImageMemory is selected.
    static PFN_vkGetPhysicalDeviceFormatProperties sRealGetFormatProps2 = nullptr;
    sRealGetFormatProps2 = instanceVk->vkGetPhysicalDeviceFormatProperties;
    instanceVk->vkGetPhysicalDeviceFormatProperties =
        [](VkPhysicalDevice physDev, VkFormat format, VkFormatProperties* pProps) {
            if (sRealGetFormatProps2) {
                sRealGetFormatProps2(physDev, format, pProps);
            } else {
                *pProps = {};
            }
            pProps->linearTilingFeatures &= ~VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        };

    // Mock image memory requirements and optimalImageMemory allocation to avoid depending on
    // whether the host test ICD actually has 2 memory types.
    static PFN_vkGetImageMemoryRequirements sRealGetImgReqs = nullptr;
    static PFN_vkGetImageMemoryRequirements2 sRealGetImgReqs2 = nullptr;
    static PFN_vkGetImageMemoryRequirements2KHR sRealGetImgReqs2Khr = nullptr;
    static PFN_vkAllocateMemory sRealAllocMem = nullptr;
    static PFN_vkBindImageMemory sRealBindImgMem = nullptr;
    static PFN_vkFreeMemory sRealFreeMem = nullptr;
    static uint32_t sObservedOptimalMemTypeIndex = UINT32_MAX;
    static VkDeviceMemory sSyntheticOptimalMem = reinterpret_cast<VkDeviceMemory>(0x7777'0000ULL);
    static bool sInterceptBind = false;

    sRealGetImgReqs = deviceVk->vkGetImageMemoryRequirements;
    sRealGetImgReqs2 = deviceVk->vkGetImageMemoryRequirements2;
    sRealGetImgReqs2Khr = deviceVk->vkGetImageMemoryRequirements2KHR;
    sRealAllocMem = deviceVk->vkAllocateMemory;
    sRealBindImgMem = deviceVk->vkBindImageMemory;
    sRealFreeMem = deviceVk->vkFreeMemory;
    sObservedOptimalMemTypeIndex = UINT32_MAX;
    sInterceptBind = false;

    const VkImageCreateInfo imageCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {4, 4, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateImage(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &imageCi, nullptr, &boxedImage));
    const VkImage unboxedImage = unbox_VkImage(Boxed<VkImage>(boxedImage));

    VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = nullptr,
        .colorBuffer = kColorBufferHandle,
    };
    const VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = 4096,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMemory = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                          &allocInfo, nullptr, &boxedMemory));
    const VkDeviceMemory unboxedMemory = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMemory));

    // Now enable intercepts for performShadowImageBindLocked: report memoryTypeBits = 0x3
    // (both type 0 HOST_COHERENT and type 1 pure DEVICE_LOCAL valid).
    sInterceptBind = true;
    deviceVk->vkGetImageMemoryRequirements = [](VkDevice dev, VkImage img,
                                                VkMemoryRequirements* pReqs) {
        sRealGetImgReqs(dev, img, pReqs);
        pReqs->memoryTypeBits = 0x3u;
    };
    deviceVk->vkGetImageMemoryRequirements2 = [](VkDevice dev,
                                                 const VkImageMemoryRequirementsInfo2* pInfo,
                                                 VkMemoryRequirements2* pReqs2) {
        if (sRealGetImgReqs2) {
            sRealGetImgReqs2(dev, pInfo, pReqs2);
        } else {
            sRealGetImgReqs(dev, pInfo->image, &pReqs2->memoryRequirements);
        }
        pReqs2->memoryRequirements.memoryTypeBits = 0x3u;
    };
    deviceVk->vkGetImageMemoryRequirements2KHR = deviceVk->vkGetImageMemoryRequirements2;
    deviceVk->vkAllocateMemory = [](VkDevice dev, const VkMemoryAllocateInfo* pAi,
                                    const VkAllocationCallbacks* pAlloc,
                                    VkDeviceMemory* pMem) -> VkResult {
        if (sInterceptBind) {
            sObservedOptimalMemTypeIndex = pAi->memoryTypeIndex;
            *pMem = sSyntheticOptimalMem;
            return VK_SUCCESS;
        }
        return sRealAllocMem(dev, pAi, pAlloc, pMem);
    };
    deviceVk->vkBindImageMemory = [](VkDevice dev, VkImage img, VkDeviceMemory mem,
                                     VkDeviceSize offset) -> VkResult {
        if (mem == sSyntheticOptimalMem) {
            return VK_SUCCESS;
        }
        return sRealBindImgMem(dev, img, mem, offset);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* pAlloc) {
        if (mem == sSyntheticOptimalMem) {
            return;
        }
        sRealFreeMem(dev, mem, pAlloc);
    };

    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBindImageMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                           unboxedImage, unboxedMemory, 0));
    // Must pick type 1 (pure DEVICE_LOCAL), NOT type 0 (DEVICE_LOCAL | HOST_COHERENT).
    EXPECT_EQ(1u, sObservedOptimalMemTypeIndex);

    sInterceptBind = false;
    deviceVk->vkGetImageMemoryRequirements = sRealGetImgReqs;
    deviceVk->vkGetImageMemoryRequirements2 = sRealGetImgReqs2;
    deviceVk->vkGetImageMemoryRequirements2KHR = sRealGetImgReqs2Khr;
    deviceVk->vkAllocateMemory = sRealAllocMem;
    deviceVk->vkBindImageMemory = sRealBindImgMem;
    instanceVk->vkGetPhysicalDeviceFormatProperties = sRealGetFormatProps2;

    // Destroy device while vkFreeMemory still ignores sSyntheticOptimalMem.
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       CopiedTemplateDescriptorSetTriggersPreSubmitShadowAcquire) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9201);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));

    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));

    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 2,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    VkDescriptorSetLayout layouts[2] = {unboxedDsLayout, unboxedDsLayout};
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 2,
        .pSetLayouts = layouts,
    };
    VkDescriptorSet boxedSets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, boxedSets));
    const VkDescriptorSet srcDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[0]));
    const VkDescriptorSet dstDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSets[1]));

    const VkDescriptorUpdateTemplateEntry templateEntry = {
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .offset = 0,
        .stride = sizeof(VkDescriptorImageInfo),
    };
    const VkDescriptorUpdateTemplateCreateInfo templateCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .descriptorUpdateEntryCount = 1,
        .pDescriptorUpdateEntries = &templateEntry,
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
        .descriptorSetLayout = unboxedDsLayout,
    };
    VkDescriptorUpdateTemplate boxedTemplate = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorUpdateTemplate(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, &templateCi, nullptr,
                                                          &boxedTemplate));
    const VkDescriptorUpdateTemplate unboxedTemplate =
        unbox_VkDescriptorUpdateTemplate(Boxed<VkDescriptorUpdateTemplate>(boxedTemplate));

    // Populate srcDs exclusively via descriptor update template (does not populate allWrites).
    const VkDescriptorImageInfo dsImgInfo = {
        .sampler = VK_NULL_HANDLE,
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const uint32_t imgEntryIdx = 0;
    mState->on_vkUpdateDescriptorSetWithTemplateSizedGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, srcDs, unboxedTemplate, 1, 0, 0,
        &imgEntryIdx, nullptr, nullptr, &dsImgInfo, nullptr, nullptr);

    // Copy srcDs -> dstDs via VkCopyDescriptorSet.
    const VkCopyDescriptorSet copyDs = {
        .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
        .srcSet = srcDs,
        .srcBinding = 0,
        .srcArrayElement = 0,
        .dstSet = dstDs,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0,
                                      nullptr, 1, &copyDs);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));

    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Submit 1: transition UNDEFINED -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    sLastSubmitCmdCount = 0;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    // Submit 2: bind copied dstDs without any barrier -> must prepend pre-submit acquire.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &dstDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       TemplateDescriptorUpdateAlignsSubsequentEntriesAfterWrapBreak) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9202);

    // Single-binding layout with descriptorCount = 1.
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));

    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));

    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    // Entry 0 writes 2 descriptors starting at binding 0 (k=1 overflows layout and triggers early
    // break in ResolveDescriptorSetElementIndexWrapping); Entry 1 writes binding 0 from index 2 of
    // pImageInfos. Stub host template creation/update so this tests gfxstream's index tracking
    // cleanly regardless of ICD validation.
    static PFN_vkCreateDescriptorUpdateTemplate sRealCreateTmpl = nullptr;
    static PFN_vkDestroyDescriptorUpdateTemplate sRealDestroyTmpl = nullptr;
    static PFN_vkUpdateDescriptorSetWithTemplate sRealUpdateTmpl = nullptr;
    sRealCreateTmpl = deviceVk->vkCreateDescriptorUpdateTemplate;
    sRealDestroyTmpl = deviceVk->vkDestroyDescriptorUpdateTemplate;
    sRealUpdateTmpl = deviceVk->vkUpdateDescriptorSetWithTemplate;
    static VkDescriptorUpdateTemplate sFakeTmpl =
        reinterpret_cast<VkDescriptorUpdateTemplate>(0x8888'0001ULL);
    deviceVk->vkCreateDescriptorUpdateTemplate =
        [](VkDevice, const VkDescriptorUpdateTemplateCreateInfo*, const VkAllocationCallbacks*,
           VkDescriptorUpdateTemplate* pOut) -> VkResult {
        *pOut = sFakeTmpl;
        return VK_SUCCESS;
    };
    deviceVk->vkDestroyDescriptorUpdateTemplate =
        [](VkDevice dev, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks* alloc) {
            if (tmpl != sFakeTmpl && sRealDestroyTmpl) {
                sRealDestroyTmpl(dev, tmpl, alloc);
            }
        };
    deviceVk->vkUpdateDescriptorSetWithTemplate =
        [](VkDevice, VkDescriptorSet, VkDescriptorUpdateTemplate, const void*) {};

    const VkDescriptorUpdateTemplateEntry entries[2] = {
        {
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .offset = 0,
            .stride = sizeof(VkDescriptorImageInfo),
        },
        {
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .offset = 2 * sizeof(VkDescriptorImageInfo),
            .stride = sizeof(VkDescriptorImageInfo),
        },
    };
    const VkDescriptorUpdateTemplateCreateInfo templateCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .descriptorUpdateEntryCount = 2,
        .pDescriptorUpdateEntries = entries,
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
        .descriptorSetLayout = unboxedDsLayout,
    };
    VkDescriptorUpdateTemplate boxedTemplate = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorUpdateTemplate(&mPool, kInvalidSnapshotApiCallHandle,
                                                          mBoxedDevice, &templateCi, nullptr,
                                                          &boxedTemplate));
    const VkDescriptorUpdateTemplate unboxedTemplate =
        unbox_VkDescriptorUpdateTemplate(Boxed<VkDescriptorUpdateTemplate>(boxedTemplate));

    // Only index 2 carries the shadowed image view; indices 0 and 1 are null.
    const VkDescriptorImageInfo imageInfos[3] = {
        {.imageView = VK_NULL_HANDLE, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.imageView = VK_NULL_HANDLE, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.imageView = img.unboxedView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
    };
    const uint32_t imgEntryIndices[3] = {0, 0, 1};
    mState->on_vkUpdateDescriptorSetWithTemplateSizedGOOGLE(
        &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, unboxedDs, unboxedTemplate, 3, 0, 0,
        imgEntryIndices, nullptr, nullptr, imageInfos, nullptr, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    sLastSubmitCmdCount = 0;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    // Entry 1 must have read imageInfos[2] (img.unboxedView), not imageInfos[1] (VK_NULL_HANDLE).
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    (void)sRealCreateTmpl;
    (void)sRealUpdateTmpl;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       SecondaryCommandBufferLayoutPropagationOrderingAndDeepChain) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9203);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));

    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));

    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));

    const VkCommandBufferAllocateInfo priAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedPrimary = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &priAllocInfo, &boxedPrimary));
    const VkCommandBuffer unboxedPrimary =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimary));

    const VkCommandBufferAllocateInfo secAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedSecondaries[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &secAllocInfo, boxedSecondaries));
    const VkCommandBuffer secTransition =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedSecondaries[0]));
    const VkCommandBuffer secRead =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedSecondaries[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferInheritanceInfo inheritInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
    };
    const VkCommandBufferBeginInfo secBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
        .pInheritanceInfo = &inheritInfo,
    };
    const VkCommandBufferBeginInfo priBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Secondary 0: UNDEFINED -> GENERAL barrier.
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                              boxedSecondaries[0], &secBegin, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedSecondaries[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedSecondaries[0], decoderCtx));

    // Secondary 1: binds descriptor set sampling img (no barrier).
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                              boxedSecondaries[1], &secBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedSecondaries[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedSecondaries[1], decoderCtx));

    // Submit 1: primary executes secTransition -> must commit imageInfo->layout = GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &secTransition);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedPrimary,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[submitCount - 1].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    // Submit 2: primary binds descriptor set with no barrier -> secondary layout transition
    // from Submit 1 must enable pre-submit acquire here.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    const VkImageMemoryBarrier acqBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .dstQueueFamilyIndex = 0,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };

    // Submit 3: secondary read BEFORE primary acquire barrier -> must STILL emit pre-submit
    // acquire for the earlier secondary read!
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &secRead);
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &acqBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Submit 4: primary acquire barrier BEFORE secondary read -> no redundant pre-submit acquire.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &acqBarrier);
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &secRead);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(1u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Submit 5: deep secondary chain (200 nested ExecuteCommands records in gfxstream state;
    // stub driver vkCmdExecuteCommands/vkQueueSubmit to exercise iterative traversal without
    // violating Vulkan's nested secondary prohibition).
    static PFN_vkCmdExecuteCommands sRealExecCmds = deviceVk->vkCmdExecuteCommands;
    deviceVk->vkCmdExecuteCommands = [](VkCommandBuffer, uint32_t, const VkCommandBuffer*) {};
    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return VK_SUCCESS;
    };
    constexpr uint32_t kChainDepth = 200;
    std::vector<VkCommandBuffer> chainBoxed(kChainDepth, VK_NULL_HANDLE);
    const VkCommandBufferAllocateInfo chainAlloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = kChainDepth,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateCommandBuffers(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &chainAlloc,
                              chainBoxed.data()));
    std::vector<VkCommandBuffer> chainUnboxed(kChainDepth);
    for (uint32_t i = 0; i < kChainDepth; ++i) {
        chainUnboxed[i] = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(chainBoxed[i]));
    }
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          chainBoxed.back(), &secBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, chainBoxed.back(),
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        chainBoxed.back(), decoderCtx));
    for (int i = static_cast<int>(kChainDepth) - 2; i >= 0; --i) {
        ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                              chainBoxed[i], &secBegin, decoderCtx));
        mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, chainBoxed[i], 1,
                                        &chainUnboxed[i + 1]);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                            chainBoxed[i], decoderCtx));
    }
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &chainUnboxed[0]);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);

    deviceVk->vkCmdExecuteCommands = sRealExecCmds;
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       ReadBeforeReleaseStillTriggersPreSubmitShadowAcquire) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9204);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Submit 1: initialize layout UNDEFINED -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    // Submit 2: read shadowed image via descriptor FIRST, then emit a release barrier later in the
    // same CB. Pre-submit acquire must NOT be suppressed by the later release barrier.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    const VkImageMemoryBarrier releaseBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = 0,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &releaseBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    sLastSubmitCmdCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       StorageImageUndefinedLayoutAndRenderPassContinueHandling) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9205, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo priAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedPrimary = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &priAllocInfo, &boxedPrimary));
    const VkCommandBuffer unboxedPrimary =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimary));

    const VkCommandBufferAllocateInfo secAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedSecondary = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &secAllocInfo, &boxedSecondary));
    const VkCommandBuffer unboxedSecondary =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedSecondary));

    static PFN_vkCmdPipelineBarrier sRealBarrier = deviceVk->vkCmdPipelineBarrier;
    static PFN_vkCmdCopyImage sRealCopyImage = deviceVk->vkCmdCopyImage;
    static bool sSawColorAttachmentOldLayout = false;
    static int sCopyImageCalls = 0;
    sSawColorAttachmentOldLayout = false;
    sCopyImageCalls = 0;
    deviceVk->vkCmdPipelineBarrier =
        [](VkCommandBuffer cb, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
           VkDependencyFlags depFlags, uint32_t memCount, const VkMemoryBarrier* pMem,
           uint32_t bufCount, const VkBufferMemoryBarrier* pBuf, uint32_t imgCount,
           const VkImageMemoryBarrier* pImg) {
            for (uint32_t i = 0; i < imgCount; ++i) {
                if (pImg[i].oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                    sSawColorAttachmentOldLayout = true;
                }
            }
            sRealBarrier(cb, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf,
                         imgCount, pImg);
        };
    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t regionCount,
                                  const VkImageCopy* pRegions) {
        ++sCopyImageCalls;
        sRealCopyImage(cb, src, srcLayout, dst, dstLayout, regionCount, pRegions);
    };

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo priBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Part 1: STORAGE_IMAGE bound while image is still UNDEFINED -> must NOT coerce to
    // COLOR_ATTACHMENT_OPTIMAL or emit vkCmdCopyImage at vkEndCommandBuffer or vkQueueSubmit.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    EXPECT_FALSE(sSawColorAttachmentOldLayout);
    EXPECT_EQ(0, sCopyImageCalls);

    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedPrimary,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    EXPECT_FALSE(sSawColorAttachmentOldLayout);
    EXPECT_EQ(0, sCopyImageCalls);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Transition image to GENERAL so subsequent storage-image writes have a valid layout.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    const VkImageMemoryBarrier toGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &toGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Part 2: RENDER_PASS_CONTINUE secondary CB with STORAGE_IMAGE must NOT emit vkCmdCopyImage
    // inside the secondary CB; flushing is deferred until the executing primary CB ends outside
    // the render pass.
    const VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    };
    const VkRenderPassCreateInfo rpCi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    };
    VkRenderPass boxedRp = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateRenderPass(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedDevice, &rpCi, nullptr, &boxedRp));
    const VkRenderPass unboxedRp = unbox_VkRenderPass(Boxed<VkRenderPass>(boxedRp));
    const VkFramebufferCreateInfo fbCi = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = unboxedRp,
        .width = 4,
        .height = 4,
        .layers = 1,
    };
    VkFramebuffer boxedFb = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateFramebuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedDevice, &fbCi, nullptr, &boxedFb));
    const VkFramebuffer unboxedFb = unbox_VkFramebuffer(Boxed<VkFramebuffer>(boxedFb));

    sCopyImageCalls = 0;
    const VkCommandBufferInheritanceInfo rpInherit = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
        .renderPass = unboxedRp,
        .subpass = 0,
        .framebuffer = unboxedFb,
    };
    const VkCommandBufferBeginInfo secRpBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
        .pInheritanceInfo = &rpInherit,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedSecondary, &secRpBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedSecondary,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedSecondary, decoderCtx));
    // Must be 0: vkCmdCopyImage is illegal inside RENDER_PASS_CONTINUE secondary CB.
    EXPECT_EQ(0, sCopyImageCalls);

    // Executing inside primary CB's render pass defers flush until primary's vkEndCommandBuffer
    // (after vkCmdEndRenderPass).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBegin, decoderCtx));
    const VkRenderPassBeginInfo rpBegin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = unboxedRp,
        .framebuffer = unboxedFb,
        .renderArea = {{0, 0}, {4, 4}},
    };
    mState->on_vkCmdBeginRenderPass(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, &rpBegin,
                                    VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &unboxedSecondary);
    deviceVk->vkCmdEndRenderPass(unboxedPrimary);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));
    EXPECT_EQ(1, sCopyImageCalls);

    deviceVk->vkCmdPipelineBarrier = sRealBarrier;
    deviceVk->vkCmdCopyImage = sRealCopyImage;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       UpdateAfterBindDescriptorSetTriggersPreAndPostSubmitShadowSync) {
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    if (hostApiVersion < VK_API_VERSION_1_2) {
        GTEST_SKIP() << "Vulkan 1.2 required for VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT";
    }

    // Create instance + device with descriptorIndexing UPDATE_AFTER_BIND features enabled.
    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "UpdateAfterBindShadowTest",
        .apiVersion = hostApiVersion,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedInstance, &physDevCount, nullptr));
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];

    VkPhysicalDeviceVulkan12Features vk12Features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .descriptorIndexing = VK_TRUE,
        .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
        .descriptorBindingStorageImageUpdateAfterBind = VK_TRUE,
    };
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &vk12Features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    if (mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &deviceCi,
                                  nullptr, &mBoxedDevice) != VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support UPDATE_AFTER_BIND features";
    }
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    // Create UPDATE_AFTER_BIND descriptor set BEFORE creating any shadowed image so we also
    // exercise mHasUpdateAfterBind when mShadowedImageCount == 0 at bind time!
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorBindingFlags bindingFlag = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &bindingFlag,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bindingFlagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedUseCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Record `useCmd` binding `unboxedDs` BEFORE shadowed image exists and BEFORE descriptor update!
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    // NOW create shadowed image, transition it to GENERAL, and update `unboxedDs` AFTER `useCmd`
    // has already been bound & ended!
    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9206, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier toGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &toGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    static PFN_vkQueueSubmit sRealQueueSubmit = nullptr;
    static uint32_t sLastSubmitCmdCount = 0;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    sLastSubmitCmdCount = 0;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    const VkSubmitInfo useSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedUseCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &useSubmit, VK_NULL_HANDLE));
    // Must inject BOTH pre-submit acquire and post-submit release CBs: [acquire, useCmd, release].
    EXPECT_EQ(3u, sLastSubmitCmdCount);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       TransferReadProtectedSubmitAndDeviceGroupSubmitInfo) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9207);

    // Create a destination buffer for transfer read (on_vkCmdCopyImageToBuffer).
    const VkBufferCreateInfo bufCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4 * 4 * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer boxedBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, &bufCi, nullptr, &boxedBuf));
    const VkBuffer unboxedBuf = unbox_VkBuffer(Boxed<VkBuffer>(boxedBuf));
    VkMemoryRequirements bufReqs{};
    deviceVk->vkGetBufferMemoryRequirements(unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice)),
                                            unboxedBuf, &bufReqs);
    VkPhysicalDeviceMemoryProperties memProps{};
    instanceVk->vkGetPhysicalDeviceMemoryProperties(
        unbox_VkPhysicalDevice(Boxed<VkPhysicalDevice>(mBoxedPhysDev)), &memProps);
    uint32_t hostMemType = 0;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((bufReqs.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            hostMemType = i;
            break;
        }
    }
    const VkMemoryAllocateInfo bufAlloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bufReqs.size,
        .memoryTypeIndex = hostMemType,
    };
    VkDeviceMemory boxedBufMem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                      mBoxedDevice, &bufAlloc, nullptr,
                                                      &boxedBufMem));
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBindBufferMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                            unboxedBuf,
                                            unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedBufMem)),
                                            0));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Submit 1: transition UNDEFINED -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                    &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Record transfer read via on_vkCmdCopyImageToBuffer (no barrier).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {4, 4, 1},
    };
    mState->on_vkCmdCopyImageToBuffer(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                      img.unboxedImage, VK_IMAGE_LAYOUT_GENERAL, unboxedBuf, 1,
                                      &region);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));

    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static uint32_t sObservedCmdCount = 0;
    static uint32_t sObservedDgMaskCount = 0;
    static uint32_t sObservedDgFirstMask = 0;
    static bool sStubHostSubmit = false;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sObservedCmdCount = pSubmits[0].commandBufferCount;
            const VkDeviceGroupSubmitInfo* dg = nullptr;
            for (const auto* next = reinterpret_cast<const VkBaseInStructure*>(pSubmits[0].pNext);
                 next != nullptr; next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO) {
                    dg = reinterpret_cast<const VkDeviceGroupSubmitInfo*>(next);
                    break;
                }
            }
            sObservedDgMaskCount = dg ? dg->commandBufferCount : 0;
            sObservedDgFirstMask =
                (dg && dg->commandBufferCount > 0 && dg->pCommandBufferDeviceMasks)
                    ? dg->pCommandBufferDeviceMasks[0]
                    : 0;
        }
        return sStubHostSubmit ? VK_SUCCESS : sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    // Part A: Transfer read + VkDeviceGroupSubmitInfo patches device masks cleanly.
    const uint32_t devMask = 0x1u;
    const VkDeviceGroupSubmitInfo dgSubmit = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBufferDeviceMasks = &devMask,
    };
    const VkSubmitInfo transferWithDg = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &dgSubmit,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    sObservedCmdCount = 0;
    sObservedDgMaskCount = 0;
    sObservedDgFirstMask = 0;
    sStubHostSubmit = false;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &transferWithDg, VK_NULL_HANDLE));
    EXPECT_EQ(2u, sObservedCmdCount);
    EXPECT_EQ(2u, sObservedDgMaskCount);
    EXPECT_EQ(0x1u, sObservedDgFirstMask);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Part B: Protected submit skips pre-submit acquire (stub host submit since Lavapipe does not
    // enable protected memory).
    const VkProtectedSubmitInfo protectedInfo = {
        .sType = VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO,
        .protectedSubmit = VK_TRUE,
    };
    const VkSubmitInfo protectedSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &protectedInfo,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    sObservedCmdCount = 0;
    sStubHostSubmit = true;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &protectedSubmit, VK_NULL_HANDLE));
    EXPECT_EQ(1u, sObservedCmdCount);

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       DestroyShadowedImageWhileSubmitInFlightDefersDestruction) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9208);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Submit 1: transition UNDEFINED -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Intercept fence status + image/memory destruction to simulate an in-flight submit.
    static PFN_vkGetFenceStatus sRealGetFenceStatus = deviceVk->vkGetFenceStatus;
    static PFN_vkDestroyImage sRealDestroyImage = deviceVk->vkDestroyImage;
    static PFN_vkFreeMemory sRealFreeMemory = deviceVk->vkFreeMemory;
    static bool sForceFenceNotReady = true;
    static int sDestroyImageCalls = 0;
    static int sFreeMemoryCalls = 0;
    sForceFenceNotReady = true;
    sDestroyImageCalls = 0;
    sFreeMemoryCalls = 0;

    deviceVk->vkGetFenceStatus = [](VkDevice dev, VkFence fence) -> VkResult {
        if (sForceFenceNotReady) {
            return VK_NOT_READY;
        }
        return sRealGetFenceStatus(dev, fence);
    };
    deviceVk->vkDestroyImage = [](VkDevice dev, VkImage image, const VkAllocationCallbacks* alloc) {
        ++sDestroyImageCalls;
        sRealDestroyImage(dev, image, alloc);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        ++sFreeMemoryCalls;
        sRealFreeMemory(dev, mem, alloc);
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));

    // Destroy image while fence is still VK_NOT_READY: linearImage, optimalImage, and
    // optimalImageMemory must all be deferred via DeviceOpTracker.
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedImage,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(img.boxedImage));
    EXPECT_EQ(0, sDestroyImageCalls);
    EXPECT_EQ(0, sFreeMemoryCalls);

    // Wait for GPU, allow fence polling to succeed, and trigger garbage processing via an empty
    // submit.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    sForceFenceNotReady = false;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
    EXPECT_EQ(2, sDestroyImageCalls);
    EXPECT_EQ(1, sFreeMemoryCalls);

    deviceVk->vkGetFenceStatus = sRealGetFenceStatus;
    deviceVk->vkDestroyImage = sRealDestroyImage;
    deviceVk->vkFreeMemory = sRealFreeMemory;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       VirtualQueueDeferredSubmitDefersLayoutCommitAndHandlesPartialFailure) {
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    if (hostApiVersion < VK_API_VERSION_1_2) {
        GTEST_SKIP() << "Vulkan 1.2 required for timeline semaphores";
    }

    // Reinitialize VkEmulation with VulkanVirtualQueue enabled.
    mThreadInfo.reset();
    VkDecoderGlobalState::reset();
    mVkEmu.reset();
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(true);
    features.VulkanBatchedDescriptorSetUpdate.setEnabled(false);
    features.VulkanVirtualQueue.setEnabled(true);
    mVkEmu = VkEmulation::create(mVk, {}, features);
    ASSERT_NE(mVkEmu, nullptr);
    VkDecoderGlobalState::initialize(mVkEmu.get());
    mState = VkDecoderGlobalState::get();
    mThreadInfo = std::make_unique<RenderThreadInfoVk>();
    mThreadInfo->ctx_id = 1;
    mBaselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "VirtualQueueShadowTest",
        .apiVersion = hostApiVersion,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedInstance, &physDevCount, nullptr));
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];

    // Check if queue family 0 exposes a virtual queue (count == 2 -> shared physical queue).
    uint32_t qfCount = 0;
    mState->on_vkGetPhysicalDeviceQueueFamilyProperties(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedPhysDev, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfProps(qfCount);
    mState->on_vkGetPhysicalDeviceQueueFamilyProperties(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedPhysDev, &qfCount, qfProps.data());
    if (qfProps.empty() || qfProps[0].queueCount < 2) {
        GTEST_SKIP() << "Host driver did not expose virtualized queue count >= 2";
    }

    VkPhysicalDeviceTimelineSemaphoreFeatures timelineFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    const float priorities[2] = {1.0f, 1.0f};
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 2,
        .pQueuePriorities = priorities,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timelineFeatures,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                        &deviceCi, nullptr, &mBoxedDevice));
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9209);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkSemaphoreTypeCreateInfo timelineTypeCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    const VkSemaphoreCreateInfo semCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &timelineTypeCi,
    };
    VkSemaphore boxedSem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &semCi, nullptr, &boxedSem));
    const VkSemaphore unboxedSem = unbox_VkSemaphore(Boxed<VkSemaphore>(boxedSem));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedReadCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };

    // Init CB transitions img UNDEFINED -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));

    // Read CB binds descriptor set without any barrier.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static std::vector<uint32_t> sObservedCmdCounts;
    static std::vector<VkCommandBuffer> sSubmittedSyncCmdBufs;
    static bool sFailSecondSubmitInBatch = false;
    static int sSubmitCallIdx = 0;
    sObservedCmdCounts.clear();
    sSubmittedSyncCmdBufs.clear();
    sFailSecondSubmitInBatch = false;
    sSubmitCallIdx = 0;
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        ++sSubmitCallIdx;
        if (submitCount > 0) {
            sObservedCmdCounts.push_back(pSubmits[0].commandBufferCount);
            if (pSubmits[0].commandBufferCount > 1) {
                sSubmittedSyncCmdBufs.push_back(pSubmits[0].pCommandBuffers[0]);
            }
        }
        if (sFailSecondSubmitInBatch && sSubmitCallIdx == 2) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    // Part A: Submit readCmd FIRST waiting on timeline value 1 (deferred because sem == 0, AND
    // img layout is STILL UNDEFINED!).
    const uint64_t waitVal1 = 1;
    const VkTimelineSemaphoreSubmitInfo waitTl1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitVal1,
    };
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    const VkSubmitInfo deferredReadSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &waitTl1,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &deferredReadSubmit, VK_NULL_HANDLE));
    EXPECT_TRUE(sObservedCmdCounts.empty());  // Deferred!

    // Submit initCmd signaling timeline value 1 -> executes initCmd first (transitioning img
    // UNDEFINED -> GENERAL), THEN flushes deferredReadSubmit which MUST observe GENERAL at actual
    // dispatch time and prepend a pre-submit shadow acquire!
    const uint64_t signalVal1 = 1;
    const VkTimelineSemaphoreSubmitInfo signalTl1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signalVal1,
    };
    const VkSubmitInfo initSignalSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &signalTl1,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &unboxedSem,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &initSignalSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(2u, sObservedCmdCounts.size());
    EXPECT_EQ(1u, sObservedCmdCounts[0]);  // initCmd
    EXPECT_EQ(2u, sObservedCmdCounts[1]);  // deferredReadSubmit with pre-submit shadow acquire!
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Part B: Partial virtual-queue failure. Host submit A (with pre-submit shadow acquire)
    // succeeds and signals timeline value 2, triggering deferred submit B which fails in
    // onSemaphoreSignalledOnSharedQueue. Submit A's syncCmdBuf must stay in-flight (not recycled
    // to freeList while Submit A's fence reports VK_NOT_READY)!
    static PFN_vkGetFenceStatus sRealGetFenceStatus = deviceVk->vkGetFenceStatus;
    static bool sKeepFencePending = true;
    sKeepFencePending = true;
    deviceVk->vkGetFenceStatus = [](VkDevice dev, VkFence fence) -> VkResult {
        return sKeepFencePending ? VK_NOT_READY : sRealGetFenceStatus(dev, fence);
    };

    const uint64_t waitVal2 = 2;
    const VkTimelineSemaphoreSubmitInfo waitTl2 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitVal2,
    };
    const VkSubmitInfo deferredSubmitB = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &waitTl2,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &deferredSubmitB, VK_NULL_HANDLE));

    sSubmittedSyncCmdBufs.clear();
    sSubmitCallIdx = 0;
    sFailSecondSubmitInBatch = true;
    const uint64_t signalVal2 = 2;
    const VkTimelineSemaphoreSubmitInfo signalTl2 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signalVal2,
    };
    const VkSubmitInfo submitA = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &signalTl2,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &unboxedSem,
    };
    // Returns error from failed deferred submit B, while submit A already succeeded on host.
    EXPECT_EQ(VK_ERROR_OUT_OF_DEVICE_MEMORY,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &submitA, VK_NULL_HANDLE));
    ASSERT_GE(sSubmittedSyncCmdBufs.size(), 1u);
    const VkCommandBuffer submitASyncCmdBuf = sSubmittedSyncCmdBufs[0];

    // Now submit another read while Submit A's fence is STILL pending -> must allocate a fresh
    // syncCmdBuf, NOT recycle submitASyncCmdBuf!
    sFailSecondSubmitInBatch = false;
    sSubmittedSyncCmdBufs.clear();
    const VkSubmitInfo submitC = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submitC, VK_NULL_HANDLE));
    ASSERT_EQ(1u, sSubmittedSyncCmdBufs.size());
    EXPECT_NE(submitASyncCmdBuf, sSubmittedSyncCmdBufs[0]);

    sKeepFencePending = false;
    deviceVk->vkGetFenceStatus = sRealGetFenceStatus;
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       DeviceWaitIdleFailureOnDestroyDeviceDecrementsShadowedImageCount) {
    const uint64_t handlesBeforeDevice1 = sBoxedHandleManager.getHandlesCount();
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    // Track host handles created by performShadowImageBindLocked so we can release them after the
    // simulated vkDeviceWaitIdle failure and keep LeakSanitizer clean.
    static PFN_vkCreateImage sRealCreateImage = nullptr;
    static PFN_vkAllocateMemory sRealAllocateMemory = nullptr;
    static std::vector<VkImage> sCreatedImages;
    static std::vector<VkDeviceMemory> sCreatedMemories;
    sRealCreateImage = deviceVk->vkCreateImage;
    sRealAllocateMemory = deviceVk->vkAllocateMemory;
    sCreatedImages.clear();
    sCreatedMemories.clear();
    deviceVk->vkCreateImage = [](VkDevice dev, const VkImageCreateInfo* ci,
                                 const VkAllocationCallbacks* alloc, VkImage* outImg) -> VkResult {
        VkResult r = sRealCreateImage(dev, ci, alloc, outImg);
        if (r == VK_SUCCESS && outImg && *outImg != VK_NULL_HANDLE) {
            sCreatedImages.push_back(*outImg);
        }
        return r;
    };
    deviceVk->vkAllocateMemory = [](VkDevice dev, const VkMemoryAllocateInfo* ai,
                                    const VkAllocationCallbacks* alloc,
                                    VkDeviceMemory* outMem) -> VkResult {
        VkResult r = sRealAllocateMemory(dev, ai, alloc, outMem);
        if (r == VK_SUCCESS && outMem && *outMem != VK_NULL_HANDLE) {
            sCreatedMemories.push_back(*outMem);
        }
        return r;
    };

    ShadowedImageBundle img1 = createShadowedImage(/*cbHandle=*/9210);
    deviceVk->vkCreateImage = sRealCreateImage;
    deviceVk->vkAllocateMemory = sRealAllocateMemory;

    const VkDevice unboxedDevice1 = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    const VkDevice boxedDevice1 = mBoxedDevice;
    const VkQueue boxedQueue1 = mBoxedQueue;

    // Force vkDeviceWaitIdle to fail with a non-device-lost error during destroyDeviceObjects so
    // it takes the early-return path after extracting deviceObjects.images.
    static PFN_vkDeviceWaitIdle sRealWaitIdle = nullptr;
    sRealWaitIdle = deviceVk->vkDeviceWaitIdle;
    deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedQueue = VK_NULL_HANDLE;
    // Manually clean up Device 1's raw host Vulkan objects and boxed handles that the
    // vkDeviceWaitIdle failure early-return intentionally skipped destroying so LSan stays clean.
    deviceVk->vkDeviceWaitIdle = sRealWaitIdle;
    deviceVk->vkDestroyImageView(unboxedDevice1, img1.unboxedView, nullptr);
    for (VkImage createdImg : sCreatedImages) {
        deviceVk->vkDestroyImage(unboxedDevice1, createdImg, nullptr);
    }
    for (VkDeviceMemory createdMem : sCreatedMemories) {
        deviceVk->vkFreeMemory(unboxedDevice1, createdMem, nullptr);
    }
    deviceVk->vkDestroyDevice(unboxedDevice1, nullptr);
    delete_VkImageView(Boxed<VkImageView>(img1.boxedView));
    delete_VkImage(Boxed<VkImage>(img1.boxedImage));
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(img1.boxedMemory));
    delete_VkQueue(Boxed<VkQueue>(boxedQueue1));
    delete_VkDevice(Boxed<VkDevice>(boxedDevice1));
    (void)handlesBeforeDevice1;

    // Create a second device on the same instance with 0 shadowed images. If mShadowedImageCount
    // was properly decremented back to 0 on Device 1's early return, on_vkCmdBindDescriptorSets
    // (GRAPHICS, non-UPDATE_AFTER_BIND, GuestVulkanOnly=true) will take the fast path and NOT
    // record a BindDescriptorSet shadow event for `ds`.
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedPhysDev, &deviceCi, nullptr,
                                                    &mBoxedDevice));
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);
    VulkanDispatch* device2Vk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(device2Vk, nullptr);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedBindCmd = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Bind `unboxedDs` while Device 2 has 0 shadowed images -> fast path skips recording ds.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    // Create shadowed image on Device 2, transition it to GENERAL, update ds, and submit bindCmd.
    ShadowedImageBundle img2 = createShadowedImage(/*cbHandle=*/9211);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img2.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img2.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    static PFN_vkQueueSubmit sRealQueueSubmit = device2Vk->vkQueueSubmit;
    static uint32_t sLastSubmitCmdCount = 0;
    sLastSubmitCmdCount = 0;
    device2Vk->vkQueueSubmit = [](VkQueue, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                  VkFence) -> VkResult {
        if (submitCount > 0) {
            sLastSubmitCmdCount = pSubmits[0].commandBufferCount;
        }
        return VK_SUCCESS;
    };
    const VkSubmitInfo bindSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedBindCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &bindSubmit, VK_NULL_HANDLE));
    // Must be 1: mShadowedImageCount was 0 during bindCmd recording, proving Device 1's
    // vkDeviceWaitIdle failure decremented mShadowedImageCount cleanly.
    EXPECT_EQ(1u, sLastSubmitCmdCount);
    device2Vk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       FreeLinearImageMemoryDeferredUntilPendingShadowSubmitCompletes) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9220);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Transition img UNDEFINED -> SHADER_READ_ONLY_OPTIMAL first.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkGetFenceStatus sRealGetFenceStatus = deviceVk->vkGetFenceStatus;
    static PFN_vkFreeMemory sRealFreeMemory = deviceVk->vkFreeMemory;
    static bool sForceFenceNotReady = true;
    static std::vector<VkDeviceMemory> sFreedMemories;
    sForceFenceNotReady = true;
    sFreedMemories.clear();

    deviceVk->vkGetFenceStatus = [](VkDevice dev, VkFence fence) -> VkResult {
        return sForceFenceNotReady ? VK_NOT_READY : sRealGetFenceStatus(dev, fence);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        sFreedMemories.push_back(mem);
        sRealFreeMemory(dev, mem, alloc);
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));

    // Free BOTH image AND linearImageMemory while shadow sync submit is still in flight:
    // linearImageMemory must be deferred via DeviceOpTracker alongside linearImage!
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedImage,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(img.boxedImage));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedMemory,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(img.boxedMemory));
    EXPECT_THAT(sFreedMemories, ::testing::IsEmpty());

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    sForceFenceNotReady = false;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
    EXPECT_THAT(sFreedMemories, ::testing::Contains(img.unboxedMemory));
    EXPECT_EQ(2u, sFreedMemories.size());  // optimalImageMemory + linearImageMemory

    deviceVk->vkGetFenceStatus = sRealGetFenceStatus;
    deviceVk->vkFreeMemory = sRealFreeMemory;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       MultiSubmitOutOfOrderCompletionDefersDestroyUntilAllSubmitsFinish) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9221);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedReadCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    const VkFenceCreateInfo fenceCi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence boxedFence1 = VK_NULL_HANDLE;
    VkFence boxedFence2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &fenceCi, nullptr, &boxedFence1));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateFence(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedDevice, &fenceCi, nullptr, &boxedFence2));
    const VkFence unboxedFence1 = unbox_VkFence(Boxed<VkFence>(boxedFence1));
    const VkFence unboxedFence2 = unbox_VkFence(Boxed<VkFence>(boxedFence2));

    static PFN_vkGetFenceStatus sRealGetFenceStatus = deviceVk->vkGetFenceStatus;
    static PFN_vkDestroyImage sRealDestroyImage = deviceVk->vkDestroyImage;
    static PFN_vkFreeMemory sRealFreeMemory = deviceVk->vkFreeMemory;
    static VkFence sHoldPendingFence = unboxedFence1;
    static bool sHoldFence1Pending = true;
    static int sDestroyImageCalls = 0;
    static int sFreeMemoryCalls = 0;
    sHoldPendingFence = unboxedFence1;
    sHoldFence1Pending = true;
    sDestroyImageCalls = 0;
    sFreeMemoryCalls = 0;

    deviceVk->vkGetFenceStatus = [](VkDevice dev, VkFence fence) -> VkResult {
        if (sHoldFence1Pending && fence == sHoldPendingFence) {
            return VK_NOT_READY;
        }
        return sRealGetFenceStatus(dev, fence);
    };
    deviceVk->vkDestroyImage = [](VkDevice dev, VkImage image, const VkAllocationCallbacks* alloc) {
        ++sDestroyImageCalls;
        sRealDestroyImage(dev, image, alloc);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        ++sFreeMemoryCalls;
        sRealFreeMemory(dev, mem, alloc);
    };

    const VkSubmitInfo readSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    // Submit 1 (slow) and Submit 2 (fast): Submit 2 completes first while Submit 1 stays pending.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, unboxedFence1));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, unboxedFence2));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Poll once so Submit 2's waitable becomes done while Submit 1's waitable remains pending.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));

    // Destroy image and memory: must stay deferred until Submit 1 ALSO finishes!
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedImage,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(img.boxedImage));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedMemory,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(img.boxedMemory));
    EXPECT_EQ(0, sDestroyImageCalls);
    EXPECT_EQ(0, sFreeMemoryCalls);

    // Now allow Submit 1's fence to report ready and poll: all 4 objects must be destroyed.
    sHoldFence1Pending = false;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
    EXPECT_EQ(2, sDestroyImageCalls);
    EXPECT_EQ(2, sFreeMemoryCalls);

    deviceVk->vkGetFenceStatus = sRealGetFenceStatus;
    deviceVk->vkDestroyImage = sRealDestroyImage;
    deviceVk->vkFreeMemory = sRealFreeMemory;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       UpdateAfterBindStorageImageGeneralBarrierDoesNotClobberWithInlineAcquire) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9222, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorBindingFlags bindingFlags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &bindingFlags,
    };
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    if (mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               &dsLayoutCi, nullptr, &boxedDsLayout) !=
        VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support UPDATE_AFTER_BIND STORAGE_IMAGE";
    }
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));
    const VkCommandBuffer unboxedCmdBuf =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmdBuf));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Initialize img to GENERAL first.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCmdBuf,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Record CB: bind UPDATE_AFTER_BIND storage set BEFORE vkUpdateDescriptorSets, then emit a
    // post-dispatch GENERAL -> SHADER_READ_ONLY_OPTIMAL barrier. Must NOT emit an inline acquire
    // copy that clobbers optimalImage!
    static PFN_vkCmdCopyImage sRealCmdCopyImage = deviceVk->vkCmdCopyImage;
    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static int sInlineAcquireCopiesToOptimal = 0;
    static VkImage sOptimalImg = img.unboxedImage;
    static std::vector<VkCommandBuffer> sSubmittedCmdBufs;
    sInlineAcquireCopiesToOptimal = 0;
    sOptimalImg = img.unboxedImage;
    sSubmittedCmdBufs.clear();

    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                  const VkImageCopy* regions) {
        if (dst == sOptimalImg) {
            ++sInlineAcquireCopiesToOptimal;
        }
        sRealCmdCopyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkResetCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, 0));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    const VkImageMemoryBarrier postDispatchBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &postDispatchBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    EXPECT_EQ(0, sInlineAcquireCopiesToOptimal);

    // Update the UPDATE_AFTER_BIND descriptor set AFTER recording and submit: must append a
    // post-submit release CB to flush optimalImage -> linearImage.
    deviceVk->vkCmdCopyImage = sRealCmdCopyImage;
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sSubmittedCmdBufs.assign(pSubmits[0].pCommandBuffers,
                                     pSubmits[0].pCommandBuffers + pSubmits[0].commandBufferCount);
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    // Expect [preSubmitAcquireCb, guestCmdBuf, postSubmitReleaseCb] (3 CBs; release at back).
    ASSERT_EQ(3u, sSubmittedCmdBufs.size());
    EXPECT_EQ(unboxedCmdBuf, sSubmittedCmdBufs[1]);
    EXPECT_NE(unboxedCmdBuf, sSubmittedCmdBufs[2]);

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       StorageImageBoundBeforeUndefinedToGeneralBarrierFlushesAfterDispatch) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9223, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmdBuf = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedCmdBuf));

    static PFN_vkCmdCopyImage sRealCmdCopyImage = deviceVk->vkCmdCopyImage;
    static VkImage sOptimalImg = img.unboxedImage;
    static std::vector<bool> sCopyIsRelease;
    sOptimalImg = img.unboxedImage;
    sCopyIsRelease.clear();
    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                  const VkImageCopy* regions) {
        sCopyIsRelease.push_back(src == sOptimalImg);
        sRealCmdCopyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
    };

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmdBuf, &beginInfo, decoderCtx));
    // Bind STORAGE_IMAGE descriptor set BEFORE the pre-dispatch UNDEFINED -> GENERAL barrier.
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    const VkImageMemoryBarrier preDispatchBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmdBuf,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &preDispatchBarrier);
    // Pre-dispatch UNDEFINED -> GENERAL must be an acquire (linear -> optimal), NOT a release!
    ASSERT_EQ(1u, sCopyIsRelease.size());
    EXPECT_FALSE(sCopyIsRelease[0]);

    // End command buffer after compute dispatch: MUST flush optimal -> linear!
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmdBuf, decoderCtx));
    ASSERT_EQ(2u, sCopyIsRelease.size());
    EXPECT_TRUE(sCopyIsRelease[1]);

    deviceVk->vkCmdCopyImage = sRealCmdCopyImage;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       SecondaryCommandBufferStorageWriteUndefinedAtRecordFlushesInPrimary) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9224, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));

    const VkCommandBufferAllocateInfo priAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedPrimary = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &priAllocInfo, &boxedPrimary));

    const VkCommandBufferAllocateInfo secAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedSecondary = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &secAllocInfo, &boxedSecondary));
    const VkCommandBuffer unboxedSecondary =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedSecondary));

    // Record non-RENDER_PASS_CONTINUE secondary CB while img is STILL UNDEFINED globally.
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferInheritanceInfo inheritInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
    };
    const VkCommandBufferBeginInfo secBeginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = &inheritInfo,
    };
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle, boxedSecondary,
                                              &secBeginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedSecondary,
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedSecondary, decoderCtx));

    // Primary CB transitions img UNDEFINED -> GENERAL, executes secondary CB, then transitions
    // GENERAL -> SHADER_READ_ONLY_OPTIMAL. The second barrier MUST be a release (optimal ->
    // linear), NOT an acquire clobbering secondary CB's storage writes!
    static PFN_vkCmdCopyImage sRealCmdCopyImage = deviceVk->vkCmdCopyImage;
    static VkImage sOptimalImg = img.unboxedImage;
    static std::vector<bool> sCopyIsRelease;
    sOptimalImg = img.unboxedImage;
    sCopyIsRelease.clear();
    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                  const VkImageCopy* regions) {
        sCopyIsRelease.push_back(src == sOptimalImg);
        sRealCmdCopyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
    };

    const VkCommandBufferBeginInfo priBeginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimary, &priBeginInfo, decoderCtx));
    const VkImageMemoryBarrier toGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &toGeneral);
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary, 1,
                                    &unboxedSecondary);
    const VkImageMemoryBarrier toSampled = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimary,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &toSampled);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimary, decoderCtx));

    ASSERT_EQ(2u, sCopyIsRelease.size());
    EXPECT_FALSE(sCopyIsRelease[0]);  // UNDEFINED -> GENERAL acquire
    EXPECT_TRUE(sCopyIsRelease[1]);   // GENERAL -> SHADER_READ_ONLY_OPTIMAL release!

    deviceVk->vkCmdCopyImage = sRealCmdCopyImage;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       SubsequentUpdateAfterBindStorageWriteNotSuppressedByEarlierFlushInSameSubmit) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9225, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorBindingFlags bindingFlags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &bindingFlags,
    };
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    if (mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               &dsLayoutCi, nullptr, &boxedDsLayout) !=
        VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support UPDATE_AFTER_BIND STORAGE_IMAGE";
    }
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedCb1 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedCb2 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // CB1 transitions UNDEFINED -> TRANSFER_DST_OPTIMAL -> GENERAL (the second barrier is a
    // release flush for img!).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier toTransferDst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    const VkImageMemoryBarrier releaseToGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                    &toTransferDst);
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &releaseToGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));

    // CB2 binds UPDATE_AFTER_BIND STORAGE_IMAGE set (populated AFTER CB2 recording).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static std::vector<VkCommandBuffer> sSubmittedCmds;
    sSubmittedCmds.clear();
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sSubmittedCmds.assign(pSubmits[0].pCommandBuffers,
                                  pSubmits[0].pCommandBuffers + pSubmits[0].commandBufferCount);
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    const VkCommandBuffer pair[2] = {unboxedCb1, unboxedCb2};
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 2,
        .pCommandBuffers = pair,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &submit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // CB1's earlier flush MUST NOT suppress CB2's later UPDATE_AFTER_BIND storage write: expect
    // [cb1, cb2, postSubmitReleaseCb] (3 CBs, release appended at the end).
    ASSERT_EQ(3u, sSubmittedCmds.size());
    EXPECT_EQ(unboxedCb1, sSubmittedCmds[0]);
    EXPECT_EQ(unboxedCb2, sSubmittedCmds[1]);
    EXPECT_NE(unboxedCb1, sSubmittedCmds[2]);
    EXPECT_NE(unboxedCb2, sSubmittedCmds[2]);

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       SecondaryBarrierBeforeLaterPrimaryBarrierAndSimultaneousUsePreserveFinalLayout) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9226);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));

    const VkCommandBufferAllocateInfo priAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 4,
    };
    VkCommandBuffer boxedPrimaries[4] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &priAllocInfo, boxedPrimaries));
    const VkCommandBuffer unboxedPriMain =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimaries[0]));
    const VkCommandBuffer unboxedReadCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimaries[1]));
    const VkCommandBuffer unboxedSimA =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimaries[2]));
    const VkCommandBuffer unboxedSimB =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedPrimaries[3]));

    const VkCommandBufferAllocateInfo secAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedSec = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &secAllocInfo, &boxedSec));
    const VkCommandBuffer unboxedSec = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedSec));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferInheritanceInfo inheritInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
    };
    const VkCommandBufferBeginInfo secBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = &inheritInfo,
    };
    // Secondary CB transitions TRANSFER_DST_OPTIMAL -> GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedSec, &secBegin, decoderCtx));
    const VkImageMemoryBarrier secBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedSec,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &secBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedSec, decoderCtx));

    // Part A: Primary CB records UNDEFINED -> TRANSFER_DST_OPTIMAL, executes secondary CB (->
    // GENERAL), THEN transitions GENERAL -> SHADER_READ_ONLY_OPTIMAL. Final committed layout MUST
    // be SHADER_READ_ONLY_OPTIMAL (not overwritten by secondary CB's earlier GENERAL!).
    const VkCommandBufferBeginInfo simBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimaries[0], &simBegin,
                                                          decoderCtx));
    const VkImageMemoryBarrier priPre = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    const VkImageMemoryBarrier priPost = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                    &priPre);
    mState->on_vkCmdExecuteCommands(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[0], 1,
                                    &unboxedSec);
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[0],
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &priPost);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimaries[0], decoderCtx));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimaries[1], &simBegin,
                                                          decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimaries[1], decoderCtx));

    const VkSubmitInfo mainSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedPriMain,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &mainSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    static PFN_vkCmdPipelineBarrier sRealBarrier = deviceVk->vkCmdPipelineBarrier;
    static VkImage sOptimalImg = img.unboxedImage;
    static VkImageLayout sLastOptimalRestoreLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    sOptimalImg = img.unboxedImage;
    sLastOptimalRestoreLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    deviceVk->vkCmdPipelineBarrier = [](VkCommandBuffer cb, VkPipelineStageFlags srcStage,
                                        VkPipelineStageFlags dstStage, VkDependencyFlags depFlags,
                                        uint32_t memCount, const VkMemoryBarrier* pMem,
                                        uint32_t bufCount, const VkBufferMemoryBarrier* pBuf,
                                        uint32_t imgCount, const VkImageMemoryBarrier* pImg) {
        for (uint32_t i = 0; i < imgCount; ++i) {
            if (pImg[i].image == sOptimalImg &&
                pImg[i].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                sLastOptimalRestoreLayout = pImg[i].newLayout;
            }
        }
        sRealBarrier(cb, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf, imgCount,
                     pImg);
    };

    const VkSubmitInfo readSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sLastOptimalRestoreLayout);

    // Part B: SIMULTANEOUS_USE_BIT command buffer re-execution: [simA (-> GENERAL), simB (->
    // TRANSFER_SRC_OPTIMAL), simA (-> GENERAL)] must replay the second simA and commit GENERAL.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimaries[2], &simBegin,
                                                          decoderCtx));
    const VkImageMemoryBarrier simAToGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[2],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &simAToGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimaries[2], decoderCtx));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedPrimaries[3], &simBegin,
                                                          decoderCtx));
    const VkImageMemoryBarrier simBToTransferSrc = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedPrimaries[3],
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                    &simBToTransferSrc);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedPrimaries[3], decoderCtx));

    const VkCommandBuffer simSeq[3] = {unboxedSimA, unboxedSimB, unboxedSimA};
    const VkSubmitInfo simSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 3,
        .pCommandBuffers = simSeq,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &simSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    sLastOptimalRestoreLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(VK_IMAGE_LAYOUT_GENERAL, sLastOptimalRestoreLayout);

    deviceVk->vkCmdPipelineBarrier = sRealBarrier;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       FailedShadowSyncCommandBufferRecordDoesNotAdvanceLinearImageLayout) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9227);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedReadCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };

    // Transition img UNDEFINED -> TRANSFER_DST_OPTIMAL (NOT an acquire/release, so linearImage
    // remains in VK_IMAGE_LAYOUT_PREINITIALIZED!).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier initBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                    &initBarrier);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    // Submit 1: force vkCreateCommandPool to fail so pre-submit shadow acquire CB is NOT recorded.
    static PFN_vkCreateCommandPool sRealCreatePool = deviceVk->vkCreateCommandPool;
    static PFN_vkCmdPipelineBarrier sRealBarrier = deviceVk->vkCmdPipelineBarrier;
    static VkImage sOptimalImg = img.unboxedImage;
    static VkImageLayout sObservedLinearOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    sOptimalImg = img.unboxedImage;
    sObservedLinearOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    deviceVk->vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*,
                                       const VkAllocationCallbacks*,
                                       VkCommandPool*) -> VkResult {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    const VkSubmitInfo readSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Submit 2: allow pool creation to succeed. linearImage MUST still have oldLayout ==
    // VK_IMAGE_LAYOUT_PREINITIALIZED (NOT falsely advanced to GENERAL by failed Submit 1!).
    deviceVk->vkCreateCommandPool = sRealCreatePool;
    deviceVk->vkCmdPipelineBarrier = [](VkCommandBuffer cb, VkPipelineStageFlags srcStage,
                                        VkPipelineStageFlags dstStage, VkDependencyFlags depFlags,
                                        uint32_t memCount, const VkMemoryBarrier* pMem,
                                        uint32_t bufCount, const VkBufferMemoryBarrier* pBuf,
                                        uint32_t imgCount, const VkImageMemoryBarrier* pImg) {
        for (uint32_t i = 0; i < imgCount; ++i) {
            if (pImg[i].image != sOptimalImg &&
                pImg[i].newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                sObservedLinearOldLayout = pImg[i].oldLayout;
            }
        }
        sRealBarrier(cb, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf, imgCount,
                     pImg);
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &readSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(VK_IMAGE_LAYOUT_PREINITIALIZED, sObservedLinearOldLayout);

    deviceVk->vkCmdPipelineBarrier = sRealBarrier;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       FailedDeferredVirtualQueueSubmitRetiresWaitableAndAllowsShadowImageDestruction) {
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    if (hostApiVersion < VK_API_VERSION_1_2) {
        GTEST_SKIP() << "Vulkan 1.2 required for timeline semaphores";
    }

    mThreadInfo.reset();
    VkDecoderGlobalState::reset();
    mVkEmu.reset();
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(true);
    features.VulkanBatchedDescriptorSetUpdate.setEnabled(false);
    features.VulkanVirtualQueue.setEnabled(true);
    mVkEmu = VkEmulation::create(mVk, {}, features);
    ASSERT_NE(mVkEmu, nullptr);
    VkDecoderGlobalState::initialize(mVkEmu.get());
    mState = VkDecoderGlobalState::get();
    mThreadInfo = std::make_unique<RenderThreadInfoVk>();
    mThreadInfo->ctx_id = 1;
    mBaselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "FailedDeferredVirtualQueueSubmitTest",
        .apiVersion = hostApiVersion,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              nullptr));
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];

    VkPhysicalDeviceTimelineSemaphoreFeatures timelineFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    const float queuePriorities[2] = {1.0f, 1.0f};
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 2,
        .pQueuePriorities = queuePriorities,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timelineFeatures,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    if (mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &deviceCi,
                                  nullptr, &mBoxedDevice) != VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support timeline semaphores / 2 queues";
    }
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);

    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9228);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedDevice, &dsLayoutCi, nullptr,
                                                     &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkSemaphoreTypeCreateInfo timelineTypeCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    const VkSemaphoreCreateInfo semCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &timelineTypeCi,
    };
    VkSemaphore boxedSem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &semCi, nullptr, &boxedSem));
    const VkSemaphore unboxedSem = unbox_VkSemaphore(Boxed<VkSemaphore>(boxedSem));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedReadCmd = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, &boxedReadCmd));
    const VkCommandBuffer unboxedReadCmd =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedReadCmd));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedReadCmd, &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedReadCmd,
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedReadCmd, decoderCtx));

    // Defer readCmd waiting on timeline value 1 (with VK_NULL_HANDLE guest fence so tracker mints
    // a synthetic fence).
    const uint64_t waitVal1 = 1;
    const VkTimelineSemaphoreSubmitInfo waitTl1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitVal1,
    };
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    const VkSubmitInfo deferredSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &waitTl1,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedReadCmd,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &deferredSubmit,
                                                   VK_NULL_HANDLE));

    // Force deferred host vkQueueSubmit to fail when timeline semaphore is signaled!
    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static PFN_vkDestroyImage sRealDestroyImage = deviceVk->vkDestroyImage;
    static PFN_vkFreeMemory sRealFreeMemory = deviceVk->vkFreeMemory;
    static PFN_vkDestroyFence sRealDestroyFence = deviceVk->vkDestroyFence;
    static int sDestroyImageCalls = 0;
    static int sFreeMemoryCalls = 0;
    static int sDestroyFenceCalls = 0;
    sDestroyImageCalls = 0;
    sFreeMemoryCalls = 0;
    sDestroyFenceCalls = 0;

    deviceVk->vkQueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) -> VkResult {
        return VK_ERROR_DEVICE_LOST;
    };
    deviceVk->vkDestroyImage = [](VkDevice dev, VkImage image, const VkAllocationCallbacks* alloc) {
        ++sDestroyImageCalls;
        sRealDestroyImage(dev, image, alloc);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        ++sFreeMemoryCalls;
        sRealFreeMemory(dev, mem, alloc);
    };
    deviceVk->vkDestroyFence = [](VkDevice dev, VkFence fence, const VkAllocationCallbacks* alloc) {
        ++sDestroyFenceCalls;
        sRealDestroyFence(dev, fence, alloc);
    };

    const VkSemaphoreSignalInfo sigInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = unboxedSem,
        .value = 1,
    };
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, mState->on_vkSignalSemaphore(
                                        &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                        &sigInfo));
    // Synthetic fence created for the failed deferred submit must have been destroyed!
    EXPECT_EQ(1, sDestroyFenceCalls);

    // Waitable must be retired so destroying the shadowed image and its linear memory succeeds
    // immediately without leaking forever!
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedImage,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(img.boxedImage));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedMemory,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(img.boxedMemory));
    EXPECT_EQ(2, sDestroyImageCalls);
    EXPECT_EQ(2, sFreeMemoryCalls);

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
    deviceVk->vkDestroyImage = sRealDestroyImage;
    deviceVk->vkFreeMemory = sRealFreeMemory;
    deviceVk->vkDestroyFence = sRealDestroyFence;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       DestroyDeviceAbortsDeferredSubmitBeforeDestroyDevice) {
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    if (hostApiVersion < VK_API_VERSION_1_2) {
        GTEST_SKIP() << "Vulkan 1.2 required for timeline semaphores";
    }

    mThreadInfo.reset();
    VkDecoderGlobalState::reset();
    mVkEmu.reset();
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(true);
    features.VulkanBatchedDescriptorSetUpdate.setEnabled(false);
    features.VulkanVirtualQueue.setEnabled(true);
    mVkEmu = VkEmulation::create(mVk, {}, features);
    ASSERT_NE(mVkEmu, nullptr);
    VkDecoderGlobalState::initialize(mVkEmu.get());
    mState = VkDecoderGlobalState::get();
    mThreadInfo = std::make_unique<RenderThreadInfoVk>();
    mThreadInfo->ctx_id = 1;
    mBaselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "DestroyDeviceDeferredSubmitTest",
        .apiVersion = hostApiVersion,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              nullptr));
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];

    VkPhysicalDeviceTimelineSemaphoreFeatures timelineFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    const float queuePriorities[2] = {1.0f, 1.0f};
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 2,
        .pQueuePriorities = queuePriorities,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timelineFeatures,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    if (mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &deviceCi,
                                  nullptr, &mBoxedDevice) != VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support timeline semaphores / 2 queues";
    }
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);

    const VkSemaphoreTypeCreateInfo timelineTypeCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    const VkSemaphoreCreateInfo semCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &timelineTypeCi,
    };
    VkSemaphore boxedSem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &semCi, nullptr, &boxedSem));
    const VkSemaphore unboxedSem = unbox_VkSemaphore(Boxed<VkSemaphore>(boxedSem));

    const uint64_t waitVal1 = 1;
    const VkTimelineSemaphoreSubmitInfo waitTl1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitVal1,
    };
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    const VkSubmitInfo deferredSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &waitTl1,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &deferredSubmit,
                                                   VK_NULL_HANDLE));

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    static VkDecoderGlobalState* sState = nullptr;
    static gfxstream::base::BumpPool* sPool = nullptr;
    static VkDevice* sBoxedDevicePtr = nullptr;
    static VkQueue* sBoxedQueuePtr = nullptr;
    static VulkanDispatch* sDeviceVk = nullptr;
    static PFN_vkCreateFence sRealCreateFence = nullptr;
    static PFN_vkDestroyDevice sRealDestroyDevice = nullptr;
    static PFN_vkDestroyFence sRealDestroyFence = nullptr;
    static bool sDestroyedDevice = false;
    static int sDestroyFenceBeforeDestroyDevice = 0;
    static int sDestroyFenceAfterDestroyDevice = 0;
    sState = mState;
    sPool = &mPool;
    sBoxedDevicePtr = &mBoxedDevice;
    sBoxedQueuePtr = &mBoxedQueue;
    sDeviceVk = deviceVk;
    sRealCreateFence = deviceVk->vkCreateFence;
    sRealDestroyDevice = deviceVk->vkDestroyDevice;
    sRealDestroyFence = deviceVk->vkDestroyFence;
    sDestroyedDevice = false;
    sDestroyFenceBeforeDestroyDevice = 0;
    sDestroyFenceAfterDestroyDevice = 0;

    deviceVk->vkDestroyDevice = [](VkDevice dev, const VkAllocationCallbacks* alloc) {
        sDestroyedDevice = true;
        sRealDestroyDevice(dev, alloc);
    };
    deviceVk->vkDestroyFence = [](VkDevice dev, VkFence fence, const VkAllocationCallbacks* alloc) {
        if (sDestroyedDevice) {
            ++sDestroyFenceAfterDestroyDevice;
            return;
        }
        ++sDestroyFenceBeforeDestroyDevice;
        sRealDestroyFence(dev, fence, alloc);
    };
    deviceVk->vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                                 VkFence*) -> VkResult {
        sDeviceVk->vkCreateFence = sRealCreateFence;
        VkDevice devToDestroy = *sBoxedDevicePtr;
        *sBoxedDevicePtr = VK_NULL_HANDLE;
        *sBoxedQueuePtr = VK_NULL_HANDLE;
        sState->on_vkDestroyDevice(sPool, kInvalidSnapshotApiCallHandle, devToDestroy, nullptr);
        return VK_ERROR_DEVICE_LOST;
    };

    const VkSubmitInfo secondSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    };
    EXPECT_EQ(VK_ERROR_DEVICE_LOST, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                             mBoxedQueue, 1, &secondSubmit,
                                                             VK_NULL_HANDLE));
    EXPECT_TRUE(sDestroyedDevice);
    EXPECT_EQ(1, sDestroyFenceBeforeDestroyDevice);
    EXPECT_EQ(0, sDestroyFenceAfterDestroyDevice);
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       CrossCbUpdateAfterBindStorageWriteNotClobberedByGeneralTransition) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9230, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorBindingFlags uabFlags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo uabFlagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &uabFlags,
    };
    const VkDescriptorSetLayoutBinding storageBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo storageLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &uabFlagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &storageBinding,
    };
    VkDescriptorSetLayout boxedStorageLayout = VK_NULL_HANDLE;
    if (mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               &storageLayoutCi, nullptr, &boxedStorageLayout) !=
        VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support UPDATE_AFTER_BIND STORAGE_IMAGE";
    }
    const VkDescriptorSetLayout unboxedStorageLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedStorageLayout));

    const VkDescriptorSetLayoutBinding sampledBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo sampledLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &sampledBinding,
    };
    VkDescriptorSetLayout boxedSampledLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorSetLayout(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &sampledLayoutCi,
                              nullptr, &boxedSampledLayout));
    const VkDescriptorSetLayout unboxedSampledLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedSampledLayout));

    const VkPipelineLayoutCreateInfo storagePipeCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedStorageLayout,
    };
    VkPipelineLayout boxedStoragePipe = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &storagePipeCi, nullptr, &boxedStoragePipe));
    const VkPipelineLayout unboxedStoragePipe =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedStoragePipe));

    const VkPipelineLayoutCreateInfo sampledPipeCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedSampledLayout,
    };
    VkPipelineLayout boxedSampledPipe = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &sampledPipeCi, nullptr, &boxedSampledPipe));
    const VkPipelineLayout unboxedSampledPipe =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedSampledPipe));

    const VkDescriptorPoolSize poolSizes[2] = {
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1},
        {.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1},
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 2,
        .poolSizeCount = 2,
        .pPoolSizes = poolSizes,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    const VkDescriptorSetAllocateInfo storageDsAlloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedStorageLayout,
    };
    VkDescriptorSet boxedStorageDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &storageDsAlloc, &boxedStorageDs));
    const VkDescriptorSet unboxedStorageDs =
        unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedStorageDs));

    const VkDescriptorSetAllocateInfo sampledDsAlloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedSampledLayout,
    };
    VkDescriptorSet boxedSampledDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &sampledDsAlloc, &boxedSampledDs));
    const VkDescriptorSet unboxedSampledDs =
        unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedSampledDs));

    const VkDescriptorImageInfo sampledImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkWriteDescriptorSet sampledWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedSampledDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &sampledImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &sampledWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 3,
    };
    VkCommandBuffer boxedCmds[3] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCb = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedCb1 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));
    const VkCommandBuffer unboxedCb2 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[2]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    // Initialize img to GENERAL first.
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier toGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &toGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCb,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // CB1 binds UPDATE_AFTER_BIND STORAGE_IMAGE set (not yet populated!).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedStoragePipe, 0, 1,
                                       &unboxedStorageDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    // CB2 does NOT bind the UPDATE_AFTER_BIND set, transitions img GENERAL ->
    // SHADER_READ_ONLY_OPTIMAL, and binds sampledDs. CB2 MUST NOT record an inline acquire copy
    // that would overwrite CB1's writes in optimalImage with stale linearImage contents!
    static PFN_vkCmdCopyImage sRealCmdCopyImage = deviceVk->vkCmdCopyImage;
    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static int sInlineAcquireCopiesToOptimal = 0;
    static VkImage sOptimalImg = img.unboxedImage;
    static std::vector<VkCommandBuffer> sSubmittedCmds;
    sInlineAcquireCopiesToOptimal = 0;
    sOptimalImg = img.unboxedImage;
    sSubmittedCmds.clear();

    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                  const VkImageCopy* regions) {
        if (dst == sOptimalImg) {
            ++sInlineAcquireCopiesToOptimal;
        }
        sRealCmdCopyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
    };

    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[2], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier generalToRead = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[2],
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &generalToRead);
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[2],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedSampledPipe, 0, 1,
                                       &unboxedSampledDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[2], decoderCtx));
    EXPECT_EQ(0, sInlineAcquireCopiesToOptimal);
    deviceVk->vkCmdCopyImage = sRealCmdCopyImage;

    // Populate the UPDATE_AFTER_BIND STORAGE_IMAGE descriptor set AFTER recording CB1 & CB2.
    const VkDescriptorImageInfo storageImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet storageWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedStorageDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &storageImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &storageWrite, 0, nullptr);

    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount > 0) {
            sSubmittedCmds.assign(pSubmits[0].pCommandBuffers,
                                  pSubmits[0].pCommandBuffers + pSubmits[0].commandBufferCount);
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    const VkCommandBuffer pair[2] = {unboxedCb1, unboxedCb2};
    const VkSubmitInfo batchSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 2,
        .pCommandBuffers = pair,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &batchSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    // Expect [preSubmitAcquireCb, cb1, cb2, postSubmitReleaseCb] (4 CBs).
    ASSERT_EQ(4u, sSubmittedCmds.size());
    EXPECT_NE(unboxedCb1, sSubmittedCmds[0]);
    EXPECT_EQ(unboxedCb1, sSubmittedCmds[1]);
    EXPECT_EQ(unboxedCb2, sSubmittedCmds[2]);
    EXPECT_NE(unboxedCb2, sSubmittedCmds[3]);

    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       MidCbStorageReleaseThenTransitionBackToGeneralFlushesSubsequentWrites) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9231, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    // Part A: Regular STORAGE_IMAGE set bound -> mid-CB release barrier (GENERAL ->
    // SHADER_READ_ONLY_OPTIMAL) -> transition back to GENERAL without re-binding -> vkEndCommandBuffer
    // must still flush post-barrier shader writes.
    const VkDescriptorSetLayoutBinding regBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo regLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &regBinding,
    };
    VkDescriptorSetLayout boxedRegLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorSetLayout(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &regLayoutCi,
                              nullptr, &boxedRegLayout));
    const VkDescriptorSetLayout unboxedRegLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedRegLayout));
    const VkPipelineLayoutCreateInfo regPipeCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedRegLayout,
    };
    VkPipelineLayout boxedRegPipe = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &regPipeCi, nullptr, &boxedRegPipe));
    const VkPipelineLayout unboxedRegPipe =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedRegPipe));

    const VkDescriptorBindingFlags uabFlags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo uabFlagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &uabFlags,
    };
    const VkDescriptorSetLayoutCreateInfo uabLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &uabFlagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &regBinding,
    };
    VkDescriptorSetLayout boxedUabLayout = VK_NULL_HANDLE;
    const bool hasUab =
        (mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &uabLayoutCi, nullptr, &boxedUabLayout) ==
         VK_SUCCESS);

    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 2,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = hasUab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT
                        : static_cast<VkDescriptorPoolCreateFlags>(0),
        .maxSets = 2,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));

    const VkDescriptorSetAllocateInfo regDsAlloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedRegLayout,
    };
    VkDescriptorSet boxedRegDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &regDsAlloc, &boxedRegDs));
    const VkDescriptorSet unboxedRegDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedRegDs));

    const VkDescriptorImageInfo storageImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet regWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedRegDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &storageImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &regWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedCbReg = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedCbUab = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    static PFN_vkCmdCopyImage sRealCmdCopyImage = deviceVk->vkCmdCopyImage;
    static int sReleaseCopiesFromOptimal = 0;
    static VkImage sOptimalImg = img.unboxedImage;
    sReleaseCopiesFromOptimal = 0;
    sOptimalImg = img.unboxedImage;
    deviceVk->vkCmdCopyImage = [](VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout,
                                  VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                  const VkImageCopy* regions) {
        if (src == sOptimalImg) {
            ++sReleaseCopiesFromOptimal;
        }
        sRealCmdCopyImage(cb, src, srcLayout, dst, dstLayout, count, regions);
    };

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier toGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &toGeneral);
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedRegPipe, 0, 1,
                                       &unboxedRegDs, 0, nullptr);
    const VkImageMemoryBarrier midRelease = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &midRelease);
    EXPECT_EQ(1, sReleaseCopiesFromOptimal);

    // Transition back into GENERAL without re-binding unboxedRegDs.
    const VkImageMemoryBarrier backToGeneral = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                                    1, &backToGeneral);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    // End-of-CB must emit a second release copy for the post-barrier storage writes!
    EXPECT_EQ(2, sReleaseCopiesFromOptimal);
    deviceVk->vkCmdCopyImage = sRealCmdCopyImage;

    const VkSubmitInfo regSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedCbReg,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &regSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // Part B: UPDATE_AFTER_BIND STORAGE_IMAGE set bound (empty at record time) -> transfer release
    // barrier -> transition back to GENERAL -> updated after recording -> submit MUST append a
    // post-submit release CB!
    if (hasUab) {
        const VkDescriptorSetLayout unboxedUabLayout =
            unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedUabLayout));
        const VkPipelineLayoutCreateInfo uabPipeCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = &unboxedUabLayout,
        };
        VkPipelineLayout boxedUabPipe = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreatePipelineLayout(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &uabPipeCi,
                                  nullptr, &boxedUabPipe));
        const VkPipelineLayout unboxedUabPipe =
            unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedUabPipe));
        const VkDescriptorSetAllocateInfo uabDsAlloc = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = unboxedDsPool,
            .descriptorSetCount = 1,
            .pSetLayouts = &unboxedUabLayout,
        };
        VkDescriptorSet boxedUabDs = VK_NULL_HANDLE;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkAllocateDescriptorSets(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &uabDsAlloc,
                                  &boxedUabDs));
        const VkDescriptorSet unboxedUabDs =
            unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedUabDs));

        ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                              boxedCmds[1], &beginInfo,
                                                              decoderCtx));
        mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                           VK_PIPELINE_BIND_POINT_COMPUTE, unboxedUabPipe, 0, 1,
                                           &unboxedUabDs, 0, nullptr);
        const VkImageMemoryBarrier toTransferDst = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img.unboxedImage,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        const VkImageMemoryBarrier transferRelease = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img.unboxedImage,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                                        1, &toTransferDst);
        mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                        nullptr, 1, &transferRelease);
        mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                        nullptr, 1, &backToGeneral);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                            boxedCmds[1], decoderCtx));

        const VkWriteDescriptorSet uabWrite = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = unboxedUabDs,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &storageImgInfo,
        };
        mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                          &uabWrite, 0, nullptr);

        static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
        static std::vector<VkCommandBuffer> sSubmittedCmds;
        sSubmittedCmds.clear();
        deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                     VkFence fence) -> VkResult {
            if (submitCount > 0) {
                sSubmittedCmds.assign(pSubmits[0].pCommandBuffers,
                                      pSubmits[0].pCommandBuffers + pSubmits[0].commandBufferCount);
            }
            return sRealQueueSubmit(q, submitCount, pSubmits, fence);
        };

        const VkSubmitInfo uabSubmit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &unboxedCbUab,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedQueue, 1, &uabSubmit, VK_NULL_HANDLE));
        ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                         mBoxedQueue));
        // Expect [preSubmitAcquire, cbUab, postSubmitRelease] (3 CBs; release at back).
        ASSERT_EQ(3u, sSubmittedCmds.size());
        EXPECT_EQ(unboxedCbUab, sSubmittedCmds[1]);
        EXPECT_NE(unboxedCbUab, sSubmittedCmds[2]);

        deviceVk->vkQueueSubmit = sRealQueueSubmit;
    }
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       ImmediateSubmitDefersShadowedImageAndMemoryDestroyWhenSyncRecordFails) {
    createInstanceAndDevice(VK_API_VERSION_1_1, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(/*cbHandle=*/9232);

    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo dsLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout boxedDsLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDescriptorSetLayout(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, &dsLayoutCi,
                              nullptr, &boxedDsLayout));
    const VkDescriptorSetLayout unboxedDsLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedDsLayout));
    const VkPipelineLayoutCreateInfo pipeLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkPipelineLayout boxedPipeLayout = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &pipeLayoutCi, nullptr, &boxedPipeLayout));
    const VkPipelineLayout unboxedPipeLayout =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedPipeLayout));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedDsLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAllocInfo, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));
    const VkDescriptorImageInfo dsImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkWriteDescriptorSet dsWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &dsImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &dsWrite, 0, nullptr);

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer boxedCmds[2] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCb = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedUseCb = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &beginInfo, decoderCtx));
    const VkImageMemoryBarrier toReadOnly = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &toReadOnly);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCb,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // useCb binds ds (no inline shadow copy, so shadowLinearImageLayouts is empty).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &beginInfo, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_GRAPHICS, unboxedPipeLayout, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));

    // Inject sync CB recording failure while keeping the submit in flight (fence VK_NOT_READY).
    static PFN_vkBeginCommandBuffer sRealBeginCb = deviceVk->vkBeginCommandBuffer;
    static PFN_vkGetFenceStatus sRealGetFenceStatus = deviceVk->vkGetFenceStatus;
    static PFN_vkDestroyImage sRealDestroyImage = deviceVk->vkDestroyImage;
    static PFN_vkFreeMemory sRealFreeMemory = deviceVk->vkFreeMemory;
    static bool sKeepFencePending = true;
    static int sDestroyImageCalls = 0;
    static int sFreeMemoryCalls = 0;
    sKeepFencePending = true;
    sDestroyImageCalls = 0;
    sFreeMemoryCalls = 0;

    deviceVk->vkBeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    deviceVk->vkGetFenceStatus = [](VkDevice dev, VkFence fence) -> VkResult {
        if (sKeepFencePending) {
            return VK_NOT_READY;
        }
        return sRealGetFenceStatus(dev, fence);
    };
    deviceVk->vkDestroyImage = [](VkDevice dev, VkImage image, const VkAllocationCallbacks* alloc) {
        ++sDestroyImageCalls;
        sRealDestroyImage(dev, image, alloc);
    };
    deviceVk->vkFreeMemory = [](VkDevice dev, VkDeviceMemory mem,
                                const VkAllocationCallbacks* alloc) {
        ++sFreeMemoryCalls;
        sRealFreeMemory(dev, mem, alloc);
    };

    const VkSubmitInfo useSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedUseCb,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &useSubmit, VK_NULL_HANDLE));
    deviceVk->vkBeginCommandBuffer = sRealBeginCb;

    // Even though sync CB recording failed, img is still referenced by useCb and MUST defer both
    // vkDestroyImage and vkFreeMemory until the submit's fence completes.
    mState->on_vkDestroyImage(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedImage,
                              nullptr);
    delete_VkImage(Boxed<VkImage>(img.boxedImage));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, img.unboxedMemory,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(img.boxedMemory));
    EXPECT_EQ(0, sDestroyImageCalls);
    EXPECT_EQ(0, sFreeMemoryCalls);

    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    sKeepFencePending = false;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 0, nullptr, VK_NULL_HANDLE));
    EXPECT_EQ(2, sDestroyImageCalls);
    EXPECT_EQ(2, sFreeMemoryCalls);

    deviceVk->vkGetFenceStatus = sRealGetFenceStatus;
    deviceVk->vkDestroyImage = sRealDestroyImage;
    deviceVk->vkFreeMemory = sRealFreeMemory;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       PartialShadowSyncRecordFailureRollsBackAndSkipsInconsistentSubmits) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    ShadowedImageBundle img = createShadowedImage(
        /*cbHandle=*/9233, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    const VkDescriptorBindingFlags uabFlags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo uabFlagsCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1,
        .pBindingFlags = &uabFlags,
    };
    const VkDescriptorSetLayoutBinding storageBinding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo storageLayoutCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &uabFlagsCi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1,
        .pBindings = &storageBinding,
    };
    VkDescriptorSetLayout boxedStorageLayout = VK_NULL_HANDLE;
    if (mState->on_vkCreateDescriptorSetLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               &storageLayoutCi, nullptr, &boxedStorageLayout) !=
        VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support UPDATE_AFTER_BIND STORAGE_IMAGE";
    }
    const VkDescriptorSetLayout unboxedStorageLayout =
        unbox_VkDescriptorSetLayout(Boxed<VkDescriptorSetLayout>(boxedStorageLayout));
    const VkPipelineLayoutCreateInfo storagePipeCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &unboxedStorageLayout,
    };
    VkPipelineLayout boxedStoragePipe = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreatePipelineLayout(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &storagePipeCi, nullptr, &boxedStoragePipe));
    const VkPipelineLayout unboxedStoragePipe =
        unbox_VkPipelineLayout(Boxed<VkPipelineLayout>(boxedStoragePipe));
    const VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo dsPoolCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    VkDescriptorPool boxedDsPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateDescriptorPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                                &dsPoolCi, nullptr, &boxedDsPool));
    const VkDescriptorPool unboxedDsPool =
        unbox_VkDescriptorPool(Boxed<VkDescriptorPool>(boxedDsPool));
    const VkDescriptorSetAllocateInfo dsAlloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = unboxedDsPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &unboxedStorageLayout,
    };
    VkDescriptorSet boxedDs = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &dsAlloc, &boxedDs));
    const VkDescriptorSet unboxedDs = unbox_VkDescriptorSet(Boxed<VkDescriptorSet>(boxedDs));

    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool));
    const VkCommandPool unboxedCmdPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool));
    const VkCommandBufferAllocateInfo cmdAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 3,
    };
    VkCommandBuffer boxedCmds[3] = {};
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAllocInfo, boxedCmds));
    const VkCommandBuffer unboxedInitCb = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[0]));
    const VkCommandBuffer unboxedCb0 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[1]));
    const VkCommandBuffer unboxedCb1 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmds[2]));

    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo simBegin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
    };

    // Transition optimalImage UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL (no inline shadow copy, so
    // linearImage remains PREINITIALIZED!).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[0], &simBegin, decoderCtx));
    const VkImageMemoryBarrier toColorAtt = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img.unboxedImage,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    mState->on_vkCmdPipelineBarrier(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[0],
                                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0,
                                    nullptr, 1, &toColorAtt);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[0], decoderCtx));
    const VkSubmitInfo initSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &unboxedInitCb,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 1, &initSubmit, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));

    // cb0 and cb1 both bind the UPDATE_AFTER_BIND STORAGE_IMAGE set (so a 2-submit batch plans
    // both pre-submit acquires and post-submit releases).
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[1], &simBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[1],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedStoragePipe, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[1], decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmds[2], &simBegin, decoderCtx));
    mState->on_vkCmdBindDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, boxedCmds[2],
                                       VK_PIPELINE_BIND_POINT_COMPUTE, unboxedStoragePipe, 0, 1,
                                       &unboxedDs, 0, nullptr);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmds[2], decoderCtx));

    const VkDescriptorImageInfo storageImgInfo = {
        .imageView = img.unboxedView,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet storageWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = unboxedDs,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &storageImgInfo,
    };
    mState->on_vkUpdateDescriptorSets(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 1,
                                      &storageWrite, 0, nullptr);

    // Allow the 2 acquire sync CBs to record, then fail the 3rd vkBeginCommandBuffer (first
    // release sync CB). Must roll back acquire sync CBs, dispatch unmodified submits, and keep
    // linearImageLayout == PREINITIALIZED!
    static PFN_vkBeginCommandBuffer sRealBeginCb = deviceVk->vkBeginCommandBuffer;
    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static PFN_vkCmdPipelineBarrier sRealBarrier = deviceVk->vkCmdPipelineBarrier;
    static int sBeginCalls = 0;
    static bool sFailOnThirdBegin = true;
    static uint32_t sSubmit0CmdCount = 0;
    static uint32_t sSubmit1CmdCount = 0;
    static VkImage sOptimalImg = img.unboxedImage;
    static VkImageLayout sFirstLinearOldLayout = VK_IMAGE_LAYOUT_MAX_ENUM;
    sBeginCalls = 0;
    sFailOnThirdBegin = true;
    sSubmit0CmdCount = 0;
    sSubmit1CmdCount = 0;
    sOptimalImg = img.unboxedImage;
    sFirstLinearOldLayout = VK_IMAGE_LAYOUT_MAX_ENUM;

    deviceVk->vkBeginCommandBuffer = [](VkCommandBuffer cb,
                                        const VkCommandBufferBeginInfo* info) -> VkResult {
        ++sBeginCalls;
        if (sFailOnThirdBegin && sBeginCalls == 3) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return sRealBeginCb(cb, info);
    };
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        if (submitCount >= 2) {
            sSubmit0CmdCount = pSubmits[0].commandBufferCount;
            sSubmit1CmdCount = pSubmits[1].commandBufferCount;
        }
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    const VkSubmitInfo batch[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &unboxedCb0,
        },
        {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &unboxedCb1,
        },
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 2, batch, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(1u, sSubmit0CmdCount);
    EXPECT_EQ(1u, sSubmit1CmdCount);

    // Subsequent submit succeeds and MUST still observe linearImageLayout == PREINITIALIZED!
    sFailOnThirdBegin = false;
    deviceVk->vkCmdPipelineBarrier = [](VkCommandBuffer cb, VkPipelineStageFlags srcStage,
                                        VkPipelineStageFlags dstStage, VkDependencyFlags depFlags,
                                        uint32_t memCount, const VkMemoryBarrier* pMem,
                                        uint32_t bufCount, const VkBufferMemoryBarrier* pBuf,
                                        uint32_t imgCount, const VkImageMemoryBarrier* pImg) {
        for (uint32_t i = 0; i < imgCount; ++i) {
            if (pImg[i].image != sOptimalImg && sFirstLinearOldLayout == VK_IMAGE_LAYOUT_MAX_ENUM) {
                sFirstLinearOldLayout = pImg[i].oldLayout;
            }
        }
        sRealBarrier(cb, srcStage, dstStage, depFlags, memCount, pMem, bufCount, pBuf, imgCount,
                     pImg);
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle,
                                                   mBoxedQueue, 2, batch, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle,
                                                     mBoxedQueue));
    EXPECT_EQ(VK_IMAGE_LAYOUT_PREINITIALIZED, sFirstLinearOldLayout);
    EXPECT_EQ(3u, sSubmit0CmdCount);
    EXPECT_EQ(3u, sSubmit1CmdCount);

    deviceVk->vkBeginCommandBuffer = sRealBeginCb;
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
    deviceVk->vkCmdPipelineBarrier = sRealBarrier;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       DeferredVirtualQueueSubmitFailsWhenFenceCreationFails) {
    uint32_t hostApiVersion = VK_API_VERSION_1_1;
    if (mVk->vkEnumerateInstanceVersion) {
        uint32_t ver = 0;
        if (mVk->vkEnumerateInstanceVersion(&ver) == VK_SUCCESS) {
            hostApiVersion = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
        }
    }
    if (hostApiVersion < VK_API_VERSION_1_2) {
        GTEST_SKIP() << "Vulkan 1.2 required for timeline semaphores";
    }

    mThreadInfo.reset();
    VkDecoderGlobalState::reset();
    mVkEmu.reset();
    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(true);
    features.VulkanBatchedDescriptorSetUpdate.setEnabled(false);
    features.VulkanVirtualQueue.setEnabled(true);
    mVkEmu = VkEmulation::create(mVk, {}, features);
    ASSERT_NE(mVkEmu, nullptr);
    VkDecoderGlobalState::initialize(mVkEmu.get());
    mState = VkDecoderGlobalState::get();
    mThreadInfo = std::make_unique<RenderThreadInfoVk>();
    mThreadInfo->ctx_id = 1;
    mBaselineHandles = sBoxedHandleManager.getHandlesCount();

    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "DeferredVirtualQueueNullFenceTest",
        .apiVersion = hostApiVersion,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                      &instanceCi, nullptr, &mBoxedInstance));
    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              nullptr));
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, &physDevCount,
                              physDevs.data()));
    mBoxedPhysDev = physDevs[0];

    VkPhysicalDeviceTimelineSemaphoreFeatures timelineFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    const float queuePriorities[2] = {1.0f, 1.0f};
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 2,
        .pQueuePriorities = queuePriorities,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timelineFeatures,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    if (mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &deviceCi,
                                  nullptr, &mBoxedDevice) != VK_SUCCESS) {
        GTEST_SKIP() << "Host Vulkan driver does not support timeline semaphores / 2 queues";
    }
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, 0, 0,
                                &mBoxedQueue);

    const VkSemaphoreTypeCreateInfo timelineTypeCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    const VkSemaphoreCreateInfo semCi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &timelineTypeCi,
    };
    VkSemaphore boxedSem = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &semCi, nullptr, &boxedSem));
    const VkSemaphore unboxedSem = unbox_VkSemaphore(Boxed<VkSemaphore>(boxedSem));

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    static PFN_vkCreateFence sRealCreateFence = deviceVk->vkCreateFence;
    static PFN_vkQueueSubmit sRealQueueSubmit = deviceVk->vkQueueSubmit;
    static int sHostSubmitCount = 0;
    sRealCreateFence = deviceVk->vkCreateFence;
    sRealQueueSubmit = deviceVk->vkQueueSubmit;
    sHostSubmitCount = 0;
    deviceVk->vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*,
                                 VkFence*) -> VkResult { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
    deviceVk->vkQueueSubmit = [](VkQueue q, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                 VkFence fence) -> VkResult {
        ++sHostSubmitCount;
        return sRealQueueSubmit(q, submitCount, pSubmits, fence);
    };

    const uint64_t waitVal1 = 1;
    const VkTimelineSemaphoreSubmitInfo waitTl1 = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &waitVal1,
    };
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    const VkSubmitInfo deferredSubmit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &waitTl1,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &unboxedSem,
        .pWaitDstStageMask = &waitStage,
    };
    EXPECT_EQ(VK_ERROR_OUT_OF_DEVICE_MEMORY,
              mState->on_vkQueueSubmit(&mPool, kInvalidSnapshotApiCallHandle, mBoxedQueue, 1,
                                       &deferredSubmit, VK_NULL_HANDLE));

    // Restoring fence creation and signaling the semaphore must NOT dispatch any deferred submit.
    deviceVk->vkCreateFence = sRealCreateFence;
    const VkSemaphoreSignalInfo signalInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = unboxedSem,
        .value = 1,
    };
    EXPECT_EQ(VK_SUCCESS, mState->on_vkSignalSemaphore(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedDevice, &signalInfo));
    EXPECT_EQ(0, sHostSubmitCount);
    deviceVk->vkQueueSubmit = sRealQueueSubmit;
}

TEST_F(VkDecoderGlobalStateShadowedConsumerTest,
       QueueSubmitWithoutShadowedImagesDoesNotHoldGlobalMutexAcrossQueueWaitIdle) {
    createInstanceAndDevice(VK_API_VERSION_1_2, /*enableSync2=*/false);
    VulkanDispatch* instanceVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    VulkanDispatch* deviceVk1 = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(instanceVk, nullptr);
    ASSERT_NE(deviceVk1, nullptr);
    ScopedStripLinearColorAttachment stripLinear(instanceVk);

    // Create a shadowed image on device 1 so mShadowedImageCount > 0 globally.
    (void)createShadowedImage(/*cbHandle=*/9238);

    // Record a real non-shadowed command buffer on device 1 so planShadowSubmitsLocked traverses
    // mCommandBufferInfo and confirms touchedShadowImages is empty.
    const VkCommandPoolCreateInfo cmdPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = 0,
    };
    VkCommandPool boxedCmdPool1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkCreateCommandPool(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                             &cmdPoolCi, nullptr, &boxedCmdPool1));
    const VkCommandPool unboxedCmdPool1 =
        unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCmdPool1));
    const VkCommandBufferAllocateInfo cmdAlloc1 = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = unboxedCmdPool1,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCmd1 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkAllocateCommandBuffers(&mPool, kInvalidSnapshotApiCallHandle,
                                                  mBoxedDevice, &cmdAlloc1, &boxedCmd1));
    const VkCommandBuffer unboxedCmd1 = unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCmd1));
    const VkDecoderContext decoderCtx = {};
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, mState->on_vkBeginCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedCmd1, &beginInfo, decoderCtx));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkEndCommandBuffer(&mPool, kInvalidSnapshotApiCallHandle,
                                                        boxedCmd1, decoderCtx));

    // Create a second VkDevice + VkQueue that shares global mMutex but has its own queueMutex.
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    VkDevice boxedDevice2 = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedPhysDev, &deviceCi, nullptr,
                                                    &boxedDevice2));
    VkQueue boxedQueue2 = VK_NULL_HANDLE;
    mState->on_vkGetDeviceQueue(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice2, 0, 0,
                                &boxedQueue2);
    ASSERT_NE(VK_NULL_HANDLE, boxedQueue2);

    const VkQueue unboxedQ1 = unbox_VkQueue(Boxed<VkQueue>(mBoxedQueue));
    static PFN_vkQueueWaitIdle sRealQueueWaitIdle = nullptr;
    static VkQueue sBlockedQueue = VK_NULL_HANDLE;
    static std::promise<void>* sWaitIdleEntered = nullptr;
    static std::shared_future<void>* sAllowWaitIdleReturn = nullptr;

    std::promise<void> waitIdleEntered;
    std::promise<void> allowWaitIdleReturn;
    std::shared_future<void> allowFuture = allowWaitIdleReturn.get_future().share();
    bool unblocked = false;
    auto unblockWaitIdle = [&]() {
        if (!unblocked) {
            unblocked = true;
            allowWaitIdleReturn.set_value();
        }
    };

    sRealQueueWaitIdle = deviceVk1->vkQueueWaitIdle;
    sBlockedQueue = unboxedQ1;
    sWaitIdleEntered = &waitIdleEntered;
    sAllowWaitIdleReturn = &allowFuture;
    deviceVk1->vkQueueWaitIdle = [](VkQueue q) -> VkResult {
        if (q == sBlockedQueue) {
            sWaitIdleEntered->set_value();
            sAllowWaitIdleReturn->wait_for(std::chrono::seconds(5));
        }
        return sRealQueueWaitIdle(q);
    };

    // Thread 1 blocks in on_vkQueueWaitIdle(Q1) holding Q1's queueMutex.
    VkResult waitIdleRes = VK_ERROR_UNKNOWN;
    std::thread waitIdleThread([&]() {
        gfxstream::base::BumpPool localPool;
        waitIdleRes =
            mState->on_vkQueueWaitIdle(&localPool, kInvalidSnapshotApiCallHandle, mBoxedQueue);
    });
    ASSERT_EQ(std::future_status::ready,
              waitIdleEntered.get_future().wait_for(std::chrono::seconds(5)));

    // Thread 2 enters on_vkQueueSubmit(Q1) with a non-shadowed command buffer. It must release
    // mMutex before waiting on Q1's queueMutex.
    VkResult submit1Res = VK_ERROR_UNKNOWN;
    std::thread submit1Thread([&]() {
        gfxstream::base::BumpPool localPool;
        const VkSubmitInfo submit1 = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &unboxedCmd1,
        };
        submit1Res = mState->on_vkQueueSubmit(&localPool, kInvalidSnapshotApiCallHandle,
                                              mBoxedQueue, 1, &submit1, VK_NULL_HANDLE);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Thread 3 submits on Q2 (acquires mMutex). If Thread 2 held mMutex across Q1's queueMutex,
    // this would deadlock until timeout.
    std::promise<VkResult> submit2Promise;
    auto submit2Future = submit2Promise.get_future();
    std::thread submit2Thread([&]() {
        gfxstream::base::BumpPool localPool;
        const VkSubmitInfo emptySubmit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit2Promise.set_value(mState->on_vkQueueSubmit(&localPool, kInvalidSnapshotApiCallHandle,
                                                          boxedQueue2, 1, &emptySubmit,
                                                          VK_NULL_HANDLE));
    });

    const auto status = submit2Future.wait_for(std::chrono::seconds(5));
    unblockWaitIdle();

    submit2Thread.join();
    submit1Thread.join();
    waitIdleThread.join();

    deviceVk1->vkQueueWaitIdle = sRealQueueWaitIdle;
    sWaitIdleEntered = nullptr;
    sAllowWaitIdleReturn = nullptr;

    EXPECT_EQ(std::future_status::ready, status);
    if (status == std::future_status::ready) {
        EXPECT_EQ(VK_SUCCESS, submit2Future.get());
    }
    EXPECT_EQ(VK_SUCCESS, submit1Res);
    EXPECT_EQ(VK_SUCCESS, waitIdleRes);

    ASSERT_EQ(VK_SUCCESS,
              mState->on_vkQueueWaitIdle(&mPool, kInvalidSnapshotApiCallHandle, boxedQueue2));
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice2, nullptr);
}


struct ImageFormatProperties2Hook {
    static inline PFN_vkGetPhysicalDeviceImageFormatProperties2 sReal = nullptr;
    static inline VkPhysicalDevice sTargetPhysDev = VK_NULL_HANDLE;
    static inline std::atomic<bool> sBlockedOnce{false};
    static inline std::promise<void>* sEntered = nullptr;
    static inline std::shared_future<void>* sAllowReturn = nullptr;
    static inline std::future_status sAllowStatus = std::future_status::timeout;

    static VKAPI_ATTR VkResult VKAPI_CALL call(VkPhysicalDevice physDev,
                                               const VkPhysicalDeviceImageFormatInfo2* pInfo,
                                               VkImageFormatProperties2* pProps) {
        if (physDev == sTargetPhysDev && !sBlockedOnce.exchange(true)) {
            sEntered->set_value();
            sAllowStatus = sAllowReturn->wait_for(std::chrono::seconds(15));
        }
        return sReal(physDev, pInfo, pProps);
    }
};

TEST_F(VkDecoderGlobalStateTest,
       GetPhysicalDeviceImageFormatProperties2ReleasesMutexDuringHostCall) {
    createInstanceAndDevice();

    VulkanDispatch* physDevVk = dispatch_VkPhysicalDevice(Boxed<VkPhysicalDevice>(mBoxedPhysDev));
    ASSERT_NE(physDevVk, nullptr);
    const VkPhysicalDevice unboxedPhysDev =
        unbox_VkPhysicalDevice(Boxed<VkPhysicalDevice>(mBoxedPhysDev));
    VkPhysicalDeviceProperties physDevProps = {};
    physDevVk->vkGetPhysicalDeviceProperties(unboxedPhysDev, &physDevProps);
    if (physDevProps.apiVersion < VK_MAKE_VERSION(1, 1, 0) ||
        !physDevVk->vkGetPhysicalDeviceImageFormatProperties2) {
        GTEST_SKIP() << "Host Vulkan driver does not expose core 1.1 "
                        "vkGetPhysicalDeviceImageFormatProperties2";
    }

    std::promise<void> hostCallEntered;
    std::promise<void> allowHostCallReturn;
    std::shared_future<void> allowFuture = allowHostCallReturn.get_future().share();
    bool unblocked = false;
    auto unblockHostCall = [&]() {
        if (!unblocked) {
            unblocked = true;
            allowHostCallReturn.set_value();
        }
    };

    ImageFormatProperties2Hook::sReal = physDevVk->vkGetPhysicalDeviceImageFormatProperties2;
    ImageFormatProperties2Hook::sTargetPhysDev = unboxedPhysDev;
    ImageFormatProperties2Hook::sBlockedOnce.store(false);
    ImageFormatProperties2Hook::sEntered = &hostCallEntered;
    ImageFormatProperties2Hook::sAllowReturn = &allowFuture;
    ImageFormatProperties2Hook::sAllowStatus = std::future_status::timeout;
    physDevVk->vkGetPhysicalDeviceImageFormatProperties2 = &ImageFormatProperties2Hook::call;

    VkResult queryRes = VK_ERROR_UNKNOWN;
    std::thread queryThread([&]() {
        gfxstream::base::BumpPool localPool;
        const VkPhysicalDeviceImageFormatInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        VkImageFormatProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        };
        queryRes = mState->on_vkGetPhysicalDeviceImageFormatProperties2(
            &localPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, &info, &props);
    });

    const auto enteredStatus = hostCallEntered.get_future().wait_for(std::chrono::seconds(5));
    std::future_status concurrentStatus = std::future_status::timeout;
    if (enteredStatus == std::future_status::ready) {
        // Thread 2 calls a method that acquires mMutex. If
        // on_vkGetPhysicalDeviceImageFormatProperties2 held mMutex across the host Vulkan call,
        // this would block until timeout.
        std::promise<void> concurrentDone;
        auto concurrentFuture = concurrentDone.get_future();
        std::thread concurrentThread([&]() {
            gfxstream::base::BumpPool localPool;
            VkFormatProperties2 fmtProps = {
                .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
            };
            mState->on_vkGetPhysicalDeviceFormatProperties2(
                &localPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev, VK_FORMAT_R8G8B8A8_UNORM,
                &fmtProps);
            concurrentDone.set_value();
        });
        concurrentStatus = concurrentFuture.wait_for(std::chrono::seconds(5));
        unblockHostCall();
        concurrentThread.join();
    } else {
        unblockHostCall();
    }

    queryThread.join();

    physDevVk->vkGetPhysicalDeviceImageFormatProperties2 = ImageFormatProperties2Hook::sReal;
    ImageFormatProperties2Hook::sEntered = nullptr;
    ImageFormatProperties2Hook::sAllowReturn = nullptr;

    EXPECT_EQ(std::future_status::ready, enteredStatus);
    EXPECT_EQ(std::future_status::ready, concurrentStatus);
    EXPECT_EQ(std::future_status::ready, ImageFormatProperties2Hook::sAllowStatus);
    EXPECT_EQ(VK_SUCCESS, queryRes);
}

struct ScopedGfxstreamVmAndAsOps {
    gfxstream_vm_ops savedVmOps;
    address_space_device_control_ops savedAsOps;

    explicit ScopedGfxstreamVmAndAsOps(const gfxstream_vm_ops& vmOps,
                                       const address_space_device_control_ops* asOps = nullptr)
        : savedVmOps(get_gfxstream_vm_operations()),
          savedAsOps(get_gfxstream_address_space_ops()) {
        set_gfxstream_vm_operations(vmOps);
        if (asOps) {
            set_gfxstream_address_space_ops(*asOps);
        }
    }

    ~ScopedGfxstreamVmAndAsOps() {
        set_gfxstream_address_space_ops(savedAsOps);
        set_gfxstream_vm_operations(savedVmOps);
    }
};

struct ScopedDirectMapTestCleanup {
    std::function<void()> fn;
    ~ScopedDirectMapTestCleanup() {
        if (fn) fn();
    }
};

const AddressSpaceHwFuncs* getOldCleanupPathHwFuncs() {
    static const AddressSpaceHwFuncs kHwFuncs = {
        .allocSharedHostRegion = nullptr,
        .freeSharedHostRegion = nullptr,
        .allocSharedHostRegionLocked = nullptr,
        .freeSharedHostRegionLocked = nullptr,
        .getPhysAddrStart = []() -> uint64_t { return 0; },
        .getPhysAddrStartLocked = []() -> uint64_t { return 0; },
        .getGuestPageSize = []() -> uint32_t { return 4096; },
        .allocSharedHostRegionFixedLocked = nullptr,
    };
    return &kHwFuncs;
}

const AddressSpaceHwFuncs* getNewCleanupPathHwFuncs() {
    static const AddressSpaceHwFuncs kHwFuncs = {
        .allocSharedHostRegion = nullptr,
        .freeSharedHostRegion = nullptr,
        .allocSharedHostRegionLocked = nullptr,
        .freeSharedHostRegionLocked = nullptr,
        .getPhysAddrStart = []() -> uint64_t { return 0x100000; },
        .getPhysAddrStartLocked = []() -> uint64_t { return 0x100000; },
        .getGuestPageSize = []() -> uint32_t { return 4096; },
        .allocSharedHostRegionFixedLocked = nullptr,
    };
    return &kHwFuncs;
}

struct DirectMapEventRecorder {
    struct Entry {
        std::string kind;
        uint64_t gpa = 0;
        void* hva = nullptr;
        uint64_t size = 0;
        VkDevice device = VK_NULL_HANDLE;
    };
    std::mutex mutex;
    std::vector<Entry> events;

    void record(std::string kind, uint64_t gpa = 0, void* hva = nullptr, uint64_t size = 0,
                VkDevice device = VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(Entry{std::move(kind), gpa, hva, size, device});
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex);
        events.clear();
    }

    std::vector<Entry> snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return events;
    }

    int count(const std::string& kind) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == kind) ++n;
        }
        return n;
    }

    int countForDevice(const std::string& kind, VkDevice device) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == kind && e.device == device) ++n;
        }
        return n;
    }

    int unmapCountAt(uint64_t gpa) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == "unmap" && e.gpa == gpa) ++n;
        }
        return n;
    }
};

struct DirectMapMockMem {
    VkDeviceMemory boxed = VK_NULL_HANDLE;
    VkDeviceMemory unboxed = VK_NULL_HANDLE;
};

class VkDecoderGlobalStateDirectMapTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    void SetUp() override {
        mBaselineHandles = sBoxedHandleManager.getHandlesCount();
        mVk = vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(mVk, nullptr);
        sRecorder = nullptr;
        sNextMemId = 0xb100'0000ULL;
        sForcedRawMemHandle = VK_NULL_HANDLE;
        sNextMappedPtr = nullptr;
        sRealDeviceDispatches.clear();
    }

    void TearDown() override {
        resetGlobalState();
        sRecorder = nullptr;
        sRealDeviceDispatches.clear();
        EXPECT_EQ(mBaselineHandles, sBoxedHandleManager.getHandlesCount());
    }

    void initGlobalState(bool glDirectMemEnabled, bool vulkanSnapshotsEnabled = false) {
        resetGlobalState();
        gfxstream::host::FeatureSet features;
        features.GlDirectMem.setEnabled(glDirectMemEnabled);
        features.VulkanSnapshots.setEnabled(vulkanSnapshotsEnabled);
        features.VulkanQueueSubmitWithCommands.setEnabled(false);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_VK_NO_CLEANUP", "1");
        mVkEmu = VkEmulation::create(mVk, {}, features);
        ASSERT_NE(mVkEmu, nullptr);

        VkDecoderGlobalState::initialize(mVkEmu.get());
        mState = VkDecoderGlobalState::get();
        ASSERT_NE(mState, nullptr);

        mThreadInfo = std::make_unique<RenderThreadInfoVk>();
        mThreadInfo->ctx_id = 1;
    }

    void resetGlobalState() {
        for (VkDevice boxedDev : mExtraDevices) {
            if (boxedDev != VK_NULL_HANDLE && mState) {
                mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, boxedDev,
                                           nullptr);
            }
        }
        mExtraDevices.clear();
        if (mBoxedDevice != VK_NULL_HANDLE && mState) {
            mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
            mBoxedDevice = VK_NULL_HANDLE;
        }
        if (mBoxedInstance != VK_NULL_HANDLE && mState) {
            mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                         nullptr);
            mBoxedInstance = VK_NULL_HANDLE;
        }
        mBoxedPhysDev = VK_NULL_HANDLE;
        mHostVisibleMemTypeIdx = UINT32_MAX;
        mThreadInfo.reset();
        if (mState) {
            VkDecoderGlobalState::reset();
            mState = nullptr;
        }
        mVkEmu.reset();
    }

    void createInstanceAndPhysDev() {
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "VkDecoderGlobalStateDirectMapTest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "gfxstream",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
        };
        ASSERT_EQ(VK_SUCCESS, mState->on_vkCreateInstance(&mPool, kInvalidSnapshotApiCallHandle,
                                                          &instanceCi, nullptr, &mBoxedInstance));
        ASSERT_NE(VK_NULL_HANDLE, mBoxedInstance);

        uint32_t physDevCount = 0;
        ASSERT_EQ(VK_SUCCESS,
                  mState->on_vkEnumeratePhysicalDevices(&mPool, kInvalidSnapshotApiCallHandle,
                                                        mBoxedInstance, &physDevCount, nullptr));
        ASSERT_GT(physDevCount, 0u);
        std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
        ASSERT_EQ(VK_SUCCESS, mState->on_vkEnumeratePhysicalDevices(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                  &physDevCount, physDevs.data()));
        mBoxedPhysDev = physDevs[0];
        ASSERT_NE(VK_NULL_HANDLE, mBoxedPhysDev);

        VkPhysicalDeviceMemoryProperties memProps = {};
        mState->on_vkGetPhysicalDeviceMemoryProperties(&mPool, kInvalidSnapshotApiCallHandle,
                                                       mBoxedPhysDev, &memProps);
        mHostVisibleMemTypeIdx = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                mHostVisibleMemTypeIdx = i;
                break;
            }
        }
        ASSERT_NE(UINT32_MAX, mHostVisibleMemTypeIdx);
    }

    VkDevice createMockedDevice(bool trackInPrimary = true) {
        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
        };
        VkDevice boxedDevice = VK_NULL_HANDLE;
        EXPECT_EQ(VK_SUCCESS,
                  mState->on_vkCreateDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedPhysDev,
                                            &deviceCi, nullptr, &boxedDevice));
        EXPECT_NE(VK_NULL_HANDLE, boxedDevice);
        if (trackInPrimary) {
            mBoxedDevice = boxedDevice;
        } else {
            mExtraDevices.push_back(boxedDevice);
        }

        const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(boxedDevice));
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(boxedDevice));
        EXPECT_NE(nullptr, deviceVk);
        sRealDeviceDispatches[unboxedDev] = *deviceVk;
        deviceVk->vkSetDebugUtilsObjectNameEXT = nullptr;
        deviceVk->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*,
                                        const VkAllocationCallbacks*,
                                        VkDeviceMemory* pMemory) -> VkResult {
            if (sForcedRawMemHandle != VK_NULL_HANDLE) {
                *pMemory = sForcedRawMemHandle;
            } else {
                *pMemory = reinterpret_cast<VkDeviceMemory>(sNextMemId.fetch_add(1));
            }
            return VK_SUCCESS;
        };
        deviceVk->vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
                                   VkMemoryMapFlags, void** ppData) -> VkResult {
            *ppData = sNextMappedPtr;
            return VK_SUCCESS;
        };
        deviceVk->vkUnmapMemory = [](VkDevice device, VkDeviceMemory) {
            if (sRecorder) {
                sRecorder->record("vkUnmapMemory", 0, nullptr, 0, device);
            }
        };
        deviceVk->vkFreeMemory = [](VkDevice device, VkDeviceMemory, const VkAllocationCallbacks*) {
            if (sRecorder) {
                sRecorder->record("vkFreeMemory", 0, nullptr, 0, device);
            }
        };
        return boxedDevice;
    }

    DirectMapMockMem allocateMockMemory(VkDevice boxedDevice, VkDeviceSize size, void* hostPtr,
                                        bool createUnmapped = false,
                                        VkDeviceMemory forcedRawHandle = VK_NULL_HANDLE) {
        sNextMappedPtr = hostPtr;
        sForcedRawMemHandle = forcedRawHandle;
        VkCreateBlobGOOGLE blobInfo = {
            .sType = VK_STRUCTURE_TYPE_CREATE_BLOB_GOOGLE,
            .pNext = nullptr,
            .blobMem = STREAM_BLOB_MEM_HOST3D,
            .blobFlags = 0,
            .blobId = ++mNextBlobId,
        };
        VkMemoryAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = createUnmapped ? &blobInfo : nullptr,
            .allocationSize = size,
            .memoryTypeIndex = mHostVisibleMemTypeIdx,
        };
        DirectMapMockMem mem;
        EXPECT_EQ(VK_SUCCESS, mState->on_vkAllocateMemory(&mPool, kInvalidSnapshotApiCallHandle,
                                                          boxedDevice, &allocInfo, nullptr,
                                                          &mem.boxed));
        sForcedRawMemHandle = VK_NULL_HANDLE;
        mem.unboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(mem.boxed));
        return mem;
    }

    void freeMockMemory(VkDevice boxedDevice, DirectMapMockMem& mem) {
        mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, boxedDevice, mem.unboxed,
                                nullptr);
        if (mem.boxed != VK_NULL_HANDLE) {
            delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem.boxed));
            mem.boxed = VK_NULL_HANDLE;
        }
    }

    struct SnapshotSession {
        VkDecoderGlobalStateDirectMapTest* fixture = nullptr;
        gfxstream::host::FeatureSet features;
        VkDecoder decoder;
        std::shared_ptr<ProcessResources> resources;
        GfxApiLogger logger;
        std::atomic<bool> shouldExit{false};
        VkDecoderContext ctx = {};
        uint64_t instRaw = 0;
        uint64_t physDevRaw = 0;
        uint64_t devRaw = 0;

        explicit SnapshotSession(VkDecoderGlobalStateDirectMapTest* f, const char* name)
            : fixture(f) {
            features.GlDirectMem.setEnabled(true);
            features.VulkanSnapshots.setEnabled(true);
            features.VulkanQueueSubmitWithCommands.setEnabled(false);
            resources = ProcessResources::create();
            ctx = {
                .processName = name,
                .gfxApiLogger = &logger,
                .shouldExit = &shouldExit,
            };
        }

        std::vector<uint8_t> sendPacket(uint32_t opcode,
                                        const std::function<void(VulkanStream&)>& writePayload) {
            RecordingIOStream payloadIo;
            VulkanStream payloadStream(&payloadIo, features);
            writePayload(payloadStream);
            payloadStream.commitWrite();

            const uint32_t packetLen = static_cast<uint32_t>(8 + payloadIo.bytes().size());
            std::vector<uint8_t> pkt(packetLen);
            std::memcpy(pkt.data(), &opcode, 4);
            std::memcpy(pkt.data() + 4, &packetLen, 4);
            if (!payloadIo.bytes().empty()) {
                std::memcpy(pkt.data() + 8, payloadIo.bytes().data(), payloadIo.bytes().size());
            }

            RecordingIOStream replyIo;
            const size_t consumed =
                decoder.decode(pkt.data(), pkt.size(), &replyIo, resources.get(), ctx);
            EXPECT_EQ(pkt.size(), consumed);
            return replyIo.bytes();
        }

        void createInstanceAndDevice(const char* appName) {
            ASSERT_NE(resources, nullptr);
            VkApplicationInfo appInfo = {
                .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                .pApplicationName = appName,
                .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
                .pEngineName = "gfxstream",
                .engineVersion = VK_MAKE_VERSION(1, 0, 0),
                .apiVersion = VK_API_VERSION_1_1,
            };
            VkInstanceCreateInfo instCi = {
                .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                .pApplicationInfo = &appInfo,
            };
            auto reply = sendPacket(OP_vkCreateInstance, [&](VulkanStream& s) {
                marshal_VkInstanceCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &instCi);
                s.putBe64(0);
                s.putBe64(0);
            });
            VkResult vkRes = VK_ERROR_UNKNOWN;
            std::memcpy(&instRaw, reply.data(), sizeof(instRaw));
            std::memcpy(&vkRes, reply.data() + sizeof(instRaw), sizeof(vkRes));
            ASSERT_EQ(VK_SUCCESS, vkRes);
            fixture->mBoxedInstance = reinterpret_cast<VkInstance>(instRaw);

            reply = sendPacket(OP_vkEnumeratePhysicalDevices, [&](VulkanStream& s) {
                s.write(&instRaw, sizeof(instRaw));
                s.putBe64(1);
                uint32_t one = 1;
                s.write(&one, sizeof(one));
                s.putBe64(1);
                s.putBe64(0);
            });
            std::memcpy(&physDevRaw, reply.data() + 8 + 4 + 8, sizeof(physDevRaw));
            fixture->mBoxedPhysDev = reinterpret_cast<VkPhysicalDevice>(physDevRaw);

            VkPhysicalDeviceMemoryProperties memProps = {};
            fixture->mState->on_vkGetPhysicalDeviceMemoryProperties(
                &fixture->mPool, kInvalidSnapshotApiCallHandle, fixture->mBoxedPhysDev, &memProps);
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
                if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                    fixture->mHostVisibleMemTypeIdx = i;
                    break;
                }
            }
            ASSERT_NE(UINT32_MAX, fixture->mHostVisibleMemTypeIdx);

            float priority = 1.0f;
            VkDeviceQueueCreateInfo qCi = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = 0,
                .queueCount = 1,
                .pQueuePriorities = &priority,
            };
            VkDeviceCreateInfo devCi = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                .queueCreateInfoCount = 1,
                .pQueueCreateInfos = &qCi,
            };
            reply = sendPacket(OP_vkCreateDevice, [&](VulkanStream& s) {
                s.write(&physDevRaw, sizeof(physDevRaw));
                marshal_VkDeviceCreateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &devCi);
                s.putBe64(0);
                s.putBe64(0);
            });
            std::memcpy(&devRaw, reply.data(), sizeof(devRaw));
            std::memcpy(&vkRes, reply.data() + sizeof(devRaw), sizeof(vkRes));
            ASSERT_EQ(VK_SUCCESS, vkRes);
            fixture->mBoxedDevice = reinterpret_cast<VkDevice>(devRaw);
        }

        uint64_t allocateMemory(VkDeviceSize size) {
            VkMemoryAllocateInfo allocCi = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = size,
                .memoryTypeIndex = fixture->mHostVisibleMemTypeIdx,
            };
            auto allocReply = sendPacket(OP_vkAllocateMemory, [&](VulkanStream& s) {
                s.write(&devRaw, sizeof(devRaw));
                marshal_VkMemoryAllocateInfo(&s, VK_STRUCTURE_TYPE_MAX_ENUM, &allocCi);
                s.putBe64(0);
                s.putBe64(0);
            });
            uint64_t memRaw = 0;
            VkResult res = VK_ERROR_UNKNOWN;
            std::memcpy(&memRaw, allocReply.data(), sizeof(memRaw));
            std::memcpy(&res, allocReply.data() + sizeof(memRaw), sizeof(res));
            EXPECT_EQ(VK_SUCCESS, res);
            return memRaw;
        }

        VkResult mapDirect(uint64_t memRaw, uint64_t gpa) {
            auto mapReply = sendPacket(OP_vkMapMemoryIntoAddressSpaceGOOGLE, [&](VulkanStream& s) {
                s.write(&devRaw, sizeof(devRaw));
                s.write(&memRaw, sizeof(memRaw));
                s.putBe64(1);
                s.write(&gpa, sizeof(gpa));
            });
            VkResult res = VK_ERROR_UNKNOWN;
            EXPECT_GE(mapReply.size(), 8 + 8 + sizeof(VkResult));
            std::memcpy(&res, mapReply.data() + 16, sizeof(res));
            return res;
        }
    };

    void untrackDevice(VkDevice boxedDevice) {
        if (mBoxedDevice == boxedDevice) {
            mBoxedDevice = VK_NULL_HANDLE;
        }
        mExtraDevices.erase(std::remove(mExtraDevices.begin(), mExtraDevices.end(), boxedDevice),
                            mExtraDevices.end());
    }

    uint64_t mBaselineHandles = 0;
    VulkanDispatch* mVk = nullptr;
    std::unique_ptr<VkEmulation> mVkEmu;
    VkDecoderGlobalState* mState = nullptr;
    std::unique_ptr<RenderThreadInfoVk> mThreadInfo;
    gfxstream::base::BumpPool mPool;
    VkInstance mBoxedInstance = VK_NULL_HANDLE;
    VkPhysicalDevice mBoxedPhysDev = VK_NULL_HANDLE;
    VkDevice mBoxedDevice = VK_NULL_HANDLE;
    std::vector<VkDevice> mExtraDevices;
    uint32_t mHostVisibleMemTypeIdx = UINT32_MAX;
    uint64_t mNextBlobId = 9000;

    static inline DirectMapEventRecorder* sRecorder = nullptr;
    static inline std::atomic<uint64_t> sNextMemId{0xb100'0000ULL};
    static inline VkDeviceMemory sForcedRawMemHandle = VK_NULL_HANDLE;
    static inline void* sNextMappedPtr = nullptr;
    static inline std::unordered_map<VkDevice, VulkanDispatch> sRealDeviceDispatches;
};

TEST_F(VkDecoderGlobalStateDirectMapTest, RejectsDisabledFeatureNullPtrZeroArgsOverflowAndRemap) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f20'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x2000'0000ULL);
    void* const validPtr = reinterpret_cast<void*>(kHostBase);
    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();

    // GlDirectMem disabled must fail closed without touching VM mappings.
    {
        initGlobalState(/*glDirectMemEnabled=*/false);
        createInstanceAndPhysDev();
        createMockedDevice();
        DirectMapMockMem disabledMem = allocateMockMemory(mBoxedDevice, 2 * pageSize, validPtr);

        uint64_t addr = 0x4000'0000ULL;
        EXPECT_EQ(VK_ERROR_FEATURE_NOT_PRESENT,
                  mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                      &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, disabledMem.unboxed,
                      &addr));
        EXPECT_EQ(0x4000'0000ULL, addr);
        EXPECT_EQ(0, recorder.count("map"));
        freeMockMemory(mBoxedDevice, disabledMem);
        resetGlobalState();
    }

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    DirectMapMockMem unmappedMem =
        allocateMockMemory(mBoxedDevice, pageSize, nullptr, /*createUnmapped=*/true);
    DirectMapMockMem zeroSizeMem = allocateMockMemory(mBoxedDevice, 0, validPtr);
    DirectMapMockMem lowPtrMem =
        allocateMockMemory(mBoxedDevice, pageSize, reinterpret_cast<void*>(static_cast<uintptr_t>(0x80)));
    DirectMapMockMem overflowSizeMem =
        allocateMockMemory(mBoxedDevice, std::numeric_limits<VkDeviceSize>::max(), validPtr);
    DirectMapMockMem memA = allocateMockMemory(mBoxedDevice, 2 * pageSize, validPtr);
    DirectMapMockMem memB = allocateMockMemory(mBoxedDevice, 2 * pageSize, validPtr);

    // Non-HOST_VISIBLE / unmapped memory (ptr == nullptr).
    uint64_t addr = 0x4000'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, unmappedMem.unboxed,
                                                           &addr));

    // Zero gpa, unaligned gpa, zero size, page-aligned-null ptr, size overflow, and GPA overflow.
    uint64_t zeroAddr = 0;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed, &zeroAddr));
    uint64_t unalignedHalfPage = 0x4000'0000ULL + (pageSize / 2);
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed,
                                                           &unalignedHalfPage));
    uint64_t unalignedByte = 0x4000'0000ULL + 1;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed,
                                                           &unalignedByte));
    addr = 0x4000'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, zeroSizeMem.unboxed,
                                                           &addr));
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, lowPtrMem.unboxed,
                                                           &addr));
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, overflowSizeMem.unboxed,
                                                           &addr));
    uint64_t wrappingAddr = std::numeric_limits<uint64_t>::max() - (pageSize - 1);
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed,
                                                           &wrappingAddr));
    EXPECT_EQ(0, recorder.count("map"));

    // Valid map of memA at [kGpaA, kGpaA + 2 * pageSize).
    const uint64_t kGpaA = 0x4000'0000ULL + pageSize;
    addr = kGpaA;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memA.unboxed,
                              &addr));
    EXPECT_EQ(0ULL, addr);
    EXPECT_EQ(1, recorder.count("map"));

    // Re-mapping already direct-mapped memory at either the same or a new GPA is rejected
    // without invoking map_user_memory again.
    uint64_t sameAddr = kGpaA;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed, &sameAddr));
    uint64_t otherAddr = 0x5000'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memA.unboxed, &otherAddr));

    // Mapping a different VkDeviceMemory to an exact or overlapping page-aligned GPA range is
    // rejected.
    uint64_t overlapExact = kGpaA;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memB.unboxed,
                                                           &overlapExact));
    uint64_t overlapTail = kGpaA + pageSize;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memB.unboxed,
                                                           &overlapTail));
    uint64_t overlapBefore = kGpaA - pageSize;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           mBoxedDevice, memB.unboxed,
                                                           &overlapBefore));
    EXPECT_EQ(1, recorder.count("map"));

    // Clean up memA so its registered deallocation callback is drained and kGpaA becomes reusable.
    freeMockMemory(mBoxedDevice, memA);
    EXPECT_EQ(1, recorder.count("unmap"));
    EXPECT_EQ(1, recorder.unmapCountAt(kGpaA));

    addr = kGpaA;
    EXPECT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memB.unboxed,
                              &addr));
    freeMockMemory(mBoxedDevice, memB);
    EXPECT_EQ(2, recorder.count("unmap"));

    freeMockMemory(mBoxedDevice, unmappedMem);
    freeMockMemory(mBoxedDevice, zeroSizeMem);
    freeMockMemory(mBoxedDevice, lowPtrMem);
    freeMockMemory(mBoxedDevice, overflowSizeMem);
}

TEST_F(VkDecoderGlobalStateDirectMapTest, FreeWithoutDeallocateBlockUnmapsBeforeVkFreeMemory) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f30'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x3000'0000ULL);
    constexpr uint64_t kGpa = 0x6000'0000ULL;
    DirectMapMockMem mem1 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed,
                              &addr));

    // Malicious or normal guest frees memory BEFORE calling DEALLOCATE_BLOCK.
    freeMockMemory(mBoxedDevice, mem1);

    const auto events = recorder.snapshot();
    ASSERT_EQ(4u, events.size());
    EXPECT_EQ("map", events[0].kind);
    EXPECT_EQ(kGpa, events[0].gpa);
    EXPECT_EQ(4096u, events[0].size);
    EXPECT_EQ("unmap", events[1].kind);
    EXPECT_EQ(kGpa, events[1].gpa);
    EXPECT_EQ(4096u, events[1].size);
    EXPECT_EQ("vkUnmapMemory", events[2].kind);
    EXPECT_EQ("vkFreeMemory", events[3].kind);

    // A subsequent guest DEALLOCATE_BLOCK must be an idempotent no-op (no double unmap).
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    EXPECT_EQ(1, recorder.count("unmap"));

    // The same GPA can now be mapped and freed again cleanly without leaking callbacks.
    DirectMapMockMem mem2 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                              &addr));
    freeMockMemory(mBoxedDevice, mem2);
    EXPECT_EQ(2, recorder.count("unmap"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, DeallocateBlockBeforeFreeDoesNotDisturbReusedGpa) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f40'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x4000'0000ULL);
    constexpr uint64_t kGpa = 0x7000'0000ULL;
    DirectMapMockMem mem1 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    DirectMapMockMem mem2 =
        allocateMockMemory(mBoxedDevice, 8192, reinterpret_cast<void*>(kHostBase + 0x10000));

    uint64_t addr1 = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed,
                              &addr1));

    // Guest deallocates block BEFORE freeing mem1.
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    EXPECT_EQ(1, recorder.count("unmap"));

    // Guest reuses the freed GPA for mem2 while mem1 is not yet freed.
    uint64_t addr2 = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                              &addr2));

    // Freeing stale mem1 must NOT double-unmap or fire mem2's deallocation callback.
    freeMockMemory(mBoxedDevice, mem1);
    EXPECT_EQ(1, recorder.count("unmap"));

    // Now freeing mem2 tears down mem2's mapping cleanly.
    freeMockMemory(mBoxedDevice, mem2);
    const auto events = recorder.snapshot();
    EXPECT_EQ(2, recorder.count("unmap"));
    ASSERT_GE(events.size(), 3u);
    EXPECT_EQ(8192u, events[events.size() - 3].size);
    EXPECT_EQ("unmap", events[events.size() - 3].kind);
    EXPECT_EQ("vkUnmapMemory", events[events.size() - 2].kind);
    EXPECT_EQ("vkFreeMemory", events[events.size() - 1].kind);
}

TEST_F(VkDecoderGlobalStateDirectMapTest, OldCleanupPathAndDeviceTeardownUnmapBeforeFree) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f50'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x5000'0000ULL);

    // 1. Old memory cleanup path (getPhysAddrStartLocked() == 0, no deallocation callback).
    {
        address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
        asOps.control_get_hw_funcs = getOldCleanupPathHwFuncs;
        ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

        initGlobalState(/*glDirectMemEnabled=*/true);
        createInstanceAndPhysDev();
        createMockedDevice();
        DirectMapMockMem mem =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        uint64_t addr = 0x8000'0000ULL;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                                  &addr));
        freeMockMemory(mBoxedDevice, mem);
        EXPECT_EQ(1, recorder.count("unmap"));
        const auto events = recorder.snapshot();
        ASSERT_EQ(4u, events.size());
        EXPECT_EQ("map", events[0].kind);
        EXPECT_EQ("unmap", events[1].kind);
        EXPECT_EQ("vkUnmapMemory", events[2].kind);
        EXPECT_EQ("vkFreeMemory", events[3].kind);
        resetGlobalState();
    }

    // 2. Device teardown with un-freed directMapped memory on new cleanup path.
    {
        recorder.clear();
        address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
        asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
        ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

        initGlobalState(/*glDirectMemEnabled=*/true);
        createInstanceAndPhysDev();
        createMockedDevice();
        DirectMapMockMem mem =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

        constexpr uint64_t kGpa = 0x8100'0000ULL;
        uint64_t addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                                  &addr));

        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;

        const auto events = recorder.snapshot();
        ASSERT_EQ(4u, events.size());
        EXPECT_EQ("map", events[0].kind);
        EXPECT_EQ("unmap", events[1].kind);
        EXPECT_EQ(kGpa, events[1].gpa);
        EXPECT_EQ("vkUnmapMemory", events[2].kind);
        EXPECT_EQ("vkFreeMemory", events[3].kind);

        // GPA is free to be reused on a new device.
        createMockedDevice();
        DirectMapMockMem mem2 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                                  &addr));
        freeMockMemory(mBoxedDevice, mem2);
        EXPECT_EQ(2, recorder.count("unmap"));
    }
}

TEST_F(VkDecoderGlobalStateDirectMapTest, ConcurrentDeallocateWaitsForInFlightUnmapBeforeVkFree) {
    struct BarrierState {
        std::mutex m;
        std::condition_variable cv;
        bool unmapEntered = false;
        bool allowUnmapFinish = false;
        std::atomic<bool> unmapDone{false};
        std::atomic<bool> vkFreeSawUnmapDone{false};
        std::atomic<int> unmapCalls{0};
    };
    static BarrierState* sBarrier = nullptr;
    BarrierState barrier;
    sBarrier = &barrier;

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) {};
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {
        sBarrier->unmapCalls.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(sBarrier->m);
            sBarrier->unmapEntered = true;
        }
        sBarrier->cv.notify_all();
        std::unique_lock<std::mutex> lock(sBarrier->m);
        sBarrier->cv.wait(lock, [] { return sBarrier->allowUnmapFinish; });
        sBarrier->unmapDone.store(true, std::memory_order_release);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(nullptr, deviceVk);
    deviceVk->vkUnmapMemory = [](VkDevice, VkDeviceMemory) {
        EXPECT_TRUE(sBarrier->unmapDone.load(std::memory_order_acquire));
    };
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
        sBarrier->vkFreeSawUnmapDone.store(sBarrier->unmapDone.load(std::memory_order_acquire),
                                           std::memory_order_release);
    };

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f60'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x6000'0000ULL);
    DirectMapMockMem mem =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

    constexpr uint64_t kGpa = 0x8200'0000ULL;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                              &addr));

    // Start guest DEALLOCATE_BLOCK; pause it mid-unmap_user_memory.
    std::thread deallocThread;
    std::thread freeThread;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(barrier.m);
            barrier.allowUnmapFinish = true;
        }
        barrier.cv.notify_all();
        if (deallocThread.joinable()) deallocThread.join();
        if (freeThread.joinable()) freeThread.join();
        sBarrier = nullptr;
    }};

    deallocThread = std::thread(
        [&]() { get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa); });
    {
        std::unique_lock<std::mutex> lock(barrier.m);
        ASSERT_TRUE(barrier.cv.wait_for(lock, std::chrono::seconds(5),
                                        [&]() { return barrier.unmapEntered; }));
    }

    // Start on_vkFreeMemory concurrently: it must wait until unmap_user_memory completes.
    std::atomic<bool> freeDone{false};
    freeThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                mem.unboxed, nullptr);
        freeDone.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_FALSE(freeDone.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lock(barrier.m);
        barrier.allowUnmapFinish = true;
    }
    barrier.cv.notify_all();

    deallocThread.join();
    freeThread.join();
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem.boxed));

    EXPECT_EQ(1, barrier.unmapCalls.load());
    EXPECT_TRUE(barrier.vkFreeSawUnmapDone.load());
}

TEST_F(VkDecoderGlobalStateDirectMapTest, RunDeallocationCallbacksDropsLockBeforeInvoking) {
    constexpr uint64_t kGpa = 0x8300'0000ULL;
    constexpr uint64_t kReenterGpa = 0x8300'1000ULL;
    static int sOuterCalls = 0;
    static int sInnerCalls = 0;
    sOuterCalls = 0;
    sInnerCalls = 0;

    const auto& asOps = get_gfxstream_address_space_ops();
    asOps.register_deallocation_callback(nullptr, kGpa, [](void*, uint64_t) {
        ++sOuterCalls;
        // Re-entering register/run inside the callback would deadlock if
        // mContextsMutex were still held across callback execution.
        const auto& ops = get_gfxstream_address_space_ops();
        ops.register_deallocation_callback(nullptr, kReenterGpa,
                                           [](void*, uint64_t) { ++sInnerCalls; });
        ops.run_deallocation_callbacks(kReenterGpa);
    });

    asOps.run_deallocation_callbacks(kGpa);
    EXPECT_EQ(1, sOuterCalls);
    EXPECT_EQ(1, sInnerCalls);

    // Second run is a no-op.
    asOps.run_deallocation_callbacks(kGpa);
    EXPECT_EQ(1, sOuterCalls);
}

TEST_F(VkDecoderGlobalStateDirectMapTest, DeallocationCallbackDoesNotBlockOnInFlightFreeUnmap) {
    struct SyncState {
        std::mutex vmLock;  // Simulates QEMU's BQL / VmLock.
        std::atomic<bool> unmapStarted{false};
        std::atomic<int> unmapCalls{0};
        void* capturedCtx = nullptr;
        address_space_device_deallocation_callback_t capturedFn = nullptr;
        uint64_t capturedGpa = 0;
    };
    static SyncState* sSync = nullptr;
    SyncState sync;
    sSync = &sync;

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) {};
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {
        sSync->unmapStarted.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(sSync->vmLock);
        sSync->unmapCalls.fetch_add(1, std::memory_order_relaxed);
    };

    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    asOps.register_deallocation_callback =
        [](void* ctx, uint64_t gpa, address_space_device_deallocation_callback_t fn) {
            sSync->capturedCtx = ctx;
            sSync->capturedFn = fn;
            sSync->capturedGpa = gpa;
        };
    // Simulate a guest DEALLOCATE_BLOCK that popped the callback entry right
    // before freeMemory() ran run_deallocation_callbacks().
    asOps.run_deallocation_callbacks = [](uint64_t) {};
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f70'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x7000'0000ULL);
    DirectMapMockMem mem =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

    constexpr uint64_t kGpa = 0x8400'0000ULL;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                              &addr));
    ASSERT_NE(nullptr, sync.capturedFn);

    std::thread freeThread;
    {
        // Hold simulated VmLock (BQL) on the MMIO thread.
        std::lock_guard<std::mutex> lock(sync.vmLock);
        freeThread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                    mem.unboxed, nullptr);
        });
        const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!sync.unmapStarted.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < startDeadline) {
            std::this_thread::yield();
        }
        EXPECT_TRUE(sync.unmapStarted.load(std::memory_order_acquire));
        // Now freeThread owns kUnmapping and is blocked waiting for vmLock (BQL).
        // The popped callback running under vmLock MUST NOT wait for freeThread.
        sync.capturedFn(sync.capturedCtx, sync.capturedGpa);
    }

    freeThread.join();
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem.boxed));
    EXPECT_EQ(1, sync.unmapCalls.load());
    sSync = nullptr;
}

TEST_F(VkDecoderGlobalStateDirectMapTest, DeviceTeardownWaitIdleFailureAndClearLockedUnmap) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f80'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x8000'0000ULL);

    // 1a. destroyDeviceObjects() early-return path (non-DEVICE_LOST vkDeviceWaitIdle failure)
    // on both new and old cleanup paths.
    for (bool useOldCleanupPath : {false, true}) {
        recorder.clear();
        address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
        asOps.control_get_hw_funcs =
            useOldCleanupPath ? getOldCleanupPathHwFuncs : getNewCleanupPathHwFuncs;
        ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

        initGlobalState(/*glDirectMemEnabled=*/true);
        gfxstream::host::MemStream emptySnapshot;
        ASSERT_TRUE(mState->save(&emptySnapshot));

        createInstanceAndPhysDev();
        createMockedDevice();
        const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(nullptr, deviceVk);
        deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        };

        const uint64_t idOffset = useOldCleanupPath ? 0x10'0000ULL : 0ULL;
        const uint64_t kGpa = 0x8500'0000ULL + idOffset;
        DirectMapMockMem mem1 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        uint64_t addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed,
                                  &addr));

        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;

        const auto events = recorder.snapshot();
        ASSERT_EQ(2u, events.size());
        EXPECT_EQ("map", events[0].kind);
        EXPECT_EQ("unmap", events[1].kind);
        EXPECT_EQ(kGpa, events[1].gpa);
        EXPECT_EQ(0, recorder.count("vkUnmapMemory"));
        EXPECT_EQ(0, recorder.count("vkFreeMemory"));

        // Callback must already be drained (no double unmap).
        get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
        EXPECT_EQ(1, recorder.count("unmap"));

        // The GPA must no longer be stuck in mDirectMappedGpas, so a subsequent map succeeds.
        createMockedDevice();
        DirectMapMockMem mem2 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                                  &addr));
        freeMockMemory(mBoxedDevice, mem2);
        EXPECT_EQ(2, recorder.count("unmap"));

        // Clean up the second device normally, then release the first device's real driver handle
        // skipped by the early return and clear the skipped boxed handles via empty snapshot load.
        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;
        auto realDestroyDev = sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                                  ? sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                                  : mVk->vkDestroyDevice;
        realDestroyDev(unboxedDev, nullptr);
        mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance,
                                     nullptr);
        mBoxedInstance = VK_NULL_HANDLE;
        GfxApiLogger logger;
        ASSERT_TRUE(mState->load(&emptySnapshot, logger));
        resetGlobalState();
    }

    // 1b. VK_ERROR_DEVICE_LOST continues full cleanup and unmaps direct memory before freeing.
    {
        recorder.clear();
        address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
        asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
        ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

        initGlobalState(/*glDirectMemEnabled=*/true);
        createInstanceAndPhysDev();
        createMockedDevice();
        VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        ASSERT_NE(nullptr, deviceVk);
        deviceVk->vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_ERROR_DEVICE_LOST; };

        constexpr uint64_t kGpa = 0x8650'0000ULL;
        DirectMapMockMem mem =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        uint64_t addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                                  &addr));

        mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
        mBoxedDevice = VK_NULL_HANDLE;

        const auto events = recorder.snapshot();
        ASSERT_EQ(4u, events.size());
        EXPECT_EQ("map", events[0].kind);
        EXPECT_EQ("unmap", events[1].kind);
        EXPECT_EQ(kGpa, events[1].gpa);
        EXPECT_EQ("vkUnmapMemory", events[2].kind);
        EXPECT_EQ("vkFreeMemory", events[3].kind);
        resetGlobalState();
    }

    // 2. load() drains active direct-mapped memories and callbacks before clearLocked().
    {
        recorder.clear();
        address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
        asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
        ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

        initGlobalState(/*glDirectMemEnabled=*/true);
        gfxstream::host::MemStream emptySnapshot;
        ASSERT_TRUE(mState->save(&emptySnapshot));

        createInstanceAndPhysDev();
        createMockedDevice();
        const VkInstance unboxedInst = unbox_VkInstance(Boxed<VkInstance>(mBoxedInstance));
        const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
        VulkanDispatch* instVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
        auto realDestroyInst =
            instVk->vkDestroyInstance ? instVk->vkDestroyInstance : mVk->vkDestroyInstance;
        auto realDestroyDev = sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                                  ? sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                                  : mVk->vkDestroyDevice;

        DirectMapMockMem mem =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        constexpr uint64_t kGpa = 0x8700'0000ULL;
        uint64_t addr = kGpa;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                                  &addr));

        GfxApiLogger logger;
        ASSERT_TRUE(mState->load(&emptySnapshot, logger));
        mBoxedDevice = VK_NULL_HANDLE;
        mBoxedInstance = VK_NULL_HANDLE;
        realDestroyDev(unboxedDev, nullptr);
        realDestroyInst(unboxedInst, nullptr);

        EXPECT_EQ(1, recorder.count("unmap"));

        // Subsequent guest DEALLOCATE_BLOCK must be an idempotent no-op.
        get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
        EXPECT_EQ(1, recorder.count("unmap"));
    }
}

TEST_F(VkDecoderGlobalStateDirectMapTest, UnmapNeverRunsUnderImplMutex) {
    struct ProbeState {
        VkDecoderGlobalState* state = nullptr;
        std::atomic<int> unmapCalls{0};
        std::atomic<int> unmapCallsWithMutexHeld{0};
        std::mutex pendingThreadsMutex;
        std::vector<std::thread> pendingProbeThreads;

        void joinAll() {
            std::vector<std::thread> toJoin;
            {
                std::lock_guard<std::mutex> lock(pendingThreadsMutex);
                toJoin.swap(pendingProbeThreads);
            }
            for (auto& t : toJoin) {
                if (t.joinable()) t.join();
            }
        }
    };
    static ProbeState* sProbe = nullptr;
    ProbeState probe;
    sProbe = &probe;

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) {};
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {
        sProbe->unmapCalls.fetch_add(1);
        // Probe mMutex from another thread via a public method that acquires mMutex
        // (getMappedHostPointer). If the caller of unmap_user_memory holds mMutex, the probe
        // blocks until timeout instead of deadlocking the test forever.
        auto done = std::make_shared<std::promise<void>>();
        auto future = done->get_future();
        VkDecoderGlobalState* state = sProbe->state;
        std::thread probeThread([state, done]() {
            (void)state->getMappedHostPointer(VK_NULL_HANDLE);
            done->set_value();
        });
        if (future.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready) {
            probeThread.join();
        } else {
            sProbe->unmapCallsWithMutexHeld.fetch_add(1);
            std::lock_guard<std::mutex> lock(sProbe->pendingThreadsMutex);
            sProbe->pendingProbeThreads.push_back(std::move(probeThread));
        }
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    probe.state = mState;
    gfxstream::host::MemStream emptySnapshot;
    ASSERT_TRUE(mState->save(&emptySnapshot));

    createInstanceAndPhysDev();
    createMockedDevice();
    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7f90'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x9000'0000ULL);

    // 1. on_vkFreeMemory().
    DirectMapMockMem memFree =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    uint64_t addr = 0x8800'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memFree.unboxed,
                              &addr));
    freeMockMemory(mBoxedDevice, memFree);
    EXPECT_EQ(1, probe.unmapCalls.load());

    // 2. on_vkDestroyDevice() with un-freed direct-mapped memory.
    DirectMapMockMem memDevice =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    addr = 0x8820'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                              memDevice.unboxed, &addr));
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    EXPECT_EQ(2, probe.unmapCalls.load());

    // 3. load() -> drainAllDirectMappings().
    createMockedDevice();
    const VkInstance unboxedInst = unbox_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VulkanDispatch* instVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    auto realDestroyInst =
        instVk->vkDestroyInstance ? instVk->vkDestroyInstance : mVk->vkDestroyInstance;
    auto realDestroyDev = sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                              ? sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                              : mVk->vkDestroyDevice;
    DirectMapMockMem memDrain =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    addr = 0x8810'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memDrain.unboxed,
                              &addr));
    GfxApiLogger logger;
    ASSERT_TRUE(mState->load(&emptySnapshot, logger));
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedInstance = VK_NULL_HANDLE;
    realDestroyDev(unboxedDev, nullptr);
    realDestroyInst(unboxedInst, nullptr);
    EXPECT_EQ(3, probe.unmapCalls.load());

    probe.joinAll();
    EXPECT_EQ(0, probe.unmapCallsWithMutexHeld.load());
    sProbe = nullptr;
}

TEST_F(VkDecoderGlobalStateDirectMapTest, SnapshotLoadReplayTearsDownStaleMappingAtReusedGpa) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true, /*vulkanSnapshotsEnabled=*/true);
    SnapshotSession snap(this, "direct-map-snapshot-replay-test");
    snap.createInstanceAndDevice("DirectMapSnapshotTest");

    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
    constexpr uint64_t kGpa = 0x8900'0000ULL;

    // Record: map(mem1, gpa); guest DEALLOCATE_BLOCK(gpa) (not recorded); map(mem2, gpa).
    const uint64_t mem1Raw = snap.allocateMemory(pageSize);
    const uint64_t mem2Raw = snap.allocateMemory(pageSize);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(mem1Raw, kGpa));
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(mem2Raw, kGpa));

    gfxstream::host::MemStream snapshotStream;
    ASSERT_TRUE(mState->save(&snapshotStream));

    // Destroy original objects cleanly before snapshot load.
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
    mBoxedInstance = VK_NULL_HANDLE;

    recorder.clear();
    ASSERT_TRUE(mState->load(&snapshotStream, snap.logger));
    mBoxedDevice = reinterpret_cast<VkDevice>(snap.devRaw);
    mBoxedInstance = reinterpret_cast<VkInstance>(snap.instRaw);

    // During load(), mem1's stale mapping was torn down (replaying the missing DEALLOCATE_BLOCK)
    // before mem2 was mapped at the same GPA. Real Vulkan drivers (e.g. SwiftShader) may return
    // non-page-aligned host pointers, causing a pageSize allocation to span 2 * pageSize once
    // page-aligned.
    const VkDeviceMemory mem1Unboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem1Raw));
    const VkDeviceMemory mem2Unboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem2Raw));
    const uintptr_t mem1Ptr =
        reinterpret_cast<uintptr_t>(mState->getMappedHostPointer(mem1Unboxed));
    ASSERT_NE(0u, mem1Ptr);
    const uint64_t mem1Size = mState->getDeviceMemorySize(mem1Unboxed);
    const uintptr_t mem1PageOffset = mem1Ptr & static_cast<uintptr_t>(pageSize - 1);
    void* const expectedMem1AlignedHva = reinterpret_cast<void*>(mem1Ptr - mem1PageOffset);
    const uint64_t expectedMem1Size =
        (mem1Size + static_cast<uint64_t>(mem1PageOffset) + pageSize - 1) & ~(pageSize - 1);
    const uintptr_t mem2Ptr = reinterpret_cast<uintptr_t>(mState->getMappedHostPointer(mem2Unboxed));
    ASSERT_NE(0u, mem2Ptr);
    const uint64_t mem2Size = mState->getDeviceMemorySize(mem2Unboxed);
    const uintptr_t mem2PageOffset = mem2Ptr & static_cast<uintptr_t>(pageSize - 1);
    void* const expectedMem2AlignedHva = reinterpret_cast<void*>(mem2Ptr - mem2PageOffset);
    const uint64_t expectedMem2Size =
        (mem2Size + static_cast<uint64_t>(mem2PageOffset) + pageSize - 1) & ~(pageSize - 1);

    const auto events = recorder.snapshot();
    ASSERT_EQ(3u, events.size());
    EXPECT_EQ("map", events[0].kind);
    EXPECT_EQ(kGpa, events[0].gpa);
    EXPECT_EQ(expectedMem1AlignedHva, events[0].hva);
    EXPECT_EQ(expectedMem1Size, events[0].size);
    EXPECT_EQ("unmap", events[1].kind);
    EXPECT_EQ(kGpa, events[1].gpa);
    EXPECT_EQ(events[0].size, events[1].size);
    EXPECT_EQ("map", events[2].kind);
    EXPECT_EQ(kGpa, events[2].gpa);
    EXPECT_EQ(expectedMem2AlignedHva, events[2].hva);
    EXPECT_EQ(expectedMem2Size, events[2].size);

    // Freeing the stale mem1 must not touch mem2's live mapping.
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1Unboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem1Raw));
    EXPECT_EQ(1, recorder.count("unmap"));

    // Guest DEALLOCATE_BLOCK(gpa) now only tears down mem2's mapping.
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    EXPECT_EQ(2, recorder.count("unmap"));

    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2Unboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem2Raw));
    EXPECT_EQ(2, recorder.count("unmap"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest,
       SnapshotLoadReplayTearsDownPartiallyOverlappingStaleMapping) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true, /*vulkanSnapshotsEnabled=*/true);
    SnapshotSession snap(this, "direct-map-partial-overlap-snapshot-test");
    snap.createInstanceAndDevice("DirectMapPartialOverlapTest");

    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
    constexpr uint64_t kGpa = 0x8b00'0000ULL;

    // Record: map(mem1, [gpa, gpa + 2 pages)); guest DEALLOCATE_BLOCK(gpa) (not recorded);
    // map(mem2, [gpa + 1 page, gpa + 2 pages)).
    const uint64_t mem1Raw = snap.allocateMemory(2 * pageSize);
    const uint64_t mem2Raw = snap.allocateMemory(pageSize);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(mem1Raw, kGpa));
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(mem2Raw, kGpa + pageSize));

    gfxstream::host::MemStream snapshotStream;
    ASSERT_TRUE(mState->save(&snapshotStream));

    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
    mBoxedInstance = VK_NULL_HANDLE;

    recorder.clear();
    ASSERT_TRUE(mState->load(&snapshotStream, snap.logger));
    mBoxedDevice = reinterpret_cast<VkDevice>(snap.devRaw);
    mBoxedInstance = reinterpret_cast<VkInstance>(snap.instRaw);

    // All of mem1's old range is unmapped, including the page mem2 does not overlap.
    const auto events = recorder.snapshot();
    ASSERT_EQ(3u, events.size());
    EXPECT_EQ("map", events[0].kind);
    EXPECT_EQ(kGpa, events[0].gpa);
    EXPECT_GE(events[0].size, 2 * pageSize);
    EXPECT_EQ("unmap", events[1].kind);
    EXPECT_EQ(kGpa, events[1].gpa);
    EXPECT_EQ(events[0].size, events[1].size);
    EXPECT_EQ("map", events[2].kind);
    EXPECT_EQ(kGpa + pageSize, events[2].gpa);

    // mem1's deallocation callback at the old GPA was consumed, not orphaned.
    const VkDeviceMemory mem1Unboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem1Raw));
    const VkDeviceMemory mem2Unboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem2Raw));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1Unboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem1Raw));
    EXPECT_EQ(1, recorder.count("unmap"));
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    EXPECT_EQ(1, recorder.count("unmap"));

    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa + pageSize);
    EXPECT_EQ(2, recorder.count("unmap"));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2Unboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(mem2Raw));
    EXPECT_EQ(2, recorder.count("unmap"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, RejectedMapLeavesOverlappingMappingsUntouched) {
    struct BlockState {
        std::mutex m;
        std::condition_variable cv;
        uint64_t blockGpa = 0;
        bool entered = false;
        bool release = false;
        bool inReplayLoad = false;
        uint64_t devRaw = 0;
        uint64_t memBRaw = 0;
        VkDecoderGlobalState* state = nullptr;
        PFN_vkAllocateMemory realAllocateMemory = nullptr;
        std::thread freeThread;
    };
    static BlockState* sBlock = nullptr;
    BlockState block;
    sBlock = &block;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
        // During load() replay, right after memB is mapped at blockGpa, hook vkAllocateMemory on
        // the replayed device so memC's allocation (which runs outside mMutex right before memC is
        // direct-mapped) spawns a concurrent on_vkFreeMemory(memB) paused mid-unmap.
        if (sBlock->inReplayLoad && gpa == sBlock->blockGpa) {
            VulkanDispatch* devVk =
                dispatch_VkDevice(Boxed<VkDevice>::fromRaw(sBlock->devRaw));
            if (devVk && !sBlock->realAllocateMemory) {
                sBlock->realAllocateMemory = devVk->vkAllocateMemory;
                devVk->vkAllocateMemory = [](VkDevice device,
                                             const VkMemoryAllocateInfo* pAllocInfo,
                                             const VkAllocationCallbacks* pAllocator,
                                             VkDeviceMemory* pMemory) -> VkResult {
                    VulkanDispatch* vk =
                        dispatch_VkDevice(Boxed<VkDevice>::fromRaw(sBlock->devRaw));
                    auto realAlloc = sBlock->realAllocateMemory;
                    vk->vkAllocateMemory = realAlloc;

                    const VkDevice boxedDev = reinterpret_cast<VkDevice>(sBlock->devRaw);
                    const VkDeviceMemory unboxedMemB =
                        unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(sBlock->memBRaw));
                    sBlock->freeThread = std::thread([boxedDev, unboxedMemB]() {
                        gfxstream::base::BumpPool localPool;
                        sBlock->state->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle,
                                                       boxedDev, unboxedMemB, nullptr);
                    });
                    {
                        std::unique_lock<std::mutex> lock(sBlock->m);
                        EXPECT_TRUE(sBlock->cv.wait_for(lock, std::chrono::seconds(5),
                                                        []() { return sBlock->entered; }));
                    }
                    return realAlloc(device, pAllocInfo, pAllocator, pMemory);
                };
            }
        }
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
        if (!sBlock->inReplayLoad || gpa != sBlock->blockGpa) return;
        {
            std::lock_guard<std::mutex> lock(sBlock->m);
            sBlock->entered = true;
        }
        sBlock->cv.notify_all();
        std::unique_lock<std::mutex> lock(sBlock->m);
        sBlock->cv.wait(lock, [] { return sBlock->release; });
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true, /*vulkanSnapshotsEnabled=*/true);
    block.state = mState;
    SnapshotSession snap(this, "direct-map-rejected-overlap-test");
    snap.createInstanceAndDevice("DirectMapRejectedOverlapTest");

    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
    constexpr uint64_t kGpa = 0x8a00'0000ULL;
    // Real Vulkan drivers (e.g. SwiftShader) may return non-page-aligned host pointers, causing a
    // pageSize allocation to span up to 2 * pageSize once page-aligned. Place memB at
    // kGpa + 2 * pageSize so memA and memB never overlap during recording or replay regardless of
    // host pointer alignment, and size memC to 3 * pageSize so it always overlaps both.
    const uint64_t kGpaB = kGpa + 2 * pageSize;

    // Record in exact timestamp order:
    // alloc(memA), map(memA, kGpa), alloc(memB), map(memB, kGpaB),
    // [guest DEALLOCATE_BLOCK both - unrecorded], alloc(memC, 3*pageSize), map(memC, kGpa).
    const uint64_t memARaw = snap.allocateMemory(pageSize);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(memARaw, kGpa));
    const uint64_t memBRaw = snap.allocateMemory(pageSize);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(memBRaw, kGpaB));
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpa);
    get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpaB);
    const uint64_t memCRaw = snap.allocateMemory(3 * pageSize);
    ASSERT_EQ(VK_SUCCESS, snap.mapDirect(memCRaw, kGpa));

    gfxstream::host::MemStream snapshotStream;
    ASSERT_TRUE(mState->save(&snapshotStream));

    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    mState->on_vkDestroyInstance(&mPool, kInvalidSnapshotApiCallHandle, mBoxedInstance, nullptr);
    mBoxedInstance = VK_NULL_HANDLE;

    recorder.clear();
    block.blockGpa = kGpaB;
    block.devRaw = snap.devRaw;
    block.memBRaw = memBRaw;
    block.inReplayLoad = true;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(block.m);
            block.release = true;
        }
        block.cv.notify_all();
        if (block.freeThread.joinable()) block.freeThread.join();
        sBlock = nullptr;
    }};

    // During load(), memC overlaps memA (stale-eligible) first, then memB (in teardown with
    // unmapState == kUnmapping, which rejects memC). The rejected map must leave memA untouched.
    ASSERT_TRUE(mState->load(&snapshotStream, snap.logger));
    mBoxedDevice = reinterpret_cast<VkDevice>(snap.devRaw);
    mBoxedInstance = reinterpret_cast<VkInstance>(snap.instRaw);

    ASSERT_TRUE(block.entered);
    EXPECT_EQ(0, recorder.unmapCountAt(kGpa));

    {
        std::lock_guard<std::mutex> lock(block.m);
        block.release = true;
    }
    block.cv.notify_all();
    ASSERT_TRUE(block.freeThread.joinable());
    block.freeThread.join();
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(memBRaw));

    // memA's mapping must still be live: freeing memA unmaps kGpa once.
    EXPECT_EQ(0, recorder.unmapCountAt(kGpa));
    EXPECT_EQ(1, recorder.unmapCountAt(kGpaB));
    const VkDeviceMemory memAUnboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(memARaw));
    const VkDeviceMemory memCUnboxed = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(memCRaw));
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memAUnboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(memARaw));
    EXPECT_EQ(1, recorder.unmapCountAt(kGpa));

    // memC was rejected during load(), so freeing it must not unmap kGpa again.
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, memCUnboxed,
                            nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>::fromRaw(memCRaw));
    EXPECT_EQ(1, recorder.unmapCountAt(kGpa));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, FreeMemoryRacingDeviceDestroyFreesBeforeDeviceDestroyed) {
    struct BlockState {
        std::mutex m;
        std::condition_variable cv;
        bool entered = false;
        bool release = false;
    };
    static BlockState* sBlock = nullptr;
    BlockState block;
    sBlock = &block;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
        {
            std::lock_guard<std::mutex> lock(sBlock->m);
            sBlock->entered = true;
        }
        sBlock->cv.notify_all();
        std::unique_lock<std::mutex> lock(sBlock->m);
        sBlock->cv.wait(lock, [] { return sBlock->release; });
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(nullptr, deviceVk);
    static PFN_vkDestroyDevice sRealDestroyDevice = nullptr;
    sRealDestroyDevice =
        sRealDeviceDispatches[unboxedDev].vkDestroyDevice
            ? sRealDeviceDispatches[unboxedDev].vkDestroyDevice
            : mVk->vkDestroyDevice;
    deviceVk->vkDestroyDevice = [](VkDevice device, const VkAllocationCallbacks* allocator) {
        sRecorder->record("vkDestroyDevice");
        sRealDestroyDevice(device, allocator);
    };

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fd0'0000'0000ULL)
                                        : static_cast<uintptr_t>(0xd000'0000ULL);
    DirectMapMockMem mem =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    constexpr uint64_t kGpa = 0x8c00'0000ULL;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                              &addr));

    // vkFreeMemory() pauses mid-unmap (without mMutex) while vkDestroyDevice() runs.
    const VkDevice boxedDev = mBoxedDevice;
    std::thread freeThread;
    std::thread destroyThread;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(block.m);
            block.release = true;
        }
        block.cv.notify_all();
        if (freeThread.joinable()) freeThread.join();
        if (destroyThread.joinable()) destroyThread.join();
        sBlock = nullptr;
    }};

    freeThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev, mem.unboxed,
                                nullptr);
    });
    {
        std::unique_lock<std::mutex> lock(block.m);
        ASSERT_TRUE(block.cv.wait_for(lock, std::chrono::seconds(5),
                                      [&]() { return block.entered; }));
    }
    destroyThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkDestroyDevice(&localPool, kInvalidSnapshotApiCallHandle, boxedDev, nullptr);
    });
    mBoxedDevice = VK_NULL_HANDLE;

    // The device must outlive the memory: neither may be destroyed while the unmap is in flight.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(0, recorder.count("vkFreeMemory"));
    EXPECT_EQ(0, recorder.count("vkDestroyDevice"));

    {
        std::lock_guard<std::mutex> lock(block.m);
        block.release = true;
    }
    block.cv.notify_all();
    freeThread.join();
    destroyThread.join();

    const auto events = recorder.snapshot();
    auto indexOf = [&events](const std::string& kind) {
        for (size_t i = 0; i < events.size(); ++i) {
            if (events[i].kind == kind) return static_cast<int>(i);
        }
        return -1;
    };
    EXPECT_EQ(1, recorder.count("unmap"));
    EXPECT_EQ(1, recorder.count("vkUnmapMemory"));
    EXPECT_EQ(1, recorder.count("vkFreeMemory"));
    EXPECT_EQ(1, recorder.count("vkDestroyDevice"));
    EXPECT_LT(indexOf("unmap"), indexOf("vkUnmapMemory"));
    EXPECT_LT(indexOf("vkUnmapMemory"), indexOf("vkFreeMemory"));
    EXPECT_LT(indexOf("vkFreeMemory"), indexOf("vkDestroyDevice"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, ConcurrentTeardownClaimsCallbacksOnceAndDelaysGpaReuse) {
    struct RaceState {
        std::mutex m;
        std::condition_variable cv;
        uint64_t pausedGpa = 0;
        std::atomic<bool> pausedFirstCall{false};
        bool enteredFirstRunDealloc = false;
        bool releaseFirstRunDealloc = false;
        bool unmapRecorded = false;
        bool destroyFinished = false;
        std::atomic<int> runDeallocCalls{0};
        void (*origRunDealloc)(uint64_t) = nullptr;
    };
    static RaceState* sRace = nullptr;
    RaceState race;
    sRace = &race;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
        {
            std::lock_guard<std::mutex> lock(sRace->m);
            sRace->unmapRecorded = true;
        }
        sRace->cv.notify_all();
    };

    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    race.origRunDealloc = asOps.run_deallocation_callbacks;
    ASSERT_NE(nullptr, race.origRunDealloc);
    asOps.run_deallocation_callbacks = [](uint64_t gpa) {
        sRace->runDeallocCalls.fetch_add(1, std::memory_order_relaxed);
        if (gpa == sRace->pausedGpa) {
            bool expected = false;
            if (sRace->pausedFirstCall.compare_exchange_strong(expected, true,
                                                               std::memory_order_acq_rel)) {
                {
                    std::lock_guard<std::mutex> lock(sRace->m);
                    sRace->enteredFirstRunDealloc = true;
                }
                sRace->cv.notify_all();
                std::unique_lock<std::mutex> lock(sRace->m);
                sRace->cv.wait(lock, [] { return sRace->releaseFirstRunDealloc; });
            }
        }
        sRace->origRunDealloc(gpa);
    };
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    const VkDevice boxedDevice1 = createMockedDevice(/*trackInPrimary=*/true);
    const VkDevice boxedDevice2 = createMockedDevice(/*trackInPrimary=*/false);

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fe0'0000'0000ULL)
                                        : static_cast<uintptr_t>(0xe000'0000ULL);
    DirectMapMockMem mem1 =
        allocateMockMemory(boxedDevice1, 4096, reinterpret_cast<void*>(kHostBase));
    DirectMapMockMem mem2 =
        allocateMockMemory(boxedDevice2, 4096, reinterpret_cast<void*>(kHostBase + 0x10000));

    constexpr uint64_t kGpa = 0x8d00'0000ULL;
    race.pausedGpa = kGpa;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, boxedDevice1, mem1.unboxed,
                              &addr));

    // Thread 1 (vkFreeMemory) claims callback draining and pauses right before running the
    // address-space callbacks for kGpa.
    std::thread freeThread;
    std::thread destroyThread;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(race.m);
            race.releaseFirstRunDealloc = true;
        }
        race.cv.notify_all();
        if (freeThread.joinable()) freeThread.join();
        if (destroyThread.joinable()) destroyThread.join();
        sRace = nullptr;
    }};

    freeThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDevice1,
                                mem1.unboxed, nullptr);
    });
    {
        std::unique_lock<std::mutex> lock(race.m);
        ASSERT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.enteredFirstRunDealloc; }));
    }

    // Thread 2 (vkDestroyDevice) concurrently tears down the same DirectMapState. It must not
    // invoke run_deallocation_callbacks() a second time, must not clear cleanupInProgress or
    // erase kGpa from mDirectMappedGpas, and must wait until Thread 1 finishes draining callbacks.
    destroyThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkDestroyDevice(&localPool, kInvalidSnapshotApiCallHandle, boxedDevice1, nullptr);
        {
            std::lock_guard<std::mutex> lock(race.m);
            race.destroyFinished = true;
        }
        race.cv.notify_all();
    });
    mBoxedDevice = VK_NULL_HANDLE;
    {
        std::unique_lock<std::mutex> lock(race.m);
        ASSERT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.unmapRecorded; }));
        EXPECT_FALSE(race.cv.wait_for(lock, std::chrono::milliseconds(50),
                                      [&]() { return race.destroyFinished; }));
    }

    EXPECT_EQ(1, race.runDeallocCalls.load());
    EXPECT_EQ(1, recorder.count("unmap"));

    // Reusing kGpa while Thread 1's run_deallocation_callbacks(kGpa) is still in flight must be
    // rejected so Thread 1 cannot later fire the new mapping's deallocation callback.
    uint64_t reuseAddr = kGpa;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           boxedDevice2, mem2.unboxed,
                                                           &reuseAddr));

    // Allow Thread 1 to finish run_deallocation_callbacks(kGpa) and release kGpa.
    {
        std::lock_guard<std::mutex> lock(race.m);
        race.releaseFirstRunDealloc = true;
    }
    race.cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(race.m);
        EXPECT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.destroyFinished; }));
    }
    freeThread.join();
    destroyThread.join();

    EXPECT_EQ(1, race.runDeallocCalls.load());
    EXPECT_EQ(1, recorder.count("unmap"));

    // Now kGpa is free and can be safely reused by mem2.
    reuseAddr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, boxedDevice2, mem2.unboxed,
                              &reuseAddr));
    freeMockMemory(boxedDevice2, mem2);
    EXPECT_EQ(2, race.runDeallocCalls.load());
    EXPECT_EQ(2, recorder.count("unmap"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest,
       DrainAllDirectMappingsWaitsForInFlightDeallocationCallbacksBeforeClear) {
    struct RaceState {
        std::mutex m;
        std::condition_variable cv;
        uint64_t pausedGpa = 0;
        std::atomic<bool> pausedFirstCall{false};
        bool enteredFirstRunDealloc = false;
        bool releaseFirstRunDealloc = false;
        bool unmapRecorded = false;
        bool drainFinished = false;
        std::atomic<int> runDeallocCalls{0};
        void (*origRunDealloc)(uint64_t) = nullptr;
    };
    static RaceState* sRace = nullptr;
    RaceState race;
    sRace = &race;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
        {
            std::lock_guard<std::mutex> lock(sRace->m);
            sRace->unmapRecorded = true;
        }
        sRace->cv.notify_all();
    };

    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    race.origRunDealloc = asOps.run_deallocation_callbacks;
    ASSERT_NE(nullptr, race.origRunDealloc);
    asOps.run_deallocation_callbacks = [](uint64_t gpa) {
        sRace->runDeallocCalls.fetch_add(1, std::memory_order_relaxed);
        if (gpa == sRace->pausedGpa) {
            bool expected = false;
            if (sRace->pausedFirstCall.compare_exchange_strong(expected, true,
                                                               std::memory_order_acq_rel)) {
                {
                    std::lock_guard<std::mutex> lock(sRace->m);
                    sRace->enteredFirstRunDealloc = true;
                }
                sRace->cv.notify_all();
                std::unique_lock<std::mutex> lock(sRace->m);
                sRace->cv.wait(lock, [] { return sRace->releaseFirstRunDealloc; });
            }
        }
        sRace->origRunDealloc(gpa);
    };
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    gfxstream::host::MemStream emptySnapshot;
    ASSERT_TRUE(mState->save(&emptySnapshot));

    createInstanceAndPhysDev();
    createMockedDevice();
    const VkInstance unboxedInst = unbox_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    const VkDevice unboxedDev = unbox_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    VulkanDispatch* instVk = dispatch_VkInstance(Boxed<VkInstance>(mBoxedInstance));
    auto realDestroyInst =
        instVk->vkDestroyInstance ? instVk->vkDestroyInstance : mVk->vkDestroyInstance;
    auto realDestroyDev = sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                              ? sRealDeviceDispatches[unboxedDev].vkDestroyDevice
                              : mVk->vkDestroyDevice;

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fe4'0000'0000ULL)
                                        : static_cast<uintptr_t>(0xe400'0000ULL);
    DirectMapMockMem mem1 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

    constexpr uint64_t kGpa = 0x8e00'0000ULL;
    race.pausedGpa = kGpa;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed,
                              &addr));

    // Thread 1 claims callback draining and pauses inside run_deallocation_callbacks(kGpa).
    const VkDevice boxedDev1 = mBoxedDevice;
    std::thread freeThread;
    std::thread drainThread;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(race.m);
            race.releaseFirstRunDealloc = true;
        }
        race.cv.notify_all();
        if (freeThread.joinable()) freeThread.join();
        if (drainThread.joinable()) drainThread.join();
        sRace = nullptr;
    }};

    freeThread = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev1, mem1.unboxed,
                                nullptr);
    });
    {
        std::unique_lock<std::mutex> lock(race.m);
        ASSERT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.enteredFirstRunDealloc; }));
    }

    // Thread 2 runs snapshot load(): drainAllDirectMappings() followed by clearLocked().
    // It must not return from drainAllDirectMappings() or wipe mDirectMappedGpas while Thread 1's
    // run_deallocation_callbacks(kGpa) is still in flight.
    GfxApiLogger logger;
    bool loadRes = false;
    drainThread = std::thread([&]() {
        loadRes = mState->load(&emptySnapshot, logger);
        {
            std::lock_guard<std::mutex> lock(race.m);
            race.drainFinished = true;
        }
        race.cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(race.m);
        ASSERT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.unmapRecorded; }));
        EXPECT_FALSE(race.cv.wait_for(lock, std::chrono::milliseconds(50),
                                      [&]() { return race.drainFinished; }));
    }
    EXPECT_EQ(1, race.runDeallocCalls.load());

    // Release Thread 1; both threads must now finish cleanly.
    {
        std::lock_guard<std::mutex> lock(race.m);
        race.releaseFirstRunDealloc = true;
    }
    race.cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(race.m);
        EXPECT_TRUE(race.cv.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return race.drainFinished; }));
    }
    freeThread.join();
    drainThread.join();
    mBoxedDevice = VK_NULL_HANDLE;
    mBoxedInstance = VK_NULL_HANDLE;
    realDestroyDev(unboxedDev, nullptr);
    realDestroyInst(unboxedInst, nullptr);

    EXPECT_TRUE(loadRes);
    EXPECT_EQ(1, race.runDeallocCalls.load());
    EXPECT_EQ(1, recorder.count("unmap"));

    // A mapping reusing kGpa after load()'s clearLocked() stays intact and is not disturbed by any
    // delayed callback from mem1.
    createInstanceAndPhysDev();
    createMockedDevice();
    DirectMapMockMem mem2 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase + 0x10000));
    uint64_t replayAddr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                              &replayAddr));
    EXPECT_EQ(1, recorder.count("unmap"));
    freeMockMemory(mBoxedDevice, mem2);
    EXPECT_EQ(2, race.runDeallocCalls.load());
    EXPECT_EQ(2, recorder.count("unmap"));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, ConcurrentFreeMemoryDoesNotHitAbaOnReusedRawHandle) {
    struct BlockState {
        std::mutex m;
        std::condition_variable cv;
        uint64_t blockGpa = 0;
        bool entered = false;
        bool release = false;
    };
    static BlockState* sBlock = nullptr;
    BlockState block;
    sBlock = &block;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
        if (gpa != sBlock->blockGpa) return;
        {
            std::lock_guard<std::mutex> lock(sBlock->m);
            sBlock->entered = true;
        }
        sBlock->cv.notify_all();
        std::unique_lock<std::mutex> lock(sBlock->m);
        sBlock->cv.wait(lock, [] { return sBlock->release; });
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();

    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fe8'0000'0000ULL)
                                        : static_cast<uintptr_t>(0xe800'0000ULL);
    const VkDeviceMemory kRawMem = reinterpret_cast<VkDeviceMemory>(0xb211'0000ULL);

    // Case 1: Two concurrent on_vkFreeMemory() calls on kRawMem while device1 is destroyed and
    // device2 allocates a new direct-mapped memory reusing the exact same raw handle kRawMem
    // before teardown finishes. Neither thread may tear down or free device2's allocation.
    {
        const VkDevice boxedDev1 = createMockedDevice(/*trackInPrimary=*/false);
        const VkDevice boxedDev2 = createMockedDevice(/*trackInPrimary=*/false);
        const VkDevice unboxedDev2 = unbox_VkDevice(Boxed<VkDevice>(boxedDev2));

        constexpr uint64_t kGpa1 = 0x8f00'0000ULL;
        constexpr uint64_t kGpa2 = 0x8f10'0000ULL;
        void* const ptr1 = reinterpret_cast<void*>(kHostBase);
        void* const ptr2 = reinterpret_cast<void*>(kHostBase + 0x10000);
        DirectMapMockMem mem1 =
            allocateMockMemory(boxedDev1, pageSize, ptr1, /*createUnmapped=*/false, kRawMem);
        uint64_t addr = kGpa1;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, boxedDev1, kRawMem,
                                  &addr));

        block.blockGpa = kGpa1;
        std::thread freeThread1;
        std::thread freeThread2;
        std::thread destroyDev1Thread;
        ScopedDirectMapTestCleanup case1Guard{[&]() {
            {
                std::lock_guard<std::mutex> lock(block.m);
                block.release = true;
            }
            block.cv.notify_all();
            if (freeThread1.joinable()) freeThread1.join();
            if (freeThread2.joinable()) freeThread2.join();
            if (destroyDev1Thread.joinable()) destroyDev1Thread.join();
        }};

        freeThread1 = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev1, kRawMem,
                                    nullptr);
        });
        {
            std::unique_lock<std::mutex> lock(block.m);
            ASSERT_TRUE(block.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return block.entered; }));
        }

        // Second concurrent free enters on_vkFreeMemory() while Thread 1 is tearing down kGpa1.
        freeThread2 = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev1, kRawMem,
                                    nullptr);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        // Destroying device1 extracts mem1 from mMemoryInfo while waiting on kGpa1's unmap,
        // allowing device2 to reuse the exact same raw VkDeviceMemory handle kRawMem concurrently.
        destroyDev1Thread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkDestroyDevice(&localPool, kInvalidSnapshotApiCallHandle, boxedDev1,
                                       nullptr);
        });
        untrackDevice(boxedDev1);
        const auto extractDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (mState->getMappedHostPointer(kRawMem) != nullptr &&
               std::chrono::steady_clock::now() < extractDeadline) {
            std::this_thread::yield();
        }
        ASSERT_EQ(nullptr, mState->getMappedHostPointer(kRawMem));

        DirectMapMockMem mem2 =
            allocateMockMemory(boxedDev2, pageSize, ptr2, /*createUnmapped=*/false, kRawMem);
        addr = kGpa2;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, boxedDev2, kRawMem,
                                  &addr));

        {
            std::lock_guard<std::mutex> lock(block.m);
            block.release = true;
        }
        block.cv.notify_all();
        freeThread1.join();
        freeThread2.join();
        destroyDev1Thread.join();

        EXPECT_EQ(ptr2, mState->getMappedHostPointer(kRawMem));
        EXPECT_EQ(1, recorder.unmapCountAt(kGpa1));
        EXPECT_EQ(0, recorder.unmapCountAt(kGpa2));
        EXPECT_EQ(0, recorder.countForDevice("vkUnmapMemory", unboxedDev2));
        EXPECT_EQ(0, recorder.countForDevice("vkFreeMemory", unboxedDev2));

        // Freeing device2's allocation cleanly unmaps kGpa2 and frees kRawMem once on device2.
        freeMockMemory(boxedDev2, mem2);
        EXPECT_EQ(nullptr, mState->getMappedHostPointer(kRawMem));
        EXPECT_EQ(1, recorder.unmapCountAt(kGpa2));
        EXPECT_EQ(1, recorder.countForDevice("vkUnmapMemory", unboxedDev2));
        EXPECT_EQ(1, recorder.countForDevice("vkFreeMemory", unboxedDev2));
        (void)mem1;  // mem1.boxed deleted by destroyDev1Thread.
    }

    // Case 2: Reused raw handle kRawMem for a non-direct-mapped allocation must also stay intact.
    {
        recorder.clear();
        const VkDevice boxedDev3 = createMockedDevice(/*trackInPrimary=*/false);
        const VkDevice boxedDev4 = createMockedDevice(/*trackInPrimary=*/false);
        const VkDevice unboxedDev4 = unbox_VkDevice(Boxed<VkDevice>(boxedDev4));

        constexpr uint64_t kGpa3 = 0x8f20'0000ULL;
        void* const ptr3 = reinterpret_cast<void*>(kHostBase + 0x20000);
        void* const ptr4 = reinterpret_cast<void*>(kHostBase + 0x30000);
        DirectMapMockMem mem3 =
            allocateMockMemory(boxedDev3, pageSize, ptr3, /*createUnmapped=*/false, kRawMem);
        uint64_t addr = kGpa3;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, boxedDev3, kRawMem,
                                  &addr));

        {
            std::lock_guard<std::mutex> lock(block.m);
            block.blockGpa = kGpa3;
            block.entered = false;
            block.release = false;
        }
        std::thread freeThread3;
        std::thread destroyDev3Thread;
        ScopedDirectMapTestCleanup case2Guard{[&]() {
            {
                std::lock_guard<std::mutex> lock(block.m);
                block.release = true;
            }
            block.cv.notify_all();
            if (freeThread3.joinable()) freeThread3.join();
            if (destroyDev3Thread.joinable()) destroyDev3Thread.join();
        }};

        freeThread3 = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev3, kRawMem,
                                    nullptr);
        });
        {
            std::unique_lock<std::mutex> lock(block.m);
            ASSERT_TRUE(block.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return block.entered; }));
        }

        destroyDev3Thread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkDestroyDevice(&localPool, kInvalidSnapshotApiCallHandle, boxedDev3,
                                       nullptr);
        });
        untrackDevice(boxedDev3);
        const auto extractDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (mState->getMappedHostPointer(kRawMem) != nullptr &&
               std::chrono::steady_clock::now() < extractDeadline) {
            std::this_thread::yield();
        }
        ASSERT_EQ(nullptr, mState->getMappedHostPointer(kRawMem));

        DirectMapMockMem mem4 =
            allocateMockMemory(boxedDev4, pageSize, ptr4, /*createUnmapped=*/false, kRawMem);

        {
            std::lock_guard<std::mutex> lock(block.m);
            block.release = true;
        }
        block.cv.notify_all();
        freeThread3.join();
        destroyDev3Thread.join();

        EXPECT_EQ(ptr4, mState->getMappedHostPointer(kRawMem));
        EXPECT_EQ(1, recorder.unmapCountAt(kGpa3));
        EXPECT_EQ(0, recorder.countForDevice("vkFreeMemory", unboxedDev4));

        freeMockMemory(boxedDev4, mem4);
        EXPECT_EQ(nullptr, mState->getMappedHostPointer(kRawMem));
        EXPECT_EQ(1, recorder.countForDevice("vkFreeMemory", unboxedDev4));
        (void)mem3;  // mem3.boxed deleted by destroyDev3Thread.
    }

    // Case 3: Concurrent double-free on the same live MemoryInfo calls vkFreeMemory once.
    {
        recorder.clear();
        const VkDevice boxedDev5 = createMockedDevice(/*trackInPrimary=*/false);
        const VkDevice unboxedDev5 = unbox_VkDevice(Boxed<VkDevice>(boxedDev5));
        constexpr uint64_t kGpa4 = 0x8f30'0000ULL;
        void* const ptr5 = reinterpret_cast<void*>(kHostBase + 0x40000);
        DirectMapMockMem mem5 =
            allocateMockMemory(boxedDev5, pageSize, ptr5, /*createUnmapped=*/false, kRawMem);
        uint64_t addr = kGpa4;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, boxedDev5, kRawMem,
                                  &addr));

        {
            std::lock_guard<std::mutex> lock(block.m);
            block.blockGpa = kGpa4;
            block.entered = false;
            block.release = false;
        }
        std::thread freeThreadA;
        std::thread freeThreadB;
        ScopedDirectMapTestCleanup case3Guard{[&]() {
            {
                std::lock_guard<std::mutex> lock(block.m);
                block.release = true;
            }
            block.cv.notify_all();
            if (freeThreadA.joinable()) freeThreadA.join();
            if (freeThreadB.joinable()) freeThreadB.join();
        }};

        freeThreadA = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev5, kRawMem,
                                    nullptr);
        });
        {
            std::unique_lock<std::mutex> lock(block.m);
            ASSERT_TRUE(block.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return block.entered; }));
        }
        freeThreadB = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, boxedDev5, kRawMem,
                                    nullptr);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        {
            std::lock_guard<std::mutex> lock(block.m);
            block.release = true;
        }
        block.cv.notify_all();
        freeThreadA.join();
        freeThreadB.join();
        delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem5.boxed));

        EXPECT_EQ(nullptr, mState->getMappedHostPointer(kRawMem));
        EXPECT_EQ(1, recorder.unmapCountAt(kGpa4));
        EXPECT_EQ(1, recorder.countForDevice("vkUnmapMemory", unboxedDev5));
        EXPECT_EQ(1, recorder.countForDevice("vkFreeMemory", unboxedDev5));
    }

    sBlock = nullptr;
}

TEST_F(VkDecoderGlobalStateDirectMapTest, MapAndRegisterNeverRunUnderImplMutex) {
    struct ProbeState {
        VkDecoderGlobalState* state = nullptr;
        void (*origRegister)(void*, uint64_t, address_space_device_deallocation_callback_t) =
            nullptr;
        std::mutex eventsMutex;
        std::vector<std::string> order;
        std::atomic<int> callsWithMutexHeld{0};
        std::mutex pendingThreadsMutex;
        std::vector<std::thread> pendingProbeThreads;

        void probeMutex(const char* kind) {
            {
                std::lock_guard<std::mutex> lock(eventsMutex);
                order.emplace_back(kind);
            }
            auto done = std::make_shared<std::promise<void>>();
            auto future = done->get_future();
            VkDecoderGlobalState* st = state;
            std::thread probeThread([st, done]() {
                (void)st->getMappedHostPointer(VK_NULL_HANDLE);
                done->set_value();
            });
            if (future.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready) {
                probeThread.join();
            } else {
                callsWithMutexHeld.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(pendingThreadsMutex);
                pendingProbeThreads.push_back(std::move(probeThread));
            }
        }

        void joinAll() {
            std::vector<std::thread> toJoin;
            {
                std::lock_guard<std::mutex> lock(pendingThreadsMutex);
                toJoin.swap(pendingProbeThreads);
            }
            for (auto& t : toJoin) {
                if (t.joinable()) t.join();
            }
        }
    };
    static ProbeState* sProbe = nullptr;
    ProbeState probe;
    sProbe = &probe;
    ScopedDirectMapTestCleanup cleanup{[&]() {
        probe.joinAll();
        sProbe = nullptr;
    }};

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) { sProbe->probeMutex("map"); };
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {};

    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    probe.origRegister = asOps.register_deallocation_callback;
    ASSERT_NE(nullptr, probe.origRegister);
    asOps.register_deallocation_callback =
        [](void* ctx, uint64_t gpa, address_space_device_deallocation_callback_t fn) {
            sProbe->probeMutex("register");
            sProbe->origRegister(ctx, gpa, fn);
        };
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    probe.state = mState;
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fa0'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x2000'0000ULL);
    DirectMapMockMem mem =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    uint64_t addr = 0x9000'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                              &addr));
    freeMockMemory(mBoxedDevice, mem);

    probe.joinAll();
    EXPECT_EQ(0, probe.callsWithMutexHeld.load());
    ASSERT_EQ(2u, probe.order.size());
    EXPECT_EQ("register", probe.order[0]);
    EXPECT_EQ("map", probe.order[1]);
}

TEST_F(VkDecoderGlobalStateDirectMapTest, ConcurrentDeallocateAndFreeDuringInFlightMapCancelCleanly) {
    struct MapPauseState {
        std::mutex m;
        std::condition_variable cv;
        uint64_t pauseGpa = 0;
        bool entered = false;
        bool release = false;
    };
    static MapPauseState* sPause = nullptr;
    MapPauseState pause;
    sPause = &pause;

    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
        if (gpa != sPause->pauseGpa) return;
        {
            std::lock_guard<std::mutex> lock(sPause->m);
            sPause->entered = true;
        }
        sPause->cv.notify_all();
        std::unique_lock<std::mutex> lock(sPause->m);
        sPause->cv.wait(lock, [] { return sPause->release; });
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fa4'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x2400'0000ULL);

    // Subcase A: Guest DEALLOCATE_BLOCK races while map_user_memory() is in flight.
    // The callback must not block; when map_user_memory() returns, the late map is undone,
    // on_vkMapMemoryIntoAddressSpaceGOOGLE() fails cleanly, and the GPA becomes reusable.
    {
        constexpr uint64_t kGpaA = 0x9100'0000ULL;
        pause.pauseGpa = kGpaA;
        DirectMapMockMem mem1 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
        DirectMapMockMem mem2 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase + 0x10000));

        VkResult mapRes = VK_SUCCESS;
        std::thread mapThread;
        ScopedDirectMapTestCleanup guard{[&]() {
            {
                std::lock_guard<std::mutex> lock(pause.m);
                pause.release = true;
            }
            pause.cv.notify_all();
            if (mapThread.joinable()) mapThread.join();
        }};

        mapThread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            uint64_t addr = kGpaA;
            mapRes = mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                &localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed, &addr);
        });
        {
            std::unique_lock<std::mutex> lock(pause.m);
            ASSERT_TRUE(pause.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return pause.entered; }));
        }

        // Fire guest DEALLOCATE_BLOCK while map_user_memory() is paused: must return immediately.
        get_gfxstream_address_space_ops().run_deallocation_callbacks(kGpaA);
        EXPECT_EQ(0, recorder.unmapCountAt(kGpaA));

        {
            std::lock_guard<std::mutex> lock(pause.m);
            pause.release = true;
        }
        pause.cv.notify_all();
        mapThread.join();

        EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY, mapRes);
        EXPECT_EQ(1, recorder.unmapCountAt(kGpaA));

        // GPA is free to be reused immediately by mem2, and freeing mem1 must not disturb mem2.
        pause.pauseGpa = 0;
        uint64_t addr2 = kGpaA;
        ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                  &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                                  &addr2));
        freeMockMemory(mBoxedDevice, mem1);
        EXPECT_EQ(1, recorder.unmapCountAt(kGpaA));
        freeMockMemory(mBoxedDevice, mem2);
        EXPECT_EQ(2, recorder.unmapCountAt(kGpaA));
    }

    // Subcase B: on_vkFreeMemory() races while map_user_memory() is in flight.
    // on_vkFreeMemory() must wait for map_user_memory() + undo unmap before vkUnmapMemory()/vkFreeMemory().
    {
        recorder.clear();
        constexpr uint64_t kGpaB = 0x9110'0000ULL;
        {
            std::lock_guard<std::mutex> lock(pause.m);
            pause.pauseGpa = kGpaB;
            pause.entered = false;
            pause.release = false;
        }
        DirectMapMockMem mem1 =
            allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));

        VkResult mapRes = VK_SUCCESS;
        std::atomic<bool> freeDone{false};
        std::thread mapThread;
        std::thread freeThread;
        ScopedDirectMapTestCleanup guard{[&]() {
            {
                std::lock_guard<std::mutex> lock(pause.m);
                pause.release = true;
            }
            pause.cv.notify_all();
            if (mapThread.joinable()) mapThread.join();
            if (freeThread.joinable()) freeThread.join();
        }};

        mapThread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            uint64_t addr = kGpaB;
            mapRes = mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                &localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed, &addr);
        });
        {
            std::unique_lock<std::mutex> lock(pause.m);
            ASSERT_TRUE(pause.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return pause.entered; }));
        }

        freeThread = std::thread([&]() {
            gfxstream::base::BumpPool localPool;
            mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                    mem1.unboxed, nullptr);
            freeDone.store(true, std::memory_order_release);
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_FALSE(freeDone.load(std::memory_order_acquire));
        EXPECT_EQ(0, recorder.count("vkUnmapMemory"));
        EXPECT_EQ(0, recorder.count("vkFreeMemory"));

        {
            std::lock_guard<std::mutex> lock(pause.m);
            pause.release = true;
        }
        pause.cv.notify_all();
        mapThread.join();
        freeThread.join();
        delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem1.boxed));

        EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY, mapRes);
        const auto events = recorder.snapshot();
        ASSERT_EQ(4u, events.size());
        EXPECT_EQ("map", events[0].kind);
        EXPECT_EQ("unmap", events[1].kind);
        EXPECT_EQ("vkUnmapMemory", events[2].kind);
        EXPECT_EQ("vkFreeMemory", events[3].kind);
    }

    sPause = nullptr;
}

TEST_F(VkDecoderGlobalStateDirectMapTest, TeardownUnmapsBeforeRunningEmbedderDeallocationCallbacks) {
    struct EmbedderLockState {
        std::mutex embedderLock;
        std::atomic<bool> inRunDealloc{false};
        std::atomic<int> unmapCalls{0};
        std::atomic<int> unmapCallsInsideRunDealloc{0};
        std::atomic<int> runDeallocCalls{0};
        void (*origRunDealloc)(uint64_t) = nullptr;
    };
    static EmbedderLockState* sEmbedder = nullptr;
    EmbedderLockState embedder;
    sEmbedder = &embedder;
    ScopedDirectMapTestCleanup cleanup{[&]() { sEmbedder = nullptr; }};

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) {};
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {
        sEmbedder->unmapCalls.fetch_add(1, std::memory_order_relaxed);
        if (sEmbedder->inRunDealloc.load(std::memory_order_acquire)) {
            sEmbedder->unmapCallsInsideRunDealloc.fetch_add(1, std::memory_order_relaxed);
        }
    };

    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    embedder.origRunDealloc = asOps.run_deallocation_callbacks;
    ASSERT_NE(nullptr, embedder.origRunDealloc);
    // Simulate an embedder whose run_deallocation_callbacks() still holds an internal context lock.
    asOps.run_deallocation_callbacks = [](uint64_t gpa) {
        std::lock_guard<std::mutex> lock(sEmbedder->embedderLock);
        sEmbedder->runDeallocCalls.fetch_add(1, std::memory_order_relaxed);
        sEmbedder->inRunDealloc.store(true, std::memory_order_release);
        sEmbedder->origRunDealloc(gpa);
        sEmbedder->inRunDealloc.store(false, std::memory_order_release);
    };
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fa8'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x2800'0000ULL);
    DirectMapMockMem mem1 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    DirectMapMockMem mem2 =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase + 0x10000));

    uint64_t addr1 = 0x9200'0000ULL;
    uint64_t addr2 = 0x9210'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem1.unboxed,
                              &addr1));
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem2.unboxed,
                              &addr2));

    // 1. on_vkFreeMemory() must unmap before invoking run_deallocation_callbacks().
    freeMockMemory(mBoxedDevice, mem1);
    EXPECT_EQ(1, embedder.unmapCalls.load());
    EXPECT_EQ(1, embedder.runDeallocCalls.load());
    EXPECT_EQ(0, embedder.unmapCallsInsideRunDealloc.load());

    // 2. on_vkDestroyDevice() must also unmap before invoking run_deallocation_callbacks().
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, nullptr);
    mBoxedDevice = VK_NULL_HANDLE;
    EXPECT_EQ(2, embedder.unmapCalls.load());
    EXPECT_EQ(2, embedder.runDeallocCalls.load());
    EXPECT_EQ(0, embedder.unmapCallsInsideRunDealloc.load());
}

TEST_F(VkDecoderGlobalStateDirectMapTest, FreeAndMapRejectMismatchedDeviceWithoutDispatchUaf) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    const VkDevice boxedDev1 = createMockedDevice(/*trackInPrimary=*/true);
    const VkDevice boxedDev2 = createMockedDevice(/*trackInPrimary=*/false);
    const VkDevice unboxedDev1 = unbox_VkDevice(Boxed<VkDevice>(boxedDev1));
    const VkDevice unboxedDev2 = unbox_VkDevice(Boxed<VkDevice>(boxedDev2));

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fac'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x2c00'0000ULL);
    void* const ptr1 = reinterpret_cast<void*>(kHostBase);
    void* const ptr2 = reinterpret_cast<void*>(kHostBase + 0x10000);
    DirectMapMockMem mem1 = allocateMockMemory(boxedDev1, 4096, ptr1);
    DirectMapMockMem mem2 = allocateMockMemory(boxedDev1, 4096, ptr2);

    // Mapping device1's memory via device2 must be rejected.
    uint64_t wrongMapAddr = 0x9300'0000ULL;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY,
              mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(&mPool, kInvalidSnapshotApiCallHandle,
                                                           boxedDev2, mem2.unboxed,
                                                           &wrongMapAddr));
    EXPECT_EQ(0, recorder.count("map"));

    // Valid direct-map of mem1 on its owning device1.
    constexpr uint64_t kGpa = 0x9310'0000ULL;
    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, boxedDev1, mem1.unboxed,
                              &addr));

    // Attempting to free device1's memory through device2 must be rejected without unmapping,
    // freeing, or using device2's VulkanDispatch.
    mState->on_vkFreeMemory(&mPool, kInvalidSnapshotApiCallHandle, boxedDev2, mem1.unboxed,
                            nullptr);
    EXPECT_EQ(ptr1, mState->getMappedHostPointer(mem1.unboxed));
    EXPECT_EQ(0, recorder.count("unmap"));
    EXPECT_EQ(0, recorder.countForDevice("vkFreeMemory", unboxedDev1));
    EXPECT_EQ(0, recorder.countForDevice("vkFreeMemory", unboxedDev2));

    // Destroying device2 leaves device1's mem1 completely intact.
    mState->on_vkDestroyDevice(&mPool, kInvalidSnapshotApiCallHandle, boxedDev2, nullptr);
    untrackDevice(boxedDev2);
    EXPECT_EQ(ptr1, mState->getMappedHostPointer(mem1.unboxed));
    EXPECT_EQ(0, recorder.count("unmap"));

    // Freeing mem1 and mem2 through their actual owner device1 works cleanly.
    freeMockMemory(boxedDev1, mem1);
    freeMockMemory(boxedDev1, mem2);
    EXPECT_EQ(1, recorder.unmapCountAt(kGpa));
    EXPECT_EQ(2, recorder.countForDevice("vkFreeMemory", unboxedDev1));
}

TEST_F(VkDecoderGlobalStateDirectMapTest, ConcurrentFreeMemorySyncWaitsForDriverVkFreeCompletion) {
    struct SyncFreeState {
        std::mutex m;
        std::condition_variable cv;
        bool unmapEntered = false;
        bool releaseUnmap = false;
        bool vkFreeEntered = false;
        bool releaseVkFree = false;
        std::atomic<bool> vkFreeCompleted{false};
    };
    static SyncFreeState* sSyncFree = nullptr;
    SyncFreeState syncState;
    sSyncFree = &syncState;

    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t, void*, uint64_t) {};
    vmOps.unmap_user_memory = [](uint64_t, uint64_t) {
        {
            std::lock_guard<std::mutex> lock(sSyncFree->m);
            sSyncFree->unmapEntered = true;
        }
        sSyncFree->cv.notify_all();
        std::unique_lock<std::mutex> lock(sSyncFree->m);
        sSyncFree->cv.wait(lock, [] { return sSyncFree->releaseUnmap; });
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    VulkanDispatch* deviceVk = dispatch_VkDevice(Boxed<VkDevice>(mBoxedDevice));
    ASSERT_NE(nullptr, deviceVk);
    deviceVk->vkFreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
        {
            std::lock_guard<std::mutex> lock(sSyncFree->m);
            sSyncFree->vkFreeEntered = true;
        }
        sSyncFree->cv.notify_all();
        std::unique_lock<std::mutex> lock(sSyncFree->m);
        sSyncFree->cv.wait(lock, [] { return sSyncFree->releaseVkFree; });
        sSyncFree->vkFreeCompleted.store(true, std::memory_order_release);
    };

    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fb0'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x3000'0000ULL);
    DirectMapMockMem mem =
        allocateMockMemory(mBoxedDevice, 4096, reinterpret_cast<void*>(kHostBase));
    uint64_t addr = 0x9400'0000ULL;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice, mem.unboxed,
                              &addr));

    std::atomic<bool> syncFreeReturned{false};
    std::atomic<bool> syncFreeSawDriverFreeDone{false};
    VkResult syncRes = VK_ERROR_UNKNOWN;
    std::thread freeThread1;
    std::thread syncFreeThread2;
    ScopedDirectMapTestCleanup threadGuard{[&]() {
        {
            std::lock_guard<std::mutex> lock(syncState.m);
            syncState.releaseUnmap = true;
            syncState.releaseVkFree = true;
        }
        syncState.cv.notify_all();
        if (freeThread1.joinable()) freeThread1.join();
        if (syncFreeThread2.joinable()) syncFreeThread2.join();
        sSyncFree = nullptr;
    }};

    // Thread 1 claims freeing and pauses in unmap_user_memory().
    freeThread1 = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        mState->on_vkFreeMemory(&localPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                mem.unboxed, nullptr);
    });
    {
        std::unique_lock<std::mutex> lock(syncState.m);
        ASSERT_TRUE(syncState.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return syncState.unmapEntered; }));
    }

    // Thread 2 calls on_vkFreeMemorySyncGOOGLE() concurrently while Thread 1 is mid-teardown.
    syncFreeThread2 = std::thread([&]() {
        gfxstream::base::BumpPool localPool;
        syncRes = mState->on_vkFreeMemorySyncGOOGLE(&localPool, kInvalidSnapshotApiCallHandle,
                                                    mBoxedDevice, mem.unboxed, nullptr);
        syncFreeSawDriverFreeDone.store(syncState.vkFreeCompleted.load(std::memory_order_acquire),
                                        std::memory_order_release);
        syncFreeReturned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Release unmap_user_memory() so Thread 1 enters vkFreeMemory() and pauses there.
    {
        std::lock_guard<std::mutex> lock(syncState.m);
        syncState.releaseUnmap = true;
    }
    syncState.cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(syncState.m);
        ASSERT_TRUE(syncState.cv.wait_for(lock, std::chrono::seconds(5),
                                          [&]() { return syncState.vkFreeEntered; }));
    }

    // Thread 2 must NOT have returned VK_SUCCESS while Thread 1 is still inside vkFreeMemory().
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_FALSE(syncFreeReturned.load(std::memory_order_acquire));

    // Release vkFreeMemory(); both threads complete and Thread 2 observed completion.
    {
        std::lock_guard<std::mutex> lock(syncState.m);
        syncState.releaseVkFree = true;
    }
    syncState.cv.notify_all();
    freeThread1.join();
    syncFreeThread2.join();
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(mem.boxed));

    EXPECT_EQ(VK_SUCCESS, syncRes);
    EXPECT_TRUE(syncFreeSawDriverFreeDone.load());
}

TEST_F(VkDecoderGlobalStateDirectMapTest, UnalignedHostPointerSpansExtraPageAndEnforcesOverlap) {
    DirectMapEventRecorder recorder;
    sRecorder = &recorder;
    gfxstream_vm_ops vmOps = get_gfxstream_vm_operations();
    vmOps.map_user_memory = [](uint64_t gpa, void* hva, uint64_t size) {
        sRecorder->record("map", gpa, hva, size);
    };
    vmOps.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        sRecorder->record("unmap", gpa, nullptr, size);
    };
    address_space_device_control_ops asOps = get_gfxstream_address_space_ops();
    asOps.control_get_hw_funcs = getNewCleanupPathHwFuncs;
    ScopedGfxstreamVmAndAsOps opsGuard(vmOps, &asOps);

    initGlobalState(/*glDirectMemEnabled=*/true);
    createInstanceAndPhysDev();
    createMockedDevice();

    const uint64_t pageSize = gfxstream::host::get_gfxstream_guest_page_size();
    constexpr uintptr_t kHostBase = sizeof(uintptr_t) >= 8
                                        ? static_cast<uintptr_t>(0x7fb4'0000'0000ULL)
                                        : static_cast<uintptr_t>(0x3400'0000ULL);
    constexpr uintptr_t kSubPageOffset = 0x240;
    constexpr uint64_t kGpa = 0x9500'0000ULL;

    // A pageSize allocation at a non-page-aligned host VA spans 2 * pageSize once page-aligned.
    DirectMapMockMem unalignedMem = allocateMockMemory(
        mBoxedDevice, pageSize, reinterpret_cast<void*>(kHostBase + kSubPageOffset));
    DirectMapMockMem adjacentMem =
        allocateMockMemory(mBoxedDevice, pageSize, reinterpret_cast<void*>(kHostBase + 0x10000));

    uint64_t addr = kGpa;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                              unalignedMem.unboxed, &addr));
    EXPECT_EQ(static_cast<uint64_t>(kSubPageOffset), addr);

    // Mapping at kGpa + pageSize overlaps the second page of unalignedMem and must be rejected.
    uint64_t overlappingAddr = kGpa + pageSize;
    EXPECT_EQ(VK_ERROR_OUT_OF_HOST_MEMORY, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                                               &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                                               adjacentMem.unboxed, &overlappingAddr));

    // Mapping at kGpa + 2 * pageSize lies strictly past unalignedMem's 2-page span and succeeds.
    uint64_t nonOverlappingAddr = kGpa + 2 * pageSize;
    ASSERT_EQ(VK_SUCCESS, mState->on_vkMapMemoryIntoAddressSpaceGOOGLE(
                              &mPool, kInvalidSnapshotApiCallHandle, mBoxedDevice,
                              adjacentMem.unboxed, &nonOverlappingAddr));
    EXPECT_EQ(0ULL, nonOverlappingAddr);

    freeMockMemory(mBoxedDevice, unalignedMem);
    freeMockMemory(mBoxedDevice, adjacentMem);

    const auto events = recorder.snapshot();
    int unalignedMapCount = 0;
    int unalignedUnmapCount = 0;
    int adjacentMapCount = 0;
    int adjacentUnmapCount = 0;
    for (const auto& e : events) {
        if (e.kind == "map" && e.gpa == kGpa) {
            ++unalignedMapCount;
            EXPECT_EQ(reinterpret_cast<void*>(kHostBase), e.hva);
            EXPECT_EQ(2 * pageSize, e.size);
        } else if (e.kind == "unmap" && e.gpa == kGpa) {
            ++unalignedUnmapCount;
            EXPECT_EQ(2 * pageSize, e.size);
        } else if (e.kind == "map" && e.gpa == kGpa + 2 * pageSize) {
            ++adjacentMapCount;
            EXPECT_EQ(pageSize, e.size);
        } else if (e.kind == "unmap" && e.gpa == kGpa + 2 * pageSize) {
            ++adjacentUnmapCount;
            EXPECT_EQ(pageSize, e.size);
        }
    }
    EXPECT_EQ(1, unalignedMapCount);
    EXPECT_EQ(1, unalignedUnmapCount);
    EXPECT_EQ(1, adjacentMapCount);
    EXPECT_EQ(1, adjacentUnmapCount);
}

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
