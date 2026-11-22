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

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "gfxstream/BumpPool.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/features.h"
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

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
