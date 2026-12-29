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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if !defined(_WIN32) && !defined(__ANDROID__)
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "gfxstream/BumpPool.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/GfxApiLogger.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "vulkan/render_thread_info_vk.h"
#include "vulkan/vk_decoder_context.h"
#include "vulkan/vk_decoder_global_state.h"
#include "vulkan/vk_snapshot_handles.h"
#include "vulkan/vulkan_boxed_handles.h"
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
TEST_F(VkEmulationBufferTransferTest, ImportBufferAndColorBufferValidation) {
    struct stream_renderer_handle dummyHandle = {
        .os_handle = -1,
        .handle_type = STREAM_HANDLE_TYPE_MEM_OPAQUE_FD,
    };
    struct stream_renderer_import_data dummyData = {
        .flags = 0,
        .size = 4096,
    };

    // Reject null arguments.
    EXPECT_FALSE(mVkEmu->importBuffer(100, nullptr, &dummyData));
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, nullptr));
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, nullptr, &dummyData));
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, nullptr));

    // Reject missing required metadata flags.
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, &dummyData));

    dummyData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO;
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, &dummyData));

    // Reject unsupported handle_type / sentinel os_handle.
    dummyData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    dummyHandle.handle_type = 0xdeadbeef;
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));

    // A sentinel os_handle is rejected for every external handle type, whichever one the host's
    // external memory mode accepts.
    dummyHandle.os_handle = -1;
    for (const uint32_t handleType :
         {STREAM_HANDLE_TYPE_MEM_OPAQUE_FD, STREAM_HANDLE_TYPE_MEM_DMABUF,
          STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32}) {
        dummyHandle.handle_type = handleType;
        EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));
        EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, &dummyData));
    }

    // Exercise STREAM_HANDLE_TYPE_MEM_DMABUF validation with a non-negative fd as well:
    // on Windows or hosts without VK_EXT_external_memory_dma_buf, validateImportHandle()
    // rejects it immediately; on DMA_BUF-capable POSIX hosts, it passes handle validation
    // and is rejected on the mismatched device/driver UUIDs below.
    dummyHandle.handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF;
    dummyHandle.os_handle = 12345;
    dummyData.size = 4096;
    std::memset(dummyData.info_vulkan.device_id.device_uuid, 0xA5, VK_UUID_SIZE);
    std::memset(dummyData.info_vulkan.device_id.driver_uuid, 0x5A, VK_UUID_SIZE);
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));
    dummyData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, &dummyData));
    dummyData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;

    // Probe the host's supported external buffer handle type without platform #ifdefs so the
    // metadata checks below pass validateImportHandle() and exercise
    // validateImportedVulkanMetadataLocked().
    constexpr uint32_t kProbeBuffer = 102;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(4096, kProbeBuffer, /*vulkanOnly=*/true));
    auto probeHandleOpt = mVkEmu->dupBufferExtMemoryHandle(kProbeBuffer);
    mVkEmu->teardownVkBuffer(kProbeBuffer);
    if (!probeHandleOpt) {
        GTEST_SKIP() << "Host Vulkan driver does not export external buffer memory handles.";
    }
    const uint32_t supportedHandleType = probeHandleOpt->streamHandleType;
    (void)probeHandleOpt->toManagedDescriptor();

    // Reject zero size and mismatched Vulkan device/driver UUIDs.
    dummyHandle.handle_type = supportedHandleType;
    dummyHandle.os_handle = 12345;
    dummyData.size = 0;
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));

    dummyData.size = 4096;
    std::memset(dummyData.info_vulkan.device_id.device_uuid, 0xA5, VK_UUID_SIZE);
    std::memset(dummyData.info_vulkan.device_id.driver_uuid, 0x5A, VK_UUID_SIZE);
    EXPECT_FALSE(mVkEmu->importBuffer(100, &dummyHandle, &dummyData));

    dummyData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    EXPECT_FALSE(mVkEmu->importColorBuffer(101, &dummyHandle, &dummyData));

    // Exercise out-of-range memory_index and undersized backing validation with valid device/driver
    // UUIDs so validateImportedVulkanMetadataLocked() passes the UUID check and reaches the
    // memory_index / memoryTypeBits / memReqs.size guards.
    constexpr uint32_t kValidSrcBuf = 103;
    constexpr uint32_t kValidSrcCb = 104;
    ASSERT_TRUE(mVkEmu->setupVkBuffer(4096, kValidSrcBuf, /*vulkanOnly=*/true));
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::R8G8B8A8_UNORM, kValidSrcCb,
                                            /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    auto bufHandleOpt = mVkEmu->dupBufferExtMemoryHandle(kValidSrcBuf);
    auto cbHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(kValidSrcCb);
    ASSERT_TRUE(bufHandleOpt.has_value());
    ASSERT_TRUE(cbHandleOpt.has_value());

    VkDeviceSize bufAllocSize = 0;
    uint32_t bufMemTypeIndex = 0;
    ASSERT_TRUE(
        mVkEmu->getBufferAllocationInfo(kValidSrcBuf, &bufAllocSize, &bufMemTypeIndex, nullptr));
    const VulkanInfo bufVkInfo = mVkEmu->getVulkanInfo(bufMemTypeIndex);

    VkDeviceSize cbAllocSize = 0;
    uint32_t cbMemTypeIndex = 0;
    ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(kValidSrcCb, &cbAllocSize, &cbMemTypeIndex,
                                                     nullptr, nullptr));
    const VulkanInfo cbVkInfo = mVkEmu->getVulkanInfo(cbMemTypeIndex);

    struct stream_renderer_handle validBufHandle = {
        .os_handle = bufHandleOpt->handle,
        .handle_type = bufHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data validBufData = {};
    validBufData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    validBufData.size = static_cast<uint32_t>(bufAllocSize);
    std::memcpy(validBufData.info_vulkan.device_id.device_uuid, bufVkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(validBufData.info_vulkan.device_id.driver_uuid, bufVkInfo.driverUUID, VK_UUID_SIZE);

    // Out-of-range memory_index must be rejected for both Buffer and ColorBuffer.
    validBufData.info_vulkan.memory_index = VK_MAX_MEMORY_TYPES;
    EXPECT_FALSE(mVkEmu->importBuffer(105, &validBufHandle, &validBufData));

    struct stream_renderer_handle validCbHandle = {
        .os_handle = cbHandleOpt->handle,
        .handle_type = cbHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data validCbData = {};
    validCbData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    validCbData.size = static_cast<uint32_t>(cbAllocSize);
    validCbData.info_3d.width = 16;
    validCbData.info_3d.height = 16;
    validCbData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
    std::memcpy(validCbData.info_vulkan.device_id.device_uuid, cbVkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(validCbData.info_vulkan.device_id.driver_uuid, cbVkInfo.driverUUID, VK_UUID_SIZE);
    validCbData.info_vulkan.memory_index = VK_MAX_MEMORY_TYPES;
    EXPECT_FALSE(mVkEmu->importColorBuffer(106, &validCbHandle, &validCbData));

    // Undersized ColorBuffer backing (importData.size < imageMemReqs.size) must be rejected.
    validCbData.info_vulkan.memory_index = cbVkInfo.memoryIndex;
    validCbData.size = 1;
    EXPECT_FALSE(mVkEmu->importColorBuffer(108, &validCbHandle, &validCbData));

    // Oversized ColorBuffer dimensions exceeding driver limits must be rejected before
    // vkCreateImage().
    validCbData.size = static_cast<uint32_t>(cbAllocSize);
    validCbData.info_3d.width = std::numeric_limits<uint32_t>::max();
    validCbData.info_3d.height = 16;
    EXPECT_FALSE(mVkEmu->importColorBuffer(109, &validCbHandle, &validCbData));
    validCbData.info_3d.width = 16;
    validCbData.info_3d.height = std::numeric_limits<uint32_t>::max();
    EXPECT_FALSE(mVkEmu->importColorBuffer(110, &validCbHandle, &validCbData));

    // Release duplicated handles that were never adopted by a successful import.
    (void)bufHandleOpt->toManagedDescriptor();
    (void)cbHandleOpt->toManagedDescriptor();
    mVkEmu->teardownVkColorBuffer(kValidSrcCb);
    mVkEmu->teardownVkBuffer(kValidSrcBuf);
}

TEST_F(VkEmulationBufferTransferTest, ImportRejectsUndersizedAndIncompatibleMemoryTypeBits) {
    // Intercept device memory-requirement queries on a real VkEmulation so both
    // memReqs.size > importSize and incompatible memoryTypeBits are deterministically
    // exercised for Buffer and ColorBuffer even on single-memory-type drivers (Lavapipe).
    enum class MemReqFault {
        kNone,
        kInflateSize,
        kClearMemoryTypeBits,
        kForceDedicatedOnly,
        kRequireDedicatedSmallerSize,
        kPreferDedicatedSmallerSize,
    };
    struct InterceptState {
        PFN_vkGetInstanceProcAddr realGetInstanceProcAddr = nullptr;
        PFN_vkGetDeviceProcAddr realGetDeviceProcAddr = nullptr;
        PFN_vkGetBufferMemoryRequirements realGetBufReqs = nullptr;
        PFN_vkGetBufferMemoryRequirements2 realGetBufReqs2Core = nullptr;
        PFN_vkGetBufferMemoryRequirements2KHR realGetBufReqs2 = nullptr;
        PFN_vkGetImageMemoryRequirements realGetImgReqs = nullptr;
        PFN_vkGetImageMemoryRequirements2 realGetImgReqs2Core = nullptr;
        PFN_vkGetImageMemoryRequirements2KHR realGetImgReqs2 = nullptr;
        PFN_vkCreateBuffer realCreateBuffer = nullptr;
        PFN_vkAllocateMemory realAllocateMemory = nullptr;
        MemReqFault fault = MemReqFault::kNone;
        bool sawDedicatedAllocateInfo = false;
        VkBufferUsageFlags lastBufferUsage = 0;
    };
    static InterceptState sState;
    sState = {};

    VulkanDispatch* fullVk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(fullVk, nullptr);
    sState.realGetInstanceProcAddr = fullVk->vkGetInstanceProcAddr;

    auto applyFault = [](VkMemoryRequirements* reqs, void* pNext) {
        if (sState.fault == MemReqFault::kInflateSize) {
            reqs->size += 4096;
        } else if (sState.fault == MemReqFault::kClearMemoryTypeBits) {
            reqs->memoryTypeBits = 0;
        } else if (sState.fault == MemReqFault::kForceDedicatedOnly) {
            for (auto* next = static_cast<VkBaseOutStructure*>(pNext); next != nullptr;
                 next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) {
                    auto* ded = reinterpret_cast<VkMemoryDedicatedRequirements*>(next);
                    ded->requiresDedicatedAllocation = VK_TRUE;
                    ded->prefersDedicatedAllocation = VK_TRUE;
                }
            }
        } else if (sState.fault == MemReqFault::kRequireDedicatedSmallerSize ||
                   sState.fault == MemReqFault::kPreferDedicatedSmallerSize) {
            if (reqs->size > 64) {
                reqs->size -= 64;
            }
            for (auto* next = static_cast<VkBaseOutStructure*>(pNext); next != nullptr;
                 next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) {
                    auto* ded = reinterpret_cast<VkMemoryDedicatedRequirements*>(next);
                    if (sState.fault == MemReqFault::kRequireDedicatedSmallerSize) {
                        ded->requiresDedicatedAllocation = VK_TRUE;
                        ded->prefersDedicatedAllocation = VK_TRUE;
                    } else {
                        ded->requiresDedicatedAllocation = VK_FALSE;
                        ded->prefersDedicatedAllocation = VK_TRUE;
                    }
                }
            }
        }
    };
    static void (*sApplyFault)(VkMemoryRequirements*, void*) = applyFault;

    static PFN_vkGetBufferMemoryRequirements sFakeGetBufReqs = [](VkDevice dev, VkBuffer buf,
                                                                  VkMemoryRequirements* reqs) {
        sState.realGetBufReqs(dev, buf, reqs);
        sApplyFault(reqs, nullptr);
    };
    static PFN_vkGetBufferMemoryRequirements2 sFakeGetBufReqs2Core =
        [](VkDevice dev, const VkBufferMemoryRequirementsInfo2* info, VkMemoryRequirements2* reqs) {
            sState.realGetBufReqs2Core(dev, info, reqs);
            sApplyFault(&reqs->memoryRequirements, reqs->pNext);
        };
    static PFN_vkGetBufferMemoryRequirements2KHR sFakeGetBufReqs2 =
        [](VkDevice dev, const VkBufferMemoryRequirementsInfo2* info, VkMemoryRequirements2* reqs) {
            sState.realGetBufReqs2(dev, info, reqs);
            sApplyFault(&reqs->memoryRequirements, reqs->pNext);
        };
    static PFN_vkGetImageMemoryRequirements sFakeGetImgReqs = [](VkDevice dev, VkImage img,
                                                                 VkMemoryRequirements* reqs) {
        sState.realGetImgReqs(dev, img, reqs);
        sApplyFault(reqs, nullptr);
    };
    static PFN_vkGetImageMemoryRequirements2 sFakeGetImgReqs2Core =
        [](VkDevice dev, const VkImageMemoryRequirementsInfo2* info, VkMemoryRequirements2* reqs) {
            sState.realGetImgReqs2Core(dev, info, reqs);
            sApplyFault(&reqs->memoryRequirements, reqs->pNext);
        };
    static PFN_vkGetImageMemoryRequirements2KHR sFakeGetImgReqs2 =
        [](VkDevice dev, const VkImageMemoryRequirementsInfo2* info, VkMemoryRequirements2* reqs) {
            sState.realGetImgReqs2(dev, info, reqs);
            sApplyFault(&reqs->memoryRequirements, reqs->pNext);
        };
    static PFN_vkCreateBuffer sFakeCreateBuffer = [](VkDevice dev, const VkBufferCreateInfo* info,
                                                     const VkAllocationCallbacks* alloc,
                                                     VkBuffer* buffer) -> VkResult {
        if (info) {
            sState.lastBufferUsage = info->usage;
        }
        return sState.realCreateBuffer(dev, info, alloc, buffer);
    };
    static PFN_vkAllocateMemory sFakeAllocateMemory =
        [](VkDevice dev, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* alloc,
           VkDeviceMemory* mem) -> VkResult {
        for (auto* next = static_cast<const VkBaseInStructure*>(info->pNext); next != nullptr;
             next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
                sState.sawDedicatedAllocateInfo = true;
            }
        }
        return sState.realAllocateMemory(dev, info, alloc, mem);
    };
    static PFN_vkGetDeviceProcAddr sFakeGetDeviceProcAddr =
        [](VkDevice dev, const char* name) -> PFN_vkVoidFunction {
        PFN_vkVoidFunction fn = sState.realGetDeviceProcAddr(dev, name);
        if (!fn || !name) return fn;
        if (std::strcmp(name, "vkGetBufferMemoryRequirements") == 0) {
            sState.realGetBufReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetBufReqs);
        }
        if (std::strcmp(name, "vkGetBufferMemoryRequirements2") == 0) {
            sState.realGetBufReqs2Core = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetBufReqs2Core);
        }
        if (std::strcmp(name, "vkGetBufferMemoryRequirements2KHR") == 0) {
            sState.realGetBufReqs2 = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2KHR>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetBufReqs2);
        }
        if (std::strcmp(name, "vkGetImageMemoryRequirements") == 0) {
            sState.realGetImgReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetImgReqs);
        }
        if (std::strcmp(name, "vkGetImageMemoryRequirements2") == 0) {
            sState.realGetImgReqs2Core = reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetImgReqs2Core);
        }
        if (std::strcmp(name, "vkGetImageMemoryRequirements2KHR") == 0) {
            sState.realGetImgReqs2 = reinterpret_cast<PFN_vkGetImageMemoryRequirements2KHR>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetImgReqs2);
        }
        if (std::strcmp(name, "vkCreateBuffer") == 0) {
            sState.realCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeCreateBuffer);
        }
        if (std::strcmp(name, "vkAllocateMemory") == 0) {
            sState.realAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeAllocateMemory);
        }
        return fn;
    };

    VulkanDispatch wrappedVk = *fullVk;
    wrappedVk.vkGetInstanceProcAddr = [](VkInstance inst, const char* name) -> PFN_vkVoidFunction {
        PFN_vkVoidFunction fn = sState.realGetInstanceProcAddr(inst, name);
        if (inst != VK_NULL_HANDLE && fn && name && std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
            sState.realGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fn);
            return reinterpret_cast<PFN_vkVoidFunction>(sFakeGetDeviceProcAddr);
        }
        return fn;
    };

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(&wrappedVk, {}, features);
    ASSERT_NE(vkEmu, nullptr);

    constexpr uint32_t kSrcBuf = 300;
    constexpr uint32_t kSrcCb = 301;
    ASSERT_TRUE(vkEmu->setupVkBuffer(4096, kSrcBuf, /*vulkanOnly=*/true));
    ASSERT_TRUE(vkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::R8G8B8A8_UNORM, kSrcCb,
                                           /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                           /*mipLevels=*/1));
    auto bufHandleOpt = vkEmu->dupBufferExtMemoryHandle(kSrcBuf);
    auto cbHandleOpt = vkEmu->dupColorBufferExtMemoryHandle(kSrcCb);
    if (!bufHandleOpt || !cbHandleOpt) {
        if (bufHandleOpt) (void)bufHandleOpt->toManagedDescriptor();
        if (cbHandleOpt) (void)cbHandleOpt->toManagedDescriptor();
        vkEmu->teardownVkColorBuffer(kSrcCb);
        vkEmu->teardownVkBuffer(kSrcBuf);
        GTEST_SKIP() << "Host Vulkan driver does not export external memory handles.";
    }

    VkDeviceSize bufAllocSize = 0;
    uint32_t bufMemType = 0;
    ASSERT_TRUE(vkEmu->getBufferAllocationInfo(kSrcBuf, &bufAllocSize, &bufMemType, nullptr));
    const VulkanInfo bufVkInfo = vkEmu->getVulkanInfo(bufMemType);

    VkDeviceSize cbAllocSize = 0;
    uint32_t cbMemType = 0;
    ASSERT_TRUE(
        vkEmu->getColorBufferAllocationInfo(kSrcCb, &cbAllocSize, &cbMemType, nullptr, nullptr));
    const VulkanInfo cbVkInfo = vkEmu->getVulkanInfo(cbMemType);

    struct stream_renderer_handle bufHandle = {
        .os_handle = bufHandleOpt->handle,
        .handle_type = bufHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data bufData = {};
    bufData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    bufData.size = static_cast<uint32_t>(bufAllocSize);
    bufData.info_vulkan.memory_index = bufVkInfo.memoryIndex;
    std::memcpy(bufData.info_vulkan.device_id.device_uuid, bufVkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(bufData.info_vulkan.device_id.driver_uuid, bufVkInfo.driverUUID, VK_UUID_SIZE);

    struct stream_renderer_handle cbHandle = {
        .os_handle = cbHandleOpt->handle,
        .handle_type = cbHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data cbData = {};
    cbData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    cbData.size = static_cast<uint32_t>(cbAllocSize);
    cbData.info_3d.width = 16;
    cbData.info_3d.height = 16;
    cbData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
    cbData.info_vulkan.memory_index = cbVkInfo.memoryIndex;
    std::memcpy(cbData.info_vulkan.device_id.device_uuid, cbVkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(cbData.info_vulkan.device_id.driver_uuid, cbVkInfo.driverUUID, VK_UUID_SIZE);

    // memReqs.size > importSize must be rejected for both Buffer and ColorBuffer.
    sState.fault = MemReqFault::kInflateSize;
    EXPECT_FALSE(vkEmu->importBuffer(302, &bufHandle, &bufData));
    EXPECT_FALSE(vkEmu->importColorBuffer(303, &cbHandle, &cbData));

    // Incompatible memoryTypeBits must be rejected for both Buffer and ColorBuffer.
    sState.fault = MemReqFault::kClearMemoryTypeBits;
    EXPECT_FALSE(vkEmu->importBuffer(304, &bufHandle, &bufData));
    EXPECT_FALSE(vkEmu->importColorBuffer(305, &cbHandle, &cbData));

    // Dedicated allocation VUIDs (02965 / 02964 / 01879 / 01878): for non-AHB/QNX allocations,
    // allocationSize >= memReqs.size is valid when chaining VkMemoryDedicatedAllocateInfo, so
    // padded/page-rounded dedicated external imports with importSize > memReqs.size must succeed
    // and chain VkMemoryDedicatedAllocateInfo for both requiresDedicated and prefersDedicated.
    // Create dedicated source resources specifically for this subcase so importing with
    // VkMemoryDedicatedAllocateInfo matches the exported dedicated memory (01879 / 01878).
    if (sState.realGetBufReqs2 != nullptr && sState.realGetImgReqs2 != nullptr) {
        constexpr uint32_t kDedicatedSrcBuf = 309;
        constexpr uint32_t kDedicatedSrcCb = 310;
        sState.fault = MemReqFault::kForceDedicatedOnly;
        sState.lastBufferUsage = 0;
        ASSERT_TRUE(vkEmu->setupVkBuffer(4096, kDedicatedSrcBuf, /*vulkanOnly=*/true));
        const VkBufferUsageFlags exportedBufUsage = sState.lastBufferUsage;
        EXPECT_NE(exportedBufUsage, 0u);
        ASSERT_TRUE(vkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::R8G8B8A8_UNORM,
                                               kDedicatedSrcCb, /*vulkanOnly=*/true,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                               /*mipLevels=*/1));
        sState.fault = MemReqFault::kNone;

        VkDeviceSize dedBufAllocSize = 0;
        uint32_t dedBufMemType = 0;
        bool dedBufDedicated = false;
        ASSERT_TRUE(vkEmu->getBufferAllocationInfo(kDedicatedSrcBuf, &dedBufAllocSize,
                                                   &dedBufMemType, &dedBufDedicated));
        EXPECT_TRUE(dedBufDedicated);
        const VulkanInfo dedBufVkInfo = vkEmu->getVulkanInfo(dedBufMemType);
        struct stream_renderer_import_data dedBufData = bufData;
        dedBufData.size = static_cast<uint32_t>(dedBufAllocSize);
        dedBufData.info_vulkan.memory_index = dedBufVkInfo.memoryIndex;

        VkDeviceSize dedCbAllocSize = 0;
        uint32_t dedCbMemType = 0;
        bool dedCbDedicated = false;
        ASSERT_TRUE(vkEmu->getColorBufferAllocationInfo(kDedicatedSrcCb, &dedCbAllocSize,
                                                        &dedCbMemType, &dedCbDedicated, nullptr));
        EXPECT_TRUE(dedCbDedicated);
        const VulkanInfo dedCbVkInfo = vkEmu->getVulkanInfo(dedCbMemType);
        struct stream_renderer_import_data dedCbData = cbData;
        dedCbData.size = static_cast<uint32_t>(dedCbAllocSize);
        dedCbData.info_vulkan.memory_index = dedCbVkInfo.memoryIndex;

        auto bufReqHandleOpt = vkEmu->dupBufferExtMemoryHandle(kDedicatedSrcBuf);
        ASSERT_TRUE(bufReqHandleOpt.has_value());
        struct stream_renderer_handle bufReqHandle = {
            .os_handle = bufReqHandleOpt->handle,
            .handle_type = bufReqHandleOpt->streamHandleType,
        };
        sState.sawDedicatedAllocateInfo = false;
        sState.lastBufferUsage = 0;
        sState.fault = MemReqFault::kRequireDedicatedSmallerSize;
        const bool bufImported = vkEmu->importBuffer(306, &bufReqHandle, &dedBufData);
        if (!bufImported) {
            (void)bufReqHandleOpt->toManagedDescriptor();
        }
        EXPECT_TRUE(bufImported);
        EXPECT_TRUE(sState.sawDedicatedAllocateInfo);
        EXPECT_EQ(sState.lastBufferUsage, exportedBufUsage);
        if (bufImported) {
            vkEmu->teardownVkBuffer(306);
        }

        auto cbReqHandleOpt = vkEmu->dupColorBufferExtMemoryHandle(kDedicatedSrcCb);
        ASSERT_TRUE(cbReqHandleOpt.has_value());
        struct stream_renderer_handle cbReqHandle = {
            .os_handle = cbReqHandleOpt->handle,
            .handle_type = cbReqHandleOpt->streamHandleType,
        };
        sState.sawDedicatedAllocateInfo = false;
        sState.fault = MemReqFault::kRequireDedicatedSmallerSize;
        const bool cbReqImported = vkEmu->importColorBuffer(307, &cbReqHandle, &dedCbData);
        if (!cbReqImported) {
            (void)cbReqHandleOpt->toManagedDescriptor();
        }
        EXPECT_TRUE(cbReqImported);
        EXPECT_TRUE(sState.sawDedicatedAllocateInfo);
        if (cbReqImported) {
            vkEmu->teardownVkColorBuffer(307);
        }

        auto cbHandleForPrefers = vkEmu->dupColorBufferExtMemoryHandle(kDedicatedSrcCb);
        ASSERT_TRUE(cbHandleForPrefers.has_value());
        struct stream_renderer_handle cbPrefersHandle = {
            .os_handle = cbHandleForPrefers->handle,
            .handle_type = cbHandleForPrefers->streamHandleType,
        };
        sState.sawDedicatedAllocateInfo = false;
        sState.fault = MemReqFault::kPreferDedicatedSmallerSize;
        const bool imported = vkEmu->importColorBuffer(308, &cbPrefersHandle, &dedCbData);
        if (!imported) {
            (void)cbHandleForPrefers->toManagedDescriptor();
        }
        EXPECT_TRUE(imported);
        EXPECT_TRUE(sState.sawDedicatedAllocateInfo);
        if (imported) {
            vkEmu->teardownVkColorBuffer(308);
        }

        sState.fault = MemReqFault::kNone;
        vkEmu->teardownVkColorBuffer(kDedicatedSrcCb);
        vkEmu->teardownVkBuffer(kDedicatedSrcBuf);
    }

    sState.fault = MemReqFault::kNone;
    (void)bufHandleOpt->toManagedDescriptor();
    (void)cbHandleOpt->toManagedDescriptor();
    vkEmu->teardownVkColorBuffer(kSrcCb);
    vkEmu->teardownVkBuffer(kSrcBuf);
}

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

TEST_F(VkEmulationBufferTransferTest, ImportExportColorBufferRoundTrip) {
    struct FormatCase {
        GfxstreamFormat format;
        uint32_t drmFourcc;
        uint32_t virglFormat;
        uint32_t srcHandle;
        uint32_t dstHandle;
    };
    const FormatCase kCases[] = {
        {GfxstreamFormat::R8G8B8A8_UNORM, DRM_FORMAT_ABGR8888, 0, 210, 211},
        // Depth/stencil formats have no official DRM fourcc and import via virgl_format.
        {GfxstreamFormat::D32_FLOAT_S8_UINT, DRM_FORMAT_INVALID, 126, 212, 213},
    };
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;

    for (const auto& c : kCases) {
        // Drivers must support only one of D24_UNORM_S8_UINT / D32_FLOAT_S8_UINT.
        if (!mVkEmu->isFormatSupported(c.format)) {
            continue;
        }
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, c.format, c.srcHandle,
                                                /*vulkanOnly=*/true,
                                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                /*mipLevels=*/1));
        auto dupHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(c.srcHandle);
        if (!dupHandleOpt) {
            mVkEmu->teardownVkColorBuffer(c.srcHandle);
            GTEST_SKIP()
                << "Host Vulkan driver does not export external color buffer memory handles.";
        }

        VkDeviceSize allocSize = 0;
        uint32_t memTypeIndex = 0;
        bool isDedicated = false;
        void* mappedPtr = nullptr;
        ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(c.srcHandle, &allocSize, &memTypeIndex,
                                                         &isDedicated, &mappedPtr));
        const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(memTypeIndex);

        struct stream_renderer_handle importHandle = {
            .os_handle = dupHandleOpt->handle,
            .handle_type = dupHandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data importData = {};
        importData.flags =
            STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
        importData.size = static_cast<uint32_t>(allocSize);
        importData.info_3d.width = kWidth;
        importData.info_3d.height = kHeight;
        importData.info_3d.drm_fourcc = c.drmFourcc;
        if (c.virglFormat != 0) {
            importData.flags |= STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
            importData.virgl_format = c.virglFormat;
        }
        importData.info_vulkan.memory_index = vkInfo.memoryIndex;
        std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID, VK_UUID_SIZE);
        std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID, VK_UUID_SIZE);

        ASSERT_TRUE(mVkEmu->importColorBuffer(c.dstHandle, &importHandle, &importData))
            << "Failed importing drm_fourcc=" << c.drmFourcc << " virgl_format=" << c.virglFormat;

        // Re-importing an existing handle must fail cleanly without leaking the live resource.
        EXPECT_FALSE(mVkEmu->importColorBuffer(c.dstHandle, &importHandle, &importData));

        if (c.format == GfxstreamFormat::R8G8B8A8_UNORM) {
            // Freshly imported ColorBuffers start on VK_QUEUE_FAMILY_EXTERNAL.
            auto dstInfo = mVkEmu->getColorBufferInfo(c.dstHandle);
            ASSERT_TRUE(dstInfo.has_value());
            EXPECT_EQ(dstInfo->currentQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);

            // Exercise the VK_QUEUE_FAMILY_EXTERNAL -> mQueueFamilyIndex acquire barrier in
            // updateColorBufferFromBytesLocked() directly on the freshly imported ColorBuffer.
            std::vector<uint8_t> writtenOnDst(kWidth * kHeight * 4);
            for (size_t i = 0; i < writtenOnDst.size(); ++i) {
                writtenOnDst[i] = static_cast<uint8_t>((i * 29u + 5u) & 0xFFu);
            }
            ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(c.dstHandle, writtenOnDst));
            dstInfo = mVkEmu->getColorBufferInfo(c.dstHandle);
            ASSERT_TRUE(dstInfo.has_value());
            EXPECT_NE(dstInfo->currentQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
            std::vector<uint8_t> readBackFromDst;
            ASSERT_TRUE(mVkEmu->readColorBufferToBytes(c.dstHandle, &readBackFromDst));
            EXPECT_EQ(writtenOnDst, readBackFromDst);

            // Release back to VK_QUEUE_FAMILY_EXTERNAL, write via srcHandle, and verify readback
            // through dstHandle re-acquires from VK_QUEUE_FAMILY_EXTERNAL cleanly.
            mVkEmu->releaseColorBufferForGuestUse(c.dstHandle);
            dstInfo = mVkEmu->getColorBufferInfo(c.dstHandle);
            ASSERT_TRUE(dstInfo.has_value());
            EXPECT_EQ(dstInfo->currentQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);

            std::vector<uint8_t> written(kWidth * kHeight * 4);
            for (size_t i = 0; i < written.size(); ++i) {
                written[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            }
            ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(c.srcHandle, written));
            std::vector<uint8_t> readBack;
            ASSERT_TRUE(mVkEmu->readColorBufferToBytes(c.dstHandle, &readBack));
            EXPECT_EQ(written, readBack);
        } else if (c.format == GfxstreamFormat::D32_FLOAT_S8_UINT) {
            // D32_FLOAT_S8_UINT packs 4-byte float depth + 1-byte stencil per pixel (5 bytes).
            constexpr size_t kNumPixels = static_cast<size_t>(kWidth) * kHeight;
            std::vector<uint8_t> written(kNumPixels * 5);
            for (size_t i = 0; i < kNumPixels; ++i) {
                const float depth = static_cast<float>(i % 64) / 64.0f;
                std::memcpy(&written[i * 5], &depth, sizeof(float));
                written[i * 5 + 4] = static_cast<uint8_t>((i * 13u + 7u) & 0xFFu);
            }
            ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(c.srcHandle, written));
            std::vector<uint8_t> readBack;
            ASSERT_TRUE(mVkEmu->readColorBufferToBytes(c.dstHandle, &readBack));
            EXPECT_EQ(written, readBack);

            // readColorBufferToBytes() acquires the imported depth/stencil ColorBuffer onto the
            // host graphics queue in VK_IMAGE_LAYOUT_GENERAL; releaseColorBufferForGuestUse() must
            // keep it in VK_IMAGE_LAYOUT_GENERAL and release ownership back to
            // VK_QUEUE_FAMILY_EXTERNAL without corrupting contents.
            mVkEmu->releaseColorBufferForGuestUse(c.dstHandle);
            const auto dstInfo = mVkEmu->getColorBufferInfo(c.dstHandle);
            ASSERT_TRUE(dstInfo.has_value());
            EXPECT_EQ(dstInfo->currentLayout, VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_EQ(dstInfo->currentQueueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);

            std::vector<uint8_t> readBackAfterRelease;
            ASSERT_TRUE(mVkEmu->readColorBufferToBytes(c.dstHandle, &readBackAfterRelease));
            EXPECT_EQ(written, readBackAfterRelease);

            // prepareColorBufferForDisplay() on a depth/stencil ColorBuffer must never assign
            // VK_IMAGE_LAYOUT_PRESENT_SRC_KHR (keep VK_IMAGE_LAYOUT_GENERAL).
            auto displayInfo = mVkEmu->prepareColorBufferForDisplay(c.dstHandle);
            ASSERT_NE(displayInfo, nullptr);
            EXPECT_EQ(displayInfo->postBorrowLayout, VK_IMAGE_LAYOUT_GENERAL);
        }

        mVkEmu->teardownVkColorBuffer(c.dstHandle);
        mVkEmu->teardownVkColorBuffer(c.srcHandle);
    }
}
#endif  // !defined(__ANDROID__)

