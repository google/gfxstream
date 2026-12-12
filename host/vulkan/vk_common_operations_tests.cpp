// Copyright 2026 The Android Open Source Project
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

#include "vulkan/vk_common_operations.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if !defined(_WIN32) && !defined(__ANDROID__)
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "gfxstream/BumpPool.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "vulkan/render_thread_info_vk.h"
#include "vulkan/vk_decoder_global_state.h"
#include "vulkan/vk_snapshot_handles.h"
#include "vulkan/vulkan_dispatch.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace {

// Brings up a real VkEmulation against the bundled software Vulkan driver and exercises the
// guest-controlled offset/size validation in the buffer and color-buffer transfer paths. The guest
// controls the offset and size of transfers, so an out-of-range request must be rejected rather
// than reading or writing past the allocation.
class VkEmulationBufferTransferTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    void SetUp() override {
        VulkanDispatch* vk =
            vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(vk, nullptr);

        gfxstream::host::FeatureSet features;
        // Needed so that host-visible coherent memory is available for the staging buffer.
        features.GlDirectMem.setEnabled(true);

        mVkEmu = VkEmulation::create(vk, {}, features);
        ASSERT_NE(mVkEmu, nullptr);

        // The color buffer update path consults VkDecoderGlobalState; initialize it as
        // FrameBuffer does.
        VkDecoderGlobalState::initialize(mVkEmu.get());
    }

    void TearDown() override {
        VkDecoderGlobalState::reset();
        mVkEmu.reset();
    }

    std::unique_ptr<VkEmulation> mVkEmu;
};

TEST_F(VkEmulationBufferTransferTest, RejectsOutOfRangeTransfers) {
    constexpr uint64_t kBufferSize = 4096;
    constexpr uint32_t kBufferHandle = 1;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(kBufferSize, kBufferHandle, /*vulkanOnly=*/true));

    std::vector<uint8_t> scratch(kBufferSize, 0xab);

    // Offset entirely past the end of the buffer.
    EXPECT_FALSE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize + 1, 1, scratch.data()));
    EXPECT_FALSE(mVkEmu->updateBufferFromBytes(kBufferHandle, kBufferSize + 1, 1, scratch.data()));

    // Offset exactly at the end, with a non-zero size.
    EXPECT_FALSE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize, 1, scratch.data()));

    // In-bounds offset, but size runs off the end.
    EXPECT_FALSE(mVkEmu->readBufferToBytes(kBufferHandle, 1, kBufferSize, scratch.data()));
    EXPECT_FALSE(mVkEmu->updateBufferFromBytes(kBufferHandle, 0, kBufferSize + 1, scratch.data()));

    // offset + size would overflow if added naively; the subtraction-based check must still reject.
    EXPECT_FALSE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize,
                                           ~static_cast<uint64_t>(0), scratch.data()));

    mVkEmu->teardownVkBuffer(kBufferHandle);
}

TEST_F(VkEmulationBufferTransferTest, AllowsInRangeTransfers) {
    constexpr uint64_t kBufferSize = 4096;
    constexpr uint32_t kBufferHandle = 2;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(kBufferSize, kBufferHandle, /*vulkanOnly=*/true));

    std::vector<uint8_t> scratch(kBufferSize, 0xcd);

    // Whole-buffer and sub-range transfers within bounds must be accepted.
    EXPECT_TRUE(mVkEmu->updateBufferFromBytes(kBufferHandle, 0, kBufferSize, scratch.data()));
    EXPECT_TRUE(mVkEmu->readBufferToBytes(kBufferHandle, 0, kBufferSize, scratch.data()));
    EXPECT_TRUE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize / 2, kBufferSize / 2,
                                          scratch.data()));

    mVkEmu->teardownVkBuffer(kBufferHandle);
}

TEST_F(VkEmulationBufferTransferTest, RoundTripsUnalignedBufferTransferSizes) {
    // Sizes that are not multiples of typical nonCoherentAtomSize (64) must not trigger
    // VUID-VkMappedMemoryRange-size-01390 during staging flush/invalidate.
    constexpr uint64_t kBufferSize = 65536;
    constexpr uint32_t kBufferHandle = 9;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(kBufferSize, kBufferHandle, /*vulkanOnly=*/true));

    for (uint64_t transferSize : {1ULL, 17ULL, 63ULL, 53400ULL}) {
        std::vector<uint8_t> src(kBufferSize, 0);
        for (uint64_t i = 0; i < transferSize; ++i) {
            src[i] = static_cast<uint8_t>((i * 31 + transferSize) & 0xff);
        }
        std::vector<uint8_t> dst(kBufferSize, 0);

        EXPECT_TRUE(mVkEmu->updateBufferFromBytes(kBufferHandle, 0, transferSize, src.data()));
        EXPECT_TRUE(mVkEmu->readBufferToBytes(kBufferHandle, 0, transferSize, dst.data()));
        EXPECT_EQ(std::memcmp(src.data(), dst.data(), transferSize), 0)
            << "Mismatch for transferSize=" << transferSize;
    }

    mVkEmu->teardownVkBuffer(kBufferHandle);
}

TEST_F(VkEmulationBufferTransferTest, TreatsZeroSizeTransfersAsNoOp) {
    constexpr uint64_t kBufferSize = 4096;
    constexpr uint32_t kBufferHandle = 8;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(kBufferSize, kBufferHandle, /*vulkanOnly=*/true));

    // Zero-size transfers at any in-range offset (including one-past-the-end) succeed as
    // no-ops. They must not reach the device: Vulkan forbids recording zero-size copies
    // (VUID-VkBufferCopy-size-01988).
    uint8_t byte = 0;
    EXPECT_TRUE(mVkEmu->readBufferToBytes(kBufferHandle, 0, 0, &byte));
    EXPECT_TRUE(mVkEmu->updateBufferFromBytes(kBufferHandle, 0, 0, &byte));
    EXPECT_TRUE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize, 0, &byte));
    EXPECT_TRUE(mVkEmu->updateBufferFromBytes(kBufferHandle, kBufferSize, 0, &byte));

    // A zero-size transfer with an out-of-range offset is still rejected.
    EXPECT_FALSE(mVkEmu->readBufferToBytes(kBufferHandle, kBufferSize + 1, 0, &byte));
    EXPECT_FALSE(mVkEmu->updateBufferFromBytes(kBufferHandle, kBufferSize + 1, 0, &byte));

    mVkEmu->teardownVkBuffer(kBufferHandle);
}