TEST_F(VkEmulationBufferTransferTest, GetColorBufferTilingHandlesValidUnknownAndUninitialized) {
    // Unknown handle returns std::nullopt.
    EXPECT_EQ(mVkEmu->getColorBufferTiling(9999), std::nullopt);

    // Valid ColorBuffer returns its image tiling.
    constexpr uint32_t kValidHandle = 220;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::R8G8B8A8_UNORM, kValidHandle,
                                            /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    const auto tiling = mVkEmu->getColorBufferTiling(kValidHandle);
    ASSERT_TRUE(tiling.has_value());
    EXPECT_TRUE(*tiling == VK_IMAGE_TILING_OPTIMAL || *tiling == VK_IMAGE_TILING_LINEAR);
    mVkEmu->teardownVkColorBuffer(kValidHandle);
    EXPECT_EQ(mVkEmu->getColorBufferTiling(kValidHandle), std::nullopt);

    // Failed createVkColorBuffer() (depth formats only register VK_IMAGE_TILING_OPTIMAL, so
    // requesting HOST_VISIBLE fails before registering the ColorBuffer) must not leave a
    // queryable entry in mColorBuffers.
    constexpr uint32_t kFailedHandle = 221;
    EXPECT_FALSE(mVkEmu->createVkColorBuffer(16, 16, GfxstreamFormat::D16_UNORM, kFailedHandle,
                                             /*vulkanOnly=*/true,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, /*mipLevels=*/1));
    EXPECT_EQ(mVkEmu->getColorBufferTiling(kFailedHandle), std::nullopt);
    VkDeviceSize failedSize = 0;
    EXPECT_FALSE(mVkEmu->getColorBufferAllocationInfo(kFailedHandle, &failedSize, nullptr, nullptr,
                                                      nullptr));
    EXPECT_FALSE(mVkEmu->teardownVkColorBuffer(kFailedHandle));

    // Undersized readback buffer must fail cleanly rather than returning truncated data.
    constexpr uint32_t kReadbackHandle = 222;
    ASSERT_TRUE(mVkEmu->createVkColorBuffer(
        16, 16, GfxstreamFormat::R8G8B8A8_UNORM, kReadbackHandle,
        /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    std::vector<uint8_t> smallBuf(4, 0);
    EXPECT_FALSE(mVkEmu->readColorBufferToBytes(kReadbackHandle, 0, 0, 16, 16, smallBuf.data(),
                                                smallBuf.size()));
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kReadbackHandle));
}

#if !defined(__ANDROID__)
TEST_F(VkEmulationBufferTransferTest, ImportColorBufferWithExplicitModifier) {
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr uint32_t kSrcBase = 230;
    constexpr uint32_t kDstBase = 240;

    // Exercise both DEVICE_LOCAL (typically OPTIMAL) and HOST_VISIBLE (LINEAR, even on unified
    // memory / Lavapipe where the chosen memory type also has DEVICE_LOCAL_BIT).
    const VkMemoryPropertyFlags kMemProps[] = {
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
    };

    for (uint32_t idx = 0; idx < 2; ++idx) {
        const uint32_t srcHandle = kSrcBase + idx;
        const uint32_t dstHandle = kDstBase + idx;
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                                srcHandle, /*vulkanOnly=*/true, kMemProps[idx],
                                                /*mipLevels=*/1));
        const auto srcTiling = mVkEmu->getColorBufferTiling(srcHandle);
        ASSERT_TRUE(srcTiling.has_value());
        const uint64_t srcModifier =
            (*srcTiling == VK_IMAGE_TILING_LINEAR) ? DRM_FORMAT_MOD_LINEAR : DRM_FORMAT_MOD_INVALID;

        auto dupHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(srcHandle);
        if (!dupHandleOpt) {
            mVkEmu->teardownVkColorBuffer(srcHandle);
            GTEST_SKIP()
                << "Host Vulkan driver does not export external color buffer memory handles.";
        }

        VkDeviceSize allocSize = 0;
        uint32_t memTypeIndex = 0;
        bool isDedicated = false;
        void* mappedPtr = nullptr;
        ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(srcHandle, &allocSize, &memTypeIndex,
                                                         &isDedicated, &mappedPtr));
        const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(memTypeIndex);

        struct stream_renderer_handle importHandle = {
            .os_handle = dupHandleOpt->handle,
            .handle_type = dupHandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data importData = {};
        importData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO |
                           STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO |
                           STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER;
        importData.size = static_cast<uint32_t>(allocSize);
        importData.info_3d.width = kWidth;
        importData.info_3d.height = kHeight;
        importData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
        importData.info_vulkan.memory_index = vkInfo.memoryIndex;
        std::memcpy(importData.info_vulkan.device_id.device_uuid, vkInfo.deviceUUID, VK_UUID_SIZE);
        std::memcpy(importData.info_vulkan.device_id.driver_uuid, vkInfo.driverUUID, VK_UUID_SIZE);

        // Unsupported explicit modifier must be rejected without taking ownership of the handle.
        importData.info_3d.modifier = 0x12345678ULL;
        EXPECT_FALSE(mVkEmu->importColorBuffer(dstHandle, &importHandle, &importData));

        // Exporter's exact modifier must succeed and preserve the exact VkImageTiling.
        importData.info_3d.modifier = srcModifier;
        ASSERT_TRUE(mVkEmu->importColorBuffer(dstHandle, &importHandle, &importData));
        EXPECT_EQ(mVkEmu->getColorBufferTiling(dstHandle), srcTiling);

        std::vector<uint8_t> written(kWidth * kHeight * 4, static_cast<uint8_t>(0x40 + idx));
        ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(srcHandle, written));
        std::vector<uint8_t> readBack;
        ASSERT_TRUE(mVkEmu->readColorBufferToBytes(dstHandle, &readBack));
        EXPECT_EQ(written, readBack);

        mVkEmu->teardownVkColorBuffer(dstHandle);
        mVkEmu->teardownVkColorBuffer(srcHandle);
    }

    // STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER must reject unsupported exact tilings without
    // silently falling back (depth/stencil formats do not support VK_IMAGE_TILING_LINEAR).
    if (mVkEmu->isFormatSupported(GfxstreamFormat::D16_UNORM)) {
        constexpr uint32_t kDepthSrc = 248;
        constexpr uint32_t kDepthDst = 249;
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::D16_UNORM,
                                                kDepthSrc, /*vulkanOnly=*/true,
                                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                                /*mipLevels=*/1));
        auto depthDup = mVkEmu->dupColorBufferExtMemoryHandle(kDepthSrc);
        if (depthDup) {
            VkDeviceSize depthSize = 0;
            uint32_t depthMemType = 0;
            ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(kDepthSrc, &depthSize, &depthMemType,
                                                             nullptr, nullptr));
            const VulkanInfo depthVkInfo = mVkEmu->getVulkanInfo(depthMemType);
            struct stream_renderer_handle depthImportHandle = {
                .os_handle = depthDup->handle,
                .handle_type = depthDup->streamHandleType,
            };
            struct stream_renderer_import_data depthImportData = {};
            depthImportData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO |
                                    STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO |
                                    STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER |
                                    STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
            depthImportData.size = depthSize;
            depthImportData.info_3d.width = kWidth;
            depthImportData.info_3d.height = kHeight;
            depthImportData.info_3d.drm_fourcc = DRM_FORMAT_INVALID;
            depthImportData.info_3d.modifier = DRM_FORMAT_MOD_LINEAR;
            depthImportData.virgl_format = 16u;  // VIRGL_FORMAT_Z16_UNORM
            depthImportData.info_vulkan.memory_index = depthVkInfo.memoryIndex;
            std::memcpy(depthImportData.info_vulkan.device_id.device_uuid, depthVkInfo.deviceUUID,
                        VK_UUID_SIZE);
            std::memcpy(depthImportData.info_vulkan.device_id.driver_uuid, depthVkInfo.driverUUID,
                        VK_UUID_SIZE);
            EXPECT_FALSE(
                mVkEmu->importColorBuffer(kDepthDst, &depthImportHandle, &depthImportData));
            (void)depthDup->toManagedDescriptor();
        }
        mVkEmu->teardownVkColorBuffer(kDepthSrc);
    }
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

        // Exact natural-format payload sizes (e.g. 4 bpp for D24_UNORM_S8_UINT vs 5 bpp staging)
        // must be accepted by both update and readback, while smaller buffers must be rejected.
        const size_t naturalBytes = (format == GfxstreamFormat::D32_FLOAT_S8_UINT)
                                        ? (kWidth * kHeight * 5)
                                        : (kWidth * kHeight * 4);
        std::vector<uint8_t> naturalInput(pattern.begin(), pattern.begin() + naturalBytes);
        EXPECT_FALSE(mVkEmu->updateColorBufferFromBytes(colorBufferHandle, 0, 0, kWidth, kHeight,
                                                        naturalInput.data(), naturalBytes - 1));
        ASSERT_TRUE(mVkEmu->updateColorBufferFromBytes(colorBufferHandle, 0, 0, kWidth, kHeight,
                                                       naturalInput.data(), naturalBytes));
        std::vector<uint8_t> naturalReadback(naturalBytes, 0x00);
        EXPECT_FALSE(mVkEmu->readColorBufferToBytes(colorBufferHandle, 0, 0, kWidth, kHeight,
                                                    naturalReadback.data(), naturalBytes - 1));
        ASSERT_TRUE(mVkEmu->readColorBufferToBytes(colorBufferHandle, 0, 0, kWidth, kHeight,
                                                   naturalReadback.data(), naturalBytes));
        EXPECT_EQ(naturalReadback, naturalInput);

        mVkEmu->teardownVkColorBuffer(colorBufferHandle);
    }

    if (testedFormats == 0) {
        GTEST_SKIP() << "No packed depth/stencil format supported by this driver";
    }
}