#if !defined(__ANDROID__)
TEST_F(VkEmulationBufferTransferTest, ImportExportBufferRoundTrip) {
    constexpr uint64_t kBufferSize = 4096;
    constexpr uint32_t kSrcHandle = 200;
    constexpr uint32_t kDstHandle = 201;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(kBufferSize, kSrcHandle, /*vulkanOnly=*/true,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));

    auto dupHandleOpt = mVkEmu->dupBufferExtMemoryHandle(kSrcHandle);
    if (!dupHandleOpt) {
        mVkEmu->teardownVkBuffer(kSrcHandle);
        GTEST_SKIP() << "Host Vulkan driver does not export external buffer memory handles.";
    }

    VkDeviceSize allocSize = 0;
    uint32_t memTypeIndex = 0;
    bool isDedicated = false;
    ASSERT_TRUE(
        mVkEmu->getBufferAllocationInfo(kSrcHandle, &allocSize, &memTypeIndex, &isDedicated));
    const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(memTypeIndex);

    struct stream_renderer_handle importHandle = {
        .os_handle = dupHandleOpt->handle,
        .handle_type = dupHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data importData = {};
    importData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    importData.size = static_cast<uint32_t>(allocSize);
    importData.info_vulkan.memory_index = vkInfo.memoryIndex;
    std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID, VK_UUID_SIZE);

    ASSERT_TRUE(mVkEmu->importBuffer(kDstHandle, &importHandle, &importData));

    // Re-importing over an already-present handle must fail without leaking the live buffer.
    EXPECT_FALSE(mVkEmu->importBuffer(kDstHandle, &importHandle, &importData));

    // Host-visible imported buffers must be eagerly mapped so GPA mapping succeeds when the
    // driver supports host-visible external memory types.
    if (mVkEmu->mapGpaToBufferHandle(kSrcHandle, /*gpa=*/0x200000, kBufferSize) >= 0) {
        EXPECT_GE(mVkEmu->mapGpaToBufferHandle(kDstHandle, /*gpa=*/0x100000, kBufferSize), 0);
    }

    // Verify writes to the source buffer are visible through the imported handle.
    std::vector<uint8_t> written(kBufferSize, 0x3C);
    std::vector<uint8_t> readBack(kBufferSize, 0x00);
    EXPECT_TRUE(mVkEmu->updateBufferFromBytes(kSrcHandle, 0, kBufferSize, written.data()));
    EXPECT_TRUE(mVkEmu->readBufferToBytes(kDstHandle, 0, kBufferSize, readBack.data()));
    EXPECT_EQ(written, readBack);

    mVkEmu->teardownVkBuffer(kDstHandle);
    mVkEmu->teardownVkBuffer(kSrcHandle);
}
#endif  // !defined(__ANDROID__)

TEST_F(VkEmulationBufferTransferTest, RejectsUndersizedDepthStencilColorBufferTransfers) {
    constexpr uint32_t kWidth = 8;
    constexpr uint32_t kHeight = 8;
    constexpr uint32_t kColorBufferHandle = 3;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::D32_FLOAT_S8_UINT,
                                            kColorBufferHandle, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));

    std::vector<uint8_t> full;
    ASSERT_TRUE(mVkEmu->readColorBufferToBytes(kColorBufferHandle, &full));
    ASSERT_GT(full.size(), 1u);

    std::vector<uint8_t> tooSmall(full.size() - 1, 0);

    EXPECT_FALSE(mVkEmu->readColorBufferToBytes(kColorBufferHandle, 0, 0, kWidth, kHeight,
                                                tooSmall.data(), tooSmall.size()));

    EXPECT_FALSE(mVkEmu->updateColorBufferFromBytes(kColorBufferHandle, tooSmall));

    mVkEmu->teardownVkColorBuffer(kColorBufferHandle);
}

// The packed depth/stencil formats share the plane pack/unpack machinery; iterate over
// the subset the driver supports.
constexpr GfxstreamFormat kPackedDepthStencilFormats[] = {
    GfxstreamFormat::D24_UNORM_S8_UINT,
    GfxstreamFormat::D32_FLOAT_S8_UINT,
};

TEST_F(VkEmulationBufferTransferTest, RoundTripsDepthStencilColorBufferContents) {
    constexpr uint32_t kWidth = 8;
    constexpr uint32_t kHeight = 8;

    uint32_t nextColorBufferHandle = 9;
    size_t testedFormats = 0;
    for (const GfxstreamFormat format : kPackedDepthStencilFormats) {
        SCOPED_TRACE(ToString(format));
        if (!mVkEmu->isFormatSupported(format)) {
            continue;
        }
        ++testedFormats;

        const uint32_t colorBufferHandle = nextColorBufferHandle++;
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, format, colorBufferHandle,
                                                /*vulkanOnly=*/true,
                                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                /*mipLevels=*/1));

        std::vector<uint8_t> full;
        ASSERT_TRUE(mVkEmu->readColorBufferToBytes(colorBufferHandle, &full));

        // Update packs interleaved pixels into per-aspect planes and read unpacks them
        // back; they must be exact inverses. Float depth must hold in-range [0.0, 1.0]
        // values (out-of-range is undefined; observed zeroed on RADV) that are exact
        // binary fractions so readback is bit-identical; 24-bit UNORM depth accepts any
        // bit pattern. The i * 17 + 3 byte sequence keeps adjacent bytes distinct and
        // repeats only every 256 bytes, so shifted or dropped bytes fail the comparison.
        std::vector<uint8_t> pattern(full.size());
        if (format == GfxstreamFormat::D32_FLOAT_S8_UINT) {
            // Interleaved D32S8 pixel: 4-byte float depth, then 1 stencil byte.
            ASSERT_EQ(pattern.size() % 5, 0u);
            const size_t pixelCount = pattern.size() / 5;
            for (size_t i = 0; i < pixelCount; ++i) {
                const float depth = static_cast<float>(i) / static_cast<float>(pixelCount);
                std::memcpy(&pattern[i * 5], &depth, sizeof(depth));
                pattern[i * 5 + 4] = static_cast<uint8_t>(i * 17 + 3);  // stencil byte
            }
        } else {
            // Interleaved D24S8 pixels are 4 bytes each. Whole-buffer reads return the
            // larger staging-sized buffer, whose bytes past the interleaved pixels do
            // not round-trip (they read back as zero), so leave them zero.
            const size_t pixelBytes = kWidth * kHeight * 4;
            ASSERT_LE(pixelBytes, pattern.size());
            for (size_t i = 0; i < pixelBytes; ++i) {
                pattern[i] = static_cast<uint8_t>(i * 17 + 3);
            }
        }
        ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(colorBufferHandle, pattern));

        std::vector<uint8_t> readback;
        ASSERT_TRUE(mVkEmu->readColorBufferToBytes(colorBufferHandle, &readback));
        EXPECT_EQ(readback, pattern);

        mVkEmu->teardownVkColorBuffer(colorBufferHandle);
    }

    if (testedFormats == 0) {
        GTEST_SKIP() << "No packed depth/stencil format supported by this driver";
    }
}