TEST_F(VkEmulationBufferTransferTest, ReadOnlyUsesDoNotStartFromUndefinedLayout) {
    const VkImageLayout defaultGuestLayout =
        mVkEmu->adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    enum class Use { kCompositionSource, kDisplay, kCompositionTarget };
    struct TestCase {
        const char* name;
        Use use;
        VkImageLayout expectedPreBorrowLayout;
    };
    const TestCase testCases[] = {
        {"composition source", Use::kCompositionSource, defaultGuestLayout},
        {"display", Use::kDisplay, defaultGuestLayout},
        // The previous contents of a composition target are not needed.
        {"composition target", Use::kCompositionTarget, VK_IMAGE_LAYOUT_UNDEFINED},
    };

    uint32_t colorBufferHandle = 20;
    for (const TestCase& testCase : testCases) {
        SCOPED_TRACE(testCase.name);

        ++colorBufferHandle;
        ASSERT_TRUE(mVkEmu->createVkColorBuffer(
            /*width=*/8, /*height=*/8, GfxstreamFormat::R8G8B8A8_UNORM, colorBufferHandle,
            /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
        // The host has not used the ColorBuffer yet and does not know its layout.
        ASSERT_EQ(mVkEmu->getColorBufferCurrentLayout(colorBufferHandle),
                  VK_IMAGE_LAYOUT_UNDEFINED);

        const std::unique_ptr<ColorBufferVkImageInfo> info =
            testCase.use == Use::kDisplay
                ? mVkEmu->prepareColorBufferForDisplay(colorBufferHandle)
                : mVkEmu->prepareColorBufferForComposition(
                      colorBufferHandle,
                      /*colorBufferIsTarget=*/testCase.use == Use::kCompositionTarget);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->preBorrowLayout, testCase.expectedPreBorrowLayout);

        mVkEmu->teardownVkColorBuffer(colorBufferHandle);
    }
}

// With GuestVulkanOnly, on_vkQueueSubmit() does not write back the layout in which the guest leaves
// a ColorBuffer, so the layout is unknown when the ColorBuffer is composed for the first time. The
// transition for that composition must keep what the guest rendered.
TEST(VkEmulationCompositionTest, FirstCompositionKeepsGuestContents) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment())
        << "Failed to configure graphics test environment";

    VulkanDispatch* vk =
        vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(vk, nullptr);

    gfxstream::host::FeatureSet features;
    features.GlDirectMem.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(true);
    std::unique_ptr<VkEmulation> vkEmu = VkEmulation::create(vk, {}, features);
    ASSERT_NE(vkEmu, nullptr);
    if (!vkEmu->supportsExternalMemoryImport()) {
        GTEST_SKIP() << "The guest can't import ColorBuffers with this driver.";
    }
    vkEmu->initFeatures(VkEmulation::Features{
        .useVulkanComposition = true,
        .guestVulkanOnly = true,
    });
    auto* compositor = static_cast<CompositorVk*>(vkEmu->getCompositor());
    ASSERT_NE(compositor, nullptr);

    VkDecoderGlobalState::initialize(vkEmu.get());
    struct ScopedDecoderStateReset {
        ~ScopedDecoderStateReset() { VkDecoderGlobalState::reset(); }
    } scopedDecoderStateReset;
    auto* state = VkDecoderGlobalState::get();
    ASSERT_NE(state, nullptr);

    // Do not make this smaller: without the fallback, a Radeon 8060S loses the contents at 256x256
    // but not at 64x64.
    constexpr uint32_t kWidth = 256;
    constexpr uint32_t kHeight = 256;
    constexpr uint32_t kSourceHandle = 6001;
    constexpr uint32_t kTargetHandle = 6002;
    for (uint32_t handle : {kSourceHandle, kTargetHandle}) {
        ASSERT_TRUE(vkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                               handle, /*vulkanOnly=*/true,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                               /*mipLevels=*/1));
    }

    // Create a guest device.
    RenderThreadInfoVk renderThreadInfo;
    renderThreadInfo.ctx_id = 1;
    gfxstream::base::BumpPool pool;
    gfxstream::host::GfxApiLogger logger;
    const VkDecoderContext context = {
        .processName = "guest",
        .gfxApiLogger = &logger,
    };
    const VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "guest",
        .apiVersion = VK_API_VERSION_1_1,
    };
    const VkInstanceCreateInfo instanceCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    VkInstance boxedInstance = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateInstance(&pool, kInvalidSnapshotApiCallHandle,
                                                     &instanceCi, nullptr, &boxedInstance));
    uint32_t physicalDeviceCount = 1;
    VkPhysicalDevice boxedPhysicalDevice = VK_NULL_HANDLE;
    state->on_vkEnumeratePhysicalDevices(&pool, kInvalidSnapshotApiCallHandle, boxedInstance,
                                         &physicalDeviceCount, &boxedPhysicalDevice);
    ASSERT_NE(boxedPhysicalDevice, VK_NULL_HANDLE);
    constexpr uint32_t kQueueFamilyIndex = 0;
    const float queuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = kQueueFamilyIndex,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };
    const VkDeviceCreateInfo deviceCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
    };
    VkDevice boxedDevice = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkCreateDevice(&pool, kInvalidSnapshotApiCallHandle, boxedPhysicalDevice,
                                       &deviceCi, nullptr, &boxedDevice));
    VkQueue boxedQueue = VK_NULL_HANDLE;
    state->on_vkGetDeviceQueue(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, kQueueFamilyIndex,
                               /*queueIndex=*/0, &boxedQueue);
    ASSERT_NE(boxedQueue, VK_NULL_HANDLE);

    // Import the source ColorBuffer into the guest's own VkImage.
    const auto sourceInfo = vkEmu->getColorBufferInfo(kSourceHandle);
    ASSERT_TRUE(sourceInfo.has_value());
    const VkExternalMemoryImageCreateInfo externalMemoryImageCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(
            vkEmu->getDefaultExternalMemoryHandleType()),
    };
    VkImageCreateInfo imageCi = sourceInfo->imageCreateInfoShallow;
    imageCi.pNext = &externalMemoryImageCi;
    imageCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageCi.queueFamilyIndexCount = 0;
    imageCi.pQueueFamilyIndices = nullptr;
    imageCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage boxedImage = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, state->on_vkCreateImage(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                  &imageCi, nullptr, &boxedImage));
    VkImage image = unbox_VkImage(Boxed<VkImage>(boxedImage));
    VkMemoryDedicatedAllocateInfo dedicatedAi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = image,
    };
    const VkImportColorBufferGOOGLE importCb = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_COLOR_BUFFER_GOOGLE,
        .pNext = sourceInfo->memory.dedicatedAllocation ? &dedicatedAi : nullptr,
        .colorBuffer = kSourceHandle,
    };
    const VkMemoryAllocateInfo memoryAi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importCb,
        .allocationSize = sourceInfo->memory.size,
        .memoryTypeIndex = 0,
    };
    VkDeviceMemory boxedMemory = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkAllocateMemory(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                         &memoryAi, nullptr, &boxedMemory));
    const VkDeviceMemory memory = unbox_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMemory));
    ASSERT_EQ(VK_SUCCESS, state->on_vkBindImageMemory(&pool, kInvalidSnapshotApiCallHandle,
                                                      boxedDevice, image, memory, 0));
    // Binding the memory can replace the underlying image.
    image = unbox_VkImage(Boxed<VkImage>(boxedImage));

    // Fill the image and release it the way a guest does before it hands the buffer over.
    const VkCommandPoolCreateInfo commandPoolCi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = kQueueFamilyIndex,
    };
    VkCommandPool boxedCommandPool = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkCreateCommandPool(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                            &commandPoolCi, nullptr, &boxedCommandPool));
    const VkCommandPool commandPool = unbox_VkCommandPool(Boxed<VkCommandPool>(boxedCommandPool));
    const VkCommandBufferAllocateInfo commandBufferAi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = commandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer boxedCommandBuffer = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkAllocateCommandBuffers(&pool, kInvalidSnapshotApiCallHandle, boxedDevice,
                                                 &commandBufferAi, &boxedCommandBuffer));
    const VkCommandBuffer commandBuffer =
        unbox_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCommandBuffer));
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkBeginCommandBuffer(&pool, kInvalidSnapshotApiCallHandle,
                                                         boxedCommandBuffer, &beginInfo, context));
    const VkImageSubresourceRange wholeImage = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .levelCount = 1,
        .layerCount = 1,
    };
    const VkImageMemoryBarrier acquireBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = wholeImage,
    };
    state->on_vkCmdPipelineBarrier(
        &pool, kInvalidSnapshotApiCallHandle, boxedCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &acquireBarrier);
    constexpr uint8_t kColor[4] = {51, 153, 204, 255};
    const VkClearColorValue clearColor = {
        .float32 = {kColor[0] / 255.0f, kColor[1] / 255.0f, kColor[2] / 255.0f, 1.0f},
    };
    dispatch_VkCommandBuffer(Boxed<VkCommandBuffer>(boxedCommandBuffer))
        ->vkCmdClearColorImage(commandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               &clearColor, 1, &wholeImage);
    const VkImageMemoryBarrier releaseBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .srcQueueFamilyIndex = kQueueFamilyIndex,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .image = image,
        .subresourceRange = wholeImage,
    };
    state->on_vkCmdPipelineBarrier(
        &pool, kInvalidSnapshotApiCallHandle, boxedCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &releaseBarrier);
    ASSERT_EQ(VK_SUCCESS, state->on_vkEndCommandBuffer(&pool, kInvalidSnapshotApiCallHandle,
                                                       boxedCommandBuffer, context));
    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &commandBuffer,
    };
    ASSERT_EQ(VK_SUCCESS, state->on_vkQueueSubmit(&pool, kInvalidSnapshotApiCallHandle, boxedQueue,
                                                  1, &submitInfo, VK_NULL_HANDLE));
    ASSERT_EQ(VK_SUCCESS,
              state->on_vkQueueWaitIdle(&pool, kInvalidSnapshotApiCallHandle, boxedQueue));

    // Compose the source, which covers the whole target.
    ASSERT_EQ(vkEmu->getColorBufferCurrentLayout(kSourceHandle), VK_IMAGE_LAYOUT_UNDEFINED);
    const auto target =
        vkEmu->prepareColorBufferForComposition(kTargetHandle, /*colorBufferIsTarget=*/true);
    const auto source =
        vkEmu->prepareColorBufferForComposition(kSourceHandle, /*colorBufferIsTarget=*/false);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(source, nullptr);
    CompositionRequestVk compositionRequest = {
        .target = target.get(),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = source.get(),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame = {.right = kWidth, .bottom = kHeight},
                .crop = {.right = kWidth, .bottom = kHeight},
                .blendMode = HWC2_BLEND_MODE_NONE,
                .alpha = 1.0f,
                .transform = HWC_TRANSFORM_NONE,
            },
    });
    compositor->compose(compositionRequest).wait();

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(vkEmu->readColorBufferToBytes(kTargetHandle, &pixels));
    ASSERT_GE(pixels.size(), size_t{kWidth} * kHeight * 4);
    size_t lostPixels = 0;
    for (size_t i = 0; i < size_t{kWidth} * kHeight * 4; i += 4) {
        for (size_t channel = 0; channel < 4; ++channel) {
            if (std::abs(pixels[i + channel] - kColor[channel]) > 1) {
                ++lostPixels;
                break;
            }
        }
    }
    EXPECT_EQ(lostPixels, 0u);

    state->on_vkDestroyCommandPool(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, commandPool,
                                   nullptr);
    delete_VkCommandPool(Boxed<VkCommandPool>(boxedCommandPool));
    state->on_vkDestroyImage(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, image, nullptr);
    delete_VkImage(Boxed<VkImage>(boxedImage));
    state->on_vkFreeMemory(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, memory, nullptr);
    delete_VkDeviceMemory(Boxed<VkDeviceMemory>(boxedMemory));
    state->on_vkDestroyDevice(&pool, kInvalidSnapshotApiCallHandle, boxedDevice, nullptr);
    state->on_vkDestroyInstance(&pool, kInvalidSnapshotApiCallHandle, boxedInstance, nullptr);
    vkEmu->teardownVkColorBuffer(kSourceHandle);
    vkEmu->teardownVkColorBuffer(kTargetHandle);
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
    constexpr uint32_t kSrcHandle = 10000;
    constexpr uint32_t kImportedHandle = 10001;
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;

    ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                            kSrcHandle, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    auto dupHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(kSrcHandle);
    if (!dupHandleOpt) {
        mVkEmu->teardownVkColorBuffer(kSrcHandle);
        GTEST_SKIP() << "Host Vulkan driver does not export external color buffer memory handles.";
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
    importData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
    importData.info_3d.strides[0] = kWidth * 4;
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
        (void)dupHandleOpt->toManagedDescriptor();
    }
    ASSERT_TRUE(importSucceeded);
    EXPECT_TRUE(found);
    EXPECT_LT(elapsed, std::chrono::milliseconds(1000));
    EXPECT_EQ(size, allocSize);
    EXPECT_EQ(memType, vkInfo.memoryIndex);
    const auto importedInfo = mVkEmu->getColorBufferInfo(kImportedHandle);
    ASSERT_TRUE(importedInfo.has_value());
    const auto expectedCi = mVkEmu->generateColorBufferVkImageCreateInfo(
        VK_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, importedInfo->imageCreateInfoShallow.tiling, 1);
    ASSERT_NE(expectedCi, nullptr);
    EXPECT_EQ(importedInfo->imageCreateInfoShallow.usage, expectedCi->usage);

    // Importing an already-existing ColorBuffer handle must be rejected without taking ownership.
    int dupPipeFds[2] = {-1, -1};
    EXPECT_EQ(pipe(dupPipeFds), 0);
    if (dupPipeFds[0] >= 0) {
        close(dupPipeFds[1]);
        struct stream_renderer_handle dupHandle = {
            .os_handle = dupPipeFds[0],
            .handle_type = dupHandleOpt->streamHandleType,
        };
        EXPECT_FALSE(mVkEmu->importColorBuffer(kImportedHandle, &dupHandle, &importData));
        EXPECT_NE(fcntl(dupPipeFds[0], F_GETFD), -1);
        close(dupPipeFds[0]);
    }

    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kImportedHandle));
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kSrcHandle));
}

TEST_F(VkEmulationBufferTransferTest, ImportColorBufferWithVirglFormatFlag) {
    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr uint32_t kSrcHandle = 10009;
    const GfxstreamFormat depthFormat =
        mVkEmu->isFormatSupported(GfxstreamFormat::D32_FLOAT_S8_UINT)
            ? GfxstreamFormat::D32_FLOAT_S8_UINT
            : GfxstreamFormat::D16_UNORM;
    const uint32_t depthVirgl = depthFormat == GfxstreamFormat::D32_FLOAT_S8_UINT ? 126u : 16u;

    ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, depthFormat, kSrcHandle,
                                            /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    auto dupHandleOpt = mVkEmu->dupColorBufferExtMemoryHandle(kSrcHandle);
    if (!dupHandleOpt) {
        mVkEmu->teardownVkColorBuffer(kSrcHandle);
        GTEST_SKIP() << "Host Vulkan driver does not export external color buffer memory handles.";
    }
    VkDeviceSize allocSize = 0;
    uint32_t memTypeIndex = 0;
    ASSERT_TRUE(mVkEmu->getColorBufferAllocationInfo(kSrcHandle, &allocSize, &memTypeIndex, nullptr,
                                                     nullptr));
    const VulkanInfo vkInfo = mVkEmu->getVulkanInfo(memTypeIndex);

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
    importData.size = allocSize;

    struct stream_renderer_handle importHandle = {
        .os_handle = dupHandleOpt->handle,
        .handle_type = dupHandleOpt->streamHandleType,
    };

    // Unsupported virgl_format must be rejected cleanly without closing the handle.
    importData.virgl_format = 0xdeadbeefu;
    EXPECT_FALSE(mVkEmu->importColorBuffer(10010, &importHandle, &importData));
    EXPECT_NE(fcntl(static_cast<int>(dupHandleOpt->handle), F_GETFD), -1);

    // Valid depth/stencil virgl_format must succeed with VK_IMAGE_TILING_OPTIMAL even on
    // host-visible memory types (such as Lavapipe).
    importData.virgl_format = depthVirgl;
    const bool imported = mVkEmu->importColorBuffer(10011, &importHandle, &importData);
    if (!imported) {
        (void)dupHandleOpt->toManagedDescriptor();
    }
    ASSERT_TRUE(imported);
    const auto info = mVkEmu->getColorBufferInfo(10011);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->imageCreateInfoShallow.tiling, VK_IMAGE_TILING_OPTIMAL);
    EXPECT_EQ(info->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u);
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(10011));
    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kSrcHandle));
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