// Builds a global VulkanDispatch populated exclusively with the 5 global-level Vulkan
// commands allowed with a NULL VkInstance (per Vulkan 1.2+ and Khronos ICD rules, e.g.
// when libvulkan_lvp is loaded directly without the Vulkan loader in Windows
// high-integrity mode). All instance- and device-level function pointers—including
// vkDestroyInstance and vkDestroyDevice—remain nullptr on the global table.
VulkanDispatch MakeGlobalOnlyDispatch(const VulkanDispatch& fullVk) {
    VulkanDispatch globalOnlyVk = {};
    globalOnlyVk.vkCreateInstance = fullVk.vkCreateInstance;
    globalOnlyVk.vkEnumerateInstanceVersion = fullVk.vkEnumerateInstanceVersion;
    globalOnlyVk.vkEnumerateInstanceExtensionProperties =
        fullVk.vkEnumerateInstanceExtensionProperties;
    globalOnlyVk.vkEnumerateInstanceLayerProperties = fullVk.vkEnumerateInstanceLayerProperties;
    globalOnlyVk.vkGetInstanceProcAddr = fullVk.vkGetInstanceProcAddr;
    return globalOnlyVk;
}

// VkEmulation::create() must use the features chosen by the client as they are: clients (e.g. the
// emulator launcher) decide which features are needed for a host, such as VulkanAllocateHostMemory
// to keep host visible memory page aligned.
class VkEmulationFeaturesTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
            << "Failed to configure graphics test environment";
    }

    // The configuration of the virtio-gpu path: no GlDirectMem, ExternalBlob or SystemBlob.
    static gfxstream::host::FeatureSet VirtioGpuFeatures() {
        gfxstream::host::FeatureSet features;
        features.VirtioGpuNext.setEnabled(true);
        // Features that are not booleans.
        EXPECT_TRUE(
            features.processFeatureString("GuestVulkanMaxApiVersion:1.3.0", "Set by the client"));
        features.VulkanMaxSafeHeapSize.setValue(4ULL * 1024 * 1024 * 1024);
        return features;
    }

    // Compares every feature of the feature set, whatever its type, by its readable value and
    // its reason.
    static void ExpectSameFeatures(const gfxstream::host::FeatureSet& expected,
                                   const gfxstream::host::FeatureSet& actual) {
        ASSERT_FALSE(expected.map.empty());
        ASSERT_EQ(expected.map.size(), actual.map.size());
        for (const auto& [name, expectedInfo] : expected.map) {
            SCOPED_TRACE(name);
            const auto actualIt = actual.map.find(name);
            ASSERT_NE(actualIt, actual.map.end());
            EXPECT_EQ(expectedInfo->getValueReadable(), actualIt->second->getValueReadable());
            EXPECT_EQ(expectedInfo->getReason(), actualIt->second->getReason());
        }
    }
};

TEST_F(VkEmulationFeaturesTest, UsesClientFeaturesUnchanged) {
    // The virtio-gpu configuration, without and with VulkanAllocateHostMemory.
    std::vector<gfxstream::host::FeatureSet> clientFeatures;
    clientFeatures.push_back(VirtioGpuFeatures());
    ASSERT_FALSE(clientFeatures.back().VulkanAllocateHostMemory.enabled());
    clientFeatures.push_back(VirtioGpuFeatures());
    clientFeatures.back().VulkanAllocateHostMemory.setEnabled(true);

    for (const gfxstream::host::FeatureSet& features : clientFeatures) {
        SCOPED_TRACE(std::string("VulkanAllocateHostMemory ") +
                     features.VulkanAllocateHostMemory.getValueReadable());
        VulkanDispatch* vk =
            vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
        ASSERT_NE(vk, nullptr);

        std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(vk, {}, features);
        ASSERT_NE(vkEmu, nullptr);

        ExpectSameFeatures(features, vkEmu->getFeatures());
    }
}

TEST(VkEmulationDirectIcdDispatchTest, CreateAndTeardownEmulationWithGlobalOnlyDispatch) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);

    VulkanDispatch globalOnlyVk = MakeGlobalOnlyDispatch(*fullVk);
    ASSERT_EQ(globalOnlyVk.vkDestroyInstance, nullptr);
    ASSERT_EQ(globalOnlyVk.vkDestroyDevice, nullptr);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);

    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&globalOnlyVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    vkEmu.reset();
}

TEST(VkEmulationDirectIcdDispatchTest, CreateDecodeAndTeardownWithGlobalOnlyDispatch) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);

    VulkanDispatch globalOnlyVk = MakeGlobalOnlyDispatch(*fullVk);
    ASSERT_EQ(globalOnlyVk.vkDestroyInstance, nullptr);
    ASSERT_EQ(globalOnlyVk.vkDestroyDevice, nullptr);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);

    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&globalOnlyVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct ScopedDecoderStateReset {
        ~ScopedDecoderStateReset() { VkDecoderGlobalState::reset(); }
    } scopedDecoderStateReset;
    auto* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    RenderThreadInfoVk renderThreadInfo;
    gfxstream::base::BumpPool pool;
    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "DirectIcdTest",
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo instCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle, &instCi,
                                                     nullptr, &boxedInstance));
    ASSERT_NE(boxedInstance, VK_NULL_HANDLE);

    uint32_t physDevCount = 0;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                   boxedInstance, &physDevCount, nullptr));
    ASSERT_GT(physDevCount, 0u);
    std::vector<VkPhysicalDevice> physDevs(physDevCount, VK_NULL_HANDLE);
    ASSERT_EQ(VK_SUCCESS, state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle,
                                                               boxedInstance, &physDevCount,
                                                               physDevs.data()));

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    VkDeviceCreateInfo devCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    VkDevice boxedDevice = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle, physDevs[0], &devCi,
                                       nullptr, &boxedDevice));
    ASSERT_NE(boxedDevice, VK_NULL_HANDLE);

    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
}

TEST(VkEmulationDirectIcdDispatchTest, InstanceUpgradePathUsesInstanceDispatchForDestroy) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);

    // Clear vkEnumerateInstanceVersion on the global table so VkEmulation::create()
    // initially creates a Vulkan 1.0 instance, discovers 1.1+ via ivk->vkEnumerateInstanceVersion,
    // and destroys the 1.0 instance before recreating a 1.1 instance.
    VulkanDispatch globalOnlyVk = MakeGlobalOnlyDispatch(*fullVk);
    globalOnlyVk.vkEnumerateInstanceVersion = nullptr;
    ASSERT_EQ(globalOnlyVk.vkDestroyInstance, nullptr);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);

    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&globalOnlyVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    vkEmu.reset();
}

TEST(VkEmulationDirectIcdDispatchTest, InstanceUpgradeFailureDoesNotDoubleDestroyInstance) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);

    static PFN_vkCreateInstance sRealCreateInstance = nullptr;
    static PFN_vkGetInstanceProcAddr sRealGetInstanceProcAddr = nullptr;
    static PFN_vkDestroyInstance sRealDestroyInstance = nullptr;
    static int sCreateInstanceCalls = 0;
    static int sDestroyInstanceCalls = 0;

    sRealCreateInstance = fullVk->vkCreateInstance;
    sRealGetInstanceProcAddr = fullVk->vkGetInstanceProcAddr;
    sRealDestroyInstance = nullptr;
    sCreateInstanceCalls = 0;
    sDestroyInstanceCalls = 0;

    VulkanDispatch globalOnlyVk = MakeGlobalOnlyDispatch(*fullVk);
    globalOnlyVk.vkEnumerateInstanceVersion = nullptr;
    globalOnlyVk.vkCreateInstance = [](const VkInstanceCreateInfo* pCreateInfo,
                                       const VkAllocationCallbacks* pAllocator,
                                       VkInstance* pInstance) -> VkResult {
        if (++sCreateInstanceCalls == 2) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return sRealCreateInstance(pCreateInfo, pAllocator, pInstance);
    };
    globalOnlyVk.vkGetInstanceProcAddr = [](VkInstance instance,
                                            const char* pName) -> PFN_vkVoidFunction {
        PFN_vkVoidFunction fn = sRealGetInstanceProcAddr(instance, pName);
        if (instance != VK_NULL_HANDLE && fn != nullptr &&
            std::strcmp(pName, "vkDestroyInstance") == 0) {
            sRealDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(
                +[](VkInstance inst, const VkAllocationCallbacks* alloc) {
                    if (++sDestroyInstanceCalls == 1 && sRealDestroyInstance != nullptr) {
                        sRealDestroyInstance(inst, alloc);
                    }
                });
        }
        return fn;
    };

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);

    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&globalOnlyVk, {}, features);
    EXPECT_EQ(vkEmu, nullptr);
    EXPECT_EQ(sCreateInstanceCalls, 2);
    EXPECT_EQ(sDestroyInstanceCalls, 1);
}

TEST_F(VkEmulationBufferTransferTest, WaitForImportedColorBufferTimesOutAndWakesOnShutdown) {
    constexpr uint32_t kMissingHandle = 9999;
    VkDeviceSize size = 0;
    uint32_t memType = 0;
    bool dedicated = false;
    void* mapped = nullptr;

    // Missing ColorBuffer returns false after a short timeout.
    EXPECT_FALSE(mVkEmu->waitForImportedColorBufferAllocationInfo(
        kMissingHandle, &size, &memType, &dedicated, &mapped, std::chrono::milliseconds(5)));

    // Calling setShuttingDown() wakes a blocked waiter immediately well before a long timeout.
    const auto start = std::chrono::steady_clock::now();
    std::thread shutdownThread([this]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        mVkEmu->setShuttingDown();
    });
    EXPECT_FALSE(mVkEmu->waitForImportedColorBufferAllocationInfo(
        kMissingHandle, &size, &memType, &dedicated, &mapped, std::chrono::milliseconds(5000)));
    shutdownThread.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::milliseconds(1000));

    // Subsequent waits after shutdown return immediately without blocking.
    const auto postStart = std::chrono::steady_clock::now();
    EXPECT_FALSE(mVkEmu->waitForImportedColorBufferAllocationInfo(
        kMissingHandle, &size, &memType, &dedicated, &mapped, std::chrono::milliseconds(5000)));
    EXPECT_LT(std::chrono::steady_clock::now() - postStart, std::chrono::milliseconds(500));
}

#if !defined(_WIN32) && !defined(__ANDROID__)
TEST_F(VkEmulationBufferTransferTest, ImportColorBufferWakesWaiterAndRejectsDuplicateHandle) {
    constexpr uint32_t kImportedHandle = 10001;
    constexpr uint64_t kImportedSize = 4096;

    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(pipeFds), 0);
    close(pipeFds[1]);

    const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(/*memoryTypeIndex=*/0);
    struct stream_renderer_import_data importData = {};
    importData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    importData.info_3d.width = 16;
    importData.info_3d.height = 16;
    importData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
    importData.info_3d.strides[0] = 16 * 4;
    importData.info_vulkan.memory_index = vkInfo.memoryIndex;
    std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID,
                sizeof(importData.info_vulkan.device_id.device_uuid));
    std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID,
                sizeof(importData.info_vulkan.device_id.driver_uuid));
    importData.size = kImportedSize;

    struct stream_renderer_handle importHandle = {
        .os_handle = pipeFds[0],
        .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
    };

    bool importSucceeded = false;
    const auto start = std::chrono::steady_clock::now();
    std::thread importThread([this, &importHandle, &importData, &importSucceeded]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        importSucceeded = mVkEmu->importColorBuffer(kImportedHandle, &importHandle, &importData);
    });

    VkDeviceSize size = 0;
    uint32_t memType = ~0u;
    bool dedicated = true;
    void* mapped = nullptr;
    const bool found = mVkEmu->waitForImportedColorBufferAllocationInfo(
        kImportedHandle, &size, &memType, &dedicated, &mapped, std::chrono::milliseconds(5000));
    importThread.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    if (!importSucceeded) {
        close(pipeFds[0]);
    }
    ASSERT_TRUE(importSucceeded);
    EXPECT_TRUE(found);
    EXPECT_LT(elapsed, std::chrono::milliseconds(1000));
    EXPECT_EQ(size, kImportedSize);
    EXPECT_EQ(memType, vkInfo.memoryIndex);
    EXPECT_FALSE(dedicated);
    const auto importedInfo = mVkEmu->getColorBufferInfo(kImportedHandle);
    ASSERT_TRUE(importedInfo.has_value());
    const auto expectedCi = mVkEmu->generateColorBufferVkImageCreateInfo(
        VK_FORMAT_R8G8B8A8_UNORM, importData.info_3d.width, importData.info_3d.height,
        importedInfo->imageCreateInfoShallow.tiling, 1);
    ASSERT_NE(expectedCi, nullptr);
    EXPECT_EQ(importedInfo->imageCreateInfoShallow.usage, expectedCi->usage);

    // Importing an already-existing ColorBuffer handle must be rejected without taking ownership.
    int dupPipeFds[2] = {-1, -1};
    EXPECT_EQ(pipe(dupPipeFds), 0);
    if (dupPipeFds[0] >= 0) {
        close(dupPipeFds[1]);
        struct stream_renderer_handle dupHandle = {
            .os_handle = dupPipeFds[0],
            .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
        };
        EXPECT_FALSE(mVkEmu->importColorBuffer(kImportedHandle, &dupHandle, &importData));
        EXPECT_NE(fcntl(dupPipeFds[0], F_GETFD), -1);
        close(dupPipeFds[0]);
    }

    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kImportedHandle));
}