TEST_F(VkEmulationBufferTransferTest, UpdateColorBufferFromBytesChecksPixelsSize) {
    constexpr uint32_t kHandle = 10030;
    constexpr uint32_t kWidth = 4;
    constexpr uint32_t kHeight = 4;
    constexpr size_t kExactBytes = kWidth * kHeight * 4;

    ASSERT_TRUE(mVkEmu->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                            kHandle, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    std::vector<uint8_t> oversized(kExactBytes * 2, 0x5A);
    std::vector<uint8_t> exact(kExactBytes, 0x3C);

    // The explicit-size overload enforces at-least sizing (rejects short, accepts exact and
    // larger).
    EXPECT_FALSE(mVkEmu->updateColorBufferFromBytes(kHandle, 0, 0, kWidth, kHeight,
                                                    oversized.data(), kExactBytes - 1));
    EXPECT_TRUE(mVkEmu->updateColorBufferFromBytes(kHandle, 0, 0, kWidth, kHeight, exact.data(),
                                                   kExactBytes));
    EXPECT_TRUE(mVkEmu->updateColorBufferFromBytes(kHandle, 0, 0, kWidth, kHeight, oversized.data(),
                                                   oversized.size()));

    // The std::vector overload enforces exact sizing.
    EXPECT_FALSE(mVkEmu->updateColorBufferFromBytes(kHandle, oversized));
    EXPECT_TRUE(mVkEmu->updateColorBufferFromBytes(kHandle, exact));

    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kHandle));
}