TEST_F(VkEmulationBufferTransferTest, ImportColorBufferWithVirglFormatFlag) {
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr VkDeviceSize kImportedSize = 4096;
    const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(/*memoryTypeIndex=*/0);

    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(pipeFds), 0);
    close(pipeFds[1]);

    struct stream_renderer_import_data importData = {};
    importData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO |
                       STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO |
                       STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
    importData.info_3d.width = kWidth;
    importData.info_3d.height = kHeight;
    importData.info_3d.drm_fourcc = DRM_FORMAT_INVALID;
    importData.info_vulkan.memory_index = vkInfo.memoryIndex;
    std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID,
                sizeof(importData.info_vulkan.device_id.device_uuid));
    std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID,
                sizeof(importData.info_vulkan.device_id.driver_uuid));
    importData.size = kImportedSize;

    struct stream_renderer_handle importHandle = {
        .os_handle = pipeFds[0],
        .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
    };

    // Unsupported virgl_format must be rejected cleanly without closing the handle.
    importData.virgl_format = 0xdeadbeefu;
    EXPECT_FALSE(mVkEmu->importColorBuffer(10010, &importHandle, &importData));
    EXPECT_NE(fcntl(pipeFds[0], F_GETFD), -1);

    // Valid depth/stencil virgl_format (VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT = 126, falling back to
    // VIRGL_FORMAT_Z16_UNORM = 16) must succeed with VK_IMAGE_TILING_OPTIMAL even on host-visible
    // memory types (such as Lavapipe).
    const uint32_t depthVirgl =
        mVkEmu->isFormatSupported(GfxstreamFormat::D32_FLOAT_S8_UINT) ? 126u : 16u;
    importData.virgl_format = depthVirgl;
    const bool imported = mVkEmu->importColorBuffer(10011, &importHandle, &importData);
    if (!imported) {
        close(pipeFds[0]);
    }
    ASSERT_TRUE(imported);
    const auto info = mVkEmu->getColorBufferInfo(10011);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->imageCreateInfoShallow.tiling, VK_IMAGE_TILING_OPTIMAL);
    EXPECT_EQ(info->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u);
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(10011));
}

TEST_F(VkEmulationBufferTransferTest, ImportColorBufferPreservesProbedNv12Usage) {
    constexpr uint32_t kSrcHandle = 10020;
    constexpr uint32_t kImportedHandle = 10021;
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;

    if (!mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::NV12, kSrcHandle,
                                     /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                     /*mipLevels=*/1)) {
        GTEST_SKIP() << "Host Vulkan driver does not support NV12 ColorBuffers.";
    }
    auto dupHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(kSrcHandle);
    if (!dupHandleOpt) {
        mVkEmu->teardownVkColorBuffer(kSrcHandle);
        GTEST_SKIP() << "Host Vulkan driver does not export NV12 ColorBuffer memory handles.";
    }

    VkDeviceSize allocSize = 0;
    uint32_t memTypeIndex = 0;
    bool srcDedicated = false;
    void* srcMapped = nullptr;
    ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(kSrcHandle, &allocSize, &memTypeIndex,
                                                     &srcDedicated, &srcMapped));
    const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(memTypeIndex);

    struct stream_renderer_import_data importData = {};
    importData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    importData.info_3d.width = kWidth;
    importData.info_3d.height = kHeight;
    importData.info_3d.drm_fourcc = DRM_FORMAT_NV12;
    importData.info_3d.strides[0] = kWidth;
    importData.info_vulkan.memory_index = vkInfo.memoryIndex;
    std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID,
                sizeof(importData.info_vulkan.device_id.device_uuid));
    std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID,
                sizeof(importData.info_vulkan.device_id.driver_uuid));
    importData.size = allocSize;

    struct stream_renderer_handle importHandle = {
        .os_handle = dupHandleOpt->handle,
        .handle_type = dupHandleOpt->streamHandleType,
    };
    const bool imported = mVkEmu->importColorBuffer(kImportedHandle, &importHandle, &importData);
    if (!imported) {
        (void)dupHandleOpt->toManagedDescriptor();
        mVkEmu->teardownVkColorBuffer(kSrcHandle);
        GTEST_SKIP() << "Host Vulkan driver does not support importing NV12 ColorBuffers.";
    }

    const auto importedInfo = mVkEmu->getColorBufferInfo(kImportedHandle);
    ASSERT_TRUE(importedInfo.has_value());
    const auto expectedCi = mVkEmu->generateColorBufferVkImageCreateInfo(
        VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, kWidth, kHeight,
        importedInfo->imageCreateInfoShallow.tiling, 1);
    ASSERT_NE(expectedCi, nullptr);
    EXPECT_EQ(importedInfo->imageCreateInfoShallow.usage, expectedCi->usage);
    EXPECT_EQ(importedInfo->imageCreateInfoShallow.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0u);

    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kImportedHandle));
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kSrcHandle));
}