TEST_F(VkEmulationBufferTransferTest, MissingResourceCallbackImportsColorBufferAndBufferOnDemand) {
    constexpr uint32_t kCbHandle = 260;
    constexpr uint32_t kBufHandle = 261;
    constexpr uint32_t kUnknownHandle = 262;
    constexpr uint32_t kWidth = 8;
    constexpr uint32_t kHeight = 8;
    constexpr uint64_t kBufSize = 256;

    struct CallbackState {
        VkEmulation* vkEmu = nullptr;
        int cbCalls = 0;
        int bufCalls = 0;
        int unknownCalls = 0;
    } state{mVkEmu.get()};

    auto callback = [](void* userData, uint32_t handle) -> int {
        auto* st = static_cast<CallbackState*>(userData);
        if (handle == kCbHandle) {
            ++st->cbCalls;
            return st->vkEmu->createVkColorBuffer(
                       kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM, kCbHandle,
                       /*vulkanOnly=*/true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1)
                       ? 0
                       : -EIO;
        }
        if (handle == kBufHandle) {
            ++st->bufCalls;
            return st->vkEmu->setupVkBuffer(kBufSize, kBufHandle, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                       ? 0
                       : -EIO;
        }
        ++st->unknownCalls;
        return -ENOENT;
    };

    mVkEmu->setMissingResourceCallback(callback, &state);

    // Handle 0 must never invoke the callback.
    EXPECT_FALSE(mVkEmu->tryImportMissingResource(0));
    EXPECT_EQ(state.unknownCalls, 0);

    // Pure lookup helpers must NOT synchronously trigger the missing-resource callback (preventing
    // VMM-thread self-deadlocks and VkDecoderGlobalState::mMutex lock-order inversions).
    EXPECT_FALSE(mVkEmu->getColorBufferInfo(kCbHandle).has_value());
    EXPECT_FALSE(
        mVkEmu->getColorBufferAllocationInfo(kUnknownHandle, nullptr, nullptr, nullptr, nullptr));
    EXPECT_FALSE(mVkEmu->getBufferAllocationInfo(kBufHandle, nullptr, nullptr, nullptr));
    EXPECT_EQ(state.unknownCalls, 0);
    EXPECT_EQ(state.cbCalls, 0);
    EXPECT_EQ(state.bufCalls, 0);

    // tryImportMissingResource() on an unknown handle invokes the callback once and fails.
    EXPECT_FALSE(mVkEmu->tryImportMissingResource(kUnknownHandle));
    EXPECT_EQ(state.unknownCalls, 1);

    // First tryImportMissingResource() for kCbHandle triggers callback; subsequent lookups succeed
    // without re-invoking the callback.
    ASSERT_TRUE(mVkEmu->tryImportMissingResource(kCbHandle));
    auto cbInfo = mVkEmu->getColorBufferInfo(kCbHandle);
    ASSERT_TRUE(cbInfo.has_value());
    EXPECT_EQ(cbInfo->width, kWidth);
    EXPECT_EQ(cbInfo->height, kHeight);
    EXPECT_EQ(state.cbCalls, 1);

    VkDeviceSize cbSize = 0;
    uint32_t cbMemType = 0;
    EXPECT_TRUE(
        mVkEmu->getColorBufferAllocationInfo(kCbHandle, &cbSize, &cbMemType, nullptr, nullptr));
    EXPECT_GT(cbSize, 0u);
    EXPECT_TRUE(mVkEmu->tryImportMissingResource(kCbHandle));
    EXPECT_EQ(state.cbCalls, 1);

    // First tryImportMissingResource() for kBufHandle triggers callback cleanly.
    ASSERT_TRUE(mVkEmu->tryImportMissingResource(kBufHandle));
    VkDeviceSize bufSize = 0;
    uint32_t bufMemType = 0;
    EXPECT_TRUE(mVkEmu->getBufferAllocationInfo(kBufHandle, &bufSize, &bufMemType, nullptr));
    EXPECT_GE(bufSize, kBufSize);
    EXPECT_EQ(state.bufCalls, 1);

    // Clearing the callback stops further invocations.
    mVkEmu->setMissingResourceCallback(nullptr, nullptr);
    EXPECT_FALSE(mVkEmu->tryImportMissingResource(kUnknownHandle));
    EXPECT_EQ(state.unknownCalls, 1);

    EXPECT_TRUE(mVkEmu->teardownVkColorBuffer(kCbHandle));
    EXPECT_TRUE(mVkEmu->teardownVkBuffer(kBufHandle));
}

TEST_F(VkEmulationBufferTransferTest, MissingResourceCallbackRunsWithoutMutexAndDrainsOnClear) {
    constexpr uint32_t kHandleA = 270;
    constexpr uint32_t kHandleB = 271;

    struct ConcurrencyState {
        std::mutex mu;
        std::condition_variable cv;
        bool enteredA = false;
        bool enteredB = false;
        bool releaseA = false;
        std::atomic<int> callsA{0};
        std::atomic<int> callsB{0};
    } st;

    auto cb = [](void* userData, uint32_t handle) -> int {
        auto* s = static_cast<ConcurrencyState*>(userData);
        if (handle == kHandleA) {
            ++s->callsA;
            std::unique_lock<std::mutex> lock(s->mu);
            s->enteredA = true;
            s->cv.notify_all();
            s->cv.wait(lock, [s]() { return s->releaseA; });
            return -ENOENT;
        }
        if (handle == kHandleB) {
            ++s->callsB;
            std::lock_guard<std::mutex> lock(s->mu);
            s->enteredB = true;
            s->cv.notify_all();
            return -ENOENT;
        }
        return -ENOENT;
    };

    mVkEmu->setMissingResourceCallback(cb, &st);

    // Start a blocking callback for kHandleA.
    std::atomic<bool> clearFinished{false};
    std::thread threadA;
    std::thread threadB;
    std::thread clearer;
    struct ThreadCleanup {
        ConcurrencyState& s;
        VkEmulation* vkEmu;
        std::thread& tA;
        std::thread& tB;
        std::thread& tClear;
        ~ThreadCleanup() {
            {
                std::lock_guard<std::mutex> lock(s.mu);
                s.releaseA = true;
                s.cv.notify_all();
            }
            if (tB.joinable()) {
                tB.join();
            }
            if (tA.joinable()) {
                tA.join();
            }
            if (tClear.joinable()) {
                tClear.join();
            }
            vkEmu->setMissingResourceCallback(nullptr, nullptr);
        }
    } cleanup{st, mVkEmu.get(), threadA, threadB, clearer};

    threadA = std::thread([&]() { (void)mVkEmu->tryImportMissingResource(kHandleA); });
    {
        std::unique_lock<std::mutex> lock(st.mu);
        ASSERT_TRUE(st.cv.wait_for(lock, std::chrono::seconds(5), [&]() { return st.enteredA; }));
    }

    // Distinct handle kHandleB must run concurrently without blocking behind kHandleA (proving
    // mMissingResourceMutex is not held across callback invocations).
    threadB = std::thread([&]() { (void)mVkEmu->tryImportMissingResource(kHandleB); });
    {
        std::unique_lock<std::mutex> lock(st.mu);
        ASSERT_TRUE(st.cv.wait_for(lock, std::chrono::seconds(5), [&]() { return st.enteredB; }));
    }
    threadB.join();
    EXPECT_EQ(st.callsB.load(), 1);

    // setMissingResourceCallback(nullptr, nullptr) must block until in-flight threadA completes.
    clearer = std::thread([&]() {
        mVkEmu->setMissingResourceCallback(nullptr, nullptr);
        clearFinished.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_FALSE(clearFinished.load());

    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.releaseA = true;
        st.cv.notify_all();
    }
    threadA.join();
    clearer.join();
    EXPECT_TRUE(clearFinished.load());
    EXPECT_EQ(st.callsA.load(), 1);
}

TEST_F(VkEmulationBufferTransferTest, SetShuttingDownClearsMissingResourceCallbackWithoutBlocking) {
    constexpr uint32_t kHandleA = 272;
    constexpr uint32_t kHandleB = 273;

    struct ShutdownState {
        std::mutex mu;
        std::condition_variable cv;
        bool enteredA = false;
        bool releaseA = false;
        std::atomic<int> callsA{0};
        std::atomic<int> callsB{0};
    } st;

    auto cb = [](void* userData, uint32_t handle) -> int {
        auto* s = static_cast<ShutdownState*>(userData);
        if (handle == kHandleA) {
            ++s->callsA;
            std::unique_lock<std::mutex> lock(s->mu);
            s->enteredA = true;
            s->cv.notify_all();
            s->cv.wait(lock, [s]() { return s->releaseA; });
            return -ENOENT;
        }
        if (handle == kHandleB) {
            ++s->callsB;
            return -ENOENT;
        }
        return -ENOENT;
    };

    mVkEmu->setMissingResourceCallback(cb, &st);

    std::thread threadA([&]() { (void)mVkEmu->tryImportMissingResource(kHandleA); });
    struct ShutdownThreadCleanup {
        ShutdownState& s;
        VkEmulation* vkEmu;
        std::thread& tA;
        ~ShutdownThreadCleanup() {
            {
                std::lock_guard<std::mutex> lock(s.mu);
                s.releaseA = true;
                s.cv.notify_all();
            }
            if (tA.joinable()) {
                tA.join();
            }
            vkEmu->setMissingResourceCallback(nullptr, nullptr);
        }
    } cleanup{st, mVkEmu.get(), threadA};
    {
        std::unique_lock<std::mutex> lock(st.mu);
        ASSERT_TRUE(st.cv.wait_for(lock, std::chrono::seconds(5), [&]() { return st.enteredA; }));
    }

    // setShuttingDown() must clear the callback without blocking on the in-flight invocation.
    mVkEmu->setShuttingDown();

    // New lookups must not invoke the cleared callback.
    EXPECT_FALSE(mVkEmu->tryImportMissingResource(kHandleB));
    EXPECT_EQ(st.callsB.load(), 0);

    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.releaseA = true;
        st.cv.notify_all();
    }
    threadA.join();
    mVkEmu->setMissingResourceCallback(nullptr, nullptr);
    EXPECT_EQ(st.callsA.load(), 1);
}

TEST_F(VkEmulationBufferTransferTest, ReplaceMissingResourceCallbackClearsBeforeDraining) {
    constexpr uint32_t kHandleA = 274;
    constexpr uint32_t kHandleB = 275;
    constexpr uint32_t kHandleC = 276;

    struct ReplaceState {
        std::mutex mu;
        std::condition_variable cv;
        bool enteredA = false;
        bool releaseA = false;
        std::atomic<bool> replaceFinished{false};
        std::atomic<int> oldCalls{0};
        std::atomic<int> newCalls{0};
    } st;

    auto cbOld = [](void* userData, uint32_t handle) -> int {
        auto* s = static_cast<ReplaceState*>(userData);
        ++s->oldCalls;
        if (handle == kHandleA) {
            std::unique_lock<std::mutex> lock(s->mu);
            s->enteredA = true;
            s->cv.notify_all();
            s->cv.wait(lock, [s]() { return s->releaseA; });
        }
        return -ENOENT;
    };
    auto cbNew = [](void* userData, uint32_t) -> int {
        auto* s = static_cast<ReplaceState*>(userData);
        ++s->newCalls;
        return -ENOENT;
    };

    mVkEmu->setMissingResourceCallback(cbOld, &st);

    std::thread threadA([&]() { (void)mVkEmu->tryImportMissingResource(kHandleA); });
    std::thread replaceThread;
    struct Cleanup {
        ReplaceState& s;
        VkEmulation* vkEmu;
        std::thread& tA;
        std::thread& tReplace;
        ~Cleanup() {
            {
                std::lock_guard<std::mutex> lock(s.mu);
                s.releaseA = true;
                s.cv.notify_all();
            }
            if (tReplace.joinable()) {
                tReplace.join();
            }
            if (tA.joinable()) {
                tA.join();
            }
            vkEmu->setMissingResourceCallback(nullptr, nullptr);
        }
    } cleanup{st, mVkEmu.get(), threadA, replaceThread};

    {
        std::unique_lock<std::mutex> lock(st.mu);
        ASSERT_TRUE(st.cv.wait_for(lock, std::chrono::seconds(5), [&]() { return st.enteredA; }));
    }

    replaceThread = std::thread([&]() {
        mVkEmu->setMissingResourceCallback(cbNew, &st);
        st.replaceFinished.store(true);
    });

    // Wait until setMissingResourceCallback() has entered wait() and cleared cbOld, then confirm
    // cbNew is not invoked while cbOld is still in flight.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool observedCleared = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const int beforeOld = st.oldCalls.load();
        EXPECT_FALSE(mVkEmu->tryImportMissingResource(kHandleB));
        EXPECT_EQ(st.newCalls.load(), 0);
        if (st.oldCalls.load() == beforeOld) {
            observedCleared = true;
            break;
        }
        std::this_thread::yield();
    }
    EXPECT_TRUE(observedCleared);
    EXPECT_FALSE(st.replaceFinished.load());

    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.releaseA = true;
        st.cv.notify_all();
    }
    replaceThread.join();
    threadA.join();
    EXPECT_TRUE(st.replaceFinished.load());

    // Once the old callback has drained, cbNew is active.
    EXPECT_FALSE(mVkEmu->tryImportMissingResource(kHandleC));
    EXPECT_EQ(st.newCalls.load(), 1);
}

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