TEST_F(VkEmulationBufferTransferTest, ImportExternalMemoryClosesDupedFdOnAllocateFailure) {
    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(pipeFds), 0);
    close(pipeFds[1]);

    static int sCapturedFd = -1;
    sCapturedFd = -1;
    VulkanDispatch mockVk = {};
    mockVk.vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* pAllocInfo,
                                 const VkAllocationCallbacks*, VkDeviceMemory*) -> VkResult {
        for (const auto* node = static_cast<const VkBaseInStructure*>(pAllocInfo->pNext);
             node != nullptr; node = node->pNext) {
            if (node->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR) {
                sCapturedFd = reinterpret_cast<const VkImportMemoryFdInfoKHR*>(node)->fd;
            }
        }
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };

    VkEmulation::ExternalMemoryInfo info = {};
    info.size = 4096;
    info.typeIndex = 0;
    info.handleInfo = ExternalHandleInfo{
        .handle = pipeFds[0],
        .streamHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_FD,
    };
    VkDeviceMemory outMem = VK_NULL_HANDLE;
    const bool ok = mVkEmu->importExternalMemory(&mockVk, VK_NULL_HANDLE, &info, nullptr, &outMem);
    EXPECT_FALSE(ok);
    if (sCapturedFd < 0) {
        close(pipeFds[0]);
        GTEST_SKIP() << "External memory mode is not FD-based on this host.";
    }
    EXPECT_NE(sCapturedFd, pipeFds[0]);
    EXPECT_EQ(fcntl(sCapturedFd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_NE(fcntl(pipeFds[0], F_GETFD), -1);
    close(pipeFds[0]);
}
#endif

struct BarrierRecordingDispatch {
    static inline PFN_vkGetInstanceProcAddr sRealGetInstanceProcAddr = nullptr;
    static inline PFN_vkGetDeviceProcAddr sRealGetDeviceProcAddr = nullptr;
    static inline PFN_vkCmdPipelineBarrier sRealCmdPipelineBarrier = nullptr;
    static inline bool sRecordBarriers = false;
    static inline std::vector<VkImageMemoryBarrier> sRecordedBarriers;

    static VulkanDispatch wrap(VulkanDispatch* fullVk) {
        sRealGetInstanceProcAddr = fullVk->vkGetInstanceProcAddr;
        sRealGetDeviceProcAddr = nullptr;
        sRealCmdPipelineBarrier = nullptr;
        sRecordBarriers = false;
        sRecordedBarriers.clear();

        VulkanDispatch wrappedVk = *fullVk;
        wrappedVk.vkGetInstanceProcAddr = [](VkInstance instance,
                                             const char* pName) -> PFN_vkVoidFunction {
            PFN_vkVoidFunction fn = sRealGetInstanceProcAddr(instance, pName);
            if (instance != VK_NULL_HANDLE && fn != nullptr &&
                std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
                sRealGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fn);
                return reinterpret_cast<PFN_vkVoidFunction>(
                    +[](VkDevice device, const char* devProcName) -> PFN_vkVoidFunction {
                        PFN_vkVoidFunction devFn = sRealGetDeviceProcAddr(device, devProcName);
                        if (devFn != nullptr &&
                            std::strcmp(devProcName, "vkCmdPipelineBarrier") == 0) {
                            sRealCmdPipelineBarrier =
                                reinterpret_cast<PFN_vkCmdPipelineBarrier>(devFn);
                            return reinterpret_cast<PFN_vkVoidFunction>(
                                +[](VkCommandBuffer cmdBuf, VkPipelineStageFlags srcStageMask,
                                    VkPipelineStageFlags dstStageMask,
                                    VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
                                    const VkMemoryBarrier* pMemoryBarriers,
                                    uint32_t bufferMemoryBarrierCount,
                                    const VkBufferMemoryBarrier* pBufferMemoryBarriers,
                                    uint32_t imageMemoryBarrierCount,
                                    const VkImageMemoryBarrier* pImageMemoryBarriers) {
                                    if (sRecordBarriers) {
                                        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
                                            sRecordedBarriers.push_back(pImageMemoryBarriers[i]);
                                        }
                                    }
                                    sRealCmdPipelineBarrier(
                                        cmdBuf, srcStageMask, dstStageMask, dependencyFlags,
                                        memoryBarrierCount, pMemoryBarriers,
                                        bufferMemoryBarrierCount, pBufferMemoryBarriers,
                                        imageMemoryBarrierCount, pImageMemoryBarriers);
                                });
                        }
                        return devFn;
                    });
            }
            return fn;
        };
        return wrappedVk;
    }
};

TEST(VkEmulationQueueOwnershipTest, ReadColorBufferToBytesPerformsExternalQueueOwnershipTransfer) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);
    VulkanDispatch wrappedVk = BarrierRecordingDispatch::wrap(fullVk);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&wrappedVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    VkDecoderGlobalState::initialize(vkEmu.get());
    struct Guard {
        std::unique_ptr<VkEmulation>& emu;
        ~Guard() {
            VkDecoderGlobalState::reset();
            emu.reset();
        }
    } guard{vkEmu};

    constexpr uint32_t kWidth = 8;
    constexpr uint32_t kHeight = 8;
    constexpr uint32_t kCbHandle = 5001;
    ASSERT_TRUE(vkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                           kCbHandle, /*vulkanOnly=*/true,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));

    std::vector<uint8_t> pattern(kWidth * kHeight * 4);
    for (size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 13 + 7) & 0xff);
    }
    ASSERT_TRUE(vkEmu->updateColorBufferFromBytes(kCbHandle, pattern));

    // When still owned by the host queue family, readback should not emit external transfers.
    BarrierRecordingDispatch::sRecordedBarriers.clear();
    BarrierRecordingDispatch::sRecordBarriers = true;
    std::vector<uint8_t> readbackHostOwned;
    ASSERT_TRUE(vkEmu->readColorBufferToBytes(kCbHandle, &readbackHostOwned));
    BarrierRecordingDispatch::sRecordBarriers = false;
    EXPECT_EQ(readbackHostOwned, pattern);
    for (const auto& b : BarrierRecordingDispatch::sRecordedBarriers) {
        EXPECT_NE(b.srcQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
        EXPECT_NE(b.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    }

    // Release ColorBuffer to VK_QUEUE_FAMILY_EXTERNAL (as ANB/swapchain import does), then
    // verify readColorBufferToBytes acquires from VK_QUEUE_FAMILY_EXTERNAL before copy and
    // releases back to VK_QUEUE_FAMILY_EXTERNAL afterward.
    vkEmu->releaseColorBufferForGuestUse(kCbHandle);

    BarrierRecordingDispatch::sRecordedBarriers.clear();
    BarrierRecordingDispatch::sRecordBarriers = true;
    std::vector<uint8_t> readbackExternalOwned;
    ASSERT_TRUE(vkEmu->readColorBufferToBytes(kCbHandle, &readbackExternalOwned));
    BarrierRecordingDispatch::sRecordBarriers = false;
    EXPECT_EQ(readbackExternalOwned, pattern);

    ASSERT_GE(BarrierRecordingDispatch::sRecordedBarriers.size(), 4u);
    const auto& acquireBarrier = BarrierRecordingDispatch::sRecordedBarriers.front();
    const auto& releaseBarrier = BarrierRecordingDispatch::sRecordedBarriers.back();
    EXPECT_EQ(acquireBarrier.srcQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_NE(acquireBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_NE(acquireBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_IGNORED);
    EXPECT_EQ(acquireBarrier.oldLayout, acquireBarrier.newLayout);

    EXPECT_EQ(releaseBarrier.srcQueueFamilyIndex, acquireBarrier.dstQueueFamilyIndex);
    EXPECT_EQ(releaseBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_EQ(releaseBarrier.oldLayout, releaseBarrier.newLayout);

    vkEmu->teardownVkColorBuffer(kCbHandle);
}

TEST(VkEmulationQueueOwnershipTest,
     ReadColorBufferPixelsScaledGpuPerformsExternalQueueOwnershipTransfer) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);
    VulkanDispatch wrappedVk = BarrierRecordingDispatch::wrap(fullVk);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&wrappedVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    vkEmu->initFeatures(VkEmulation::Features{.useVulkanComposition = true});
    ASSERT_NE(vkEmu->getCompositor(), nullptr);
    VkDecoderGlobalState::initialize(vkEmu.get());
    struct Guard {
        std::unique_ptr<VkEmulation>& emu;
        ~Guard() {
            VkDecoderGlobalState::reset();
            emu.reset();
        }
    } guard{vkEmu};

    constexpr uint32_t kSrcWidth = 8;
    constexpr uint32_t kSrcHeight = 8;
    constexpr int kDstWidth = 4;
    constexpr int kDstHeight = 4;
    constexpr uint32_t kCbHandle = 5003;
    ASSERT_TRUE(vkEmu->createVkColorBuffer(kSrcWidth, kSrcHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                           kCbHandle, /*vulkanOnly=*/true,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));

    // Fill with a uniform RGBA color so GPU downscaling produces deterministic pixels.
    std::vector<uint8_t> srcPixels(kSrcWidth * kSrcHeight * 4);
    for (size_t i = 0; i < srcPixels.size(); i += 4) {
        srcPixels[i + 0] = 0x20;
        srcPixels[i + 1] = 0x60;
        srcPixels[i + 2] = 0xa0;
        srcPixels[i + 3] = 0xff;
    }
    ASSERT_TRUE(vkEmu->updateColorBufferFromBytes(kCbHandle, srcPixels));

    const Rect dstRect = {{0, 0}, {kDstWidth, kDstHeight}};
    std::vector<uint8_t> hostOwnedOut(kDstWidth * kDstHeight * 4, 0);
    BarrierRecordingDispatch::sRecordedBarriers.clear();
    BarrierRecordingDispatch::sRecordBarriers = true;
    ASSERT_TRUE(vkEmu->readColorBufferPixelsScaled(
        kCbHandle, kDstWidth, kDstHeight, GFXSTREAM_ROTATION_0, dstRect,
        GfxstreamFormat::R8G8B8A8_UNORM, hostOwnedOut.data(), std::nullopt));
    BarrierRecordingDispatch::sRecordBarriers = false;
    for (const auto& b : BarrierRecordingDispatch::sRecordedBarriers) {
        EXPECT_NE(b.srcQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
        EXPECT_NE(b.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    }

    vkEmu->releaseColorBufferForGuestUse(kCbHandle);

    std::vector<uint8_t> externalOwnedOut(kDstWidth * kDstHeight * 4, 0);
    BarrierRecordingDispatch::sRecordedBarriers.clear();
    BarrierRecordingDispatch::sRecordBarriers = true;
    ASSERT_TRUE(vkEmu->readColorBufferPixelsScaled(
        kCbHandle, kDstWidth, kDstHeight, GFXSTREAM_ROTATION_0, dstRect,
        GfxstreamFormat::R8G8B8A8_UNORM, externalOwnedOut.data(), std::nullopt));
    BarrierRecordingDispatch::sRecordBarriers = false;

    EXPECT_EQ(externalOwnedOut, hostOwnedOut);
    ASSERT_GE(externalOwnedOut.size(), 4u);
    EXPECT_EQ(externalOwnedOut[0], 0x20);
    EXPECT_EQ(externalOwnedOut[1], 0x60);
    EXPECT_EQ(externalOwnedOut[2], 0xa0);
    EXPECT_EQ(externalOwnedOut[3], 0xff);

    ASSERT_GE(BarrierRecordingDispatch::sRecordedBarriers.size(), 2u);
    const auto& acquireBarrier = BarrierRecordingDispatch::sRecordedBarriers.front();
    const auto& releaseBarrier = BarrierRecordingDispatch::sRecordedBarriers.back();
    EXPECT_EQ(acquireBarrier.srcQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_NE(acquireBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_NE(acquireBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_IGNORED);
    EXPECT_EQ(acquireBarrier.oldLayout, acquireBarrier.newLayout);

    EXPECT_EQ(releaseBarrier.srcQueueFamilyIndex, acquireBarrier.dstQueueFamilyIndex);
    EXPECT_EQ(releaseBarrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_EQ(releaseBarrier.oldLayout, releaseBarrier.newLayout);
    EXPECT_EQ(releaseBarrier.image, acquireBarrier.image);

    vkEmu->teardownVkColorBuffer(kCbHandle);
}

TEST_F(VkEmulationBufferTransferTest, HeadlessDisplayVkReleasesComposedTargetToExternalQueue) {
    mVkEmu->initFeatures(VkEmulation::Features{
        .useVulkanComposition = true,
        .useVulkanNativeSwapchain = true,
    });
    ASSERT_NE(mVkEmu->getDisplay(), nullptr);

    constexpr uint32_t kCbHandle = 5002;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                            /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));

    // With DisplayVk present but no bound surface (headless / useSubWindow=false), composing
    // into a target must still release the image back to VK_QUEUE_FAMILY_EXTERNAL.
    auto compInfo =
        mVkEmu->prepareColorBufferForComposition(kCbHandle, /*colorBufferIsTarget=*/true);
    ASSERT_NE(compInfo, nullptr);
    EXPECT_EQ(compInfo->postBorrowQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);

    // prepareColorBufferForDisplay must report the image's actual tracked queue family
    // (VK_QUEUE_FAMILY_EXTERNAL here) rather than hardcoding mQueueFamilyIndex.
    auto displayInfo = mVkEmu->prepareColorBufferForDisplay(kCbHandle);
    ASSERT_NE(displayInfo, nullptr);
    EXPECT_EQ(displayInfo->preBorrowQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    EXPECT_EQ(displayInfo->postBorrowQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);

    mVkEmu->teardownVkColorBuffer(kCbHandle);
}

TEST(VkEmulationInternalFenceWaitTest, RetriesTransientTimeoutsAndSucceedsWithoutQueueWaitIdle) {
    struct State {
        uint32_t waitCalls = 0;
        uint32_t queueWaitIdleCalls = 0;
        std::vector<uint64_t> timeouts;
    };
    static State* sState = nullptr;
    State state;
    sState = &state;

    VulkanDispatch vk = {};
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32,
                            uint64_t timeout) -> VkResult {
        sState->timeouts.push_back(timeout);
        if (++sState->waitCalls <= 2u) {
            return VK_TIMEOUT;
        }
        return VK_SUCCESS;
    };
    vk.vkQueueWaitIdle = [](VkQueue) -> VkResult {
        ++sState->queueWaitIdleCalls;
        return VK_SUCCESS;
    };

    const VkResult res = VkEmulation::waitForInternalFence(
        &vk, reinterpret_cast<VkDevice>(0x1), reinterpret_cast<VkFence>(0x2),
        "releaseColorBufferForGuestUse", /*resourceHandle=*/77,
        /*initialTimeoutNs=*/1'000'000ULL, /*retryTimeoutNs=*/2'000'000ULL, /*maxRetries=*/3u);
    sState = nullptr;

    EXPECT_EQ(res, VK_SUCCESS);
    EXPECT_EQ(state.waitCalls, 3u);
    EXPECT_EQ(state.queueWaitIdleCalls, 0u);
    ASSERT_EQ(state.timeouts.size(), 3u);
    EXPECT_EQ(state.timeouts[0], 1'000'000ULL);
    EXPECT_EQ(state.timeouts[1], 2'000'000ULL);
    EXPECT_EQ(state.timeouts[2], 2'000'000ULL);
}

TEST(VkEmulationInternalFenceWaitTest, PersistentTimeoutFailsWithoutCallingQueueWaitIdle) {
    struct State {
        uint32_t waitCalls = 0;
        uint32_t queueWaitIdleCalls = 0;
    };
    static State* sState = nullptr;
    State state;
    sState = &state;

    VulkanDispatch vk = {};
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        ++sState->waitCalls;
        return VK_TIMEOUT;
    };
    vk.vkQueueWaitIdle = [](VkQueue) -> VkResult {
        ++sState->queueWaitIdleCalls;
        return VK_SUCCESS;
    };

    const VkResult res = VkEmulation::waitForInternalFence(
        &vk, reinterpret_cast<VkDevice>(0x1), reinterpret_cast<VkFence>(0x2),
        "readColorBufferToBytesLocked", /*resourceHandle=*/88,
        /*initialTimeoutNs=*/1'000'000ULL, /*retryTimeoutNs=*/2'000'000ULL, /*maxRetries=*/3u);
    sState = nullptr;

    EXPECT_EQ(res, VK_TIMEOUT);
    EXPECT_EQ(state.waitCalls, 4u);
    EXPECT_EQ(state.queueWaitIdleCalls, 0u);
}

TEST(VkEmulationInternalFenceWaitTest, StopsImmediatelyOnDeviceLostWithoutCallingQueueWaitIdle) {
    struct State {
        uint32_t waitCalls = 0;
        uint32_t queueWaitIdleCalls = 0;
    };
    static State* sState = nullptr;
    State state;
    sState = &state;

    VulkanDispatch vk = {};
    vk.vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
        if (++sState->waitCalls == 1u) {
            return VK_TIMEOUT;
        }
        return VK_ERROR_DEVICE_LOST;
    };
    vk.vkQueueWaitIdle = [](VkQueue) -> VkResult {
        ++sState->queueWaitIdleCalls;
        return VK_SUCCESS;
    };

    const VkResult res = VkEmulation::waitForInternalFence(
        &vk, reinterpret_cast<VkDevice>(0x1), reinterpret_cast<VkFence>(0x2),
        "releaseColorBufferForGuestUse", /*resourceHandle=*/99,
        /*initialTimeoutNs=*/1'000'000ULL, /*retryTimeoutNs=*/2'000'000ULL, /*maxRetries=*/3u);
    sState = nullptr;

    EXPECT_EQ(res, VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(state.waitCalls, 2u);
    EXPECT_EQ(state.queueWaitIdleCalls, 0u);
}

TEST(VkEmulationInternalFenceWaitTest, ReleaseAndReadbackRecoverFromTransientTimeouts) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);

    static PFN_vkGetInstanceProcAddr sRealGetInstanceProcAddr = nullptr;
    static PFN_vkGetDeviceProcAddr sRealGetDeviceProcAddr = nullptr;
    static PFN_vkWaitForFences sRealWaitForFences = nullptr;
    static PFN_vkQueueWaitIdle sRealQueueWaitIdle = nullptr;
    static uint32_t sInjectedTimeoutsRemaining = 0;
    static uint32_t sWaitCalls = 0;
    static uint32_t sQueueWaitIdleCalls = 0;

    sRealGetInstanceProcAddr = fullVk->vkGetInstanceProcAddr;
    sRealGetDeviceProcAddr = nullptr;
    sRealWaitForFences = nullptr;
    sRealQueueWaitIdle = nullptr;
    sInjectedTimeoutsRemaining = 0;
    sWaitCalls = 0;
    sQueueWaitIdleCalls = 0;

    VulkanDispatch wrappedVk = *fullVk;
    wrappedVk.vkGetInstanceProcAddr = [](VkInstance instance,
                                         const char* pName) -> PFN_vkVoidFunction {
        PFN_vkVoidFunction fn = sRealGetInstanceProcAddr(instance, pName);
        if (instance != VK_NULL_HANDLE && fn != nullptr &&
            std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
            sRealGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(
                +[](VkDevice device, const char* devProcName) -> PFN_vkVoidFunction {
                    PFN_vkVoidFunction devFn = sRealGetDeviceProcAddr(device, devProcName);
                    if (devFn != nullptr && std::strcmp(devProcName, "vkWaitForFences") == 0) {
                        sRealWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(devFn);
                        return reinterpret_cast<PFN_vkVoidFunction>(
                            +[](VkDevice dev, uint32_t fenceCount, const VkFence* pFences,
                                VkBool32 waitAll, uint64_t timeout) -> VkResult {
                                ++sWaitCalls;
                                if (sInjectedTimeoutsRemaining > 0) {
                                    --sInjectedTimeoutsRemaining;
                                    return VK_TIMEOUT;
                                }
                                return sRealWaitForFences(dev, fenceCount, pFences, waitAll,
                                                          timeout);
                            });
                    }
                    if (devFn != nullptr && std::strcmp(devProcName, "vkQueueWaitIdle") == 0) {
                        sRealQueueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(devFn);
                        return reinterpret_cast<PFN_vkVoidFunction>(+[](VkQueue queue) -> VkResult {
                            ++sQueueWaitIdleCalls;
                            return sRealQueueWaitIdle(queue);
                        });
                    }
                    return devFn;
                });
        }
        return fn;
    };

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&wrappedVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    VkDecoderGlobalState::initialize(vkEmu.get());
    struct Guard {
        std::unique_ptr<VkEmulation>& emu;
        ~Guard() {
            VkDecoderGlobalState::reset();
            emu.reset();
        }
    } guard{vkEmu};

    constexpr uint32_t kCbHandle = 5004;
    ASSERT_TRUE(vkEmu->createVkColorBuffer(8, 8, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                                           /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                           /*mipLevels=*/1));
    std::vector<uint8_t> pattern(8 * 8 * 4, 0x5a);
    ASSERT_TRUE(vkEmu->updateColorBufferFromBytes(kCbHandle, pattern));

    // Inject two transient VK_TIMEOUTs during releaseColorBufferForGuestUse().
    sWaitCalls = 0;
    sQueueWaitIdleCalls = 0;
    sInjectedTimeoutsRemaining = 2;
    vkEmu->releaseColorBufferForGuestUse(kCbHandle);
    EXPECT_EQ(sWaitCalls, 3u);
    EXPECT_EQ(sQueueWaitIdleCalls, 0u);

    // Inject two transient VK_TIMEOUTs during readColorBufferToBytes().
    sWaitCalls = 0;
    sQueueWaitIdleCalls = 0;
    sInjectedTimeoutsRemaining = 2;
    std::vector<uint8_t> readback;
    ASSERT_TRUE(vkEmu->readColorBufferToBytes(kCbHandle, &readback));
    EXPECT_EQ(readback, pattern);
    EXPECT_EQ(sWaitCalls, 3u);
    EXPECT_EQ(sQueueWaitIdleCalls, 0u);

    vkEmu->teardownVkColorBuffer(kCbHandle);
}

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
