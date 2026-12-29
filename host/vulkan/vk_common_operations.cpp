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
#include "vk_common_operations.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <cerrno>
#include <limits>
#include <vulkan/vk_enum_string_helper.h>

#include <glm/gtc/type_ptr.hpp>
#include <iomanip>
#include <limits>
#include <ostream>
#include <sstream>
#include <unordered_set>

#include "compositor_vk.h"
#include "gfxstream/Macros.h"
#include "gfxstream/Optional.h"
#include "gfxstream/Tracing.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/containers/Lookup.h"
#include "gfxstream/containers/StaticMap.h"
#include "gfxstream/host/display_operations.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/host/vm_operations.h"
#include "gfxstream/memory/SharedMemory.h"
#include "gfxstream/memory/UdmabufCreator.h"
#include "gfxstream/synchronization/Lock.h"
#include "gfxstream/system/System.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
#include "render-utils/Renderer.h"
#include "vk_decoder_global_state.h"
#include "vk_emulated_physical_device_memory.h"
#include "vk_format_utils.h"
#include "vulkan_dispatch.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <vulkan/vulkan_beta.h>  // for MoltenVK portability extensions
#endif

#if defined(__QNX__)
#include "platform_helper_qnx.h"
#endif

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

namespace gfxstream {
namespace host {
namespace vk {
namespace {

using gfxstream::base::AutoLock;
using gfxstream::base::kNullopt;
using gfxstream::base::Optional;
using gfxstream::base::StaticLock;
using gfxstream::base::StaticMap;
using gfxstream::base::UdmabufCreator;
using gfxstream::host::GfxstreamFormat;
using gfxstream::host::RepresentativeColorBufferMemoryTypeInfo;

constexpr size_t kPageBits = 12;
constexpr size_t kPageSize = 1u << kPageBits;
constexpr uint64_t kInternalFenceInitialTimeoutNs = 5ULL * 1000ULL * 1000ULL * 1000ULL;
constexpr uint64_t kInternalFenceRetryTimeoutNs = 10ULL * 1000ULL * 1000ULL * 1000ULL;
constexpr uint32_t kInternalFenceMaxRetries = 3u;

static std::optional<std::string> sMemoryLogPath = std::nullopt;

void recordQueueFamilyTransferBarrier(const VulkanDispatch* vk, VkCommandBuffer commandBuffer,
                                      VkImage image, VkImageAspectFlags aspectMask,
                                      VkImageLayout layout, uint32_t srcQueueFamilyIndex,
                                      uint32_t dstQueueFamilyIndex) {
    const VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = srcQueueFamilyIndex,
        .dstQueueFamilyIndex = dstQueueFamilyIndex,
        .image = image,
        .subresourceRange = {
            .aspectMask = aspectMask,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
}

static bool readbackFromR8G8B8A8WithFormatChange(const uint8_t* srcRgba, GfxstreamFormat dstFormat, int width,
                                 int height, void* outPixels) {
    if (dstFormat == GfxstreamFormat::R8G8B8_UNORM) {
        const int numPixels = width * height;
        auto* outPixelsBytes = static_cast<uint8_t*>(outPixels);
        for (int i = 0; i < numPixels; ++i) {
            outPixelsBytes[i * 3 + 0] = srcRgba[i * 4 + 0];
            outPixelsBytes[i * 3 + 1] = srcRgba[i * 4 + 1];
            outPixelsBytes[i * 3 + 2] = srcRgba[i * 4 + 2];
        }
        return true;
    } else if (dstFormat == GfxstreamFormat::R8G8B8A8_UNORM || dstFormat == GfxstreamFormat::R8G8B8X8_UNORM) {  // RGBA8 or RGBX8
        const uint64_t outPixelsSize = (uint64_t)width * height * 4;
        memcpy(outPixels, srcRgba, outPixelsSize);
        return true;
    } else {
        GFXSTREAM_ERROR("Unknown format requested");
        return false;
    }
}

// Resize an RGBA image using Bilinear Interpolation.
// TODO(b/462070386): temporary function to process readback data on the CPU, remove or move
// into image_utils once the image processing is done on the GPU for better performance.
static bool ResizeRGBAImage(const uint8_t* rgbaPixels, int w_old, int h_old, int w_new, int h_new,
                            std::vector<uint8_t>& resizedPixels) {
    if (w_new <= 0 || h_new <= 0 || w_old <= 0 || h_old <= 0) {
        return false;
    }

    auto getPixelIndex = [](int x, int y, int width) -> int64_t {
        return (static_cast<int64_t>(y) * width + x) * 4;
    };

    auto interpolateChannel = [](float x_frac, float y_frac, uint8_t q11, uint8_t q21, uint8_t q12,
                                uint8_t q22) {
        // Linear interpolation
        float r1 = q11 * (1.0f - x_frac) + q21 * x_frac;
        float r2 = q12 * (1.0f - x_frac) + q22 * x_frac;
        float result = r1 * (1.0f - y_frac) + r2 * y_frac;

        // Round and clamp the result
        return static_cast<uint8_t>(std::clamp(std::round(result), 0.0f, 255.0f));
    };

    resizedPixels.resize(static_cast<size_t>(w_new) * h_new * 4);

    float scale_x = static_cast<float>(w_old) / w_new;
    float scale_y = static_cast<float>(h_old) / h_new;

    for (int y_new = 0; y_new < h_new; ++y_new) {
        for (int x_new = 0; x_new < w_new; ++x_new) {
            float x = (x_new + 0.5f) * scale_x - 0.5f;
            float y = (y_new + 0.5f) * scale_y - 0.5f;
            int x1 = std::clamp( static_cast<int>(std::floor(x)), 0, w_old - 1);
            int y1 = std::clamp( static_cast<int>(std::floor(y)), 0, h_old - 1);
            int x2 = std::clamp(x1 + 1, 0, w_old - 1);
            int y2 = std::clamp(y1 + 1, 0, h_old - 1);

            // Weights for interpolation
            float x_frac = x - x1;
            float y_frac = y - y1;
            if (x1 == x2) x_frac = 0.0f;
            if (y1 == y2) y_frac = 0.0f;

            // Base indices
            int64_t idx11 = getPixelIndex(x1, y1, w_old);
            int64_t idx21 = getPixelIndex(x2, y1, w_old);
            int64_t idx12 = getPixelIndex(x1, y2, w_old);
            int64_t idx22 = getPixelIndex(x2, y2, w_old);

            // New pixel index
            int64_t pixelIndex = getPixelIndex(x_new, y_new, w_new);

            // 6. Interpolate each of the 4 channels (R, G, B, A)
            for (int c = 0; c < 4; ++c) {
                uint8_t q11 = rgbaPixels[idx11 + c];
                uint8_t q21 = rgbaPixels[idx21 + c];
                uint8_t q12 = rgbaPixels[idx12 + c];
                uint8_t q22 = rgbaPixels[idx22 + c];

                // Interpolate
                resizedPixels[pixelIndex + c] = interpolateChannel(x_frac, y_frac, q11, q21, q12, q22);
            }
        }
    }

    return true;
}

float rotationToDegrees(gfxstream::GFXSTREAM_ROTATION rotation) {
    switch (rotation) {
        case GFXSTREAM_ROTATION_0:
            return 0.0f;
        case GFXSTREAM_ROTATION_90:
            return 90.0f;
        case GFXSTREAM_ROTATION_180:
            return 180.0f;
        case GFXSTREAM_ROTATION_270:
            return 270.0f;
        default:
            return 0.0f;
    }
}

// Validates that external memory import is supported on the device and that an imported
// stream_renderer_handle carries a handle type compatible with the active device
// externalMemoryMode/supportsDmaBuf and a non-sentinel OS handle value.
bool validateImportHandle(const char* resourceLabel, uint32_t resourceHandle,
                          const struct ::stream_renderer_handle* importHandle,
                          bool supportsExternalMemoryImport,
                          ExternalMemory::Mode externalMemoryMode, bool supportsDmaBuf) {
    if (!supportsExternalMemoryImport) {
        GFXSTREAM_ERROR("Failed to import %s %u: device does not support external memory import.",
                        resourceLabel, resourceHandle);
        return false;
    }
#ifdef _WIN32
    (void)supportsDmaBuf;
    const uint32_t handleType = importHandle->handle_type;
    if (handleType == STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32) {
        if (externalMemoryMode != ExternalMemory::Mode::OpaqueWin32) {
            GFXSTREAM_ERROR(
                "Failed to import %s %u: OPAQUE_WIN32 handle incompatible with external memory "
                "mode %s.",
                resourceLabel, resourceHandle, ExternalMemory::to_string(externalMemoryMode));
            return false;
        }
    } else {
        GFXSTREAM_ERROR("Failed to import %s %u: unsupported handle_type %u.", resourceLabel,
                        resourceHandle, handleType);
        return false;
    }
    if (importHandle->os_handle == 0 || importHandle->os_handle == -1) {
        GFXSTREAM_ERROR("Failed to import %s %u: invalid os_handle %lld.", resourceLabel,
                        resourceHandle, static_cast<long long>(importHandle->os_handle));
        return false;
    }
#else
    const uint32_t handleType = importHandle->handle_type;
    if (handleType == STREAM_HANDLE_TYPE_MEM_OPAQUE_FD) {
        // Only OpaqueFd and DmaBuf modes guarantee VK_KHR_external_memory_fd with OPAQUE_FD
        // support; AndroidAHB mode uses AHB / DMA-BUF handle types downstream.
        if (externalMemoryMode != ExternalMemory::Mode::OpaqueFd &&
            externalMemoryMode != ExternalMemory::Mode::DmaBuf) {
            GFXSTREAM_ERROR(
                "Failed to import %s %u: OPAQUE_FD handle incompatible with external memory mode "
                "%s.",
                resourceLabel, resourceHandle, ExternalMemory::to_string(externalMemoryMode));
            return false;
        }
    } else if (handleType == STREAM_HANDLE_TYPE_MEM_DMABUF) {
        const bool dmaBufModeSupported =
            externalMemoryMode == ExternalMemory::Mode::DmaBuf ||
            ((externalMemoryMode == ExternalMemory::Mode::OpaqueFd ||
              externalMemoryMode == ExternalMemory::Mode::AndroidAHB) &&
             supportsDmaBuf);
        if (!dmaBufModeSupported) {
            GFXSTREAM_ERROR(
                "Failed to import %s %u: DMA_BUF handle requires VK_EXT_external_memory_dma_buf "
                "(mode=%s, supportsDmaBuf=%d).",
                resourceLabel, resourceHandle, ExternalMemory::to_string(externalMemoryMode),
                supportsDmaBuf ? 1 : 0);
            return false;
        }
    } else {
        GFXSTREAM_ERROR("Failed to import %s %u: unsupported handle_type %u.", resourceLabel,
                        resourceHandle, handleType);
        return false;
    }
    if (importHandle->os_handle < 0 || importHandle->os_handle > std::numeric_limits<int>::max()) {
        GFXSTREAM_ERROR("Failed to import %s %u: invalid os_handle %lld.", resourceLabel,
                        resourceHandle, static_cast<long long>(importHandle->os_handle));
        return false;
    }
#endif
    return true;
}

// Maps a stream_renderer_handle handle_type to the corresponding Vulkan external memory bit
// required on VkExternalMemory{Buffer,Image}CreateInfo::handleTypes.
VkExternalMemoryHandleTypeFlags getVkExternalMemoryHandleType(uint32_t streamHandleType) {
#ifdef _WIN32
    (void)streamHandleType;
    return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#else
    return (streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF)
               ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
               : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif
}

// Shared usage mask for host Buffer VkBuffers so exported and cross-process imported buffers have
// identical VkBufferCreateInfo::usage (required for dedicated imports, VUID 01877 / 01879).
constexpr VkBufferUsageFlags kDefaultVkBufferUsageFlags =
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

}  // namespace

std::optional<ExternalHandleInfo> dupExternalMemory(std::optional<ExternalHandleInfo> handleInfo) {
    if (!handleInfo) {
        GFXSTREAM_ERROR(
            "dupExternalMemory: No external memory handle info provided to duplicate the external "
            "memory");
        return std::nullopt;
    }
#if defined(_WIN32)
    auto myProcessHandle = GetCurrentProcess();
    HANDLE res = nullptr;
    if (!DuplicateHandle(myProcessHandle,
                         static_cast<HANDLE>(reinterpret_cast<void*>(
                             handleInfo->handle)),  // source process and handle
                         myProcessHandle, &res,     // target process and pointer to handle
                         0 /* desired access (ignored) */, true /* inherit */,
                         DUPLICATE_SAME_ACCESS /* same access option */)) {
        GFXSTREAM_ERROR("dupExternalMemory: DuplicateHandle failed for handle 0x%llx (error=%lu).",
                        static_cast<unsigned long long>(handleInfo->handle), GetLastError());
        return std::nullopt;
    }
    return ExternalHandleInfo{
        .handle = reinterpret_cast<ExternalHandleType>(res),
        .streamHandleType = handleInfo->streamHandleType,
    };
#else
    if (handleInfo->streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB) {
#if defined(__ANDROID__)
        auto* ahb = reinterpret_cast<AHardwareBuffer*>(static_cast<uintptr_t>(handleInfo->handle));
        if (!PlatformTraitAhb{}.dupDescriptor(ahb)) {
            GFXSTREAM_ERROR("dupExternalMemory: null AHardwareBuffer handle");
            return std::nullopt;
        }
#endif
        return ExternalHandleInfo{
            .handle = handleInfo->handle,
            .streamHandleType = handleInfo->streamHandleType,
        };
    }
    if (handleInfo->handle < 0 || handleInfo->handle > std::numeric_limits<int>::max()) {
        GFXSTREAM_ERROR("dupExternalMemory: invalid fd %" PRId64 " for streamHandleType 0x%x",
                        static_cast<int64_t>(handleInfo->handle), handleInfo->streamHandleType);
        return std::nullopt;
    }
    const ExternalHandleType duped = handleInfo->dupFd();
    if (duped < 0) {
        GFXSTREAM_ERROR("dupExternalMemory: dup(%" PRId64 ") failed for streamHandleType 0x%x: %s",
                        static_cast<int64_t>(handleInfo->handle), handleInfo->streamHandleType,
                        strerror(errno));
        return std::nullopt;
    }
    return ExternalHandleInfo{
        .handle = duped,
        .streamHandleType = handleInfo->streamHandleType,
    };
#endif
}

bool getStagingMemoryTypeIndex(VulkanDispatch* vk, VkDevice device,
                               const VkPhysicalDeviceMemoryProperties* memProps,
                               const VkMemoryRequirements& memReqs,
                               uint32_t* typeIndex) {
    // To be a staging buffer, we need to allow CPU read/write access.
    // Thus, we need the memory type index both to be host visible
    // and to be supported in the memory requirements of the buffer.
    bool foundSuitableStagingMemoryType = false;
    uint32_t stagingMemoryTypeIndex = 0;

    for (uint32_t i = 0; i < memProps->memoryTypeCount; ++i) {
        const auto& typeInfo = memProps->memoryTypes[i];
        bool hostVisible = typeInfo.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        bool hostCached = typeInfo.propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        bool allowedInBuffer = (1 << i) & memReqs.memoryTypeBits;
        if (hostVisible && hostCached && allowedInBuffer) {
            foundSuitableStagingMemoryType = true;
            stagingMemoryTypeIndex = i;
            break;
        }
    }

    // If the previous loop failed, try to accept a type that is not HOST_CACHED.
    if (!foundSuitableStagingMemoryType) {
        for (uint32_t i = 0; i < memProps->memoryTypeCount; ++i) {
            const auto& typeInfo = memProps->memoryTypes[i];
            bool hostVisible = typeInfo.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            bool allowedInBuffer = (1 << i) & memReqs.memoryTypeBits;
            if (hostVisible && allowedInBuffer) {
                GFXSTREAM_ERROR("Warning: using non-cached HOST_VISIBLE type for staging memory");
                foundSuitableStagingMemoryType = true;
                stagingMemoryTypeIndex = i;
                break;
            }
        }
    }

    if (!foundSuitableStagingMemoryType) {
        std::stringstream ss;
        ss << "Could not find suitable memory type index "
           << "for staging buffer. Memory type bits: " << std::hex << memReqs.memoryTypeBits << "\n"
           << "Available host visible memory type indices:"
           << "\n";
        for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; ++i) {
            if (memProps->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                ss << "Host visible memory type index: %u" << i << "\n";
            }
            if (memProps->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
                ss << "Host cached memory type index: %u" << i << "\n";
            }
        }

        GFXSTREAM_ERROR("Error: %s", ss.str().c_str());

        return false;
    }

    *typeIndex = stagingMemoryTypeIndex;

    return true;
}

bool VkEmulation::StagingBuffer::create(VulkanDispatch* vk, VkDevice device,
                                            const VkPhysicalDeviceMemoryProperties* memProps,
                                            const DebugUtilsHelper& debugUtilsHelper,
                                            const VkDeviceSize size) {
    VkBufferCreateInfo bufCi = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        0,
        0,
        size,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        VK_SHARING_MODE_EXCLUSIVE,
        0,
        nullptr,
    };

    VkResult bufCreateRes = vk->vkCreateBuffer(device, &bufCi, nullptr, &mBuffer);
    if (bufCreateRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create staging buffer. Error: %s [%d].",
                        string_VkResult(bufCreateRes), bufCreateRes);
        return false;
    }

    VkMemoryRequirements memReqs;
    vk->vkGetBufferMemoryRequirements(device, mBuffer, &memReqs);

    mAllocationSize = memReqs.size;

    uint32_t typeIndex = 0;
    if (!getStagingMemoryTypeIndex(vk, device, memProps, memReqs, &typeIndex)) {
        GFXSTREAM_ERROR("Failed to determine staging memory type index.");
        return false;
    }

    GFXSTREAM_VERBOSE("%s: selected memory type index = %d, propertyFlags = %d, heapIndex = %d",
                      __func__, typeIndex, memProps->memoryTypes[typeIndex].propertyFlags,
                      memProps->memoryTypes[typeIndex].heapIndex);

    if (!((1 << typeIndex) & memReqs.memoryTypeBits)) {
        GFXSTREAM_ERROR(
            "Failed: Inconsistent determination of memory type index for staging buffer");
        return false;
    }

    const VkMemoryType& memType = memProps->memoryTypes[typeIndex];
    if ((memType.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
        GFXSTREAM_ERROR("Failed: Could not select host visible memory for staging buffer");
        return false;
    }

    // Non-host coherent memory would require manual flush/invalidate
    mIsHostCoherent = (memType.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

    VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = nullptr,
        .allocationSize = mAllocationSize,
        .memoryTypeIndex = typeIndex,
    };

    VkResult allocRes = vk->vkAllocateMemory(device, &allocInfo, nullptr, &mMemory);
    if (allocRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: failed in vkAllocateMemory: %s [%d]", __func__,
                        string_VkResult(allocRes), allocRes);
        return false;
    }

    VkResult mapRes = vk->vkMapMemory(device, mMemory, 0, VK_WHOLE_SIZE, 0, &mMappedPtr);
    if (mapRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: failed in vkMapMemory: %s", __func__, string_VkResult(mapRes));
        return false;
    }

    VkResult stagingBufferBindRes = vk->vkBindBufferMemory(device, mBuffer, mMemory, 0);

    if (stagingBufferBindRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to bind memory for staging buffer. Error %s.",
                        string_VkResult(stagingBufferBindRes));
        return false;
    }

    debugUtilsHelper.addDebugLabel(mMemory, "AEMU_StagingBufferMemory");
    debugUtilsHelper.addDebugLabel(mBuffer, "AEMU_StagingBuffer");

    return true;
}

void VkEmulation::StagingBuffer::destroy(VulkanDispatch* vk, VkDevice device) {
    if (!vk || device == VK_NULL_HANDLE) {
        GFXSTREAM_WARNING("StagingBuffer::destroy: invalid parameters");
        return;
    }
    if (mMappedPtr) {
        vk->vkUnmapMemory(device, mMemory);
        mMappedPtr = nullptr;
    }
    if (mBuffer != VK_NULL_HANDLE) {
        vk->vkDestroyBuffer(device, mBuffer, nullptr);
        mBuffer = VK_NULL_HANDLE;
    }
    if (mMemory != VK_NULL_HANDLE) {
        vk->vkFreeMemory(device, mMemory, nullptr);
        mMemory = VK_NULL_HANDLE;
    }
}

ExternalMemory::Mode VkEmulation::getExternalMemoryMode() const {
    if (mDeviceInfo.externalMemoryMode == ExternalMemory::Mode::Unknown) {
        GFXSTREAM_FATAL("%s called before setting up external memory mode!", __func__);
    }
    return mDeviceInfo.externalMemoryMode;
}

VkExternalMemoryHandleTypeFlagBits VkEmulation::getDefaultExternalMemoryHandleType() {
    return ExternalMemory::getHandleType(mDeviceInfo.externalMemoryMode);
}

VkExternalMemoryHandleTypeFlagBits VkEmulation::getExternalMemoryHandleTypeForFormat(
    VkFormat format) const {
    return mImageSupportInfo.GetExternalHandleType(resolveAhbFormat(format));
}

std::optional<VkImageTiling> VkEmulation::getDmaBufFallbackTilingForFormat(VkFormat format) const {
    const ImageSupportInfo* info = mImageSupportInfo.GetPreferredSupportedInfo(
        resolveAhbFormat(format), VK_IMAGE_TILING_LINEAR, /*allowLinearFallback=*/true);
    if (!info || info->externalHandleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        return std::nullopt;
    }
    return info->tiling;
}

void VkEmulation::appendExternalMemoryModeDeviceExtensions(
    std::vector<const char*>& outDeviceExtensions) {
    if (supportsExternalMemory()) {
        ExternalMemory::getDeviceExtensionsForMode(mDeviceInfo.externalMemoryMode,
                                                   outDeviceExtensions);

#if defined(__APPLE__)
        // TODO(b/433496880) Support for this extension is checked separately
        // and the moltenvk path will be removed later on
        if (mInstanceSupportsMoltenVK) {
            outDeviceExtensions.push_back(VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
        }
#endif
    }
}

// Vulkan driverVersions are bit-shift packs of their dotted versions
// For example, nvidia driverversion 1934229504 unpacks to 461.40
// note: while this is equivalent to VkPhysicalDeviceDriverProperties.driverInfo on NVIDIA,
// on intel that value is simply "Intel driver".
static std::string decodeDriverVersion(uint32_t vendorId, uint32_t driverVersion) {
    std::stringstream result;
    switch (vendorId) {
        case 0x10DE: {
            // Nvidia. E.g. driverVersion = 1934229504(0x734a0000) maps to 461.40
            uint32_t major = driverVersion >> 22;
            uint32_t minor = (driverVersion >> 14) & 0xff;
            uint32_t build = (driverVersion >> 6) & 0xff;
            uint32_t revision = driverVersion & 0x3f;
            result << major << '.' << minor << '.' << build << '.' << revision;
            break;
        }
        case 0x8086: {
            // Intel. E.g. driverVersion = 1647866(0x1924fa) maps to 100.9466 (27.20.100.9466)
            uint32_t high = driverVersion >> 14;
            uint32_t low = driverVersion & 0x3fff;
            result << high << '.' << low;
            break;
        }
        case 0x002:  // amd
        default: {
            uint32_t major = VK_API_VERSION_MAJOR(driverVersion);
            uint32_t minor = VK_API_VERSION_MINOR(driverVersion);
            uint32_t patch = VK_API_VERSION_PATCH(driverVersion);
            result << major << "." << minor << "." << patch;
            break;
        }
    }
    return result.str();
}

// Checks if the user enforced a specific GPU, it can be done via index or name.
// Otherwise try to find the best device with discrete GPU and high vulkan API level.
// Scoring of the devices is done by some implicit choices based on known driver
// quality, stability and performance issues of current GPUs.
// Only one Vulkan device is selected; this makes things simple for now, but we
// could consider utilizing multiple devices in use cases that make sense.
int VkEmulation::getSelectedGpuIndex(
    const std::vector<VkEmulation::DeviceSupportInfo>& deviceInfos) {
    const int physicalDeviceCount = deviceInfos.size();
    if (physicalDeviceCount == 1) {
        return 0;
    }

    if (!mInstanceSupportsGetPhysicalDeviceProperties2) {
        // If we don't support physical device ID properties, pick the first physical device
        GFXSTREAM_WARNING("Instance doesn't support '%s', picking the first physical device",
                          VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        return 0;
    }

    const char* EnvVarSelectGpu = "ANDROID_EMU_VK_SELECT_GPU";
    std::string enforcedGpuStr = gfxstream::base::getEnvironmentVariable(EnvVarSelectGpu);
    int enforceGpuIndex = -1;
    if (enforcedGpuStr.size()) {
        GFXSTREAM_INFO("%s is set to %s", EnvVarSelectGpu, enforcedGpuStr.c_str());

        if (enforcedGpuStr[0] == '0') {
            enforceGpuIndex = 0;
        } else {
            enforceGpuIndex = (atoi(enforcedGpuStr.c_str()));
            if (enforceGpuIndex == 0) {
                // Could not convert to an integer, try searching with device name
                // Do the comparison case insensitive as vendor names don't have consistency
                enforceGpuIndex = -1;
                std::transform(enforcedGpuStr.begin(), enforcedGpuStr.end(), enforcedGpuStr.begin(),
                               [](unsigned char c) { return std::tolower(c); });

                for (int i = 0; i < physicalDeviceCount; ++i) {
                    std::string deviceName = std::string(deviceInfos[i].physdevProps.deviceName);
                    std::transform(deviceName.begin(), deviceName.end(), deviceName.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
                    GFXSTREAM_INFO("Physical device [%d] = %s", i, deviceName.c_str());

                    if (deviceName.find(enforcedGpuStr) != std::string::npos) {
                        enforceGpuIndex = i;
                    }
                }
            }
        }

        if (enforceGpuIndex != -1 && enforceGpuIndex >= 0 && enforceGpuIndex < (int)deviceInfos.size()) {
            GFXSTREAM_INFO("Selecting GPU (%s) at index %d.",
                           deviceInfos[enforceGpuIndex].physdevProps.deviceName, enforceGpuIndex);
        } else {
            GFXSTREAM_WARNING("Could not select the GPU with ANDROID_EMU_VK_GPU_SELECT.");
            enforceGpuIndex = -1;
        }
    }

    if (enforceGpuIndex != -1) {
        return enforceGpuIndex;
    }

    // If there are multiple devices, and none of them are enforced to use,
    // score each device and select the best
    int selectedGpuIndex = 0;
    auto getDeviceScore = [](const VkEmulation::DeviceSupportInfo& deviceInfo) {
        uint32_t deviceScore = 0;
        if (!deviceInfo.hasGraphicsQueueFamily) {
            // Not supporting graphics, cannot be used.
            return deviceScore;
        }

        // Matches the ordering in VkPhysicalDeviceType
        const uint32_t deviceTypeScoreTable[] = {
            100,   // VK_PHYSICAL_DEVICE_TYPE_OTHER = 0,
            1000,  // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU = 1,
            2000,  // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU = 2,
            500,   // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU = 3,
            600,   // VK_PHYSICAL_DEVICE_TYPE_CPU = 4,
        };

        // Prefer discrete GPUs, then integrated and then others..
        const int deviceType = deviceInfo.physdevProps.deviceType;
        deviceScore += deviceTypeScoreTable[deviceType];

        // Prefer higher level of Vulkan API support, restrict version numbers to
        // common limits to ensure an always increasing scoring change
        const uint32_t major = VK_API_VERSION_MAJOR(deviceInfo.physdevProps.apiVersion);
        const uint32_t minor = VK_API_VERSION_MINOR(deviceInfo.physdevProps.apiVersion);
        const uint32_t patch = VK_API_VERSION_PATCH(deviceInfo.physdevProps.apiVersion);
        deviceScore += major * 5000 + std::min(minor, 10u) * 500 + std::min(patch, 400u);

        return deviceScore;
    };

    uint32_t maxScore = 0;
    for (int i = 0; i < physicalDeviceCount; ++i) {
        const uint32_t score = getDeviceScore(deviceInfos[i]);
        GFXSTREAM_DEBUG("Device selection score for '%s' = %d",
                        deviceInfos[i].physdevProps.deviceName, score);
        if (score > maxScore) {
            selectedGpuIndex = i;
            maxScore = score;
        }
    }

    return selectedGpuIndex;
}

std::unique_ptr<VkEmulation> VkEmulation::create(VulkanDispatch* gvk,
                                                 gfxstream::host::GlobalState* globalState,
                                                 const gfxstream::host::FeatureSet& features) {
    if (!vkDispatchValid(gvk)) {
        GFXSTREAM_ERROR("Dispatch is invalid.");
        return nullptr;
    }

    std::unique_ptr<VkEmulation> emulation(new VkEmulation());

    std::lock_guard<std::mutex> lock(emulation->mMutex);

    emulation->m_globalState = globalState;
    emulation->mGvk = gvk;
    emulation->mFeatures = features;
    auto vvlConfig = VVLConfiguration::parse(features);
    if (vvlConfig.getBehavior() != VVLBehavior::None) {
        emulation->mVVLConfig.emplace(std::move(vvlConfig));
    }

    std::vector<const char*> getPhysicalDeviceProperties2InstanceExtNames = {
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
    };
    std::vector<const char*> externalMemoryInstanceExtNames = {
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
    };

    std::vector<const char*> externalSemaphoreInstanceExtNames = {
        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
    };

    std::vector<const char*> externalFenceInstanceExtNames = {
        VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
    };

    std::vector<const char*> surfaceInstanceExtNames = {
        VK_KHR_SURFACE_EXTENSION_NAME,
    };

#ifdef __APPLE__
    std::vector<const char*> moltenVkDeviceExtNames = {
        VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    };
    std::vector<const char*> portabilityEnumerationNames = {
        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
    };
#endif

    std::vector<VkExtensionProperties>& instanceExts = emulation->mInstanceExtensions;
    uint32_t instanceExtCount = 0;
    gvk->vkEnumerateInstanceExtensionProperties(nullptr, &instanceExtCount, nullptr);
    instanceExts.resize(instanceExtCount);
    gvk->vkEnumerateInstanceExtensionProperties(nullptr, &instanceExtCount, instanceExts.data());

    bool getPhysicalDeviceProperties2Supported =
        vk_util::extensionsSupported(instanceExts, getPhysicalDeviceProperties2InstanceExtNames);
    bool externalMemoryCapabilitiesSupported = getPhysicalDeviceProperties2Supported &&
        vk_util::extensionsSupported(instanceExts, externalMemoryInstanceExtNames);
    bool externalSemaphoreCapabilitiesSupported = getPhysicalDeviceProperties2Supported &&
        vk_util::extensionsSupported(instanceExts, externalSemaphoreInstanceExtNames);
    bool externalFenceCapabilitiesSupported = getPhysicalDeviceProperties2Supported &&
        vk_util::extensionsSupported(instanceExts, externalFenceInstanceExtNames);
    bool surfaceSupported = vk_util::extensionsSupported(instanceExts, surfaceInstanceExtNames);
#if defined(__APPLE__)
    const std::string vulkanIcd = gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD");
    const bool useMoltenVK = (vulkanIcd == "moltenvk");
    const bool usePortabilityEnumeration =
        vk_util::extensionsSupported(instanceExts, portabilityEnumerationNames);
#endif

    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pNext = 0,
        .pApplicationName = "AEMU",
        .applicationVersion = 1,
        .pEngineName = "AEMU",
        .engineVersion = 1,
        .apiVersion = VK_MAKE_VERSION(1, 0, 0),
    };

    VkInstanceCreateInfo instCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = 0,
        .ppEnabledLayerNames = nullptr,
        .enabledExtensionCount = 0,
        .ppEnabledExtensionNames = nullptr,
    };

    std::unordered_set<std::string> selectedInstanceExtensionNames;

    const bool debugUtilsSupported =
        vk_util::extensionSupported(instanceExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    const bool debugUtilsRequested = emulation->mFeatures.VulkanDebugUtils.enabled();
    const bool debugUtilsAvailableAndRequested = debugUtilsSupported && debugUtilsRequested;
    if (debugUtilsAvailableAndRequested) {
        selectedInstanceExtensionNames.emplace(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    } else if (debugUtilsRequested) {
        GFXSTREAM_WARNING("VulkanDebugUtils requested, but '%' extension is not supported.",
                          VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    if (getPhysicalDeviceProperties2Supported) {
        for (auto extension : getPhysicalDeviceProperties2InstanceExtNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

    if (externalSemaphoreCapabilitiesSupported) {
        for (auto extension : externalMemoryInstanceExtNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

    if (externalFenceCapabilitiesSupported) {
        for (auto extension : externalSemaphoreInstanceExtNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

    if (externalMemoryCapabilitiesSupported) {
        for (auto extension : externalFenceInstanceExtNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

    if (surfaceSupported) {
        for (auto extension : surfaceInstanceExtNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

    if (emulation->mFeatures.VulkanNativeSwapchain.enabled()) {
        for (auto extension : SwapChainStateVk::getRequiredInstanceExtensions()) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }

#if defined(__APPLE__)
    if (usePortabilityEnumeration) {
        GFXSTREAM_INFO("Enabling Vulkan portability.");
        instCi.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        for (auto extension : portabilityEnumerationNames) {
            selectedInstanceExtensionNames.emplace(extension);
        }
    }
#endif

    std::vector<const char*> selectedInstanceExtensionNamesC;
    selectedInstanceExtensionNamesC.reserve(selectedInstanceExtensionNames.size());
    for (const std::string& name : selectedInstanceExtensionNames) {
        selectedInstanceExtensionNamesC.push_back(name.c_str());
    }

    instCi.enabledExtensionCount = static_cast<uint32_t>(selectedInstanceExtensionNamesC.size());
    instCi.ppEnabledExtensionNames = selectedInstanceExtensionNamesC.data();

    // Can we know instance version early?
    uint32_t maxInstanceVersion = VK_VERSION_1_0;
    if (gvk->vkEnumerateInstanceVersion) {
        VkResult res = gvk->vkEnumerateInstanceVersion(&maxInstanceVersion);
        GFXSTREAM_DEBUG("Global loader has instance version = %d.%d.%d",
                    VK_API_VERSION_MAJOR(maxInstanceVersion),
                    VK_API_VERSION_MINOR(maxInstanceVersion),
                    VK_API_VERSION_PATCH(maxInstanceVersion));
        if (VK_SUCCESS == res) {
            if (maxInstanceVersion >= VK_MAKE_VERSION(1, 1, 0)) {
                GFXSTREAM_DEBUG("global loader has vkEnumerateInstanceVersion returning >= 1.1.");
                appInfo.apiVersion = VK_MAKE_VERSION(1, 1, 0);
            }
        }
    }
#ifdef CONFIG_AEMU
    // This probably won't work for any vulkan apps, and should not be chosen with the auto gpu
    // selection system, but provide a warning in case the user enforces an old vulkan driver.
    if (maxInstanceVersion == VK_VERSION_1_0) {
        GFXSTREAM_ERROR(
            "Selected Vulkan driver only supports Vulkan 1.0, Android Emulator is not fully "
            "supported. Please update your drivers or use software rendering.");
    }
#endif

    GFXSTREAM_DEBUG("Creating an instance, asking for version %d.%d.%d ...",
                    VK_API_VERSION_MAJOR(appInfo.apiVersion),
                    VK_API_VERSION_MINOR(appInfo.apiVersion),
                    VK_API_VERSION_PATCH(appInfo.apiVersion));

    VkResult res = gvk->vkCreateInstance(&instCi, nullptr, &emulation->mInstance);
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create Vulkan instance. Error %s.", string_VkResult(res));
        if (res == VK_ERROR_EXTENSION_NOT_PRESENT) {
            for (const char* ext : selectedInstanceExtensionNamesC) {
                GFXSTREAM_ERROR("%s - %sSUPPORTED", ext,
                                (vk_util::extensionSupported(instanceExts, ext) ? "" : "UN"));
            }
        }
        return nullptr;
    }

    // Create instance level dispatch.
    emulation->mIvk = new VulkanDispatch();
    init_vulkan_dispatch_from_instance(gvk, emulation->mInstance, emulation->mIvk);

    auto ivk = emulation->mIvk;
    if (!vulkan_dispatch_check_instance_VK_BASE_VERSION_1_0(ivk)) {
        GFXSTREAM_ERROR("Warning: Vulkan 1.0 APIs missing from instance");
    }

    if (ivk->vkEnumerateInstanceVersion) {
        uint32_t instanceVersion;
        VkResult enumInstanceRes = ivk->vkEnumerateInstanceVersion(&instanceVersion);
        if ((VK_SUCCESS == enumInstanceRes) && instanceVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            if (!vulkan_dispatch_check_instance_VK_BASE_VERSION_1_1(ivk)) {
                GFXSTREAM_ERROR("Warning: Vulkan 1.1 APIs missing from instance (1st try)");
            }
        }
        if (instanceVersion > maxInstanceVersion) {
            maxInstanceVersion = instanceVersion;
        }

        if (appInfo.apiVersion < VK_MAKE_VERSION(1, 1, 0) &&
            instanceVersion >= VK_MAKE_VERSION(1, 1, 0)) {
            GFXSTREAM_DEBUG("Found out that we can create a higher version instance.");
            appInfo.apiVersion = VK_MAKE_VERSION(1, 1, 0);

            ivk->vkDestroyInstance(emulation->mInstance, nullptr);
            emulation->mInstance = VK_NULL_HANDLE;

            res = gvk->vkCreateInstance(&instCi, nullptr, &emulation->mInstance);
            if (res != VK_SUCCESS) {
                GFXSTREAM_ERROR("Failed to create Vulkan 1.1 instance. Error %s.", string_VkResult(res));
                return nullptr;
            }

            init_vulkan_dispatch_from_instance(gvk, emulation->mInstance, emulation->mIvk);

            GFXSTREAM_DEBUG("Created Vulkan 1.1 instance on second try.");

            if (!vulkan_dispatch_check_instance_VK_BASE_VERSION_1_1(ivk)) {
                GFXSTREAM_ERROR("Warning: Vulkan 1.1 APIs missing from instance (2nd try)");
            }
        }
    }

    emulation->mVulkanApiVersionInUse = appInfo.apiVersion;
    emulation->mVulkanInstanceVersion = maxInstanceVersion;

    // https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkPhysicalDeviceIDProperties.html
    // Provided by VK_VERSION_1_1, or VK_KHR_external_fence_capabilities, VK_KHR_external_memory_capabilities,
    // VK_KHR_external_semaphore_capabilities
    emulation->mInstanceSupportsPhysicalDeviceIDProperties = externalFenceCapabilitiesSupported ||
                                                             externalMemoryCapabilitiesSupported ||
                                                             externalSemaphoreCapabilitiesSupported;

    emulation->mInstanceSupportsGetPhysicalDeviceProperties2 =
        getPhysicalDeviceProperties2Supported;
    emulation->mInstanceSupportsExternalMemoryCapabilities = externalMemoryCapabilitiesSupported;
    emulation->mInstanceSupportsExternalSemaphoreCapabilities =
        externalSemaphoreCapabilitiesSupported;
    emulation->mInstanceSupportsExternalFenceCapabilities = externalFenceCapabilitiesSupported;
    emulation->mInstanceSupportsSurface = surfaceSupported;
#if defined(__APPLE__)
    emulation->mInstanceSupportsMoltenVK = useMoltenVK;
    emulation->mInstanceSupportsPortabilityEnumeration = usePortabilityEnumeration;
#endif

    if (emulation->mInstanceSupportsGetPhysicalDeviceProperties2) {
        emulation->mGetImageFormatProperties2Func = vk_util::getVkInstanceProcAddrWithFallback<
            vk_util::vk_fn_info::GetPhysicalDeviceImageFormatProperties2>(
            {ivk->vkGetInstanceProcAddr, gvk->vkGetInstanceProcAddr}, emulation->mInstance);
        emulation->mGetPhysicalDeviceProperties2Func = vk_util::getVkInstanceProcAddrWithFallback<
            vk_util::vk_fn_info::GetPhysicalDeviceProperties2>(
            {ivk->vkGetInstanceProcAddr, gvk->vkGetInstanceProcAddr}, emulation->mInstance);
        emulation->mGetPhysicalDeviceFeatures2Func = vk_util::getVkInstanceProcAddrWithFallback<
            vk_util::vk_fn_info::GetPhysicalDeviceFeatures2>(
            {ivk->vkGetInstanceProcAddr, gvk->vkGetInstanceProcAddr}, emulation->mInstance);

        if (!emulation->mGetPhysicalDeviceProperties2Func) {
            GFXSTREAM_ERROR(
                "Warning: device claims to support ID properties "
                "but vkGetPhysicalDeviceProperties2 could not be found");
        }
    }


    uint32_t physicalDeviceCount = 0;
    ivk->vkEnumeratePhysicalDevices(emulation->mInstance, &physicalDeviceCount, nullptr);
    std::vector<VkPhysicalDevice> physicalDevices(physicalDeviceCount);
    ivk->vkEnumeratePhysicalDevices(emulation->mInstance, &physicalDeviceCount,
                                    physicalDevices.data());

    GFXSTREAM_DEBUG("Found %d Vulkan physical device(s).", physicalDeviceCount);

    if (physicalDeviceCount == 0) {
        GFXSTREAM_FATAL("No physical devices available.");
    }

    std::vector<DeviceSupportInfo> deviceInfos(physicalDeviceCount);

    for (uint32_t i = 0; i < physicalDeviceCount; ++i) {
        ivk->vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceInfos[i].physdevProps);

        GFXSTREAM_DEBUG("Considering Vulkan physical device %d : %s", i,
                        deviceInfos[i].physdevProps.deviceName);

        // It's easier to figure out the staging buffer along with
        // external memories if we have the memory properties on hand.
        ivk->vkGetPhysicalDeviceMemoryProperties(physicalDevices[i], &deviceInfos[i].memProps);

        uint32_t deviceExtensionCount = 0;
        ivk->vkEnumerateDeviceExtensionProperties(physicalDevices[i], nullptr,
                                                  &deviceExtensionCount, nullptr);
        std::vector<VkExtensionProperties>& deviceExts = deviceInfos[i].extensions;
        deviceExts.resize(deviceExtensionCount);
        ivk->vkEnumerateDeviceExtensionProperties(physicalDevices[i], nullptr,
                                                  &deviceExtensionCount, deviceExts.data());

        deviceInfos[i].externalMemoryMode = ExternalMemory::calculateMode(
            deviceExts, deviceInfos[i].memProps, features.VulkanExternalMemoryMode.getValue());

        deviceInfos[i].supportsExternalMemoryImport = false;
        deviceInfos[i].supportsExternalMemoryExport = false;
        deviceInfos[i].glInteropSupported = 0;  // set later

#if defined(__APPLE__)
        if (useMoltenVK && !vk_util::extensionsSupported(deviceExts, moltenVkDeviceExtNames)) {
            GFXSTREAM_ERROR("MoltenVK enabled but necessary device extensions are not supported.");
            return nullptr;
        }
#endif

        if (emulation->mInstanceSupportsExternalMemoryCapabilities &&
            deviceInfos[i].externalMemoryMode != ExternalMemory::Mode::NotSupported) {
            std::vector<const char*> externalMemoryDeviceExtNames;
            ExternalMemory::getDeviceExtensionsForMode(
                deviceInfos[i].externalMemoryMode, externalMemoryDeviceExtNames);

            deviceInfos[i].supportsExternalMemoryExport =
                deviceInfos[i].supportsExternalMemoryImport =
                    vk_util::extensionsSupported(deviceExts, externalMemoryDeviceExtNames);

            // External memory export not supported by VK_QNX_external_memory_screen_buffer
            if (deviceInfos[i].externalMemoryMode == ExternalMemory::Mode::QnxScreenBuffer) {
                deviceInfos[i].supportsExternalMemoryExport = false;
            }

        }

        if (emulation->mInstanceSupportsGetPhysicalDeviceProperties2) {
            deviceInfos[i].supportsDriverProperties =
                vk_util::extensionSupported(deviceExts, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME) ||
                (deviceInfos[i].physdevProps.apiVersion >= VK_API_VERSION_1_2);
            deviceInfos[i].supportsExternalMemoryHostProps =
                vk_util::extensionSupported(deviceExts, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);

            VkPhysicalDeviceProperties2 deviceProps = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR,
            };
            auto devicePropsChain = vk_make_chain_iterator(&deviceProps);

            VkPhysicalDeviceIDProperties idProps = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES_KHR,
            };
            if (emulation->mInstanceSupportsPhysicalDeviceIDProperties) {
                vk_append_struct(&devicePropsChain, &idProps);
            }

            VkPhysicalDeviceDriverPropertiesKHR driverProps = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR,
            };
            if (deviceInfos[i].supportsDriverProperties) {
                vk_append_struct(&devicePropsChain, &driverProps);
            }

            VkPhysicalDeviceExternalMemoryHostPropertiesEXT externalMemoryHostProps = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
            };
            if(deviceInfos[i].supportsExternalMemoryHostProps) {
                vk_append_struct(&devicePropsChain, &externalMemoryHostProps);
            }
            emulation->mGetPhysicalDeviceProperties2Func(physicalDevices[i], &deviceProps);
            deviceInfos[i].idProps = vk_make_orphan_copy(idProps);
            deviceInfos[i].externalMemoryHostProps = vk_make_orphan_copy(externalMemoryHostProps);

            std::stringstream driverVendorBuilder;
            driverVendorBuilder << "Vendor " << std::hex << std::setfill('0') << std::showbase
                                << deviceInfos[i].physdevProps.vendorID;

            std::string decodedDriverVersion = decodeDriverVersion(
                deviceInfos[i].physdevProps.vendorID, deviceInfos[i].physdevProps.driverVersion);

            std::stringstream driverVersionBuilder;
            driverVersionBuilder << "Driver Version " << std::hex << std::setfill('0')
                                 << std::showbase << deviceInfos[i].physdevProps.driverVersion
                                 << " Decoded As " << decodedDriverVersion;

            std::string driverVendor = driverVendorBuilder.str();
            std::string driverVersion = driverVersionBuilder.str();
            if (deviceInfos[i].supportsDriverProperties && driverProps.driverID) {
                driverVendor = std::string{driverProps.driverName} + " (" + driverVendor + ")";
                driverVersion = std::string{driverProps.driverInfo} + " (" +
                                string_VkDriverId(driverProps.driverID) + " " + driverVersion + ")";
            }

            deviceInfos[i].driverVendor = driverVendor;
            deviceInfos[i].driverVersion = driverVersion;
            deviceInfos[i].driverInfo = driverProps.driverInfo;
        }

// TODO(aruby@qnx.com): Remove once dmabuf extension support has been flushed out on QNX
#if !defined(__QNX__)
        bool dmaBufBlockList = (deviceInfos[i].driverVendor == "NVIDIA (Vendor 0x10de)");
#ifdef CONFIG_AEMU
        // TODO(b/400999642): dma_buf support should be checked with image format support
        dmaBufBlockList |= (deviceInfos[i].driverVendor == "radv (Vendor 0x1002)");
#endif
        deviceInfos[i].supportsDmaBuf =
            vk_util::extensionSupported(deviceExts, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
            vk_util::extensionSupported(deviceExts, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
            !dmaBufBlockList;
#endif

        deviceInfos[i].hasSamplerYcbcrConversionExtension =
            vk_util::extensionSupported(deviceExts, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);

        deviceInfos[i].supportsSwapchain =
            vk_util::extensionSupported(deviceExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        std::string deviceName = std::string(deviceInfos[i].physdevProps.deviceName);
        std::transform(deviceName.begin(), deviceName.end(), deviceName.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (deviceName.find("llvmpipe") != std::string::npos) {
            deviceInfos[i].isLavapipe = true;
        }

        deviceInfos[i].hasNvidiaDeviceDiagnosticCheckpointsExtension =
            vk_util::extensionSupported(deviceExts, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);

        if (emulation->mGetPhysicalDeviceFeatures2Func) {
            VkPhysicalDeviceFeatures2 features2 = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            };
            auto features2Chain = vk_make_chain_iterator(&features2);

            VkPhysicalDeviceSamplerYcbcrConversionFeatures samplerYcbcrConversionFeatures = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
            };
            vk_append_struct(&features2Chain, &samplerYcbcrConversionFeatures);

#if defined(__QNX__)
            VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX extMemScreenBufferFeatures = {
                .sType =
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_SCREEN_BUFFER_FEATURES_QNX,
            };
            vk_append_struct(&features2Chain, &extMemScreenBufferFeatures);
#endif

            VkPhysicalDeviceDiagnosticsConfigFeaturesNV deviceDiagnosticsConfigFeatures = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV,
                .diagnosticsConfig = VK_FALSE,
            };
            if (deviceInfos[i].hasNvidiaDeviceDiagnosticCheckpointsExtension) {
                vk_append_struct(&features2Chain, &deviceDiagnosticsConfigFeatures);
            }

            VkPhysicalDevicePrivateDataFeatures privateDataFeatures = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES,
                .privateData = VK_FALSE};
            if (vk_util::extensionSupported(deviceExts, VK_EXT_PRIVATE_DATA_EXTENSION_NAME)) {
                vk_append_struct(&features2Chain, &privateDataFeatures);
            }
            VkPhysicalDeviceFrameBoundaryFeaturesEXT frameBoundaryFeatures = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAME_BOUNDARY_FEATURES_EXT
            };
            if (vk_util::extensionSupported(deviceExts, VK_EXT_FRAME_BOUNDARY_EXTENSION_NAME)) {
                vk_append_struct(&features2Chain, &frameBoundaryFeatures);
            }

            VkPhysicalDeviceRobustness2FeaturesEXT robustness2Features = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
            const bool robustnessRequested = emulation->mFeatures.VulkanRobustness.enabled();
            const bool robustnessSupported =
                vk_util::extensionSupported(deviceExts, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
            if (robustnessRequested && robustnessSupported) {
                vk_append_struct(&features2Chain, &robustness2Features);
            }

            emulation->mGetPhysicalDeviceFeatures2Func(physicalDevices[i], &features2);

            deviceInfos[i].supportsSamplerYcbcrConversion =
                samplerYcbcrConversionFeatures.samplerYcbcrConversion == VK_TRUE;

            deviceInfos[i].supportsNvidiaDeviceDiagnosticCheckpoints =
                deviceDiagnosticsConfigFeatures.diagnosticsConfig == VK_TRUE;

            deviceInfos[i].supportsPrivateData = (privateDataFeatures.privateData == VK_TRUE);
            deviceInfos[i].supportsFrameBoundary = (frameBoundaryFeatures.frameBoundary == VK_TRUE);

            // Enable robustness only when requested
            if (robustnessRequested && robustnessSupported) {
                deviceInfos[i].robustness2Features = vk_make_orphan_copy(robustness2Features);
            } else if (robustnessRequested) {
                GFXSTREAM_WARNING(
                    "VulkanRobustness was requested but the "
                    "VK_EXT_robustness2 extension is not supported.");
            }

#if defined(__QNX__)
            deviceInfos[i].supportsExternalMemoryImport =
                extMemScreenBufferFeatures.screenBufferImport == VK_TRUE;
        } else {
            deviceInfos[i].supportsExternalMemoryImport = false;
#endif
        }

        uint32_t queueFamilyCount = 0;
        ivk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevices[i], &queueFamilyCount,
                                                      nullptr);
        std::vector<VkQueueFamilyProperties> queueFamilyProps(queueFamilyCount);
        ivk->vkGetPhysicalDeviceQueueFamilyProperties(physicalDevices[i], &queueFamilyCount,
                                                      queueFamilyProps.data());

        for (uint32_t j = 0; j < queueFamilyCount; ++j) {
            auto count = queueFamilyProps[j].queueCount;
            auto flags = queueFamilyProps[j].queueFlags;

            bool hasGraphicsQueueFamily = (count > 0 && (flags & VK_QUEUE_GRAPHICS_BIT));
            bool hasComputeQueueFamily = (count > 0 && (flags & VK_QUEUE_COMPUTE_BIT));

            deviceInfos[i].hasGraphicsQueueFamily =
                deviceInfos[i].hasGraphicsQueueFamily || hasGraphicsQueueFamily;

            deviceInfos[i].hasComputeQueueFamily =
                deviceInfos[i].hasComputeQueueFamily || hasComputeQueueFamily;

            if (hasGraphicsQueueFamily) {
                deviceInfos[i].graphicsQueueFamilyIndices.push_back(j);
                GFXSTREAM_DEBUG("Graphics queue family index: %d", j);
            }

            if (hasComputeQueueFamily) {
                deviceInfos[i].computeQueueFamilyIndices.push_back(j);
                GFXSTREAM_DEBUG("Compute queue family index: %d", j);
            }
        }
    }

    // When there are multiple physical devices, find the best one or enable selecting
    // the one enforced by environment variable setting.
    int selectedGpuIndex = emulation->getSelectedGpuIndex(deviceInfos);

    emulation->mPhysicalDevice = physicalDevices[selectedGpuIndex];
    emulation->mPhysicalDeviceIndex = selectedGpuIndex;
    emulation->mDeviceInfo = deviceInfos[selectedGpuIndex];
    // Postcondition: emulation has valid device support info

    // Collect image support info of the selected device
    bool allowDmaBufFallback = false;
#if defined(__ANDROID__)
    allowDmaBufFallback =
        emulation->mInstanceSupportsExternalMemoryCapabilities &&
        emulation->supportsExternalMemory() &&
        emulation->getExternalMemoryMode() == ExternalMemory::Mode::AndroidAHB &&
        emulation->mDeviceInfo.supportsDmaBuf;
#endif
    emulation->mImageSupportInfo.Populate(
        *ivk, emulation->mPhysicalDevice,
        ImageSupportProbeConfig{
            .supportsExternalMemoryCapabilities =
                emulation->mInstanceSupportsExternalMemoryCapabilities,
            .supportsSamplerYcbcrConversion =
                emulation->mDeviceInfo.supportsSamplerYcbcrConversion,
            .defaultExternalHandleType =
                (emulation->mInstanceSupportsExternalMemoryCapabilities &&
                 emulation->supportsExternalMemory())
                    ? emulation->getDefaultExternalMemoryHandleType()
                    : static_cast<VkExternalMemoryHandleTypeFlagBits>(0),
            .allowDmaBufFallback = allowDmaBufFallback,
            .supportsDrmFormatModifier = vk_util::extensionSupported(
                emulation->mDeviceInfo.extensions, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME),
            .getImageFormatProperties2 = emulation->mGetImageFormatProperties2Func,
        });

    if (!emulation->mDeviceInfo.hasGraphicsQueueFamily) {
        GFXSTREAM_ERROR("No Vulkan devices with graphics queues found.");
        return nullptr;
    }

    emulation->setFeatures(features);

    auto deviceVersion = emulation->mDeviceInfo.physdevProps.apiVersion;
    char deviceInitInfo[1024];
    snprintf(deviceInitInfo, sizeof(deviceInitInfo),
        "Selecting Vulkan device: %s, Version: %d.%d.%d",
                   emulation->mDeviceInfo.physdevProps.deviceName,
                   VK_API_VERSION_MAJOR(deviceVersion), VK_API_VERSION_MINOR(deviceVersion),
                   VK_API_VERSION_PATCH(deviceVersion));
    GFXSTREAM_INFO(deviceInitInfo);
    get_gfxstream_vm_operations().add_crash_reporter_log(deviceInitInfo);

    GFXSTREAM_INFO("Using Vulkan externalMemoryMode: %s for VkEmulation",
                   ExternalMemory::to_string(emulation->mDeviceInfo.externalMemoryMode));

    GFXSTREAM_DEBUG("VkEmulation deviceInfo:");
    GFXSTREAM_DEBUG("    hasGraphicsQueueFamily = %s",
                    emulation->mDeviceInfo.hasGraphicsQueueFamily ? "true" : "false");
    GFXSTREAM_DEBUG("    hasComputeQueueFamily = %s",
                    emulation->mDeviceInfo.hasComputeQueueFamily ? "true" : "false");
    GFXSTREAM_DEBUG("    externalMemoryMode = %s",
                    ExternalMemory::to_string(emulation->mDeviceInfo.externalMemoryMode));
    GFXSTREAM_DEBUG("    supportsExternalMemoryImport = %s",
                    emulation->mDeviceInfo.supportsExternalMemoryImport ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsExternalMemoryExport = %s",
                    emulation->mDeviceInfo.supportsExternalMemoryExport ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsDmaBuf = %s",
                    emulation->mDeviceInfo.supportsDmaBuf ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsDriverProperties = %s",
                    emulation->mDeviceInfo.supportsDriverProperties ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsExternalMemoryHostProps = %s",
                    emulation->mDeviceInfo.supportsExternalMemoryHostProps ? "true" : "false");
    GFXSTREAM_DEBUG("    hasSamplerYcbcrConversionExtension = %s",
                    emulation->mDeviceInfo.hasSamplerYcbcrConversionExtension ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsSamplerYcbcrConversion = %s",
                    emulation->mDeviceInfo.supportsSamplerYcbcrConversion ? "true" : "false");
    GFXSTREAM_DEBUG("    glInteropSupported = %s",
                    emulation->mDeviceInfo.glInteropSupported ? "true" : "false");
    GFXSTREAM_DEBUG(
        "    hasNvidiaDeviceDiagnosticCheckpointsExtension = %s",
        emulation->mDeviceInfo.hasNvidiaDeviceDiagnosticCheckpointsExtension ? "true" : "false");
    GFXSTREAM_DEBUG(
        "    supportsNvidiaDeviceDiagnosticCheckpoints = %s",
        emulation->mDeviceInfo.supportsNvidiaDeviceDiagnosticCheckpoints ? "true" : "false");
    GFXSTREAM_DEBUG("    supportsPrivateData = %s",
                    emulation->mDeviceInfo.supportsPrivateData ? "true" : "false");

    // TODO: move string generation to device info and do line by line logging without duplication
    snprintf(deviceInitInfo, sizeof(deviceInitInfo),
        "VkEmulation deviceInfo: \n"
        "hasGraphicsQueueFamily = %d\n"
        "hasComputeQueueFamily = %d\n"
        "externalMemoryMode = %s\n"
        "supportsExternalMemoryImport = %d\n"
        "supportsExternalMemoryExport = %d\n"
        "supportsDriverProperties = %d\n"
        "supportsExternalMemoryHostProps = %d\n"
        "hasSamplerYcbcrConversionExtension = %d\n"
        "supportsSamplerYcbcrConversion = %d\n"
        "glInteropSupported = %d\n"
        "hasNvidiaDeviceDiagnosticCheckpointsExtension = %d\n"
        "supportsNvidiaDeviceDiagnosticCheckpoints = %d\n"
        "supportsPrivateData = %d\n",
        emulation->mDeviceInfo.hasGraphicsQueueFamily, emulation->mDeviceInfo.hasComputeQueueFamily,
        ExternalMemory::to_string(emulation->mDeviceInfo.externalMemoryMode),
        emulation->mDeviceInfo.supportsExternalMemoryImport,
        emulation->mDeviceInfo.supportsExternalMemoryExport,
        emulation->mDeviceInfo.supportsDriverProperties,
        emulation->mDeviceInfo.supportsExternalMemoryHostProps,
        emulation->mDeviceInfo.hasSamplerYcbcrConversionExtension,
        emulation->mDeviceInfo.supportsSamplerYcbcrConversion,
        emulation->mDeviceInfo.glInteropSupported,
        emulation->mDeviceInfo.hasNvidiaDeviceDiagnosticCheckpointsExtension,
        emulation->mDeviceInfo.supportsNvidiaDeviceDiagnosticCheckpoints,
        emulation->mDeviceInfo.supportsPrivateData);
    get_gfxstream_vm_operations().add_crash_reporter_log(deviceInitInfo);

    float priority = 1.0f;
    VkDeviceQueueCreateInfo dqCi = {
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,           0, 0,
        emulation->mDeviceInfo.graphicsQueueFamilyIndices[0], 1, &priority,
    };

    std::unordered_set<std::string> selectedDeviceExtensionNames;

    if (emulation->mDeviceInfo.supportsExternalMemoryImport ||
        emulation->mDeviceInfo.supportsExternalMemoryExport) {
        std::vector<const char*> externalMemoryDeviceExtNames;
        emulation->appendExternalMemoryModeDeviceExtensions(externalMemoryDeviceExtNames);

        for (auto extension : externalMemoryDeviceExtNames) {
            selectedDeviceExtensionNames.emplace(extension);
        }
    }

#if defined(__linux__)
    if (emulation->mDeviceInfo.supportsDmaBuf) {
        selectedDeviceExtensionNames.emplace(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        selectedDeviceExtensionNames.emplace(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        if (vk_util::extensionSupported(emulation->mDeviceInfo.extensions,
                                        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) {
            selectedDeviceExtensionNames.emplace(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
        }
        if (vk_util::extensionSupported(emulation->mDeviceInfo.extensions,
                                        VK_KHR_BIND_MEMORY_2_EXTENSION_NAME)) {
            selectedDeviceExtensionNames.emplace(VK_KHR_BIND_MEMORY_2_EXTENSION_NAME);
        }
        if (vk_util::extensionSupported(emulation->mDeviceInfo.extensions,
                                        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
            selectedDeviceExtensionNames.emplace(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        }
    }
#endif

    // We need to enable swapchain extensions to be able to use this device
    // to do VK_IMAGE_LAYOUT_PRESENT_SRC_KHR transition operations done
    // in releaseColorBufferForGuestUse for the apps using Vulkan swapchain.
    // If we are in surfaceless mode and using Lavapipe, we can skip this since
    // building all of swapchain code can be hard in cloud environments.
    const bool shouldSkipSwapchain =
        emulation->mFeatures.Surfaceless.enabled() && emulation->mDeviceInfo.isLavapipe;
    if (emulation->mDeviceInfo.supportsSwapchain && emulation->mInstanceSupportsSurface &&
        !shouldSkipSwapchain) {
        selectedDeviceExtensionNames.emplace(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        emulation->mSwapchainEnabled = true;
    }

    if (emulation->mFeatures.VulkanNativeSwapchain.enabled()) {
        for (auto extension : SwapChainStateVk::getRequiredDeviceExtensions()) {
            selectedDeviceExtensionNames.emplace(extension);
        }
    }

    if (emulation->mDeviceInfo.hasSamplerYcbcrConversionExtension) {
        selectedDeviceExtensionNames.emplace(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    }

#if defined(__APPLE__)
    if (useMoltenVK) {
        for (auto extension : moltenVkDeviceExtNames) {
            selectedDeviceExtensionNames.emplace(extension);
        }
    }
#endif

    if (emulation->mDeviceInfo.robustness2Features) {
        selectedDeviceExtensionNames.emplace(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    }

    std::vector<const char*> selectedDeviceExtensionNamesC;
    selectedDeviceExtensionNamesC.reserve(selectedDeviceExtensionNames.size());
    for (const std::string& name : selectedDeviceExtensionNames) {
        selectedDeviceExtensionNamesC.push_back(name.c_str());
    }

    VkDeviceCreateInfo dCi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &dqCi,
        .enabledExtensionCount = static_cast<uint32_t>(selectedDeviceExtensionNamesC.size()),
        .ppEnabledExtensionNames = selectedDeviceExtensionNamesC.data(),
    };

    // Setting up VkDeviceCreateInfo::pNext
    auto deviceCiChain = vk_make_chain_iterator(&dCi);

    VkPhysicalDeviceFeatures2 physicalDeviceFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
    };
    vk_append_struct(&deviceCiChain, &physicalDeviceFeatures);

    std::unique_ptr<VkPhysicalDeviceSamplerYcbcrConversionFeatures> samplerYcbcrConversionFeatures =
        nullptr;
    if (emulation->mDeviceInfo.supportsSamplerYcbcrConversion) {
        samplerYcbcrConversionFeatures =
            std::make_unique<VkPhysicalDeviceSamplerYcbcrConversionFeatures>(
                VkPhysicalDeviceSamplerYcbcrConversionFeatures{
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
                    .samplerYcbcrConversion = VK_TRUE,
                });
        vk_append_struct(&deviceCiChain, samplerYcbcrConversionFeatures.get());
    }

#if defined(__QNX__)
    std::unique_ptr<VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX>
        extMemScreenBufferFeaturesQNX = nullptr;
    if (emulation->mDeviceInfo.supportsExternalMemoryImport) {
        extMemScreenBufferFeaturesQNX = std::make_unique<
            VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX>(
            VkPhysicalDeviceExternalMemoryScreenBufferFeaturesQNX{
                .sType =
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_SCREEN_BUFFER_FEATURES_QNX,
                .screenBufferImport = VK_TRUE,
            });
        vk_append_struct(&deviceCiChain, extMemScreenBufferFeaturesQNX.get());
    }
#endif

    const bool commandBufferCheckpointsSupported =
        emulation->mDeviceInfo.supportsNvidiaDeviceDiagnosticCheckpoints;
    const bool commandBufferCheckpointsRequested =
        emulation->mFeatures.VulkanCommandBufferCheckpoints.enabled();
    const bool commandBufferCheckpointsSupportedAndRequested =
        commandBufferCheckpointsSupported && commandBufferCheckpointsRequested;
    VkPhysicalDeviceDiagnosticsConfigFeaturesNV deviceDiagnosticsConfigFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV,
        .diagnosticsConfig = VK_TRUE,
    };
    if (commandBufferCheckpointsSupportedAndRequested) {
        GFXSTREAM_INFO(
            "Enabling command buffer checkpoints with VK_NV_device_diagnostic_checkpoints.");
        vk_append_struct(&deviceCiChain, &deviceDiagnosticsConfigFeatures);
    } else if (commandBufferCheckpointsRequested) {
        GFXSTREAM_WARNING(
            "VulkanCommandBufferCheckpoints was requested but the "
            "VK_NV_device_diagnostic_checkpoints extension is not supported.");
    }

    VkPhysicalDeviceRobustness2FeaturesEXT r2features = {};
    if (emulation->mDeviceInfo.robustness2Features) {
        r2features = *emulation->mDeviceInfo.robustness2Features;
        GFXSTREAM_INFO("Enabling VK_EXT_robustness2 (%d %d %d).", r2features.robustBufferAccess2,
                       r2features.robustImageAccess2, r2features.nullDescriptor);
        vk_append_struct(&deviceCiChain, &r2features);

        // vkCreateDevice() - VUID-04000: If robustBufferAccess2 is enabled then robustBufferAccess
        // must be enabled.
        if (r2features.robustBufferAccess2) {
            physicalDeviceFeatures.features.robustBufferAccess = VK_TRUE;
        }
    }

    res = ivk->vkCreateDevice(emulation->mPhysicalDevice, &dCi, nullptr, &emulation->mDevice);

    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create Vulkan device. Error %s.", string_VkResult(res));
        return nullptr;
    }

    // device created; populate dispatch table
    emulation->mDvk = new VulkanDispatch();
    init_vulkan_dispatch_from_device(ivk, emulation->mDevice, emulation->mDvk);

    auto dvk = emulation->mDvk;

    // Check if the dispatch table has everything 1.1 related
    if (!vulkan_dispatch_check_device_VK_BASE_VERSION_1_0(dvk)) {
        GFXSTREAM_ERROR("Warning: Vulkan 1.0 APIs missing from device.");
    }
    if (deviceVersion >= VK_MAKE_VERSION(1, 1, 0)) {
        if (!vulkan_dispatch_check_device_VK_BASE_VERSION_1_1(dvk)) {
            GFXSTREAM_ERROR("Warning: Vulkan 1.1 APIs missing from device");
        }
    }

    GFXSTREAM_DEBUG("Vulkan logical device created and extension functions obtained.");

    emulation->mQueueLock = std::make_shared<gfxstream::base::Lock>();
    {
        gfxstream::base::AutoLock queueLock(*emulation->mQueueLock);
        dvk->vkGetDeviceQueue(emulation->mDevice,
                              emulation->mDeviceInfo.graphicsQueueFamilyIndices[0], 0,
                              &emulation->mQueue);
    }

    emulation->mQueueFamilyIndex = emulation->mDeviceInfo.graphicsQueueFamilyIndices[0];

    GFXSTREAM_DEBUG("Vulkan device queue obtained.");

    if (debugUtilsAvailableAndRequested) {
        emulation->mDebugUtilsAvailableAndRequested = true;
        emulation->mDebugUtilsHelper =
            DebugUtilsHelper::withUtilsEnabled(emulation->mDevice, emulation->mIvk);

        emulation->mDebugUtilsHelper.addDebugLabel(emulation->mInstance, "AEMU_Instance");
        emulation->mDebugUtilsHelper.addDebugLabel(emulation->mDevice, "AEMU_Device");
    }

    VkCommandPoolCreateInfo poolCi = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        0,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        emulation->mQueueFamilyIndex,
    };

    VkResult poolCreateRes =
        dvk->vkCreateCommandPool(emulation->mDevice, &poolCi, nullptr, &emulation->mCommandPool);
    if (poolCreateRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create command pool. Error: %s.", string_VkResult(poolCreateRes));
        return nullptr;
    }
    emulation->mDebugUtilsHelper.addDebugLabel(emulation->mCommandPool, "AEMU_CommandPool");

    VkCommandBufferAllocateInfo cbAi = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        0,
        emulation->mCommandPool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        1,
    };

    VkResult cbAllocRes =
        dvk->vkAllocateCommandBuffers(emulation->mDevice, &cbAi, &emulation->mCommandBuffer);
    if (cbAllocRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to allocate command buffer. Error: %s.", string_VkResult(cbAllocRes));
        return nullptr;
    }
    emulation->mDebugUtilsHelper.addDebugLabel(emulation->mCommandBuffer, "AEMU_CommandBuffer");

    VkFenceCreateInfo fenceCi = {
        VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        0,
        0,
    };

    VkResult fenceCreateRes =
        dvk->vkCreateFence(emulation->mDevice, &fenceCi, nullptr, &emulation->mCommandBufferFence);
    if (fenceCreateRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create fence for command buffer. Error: %s.",
                        string_VkResult(fenceCreateRes));
        return nullptr;
    }
    emulation->mDebugUtilsHelper.addDebugLabel(emulation->mCommandBufferFence, "AEMU_CommandBufferFence");

    if (commandBufferCheckpointsSupportedAndRequested) {
        emulation->mCommandBufferCheckpointsSupportedAndRequested = true;
        emulation->mDeviceLostHelper.enableWithNvidiaDeviceDiagnosticCheckpoints();
    }

    // Create a staging buffer for color buffer copy/update operations
    if (!emulation->mStaging.create(dvk, emulation->mDevice,
                                    &emulation->mDeviceInfo.memProps,
                                    emulation->mDebugUtilsHelper,
                                    kDefaultStagingBufferSize)) {
        GFXSTREAM_FATAL("Failed: Could not allocate staging buffer for Vulkan emulation");
    }

    emulation->mTransferQueueCommandBufferPool.resize(0);

    if (emulation->mDeviceInfo.supportsSamplerYcbcrConversion) {
        if (!emulation->mYcbcrSamplerPool.init(ivk, dvk, emulation->mPhysicalDevice,
                                               emulation->mDevice)) {
            GFXSTREAM_ERROR("Failed: Could create ycbcr sampler pool for Vulkan emulation");
        }
    } else {
        GFXSTREAM_INFO("Sampler Ycbcr conversion is not supported.");
    }

    if (emulation->getFeatures().VulkanAllocateHostMemory.enabled() &&
        !emulation->supportsExternalMemoryHostProperties()) {
        GFXSTREAM_ERROR(
            "VulkanAllocateHostMemory is enabled but is not supported, you might encounter errors "
            "when using vkMapMemory() due to unaligned host mappings.");
    }

    GFXSTREAM_VERBOSE("Vulkan global emulation state successfully initialized.");
    get_gfxstream_vm_operations().add_crash_reporter_log("Vulkan emulation initialized");

    return emulation;
}

void VkEmulation::initFeatures(Features features) {
    std::lock_guard<std::mutex> lock(mMutex);

    if (!mFeatures.MinimalLogging.enabled()) {
        GFXSTREAM_INFO("Initializing VkEmulation features:");
        GFXSTREAM_INFO("    glInteropSupported: %s",
                       features.glInteropSupported ? "true" : "false");
        GFXSTREAM_INFO("    useDeferredCommands: %s", features.deferredCommands ? "true" : "false");
        GFXSTREAM_INFO("    createResourceWithRequirements: %s",
                       features.createResourceWithRequirements ? "true" : "false");
        GFXSTREAM_INFO("    useVulkanComposition: %s",
                       features.useVulkanComposition ? "true" : "false");
        GFXSTREAM_INFO("    useVulkanNativeSwapchain: %s",
                       features.useVulkanNativeSwapchain ? "true" : "false");
        GFXSTREAM_INFO("    enable guestRenderDoc: %s", features.guestRenderDoc ? "true" : "false");
        GFXSTREAM_INFO("    enable Ycbcr emulation: %s",
                       features.enableYcbcrEmulation ? "true" : "false");
        GFXSTREAM_INFO("    guestVulkanOnly: %s", features.guestVulkanOnly ? "true" : "false");
        GFXSTREAM_INFO("    useDedicatedAllocations: %s",
                       features.useDedicatedAllocations ? "true" : "false");
        GFXSTREAM_INFO("    guestVulkanMaxApiVersion: %d.%d.%d",
                       VK_API_VERSION_MAJOR(features.guestVulkanMaxApiVersion),
                       VK_API_VERSION_MINOR(features.guestVulkanMaxApiVersion),
                       VK_API_VERSION_PATCH(features.guestVulkanMaxApiVersion));
        GFXSTREAM_INFO("    enableProtectedMemoryEmulation: %s",
                       features.enableProtectedMemoryEmulation ? "true" : "false");
        GFXSTREAM_INFO("    %s: %s (%s)",
                       mFeatures.VulkanDisableShaderFloatControls2.getName().c_str(),
                       mFeatures.VulkanDisableShaderFloatControls2.getValueReadable().c_str(),
                       mFeatures.VulkanDisableShaderFloatControls2.getReason().c_str());
    }

    mDeviceInfo.glInteropSupported = features.glInteropSupported;
    mUseDeferredCommands = features.deferredCommands;
    mUseCreateResourcesWithRequirements = features.createResourceWithRequirements;
    mGuestRenderDoc = std::move(features.guestRenderDoc);
    mEnableYcbcrEmulation = features.enableYcbcrEmulation;
    mGuestVulkanOnly = features.guestVulkanOnly;
    mUseDedicatedAllocations = features.useDedicatedAllocations;
    mGuestVulkanMaxApiVersion = features.guestVulkanMaxApiVersion;
    if (isShaderFloatControls2Disabled() && mGuestVulkanMaxApiVersion > VK_API_VERSION_1_3) {
        // VK_KHR_shader_float_controls2 was promoted to core in Vulkan 1.4.
        mGuestVulkanMaxApiVersion = VK_API_VERSION_1_3;
        if (!mFeatures.MinimalLogging.enabled()) {
            GFXSTREAM_INFO(
                "    guestVulkanMaxApiVersion clamped to 1.3.0 (VulkanDisableShaderFloatControls2)");
        }
    }
    mEnableProtectedMemoryEmulation = features.enableProtectedMemoryEmulation;

    if (mFeatures.VulkanAllocateHostVisibleAsUdmabuf.enabled()) {
        mUdmabufCreator = std::make_unique<UdmabufCreator>();
        if (!mUdmabufCreator->init()) {
            mUdmabufCreator = nullptr;
            GFXSTREAM_FATAL("udmabuf failed to initialize");
        }
    }

    const bool supportsMemoryFdExport =
        mDeviceInfo.supportsExternalMemoryExport && mDvk && mDvk->vkGetMemoryFdKHR != nullptr;
    if (mImageSupportInfo.HasImportOnlyDmaBufFallback(supportsMemoryFdExport)) {
        const bool hasGetMemoryFdProperties = mDvk && mDvk->vkGetMemoryFdPropertiesKHR != nullptr;
        bool canImportUdmabuf = hasGetMemoryFdProperties;
        if (canImportUdmabuf && !mUdmabufCreator) {
            auto creator = std::make_unique<UdmabufCreator>();
            if (creator->init()) {
                mUdmabufCreator = std::move(creator);
            } else {
                canImportUdmabuf = false;
            }
        }
        if (!canImportUdmabuf) {
            GFXSTREAM_WARNING(
                "Disabling import-only DMA_BUF fallbacks: %s.",
                hasGetMemoryFdProperties ? "failed to initialize /dev/udmabuf"
                                         : "vkGetMemoryFdPropertiesKHR is unavailable");
            mImageSupportInfo.DisableImportOnlyDmaBufFallbacks(supportsMemoryFdExport);
        }
    }

    if (features.useVulkanComposition) {
        if (mCompositorVk) {
            GFXSTREAM_ERROR("Reset VkEmulation::compositorVk.");
        }
        mCompositorVk =
            CompositorVk::create(*mIvk, mDevice, mPhysicalDevice, mQueue, mQueueLock,
                                 mQueueFamilyIndex, 3, &mYcbcrSamplerPool, mImageSupportInfo,
                                 mDebugUtilsHelper);
        if (!mCompositorVk) {
            GFXSTREAM_FATAL("Failed to create Vulkan compositor.");
        }
    }

    if (features.useVulkanNativeSwapchain) {
        if (mDisplayVk) {
            GFXSTREAM_ERROR("Reset VkEmulation::displayVk.");
        }
        mDisplayVk = std::make_unique<DisplayVk>(
            *mIvk, mPhysicalDevice, mDevice, mCompositorVk.get(), mQueueFamilyIndex, mQueue,
            mQueueLock, mQueueFamilyIndex, mQueue, mQueueLock, mDebugUtilsHelper);
    }

    auto representativeInfo = findRepresentativeColorBufferMemoryTypeIndexLocked();
    if (!representativeInfo) {
        GFXSTREAM_FATAL("Failed to find memory type for ColorBuffers.");
    }
    mRepresentativeColorBufferMemoryTypeInfo = *representativeInfo;
    GFXSTREAM_DEBUG(
        "Representative ColorBuffer memory type using host memory type index %d "
        "and guest memory type index :%d",
        mRepresentativeColorBufferMemoryTypeInfo.hostMemoryTypeIndex,
        mRepresentativeColorBufferMemoryTypeInfo.guestMemoryTypeIndex);
}

VkEmulation::~VkEmulation() {
    std::lock_guard<std::mutex> lock(mMutex);

#ifdef __ANDROID__
    {
        std::lock_guard<std::mutex> deferredLock(mDeferredLayoutMutex);
        for (auto& [key, ahb] : mPendingDeferredLayoutAhbs) {
            if (ahb) {
                AHardwareBuffer_release(ahb);
            }
        }
        mPendingDeferredLayoutAhbs.clear();
    }
#endif

    mDisplayVk.reset();
    mCompositorVk.reset();
    mUdmabufCreator.reset();

    if (mDvk) {
        for (auto& [cb,fence] : mTransferQueueCommandBufferPool) {
            mDvk->vkDestroyFence(mDevice, fence, nullptr);
            mDvk->vkFreeCommandBuffers(mDevice, mCommandPool, 1, &cb);
        }

        mStaging.destroy(mDvk, mDevice);

        mDvk->vkDestroyFence(mDevice, mCommandBufferFence, nullptr);
        mDvk->vkFreeCommandBuffers(mDevice, mCommandPool, 1, &mCommandBuffer);
        mDvk->vkDestroyCommandPool(mDevice, mCommandPool, nullptr);
    }
    mTransferQueueCommandBufferPool.clear();

    mYcbcrSamplerPool.destroy();

    if (mIvk && mIvk->vkDestroyDevice && mDevice != VK_NULL_HANDLE) {
        mIvk->vkDestroyDevice(mDevice, nullptr);
    }

    if (mIvk && mIvk->vkDestroyInstance && mInstance != VK_NULL_HANDLE) {
        mIvk->vkDestroyInstance(mInstance, nullptr);
    }

    delete mDvk;
    mDvk = nullptr;
    delete mIvk;
    mIvk = nullptr;
}

bool VkEmulation::isYcbcrEmulationEnabled() const { return mEnableYcbcrEmulation; }

bool VkEmulation::isEtc2EmulationEnabled() const { return mEnableEtc2Emulation; }

bool VkEmulation::isProtectedMemoryEmulationEnabled() const { return mEnableProtectedMemoryEmulation; }

bool VkEmulation::deferredCommandsEnabled() const { return mUseDeferredCommands; }

uint32_t VkEmulation::vulkanInstanceVersion() const { return mVulkanInstanceVersion; }

bool VkEmulation::createResourcesWithRequirementsEnabled() const {
    return mUseCreateResourcesWithRequirements;
}

std::unique_ptr<VVLContext> VkEmulation::createVVLContext(
    const std::string& appName, const std::string& engineName,
    VkDebugUtilsMessengerCreateInfoEXT* outCreateInfo) const {
    if (!mVVLConfig.has_value()) {
        return nullptr;
    }
    return mVVLConfig->createDebugContext(appName, engineName, outCreateInfo);
}

bool VkEmulation::supportsGetPhysicalDeviceProperties2() const {
    return mInstanceSupportsGetPhysicalDeviceProperties2;
}

bool VkEmulation::supportsExternalMemoryCapabilities() const {
    return mInstanceSupportsExternalMemoryCapabilities;
}

bool VkEmulation::supportsExternalSemaphoreCapabilities() const {
    return mInstanceSupportsExternalSemaphoreCapabilities;
}

bool VkEmulation::supportsExternalFenceCapabilities() const {
    return mInstanceSupportsExternalFenceCapabilities;
}

bool VkEmulation::supportsSurfaces() const { return mInstanceSupportsSurface; }

bool VkEmulation::supportsMoltenVk() const { return mInstanceSupportsMoltenVK; }

bool VkEmulation::supportsPortabilityEnumeration() const { return mInstanceSupportsPortabilityEnumeration; }

bool VkEmulation::supportsPhysicalDeviceIDProperties() const {
    return mInstanceSupportsPhysicalDeviceIDProperties;
}

bool VkEmulation::supportsPrivateData() const { return mDeviceInfo.supportsPrivateData; }

bool VkEmulation::supportsFrameBoundary() const { return mDeviceInfo.supportsFrameBoundary; }

bool VkEmulation::supportsExternalMemoryImport() const {
    return mDeviceInfo.supportsExternalMemoryImport;
}

bool VkEmulation::supportsExternalMemoryExport() const {
    return mDeviceInfo.supportsExternalMemoryExport;
}

bool VkEmulation::supportsDmaBuf() const { return mDeviceInfo.supportsDmaBuf; }

bool VkEmulation::supportsDrmFormatModifier() const {
    return vk_util::extensionSupported(mDeviceInfo.extensions,
                                       VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
}

bool VkEmulation::supportsExternalMemoryHostProperties() const {
    return mDeviceInfo.supportsExternalMemoryHostProps;
}

bool VkEmulation::isSwapchainEnabled() const { return mSwapchainEnabled; }

bool VkEmulation::isLavapipe() const { return mDeviceInfo.isLavapipe; }

bool VkEmulation::isImg() const { return vk_util::isImg(mDeviceInfo.physdevProps.vendorID); }

bool VkEmulation::isArm() const { return vk_util::isArm(mDeviceInfo.physdevProps.vendorID); }

bool VkEmulation::isShaderFloatControls2Disabled() const {
    return mFeatures.VulkanDisableShaderFloatControls2.enabled() &&
           !mFeatures.BypassVulkanDeviceFeatureOverrides.enabled();
}

std::optional<VkPhysicalDeviceRobustness2FeaturesEXT> VkEmulation::getRobustness2Features() const {
    return mDeviceInfo.robustness2Features;
}

VkPhysicalDeviceExternalMemoryHostPropertiesEXT VkEmulation::externalMemoryHostProperties() const {
    return mDeviceInfo.externalMemoryHostProps;
}

bool VkEmulation::isGuestVulkanOnly() const { return mGuestVulkanOnly; }

bool VkEmulation::isGlInteropSupported() const { return mDeviceInfo.glInteropSupported; }

bool VkEmulation::commandBufferCheckpointsEnabled() const {
    return mCommandBufferCheckpointsSupportedAndRequested;
}

bool VkEmulation::supportsSamplerYcbcrConversion() const {
    return mDeviceInfo.supportsSamplerYcbcrConversion;
}

bool VkEmulation::debugUtilsEnabled() const { return mDebugUtilsAvailableAndRequested; }

DebugUtilsHelper& VkEmulation::getDebugUtilsHelper() { return mDebugUtilsHelper; }

DeviceLostHelper& VkEmulation::getDeviceLostHelper() { return mDeviceLostHelper; }

const gfxstream::host::FeatureSet& VkEmulation::getFeatures() const { return mFeatures; }

void VkEmulation::setFeatures(const gfxstream::host::FeatureSet& features) {
    mFeatures = features;

    // Only on an IMG device: on every other host the client's features stay as they were given
    // to create(), value and reason (VkEmulationFeaturesTest.UsesClientFeaturesUnchanged).
    if (mPhysicalDevice != VK_NULL_HANDLE && isImg() &&
        !mFeatures.VulkanDisableShaderFloatControls2.enabled() &&
        mFeatures.VulkanDisableShaderFloatControls2.getReason() == "Default reason") {
        // TODO(b/578322411): Remove (or gate on driverVersion) once affected host
        // drivers fix SPIR-V compilation of OpExecutionModeId FPFastMathDefault.
        GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
            &mFeatures, VulkanDisableShaderFloatControls2,
            (vk_util::extensionSupported(mDeviceInfo.extensions,
                                         VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME) ||
             mDeviceInfo.physdevProps.apiVersion >= VK_API_VERSION_1_4) &&
                isImg());
    }

    mAstcLdrEmulationMode = mFeatures.VulkanAstcEmulation.enabled()
                                ? AstcEmulationMode::Gpu
                                : AstcEmulationMode::Disabled;
    mEnableEtc2Emulation = mFeatures.VulkanEtc2Emulation.enabled();

    // Some features may require changes based on other features, system and drivers

#ifdef __ANDROID__
    if (mPhysicalDevice != VK_NULL_HANDLE) {
        const bool hostCpuCacheCoherent = !isImg() && !isArm();
        const bool externalBlobDisabledByOverride =
            mFeatures.ExternalBlob.getReason() ==
                gfxstream::host::kRendererFeaturesOverrideReason &&
            !mFeatures.ExternalBlob.enabled();
        const bool canUseUdmabuf =
            !externalBlobDisabledByOverride &&
            !(hostCpuCacheCoherent && supportsExternalMemoryHostProperties() &&
              mFeatures.SystemBlob.getReason() !=
                  gfxstream::host::kRendererFeaturesOverrideReason) &&
            supportsDmaBuf() && gfxstream::base::HasUdmabufDevice();
        configureAndroidHostMemoryTransport(
            &mFeatures, supportsExternalMemoryHostProperties(), canUseUdmabuf,
            hostCpuCacheCoherent);
    }
#endif
}

gfxstream::host::GlobalState* VkEmulation::getGlobalState() const { return m_globalState; }

AstcEmulationMode VkEmulation::getAstcLdrEmulationMode() const { return mAstcLdrEmulationMode; }

gfxstream::host::RenderDocWithMultipleVkInstances* VkEmulation::getRenderDoc() {
    return mGuestRenderDoc.get();
}

Compositor* VkEmulation::getCompositor() { return mCompositorVk.get(); }

DisplayVk* VkEmulation::getDisplay() { return mDisplayVk.get(); }

UdmabufCreator* VkEmulation::getUdmabufCreator() { return mUdmabufCreator.get(); }

VkInstance VkEmulation::getInstance() { return mInstance; }

std::optional<std::array<uint8_t, VK_UUID_SIZE>> VkEmulation::getDeviceUuid() {
    if (!supportsPhysicalDeviceIDProperties()) {
        return std::nullopt;
    }

    std::array<uint8_t, VK_UUID_SIZE> uuid;
    std::memcpy(uuid.data(), mDeviceInfo.idProps.deviceUUID, VK_UUID_SIZE);
    return uuid;
}

std::optional<std::array<uint8_t, VK_UUID_SIZE>> VkEmulation::getDriverUuid() {
    if (!supportsPhysicalDeviceIDProperties()) {
        return std::nullopt;
    }

    std::array<uint8_t, VK_UUID_SIZE> uuid;
    std::memcpy(uuid.data(), mDeviceInfo.idProps.driverUUID, VK_UUID_SIZE);
    return uuid;
}

VulkanInfo VkEmulation::getVulkanInfo(uint32_t memoryTypeIndex) {
    VulkanInfo vulkanInfo = {
        .memoryIndex = memoryTypeIndex,
    };
    auto deviceUuidOpt = getDeviceUuid();
    if (deviceUuidOpt) {
        std::memcpy(vulkanInfo.deviceUUID, deviceUuidOpt->data(), sizeof(vulkanInfo.deviceUUID));
    }
    auto driverUuidOpt = getDriverUuid();
    if (driverUuidOpt) {
        std::memcpy(vulkanInfo.driverUUID, driverUuidOpt->data(), sizeof(vulkanInfo.driverUUID));
    }
    return vulkanInfo;
}

std::string VkEmulation::getGpuVendor() const { return mDeviceInfo.driverVendor; }

std::string VkEmulation::getGpuName() const { return mDeviceInfo.physdevProps.deviceName; }

std::string VkEmulation::getGpuDriverVersion() const { return mDeviceInfo.driverVersion; }

std::string VkEmulation::getGpuDriverInfo() const { return mDeviceInfo.driverInfo; }

std::string VkEmulation::getGpuVersionString() const {
    std::stringstream builder;
    builder << "Vulkan "                                             //
            << VK_API_VERSION_MAJOR(mVulkanInstanceVersion) << "."   //
            << VK_API_VERSION_MINOR(mVulkanInstanceVersion) << "."   //
            << VK_API_VERSION_PATCH(mVulkanInstanceVersion) << ", "  //
            << getGpuDriverInfo() << ", " << getGpuDriverVersion();
    return builder.str();
}

std::string VkEmulation::getInstanceExtensionsString() const {
    std::stringstream builder;
    for (const auto& instanceExtension : mInstanceExtensions) {
        if (builder.tellp() != 0) {
            builder << " ";
        }
        builder << instanceExtension.extensionName;
    }
    return builder.str();
}

std::string VkEmulation::getDeviceExtensionsString() const {
    std::stringstream builder;
    for (const auto& deviceExtension : mDeviceInfo.extensions) {
        if (builder.tellp() != 0) {
            builder << " ";
        }
        builder << deviceExtension.extensionName;
    }
    return builder.str();
}

bool VkEmulation::getVulkanEmulationDeviceInfo(char** device_name, char** driver_info,
                                               uint32_t* driver_version, uint32_t* api_version,
                                               uint32_t* vendor_id, uint32_t* device_id,
                                               uint32_t* device_type, uint64_t* device_memory) {
    *driver_version = mDeviceInfo.physdevProps.driverVersion;
    // physdevProps.apiVersion only represents emulation device's api version, which is not very
    // useful as it can be misleading for the max vulkan api version supported (e.g. vulkan 1.4
    // supported device will say 1.1 because appinfo.version is provided like so.).
    *api_version = mVulkanInstanceVersion;
    *vendor_id = mDeviceInfo.physdevProps.vendorID;
    *device_id = mDeviceInfo.physdevProps.deviceID;
    *device_type = mDeviceInfo.physdevProps.deviceType;

    *device_name = strdup(mDeviceInfo.physdevProps.deviceName);
    *driver_info = strdup(mDeviceInfo.driverInfo.c_str());

    *device_memory = 0;
    for (uint32_t i = 0; i < mDeviceInfo.memProps.memoryHeapCount; ++i) {
        if (mDeviceInfo.memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            *device_memory += mDeviceInfo.memProps.memoryHeaps[i].size;
        }
    }

    return true;
}

const VkPhysicalDeviceProperties VkEmulation::getPhysicalDeviceProperties() const {
    return mDeviceInfo.physdevProps;
}

RepresentativeColorBufferMemoryTypeInfo VkEmulation::getRepresentativeColorBufferMemoryTypeInfo()
    const {
    return mRepresentativeColorBufferMemoryTypeInfo;
}

void VkEmulation::onVkDeviceLost() { VkDecoderGlobalState::get()->on_DeviceLost(); }

std::unique_ptr<DisplaySurface> VkEmulation::createDisplaySurface(
    FBNativeWindowType window, uint32_t width, uint32_t height) {
    auto surfaceVk = DisplaySurfaceVk::create(*mIvk, mInstance, window);
    if (!surfaceVk) {
        GFXSTREAM_ERROR("Failed to create DisplaySurfaceVk.");
        return nullptr;
    }

    return std::make_unique<DisplaySurface>(width, height, std::move(surfaceVk));
}

#ifdef __APPLE__
MTLResource_id VkEmulation::getMtlResourceFromVkDeviceMemory(VulkanDispatch* vk,
                                                             VkDeviceMemory memory) {
    if (memory == VK_NULL_HANDLE) {
        GFXSTREAM_WARNING("Requested metal resource handle for null memory!");
        return nullptr;
    }

    VkMemoryGetMetalHandleInfoEXT getMetalHandleInfo = {
        VK_STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO_EXT,
        nullptr,
        memory,
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT
    };

    MTLResource_id outputHandle = nullptr;
    vk->vkGetMemoryMetalHandleEXT(mDevice, &getMetalHandleInfo, &outputHandle);
    if (outputHandle == nullptr) {
        GFXSTREAM_ERROR("vkGetMemoryMetalHandleEXT returned null");
    }
    return outputHandle;
}
#endif

#ifdef __ANDROID__
bool IsDeferredLayoutAhbSupported(const VkImageCreateInfo* imageCreateInfo) {
    return imageCreateInfo && imageCreateInfo->extent.width > 0 &&
           imageCreateInfo->extent.height > 0 && imageCreateInfo->mipLevels == 1 &&
           imageCreateInfo->arrayLayers == 1 &&
           vk_util::vkFormatToAhbFormat(resolveAhbFormat(imageCreateInfo->format)) != 0;
}

// Derives the canonical AHB shape (format, usage, extent) shared between guest deferred-layout
// probes and ColorBuffer allocations. ColorBuffers allocate AHB-backed VkImages with
// VK_IMAGE_TILING_OPTIMAL, so derive usage from the optimal format-support entry when available
// and omit VK_IMAGE_USAGE_STORAGE_BIT (which ColorBuffers never set and some Grallocs reject on
// non-BLOB 2D formats).
AhbShapeKey VkEmulation::computeAhbShapeKey(const VkImageCreateInfo* imageCreateInfo) const {
    const VkFormat resolvedFormat = resolveAhbFormat(imageCreateInfo->format);
    const ImageSupportInfo* supportInfo =
        mImageSupportInfo.GetSupportedInfo(resolvedFormat, VK_IMAGE_TILING_OPTIMAL);
    if (!supportInfo) {
        supportInfo = mImageSupportInfo.GetSupportedInfo(resolvedFormat, imageCreateInfo->tiling);
    }
    const VkImageUsageFlags vkUsage =
        supportInfo ? supportInfo->usageFlags : imageCreateInfo->usage;

    uint64_t ahbUsage = 0;
    if (vkUsage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) {
        ahbUsage |= AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    }
    if (vkUsage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        ahbUsage |= AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
    }
    if (ahbUsage == 0) {
        ahbUsage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    }

    return AhbShapeKey{
        .width = imageCreateInfo->extent.width,
        .height = imageCreateInfo->extent.height,
        .layers = 1,
        .ahbFormat = vk_util::vkFormatToAhbFormat(resolvedFormat),
        .ahbUsage = ahbUsage,
    };
}

std::optional<CachedAhbLayout> VkEmulation::findCachedDeferredLayout(
    const VkImageCreateInfo* imageCreateInfo) const {
    if (!IsDeferredLayoutAhbSupported(imageCreateInfo)) {
        return std::nullopt;
    }
    const AhbShapeKey key = computeAhbShapeKey(imageCreateInfo);
    std::lock_guard<std::mutex> deferredLock(mDeferredLayoutMutex);
    auto it = mDeferredLayoutCache.find(key);
    if (it == mDeferredLayoutCache.end()) {
        return std::nullopt;
    }
    return it->second;
}

void VkEmulation::recordCachedDeferredLayout(const VkImageCreateInfo* imageCreateInfo,
                                             const CachedAhbLayout& layout) {
    if (!IsDeferredLayoutAhbSupported(imageCreateInfo) || layout.size == 0) {
        return;
    }
    const AhbShapeKey key = computeAhbShapeKey(imageCreateInfo);
    std::lock_guard<std::mutex> deferredLock(mDeferredLayoutMutex);
    mDeferredLayoutCache[key] = layout;
}

AHardwareBuffer* VkEmulation::allocAhb(const VkImageCreateInfo* imageCreateInfo) const {
    if (!IsDeferredLayoutAhbSupported(imageCreateInfo)) {
        return nullptr;
    }
    const AhbShapeKey shape = computeAhbShapeKey(imageCreateInfo);
    if (shape.ahbFormat == 0) {
        return nullptr;
    }

    AHardwareBuffer_Desc desc = {
        .width = shape.width,
        .height = shape.height,
        .layers = shape.layers,
        .format = shape.ahbFormat,
        .usage = shape.ahbUsage,
    };

    const uint64_t initialUsage = desc.usage;
    AHardwareBuffer* ahb = nullptr;
    int ahbRes = AHardwareBuffer_allocate(&desc, &ahb);
    if ((ahbRes != 0 || !ahb) && (desc.usage & AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER) != 0) {
        // Some Gralloc implementations register high-bit-depth formats (such as RGBA_FP16 or
        // RGB10A2) only under GPU_SAMPLED_IMAGE and reject GPU_FRAMEBUFFER, even though the host
        // Vulkan driver supports rendering to the imported buffer.
        desc.usage = (desc.usage & ~AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER) |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
        ahb = nullptr;
        ahbRes = AHardwareBuffer_allocate(&desc, &ahb);
    }
    if (ahbRes != 0 || !ahb) {
        GFXSTREAM_WARNING(
            "AHardwareBuffer_allocate failed (err=%d) for %ux%u format=0x%x "
            "initialUsage=0x%" PRIx64 " finalUsage=0x%" PRIx64 ".",
            ahbRes, imageCreateInfo->extent.width, imageCreateInfo->extent.height, shape.ahbFormat,
            initialUsage, desc.usage);
        return nullptr;
    }
    return ahb;
}

void VkEmulation::stashPendingDeferredLayoutAhb(const VkImageCreateInfo* imageCreateInfo,
                                                AHardwareBuffer* ahb) {
    if (!ahb) {
        return;
    }
    if (!IsDeferredLayoutAhbSupported(imageCreateInfo)) {
        AHardwareBuffer_release(ahb);
        return;
    }
    const AhbShapeKey key = computeAhbShapeKey(imageCreateInfo);
    bool inserted = false;
    {
        std::lock_guard<std::mutex> deferredLock(mDeferredLayoutMutex);
        inserted = mPendingDeferredLayoutAhbs.try_emplace(key, ahb).second;
    }
    if (!inserted) {
        AHardwareBuffer_release(ahb);
    }
}

AHardwareBuffer* VkEmulation::takePendingDeferredLayoutAhb(
    const VkImageCreateInfo* imageCreateInfo) {
    if (!IsDeferredLayoutAhbSupported(imageCreateInfo)) {
        return nullptr;
    }
    const AhbShapeKey key = computeAhbShapeKey(imageCreateInfo);
    std::lock_guard<std::mutex> deferredLock(mDeferredLayoutMutex);
    auto it = mPendingDeferredLayoutAhbs.find(key);
    if (it == mPendingDeferredLayoutAhbs.end()) {
        return nullptr;
    }
    AHardwareBuffer* ahb = it->second;
    mPendingDeferredLayoutAhbs.erase(it);
    return ahb;
}

std::optional<VkEmulation::PreparedUdmabufImport> VkEmulation::prepareUdmabufDmaBufImportLocked(
    VulkanDispatch* vk, ColorBufferInfo* cbInfoPtr, VkDeviceSize minSize) {
    if (!mUdmabufCreator || !vk || !vk->vkGetMemoryFdPropertiesKHR || !cbInfoPtr) {
        return std::nullopt;
    }

    const VkDeviceSize requestedDmaBufSize =
        ALIGN(std::max<VkDeviceSize>(minSize, kPageSize), kPageSize);
    gfxstream::base::SharedMemory shmem(
        "vk-cb-dmabuf-" + std::to_string(getpid()) + "-" + std::to_string(cbInfoPtr->handle),
        requestedDmaBufSize);
    const int shmErr = shmem.createNoMapping(0600);
    if (shmErr != 0) {
        GFXSTREAM_ERROR(
            "ColorBuffer %u: failed to create SharedMemory (size=%zu) for DMA_BUF backing: %s.",
            cbInfoPtr->handle, shmem.size(), strerror(shmErr < 0 ? -shmErr : shmErr));
        return std::nullopt;
    }

    const VkDeviceSize dmabufSize = static_cast<VkDeviceSize>(shmem.size());
    auto udmabufOpt = mUdmabufCreator->handleFromSharedMemory(shmem);
    if (!udmabufOpt || *udmabufOpt < 0) {
        GFXSTREAM_ERROR(
            "ColorBuffer %u: failed to create udmabuf (size=%" PRIu64 ") for DMA_BUF backing.",
            cbInfoPtr->handle, static_cast<uint64_t>(dmabufSize));
        return std::nullopt;
    }
    gfxstream::base::ManagedDescriptor importFd(*udmabufOpt);

    VkMemoryFdPropertiesKHR fdProps = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    const VkResult fdPropsRes = vk->vkGetMemoryFdPropertiesKHR(
        mDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, *importFd.get(), &fdProps);
    const uint32_t imageTypeBits = cbInfoPtr->imageMemReqs.memoryTypeBits
                                       ? cbInfoPtr->imageMemReqs.memoryTypeBits
                                       : fdProps.memoryTypeBits;
    const uint32_t combinedBits = fdProps.memoryTypeBits & imageTypeBits;
    if (fdPropsRes != VK_SUCCESS || !combinedBits) {
        GFXSTREAM_ERROR(
            "ColorBuffer %u: incompatible DMA_BUF udmabuf memoryTypeBits "
            "(res=%s, fdBits=0x%x, imgBits=0x%x).",
            cbInfoPtr->handle, string_VkResult(fdPropsRes), fdProps.memoryTypeBits,
            cbInfoPtr->imageMemReqs.memoryTypeBits);
        return std::nullopt;
    }

    const int rawExportFd = fcntl(*importFd.get(), F_DUPFD_CLOEXEC, 0);
    if (rawExportFd < 0) {
        GFXSTREAM_ERROR("ColorBuffer %u: fcntl(F_DUPFD_CLOEXEC) failed: %s", cbInfoPtr->handle,
                        strerror(errno));
        return std::nullopt;
    }
    gfxstream::base::ManagedDescriptor exportFd(rawExportFd);

    const VkMemoryPropertyFlags dmabufMemPropFilter = FilterCompatibleMemoryPropertyFlags(
        mDeviceInfo.memProps, combinedBits, cbInfoPtr->memoryProperty);
    const uint32_t memTypeIndex = getValidMemoryTypeIndex(combinedBits, dmabufMemPropFilter);
    if (dmabufMemPropFilter != cbInfoPtr->memoryProperty &&
        memTypeIndex < mDeviceInfo.memProps.memoryTypeCount) {
        cbInfoPtr->memoryProperty =
            mDeviceInfo.memProps.memoryTypes[memTypeIndex].propertyFlags &
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (cbInfoPtr->imageMemReqs.size == 0) {
        cbInfoPtr->imageMemReqs.size = dmabufSize;
    }

    return PreparedUdmabufImport{
        .importFd = std::move(importFd),
        .exportFd = std::move(exportFd),
        .size = dmabufSize,
        .memoryTypeIndex = memTypeIndex,
    };
}
#endif

// Precondition: sVkEmulation has valid device support info
bool VkEmulation::allocExternalMemory(VulkanDispatch* vk, VkEmulation::ExternalMemoryInfo* info,
                                      Optional<uint64_t> deviceAlignment,
                                      Optional<VkBuffer> bufferForDedicatedAllocation,
                                      Optional<VkImage> imageForDedicatedAllocation,
                                      Optional<ColorBufferInfo*> colorBufferInfo) {
    VkExportMemoryAllocateInfo exportAi = { // filled, if supported
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO
    };

    VkMemoryDedicatedAllocateInfo dedicatedAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = VK_NULL_HANDLE,
        .buffer = VK_NULL_HANDLE,
    };

    VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = nullptr,
        .allocationSize = info->size,
        .memoryTypeIndex = info->typeIndex,
    };
    VkImportMemoryHostPointerInfoEXT importInfoHostPtr = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = NULL,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = nullptr,
    };
#if defined(__QNX__)
    VkImportScreenBufferInfoQNX importInfoQnx = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SCREEN_BUFFER_INFO_QNX,
        .pNext = nullptr,
        .buffer = nullptr,
    };
#endif
#ifdef __ANDROID__
    // Declared here (not inside the AndroidAHB switch case) so they outlive the
    // vkAllocateMemory call below: vk_append_struct() stores pointers to them in
    // allocInfoChain, which is only consumed at allocation time.
    VkImportAndroidHardwareBufferInfoANDROID importAhbInfo = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = nullptr,
        .buffer = nullptr,
    };
    VkImportMemoryFdInfoKHR importDmaBufFdInfo = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = nullptr,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = -1,
    };
    gfxstream::base::ManagedDescriptor importDmaBufFd;
    gfxstream::base::ManagedDescriptor exportDmaBufFd;
    bool useAndroidDmaBufExport = false;
#endif

    auto allocInfoChain = vk_make_chain_iterator(&allocInfo);

    if (bufferForDedicatedAllocation.hasValue() || imageForDedicatedAllocation.hasValue()) {
        info->dedicatedAllocation = true;
        if (bufferForDedicatedAllocation.hasValue()) {
            dedicatedAllocInfo.buffer = *bufferForDedicatedAllocation;
        }
        if (imageForDedicatedAllocation.hasValue()) {
            dedicatedAllocInfo.image = *imageForDedicatedAllocation;
        }
        vk_append_struct(&allocInfoChain, &dedicatedAllocInfo);
    }

    switch (getExternalMemoryMode()) {
        // For host-allocation external memory mode, allocate host side memory first, then import
        case ExternalMemory::Mode::HostAllocation: {
            // TODO(b/409769371): use HeapMemory?
            VkDeviceSize alignment = externalMemoryHostProperties().minImportedHostPointerAlignment;
            VkDeviceSize alignedSize = ALIGN(allocInfo.allocationSize, alignment);
#ifdef _WIN32
        void* hostAllocation = _aligned_malloc(alignedSize, alignment);
#else
        void* hostAllocation = aligned_alloc(alignment, alignedSize);
#endif
        if (!hostAllocation) {
            GFXSTREAM_ERROR("%s: Could not allocated host memory with size %llu, alignment %llu",
                            __func__, alignedSize, alignment);
            return false;
        }

        // TODO(b/409769371): this is mainly not necessary as software renderers would generally use
        // single memory type anyways, check number of memory types first before doing a check
        VkMemoryHostPointerPropertiesEXT memoryHostPointerProperties = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
            .pNext = NULL,
            .memoryTypeBits = 0,
        };

        // Swiftshader has a bug in their vkGetMemoryHostPointerPropertiesEXT implementation
        // Ref: https://github.com/google/swiftshader/pull/32
        const bool swiftshader =
            (gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD").compare("swiftshader") ==
             0);
        if (!swiftshader) {
            vk->vkGetMemoryHostPointerPropertiesEXT(
                mDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hostAllocation,
                &memoryHostPointerProperties);
            uint32_t requestedBits = (1u << allocInfo.memoryTypeIndex);
            if ((requestedBits & memoryHostPointerProperties.memoryTypeBits) == 0) {
                static bool errorReported = false;
                if (!errorReported) {
                    GFXSTREAM_ERROR(
                        "%s: Cannot allocate external memory on memory type 0x%x, supported bits "
                        "0x%x",
                        __func__, requestedBits, memoryHostPointerProperties.memoryTypeBits);
                        errorReported = true;
                }
            }
        }

        // Update allocation size
        info->size = alignedSize;
        allocInfo.allocationSize = alignedSize;
        info->hostAllocationPtr = hostAllocation;
        importInfoHostPtr.pHostPointer = hostAllocation;
        vk_append_struct(&allocInfoChain, &importInfoHostPtr);
        break;
        }

#if defined(__QNX__)
        case ExternalMemory::Mode::QnxScreenBuffer: {
            if (colorBufferInfo) {
                // Use QnxScreenBuffer external memory mode, export-from-Vulkan is not available;
                // So, do server-side allocation first, then import to Vulkan.
                // Note: External memory is only supported for ColorBuffers, in this case.
                auto cbInfoPtr = *colorBufferInfo;
                std::string bufferName = std::string("VkColorBuffer-") + std::to_string(cbInfoPtr->handle);
                auto screenStreamBuffer = gfxstream::qnx::createScreenStreamBuffer(
                    cbInfoPtr->width, cbInfoPtr->height, cbInfoPtr->format, bufferName);
                if (!screenStreamBuffer) {
                    GFXSTREAM_ERROR(
                        "Could not create QNX Screen stream-buffer to emulate external memory "
                        "allocation (handle: %d, width: %d, height: %d, GfxstreamFormat: %s)",
                        cbInfoPtr->handle, cbInfoPtr->width, cbInfoPtr->height,
                        ToString(cbInfoPtr->format));
                    return false;
                }

                // Query Vulkan properties of the created screenBuffer
                VkScreenBufferPropertiesQNX screenBufferProps = {
                    VK_STRUCTURE_TYPE_SCREEN_BUFFER_PROPERTIES_QNX,
                    0,
                };
                VkResult queryRes = mDvk->vkGetScreenBufferPropertiesQNX(
                    mDevice, screenStreamBuffer->second, &screenBufferProps);
                if (VK_SUCCESS != queryRes) {
                    GFXSTREAM_ERROR("Failed to get QNX Screen Buffer properties, VK error: %s",
                                    string_VkResult(queryRes));
                    return false;
                }
                // Check the the allocated size is big enough to match ColorBuffer image memory
                // requirements
                if (screenBufferProps.allocationSize < info->size) {
                    GFXSTREAM_ERROR(
                        "QNX Screen buffer allocationSize (0x%lx) is not large enough for "
                        "ColorBuffer "
                        "image "
                        "size requirements (0x%lx)",
                        screenBufferProps.allocationSize, info->size);
                    return false;
                }
                // Update allocation size to match that of the screenBuffer
                info->size = screenBufferProps.allocationSize;
                allocInfo.allocationSize = info->size;

                // Check that there is a memoryType that covers both the VkImage and the
                // screenBuffer memory requirements
                uint32_t combinedMemoryTypeBits =
                    screenBufferProps.memoryTypeBits & cbInfoPtr->imageMemReqs.memoryTypeBits;
                if (!combinedMemoryTypeBits) {
                    GFXSTREAM_WARNING(
                        "WARNING -- There is no common memory type for both screenBuffer "
                        "requirements (0x%x) "
                        "and VkImage requirements (0x%x) for ColorBuffer: %d. Defaulting to "
                        "selection based of the Screen Buffer's memoryTypeBits on their own.",
                        screenBufferProps.memoryTypeBits, cbInfoPtr->imageMemReqs.memoryTypeBits,
                        cbInfoPtr->handle);
                    combinedMemoryTypeBits = screenBufferProps.memoryTypeBits;
                }
                // Update the memory type:
                info->typeIndex =
                    getValidMemoryTypeIndex(combinedMemoryTypeBits, cbInfoPtr->memoryProperty);
                allocInfo.memoryTypeIndex = info->typeIndex;

                info->qnxScreenStreamHandle = screenStreamBuffer->first;
                info->qnxScreenBufferHandle = screenStreamBuffer->second;
                GFXSTREAM_DEBUG(
                    "Created screen_buffer_t for ColorBuffer: %d (width: %d, height: %d, "
                    "GfxstreamFormat: %s)",
                    cbInfoPtr->handle, cbInfoPtr->width, cbInfoPtr->height,
                    ToString(cbInfoPtr->format));

                importInfoQnx.buffer = info->qnxScreenBufferHandle;
                vk_append_struct(&allocInfoChain, &importInfoQnx);

                // Mark as external-compatible here; allocation will exit early as there is no
                // VkMemory "get()" (export) operation available
                cbInfoPtr->externalMemoryCompatible = true;
            }

            break;
        }
#endif
        case ExternalMemory::Mode::AndroidAHB: {
#ifdef __ANDROID__
            if (colorBufferInfo && (*colorBufferInfo)->useDmaBufBacking) {
                auto cbInfoPtr = *colorBufferInfo;
                if (cbInfoPtr->dmaBufExportable) {
                    useAndroidDmaBufExport = true;
                } else {
                    auto prepared = prepareUdmabufDmaBufImportLocked(vk, cbInfoPtr, info->size);
                    if (!prepared) {
                        GFXSTREAM_ERROR(
                            "ColorBuffer %u: DMA_BUF backing requested without export or udmabuf.",
                            cbInfoPtr->handle);
                        return false;
                    }
                    info->typeIndex = prepared->memoryTypeIndex;
                    allocInfo.memoryTypeIndex = info->typeIndex;
                    // For dedicated image allocations, Vulkan requires allocationSize to match the
                    // image's VkMemoryRequirements::size even when the backing dmabuf is rounded up
                    // to host page size (VUID-VkMemoryDedicatedAllocateInfo-image-02964).
                    const VkDeviceSize effectiveSize =
                        (imageForDedicatedAllocation.hasValue() && info->size != 0)
                            ? info->size
                            : prepared->size;
                    info->size = effectiveSize;
                    allocInfo.allocationSize = effectiveSize;
                    importDmaBufFd = std::move(prepared->importFd);
                    exportDmaBufFd = std::move(prepared->exportFd);
                    importDmaBufFdInfo.fd = *importDmaBufFd.get();
                    vk_append_struct(&allocInfoChain, &importDmaBufFdInfo);
                }
                break;
            }
            // Prefer allocating the AHardwareBuffer via Gralloc and import to work around
            // Vulkan drivers which are unable to export until after `vkBindImageMemory()`
            // (e.g. b/516865218). AHB allocate+import is the standard path on Android and
            // works on both mobile GPUs and the affected drivers. If any step below fails,
            // we break and fall back to the default (non-AHB) allocation path.
            if (colorBufferInfo) {
                auto cbInfoPtr = *colorBufferInfo;

                // A same-shaped image that hit a cache-miss deferred layout probe earlier (see
                // on_vkCreateImage) transfers single ownership of its probe AHB here so the
                // ColorBuffer can adopt it directly instead of allocating a second AHB.
                AHardwareBuffer* ahb =
                    takePendingDeferredLayoutAhb(&cbInfoPtr->imageCreateInfoShallow);
                if (ahb) {
                    GFXSTREAM_INFO("DL-AHB adopted pending ahb=%p for ColorBuffer %u (%ux%u)",
                                   (void*)ahb, cbInfoPtr->handle, cbInfoPtr->width,
                                   cbInfoPtr->height);
                } else {
                    ahb = allocAhb(&cbInfoPtr->imageCreateInfoShallow);
                }
                if (!ahb) {
                    GFXSTREAM_WARNING(
                        "Falling back to non-exportable allocation for ColorBuffer %u (%ux%u).",
                        cbInfoPtr->handle, cbInfoPtr->width, cbInfoPtr->height);
                    break;
                }

                // Query Vulkan properties of the AHB
                VkAndroidHardwareBufferPropertiesANDROID ahbProps = {
                    .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
                };
                VkResult propsRes = vk->vkGetAndroidHardwareBufferPropertiesANDROID(
                    mDevice, ahb, &ahbProps);
                if (propsRes != VK_SUCCESS) {
                    GFXSTREAM_WARNING(
                        "vkGetAndroidHardwareBufferPropertiesANDROID failed: %s. "
                        "Falling back to non-exportable allocation.",
                        string_VkResult(propsRes));
                    AHardwareBuffer_release(ahb);
                    break;
                }

                // Find a memory type that satisfies both the image and AHB requirements.
                // When the host driver defers image memory requirements until bind,
                // imageMemReqs.memoryTypeBits is 0; fall back to ahbProps.memoryTypeBits.
                const uint32_t imageTypeBits = cbInfoPtr->imageMemReqs.memoryTypeBits
                                                   ? cbInfoPtr->imageMemReqs.memoryTypeBits
                                                   : ahbProps.memoryTypeBits;
                uint32_t combinedBits = ahbProps.memoryTypeBits & imageTypeBits;
                if (!combinedBits) {
                    GFXSTREAM_WARNING(
                        "No common memory type for AHB (0x%x) and image (0x%x). "
                        "Falling back to non-exportable allocation.",
                        ahbProps.memoryTypeBits, cbInfoPtr->imageMemReqs.memoryTypeBits);
                    AHardwareBuffer_release(ahb);
                    break;
                }

                // Pick a compatible memory type from the combined bits (relaxing the property
                // filter when Gralloc places a linear AHB in a host-visible-only heap).
                const VkMemoryPropertyFlags ahbMemPropFilter = FilterCompatibleMemoryPropertyFlags(
                    mDeviceInfo.memProps, combinedBits, cbInfoPtr->memoryProperty);
                info->typeIndex = getValidMemoryTypeIndex(combinedBits, ahbMemPropFilter);
                if (ahbMemPropFilter != cbInfoPtr->memoryProperty &&
                    info->typeIndex < mDeviceInfo.memProps.memoryTypeCount) {
                    cbInfoPtr->memoryProperty =
                        mDeviceInfo.memProps.memoryTypes[info->typeIndex].propertyFlags &
                        (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
                }
                allocInfo.memoryTypeIndex = info->typeIndex;
                info->size = ahbProps.allocationSize;
                allocInfo.allocationSize = ahbProps.allocationSize;
                if (cbInfoPtr->imageMemReqs.size == 0) {
                    cbInfoPtr->imageMemReqs.size = ahbProps.allocationSize;
                }

                // Importing an AHardwareBuffer for an image requires a dedicated allocation on
                // drivers that enforce dedicated image AHB imports.
                if (!info->dedicatedAllocation && cbInfoPtr->image != VK_NULL_HANDLE) {
                    info->dedicatedAllocation = true;
                    dedicatedAllocInfo.image = cbInfoPtr->image;
                    vk_append_struct(&allocInfoChain, &dedicatedAllocInfo);
                }

                // Chain the import info (declared at function scope above so it outlives
                // the vkAllocateMemory call that consumes allocInfoChain).
                importAhbInfo.buffer = ahb;
                vk_append_struct(&allocInfoChain, &importAhbInfo);

                // Store the AHB handle for lifetime management (released in freeExternalMemoryLocked)
                info->handleInfo = ExternalHandleInfo{
                    .handle = reinterpret_cast<ExternalHandleType>(ahb),
                    .streamHandleType = STREAM_HANDLE_TYPE_PLATFORM_AHB,
                };
                cbInfoPtr->externalMemoryCompatible = true;

                GFXSTREAM_DEBUG(
                    "ColorBuffer %u: imported AHB (%ux%u, format=%s) into Vulkan "
                    "(memoryTypeIndex=%u, size=%" PRIu64 ")",
                    cbInfoPtr->handle, cbInfoPtr->width, cbInfoPtr->height,
                    string_VkFormat(cbInfoPtr->imageCreateInfoShallow.format), info->typeIndex,
                    (uint64_t)ahbProps.allocationSize);
            }
#endif
            break;
        }

        default:
            // The default behavior is exporting the memory using some getMemory() function
            // interface after allocation.
            break;
    }

    // HostAllocation mode uses host side allocation and should not add VkExportMemoryAllocateInfo.
    // AndroidAHB mode uses AHardwareBuffer_allocate + import (or udmabuf DMA_BUF import) for
    // ColorBuffers instead of export. Only AHB imports must skip vkMapMemory()
    // (VUID-vkMapMemory-memory-02389); HOST_VISIBLE udmabuf imports must still map into mappedPtr.
    bool isAndroidAhbImport = false;
    bool isAndroidDmaBufImport = false;
#ifdef __ANDROID__
    if (getExternalMemoryMode() == ExternalMemory::Mode::AndroidAHB) {
        isAndroidAhbImport = importAhbInfo.buffer != nullptr;
        isAndroidDmaBufImport = importDmaBufFd.get().has_value();
    }
#endif
    const bool isAndroidExternalImport = isAndroidAhbImport || isAndroidDmaBufImport;
    if (!deviceAlignment.hasValue() && isAndroidDmaBufImport && colorBufferInfo &&
        !info->dedicatedAllocation &&
        (*colorBufferInfo)->imageCreateInfoShallow.tiling !=
            VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
        ((*colorBufferInfo)->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
        (*colorBufferInfo)->imageMemReqs.alignment != 0) {
        deviceAlignment = (*colorBufferInfo)->imageMemReqs.alignment;
    }

    if (mDeviceInfo.supportsExternalMemoryExport &&
        getExternalMemoryMode() != ExternalMemory::Mode::HostAllocation &&
        !isAndroidExternalImport) {
#ifdef __ANDROID__
        if (useAndroidDmaBufExport) {
            exportAi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        } else
#endif
        {
            exportAi.handleTypes =
                static_cast<VkExternalMemoryHandleTypeFlags>(getDefaultExternalMemoryHandleType());

            if (mDeviceInfo.supportsDmaBuf &&
                getExternalMemoryMode() != ExternalMemory::Mode::AndroidAHB) {
                exportAi.handleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            }
        }

        vk_append_struct(&allocInfoChain, &exportAi);
        info->opaqueFdExportable =
            (exportAi.handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT) != 0;
    }

    bool memoryAllocated = false;
    std::vector<VkDeviceMemory> allocationAttempts;
    constexpr size_t kMaxAllocationAttempts = 20u;
    while (!memoryAllocated) {
        VkResult allocRes = vk->vkAllocateMemory(mDevice, &allocInfo, nullptr, &info->memory);

        if (allocRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "allocExternalMemory: failed in vkAllocateMemory: %s (%d), "
                "allocationSize=%" PRIu64 ", memoryTypeIndex=%u",
                string_VkResult(allocRes), static_cast<int>(allocRes),
                static_cast<uint64_t>(allocInfo.allocationSize), allocInfo.memoryTypeIndex);
            break;
        }
#ifdef __ANDROID__
        // Vulkan takes ownership of an imported POSIX fd upon successful vkAllocateMemory.
        if (importDmaBufFd.get().has_value()) {
            (void)importDmaBufFd.release();
        }
#endif

        if (!isAndroidAhbImport &&
            (mDeviceInfo.memProps.memoryTypes[info->typeIndex].propertyFlags &
             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            VkResult mapRes =
                vk->vkMapMemory(mDevice, info->memory, 0, info->size, 0, &info->mappedPtr);
            if (mapRes != VK_SUCCESS) {
                GFXSTREAM_ERROR(
                    "allocExternalMemory: failed in vkMapMemory: %s (%d), "
                    "allocationSize=%" PRIu64 ", memoryTypeIndex=%u",
                    string_VkResult(mapRes), static_cast<int>(mapRes),
                    static_cast<uint64_t>(allocInfo.allocationSize), allocInfo.memoryTypeIndex);
                // Ensure the allocated VkDeviceMemory is freed before releasing any underlying
                // host-allocation view below.
                allocationAttempts.push_back(info->memory);
                info->memory = VK_NULL_HANDLE;
                break;
            }
        }

        uint64_t mappedPtrPageOffset = reinterpret_cast<uint64_t>(info->mappedPtr) % kPageSize;

        if (  // don't care about alignment (e.g. device-local memory)
            !deviceAlignment.hasValue() ||
            // If device has an alignment requirement larger than current
            // host pointer alignment (i.e. the lowest 1 bit of mappedPtr),
            // the only possible way to make mappedPtr valid is to ensure
            // that it is already aligned to page.
            mappedPtrPageOffset == 0u ||
            // If device has an alignment requirement smaller or equals to
            // current host pointer alignment, clients can set a offset
            // |kPageSize - mappedPtrPageOffset| in vkBindImageMemory to
            // make it aligned to page and compatible with device
            // requirements.
            (kPageSize - mappedPtrPageOffset) % deviceAlignment.value() == 0) {
            // allocation success.
            memoryAllocated = true;
        } else {
            if (info->mappedPtr != nullptr) {
                vk->vkUnmapMemory(mDevice, info->memory);
                info->mappedPtr = nullptr;
            }
            allocationAttempts.push_back(info->memory);

            GFXSTREAM_DEBUG("allocExternalMemory: attempt #%zu failed; deviceAlignment: %" PRIu64
                            ", mappedPtrPageOffset: %" PRIu64,
                            __func__, allocationAttempts.size(), deviceAlignment.valueOr(0),
                            mappedPtrPageOffset);

            // Imported dmabuf fds are consumed by the first successful vkAllocateMemory call, so
            // do not retry with the already-transferred fd.
            if (isAndroidDmaBufImport || allocationAttempts.size() >= kMaxAllocationAttempts) {
                GFXSTREAM_DEBUG(
                    "allocExternalMemory: unable to allocate memory with CPU mapped ptr aligned to "
                    "page");
                break;
            }
        }
    }

    // clean up previous failed attempts
    for (const auto& mem : allocationAttempts) {
        vk->vkFreeMemory(mDevice, mem, nullptr /* allocator */);
    }
    if (!memoryAllocated) {
        info->memory = VK_NULL_HANDLE;
        info->mappedPtr = nullptr;
#ifdef __ANDROID__
        if (importAhbInfo.buffer != nullptr) {
            AHardwareBuffer_release(importAhbInfo.buffer);
            importAhbInfo.buffer = nullptr;
            info->handleInfo = std::nullopt;
        }
#endif
        return false;
    }

#ifdef __ANDROID__
    if (auto rawExportFd = exportDmaBufFd.release()) {
        info->handleInfo = ExternalHandleInfo{
            .handle = *rawExportFd,
            .streamHandleType = STREAM_HANDLE_TYPE_MEM_DMABUF,
        };
        if (colorBufferInfo) {
            (*colorBufferInfo)->externalMemoryCompatible = true;
        }
    }
#endif

    if (!mDeviceInfo.supportsExternalMemoryExport) {
        return true;
    }

    uint32_t streamHandleType = 0;
    VkResult exportRes = VK_SUCCESS;
    bool validHandle = false;

    switch (mDeviceInfo.externalMemoryMode) {
        case ExternalMemory::Mode::OpaqueFd:
        case ExternalMemory::Mode::DmaBuf: {
            streamHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_FD;
            VkExternalMemoryHandleTypeFlagBits vkHandleType =
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
            if (mDeviceInfo.supportsDmaBuf ||
                mDeviceInfo.externalMemoryMode == ExternalMemory::Mode::DmaBuf) {
                vkHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                streamHandleType = STREAM_HANDLE_TYPE_MEM_DMABUF;
            }

            VkMemoryGetFdInfoKHR getFdInfo = {
                VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                0,
                info->memory,
                vkHandleType,
            };
            int exportFd = -1;
            exportRes = vk->vkGetMemoryFdKHR(mDevice, &getFdInfo, &exportFd);
            validHandle = (VK_SUCCESS == exportRes) && (-1 != exportFd);
            info->handleInfo = ExternalHandleInfo{
                .handle = exportFd,
                .streamHandleType = streamHandleType,
            };
            break;
        }

        case ExternalMemory::Mode::OpaqueWin32: {
#ifdef _WIN32
            VkMemoryGetWin32HandleInfoKHR getWin32HandleInfo = {
                VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
                0,
                info->memory,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            };
            HANDLE exportHandle = NULL;
            exportRes = vk->vkGetMemoryWin32HandleKHR(mDevice, &getWin32HandleInfo, &exportHandle);
            validHandle = (VK_SUCCESS == exportRes) && (NULL != exportHandle);
            info->handleInfo = ExternalHandleInfo{
                .handle = reinterpret_cast<ExternalHandleType>(exportHandle),
                .streamHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32,
            };
#endif
            break;
        }

        case ExternalMemory::Mode::AndroidAHB: {
#ifdef __ANDROID__
            // If an AHB or DMA_BUF was already allocated and imported in the pre-allocation
            // switch above, handleInfo is already set. Skip export.
            if (info->handleInfo &&
                (info->handleInfo->streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB ||
                 info->handleInfo->streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF)) {
                validHandle = true;
                exportRes = VK_SUCCESS;
            } else if (useAndroidDmaBufExport && vk->vkGetMemoryFdKHR) {
                VkMemoryGetFdInfoKHR getFdInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                    .pNext = nullptr,
                    .memory = info->memory,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                };
                int exportFd = -1;
                exportRes = vk->vkGetMemoryFdKHR(mDevice, &getFdInfo, &exportFd);
                validHandle = (VK_SUCCESS == exportRes) && (exportFd >= 0);
                if (validHandle) {
                    info->handleInfo = ExternalHandleInfo{
                        .handle = exportFd,
                        .streamHandleType = STREAM_HANDLE_TYPE_MEM_DMABUF,
                    };
                }
            } else {
                // Fallback: use the old export path if AHB import wasn't used
                VkMemoryGetAndroidHardwareBufferInfoANDROID getAhbInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                    .pNext = nullptr,
                    .memory = info->memory,
                };
                AHardwareBuffer* exportHandle = nullptr;
                exportRes =
                    vk->vkGetMemoryAndroidHardwareBufferANDROID(mDevice, &getAhbInfo, &exportHandle);
                validHandle = (VK_SUCCESS == exportRes) && (NULL != exportHandle);
                if (validHandle) {
                    info->handleInfo = ExternalHandleInfo{
                        .handle = reinterpret_cast<ExternalHandleType>(exportHandle),
                        .streamHandleType = STREAM_HANDLE_TYPE_PLATFORM_AHB,
                    };
                }
            }
#endif
            break;
        }

        case ExternalMemory::Mode::Metal: {
#ifdef __APPLE__
            info->externalMetalHandle = getMtlResourceFromVkDeviceMemory(vk, info->memory);
            validHandle = (nullptr != info->externalMetalHandle);
            if (validHandle) {
                CFRetain(info->externalMetalHandle);
                exportRes = VK_SUCCESS;
            } else {
                exportRes = VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
#endif
            break;
        }
        case ExternalMemory::Mode::HostAllocation: {
            validHandle = (nullptr != info->hostAllocationPtr);
            exportRes = validHandle ? VK_SUCCESS : VK_ERROR_INVALID_EXTERNAL_HANDLE;
            break;
        }
        default:
            GFXSTREAM_ERROR("%s: Unhandled external memory mode: %d", __func__,
                            mDeviceInfo.externalMemoryMode);
    }

    if (exportRes != VK_SUCCESS || !validHandle) {
        GFXSTREAM_WARNING("%s: Failed to get external memory, result: %s", __func__,
                          string_VkResult(exportRes));
        return false;
    }

    if (colorBufferInfo) {
        // The corresponding getMemory() function succeeded; mark ColorBuffer memory as
        // "external-compatible"
        (*colorBufferInfo)->externalMemoryCompatible = true;
    }

    return true;
}

void VkEmulation::freeExternalMemoryLocked(VulkanDispatch* vk,
                                           VkEmulation::ExternalMemoryInfo* info) {
    if (info->memory) {
        if (mDeviceInfo.memProps.memoryTypes[info->typeIndex].propertyFlags &
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            if (mOccupiedGpas.find(info->gpa) != mOccupiedGpas.end()) {
                mOccupiedGpas.erase(info->gpa);
                get_gfxstream_vm_operations().unmap_user_memory_async(info->gpa, info->sizeToPage);
                info->gpa = 0u;
            }

            if (info->mappedPtr != nullptr) {
                vk->vkUnmapMemory(mDevice, info->memory);
                info->mappedPtr = nullptr;
                info->pageAlignedHva = nullptr;
            }
        }

        vk->vkFreeMemory(mDevice, info->memory, nullptr);

        info->memory = VK_NULL_HANDLE;
    }

    if (info->handleInfo) {
#ifdef _WIN32
        CloseHandle(static_cast<HANDLE>(reinterpret_cast<void*>(info->handleInfo->handle)));
#elif defined(__ANDROID__)
        // An Android host is not necessarily in AndroidAHB mode, so the handle has to be released
        // according to its own type rather than the platform's default one.
        switch (info->handleInfo->streamHandleType) {
            case STREAM_HANDLE_TYPE_MEM_OPAQUE_FD:
            case STREAM_HANDLE_TYPE_MEM_DMABUF:
                close(static_cast<int>(info->handleInfo->handle));
                break;
            default:
                AHardwareBuffer_release(
                    static_cast<AHardwareBuffer*>(reinterpret_cast<void*>(info->handleInfo->handle)));
                break;
        }
#else
        switch (info->handleInfo->streamHandleType) {
            case STREAM_HANDLE_TYPE_MEM_OPAQUE_FD:
            case STREAM_HANDLE_TYPE_MEM_DMABUF:
                close(info->handleInfo->handle);
                break;
            default:
                break;
        }
#endif
        info->handleInfo = std::nullopt;
    }

#if defined(__APPLE__)
    if (info->externalMetalHandle) {
        CFRelease(info->externalMetalHandle);
    }
#endif
#if defined(__QNX__)
    // Note: Destroying the screen_stream_t will also destroy the underyling buffers.
    if (info->qnxScreenStreamHandle) {
        screen_destroy_stream(info->qnxScreenStreamHandle);
        info->qnxScreenStreamHandle = nullptr;
    }
    info->qnxScreenBufferHandle = nullptr;
#endif
    if (info->hostAllocationPtr) {
#ifdef _WIN32
        _aligned_free(info->hostAllocationPtr);
#else
        free(info->hostAllocationPtr);
#endif
        info->hostAllocationPtr = nullptr;
    }
}

bool VkEmulation::importExternalMemory(VulkanDispatch* vk, VkDevice targetDevice,
                                       const VkEmulation::ExternalMemoryInfo* info,
                                       VkMemoryDedicatedAllocateInfo* dedicatedAllocInfoPtr,
                                       VkDeviceMemory* out) {
    auto handleInfo = info->handleInfo;

    // Declare structures to ensure they are in scope for pNext
    VkImportMemoryFdInfoKHR importInfoFd = {};
    importInfoFd.fd = -1;
    bool ownsImportedFd = false;
#if defined(__ANDROID__)
    ManagedAhb ownedImportedAhb;
#endif
    VkImportMemoryHostPointerInfoEXT importInfoHostPtr;
#ifdef _WIN32
    VkImportMemoryWin32HandleInfoKHR importInfoWin32;
#elif defined(__QNX__)
    VkImportScreenBufferInfoQNX importInfoQnx;
#elif defined(__APPLE__)
    VkImportMemoryMetalHandleInfoEXT importInfoMetal;
#endif

    const void* importInfoPtr = nullptr;
    switch (mDeviceInfo.externalMemoryMode) {
        case ExternalMemory::Mode::AndroidAHB:
        case ExternalMemory::Mode::OpaqueFd:
        case ExternalMemory::Mode::DmaBuf: {
            if (!handleInfo) {
                GFXSTREAM_ERROR("importExternalMemory: external handle info is not available.");
                return false;
            }
            auto dupHandle = dupExternalMemory(handleInfo);
            if (!dupHandle) {
                GFXSTREAM_ERROR(
                    "importExternalMemory: Failed to duplicate handleInfo.handle: 0x%llx, "
                    "streamHandleType: %u",
                    static_cast<unsigned long long>(handleInfo->handle),
                    handleInfo->streamHandleType);
                return false;
            }
            importInfoFd = {
                VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                dedicatedAllocInfoPtr,
                (dupHandle->streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF)
                    ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                    : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                static_cast<int>(dupHandle->handle),
            };
            importInfoPtr = &importInfoFd;
            ownsImportedFd = (dupHandle->streamHandleType != STREAM_HANDLE_TYPE_PLATFORM_AHB);
#if defined(__ANDROID__)
            if (dupHandle->streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB) {
                ownedImportedAhb = dupHandle->toManagedAhb();
            }
#endif
            break;
        }
#ifdef _WIN32
        case ExternalMemory::Mode::OpaqueWin32: {
            if (!handleInfo) {
                GFXSTREAM_ERROR(
                    "%s: external handle info is not available, cannot retrieve "
                    "handle with external memory mode %s.",
                    __func__, ExternalMemory::to_string(mDeviceInfo.externalMemoryMode));
                return false;
            }

            importInfoWin32 = {
                VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                dedicatedAllocInfoPtr,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                static_cast<HANDLE>(reinterpret_cast<void*>(handleInfo->handle)),
                0,
            };
            importInfoPtr = &importInfoWin32;
            break;
        }
#endif
#ifdef __APPLE__
        case ExternalMemory::Mode::Metal: {
            importInfoMetal = {
                VK_STRUCTURE_TYPE_IMPORT_MEMORY_METAL_HANDLE_INFO_EXT, dedicatedAllocInfoPtr,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT, info->externalMetalHandle};
            importInfoPtr = &importInfoMetal;
            break;
        }
#endif
#if defined(__QNX__)
        case ExternalMemory::Mode::QnxScreenBuffer: {
            if (!info->qnxScreenBufferHandle) {
                GFXSTREAM_ERROR(
                    "%s: external qnxScreenBufferHandle is not available for import to Vulkan "
                    "memory; it is required for external memory mode %s.",
                    __func__, ExternalMemory::to_string(mDeviceInfo.externalMemoryMode));
                return false;
            }

            importInfoQnx = {
                VK_STRUCTURE_TYPE_IMPORT_SCREEN_BUFFER_INFO_QNX,
                dedicatedAllocInfoPtr,
                info->qnxScreenBufferHandle,
            };
            importInfoPtr = &importInfoQnx;
            break;
        }
#endif
        case ExternalMemory::Mode::HostAllocation: {
            if (!info->hostAllocationPtr) {
                GFXSTREAM_ERROR(
                    "%s: external host pointer is not valid for external memory mode %s.", __func__,
                    ExternalMemory::to_string(mDeviceInfo.externalMemoryMode));
                return false;
            }
            // Per VUID-VkMemoryAllocateInfo-pNext-02806, VkMemoryDedicatedAllocateInfo
            // must not be chained when importing a host pointer.
            importInfoHostPtr = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                .pNext = nullptr,
                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                .pHostPointer = info->hostAllocationPtr,
            };
            importInfoPtr = &importInfoHostPtr;
            break;
        }
        default:
            // Should not call this function with Unknown. Not a fatal error as the
            // value retrieved might be used with external memory support check
            GFXSTREAM_ERROR("%s: Unhandled mode '%s'", __func__,
                            ExternalMemory::to_string(mDeviceInfo.externalMemoryMode));
            return false;
    }

    VkMemoryAllocateInfo allocInfo = {
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        importInfoPtr,
        info->size,
        info->typeIndex,
    };

    VkResult res = vk->vkAllocateMemory(targetDevice, &allocInfo, nullptr, out);

    if (res != VK_SUCCESS) {
        // Per Vulkan spec, vkAllocateMemory only transfers FD ownership on VK_SUCCESS.
#if !defined(_WIN32)
        if (ownsImportedFd && importInfoFd.fd >= 0) {
            close(importInfoFd.fd);
        }
#else
        (void)ownsImportedFd;
#endif
        GFXSTREAM_ERROR("%s: Failed with %s", __func__, string_VkResult(res));
        return false;
    }

    return true;
}

bool VkEmulation::getColorBufferShareInfo(uint32_t colorBufferHandle, bool* glExported,
                                          bool* externalMemoryCompatible) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info) {
        return false;
    }

    *glExported = info->glExported;
    *externalMemoryCompatible = info->externalMemoryCompatible;
    return true;
}

bool VkEmulation::getColorBufferAllocationInfoLocked(uint32_t colorBufferHandle,
                                                     VkDeviceSize* outSize,
                                                     uint32_t* outMemoryTypeIndex,
                                                     bool* outMemoryIsDedicatedAlloc,
                                                     void** outMappedPtr) {
    auto info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info || !info->initialized) {
        return false;
    }

    if (outSize && info->memory.size > 0) {
        *outSize = info->memory.size;
    }

    if (outMemoryTypeIndex) {
        *outMemoryTypeIndex = info->memory.typeIndex;
    }

    if (outMemoryIsDedicatedAlloc) {
        *outMemoryIsDedicatedAlloc = info->memory.dedicatedAllocation;
    }

    if (outMappedPtr) {
        *outMappedPtr = info->memory.mappedPtr;
    }

    return true;
}

std::optional<VkImageTiling> VkEmulation::getColorBufferTiling(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);
    const auto* info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info || !info->initialized || info->image == VK_NULL_HANDLE) {
        return std::nullopt;
    }
    return info->imageCreateInfoShallow.tiling;
}

bool VkEmulation::getColorBufferAllocationInfo(uint32_t colorBufferHandle, VkDeviceSize* outSize,
                                               uint32_t* outMemoryTypeIndex,
                                               bool* outMemoryIsDedicatedAlloc,
                                               void** outMappedPtr) {
    std::lock_guard<std::mutex> lock(mMutex);
    return getColorBufferAllocationInfoLocked(colorBufferHandle, outSize, outMemoryTypeIndex,
                                              outMemoryIsDedicatedAlloc, outMappedPtr);
}

std::optional<VulkanInfo> VkEmulation::getColorBufferVulkanInfo(uint32_t colorBufferHandle) {
    if (!supportsPhysicalDeviceIDProperties()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    const auto* info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info || !info->initialized || !info->memory.handleInfo.has_value()) {
        return std::nullopt;
    }
    return getVulkanInfo(info->memory.typeIndex);
}

void VkEmulation::setShuttingDown() {
    {
        // Prevent new missing-resource callbacks from starting during teardown without blocking
        // on in-flight callbacks (which may be marshaling onto the VMM thread).
        std::lock_guard<std::mutex> cbLock(mMissingResourceMutex);
        mMissingResourceCallback = nullptr;
        mMissingResourceUserData = nullptr;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mShuttingDown = true;
    mImportCv.notify_all();
}

void VkEmulation::setMissingResourceCallback(MissingResourceCallback cb, void* userData) {
    std::unique_lock<std::mutex> lock(mMissingResourceMutex);
    mMissingResourceCallback = nullptr;
    mMissingResourceUserData = nullptr;
    mMissingResourceCv.wait(lock, [this]() {
        gfxstream::base::ScopedLockAssertion lockAssertion(mMissingResourceMutex);
        return mInFlightMissingResourceCalls == 0;
    });
    mMissingResourceCallback = cb;
    mMissingResourceUserData = cb ? userData : nullptr;
}

bool VkEmulation::tryImportMissingResource(uint32_t handle) {
    if (handle == 0) {
        return false;
    }
    MissingResourceCallback cb = nullptr;
    void* userData = nullptr;
    {
        std::unique_lock<std::mutex> cbLock(mMissingResourceMutex);
        mMissingResourceCv.wait(cbLock, [this, handle]() {
            gfxstream::base::ScopedLockAssertion lockAssertion(mMissingResourceMutex);
            return mInFlightMissingResourceHandles.count(handle) == 0;
        });
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mShuttingDown) {
                return false;
            }
            const auto* cbInfo = gfxstream::base::find(mColorBuffers, handle);
            if ((cbInfo && cbInfo->initialized) || gfxstream::base::find(mBuffers, handle)) {
                return true;
            }
        }
        if (!mMissingResourceCallback) {
            return false;
        }
        cb = mMissingResourceCallback;
        userData = mMissingResourceUserData;
        ++mInFlightMissingResourceCalls;
        mInFlightMissingResourceHandles.insert(handle);
    }

    const int res = cb(userData, handle);

    {
        std::lock_guard<std::mutex> cbLock(mMissingResourceMutex);
        mInFlightMissingResourceHandles.erase(handle);
        --mInFlightMissingResourceCalls;
        mMissingResourceCv.notify_all();
    }
    if (res != 0) {
        GFXSTREAM_WARNING("Missing-resource import callback failed for handle %u (res=%d).", handle,
                          res);
    }
    return res == 0;
}

bool VkEmulation::waitForImportedColorBufferAllocationInfo(
    uint32_t colorBufferHandle, VkDeviceSize* outSize, uint32_t* outMemoryTypeIndex,
    bool* outMemoryIsDedicatedAlloc, void** outMappedPtr, std::chrono::milliseconds timeout) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (getColorBufferAllocationInfoLocked(colorBufferHandle, outSize, outMemoryTypeIndex,
                                               outMemoryIsDedicatedAlloc, outMappedPtr)) {
            return true;
        }
        if (mShuttingDown) {
            return false;
        }
    }
    (void)tryImportMissingResource(colorBufferHandle);
    std::unique_lock<std::mutex> lock(mMutex);
    gfxstream::base::ScopedLockAssertion lockAssertion(mMutex);
    bool found = getColorBufferAllocationInfoLocked(
        colorBufferHandle, outSize, outMemoryTypeIndex, outMemoryIsDedicatedAlloc, outMappedPtr);
    if (found || mShuttingDown) {
        return found;
    }
    mImportCv.wait_until(lock, std::chrono::steady_clock::now() + timeout, [&]() {
        gfxstream::base::ScopedLockAssertion predicateLockAssertion(mMutex);
        found = getColorBufferAllocationInfoLocked(colorBufferHandle, outSize, outMemoryTypeIndex,
                                                   outMemoryIsDedicatedAlloc, outMappedPtr);
        return found || mShuttingDown;
    });
    if (!found && !mShuttingDown) {
        GFXSTREAM_WARNING("Timed out waiting %lldms for imported ColorBuffer %u allocation info.",
                          static_cast<long long>(timeout.count()), colorBufferHandle);
    }
    return found;
}

std::optional<uint32_t> VkEmulation::findValidMemoryTypeIndex(
    uint32_t requiredMemoryTypeBits, VkMemoryPropertyFlags memoryProperty) const {
    return vk_util::findValidMemoryTypeIndex(mDeviceInfo.memProps, requiredMemoryTypeBits,
                                             memoryProperty);
}

uint32_t VkEmulation::getValidMemoryTypeIndex(uint32_t requiredMemoryTypeBits,
                                              VkMemoryPropertyFlags memoryProperty) {
    if (auto index = findValidMemoryTypeIndex(requiredMemoryTypeBits, memoryProperty)) {
        return *index;
    }

    GFXSTREAM_DEBUG("%s: Failed, memoryTypeCount = %lu", __func__,
                    mDeviceInfo.memProps.memoryTypeCount);
    std::string memoryPropertyString;
    for (uint32_t i = 0; i < mDeviceInfo.memProps.memoryTypeCount; i++) {
        memoryPropertyString =
            string_VkMemoryPropertyFlags(mDeviceInfo.memProps.memoryTypes[i].propertyFlags);
        GFXSTREAM_DEBUG("memoryTypes[%d].propertyFlags = %s", i, memoryPropertyString.c_str());
    }
    memoryPropertyString = string_VkMemoryPropertyFlags(memoryProperty);
    GFXSTREAM_FATAL(
        "Could not find a valid memory index with memoryProperty:%s "
        ", and memoryTypeBits: 0x%x",
        memoryPropertyString.c_str(), requiredMemoryTypeBits);
    return ~0u;
}

// pNext, sharingMode, queueFamilyIndexCount, pQueueFamilyIndices, and initialLayout won't be
// filled.
std::unique_ptr<VkImageCreateInfo> VkEmulation::generateColorBufferVkImageCreateInfoLocked(
        VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling,
        uint32_t mipLevels) {
    return generateColorBufferVkImageCreateInfoLocked(format, width, height, tiling, mipLevels,
                                                      /*allowLinearFallback=*/mipLevels == 1);
}

std::unique_ptr<VkImageCreateInfo> VkEmulation::generateColorBufferVkImageCreateInfoLocked(
    VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling, uint32_t mipLevels,
    bool allowLinearFallback) {
    const VkFormat resolvedFormat = resolveAhbFormat(format);
    const ImageSupportInfo* maybeImageSupportInfo =
        allowLinearFallback
            ? mImageSupportInfo.GetPreferredSupportedInfo(resolvedFormat, tiling, true)
            : mImageSupportInfo.GetSupportedInfo(resolvedFormat, tiling);
    if (!maybeImageSupportInfo) {
        GFXSTREAM_ERROR("Format %s [%d] is not supported.", string_VkFormat(format), format);
        return nullptr;
    }
    const ImageSupportInfo& imageSupportInfo = *maybeImageSupportInfo;
    if (resolvedFormat != format &&
        !(imageSupportInfo.createFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        GFXSTREAM_ERROR(
            "Format %s [%d] is not supported because %s [%d] does not support "
            "VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT.",
            string_VkFormat(format), format, string_VkFormat(resolvedFormat), resolvedFormat);
        return nullptr;
    }

    const VkImageUsageFlags usage = imageSupportInfo.usageFlags;

    return std::make_unique<VkImageCreateInfo>(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        // The caller is responsible to fill pNext.
        .pNext = nullptr,
        .flags = imageSupportInfo.createFlags,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = resolvedFormat,
        .extent =
            {
                .width = width,
                .height = height,
                .depth = 1,
            },
        .mipLevels = mipLevels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = imageSupportInfo.tiling,
        .usage = usage,
        // The caller is responsible to fill sharingMode.
        .sharingMode = VK_SHARING_MODE_MAX_ENUM,
        // The caller is responsible to fill queueFamilyIndexCount.
        .queueFamilyIndexCount = 0,
        // The caller is responsible to fill pQueueFamilyIndices.
        .pQueueFamilyIndices = nullptr,
        // The caller is responsible to fill initialLayout.
        .initialLayout = VK_IMAGE_LAYOUT_MAX_ENUM,
    });
}

std::unique_ptr<VkImageCreateInfo> VkEmulation::generateColorBufferVkImageCreateInfo(
    VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling, uint32_t mipLevels) {
    std::lock_guard<std::mutex> lock(mMutex);
    return generateColorBufferVkImageCreateInfoLocked(format, width, height, tiling, mipLevels);
}

std::optional<GfxstreamFormat>
VkEmulation::GetInternalFormatLocked(GfxstreamFormat format) {
    // TODO: This should probably check for format support via
    // vkGetPhysicalDeviceFormatProperties() instead of just
    // making assumptions...

    if (format == GfxstreamFormat::R8G8B8_UNORM) {
        // b/281550953
        // RGB8 is not supported on many vulkan drivers.
        // Try RGBA8 instead.
        // Note: updateColorBufferFromBytesLocked() performs channel conversion for this case.
        return GfxstreamFormat::R8G8B8A8_UNORM;
    }

    if (format == GfxstreamFormat::R4G4B4A4_UNORM) {
        // TODO: add R4G4B4A4 support to lavapipe, and check support programmatically
        const bool lavapipe =
            (gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD").compare("lavapipe") ==
                0);
        if (lavapipe) {
            // RGBA4 is not supported on lavapipe, use more widely available BGRA4 instead.
            // Note: updateColorBufferFromBytesLocked() performs channel conversion for this
            // case.
            return GfxstreamFormat::B4G4R4A4_UNORM;
        } else {
            return format;
        }
    }

    return format;
}

// TODO(liyl): Currently we can only specify required memoryProperty
// and initial layout for a color buffer.
//
// Ideally we would like to specify a memory type index directly from
// localAllocInfo.memoryTypeIndex when allocating color buffers in
// vkAllocateMemory(). But this type index mechanism breaks "Modify the
// allocation size and type index to suit the resulting image memory
// size." which seems to be needed to keep the Android/Fuchsia guest
// memory type index consistent across guest allocations, and without
// which those guests might end up import allocating from a color buffer
// with mismatched type indices.
//
// We should make it so the guest can only allocate external images/
// buffers of one type index for image and one type index for buffer
// to begin with, via filtering from the host.

bool VkEmulation::createVkColorBufferLocked(uint32_t width, uint32_t height,
                                            GfxstreamFormat format,
                                            uint32_t colorBufferHandle, bool vulkanOnly,
                                            uint32_t memoryProperty, uint32_t mipLevels) {
    auto internalFormatOpt = GetInternalFormatLocked(format);
    if (!internalFormatOpt) {
        const std::string formatString = ToString(format);
        GFXSTREAM_ERROR("Unsupported format %s.", formatString.c_str());
        return false;
    }
    const GfxstreamFormat internalFormat = *internalFormatOpt;

    auto vkFormatOpt = ToVkFormat(internalFormat);
    if (!vkFormatOpt) {
        const std::string internalFormatString = ToString(internalFormat);
        GFXSTREAM_ERROR("Unsupported internal format %s.", internalFormatString.c_str());
        return false;
    }
    const VkFormat vkFormat = *vkFormatOpt;

    // Requesting invalid texture sizes can crash some drivers, early out to gracefully handle
    // the errors and avoid total emulator crash.
    if (width == 0 || width > mDeviceInfo.physdevProps.limits.maxFramebufferWidth || height == 0 ||
        height > mDeviceInfo.physdevProps.limits.maxFramebufferHeight) {
        GFXSTREAM_ERROR(
            "%s: Cannot create color buffer(%u) with size '%u x %u' and format '%s', driver "
            "limits: '%u x %u'",
            __func__, colorBufferHandle, width, height, ToString(format).c_str(),
            mDeviceInfo.physdevProps.limits.maxFramebufferWidth,
            mDeviceInfo.physdevProps.limits.maxFramebufferHeight);
        return false;
    }

    VkEmulation::ColorBufferInfo res;

    res.handle = colorBufferHandle;
    res.width = width;
    res.height = height;
    res.format = format;
    res.internalFormat = internalFormat;
    res.memoryProperty = memoryProperty;

    if (vulkanOnly) {
        res.vulkanMode = VkEmulation::VulkanMode::VulkanOnly;
    }

    mColorBuffers[colorBufferHandle] = res;
    auto infoPtr = &mColorBuffers[colorBufferHandle];

    const VkFormat resolvedFormat = resolveAhbFormat(vkFormat);
    const VkImageTiling preferredTiling =
        (infoPtr->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
            ? VK_IMAGE_TILING_LINEAR
            : VK_IMAGE_TILING_OPTIMAL;
    const ImageSupportInfo* supportInfo = mImageSupportInfo.GetPreferredSupportedInfo(
        resolvedFormat, preferredTiling, mipLevels == 1);
    if (!supportInfo) {
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }
    if (resolvedFormat != vkFormat &&
        !(supportInfo->createFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        GFXSTREAM_ERROR(
            "Format %s [%d] is not supported because %s [%d] does not support "
            "VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT.",
            string_VkFormat(vkFormat), vkFormat, string_VkFormat(resolvedFormat), resolvedFormat);
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }

    const VkExternalMemoryHandleTypeFlagBits defaultExtHandleType =
        supportsExternalMemory() ? getDefaultExternalMemoryHandleType()
                                 : static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    const bool isDmaBufFallback =
        supportInfo->externalHandleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
        defaultExtHandleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (isDmaBufFallback && mipLevels != 1) {
        GFXSTREAM_ERROR("DMA_BUF fallback for ColorBuffer %d requires mipLevels == 1 (got %u).",
                        colorBufferHandle, mipLevels);
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }

    infoPtr->useDmaBufBacking = isDmaBufFallback;
    infoPtr->dmaBufExportable =
        isDmaBufFallback && mDeviceInfo.supportsExternalMemoryExport &&
        (supportInfo->externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0 &&
        mDvk->vkGetMemoryFdKHR != nullptr;

    VkImageCreateInfo imageCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = supportInfo->createFlags,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = resolvedFormat,
        .extent =
            {
                .width = infoPtr->width,
                .height = infoPtr->height,
                .depth = 1,
            },
        .mipLevels = mipLevels,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = supportInfo->tiling,
        .usage = supportInfo->usageFlags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    // Create the image
    VkExternalMemoryImageCreateInfo extImageCi = {
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO
    };
    const VkExternalMemoryHandleTypeFlagBits imageExtHandleType =
        supportInfo->externalHandleType ? supportInfo->externalHandleType : defaultExtHandleType;
    if (mDeviceInfo.supportsExternalMemoryExport || mDeviceInfo.supportsExternalMemoryImport) {
        // If external memory is supported (either by import or export), then append
        // VkExternalMemoryImageCreateInfo unconditionally, as it may be backed by external memory.
        extImageCi.handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(imageExtHandleType);
        imageCi.pNext = &extImageCi;
    }

    auto vk = mDvk;

    VkResult createRes = VK_ERROR_INITIALIZATION_FAILED;
    if (supportInfo->drmFormatModifier.has_value()) {
        createRes = CreateImageWithLinearDrmModifierFallback(
            vk, mDevice, imageCi, extImageCi.handleTypes, &infoPtr->image, &imageCi);
    } else {
        createRes = vk->vkCreateImage(mDevice, &imageCi, nullptr, &infoPtr->image);
        if (createRes != VK_SUCCESS && infoPtr->useDmaBufBacking && supportsDrmFormatModifier()) {
            createRes = CreateImageWithLinearDrmModifierFallback(
                vk, mDevice, imageCi, extImageCi.handleTypes, &infoPtr->image, &imageCi);
        }
    }
    if (createRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create Vulkan image for ColorBuffer %d, error: %s",
                        colorBufferHandle, string_VkResult(createRes));
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }

    bool useDedicated = mUseDedicatedAllocations;

    infoPtr->imageCreateInfoShallow = vk_make_orphan_copy(imageCi);
    infoPtr->currentQueueFamilyIndex = mQueueFamilyIndex;

    auto getImgMemReqs2 = vk->vkGetImageMemoryRequirements2 ? vk->vkGetImageMemoryRequirements2
                                                            : vk->vkGetImageMemoryRequirements2KHR;
    if (getImgMemReqs2 && (!useDedicated || infoPtr->imageCreateInfoShallow.tiling ==
                                                VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)) {
        VkMemoryDedicatedRequirements dedicated_reqs{
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, nullptr};
        VkMemoryRequirements2 reqs{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated_reqs};

        VkImageMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                                            nullptr, infoPtr->image};
        getImgMemReqs2(mDevice, &info, &reqs);
        // Also honor prefersDedicatedAllocation: ColorBuffer memory is exported and bound again
        // in the guests' VkDevices. On NVIDIA (Windows) a few percent of non-dedicated
        // ColorBuffers read back as all zero through this VkDevice while other guest devices
        // see the rendered content.
        if (!useDedicated) {
            useDedicated = dedicated_reqs.requiresDedicatedAllocation ||
                           dedicated_reqs.prefersDedicatedAllocation;
        }
        infoPtr->imageMemReqs = reqs.memoryRequirements;
    } else {
        vk->vkGetImageMemoryRequirements(mDevice, infoPtr->image, &infoPtr->imageMemReqs);
    }

    // Currently we only care about two memory properties: DEVICE_LOCAL
    // and HOST_VISIBLE; other memory properties specified in
    // rcSetColorBufferVulkanMode2() call will be ignored for now.
    infoPtr->memoryProperty = infoPtr->memoryProperty & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);

    infoPtr->memory.size = infoPtr->imageMemReqs.size;

    // Determine memory type. When the driver defers AHB image memory requirements until bind,
    // imageMemReqs.memoryTypeBits is 0 here and will be resolved from ahbProps in
    // allocExternalMemory().
    if (infoPtr->imageMemReqs.memoryTypeBits != 0) {
        const VkMemoryPropertyFlags compatMemProps = FilterCompatibleMemoryPropertyFlags(
            mDeviceInfo.memProps, infoPtr->imageMemReqs.memoryTypeBits, infoPtr->memoryProperty);
        infoPtr->memory.typeIndex =
            getValidMemoryTypeIndex(infoPtr->imageMemReqs.memoryTypeBits, compatMemProps);
        if (compatMemProps != infoPtr->memoryProperty &&
            infoPtr->memory.typeIndex < mDeviceInfo.memProps.memoryTypeCount) {
            infoPtr->memoryProperty =
                mDeviceInfo.memProps.memoryTypes[infoPtr->memory.typeIndex].propertyFlags &
                (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
    } else {
        infoPtr->memory.typeIndex = 0;
    }

    const VkFormat imageVkFormat = infoPtr->imageCreateInfoShallow.format;
    GFXSTREAM_DEBUG(
        "ColorBuffer %u, %ux%u, %s, "
        "Memory [size: %llu, type: %d, props: %u / %u]",
        colorBufferHandle, infoPtr->width, infoPtr->height, string_VkFormat(imageVkFormat),
        infoPtr->memory.size, infoPtr->memory.typeIndex,
        mDeviceInfo.memProps.memoryTypes[infoPtr->memory.typeIndex].propertyFlags,
        infoPtr->memoryProperty);

    const bool isHostVisible = (infoPtr->memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const bool isExplicitDrmMod =
        infoPtr->imageCreateInfoShallow.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    Optional<uint64_t> deviceAlignment =
        (isHostVisible && !isExplicitDrmMod && !useDedicated)
            ? Optional<uint64_t>(infoPtr->imageMemReqs.alignment)
            : kNullopt;
    Optional<VkImage> dedicatedImage = useDedicated ? Optional<VkImage>(infoPtr->image) : kNullopt;

    // Allocate (ideally) external memory. Note: This funciton will set ColorBufferInfo::externalMemoryCompatible to denote if the allocation actually resulted in a memory allocation
    // that is external-able.
    bool allocRes = allocExternalMemory(vk, &infoPtr->memory,
                                        deviceAlignment, kNullopt, dedicatedImage, infoPtr);
    if (!allocRes) {
        GFXSTREAM_ERROR("Failed to allocate ColorBuffer with Vulkan backing.");
        vk->vkDestroyImage(mDevice, infoPtr->image, nullptr);
        freeExternalMemoryLocked(vk, &infoPtr->memory);
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }

    infoPtr->memory.pageOffset = reinterpret_cast<uint64_t>(infoPtr->memory.mappedPtr) % kPageSize;
    if (infoPtr->memory.mappedPtr != nullptr && !isExplicitDrmMod && !useDedicated) {
        infoPtr->memory.bindOffset =
            infoPtr->memory.pageOffset ? kPageSize - infoPtr->memory.pageOffset : 0u;
    } else {
        // Allocated as aligned..
        infoPtr->memory.bindOffset = 0;
    }

    VkResult bindImageMemoryRes = vk->vkBindImageMemory(
        mDevice, infoPtr->image, infoPtr->memory.memory, infoPtr->memory.bindOffset);

    if (bindImageMemoryRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to bind image memory. Error: %s",
                        string_VkResult(bindImageMemoryRes));
        vk->vkDestroyImage(mDevice, infoPtr->image, nullptr);
        freeExternalMemoryLocked(vk, &infoPtr->memory);
        mColorBuffers.erase(colorBufferHandle);
        return false;
    }

#ifdef __ANDROID__
    if (getExternalMemoryMode() == ExternalMemory::Mode::AndroidAHB && infoPtr->memory.handleInfo &&
        infoPtr->memory.handleInfo->streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB &&
        IsDeferredLayoutAhbSupported(&infoPtr->imageCreateInfoShallow) &&
        !findCachedDeferredLayout(&infoPtr->imageCreateInfoShallow)) {
        auto* ahb = reinterpret_cast<AHardwareBuffer*>(infoPtr->memory.handleInfo->handle);
        if (ahb) {
            VkMemoryRequirements boundReqs = {};
            vk->vkGetImageMemoryRequirements(mDevice, infoPtr->image, &boundReqs);
            VkAndroidHardwareBufferPropertiesANDROID ahbProps = {
                .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
                .pNext = nullptr,
            };
            if (vk->vkGetAndroidHardwareBufferPropertiesANDROID(mDevice, ahb, &ahbProps) ==
                    VK_SUCCESS &&
                ahbProps.allocationSize > 0) {
                AHardwareBuffer_Desc ahbDesc = {};
                AHardwareBuffer_describe(ahb, &ahbDesc);
                const uint32_t bytesPerPixel = vk_util::ahbFormatBytesPerPixel(ahbDesc.format);
                recordCachedDeferredLayout(
                    &infoPtr->imageCreateInfoShallow,
                    CachedAhbLayout{
                        .size = ahbProps.allocationSize,
                        .alignment = boundReqs.alignment ? boundReqs.alignment : 1,
                        .memoryTypeBits = ahbProps.memoryTypeBits,
                        .rowPitch = static_cast<VkDeviceSize>(ahbDesc.stride) * bytesPerPixel,
                    });
            }
        }
    }
#endif

    VkSamplerYcbcrConversionInfo ycbcrInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .pNext = nullptr,
        .conversion = VK_NULL_HANDLE,
    };
    bool addConversion = formatRequiresSamplerYcbcrConversion(imageVkFormat);
    if (addConversion) {
        ycbcrInfo.conversion = mYcbcrSamplerPool.getConversion(format);
        if (ycbcrInfo.conversion == VK_NULL_HANDLE) {
            // We intentionally do no fail color buffer creation on this error, as
            // the image view and the conversion may be unused.
            GFXSTREAM_ERROR("Could not get ycbcr conversion object for VkFormat: %s [%d]",
                            string_VkFormat(imageVkFormat), imageVkFormat);
            addConversion = false;
        }
    }

    const VkImageViewCreateInfo imageViewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = addConversion ? &ycbcrInfo : nullptr,
        .flags = 0,
        .image = infoPtr->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = imageVkFormat,
        .components =
            {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .subresourceRange =
            {
                .aspectMask = getFormatAspects(imageVkFormat),
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    createRes = vk->vkCreateImageView(mDevice, &imageViewCi, nullptr, &infoPtr->imageView);
    if (createRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create Vulkan image view for ColorBuffer %d, Error: %s",
                        colorBufferHandle, string_VkResult(createRes));
        return false;
    }

    mDebugUtilsHelper.addDebugLabel(infoPtr->image, "ColorBuffer:%d", colorBufferHandle);
    mDebugUtilsHelper.addDebugLabel(infoPtr->imageView, "ColorBuffer:%d", colorBufferHandle);
    mDebugUtilsHelper.addDebugLabel(infoPtr->memory.memory, "ColorBuffer:%d", colorBufferHandle);

    infoPtr->initialized = true;

    return true;
}

bool VkEmulation::isFormatSupported(GfxstreamFormat format) {
    auto vkFormatOpt = ToVkFormat(format);
    if (!vkFormatOpt) {
        return false;
    }
    return mImageSupportInfo.IsFormatSupported(*vkFormatOpt);
}

bool VkEmulation::createVkColorBuffer(uint32_t width, uint32_t height, GfxstreamFormat format,
                                      uint32_t colorBufferHandle,
                                      bool vulkanOnly, uint32_t memoryProperty, uint32_t mipLevels) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (infoPtr) {
        GFXSTREAM_ERROR("ColorBuffer already exists for handle: %d", colorBufferHandle);
        return false;
    }

    return createVkColorBufferLocked(width, height, format,
                                     colorBufferHandle, vulkanOnly, memoryProperty, mipLevels);
}

std::optional<VkEmulation::VkColorBufferMemoryExport> VkEmulation::exportColorBufferMemory(
    uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    if (!mDeviceInfo.supportsExternalMemoryExport && mDeviceInfo.supportsExternalMemoryImport) {
        return std::nullopt;
    }

    auto info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info) {
        return std::nullopt;
    }

    if ((info->vulkanMode != VkEmulation::VulkanMode::VulkanOnly) &&
        !mDeviceInfo.glInteropSupported) {
        return std::nullopt;
    }

    auto handleInfo = info->memory.handleInfo;
    if (!handleInfo) {
        GFXSTREAM_ERROR("Could not export ColorBuffer memory, no external handle info available");
        return std::nullopt;
    }

#ifdef _WIN32
    constexpr uint32_t kGlHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32;
#else
    constexpr uint32_t kGlHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_FD;
#endif
    std::optional<ExternalHandleInfo> dupHandle;
    if (handleInfo->streamHandleType == kGlHandleType) {
        dupHandle = dupExternalMemory(handleInfo);
        if (!dupHandle) {
            GFXSTREAM_ERROR("Could not dup external memory handle: 0x%x, with handleType: %d",
                            handleInfo->handle, handleInfo->streamHandleType);
            return std::nullopt;
        }
#ifndef _WIN32
    } else if (handleInfo->streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF &&
               mDeviceInfo.externalMemoryMode == ExternalMemory::Mode::OpaqueFd &&
               !info->useDmaBufBacking && info->memory.opaqueFdExportable &&
               info->memory.memory != VK_NULL_HANDLE && mDvk && mDvk->vkGetMemoryFdKHR) {
        VkMemoryGetFdInfoKHR getFdInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
            .pNext = nullptr,
            .memory = info->memory.memory,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
        };
        int exportFd = -1;
        VkResult res = mDvk->vkGetMemoryFdKHR(mDevice, &getFdInfo, &exportFd);
        if (res != VK_SUCCESS || exportFd < 0) {
            GFXSTREAM_ERROR("Could not export OPAQUE_FD handle for ColorBuffer %u: %s",
                            colorBufferHandle, string_VkResult(res));
            return std::nullopt;
        }
        dupHandle = ExternalHandleInfo{
            .handle = exportFd,
            .streamHandleType = STREAM_HANDLE_TYPE_MEM_OPAQUE_FD,
        };
#endif
    } else {
        return std::nullopt;
    }

    return VkColorBufferMemoryExport{
        .handleInfo = *dupHandle,
        .size = info->memory.size,
        .linearTiling = info->imageCreateInfoShallow.tiling == VK_IMAGE_TILING_LINEAR ||
                        info->imageCreateInfoShallow.tiling ==
                            VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .dedicatedAllocation = info->memory.dedicatedAllocation,
    };
}

void VkEmulation::setColorBufferGlExported(uint32_t colorBufferHandle, bool glExported) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto info = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!info) {
        GFXSTREAM_ERROR("setColorBufferGlExported: unknown ColorBuffer handle %u.",
                        colorBufferHandle);
        return;
    }
    info->glExported = glExported;
}

bool VkEmulation::teardownVkColorBufferLocked(uint32_t colorBufferHandle) {
    auto vk = mDvk;

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);

    if (!infoPtr) return false;

    if (infoPtr->initialized) {
        auto& info = *infoPtr;
        if (info.image != VK_NULL_HANDLE || info.imageView != VK_NULL_HANDLE ||
            info.memory.memory != VK_NULL_HANDLE) {
            {
                gfxstream::base::AutoLock queueLock(*mQueueLock);
                VK_CHECK(vk->vkQueueWaitIdle(mQueue));
            }
            vk->vkDestroyImageView(mDevice, info.imageView, nullptr);
            vk->vkDestroyImage(mDevice, info.image, nullptr);
        }
        freeExternalMemoryLocked(vk, &info.memory);
    }

    if (Compositor* c = getCompositor()) {
        c->onImageDestroyed(colorBufferHandle);
    }

    mColorBuffers.erase(colorBufferHandle);

    return true;
}

bool VkEmulation::teardownVkColorBuffer(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);
    return teardownVkColorBufferLocked(colorBufferHandle);
}

std::optional<VkEmulation::ColorBufferInfo> VkEmulation::getColorBufferInfo(
    uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!infoPtr) {
        return std::nullopt;
    }

    return *infoPtr;
}

bool VkEmulation::colorBufferNeedsUpdateBetweenGlAndVk(
    const VkEmulation::ColorBufferInfo& colorBufferInfo) {
    // GL is not used.
    if (colorBufferInfo.vulkanMode == VkEmulation::VulkanMode::VulkanOnly) {
        return false;
    }

    // YUV formats require extra conversions.
    if (IsYuvFormat(colorBufferInfo.format)) {
        return true;
    }

    // GL and VK are sharing the same underlying memory.
    if (colorBufferInfo.glExported) {
        return false;
    }

    return true;
}

bool VkEmulation::colorBufferNeedsUpdateBetweenGlAndVk(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        return false;
    }

    return colorBufferNeedsUpdateBetweenGlAndVk(*colorBufferInfo);
}

bool VkEmulation::readColorBufferToBytes(uint32_t colorBufferHandle, std::vector<uint8_t>* bytes) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, not found.", colorBufferHandle);
        bytes->clear();
        return false;
    }

    TransferInfo transferInfo;
    bool result =
        getFormatTransferInfo(colorBufferInfo->imageCreateInfoShallow.format,
                              colorBufferInfo->imageCreateInfoShallow.extent, &transferInfo);
    if (!result) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, failed to get read size.",
                        colorBufferHandle);
        return false;
    }

    if (transferInfo.stagingBufferCopySize > mStaging.mAllocationSize) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, transfer size %" PRIu64
                        " too large for staging buffer size:%" PRIu64 ".",
                        colorBufferHandle, transferInfo.stagingBufferCopySize,
                        mStaging.mAllocationSize);
        return false;
    }

    bytes->resize(transferInfo.stagingBufferCopySize);

    result = readColorBufferToBytesLocked(
        colorBufferHandle, 0, 0, colorBufferInfo->imageCreateInfoShallow.extent.width,
        colorBufferInfo->imageCreateInfoShallow.extent.height, bytes->data(), bytes->size());
    if (!result) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, failed to get read size.",
                        colorBufferHandle);
        return false;
    }

    return true;
}

bool VkEmulation::readColorBufferToBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                         uint32_t w, uint32_t h, void* outPixels,
                                         uint64_t outPixelsSize) {
    std::lock_guard<std::mutex> lock(mMutex);
    return readColorBufferToBytesLocked(colorBufferHandle, x, y, w, h, outPixels, outPixelsSize);
}

bool VkEmulation::readColorBufferToBytesLocked(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                               uint32_t w, uint32_t h, void* outPixels,
                                               uint64_t outPixelsSize) {
    auto vk = mDvk;

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    if (!colorBufferInfo->image) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, no VkImage.", colorBufferHandle);
        return false;
    }

    if (x != 0 || y != 0 || w != colorBufferInfo->imageCreateInfoShallow.extent.width ||
        h != colorBufferInfo->imageCreateInfoShallow.extent.height) {
        GFXSTREAM_ERROR(
            "Failed to read from ColorBuffer:%d (%dx%d), unhandled subrect(%d %d, %dx%d).",
            colorBufferHandle, colorBufferInfo->imageCreateInfoShallow.extent.width,
            colorBufferInfo->imageCreateInfoShallow.extent.height, x, y, w, h);
        return false;
    }

    TransferInfo transferInfo;
    if (!getFormatTransferInfo(colorBufferInfo->imageCreateInfoShallow.format,
                               colorBufferInfo->imageCreateInfoShallow.extent, &transferInfo)) {
        GFXSTREAM_ERROR("Failed to read ColorBuffer:%d, unable to get transfer info.",
                        colorBufferHandle);
        return false;
    }
    VkDeviceSize bufferCopySize = transferInfo.stagingBufferCopySize;
    const std::vector<VkBufferImageCopy>& bufferImageCopies = transferInfo.bufferImageCopies;

    const VkDeviceSize stagingBufferSize = mStaging.mAllocationSize;
    if (bufferCopySize > stagingBufferSize) {
        GFXSTREAM_ERROR("Failed to read ColorBuffer:%d, transfer size %" PRIu64
                        " too large for staging buffer size:%" PRIu64 ".",
                        colorBufferHandle, bufferCopySize, stagingBufferSize);
        return false;
    }

    // Avoid transitioning from VK_IMAGE_LAYOUT_UNDEFINED. Unfortunetly, Android does not
    // yet have a mechanism for sharing the expected VkImageLayout. However, the Vulkan
    // spec's image layout transition sections says "If the old layout is
    // VK_IMAGE_LAYOUT_UNDEFINED, the contents of that range may be discarded." Some
    // Vulkan drivers have been observed to actually perform the discard which leads to
    // ColorBuffer-s being unintentionally cleared. See go/ahb-vkimagelayout for a more
    // thorough write up.
    if (colorBufferInfo->currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        colorBufferInfo->currentLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }

    // Record our synchronization commands.
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vk->vkBeginCommandBuffer(mCommandBuffer, &beginInfo));

    mDebugUtilsHelper.cmdBeginDebugLabel(mCommandBuffer, "readColorBufferToBytes(ColorBuffer:%d)",
                                         colorBufferHandle);

    const VkImageLayout currentLayout = colorBufferInfo->currentLayout;
    const VkImageLayout transferSrcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const uint32_t originalQueueFamilyIndex = colorBufferInfo->currentQueueFamilyIndex;
    const bool needsQueueFamilyTransfer = originalQueueFamilyIndex != mQueueFamilyIndex &&
                                          originalQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED;

    const VkImageAspectFlags aspectMask =
        getFormatAspects(colorBufferInfo->imageCreateInfoShallow.format);
    if (needsQueueFamilyTransfer) {
        recordQueueFamilyTransferBarrier(vk, mCommandBuffer, colorBufferInfo->image, aspectMask,
                                         currentLayout, originalQueueFamilyIndex,
                                         mQueueFamilyIndex);
    }

    const VkImageMemoryBarrier toTransferSrcImageBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = currentLayout,
        .newLayout = transferSrcLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = colorBufferInfo->image,
        .subresourceRange =
            {
                .aspectMask = aspectMask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };

    vk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &toTransferSrcImageBarrier);

    vk->vkCmdCopyImageToBuffer(mCommandBuffer, colorBufferInfo->image,
                               transferSrcLayout, mStaging.mBuffer,
                               bufferImageCopies.size(), bufferImageCopies.data());

    // Change back to original layout
    if (currentLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
        // Transfer back to original layout.
        const VkImageMemoryBarrier toCurrentLayoutImageBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_NONE_KHR,
            .oldLayout = transferSrcLayout,
            .newLayout = colorBufferInfo->currentLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = colorBufferInfo->image,
            .subresourceRange =
                {
                    .aspectMask = aspectMask,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        vk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &toCurrentLayoutImageBarrier);
    } else {
        colorBufferInfo->currentLayout = transferSrcLayout;
    }

    if (needsQueueFamilyTransfer) {
        recordQueueFamilyTransferBarrier(vk, mCommandBuffer, colorBufferInfo->image, aspectMask,
                                         colorBufferInfo->currentLayout, mQueueFamilyIndex,
                                         originalQueueFamilyIndex);
    }

    mDebugUtilsHelper.cmdEndDebugLabel(mCommandBuffer);

    VK_CHECK(vk->vkEndCommandBuffer(mCommandBuffer));

    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &mCommandBuffer,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };

    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueSubmit(mQueue, 1, &submitInfo, mCommandBufferFence));
    }

    VK_CHECK(waitAndResetCommandBufferFenceLocked(__func__, colorBufferHandle));

    if (!mStaging.mIsHostCoherent) {
        // Invalidate host cache lines to ensure the subsequent readback
        // will see the latest writes made by the GPU.
        const VkMappedMemoryRange toInvalidate = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .pNext = nullptr,
            .memory = mStaging.mMemory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };

        VK_CHECK(vk->vkInvalidateMappedMemoryRanges(mDevice, 1, &toInvalidate));
    }

    if (transferInfo.unpackFunction) {
        // Unpack writes natural-format pixels (unpackedBufferSize), which may be smaller than the
        // staging copy size (e.g. D24_UNORM_S8_UINT is 4 bpp natural vs 5 bpp staging). Reject an
        // output buffer smaller than unpackedBufferSize so unpackFunction cannot write out of
        // bounds.
        if (transferInfo.unpackedBufferSize > outPixelsSize) {
            GFXSTREAM_ERROR(
                "Failed to read from ColorBuffer:%d, output buffer too small. Required: %llu, "
                "Actual: %llu",
                colorBufferHandle, transferInfo.unpackedBufferSize, outPixelsSize);
            return false;
        }
        transferInfo.unpackFunction(colorBufferInfo->imageCreateInfoShallow.extent,
                                    (const uint8_t*)mStaging.mMappedPtr, (uint8_t*)outPixels);
    } else {
        if (bufferCopySize > outPixelsSize) {
            GFXSTREAM_ERROR(
                "Invalid buffer size for readColorBufferToBytes operation."
                "Required: %llu, Actual: %llu",
                bufferCopySize, outPixelsSize);
            return false;
        }
        std::memcpy(outPixels, mStaging.mMappedPtr, bufferCopySize);
    }

    return true;
}

bool VkEmulation::readColorBufferPixelsScaled(
    uint32_t colorBufferHandle, int pixelsWidth, int pixelsHeight, GFXSTREAM_ROTATION pixelsRotation,
    const Rect& rect, GfxstreamFormat pixelsFormat, void* outPixels,
    const std::optional<std::array<float, 16>>& colorTransform) {
    if (rect.pos.x != 0 || rect.pos.y != 0 || (rect.size.w != 0 && rect.size.w != pixelsWidth) ||
        (rect.size.h != 0 && rect.size.h != pixelsHeight)) {
        // TODO(b/389646068): support snipping
        GFXSTREAM_ERROR(
            "Readback snipping is not supported for Vulkan ColorBuffers. "
            "(Requested: %dx%d, %dx%d)",
            rect.pos.x, rect.pos.y, rect.size.w, rect.size.h);
        return false;
    }
    if (pixelsFormat != GfxstreamFormat::R8G8B8A8_UNORM &&
        pixelsFormat != GfxstreamFormat::R8G8B8X8_UNORM &&
        pixelsFormat != GfxstreamFormat::R8G8B8_UNORM) {
        // Only RGBA8/RGBX8/RGB8 destination formats are supported
        const std::string pixelsFormatString = ToString(pixelsFormat);
        GFXSTREAM_ERROR("Readback is not supported for Vulkan ColorBuffer to format %s.",
                        pixelsFormatString.c_str());
        return false;
    }

    if (mCompositorVk && !mGpuScaledReadbackFailed) {
        if (readColorBufferPixelsScaledGpu(colorBufferHandle, pixelsWidth, pixelsHeight,
                                           pixelsRotation, rect, pixelsFormat, outPixels,
                                           colorTransform)) {
            return true;
        }
        GFXSTREAM_WARNING(
            "%s: Failed to readback ColorBuffer:%u via GPU, disabling GPU scaled readback and falling back to CPU.",
            __func__, colorBufferHandle);
        mGpuScaledReadbackFailed = true;
    } else if (!mCompositorVk) {
        GFXSTREAM_VERBOSE("CompositorVk not initialized. Executing image processing on the CPU...");
    }
    return readColorBufferPixelsScaledCpu(colorBufferHandle, pixelsWidth, pixelsHeight,
                                          pixelsRotation, rect, pixelsFormat, outPixels,
                                          colorTransform);
}

bool VkEmulation::readColorBufferPixelsScaledCpu(uint32_t colorBufferHandle, int pixelsWidth,
                                                 int pixelsHeight, GFXSTREAM_ROTATION pixelsRotation,
                                                 const Rect& rect, GfxstreamFormat pixelsFormat,
                                                 void* outPixels, const std::optional<std::array<float, 16>>& colorTransform) {

    std::lock_guard<std::mutex> lock(mMutex);
    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    if (colorBufferInfo->format != GfxstreamFormat::R8G8B8A8_UNORM && colorBufferInfo->format != GfxstreamFormat::R8G8B8X8_UNORM) {
        // Only RGBA8/RGBX8 source formats are supported
        const std::string formatString = ToString(colorBufferInfo->format);
        GFXSTREAM_ERROR("Readback is not supported for Vulkan ColorBuffer with format %s.",
                        formatString.c_str());
        return false;
    }

    const uint32_t readbackBpp = 4;
    uint64_t readbackWidth = colorBufferInfo->width;
    uint64_t readbackHeight = colorBufferInfo->height;
    const uint64_t readbackPixelsSize = readbackWidth * readbackHeight * readbackBpp;

    const uint32_t outBpp = (pixelsFormat == GfxstreamFormat::R8G8B8_UNORM) ? 3 : 4;
    const uint64_t outPixelsSize = static_cast<uint64_t>(pixelsWidth) * pixelsHeight * outBpp;
    if (readbackBpp == outBpp && pixelsRotation == 0 && readbackPixelsSize == outPixelsSize) {
        // Simple 1-1 readback case
        return readColorBufferToBytesLocked(colorBufferHandle, 0, 0, pixelsWidth, pixelsHeight, outPixels, outPixelsSize);
    }

    // TODO(b/447601952): handle RGB format inside readToBytes to avoid extra copy
    std::vector<uint8_t> readback_r8g8b8a8;
    readback_r8g8b8a8.resize(readbackPixelsSize);
    if (!readColorBufferToBytesLocked(colorBufferHandle, 0, 0, readbackWidth, readbackHeight,
                                      readback_r8g8b8a8.data(), readback_r8g8b8a8.size())) {
        // Could not readback, cannot continue for resizing
        GFXSTREAM_ERROR("%s: Failed to readback color buffer %d (%" PRIu64 "x%" PRIu64 ", %s)",
                        __func__, colorBufferHandle, readbackWidth, readbackHeight,
                        ToString(colorBufferInfo->format).c_str());
        return false;
    }

    // Resize, if necessary
    {
        uint64_t readbackTargetWidth = pixelsWidth;
        uint64_t readbackTargetHeight = pixelsHeight;

        const bool flipDims =
            (pixelsRotation == GFXSTREAM_ROTATION_90 || pixelsRotation == GFXSTREAM_ROTATION_270);
        if (flipDims) {
            // Image will be used as rotated, flip the dimensions for resize
            std::swap(readbackTargetWidth, readbackTargetHeight);
        }

        if (readbackWidth != readbackTargetWidth || readbackHeight != readbackTargetHeight) {
            std::vector<uint8_t> resized_readback_r8g8b8a8;
            resized_readback_r8g8b8a8.resize(static_cast<uint64_t>(pixelsWidth) * pixelsHeight * 4);

            // Resizing only supports RGBA sources for now
            if (!ResizeRGBAImage(readback_r8g8b8a8.data(), readbackWidth, readbackHeight,
                                 readbackTargetWidth, readbackTargetHeight,
                                 resized_readback_r8g8b8a8)) {
                GFXSTREAM_ERROR("%s: Failed to resize the image (%" PRIu64 "x%" PRIu64
                                " -> %" PRIu64 "x%" PRIu64 ")",
                                __func__, readbackWidth, readbackHeight, readbackTargetWidth,
                                readbackTargetHeight);
                return false;
            }

            readback_r8g8b8a8 = std::move(resized_readback_r8g8b8a8);
            readbackWidth = readbackTargetWidth;
            readbackHeight = readbackTargetHeight;
        }
    }

    // Convert RGBA to RGB, rotate and color transform at the same time if necessary
    glm::mat4 colorTransformMat = glm::mat4(1.0f);
    if (colorTransform.has_value()) {
        colorTransformMat = glm::make_mat4(&(colorTransform.value()[0]));
    }
    uint8_t* outPixelsBytes = static_cast<uint8_t*>(outPixels);
    for (uint64_t i = 0, o = 0, px = 0; i < readback_r8g8b8a8.size() && o < outPixelsSize;
         i += readbackBpp, o += outBpp, px++) {
        uint64_t inputPixelOffset = i;
        if (pixelsRotation != 0) {
            uint64_t inputPixelX = px % pixelsWidth;
            uint64_t inputPixelY = px / pixelsWidth;
            switch (pixelsRotation) {
                case GFXSTREAM_ROTATION_90: {
                    uint64_t tmp = inputPixelX;
                    inputPixelX = inputPixelY;
                    inputPixelY = (readbackHeight - 1) - tmp;
                } break;
                case GFXSTREAM_ROTATION_180: {
                    inputPixelX = (readbackWidth - 1) - inputPixelX;
                    inputPixelY = (readbackHeight - 1) - inputPixelY;
                } break;
                case GFXSTREAM_ROTATION_270: {
                    uint64_t tmp = inputPixelX;
                    inputPixelX = (readbackWidth - 1) - inputPixelY;
                    inputPixelY = tmp;
                } break;
                case GFXSTREAM_ROTATION_0:
                    break;
            }
            inputPixelOffset = (inputPixelY * readbackWidth + inputPixelX) * readbackBpp;
        }
        outPixelsBytes[o + 0] = readback_r8g8b8a8[inputPixelOffset + 0];
        outPixelsBytes[o + 1] = readback_r8g8b8a8[inputPixelOffset + 1];
        outPixelsBytes[o + 2] = readback_r8g8b8a8[inputPixelOffset + 2];

        // Color transform
        if (colorTransform.has_value()) {
            float r = outPixelsBytes[o + 0] / 255.0f;
            float g = outPixelsBytes[o + 1] / 255.0f;
            float b = outPixelsBytes[o + 2] / 255.0f;
            const glm::vec4 transformed = colorTransformMat * glm::vec4(r,g,b,1.0f);
            outPixelsBytes[o + 0] = std::clamp(transformed[0] * 255, 0.0f, 255.0f);
            outPixelsBytes[o + 1] = std::clamp(transformed[1] * 255, 0.0f, 255.0f);
            outPixelsBytes[o + 2] = std::clamp(transformed[2] * 255, 0.0f, 255.0f);
        }
    }

    return true;
}

bool VkEmulation::readColorBufferPixelsScaledGpu(uint32_t colorBufferHandle, int pixelsWidth,
                                                 int pixelsHeight, GFXSTREAM_ROTATION pixelsRotation,
                                                 const Rect& rect, GfxstreamFormat pixelsFormat,
                                                 void* outPixels, const std::optional<std::array<float, 16>>& colorTransform) {
    if (!mCompositorVk) {
        GFXSTREAM_ERROR("CompositorVk not initialized.");
        return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);

    auto sourceCbInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!sourceCbInfo) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    if (!sourceCbInfo->image || !sourceCbInfo->imageView) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, invalid image or imageView.",
                        colorBufferHandle);
        return false;
    }

    if (!mStaging.mMappedPtr) {
        GFXSTREAM_ERROR("Failed to read from ColorBuffer:%d, staging buffer not mapped.",
                        colorBufferHandle);
        return false;
    }

    // Check if we need to stage to GPU
    const int outBpp = (pixelsFormat == GfxstreamFormat::R8G8B8_UNORM) ? 3 : 4;
    const uint64_t outPixelsSize = (uint64_t)outBpp * (uint64_t)pixelsWidth * (uint64_t)pixelsHeight;
    const int readbackBpp = 4;
    int readbackWidth = sourceCbInfo->width;
    int readbackHeight = sourceCbInfo->height;
    const uint64_t readbackPixelsSize = (uint64_t)readbackBpp * readbackWidth * readbackHeight;

    // Check simple readback case - no rotation, no resize, same format - don't submit
    if (readbackBpp == outBpp && pixelsRotation == GFXSTREAM_ROTATION_0 && readbackPixelsSize == outPixelsSize) {
        // Simple 1-1 readback case
        return readColorBufferToBytesLocked(colorBufferHandle, 0, 0, pixelsWidth, pixelsHeight,
                                            outPixels, outPixelsSize);
    }

    // Check whether we need to resize or perform color transform
    bool submitToGpu = (readbackWidth != pixelsWidth || readbackHeight != pixelsHeight) ||
                       colorTransform.has_value();
    if (!submitToGpu) {
        // We perform simple format conversion.
        std::vector<uint8_t> readback_r8g8b8a8;
        readback_r8g8b8a8.resize(readbackPixelsSize);
        if (!readColorBufferToBytesLocked(colorBufferHandle, 0, 0, readbackWidth, readbackHeight,
                                          readback_r8g8b8a8.data(), readback_r8g8b8a8.size())) {
            GFXSTREAM_ERROR("%s: Failed to readback color buffer %d (%dx%d, %s)", __func__,
                            colorBufferHandle, readbackWidth, readbackHeight,
                            ToString(sourceCbInfo->format).c_str());
            return false;
        }
        return readbackFromR8G8B8A8WithFormatChange(readback_r8g8b8a8.data(), pixelsFormat, pixelsWidth,
                                             pixelsHeight, outPixels);
    }

    // Verify the staging buffer is large enough for the scaled readback.
    const VkDeviceSize requiredStagingSize =
        static_cast<VkDeviceSize>(pixelsWidth) * static_cast<VkDeviceSize>(pixelsHeight) * readbackBpp;
    if (requiredStagingSize > mStaging.mAllocationSize) {
        GFXSTREAM_ERROR(
            "%s: Failed to read ColorBuffer:%u, transfer size %" PRIu64
            " too large for staging buffer size:%" PRIu64 ".",
            __func__, colorBufferHandle, requiredStagingSize, mStaging.mAllocationSize);
        return false;
    }

    // 1. Create temporary VkImage, VkImageView, VkRenderPass, VkFramebuffer.
    VkImage tempImage = VK_NULL_HANDLE;
    VkDeviceMemory tempImageMemory = VK_NULL_HANDLE;
    VkImageView tempImageView = VK_NULL_HANDLE;
    VkRenderPass tempRenderPass = VK_NULL_HANDLE;
    VkFramebuffer tempFramebuffer = VK_NULL_HANDLE;

    auto cleanupTemporaryResources = [&]() {
        if (tempFramebuffer != VK_NULL_HANDLE) {
            mDvk->vkDestroyFramebuffer(mDevice, tempFramebuffer, nullptr);
            tempFramebuffer = VK_NULL_HANDLE;
        }
        if (tempRenderPass != VK_NULL_HANDLE) {
            mDvk->vkDestroyRenderPass(mDevice, tempRenderPass, nullptr);
            tempRenderPass = VK_NULL_HANDLE;
        }
        if (tempImageView != VK_NULL_HANDLE) {
            mDvk->vkDestroyImageView(mDevice, tempImageView, nullptr);
            tempImageView = VK_NULL_HANDLE;
        }
        if (tempImage != VK_NULL_HANDLE) {
            mDvk->vkDestroyImage(mDevice, tempImage, nullptr);
            tempImage = VK_NULL_HANDLE;
        }
        if (tempImageMemory != VK_NULL_HANDLE) {
            mDvk->vkFreeMemory(mDevice, tempImageMemory, nullptr);
            tempImageMemory = VK_NULL_HANDLE;
        }
    };

    // Image creation info
    VkImageCreateInfo imageCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,  // Compositor works with RGBA8
        .extent = {(uint32_t)pixelsWidth, (uint32_t)pixelsHeight, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkResult vkRes = mDvk->vkCreateImage(mDevice, &imageCreateInfo, nullptr, &tempImage);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkCreateImage failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }
    mDebugUtilsHelper.addDebugLabel(tempImage, "readColorBufferPixelsScaledGpu.tempImage");

    // Image memory allocation
    VkMemoryRequirements memReqs;
    mDvk->vkGetImageMemoryRequirements(mDevice, tempImage, &memReqs);
    uint32_t memoryTypeIndex =
        getValidMemoryTypeIndex(memReqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo memAllocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memoryTypeIndex,
    };
    vkRes = mDvk->vkAllocateMemory(mDevice, &memAllocInfo, nullptr, &tempImageMemory);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkAllocateMemory failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }
    vkRes = mDvk->vkBindImageMemory(mDevice, tempImage, tempImageMemory, 0);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkBindImageMemory failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }

    // Image View creation
    VkImageViewCreateInfo imageViewCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = tempImage,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkRes = mDvk->vkCreateImageView(mDevice, &imageViewCreateInfo, nullptr, &tempImageView);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkCreateImageView failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }
    mDebugUtilsHelper.addDebugLabel(tempImageView, "readColorBufferPixelsScaledGpu.tempImageView");

    // Render Pass creation
    VkAttachmentDescription colorAttachment = {
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkAttachmentReference colorAttachmentRef = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &colorAttachmentRef,
    };
    // Keep a single subpass dependency to remain render-pass compatible with CompositorVk's
    // pipelines (VUID-vkCmdDrawIndexed-renderPass-02684); synchronization before the readback
    // copy is handled via an explicit pipeline barrier below.
    const VkSubpassDependency dependency = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkRenderPassCreateInfo renderPassInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &colorAttachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dependency,
    };
    vkRes = mDvk->vkCreateRenderPass(mDevice, &renderPassInfo, nullptr, &tempRenderPass);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkCreateRenderPass failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }
    mDebugUtilsHelper.addDebugLabel(tempRenderPass, "readColorBufferPixelsScaledGpu.tempRenderPass");

    // Framebuffer creation
    VkFramebufferCreateInfo framebufferInfo = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = tempRenderPass,
        .attachmentCount = 1,
        .pAttachments = &tempImageView,
        .width = (uint32_t)pixelsWidth,
        .height = (uint32_t)pixelsHeight,
        .layers = 1,
    };
    vkRes = mDvk->vkCreateFramebuffer(mDevice, &framebufferInfo, nullptr, &tempFramebuffer);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkCreateFramebuffer failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }
    mDebugUtilsHelper.addDebugLabel(tempFramebuffer, "readColorBufferPixelsScaledGpu.tempFramebuffer");

    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkRes = mDvk->vkBeginCommandBuffer(mCommandBuffer, &beginInfo);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkBeginCommandBuffer failed with %s", __func__, string_VkResult(vkRes));
        cleanupTemporaryResources();
        return false;
    }

    // Acquire ImmediateModeResources
    CompositorVkBase::ImmediateModeResources* imResources =
        mCompositorVk->acquireImmediateModeResources();
    if (!imResources) {
        GFXSTREAM_ERROR("Failed to acquire immediate mode resources.");
        VK_CHECK(mDvk->vkEndCommandBuffer(mCommandBuffer));
        cleanupTemporaryResources();
        return false;
    }

    // Transition sourceCbInfo->image to VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    if (sourceCbInfo->currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        sourceCbInfo->currentLayout = adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    const VkImageLayout origSourceLayout = sourceCbInfo->currentLayout;
    const uint32_t origSourceQueueFamilyIndex = sourceCbInfo->currentQueueFamilyIndex;
    const bool needsSourceQueueFamilyTransfer =
        origSourceQueueFamilyIndex != mQueueFamilyIndex &&
        origSourceQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED;
    const VkImageAspectFlags sourceAspectMask =
        getFormatAspects(sourceCbInfo->imageCreateInfoShallow.format);

    if (needsSourceQueueFamilyTransfer) {
        recordQueueFamilyTransferBarrier(mDvk, mCommandBuffer, sourceCbInfo->image,
                                         sourceAspectMask, origSourceLayout,
                                         origSourceQueueFamilyIndex, mQueueFamilyIndex);
    }

    if (origSourceLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        const VkImageMemoryBarrier toShaderReadBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = origSourceLayout,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sourceCbInfo->image,
            .subresourceRange =
                {
                    .aspectMask = sourceAspectMask,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        mDvk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                   nullptr, 1, &toShaderReadBarrier);
    }

    // 2. Call m_compositorVk->drawImage for the transformation.
    CompositorVk::ImageDrawParams drawParams = {
        .commandBuffer = mCommandBuffer,
        .targetFormat = VK_FORMAT_R8G8B8A8_UNORM,
        .targetWidth = (uint32_t)pixelsWidth,
        .targetHeight = (uint32_t)pixelsHeight,
        .targetRenderPass = tempRenderPass,
        .targetFramebuffer = tempFramebuffer,
        .frameResources = imResources,
        .rotationDegrees = rotationToDegrees(pixelsRotation),
        .useScreenBlend = false,
        .colorTransform = colorTransform,
    };
    mCompositorVk->drawImage(drawParams, sourceCbInfo->imageView);

    // Transition tempImage from COLOR_ATTACHMENT_OPTIMAL to TRANSFER_SRC_OPTIMAL for readback.
    const VkImageMemoryBarrier tempImageReadbackBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tempImage,
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
    mDvk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                               &tempImageReadbackBarrier);

    // Restore sourceCbInfo->image back to its original layout
    if (origSourceLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
        origSourceLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        const VkImageMemoryBarrier toOrigLayoutBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = origSourceLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sourceCbInfo->image,
            .subresourceRange =
                {
                    .aspectMask = sourceAspectMask,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        mDvk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                                   nullptr, 1, &toOrigLayoutBarrier);
    }

    if (needsSourceQueueFamilyTransfer) {
        recordQueueFamilyTransferBarrier(mDvk, mCommandBuffer, sourceCbInfo->image,
                                         sourceAspectMask, origSourceLayout, mQueueFamilyIndex,
                                         origSourceQueueFamilyIndex);
    }

    // 3. Perform GPU-side readback from tempImage to staging buffer.
    mDebugUtilsHelper.cmdBeginDebugLabel(mCommandBuffer, "readColorBufferPixelsScaledGpu_Readback");

    VkBufferImageCopy bufferImageCopy = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {0, 0, 0},
        .imageExtent =
            {
                (uint32_t)pixelsWidth,
                (uint32_t)pixelsHeight,
                1,
            },
    };
    mDvk->vkCmdCopyImageToBuffer(mCommandBuffer, tempImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 mStaging.mBuffer, 1, &bufferImageCopy);

    mDebugUtilsHelper.cmdEndDebugLabel(mCommandBuffer);

    vkRes = mDvk->vkEndCommandBuffer(mCommandBuffer);
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkEndCommandBuffer failed with %s", __func__, string_VkResult(vkRes));
        mCompositorVk->releaseImmediateModeResources(imResources);
        cleanupTemporaryResources();
        return false;
    }

    // Submit command buffer and wait
    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &mCommandBuffer,
    };
    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        vkRes = mDvk->vkQueueSubmit(mQueue, 1, &submitInfo, mCommandBufferFence);
    }
    if (vkRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s: vkQueueSubmit failed with %s", __func__, string_VkResult(vkRes));
        mCompositorVk->releaseImmediateModeResources(imResources);
        cleanupTemporaryResources();
        return false;
    }

    VK_CHECK(waitAndResetCommandBufferFenceLocked(__func__, colorBufferHandle));

    // Release ImmediateModeResources after the fence is signaled.
    mCompositorVk->releaseImmediateModeResources(imResources);

    if (!mStaging.mIsHostCoherent) {
        VkMappedMemoryRange toInvalidate = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = mStaging.mMemory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        VK_CHECK(mDvk->vkInvalidateMappedMemoryRanges(mDevice, 1, &toInvalidate));
    }

    // 5. Cleanup temporary resources
    cleanupTemporaryResources();

    const uint8_t* srcPixelsBytes = static_cast<const uint8_t*>(mStaging.mMappedPtr);
    return readbackFromR8G8B8A8WithFormatChange(srcPixelsBytes, pixelsFormat, pixelsWidth, pixelsHeight,
                                         outPixels);
}

bool VkEmulation::updateColorBufferFromBytes(uint32_t colorBufferHandle,
                                             const std::vector<uint8_t>& bytes) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    return updateColorBufferFromBytesLocked(
        colorBufferHandle, 0, 0, colorBufferInfo->imageCreateInfoShallow.extent.width,
        colorBufferInfo->imageCreateInfoShallow.extent.height, bytes.data(), bytes.size(),
        /*requireExactSize=*/true);
}

bool VkEmulation::updateColorBufferFromBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                             uint32_t w, uint32_t h, const void* pixels) {
    std::lock_guard<std::mutex> lock(mMutex);
    return updateColorBufferFromBytesLocked(colorBufferHandle, x, y, w, h, pixels, std::nullopt,
                                            /*requireExactSize=*/false);
}

bool VkEmulation::updateColorBufferFromBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                             uint32_t w, uint32_t h, const void* pixels,
                                             size_t pixelsSize) {
    std::lock_guard<std::mutex> lock(mMutex);
    return updateColorBufferFromBytesLocked(colorBufferHandle, x, y, w, h, pixels, pixelsSize,
                                            /*requireExactSize=*/false);
}

bool VkEmulation::clearColorBuffer(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    // TODO(b/546537675): optimize this by using vkCmdClearColorImage/vkCmdClearDepthStencilImage
    // and support different clear colors for fixed color color buffers in the snapshot
    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    // Get TransferInfo to determine the size of the staging buffer and unpack function
    const VkFormat creationFormat = colorBufferInfo->imageCreateInfoShallow.format;
    TransferInfo transferInfo;
    if (!getFormatTransferInfo(creationFormat, colorBufferInfo->imageCreateInfoShallow.extent,
                               &transferInfo)) {
        GFXSTREAM_ERROR("Failed to clear ColorBuffer:%d, unable to get transfer info.",
                        colorBufferHandle);
        return false;
    }

    VkDeviceSize dstBufferSize = transferInfo.stagingBufferCopySize;
    if (dstBufferSize > mStaging.mAllocationSize) {
        GFXSTREAM_ERROR("Failed to clear ColorBuffer:%d, transfer size %" PRIu64
                        " too large for staging buffer size:%" PRIu64 ".",
                        colorBufferHandle, dstBufferSize, mStaging.mAllocationSize);
        return false;
    }
    const std::vector<uint8_t> clearData(dstBufferSize, 0);
    return updateColorBufferFromBytesLocked(
        colorBufferHandle, 0, 0, colorBufferInfo->imageCreateInfoShallow.extent.width,
        colorBufferInfo->imageCreateInfoShallow.extent.height, clearData.data(), clearData.size(),
        /*requireExactSize=*/true);
}

static void convertRgbToRgbaPixels(void* dst, const void* src, uint32_t w, uint32_t h) {
    const size_t pixelCount = w * h;
    const uint8_t* srcBytes = reinterpret_cast<const uint8_t*>(src);
    uint32_t* dstPixels = reinterpret_cast<uint32_t*>(dst);
    for (size_t i = 0; i < pixelCount; ++i) {
        const uint8_t r = *(srcBytes++);
        const uint8_t g = *(srcBytes++);
        const uint8_t b = *(srcBytes++);
        *(dstPixels++) = 0xff000000 | (b << 16) | (g << 8) | r;
    }
}

static void convertRgba4ToBGRA4Pixels(void* dst, const void* src, uint32_t w, uint32_t h) {
    const size_t pixelCount = w * h;
    const uint16_t* srcPixels = reinterpret_cast<const uint16_t*>(src);
    uint16_t* dstPixels = reinterpret_cast<uint16_t*>(dst);
    for (size_t i = 0; i < pixelCount; ++i) {
        const uint16_t rgba4_pixel = srcPixels[i];
        const uint8_t red = (rgba4_pixel >> 12) & 0xF;
        const uint8_t green = (rgba4_pixel >> 8) & 0xF;
        const uint8_t blue = (rgba4_pixel >> 4) & 0xF;
        const uint8_t alpha = rgba4_pixel & 0xF;
        dstPixels[i] = (blue << 12) | (green << 8) | (red << 4) | alpha;
    }
}

bool VkEmulation::updateColorBufferFromBytesLocked(uint32_t colorBufferHandle, uint32_t x,
                                                   uint32_t y, uint32_t w, uint32_t h,
                                                   const void* pixels,
                                                   std::optional<size_t> inputPixelsSize,
                                                   bool requireExactSize) {
    // TODO(b/546537675): optimize this by using VK_EXT_host_image_copy
    auto vk = mDvk;

    if (!pixels) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, null pixels pointer.", colorBufferHandle);
        return false;
    }

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, not found.", colorBufferHandle);
        return false;
    }

    if (!colorBufferInfo->image) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, no VkImage.", colorBufferHandle);
        return false;
    }

    if (x != 0 || y != 0 || w != colorBufferInfo->imageCreateInfoShallow.extent.width ||
        h != colorBufferInfo->imageCreateInfoShallow.extent.height) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, unhandled subrect.", colorBufferHandle);
        return false;
    }

    const VkFormat creationFormat = colorBufferInfo->imageCreateInfoShallow.format;
    TransferInfo transferInfo;
    if (!getFormatTransferInfo(creationFormat, colorBufferInfo->imageCreateInfoShallow.extent,
                               &transferInfo)) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, unable to get transfer info.",
                        colorBufferHandle);
        return false;
    }
    VkDeviceSize dstBufferSize = transferInfo.stagingBufferCopySize;
    const std::vector<VkBufferImageCopy>& bufferImageCopies = transferInfo.bufferImageCopies;

    const VkDeviceSize stagingBufferSize = mStaging.mAllocationSize;
    if (dstBufferSize > stagingBufferSize) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%d, transfer size %" PRIu64
                        " too large for staging buffer size:%" PRIu64 ".",
                        colorBufferHandle, dstBufferSize, stagingBufferSize);
        return false;
    }

    auto isInputSizeInvalid = [&](size_t expectedInputSize) {
        if (!inputPixelsSize.has_value()) {
            return false;
        }
        return requireExactSize ? (*inputPixelsSize != expectedInputSize)
                                : (*inputPixelsSize < expectedInputSize);
    };

    // Copy the data into the staging memory first.
    void* stagingBufferPtr = mStaging.mMappedPtr;
    if (colorBufferInfo->format != colorBufferInfo->internalFormat) {
        if (colorBufferInfo->format == GfxstreamFormat::R4G4B4A4_UNORM &&
            colorBufferInfo->internalFormat == GfxstreamFormat::B4G4R4A4_UNORM) {
            const size_t expectedInputSize = dstBufferSize;
            if (isInputSizeInvalid(expectedInputSize)) {
                GFXSTREAM_ERROR(
                    "Unexpected contents size when trying to update ColorBuffer:%d, "
                    "provided:%zu expected:%zu",
                    colorBufferHandle, *inputPixelsSize, expectedInputSize);
                return false;
            }
            convertRgba4ToBGRA4Pixels(stagingBufferPtr, pixels, w, h);
        } else if (colorBufferInfo->format == GfxstreamFormat::R8G8B8_UNORM &&
                   colorBufferInfo->internalFormat == GfxstreamFormat::R8G8B8A8_UNORM) {
            const size_t expectedInputSize = dstBufferSize / 4 * 3;
            if (isInputSizeInvalid(expectedInputSize)) {
                GFXSTREAM_ERROR(
                    "Unexpected contents size when trying to update ColorBuffer:%d, "
                    "provided:%zu expected:%zu",
                    colorBufferHandle, *inputPixelsSize, expectedInputSize);
                return false;
            }
            convertRgbToRgbaPixels(stagingBufferPtr, pixels, w, h);
        } else {
            const std::string formatString = ToString(colorBufferInfo->format);
            const std::string internalFormatString = ToString(colorBufferInfo->internalFormat);
            GFXSTREAM_ERROR("Unsupported conversion for format %s emulation with format %s",
                            formatString.c_str(), internalFormatString.c_str());
            return false;
        }
    } else if (transferInfo.packFunction) {
        // packFunction reads natural-format pixels (unpackedBufferSize), which may be smaller than
        // dstBufferSize (e.g., 4 bpp natural vs 5 bpp staging for D24_UNORM_S8_UINT, or 3 bpp vs
        // 4-byte-aligned stencil plane for odd-pixel D16_UNORM_S8_UINT). Reject smaller inputs so
        // packFunction cannot read past the caller's buffer.
        if (inputPixelsSize.has_value() && *inputPixelsSize < transferInfo.unpackedBufferSize) {
            GFXSTREAM_ERROR(
                "Unexpected contents size when trying to update ColorBuffer:%d, provided:%zu "
                "expected at least:%" PRIu64,
                colorBufferHandle, *inputPixelsSize, transferInfo.unpackedBufferSize);
            return false;
        }
        transferInfo.packFunction(colorBufferInfo->imageCreateInfoShallow.extent,
                                  (const uint8_t*)pixels, (uint8_t*)stagingBufferPtr);
    } else {
        const size_t expectedInputSize = dstBufferSize;
        if (isInputSizeInvalid(expectedInputSize)) {
            GFXSTREAM_ERROR(
                "Unexpected contents size when trying to update ColorBuffer:%d, "
                "provided:%zu expected:%zu",
                colorBufferHandle, *inputPixelsSize, expectedInputSize);
            return false;
        }
        std::memcpy(stagingBufferPtr, pixels, dstBufferSize);
    }

    if (!mStaging.mIsHostCoherent) {
        // Flush writes manually now if the memory is not coherent
        const VkMappedMemoryRange flushRange = {
            VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, 0,
            mStaging.mMemory, 0, VK_WHOLE_SIZE
        };
        VK_CHECK(vk->vkFlushMappedMemoryRanges(mDevice, 1, &flushRange));
    }

    // NOTE: Host vulkan state might not know the correct layout of the
    // destination image, as guest grallocs are designed to be used by either
    // GL or Vulkan. Consequently, we typically avoid image transitions from
    // VK_IMAGE_LAYOUT_UNDEFINED as Vulkan spec allows the contents to be
    // discarded (and some drivers have been observed doing it). You can
    // check go/ahb-vkimagelayout for more information. But since this
    // function does not allow subrects (see above), it will write the
    // provided contents onto the entirety of the target buffer, meaning this
    // risk of discarding data should not impact anything.

    // Record our synchronization commands.
    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vk->vkBeginCommandBuffer(mCommandBuffer, &beginInfo));

    mDebugUtilsHelper.cmdBeginDebugLabel(
        mCommandBuffer, "updateColorBufferFromBytes(ColorBuffer:%d)", colorBufferHandle);

    const bool isSnapshotLoad = VkDecoderGlobalState::get()->isSnapshotCurrentlyLoading();
    VkImageLayout currentLayout = colorBufferInfo->currentLayout;
    if (isSnapshotLoad) {
        currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    const VkImageAspectFlags aspectMask = getFormatAspects(creationFormat);
    const bool acquireFromExternal =
        (colorBufferInfo->currentQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL);
    const VkImageMemoryBarrier toTransferDstImageBarrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = currentLayout,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex =
            acquireFromExternal ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = acquireFromExternal ? mQueueFamilyIndex : VK_QUEUE_FAMILY_IGNORED,
        .image = colorBufferInfo->image,
        .subresourceRange = {
            .aspectMask = aspectMask,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };

    vk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &toTransferDstImageBarrier);
    if (acquireFromExternal) {
        colorBufferInfo->currentQueueFamilyIndex = mQueueFamilyIndex;
    }

    // Copy from staging buffer to color buffer image
    vk->vkCmdCopyBufferToImage(mCommandBuffer, mStaging.mBuffer, colorBufferInfo->image,
                               toTransferDstImageBarrier.newLayout, bufferImageCopies.size(),
                               bufferImageCopies.data());

    if (colorBufferInfo->currentLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
        const VkImageMemoryBarrier toCurrentLayoutImageBarrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = toTransferDstImageBarrier.dstAccessMask,
            .dstAccessMask = VK_ACCESS_NONE_KHR,
            .oldLayout = toTransferDstImageBarrier.newLayout,
            .newLayout = colorBufferInfo->currentLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = colorBufferInfo->image,
            .subresourceRange =
                {
                    .aspectMask = aspectMask,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        };
        vk->vkCmdPipelineBarrier(mCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &toCurrentLayoutImageBarrier);
    } else {
        colorBufferInfo->currentLayout = toTransferDstImageBarrier.newLayout;
    }

    mDebugUtilsHelper.cmdEndDebugLabel(mCommandBuffer);

    VK_CHECK(vk->vkEndCommandBuffer(mCommandBuffer));

    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &mCommandBuffer,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };

    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueSubmit(mQueue, 1, &submitInfo, mCommandBufferFence));
    }

    VK_CHECK(waitAndResetCommandBufferFenceLocked(__func__, colorBufferHandle));

    return true;
}

std::optional<ExternalHandleInfo> VkEmulation::dupColorBufferExtMemoryHandle(
    uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);

    if (!infoPtr) {
        return std::nullopt;
    }

    auto handleInfo = infoPtr->memory.handleInfo;
    if (!handleInfo) {
        GFXSTREAM_ERROR(
            "Could not dup ColorBuffer external memory handle, no external handle info available");
        return std::nullopt;
    }

    return dupExternalMemory(handleInfo);
}

void* VkEmulation::getColorBufferHostPointer(uint32_t colorBuffer) {
    if (getExternalMemoryMode() != ExternalMemory::Mode::HostAllocation) {
        GFXSTREAM_ERROR("%s: external memory mode doesn't use host pointers!", __func__);
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBuffer);

    if (!infoPtr) {
        // Color buffer not found; this is usually OK.
        return nullptr;
    }

    return infoPtr->memory.hostAllocationPtr;
}

#ifdef __APPLE__
MTLResource_id VkEmulation::getColorBufferMetalMemoryHandle(uint32_t colorBuffer) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBuffer);

    if (!infoPtr) {
        // Color buffer not found; this is usually OK.
        return nullptr;
    }

    return infoPtr->memory.externalMetalHandle;
}
#endif  // __APPLE__

#if defined(__QNX__)
screen_buffer_t VkEmulation::getColorBufferScreenBufferQnxHandle(uint32_t colorBuffer) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBuffer);

    if (!infoPtr) {
        return nullptr;
    }

    return infoPtr->memory.qnxScreenBufferHandle;
}
#endif

bool VkEmulation::setColorBufferVulkanMode(uint32_t colorBuffer, uint32_t vulkanMode) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBuffer);

    if (!infoPtr) {
        return false;
    }

    infoPtr->vulkanMode = static_cast<VkEmulation::VulkanMode>(vulkanMode);

    return true;
}

int32_t VkEmulation::mapGpaToBufferHandle(uint32_t bufferHandle, uint64_t gpa, uint64_t size) {
    std::lock_guard<std::mutex> lock(mMutex);

    VkEmulation::ExternalMemoryInfo* memoryInfoPtr = nullptr;

    auto colorBufferInfoPtr = gfxstream::base::find(mColorBuffers, bufferHandle);
    if (colorBufferInfoPtr) {
        memoryInfoPtr = &colorBufferInfoPtr->memory;
    }
    auto bufferInfoPtr = gfxstream::base::find(mBuffers, bufferHandle);
    if (bufferInfoPtr) {
        memoryInfoPtr = &bufferInfoPtr->memory;
    }

    if (!memoryInfoPtr) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }

    // memory should be already mapped to host.
    if (!memoryInfoPtr->mappedPtr) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    if (memoryInfoPtr->gpa != 0u || mOccupiedGpas.find(gpa) != mOccupiedGpas.end()) {
        GFXSTREAM_ERROR(
            "rcMapGpaToBufferHandle: handle %u already mapped (gpa=0x%" PRIxPTR
            ") or gpa 0x%" PRIx64 " already occupied; refusing.",
            bufferHandle, memoryInfoPtr->gpa, gpa);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    uint8_t* const pageAlignedHva =
        reinterpret_cast<uint8_t*>(memoryInfoPtr->mappedPtr) + memoryInfoPtr->bindOffset;
    if (reinterpret_cast<uintptr_t>(pageAlignedHva) % kPageSize != 0) {
        GFXSTREAM_ERROR("rcMapGpaToBufferHandle: handle %u mappedPtr=%p + bindOffset=0x%" PRIx64
                        " is not page-aligned; refusing GPA mapping.",
                        bufferHandle, memoryInfoPtr->mappedPtr,
                        static_cast<uint64_t>(memoryInfoPtr->bindOffset));
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    memoryInfoPtr->gpa = gpa;
    memoryInfoPtr->pageAlignedHva = pageAlignedHva;

    size_t rawSize = memoryInfoPtr->size + memoryInfoPtr->pageOffset;
    if (size && size < rawSize) {
        rawSize = size;
    }

    memoryInfoPtr->sizeToPage = ((rawSize + kPageSize - 1) >> kPageBits) << kPageBits;

    GFXSTREAM_DEBUG("mapGpaToColorBuffer: hva = %p, pageAlignedHva = %p -> [ 0x%" PRIxPTR
                    ", 0x%" PRIxPTR " ]",
                    memoryInfoPtr->mappedPtr, memoryInfoPtr->pageAlignedHva, memoryInfoPtr->gpa,
                    memoryInfoPtr->gpa + memoryInfoPtr->sizeToPage);

    get_gfxstream_vm_operations().map_user_memory(gpa, memoryInfoPtr->pageAlignedHva,
                                               memoryInfoPtr->sizeToPage);

    mOccupiedGpas.insert(gpa);

    return memoryInfoPtr->pageOffset;
}

bool VkEmulation::getBufferAllocationInfo(uint32_t bufferHandle, VkDeviceSize* outSize,
                                          uint32_t* outMemoryTypeIndex,
                                          bool* outMemoryIsDedicatedAlloc) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto info = gfxstream::base::find(mBuffers, bufferHandle);
    if (!info) {
        return false;
    }

    if (outSize && info->memory.size > 0) {
        *outSize = info->memory.size;
    }

    if (outMemoryTypeIndex) {
        *outMemoryTypeIndex = info->memory.typeIndex;
    }

    if (outMemoryIsDedicatedAlloc) {
        *outMemoryIsDedicatedAlloc = info->memory.dedicatedAllocation;
    }

    return true;
}

std::optional<VulkanInfo> VkEmulation::getBufferVulkanInfo(uint32_t bufferHandle) {
    if (!supportsPhysicalDeviceIDProperties()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    const auto* info = gfxstream::base::find(mBuffers, bufferHandle);
    if (!info || !info->memory.handleInfo.has_value()) {
        return std::nullopt;
    }
    return getVulkanInfo(info->memory.typeIndex);
}

bool VkEmulation::setupVkBuffer(uint64_t size, uint32_t bufferHandle, bool vulkanOnly,
                                uint32_t memoryProperty) {
    if (vulkanOnly == false) {
        GFXSTREAM_ERROR("Data buffers should be vulkanOnly. Setup failed.");
        return false;
    }

    auto vk = mDvk;

    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mBuffers, bufferHandle);

    // Already setup
    if (infoPtr) {
        return true;
    }

    VkEmulation::BufferInfo res;

    res.handle = bufferHandle;

    res.size = size;
    res.usageFlags = kDefaultVkBufferUsageFlags;
    res.createFlags = 0;

    res.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    // Create the buffer. If external memory is supported, make it external.
    VkExternalMemoryBufferCreateInfo extBufferCi = {
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
    };

    void* extBufferCiPtr = nullptr;
    if (mDeviceInfo.supportsExternalMemoryImport || mDeviceInfo.supportsExternalMemoryExport) {
        extBufferCi.handleTypes =
            static_cast<VkExternalMemoryHandleTypeFlags>(getDefaultExternalMemoryHandleType());
        extBufferCiPtr = &extBufferCi;
    }

    VkBufferCreateInfo bufferCi = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        extBufferCiPtr,
        res.createFlags,
        res.size,
        res.usageFlags,
        res.sharingMode,
        /* queueFamilyIndexCount */ 0,
        /* pQueueFamilyIndices */ nullptr,
    };

    VkResult createRes = vk->vkCreateBuffer(mDevice, &bufferCi, nullptr, &res.buffer);

    if (createRes != VK_SUCCESS) {
        GFXSTREAM_WARNING("Failed to create Vulkan Buffer for Buffer %d, Error: %s", bufferHandle,
                          string_VkResult(createRes));
        return false;
    }
    bool useDedicated = false;
    VkMemoryRequirements memReqs;
    if (vk->vkGetBufferMemoryRequirements2KHR) {
        VkMemoryDedicatedRequirements dedicated_reqs{
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, nullptr};
        VkMemoryRequirements2 reqs{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated_reqs};

        VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
                                             nullptr, res.buffer};
        vk->vkGetBufferMemoryRequirements2KHR(mDevice, &info, &reqs);
        useDedicated = dedicated_reqs.requiresDedicatedAllocation;
        memReqs = reqs.memoryRequirements;
    } else {
        vk->vkGetBufferMemoryRequirements(mDevice, res.buffer, &memReqs);
    }

    // Currently we only care about two memory properties: DEVICE_LOCAL
    // and HOST_VISIBLE; other memory properties specified in
    // rcSetColorBufferVulkanMode2() call will be ignored for now.
    memoryProperty = memoryProperty &
                     (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);

    res.memory.size = memReqs.size;

    // Determine memory type.
    res.memory.typeIndex = getValidMemoryTypeIndex(memReqs.memoryTypeBits, memoryProperty);

    GFXSTREAM_DEBUG(
        "Buffer %d "
        "allocation size and type index: %lu, %d, "
        "allocated memory property: %d, "
        "requested memory property: %d",
        bufferHandle, res.memory.size, res.memory.typeIndex,
        mDeviceInfo.memProps.memoryTypes[res.memory.typeIndex].propertyFlags, memoryProperty);

    bool isHostVisible = memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    Optional<uint64_t> deviceAlignment =
        isHostVisible ? Optional<uint64_t>(memReqs.alignment) : kNullopt;
    Optional<VkBuffer> dedicated_buffer = useDedicated ? Optional<VkBuffer>(res.buffer) : kNullopt;
    bool allocRes = allocExternalMemory(vk, &res.memory, deviceAlignment, dedicated_buffer);

    if (!allocRes) {
        GFXSTREAM_WARNING("Failed to allocate Buffer %d with Vulkan backing.", bufferHandle);
        vk->vkDestroyBuffer(mDevice, res.buffer, nullptr);
        return false;
    }

    res.memory.pageOffset = reinterpret_cast<uint64_t>(res.memory.mappedPtr) % kPageSize;
    res.memory.bindOffset = res.memory.pageOffset ? kPageSize - res.memory.pageOffset : 0u;

    VkResult bindBufferMemoryRes =
        vk->vkBindBufferMemory(mDevice, res.buffer, res.memory.memory, 0);

    if (bindBufferMemoryRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to bind buffer memory. Error: %s\n",
                        string_VkResult(bindBufferMemoryRes));
        vk->vkDestroyBuffer(mDevice, res.buffer, nullptr);
        freeExternalMemoryLocked(vk, &res.memory);
        return false;
    }

    const bool allocatedHostVisible =
        (mDeviceInfo.memProps.memoryTypes[res.memory.typeIndex].propertyFlags &
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;

    if (allocatedHostVisible && res.memory.mappedPtr == nullptr) {
        VkResult mapMemoryRes = vk->vkMapMemory(mDevice, res.memory.memory, 0, res.memory.size, {},
                                                &res.memory.mappedPtr);

        if (mapMemoryRes != VK_SUCCESS) {
            GFXSTREAM_ERROR("Failed to map buffer %u memory (size=%" PRIu64 "): %s", bufferHandle,
                            static_cast<uint64_t>(res.memory.size), string_VkResult(mapMemoryRes));
            vk->vkDestroyBuffer(mDevice, res.buffer, nullptr);
            freeExternalMemoryLocked(vk, &res.memory);
            return false;
        }
    }

    res.glExported = false;

    mBuffers[bufferHandle] = res;

    mDebugUtilsHelper.addDebugLabel(res.buffer, "Buffer:%d", bufferHandle);
    mDebugUtilsHelper.addDebugLabel(res.memory.memory, "Buffer:%d", bufferHandle);

    return allocRes;
}

bool VkEmulation::teardownVkBuffer(uint32_t bufferHandle) {
    auto vk = mDvk;
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mBuffers, bufferHandle);
    if (!infoPtr) return false;
    auto& info = *infoPtr;

    if (info.buffer != VK_NULL_HANDLE || info.memory.memory != VK_NULL_HANDLE) {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueWaitIdle(mQueue));
    }

    if (info.buffer != VK_NULL_HANDLE) {
        vk->vkDestroyBuffer(mDevice, info.buffer, nullptr);
    }
    freeExternalMemoryLocked(vk, &info.memory);
    mBuffers.erase(bufferHandle);

    return true;
}

bool VkEmulation::validateImportedVulkanMetadataLocked(
    const char* resourceLabel, uint32_t handle,
    const struct ::stream_renderer_import_data* importData) const {
    if (importData->size == 0) {
        GFXSTREAM_ERROR("Failed to import %s %u: invalid size 0.", resourceLabel, handle);
        return false;
    }

    if (std::memcmp(importData->info_vulkan.device_id.device_uuid, mDeviceInfo.idProps.deviceUUID,
                    VK_UUID_SIZE) != 0 ||
        std::memcmp(importData->info_vulkan.device_id.driver_uuid, mDeviceInfo.idProps.driverUUID,
                    VK_UUID_SIZE) != 0) {
        GFXSTREAM_ERROR("Failed to import %s %u: Vulkan device_id mismatch.", resourceLabel,
                        handle);
        return false;
    }

    const uint32_t typeIndex = importData->info_vulkan.memory_index;
    if (typeIndex >= mDeviceInfo.memProps.memoryTypeCount) {
        GFXSTREAM_ERROR("Failed to import %s %u: invalid memory_index %u.", resourceLabel, handle,
                        typeIndex);
        return false;
    }

    return true;
}

bool VkEmulation::createAndBindImportedBufferLocked(uint32_t handle, uint32_t streamHandleType,
                                                    VkDeviceSize importSize, BufferInfo* bufInfo) {
    VulkanDispatch* vk = mDvk;

    VkExternalMemoryBufferCreateInfo extBufferCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = getVkExternalMemoryHandleType(streamHandleType),
    };
    VkBufferCreateInfo bufferCi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &extBufferCi,
        .flags = 0,
        .size = importSize,
        .usage = kDefaultVkBufferUsageFlags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    bufInfo->createFlags = bufferCi.flags;
    bufInfo->usageFlags = bufferCi.usage;
    bufInfo->sharingMode = bufferCi.sharingMode;

    VkResult res = vk->vkCreateBuffer(mDevice, &bufferCi, nullptr, &bufInfo->buffer);
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create imported VkBuffer for handle %u: %s", handle,
                        string_VkResult(res));
        bufInfo->buffer = VK_NULL_HANDLE;
        return false;
    }

    // Query buffer memory requirements (and dedicated allocation preference for non-host
    // external memory modes) and validate memoryTypeBits.
    VkMemoryRequirements memReqs = {};
    bool requiresDedicated = false;
    if (vk->vkGetBufferMemoryRequirements2KHR) {
        VkMemoryDedicatedRequirements dedicatedReqs = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
            .pNext = nullptr,
        };
        VkMemoryRequirements2 reqs2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .pNext = &dedicatedReqs,
        };
        VkBufferMemoryRequirementsInfo2 reqsInfo2 = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
            .pNext = nullptr,
            .buffer = bufInfo->buffer,
        };
        vk->vkGetBufferMemoryRequirements2KHR(mDevice, &reqsInfo2, &reqs2);
        memReqs = reqs2.memoryRequirements;
        requiresDedicated = dedicatedReqs.requiresDedicatedAllocation != VK_FALSE;
    } else {
        vk->vkGetBufferMemoryRequirements(mDevice, bufInfo->buffer, &memReqs);
    }

    if (bufInfo->memory.typeIndex >= VK_MAX_MEMORY_TYPES ||
        (memReqs.memoryTypeBits & (uint32_t{1} << bufInfo->memory.typeIndex)) == 0) {
        GFXSTREAM_ERROR(
            "Failed to import Buffer %u: memory_index %u is incompatible with buffer "
            "memoryTypeBits 0x%x.",
            handle, bufInfo->memory.typeIndex, memReqs.memoryTypeBits);
        vk->vkDestroyBuffer(mDevice, bufInfo->buffer, nullptr);
        bufInfo->buffer = VK_NULL_HANDLE;
        return false;
    }

    // The exported allocation is exactly |importSize| bytes; allocating more would violate
    // VUID-VkMemoryAllocateInfo-allocationSize-01742 and map past the imported memory.
    if (memReqs.size > importSize) {
        GFXSTREAM_ERROR(
            "Failed to import Buffer %u: imported allocation (%llu bytes) is smaller than the "
            "VkBuffer memory requirements (%llu bytes).",
            handle, static_cast<unsigned long long>(importSize),
            static_cast<unsigned long long>(memReqs.size));
        vk->vkDestroyBuffer(mDevice, bufInfo->buffer, nullptr);
        bufInfo->buffer = VK_NULL_HANDLE;
        return false;
    }
    // VUID-VkMemoryDedicatedAllocateInfo-buffer-02965 requires allocationSize >= memReqs.size
    // (already enforced by the memReqs.size > importSize check above) for non-AHB/QNX allocations.
    const bool useDedicated = requiresDedicated;
    bufInfo->memory.dedicatedAllocation = useDedicated;
    VkMemoryDedicatedAllocateInfo dedicatedInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = VK_NULL_HANDLE,
        .buffer = bufInfo->buffer,
    };
    if (!importExternalMemory(vk, mDevice, &bufInfo->memory,
                              useDedicated ? &dedicatedInfo : nullptr, &bufInfo->memory.memory)) {
        GFXSTREAM_ERROR("Failed to import external memory for Buffer %u.", handle);
        vk->vkDestroyBuffer(mDevice, bufInfo->buffer, nullptr);
        bufInfo->buffer = VK_NULL_HANDLE;
        return false;
    }

    res = vk->vkBindBufferMemory(mDevice, bufInfo->buffer, bufInfo->memory.memory, 0);
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to bind imported VkBuffer memory for handle %u: %s", handle,
                        string_VkResult(res));
        vk->vkFreeMemory(mDevice, bufInfo->memory.memory, nullptr);
        bufInfo->memory.memory = VK_NULL_HANDLE;
        vk->vkDestroyBuffer(mDevice, bufInfo->buffer, nullptr);
        bufInfo->buffer = VK_NULL_HANDLE;
        return false;
    }

    const VkMemoryPropertyFlags memoryProperty =
        mDeviceInfo.memProps.memoryTypes[bufInfo->memory.typeIndex].propertyFlags;
    if (memoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        res = vk->vkMapMemory(mDevice, bufInfo->memory.memory, 0, bufInfo->memory.size, 0,
                              &bufInfo->memory.mappedPtr);
        if (res != VK_SUCCESS) {
            GFXSTREAM_ERROR("Failed to map host-visible memory for imported Buffer %u: %s", handle,
                            string_VkResult(res));
            vk->vkFreeMemory(mDevice, bufInfo->memory.memory, nullptr);
            bufInfo->memory.memory = VK_NULL_HANDLE;
            vk->vkDestroyBuffer(mDevice, bufInfo->buffer, nullptr);
            bufInfo->buffer = VK_NULL_HANDLE;
            bufInfo->memory.mappedPtr = nullptr;
            return false;
        }
        bufInfo->memory.pageOffset =
            reinterpret_cast<uint64_t>(bufInfo->memory.mappedPtr) % kPageSize;
        // The imported buffer is already bound at offset 0 with exact size |bufInfo->memory.size|;
        // never shift bindOffset forward past offset 0 or past the end of the allocation.
        // mapGpaToBufferHandle() enforces page alignment before permitting GPA mappings.
        bufInfo->memory.bindOffset = 0u;
    }
    return true;
}

void VkEmulation::queryImportedImageMemoryRequirementsLocked(VulkanDispatch* vk, VkImage image,
                                                             VkMemoryRequirements* outReqs,
                                                             bool* outRequiresDedicated,
                                                             bool* outPrefersDedicated) const {
    bool requiresDedicated = false;
    bool prefersDedicated = mUseDedicatedAllocations;
    auto getImgMemReqs2 = vk->vkGetImageMemoryRequirements2 ? vk->vkGetImageMemoryRequirements2
                                                            : vk->vkGetImageMemoryRequirements2KHR;
    if (getImgMemReqs2) {
        VkMemoryDedicatedRequirements dedicatedReqs = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
            .pNext = nullptr,
        };
        VkMemoryRequirements2 reqs2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .pNext = &dedicatedReqs,
        };
        VkImageMemoryRequirementsInfo2 reqsInfo2 = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
            .pNext = nullptr,
            .image = image,
        };
        getImgMemReqs2(mDevice, &reqsInfo2, &reqs2);
        *outReqs = reqs2.memoryRequirements;
        requiresDedicated = dedicatedReqs.requiresDedicatedAllocation != VK_FALSE;
        prefersDedicated =
            prefersDedicated || (dedicatedReqs.prefersDedicatedAllocation != VK_FALSE);
    } else {
        vk->vkGetImageMemoryRequirements(mDevice, image, outReqs);
    }
    *outRequiresDedicated = requiresDedicated;
    *outPrefersDedicated = prefersDedicated;
}

VkImageView VkEmulation::createImportedColorBufferImageViewLocked(VulkanDispatch* vk,
                                                                  uint32_t handle,
                                                                  GfxstreamFormat format,
                                                                  const ColorBufferInfo& cbInfo) {
    const VkFormat imageVkFormat = cbInfo.imageCreateInfoShallow.format;
    VkSamplerYcbcrConversionInfo ycbcrInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .pNext = nullptr,
        .conversion = VK_NULL_HANDLE,
    };
    bool addConversion = formatRequiresSamplerYcbcrConversion(imageVkFormat);
    if (addConversion) {
        ycbcrInfo.conversion = mYcbcrSamplerPool.getConversion(format);
        if (ycbcrInfo.conversion == VK_NULL_HANDLE) {
            addConversion = false;
        }
    }
    VkImageAspectFlags aspectMask = getFormatAspects(imageVkFormat);
    if (aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) {
        // VUID-VkImageViewCreateInfo-subresourceRange-01486 forbids combining depth and stencil
        // aspects in a single VkImageView.
        aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    const VkImageViewCreateInfo imageViewCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = addConversion ? &ycbcrInfo : nullptr,
        .flags = 0,
        .image = cbInfo.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = imageVkFormat,
        .components = {
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange = {
            .aspectMask = aspectMask,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    VkImageView imageView = VK_NULL_HANDLE;
    const VkResult res = vk->vkCreateImageView(mDevice, &imageViewCi, nullptr, &imageView);
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR(
            "Failed to create VkImageView for imported ColorBuffer %u (vkFormat=%d): %s", handle,
            static_cast<int>(imageVkFormat), string_VkResult(res));
        return VK_NULL_HANDLE;
    }
    return imageView;
}

bool VkEmulation::createAndBindImportedColorBufferImageLocked(
    uint32_t handle, uint32_t streamHandleType, VkDeviceSize importSize, bool isHostVisible,
    bool allowDrmModifierFallback, ColorBufferInfo* cbInfo) {
    VulkanDispatch* vk = mDvk;
    const VkFormat vkFormat = cbInfo->imageCreateInfoShallow.format;

    const VkExternalMemoryHandleTypeFlags extHandleTypes =
        getVkExternalMemoryHandleType(streamHandleType);
    VkExternalMemoryImageCreateInfo extImageCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = extHandleTypes,
    };
    VkImageCreateInfo importImageCi = cbInfo->imageCreateInfoShallow;
    importImageCi.pNext = &extImageCi;

    bool shouldMapHostVisible = isHostVisible;
    VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    if (importImageCi.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
        // VUID-VkImageCreateInfo-tiling-02261 requires a DRM format modifier struct in pNext when
        // tiling is VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT. Match createVkColorBufferLocked() by
        // creating the image through CreateImageWithLinearDrmModifierFallback(), which chains both
        // VkExternalMemoryImageCreateInfo and VkImageDrmFormatModifierExplicitCreateInfoEXT.
        res = CreateImageWithLinearDrmModifierFallback(vk, mDevice, importImageCi, extHandleTypes,
                                                       &cbInfo->image, &importImageCi);
        if (res == VK_SUCCESS) {
            cbInfo->imageCreateInfoShallow = vk_make_orphan_copy(importImageCi);
        }
    } else {
        res = vk->vkCreateImage(mDevice, &importImageCi, nullptr, &cbInfo->image);
        if (res != VK_SUCCESS && allowDrmModifierFallback &&
            streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF && supportsDmaBuf() &&
            supportsDrmFormatModifier()) {
            res = CreateImageWithLinearDrmModifierFallback(
                vk, mDevice, importImageCi, extHandleTypes, &cbInfo->image, &importImageCi);
            if (res == VK_SUCCESS) {
                cbInfo->imageCreateInfoShallow = vk_make_orphan_copy(importImageCi);
                const uint32_t memTypeCount =
                    std::min<uint32_t>(mDeviceInfo.memProps.memoryTypeCount, VK_MAX_MEMORY_TYPES);
                if (cbInfo->imageCreateInfoShallow.tiling ==
                        VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
                    cbInfo->memory.typeIndex < memTypeCount &&
                    (mDeviceInfo.memProps.memoryTypes[cbInfo->memory.typeIndex].propertyFlags &
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
                    cbInfo->memoryProperty |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
                    shouldMapHostVisible = true;
                }
            }
        }
    }
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR("Failed to create imported VkImage for ColorBuffer %u (vkFormat=%d): %s",
                        handle, static_cast<int>(vkFormat), string_VkResult(res));
        cbInfo->image = VK_NULL_HANDLE;
        return false;
    }

    // Query image memory requirements and determine whether the driver requires or prefers
    // a dedicated allocation matching the exported backing memory.
    bool requiresDedicated = false;
    bool prefersDedicated = false;
    queryImportedImageMemoryRequirementsLocked(vk, cbInfo->image, &cbInfo->imageMemReqs,
                                               &requiresDedicated, &prefersDedicated);

    if (cbInfo->memory.typeIndex >= VK_MAX_MEMORY_TYPES ||
        (cbInfo->imageMemReqs.memoryTypeBits & (uint32_t{1} << cbInfo->memory.typeIndex)) == 0) {
        GFXSTREAM_ERROR(
            "Failed to import ColorBuffer %u (vkFormat=%d): memory_index %u is incompatible with "
            "image memoryTypeBits 0x%x.",
            handle, static_cast<int>(vkFormat), cbInfo->memory.typeIndex,
            cbInfo->imageMemReqs.memoryTypeBits);
        vk->vkDestroyImage(mDevice, cbInfo->image, nullptr);
        cbInfo->image = VK_NULL_HANDLE;
        return false;
    }

    // The exported allocation is exactly |importSize| bytes. A larger image requirement means
    // the importer's VkImage does not match the exporter's layout, so reject it rather than
    // inflating allocationSize (VUID-VkMemoryAllocateInfo-allocationSize-01742).
    if (cbInfo->imageMemReqs.size > importSize) {
        GFXSTREAM_ERROR(
            "Failed to import ColorBuffer %u (vkFormat=%d): imported allocation (%llu bytes) is "
            "smaller than the VkImage memory requirements (%llu bytes).",
            handle, static_cast<int>(vkFormat), static_cast<unsigned long long>(importSize),
            static_cast<unsigned long long>(cbInfo->imageMemReqs.size));
        vk->vkDestroyImage(mDevice, cbInfo->image, nullptr);
        cbInfo->image = VK_NULL_HANDLE;
        return false;
    }
    // VUID-VkMemoryDedicatedAllocateInfo-image-02964 requires allocationSize >= memReqs.size
    // (already enforced by the imageMemReqs.size > importSize check above) for non-AHB/QNX
    // allocations, matching createVkColorBufferLocked().
    const bool useDedicated = requiresDedicated || prefersDedicated;
    cbInfo->memory.dedicatedAllocation = useDedicated;
    const VkDeviceSize requiredSize = importSize;

    cbInfo->memory.size = requiredSize;
    VkMemoryDedicatedAllocateInfo dedicatedInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = cbInfo->image,
        .buffer = VK_NULL_HANDLE,
    };
    if (!importExternalMemory(vk, mDevice, &cbInfo->memory, useDedicated ? &dedicatedInfo : nullptr,
                              &cbInfo->memory.memory)) {
        GFXSTREAM_ERROR("Failed to import external memory for ColorBuffer %u (vkFormat=%d).",
                        handle, static_cast<int>(vkFormat));
        vk->vkDestroyImage(mDevice, cbInfo->image, nullptr);
        cbInfo->image = VK_NULL_HANDLE;
        cbInfo->memory.size = importSize;
        return false;
    }

    res = vk->vkBindImageMemory(mDevice, cbInfo->image, cbInfo->memory.memory, 0);
    if (res != VK_SUCCESS) {
        GFXSTREAM_ERROR(
            "Failed to bind imported VkImage memory for ColorBuffer %u (vkFormat=%d): %s", handle,
            static_cast<int>(vkFormat), string_VkResult(res));
        vk->vkFreeMemory(mDevice, cbInfo->memory.memory, nullptr);
        cbInfo->memory.memory = VK_NULL_HANDLE;
        vk->vkDestroyImage(mDevice, cbInfo->image, nullptr);
        cbInfo->image = VK_NULL_HANDLE;
        cbInfo->memory.size = importSize;
        return false;
    }

    // For host-visible allocations (e.g. CPU readback / linear blits), eagerly map the memory.
    // Failure is logged and non-fatal so transfer paths can fall back safely.
    if (shouldMapHostVisible) {
        res = vk->vkMapMemory(mDevice, cbInfo->memory.memory, 0, cbInfo->memory.size, 0,
                              &cbInfo->memory.mappedPtr);
        if (res != VK_SUCCESS) {
            GFXSTREAM_WARNING(
                "Failed to map host-visible memory for ColorBuffer %u (vkFormat=%d): %s", handle,
                static_cast<int>(vkFormat), string_VkResult(res));
            cbInfo->memory.mappedPtr = nullptr;
        } else {
            cbInfo->memory.pageOffset =
                reinterpret_cast<uint64_t>(cbInfo->memory.mappedPtr) % kPageSize;
            // The imported image is already bound at offset 0 with exact size
            // |cbInfo->memory.size|; never shift bindOffset forward past offset 0 or past the end
            // of the allocation. mapGpaToBufferHandle() enforces page alignment before permitting
            // GPA mappings.
            cbInfo->memory.bindOffset = 0u;
        }
    }

    // Create the VkImageView (best-effort; kept null if the driver rejects the view format)
    // and mark ownership as starting on the external queue family.
    cbInfo->imageView =
        createImportedColorBufferImageViewLocked(vk, handle, cbInfo->format, *cbInfo);
    const VkImageAspectFlags aspects = getFormatAspects(vkFormat);
    const VkImageLayout initialLayout =
        (aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            ? VK_IMAGE_LAYOUT_GENERAL
            : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    cbInfo->currentLayout = adjustImageLayout(initialLayout);
    cbInfo->currentQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    return true;
}

bool VkEmulation::importBuffer(uint32_t handle, const struct ::stream_renderer_handle* importHandle,
                               const struct ::stream_renderer_import_data* importData) {
    if (!importHandle || !importData) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);

    if (mBuffers.find(handle) != mBuffers.end()) {
        GFXSTREAM_ERROR("Failed to import Buffer %u: handle already exists.", handle);
        return false;
    }
    if (!(importData->flags & STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO)) {
        GFXSTREAM_ERROR("Failed to import Buffer %u: missing Vulkan info.", handle);
        return false;
    }
    if (!validateImportHandle("Buffer", handle, importHandle,
                              mDeviceInfo.supportsExternalMemoryImport,
                              mDeviceInfo.externalMemoryMode, mDeviceInfo.supportsDmaBuf) ||
        !validateImportedVulkanMetadataLocked("Buffer", handle, importData)) {
        return false;
    }

    VkEmulation::BufferInfo bufInfo = {};
    bufInfo.handle = handle;
    bufInfo.size = importData->size;
    bufInfo.glExported = false;
    bufInfo.vulkanMode = VkEmulation::VulkanMode::VulkanOnly;
    bufInfo.memory.size = importData->size;
    bufInfo.memory.typeIndex = importData->info_vulkan.memory_index;
    bufInfo.memory.dedicatedAllocation = false;
    bufInfo.memory.handleInfo = ExternalHandleInfo{
        .handle = static_cast<ExternalHandleType>(importHandle->os_handle),
        .streamHandleType = importHandle->handle_type,
    };

    // Bind immediately when a Vulkan device is initialized so cross-process buffer transfers and
    // vkBindBufferMemory consumers find a live VkBuffer handle.
    if (mDvk && mDevice != VK_NULL_HANDLE &&
        !createAndBindImportedBufferLocked(handle, importHandle->handle_type, importData->size,
                                           &bufInfo)) {
        return false;
    }

    mBuffers[handle] = bufInfo;
    return true;
}

bool VkEmulation::importColorBuffer(uint32_t handle,
                                    const struct ::stream_renderer_handle* importHandle,
                                    const struct ::stream_renderer_import_data* importData) {
    if (!importHandle || !importData) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);

    if (mColorBuffers.find(handle) != mColorBuffers.end()) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer %u: handle already exists.", handle);
        return false;
    }
    if (!(importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_INFO)) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer %u: missing 3D info.", handle);
        return false;
    }
    if (!(importData->flags & STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO)) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer %u: missing Vulkan info.", handle);
        return false;
    }
    const bool isPlatformAhb =
#if defined(__ANDROID__)
        (importHandle->handle_type == STREAM_HANDLE_TYPE_PLATFORM_AHB);
#else
        false;
#endif
    if (isPlatformAhb) {
        if (reinterpret_cast<void*>(static_cast<uintptr_t>(importHandle->os_handle)) == nullptr) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: null AHardwareBuffer handle.",
                            handle);
            return false;
        }
        if (std::memcmp(importData->info_vulkan.device_id.device_uuid,
                        mDeviceInfo.idProps.deviceUUID, VK_UUID_SIZE) != 0 ||
            std::memcmp(importData->info_vulkan.device_id.driver_uuid,
                        mDeviceInfo.idProps.driverUUID, VK_UUID_SIZE) != 0) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: Vulkan device_id mismatch.", handle);
            return false;
        }
        const uint32_t memoryTypeCount =
            std::min<uint32_t>(mDeviceInfo.memProps.memoryTypeCount, VK_MAX_MEMORY_TYPES);
        if (importData->info_vulkan.memory_index >= memoryTypeCount) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: invalid memory_index %u.", handle,
                            importData->info_vulkan.memory_index);
            return false;
        }
    } else if (!validateImportHandle("ColorBuffer", handle, importHandle,
                                     mDeviceInfo.supportsExternalMemoryImport,
                                     mDeviceInfo.externalMemoryMode, mDeviceInfo.supportsDmaBuf) ||
               !validateImportedVulkanMetadataLocked("ColorBuffer", handle, importData)) {
        return false;
    }

    // Resolve the 3D format (preferring explicit Virgl format when set, e.g. for depth/stencil).
    std::optional<GfxstreamFormat> formatOpt;
    if (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
        formatOpt = GetGfxstreamFormatFromVirglFormat(importData->virgl_format);
    } else {
        formatOpt = GetGfxstreamFormatFromDrmFormat(importData->info_3d.drm_fourcc);
    }
    if (!formatOpt) {
        if (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: unsupported virgl_format %u.", handle,
                            importData->virgl_format);
        } else {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: unsupported drm_fourcc 0x%x.", handle,
                            importData->info_3d.drm_fourcc);
        }
        return false;
    }
    const GfxstreamFormat format = *formatOpt;

    auto internalFormatOpt = GetInternalFormatLocked(format);
    if (!internalFormatOpt) {
        const std::string formatString = ToString(format);
        GFXSTREAM_ERROR("Failed to import ColorBuffer %u: unsupported format %s.", handle,
                        formatString.c_str());
        return false;
    }
    const GfxstreamFormat internalFormat = *internalFormatOpt;

    auto vkFormatOpt = ToVkFormat(internalFormat);
    if (!vkFormatOpt) {
        const std::string internalFormatString = ToString(internalFormat);
        GFXSTREAM_ERROR("Failed to import ColorBuffer %u: unsupported internal format %s.", handle,
                        internalFormatString.c_str());
        return false;
    }
    const VkFormat vkFormat = *vkFormatOpt;

    const uint32_t width = importData->info_3d.width ? importData->info_3d.width : 1;
    const uint32_t height = importData->info_3d.height ? importData->info_3d.height : 1;
    // Match createVkColorBufferLocked() and guard vkCreateImage() against oversized peer extents.
    const uint32_t maxWidth = std::min(mDeviceInfo.physdevProps.limits.maxFramebufferWidth,
                                       mDeviceInfo.physdevProps.limits.maxImageDimension2D);
    const uint32_t maxHeight = std::min(mDeviceInfo.physdevProps.limits.maxFramebufferHeight,
                                        mDeviceInfo.physdevProps.limits.maxImageDimension2D);
    if (width > maxWidth || height > maxHeight) {
        GFXSTREAM_ERROR(
            "Failed to import ColorBuffer %u: size '%u x %u' (format '%s') exceeds driver limits "
            "'%u x %u'.",
            handle, width, height, ToString(format).c_str(), maxWidth, maxHeight);
        return false;
    }
    uint32_t resolvedTypeIndex = importData->info_vulkan.memory_index;
    VkDeviceSize memorySize = importData->size;
#if defined(__ANDROID__)
    if (isPlatformAhb) {
        auto* ahb = static_cast<AHardwareBuffer*>(
            reinterpret_cast<void*>(static_cast<uintptr_t>(importHandle->os_handle)));
        VkAndroidHardwareBufferPropertiesANDROID ahbProps = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
            .pNext = nullptr,
        };
        if (!mDvk || !mDvk->vkGetAndroidHardwareBufferPropertiesANDROID) {
            GFXSTREAM_ERROR(
                "Failed to import ColorBuffer %u: vkGetAndroidHardwareBufferPropertiesANDROID "
                "unavailable.",
                handle);
            return false;
        }
        VkResult propsRes =
            mDvk->vkGetAndroidHardwareBufferPropertiesANDROID(mDevice, ahb, &ahbProps);
        if (propsRes != VK_SUCCESS) {
            GFXSTREAM_ERROR(
                "Failed to import ColorBuffer %u: vkGetAndroidHardwareBufferPropertiesANDROID "
                "failed: %s.",
                handle, string_VkResult(propsRes));
            return false;
        }
        memorySize = ahbProps.allocationSize;
        if ((ahbProps.memoryTypeBits & (1u << resolvedTypeIndex)) == 0) {
            // Prefer DEVICE_LOCAL_BIT first so unified-memory property masks (which also include
            // HOST_VISIBLE_BIT) do not match a non-device-local host-visible type.
            auto compatibleIndex = findValidMemoryTypeIndex(
                ahbProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (!compatibleIndex) {
                compatibleIndex = findValidMemoryTypeIndex(ahbProps.memoryTypeBits, 0);
            }
            if (!compatibleIndex) {
                GFXSTREAM_ERROR(
                    "Failed to import ColorBuffer %u: no valid memory type in AHB "
                    "memoryTypeBits 0x%x.",
                    handle, ahbProps.memoryTypeBits);
                return false;
            }
            resolvedTypeIndex = *compatibleIndex;
        }
        if (memorySize == 0) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer %u: invalid size 0.", handle);
            return false;
        }
    }
#endif
    const VkMemoryPropertyFlags rawMemoryProperty =
        mDeviceInfo.memProps.memoryTypes[resolvedTypeIndex].propertyFlags;
    const bool hasDeviceLocal = (rawMemoryProperty & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    const bool hasHostVisible =
        !isPlatformAhb && (rawMemoryProperty & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const bool isDepthStencil = (getFormatAspects(vkFormat) &
                                 (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;

    // Prefer OPTIMAL tiling for AHB, depth/stencil, or when DEVICE_LOCAL is set (matching
    // createVkColorBufferLocked() on unified-memory GPUs and Lavapipe where DEVICE_LOCAL types are
    // also HOST_VISIBLE). Fall back to the opposite tiling if the driver does not support the
    // preferred one.
    std::unique_ptr<VkImageCreateInfo> imageCi;
    if (!isPlatformAhb && (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER)) {
        // The exporter reported its exact tiling; the imported image must match the memory
        // layout (VUID-VkMemoryDedicatedAllocateInfo-image-01878), so never fall back.
        const uint64_t modifier = importData->info_3d.modifier;
        if (modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID) {
            GFXSTREAM_ERROR(
                "Failed to import ColorBuffer %u: unsupported modifier 0x%llx (expected "
                "DRM_FORMAT_MOD_LINEAR or DRM_FORMAT_MOD_INVALID).",
                handle, static_cast<unsigned long long>(modifier));
            return false;
        }
        const VkImageTiling requestedTiling =
            modifier == DRM_FORMAT_MOD_LINEAR ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
        imageCi = generateColorBufferVkImageCreateInfoLocked(
            vkFormat, width, height, requestedTiling, 1, /*allowLinearFallback=*/false);
        if (imageCi && imageCi->tiling != requestedTiling) {
            imageCi.reset();
        }
        if (!imageCi && modifier == DRM_FORMAT_MOD_LINEAR) {
            imageCi = generateColorBufferVkImageCreateInfoLocked(
                vkFormat, width, height, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, 1,
                /*allowLinearFallback=*/false);
            if (imageCi && imageCi->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
                imageCi.reset();
            }
        }
    } else {
        const bool preferLinearTiling =
            !isPlatformAhb && !isDepthStencil && hasHostVisible && !hasDeviceLocal;
        imageCi = generateColorBufferVkImageCreateInfoLocked(
            vkFormat, width, height,
            preferLinearTiling ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL, 1);
        if (!imageCi) {
            imageCi = generateColorBufferVkImageCreateInfoLocked(
                vkFormat, width, height,
                preferLinearTiling ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR, 1);
        }
    }
    if (!imageCi) {
        const unsigned long long loggedModifier =
            (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER)
                ? static_cast<unsigned long long>(importData->info_3d.modifier)
                : 0ULL;
        GFXSTREAM_ERROR(
            "Failed to generate VkImageCreateInfo for ColorBuffer %u "
            "(vkFormat=%s, flags=0x%x, modifier=0x%llx).",
            handle, string_VkFormat(vkFormat), importData->flags, loggedModifier);
        return false;
    }

    const bool isLinearTiling =
        !isPlatformAhb && (imageCi->tiling == VK_IMAGE_TILING_LINEAR ||
                           imageCi->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT);
    VkMemoryPropertyFlags cbMemoryProperty = rawMemoryProperty;
    if (!isLinearTiling) {
        // needsShadowImageBindLocked() treats HOST_VISIBLE_BIT on ColorBufferInfo::memoryProperty
        // as indicating a linearly tiled ColorBuffer; clear it when OPTIMAL tiling is chosen.
        cbMemoryProperty &= ~VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    }

    VkEmulation::ColorBufferInfo cbInfo;
    cbInfo.handle = handle;
    cbInfo.width = width;
    cbInfo.height = height;
    cbInfo.format = format;
    cbInfo.internalFormat = internalFormat;
    cbInfo.vulkanMode = VkEmulation::VulkanMode::VulkanOnly;
    cbInfo.glExported = false;
    cbInfo.externalMemoryCompatible = true;
    cbInfo.initialized = true;
    cbInfo.memory.size = memorySize;
    cbInfo.memory.typeIndex = resolvedTypeIndex;
    cbInfo.memory.dedicatedAllocation = isPlatformAhb;
    cbInfo.memory.handleInfo = ExternalHandleInfo{
        .handle = static_cast<ExternalHandleType>(importHandle->os_handle),
        .streamHandleType = importHandle->handle_type,
    };
    cbInfo.memoryProperty = cbMemoryProperty;
    // Preserve the format- and tiling-probed VkImageUsageFlags calculated by
    // generateColorBufferVkImageCreateInfoLocked() rather than unconditionally ORing
    // attachment bits (which would be invalid for YUV, depth/stencil, or linear-fallback images).
    cbInfo.imageCreateInfoShallow = *imageCi;
    cbInfo.imageCreateInfoShallow.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    cbInfo.imageCreateInfoShallow.queueFamilyIndexCount = 0;
    cbInfo.imageCreateInfoShallow.pQueueFamilyIndices = nullptr;
    cbInfo.imageCreateInfoShallow.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    // When STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER requests OPTIMAL tiling
    // (DRM_FORMAT_MOD_INVALID), forbid falling back to linear DRM modifier tiling
    // (VUID-VkMemoryDedicatedAllocateInfo-image-01878). Keep the fallback only when no modifier
    // was specified or when DRM_FORMAT_MOD_LINEAR was explicitly requested (matching
    // createVkColorBufferLocked()'s runtime fallback).
    const bool allowDrmModifierFallback =
        !(importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER) ||
        importData->info_3d.modifier == DRM_FORMAT_MOD_LINEAR;

    // Eagerly create, import, and bind the VkImage/VkImageView for non-AHB external handles when
    // the host device is live so immediate compositor, blit, and guest VkImage import paths see a
    // ready ColorBuffer.
    if (!isPlatformAhb && mDvk && mDevice != VK_NULL_HANDLE &&
        !createAndBindImportedColorBufferImageLocked(handle, importHandle->handle_type, memorySize,
                                                     isLinearTiling && hasHostVisible,
                                                     allowDrmModifierFallback, &cbInfo)) {
        return false;
    }

    mColorBuffers[handle] = cbInfo;
    // Keep mMutex held across notify_all() to prevent ~VkEmulation() from destroying mImportCv
    // while notify_all() is executing.
    mImportCv.notify_all();
    return true;
}

std::optional<ExternalHandleInfo> VkEmulation::dupBufferExtMemoryHandle(uint32_t bufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mBuffers, bufferHandle);
    if (!infoPtr) {
        return std::nullopt;
    }

    auto handleInfo = infoPtr->memory.handleInfo;
    if (!handleInfo) {
        GFXSTREAM_ERROR(
            "Could not dup Buffer external memory handle, no external handle info available");
        return std::nullopt;
    }

    return dupExternalMemory(handleInfo);
}

void* VkEmulation::getBufferHostPointer(uint32_t bufferHandle) {
    if (getExternalMemoryMode() != ExternalMemory::Mode::HostAllocation) {
        GFXSTREAM_ERROR("%s: external memory mode doesn't use host pointers!", __func__);
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mBuffers, bufferHandle);
    if (!infoPtr) {
        // Buffer not found; this is usually OK.
        return nullptr;
    }

    return infoPtr->memory.hostAllocationPtr;
}

#ifdef __APPLE__
MTLResource_id VkEmulation::getBufferMetalMemoryHandle(uint32_t bufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mBuffers, bufferHandle);
    if (!infoPtr) {
        // Buffer not found; this is usually OK.
        return nullptr;
    }

    return infoPtr->memory.externalMetalHandle;
}
#endif

namespace {

// Returns a VkMappedMemoryRange::size (for offset == 0) that satisfies
// VUID-VkMappedMemoryRange-size-01390 / 01389: either a multiple of
// nonCoherentAtomSize or VK_WHOLE_SIZE when aligned size reaches/exceeds the
// memory allocation size.
VkDeviceSize alignMappedMemoryRangeSize(VkDeviceSize size, VkDeviceSize allocationSize,
                                        VkDeviceSize nonCoherentAtomSize) {
    if (size >= allocationSize) {
        return VK_WHOLE_SIZE;
    }
    if (nonCoherentAtomSize <= 1) {
        return size;
    }
    const VkDeviceSize remainder = size % nonCoherentAtomSize;
    if (remainder == 0) {
        return size;
    }
    const VkDeviceSize padding = nonCoherentAtomSize - remainder;
    if (padding >= allocationSize - size) {
        return VK_WHOLE_SIZE;
    }
    return size + padding;
}

}  // namespace

bool VkEmulation::readBufferToBytes(uint32_t bufferHandle, uint64_t offset, uint64_t size,
                                    void* outBytes) {
    auto vk = mDvk;

    std::lock_guard<std::mutex> lock(mMutex);

    auto bufferInfo = gfxstream::base::find(mBuffers, bufferHandle);
    if (!bufferInfo) {
        GFXSTREAM_ERROR("Failed to read from Buffer:%d, not found.", bufferHandle);
        return false;
    }

    if (bufferInfo->buffer == VK_NULL_HANDLE) {
        GFXSTREAM_ERROR("Failed to read from Buffer:%d, VkBuffer is null.", bufferHandle);
        return false;
    }

    if (offset > bufferInfo->size || size > bufferInfo->size - offset) {
        GFXSTREAM_ERROR("Failed to read from Buffer:%d, [offset %" PRIu64 ", size %" PRIu64
                        "] out of range of buffer size %" PRIu64 ".",
                        bufferHandle, offset, size, bufferInfo->size);
        return false;
    }

    // Nothing to transfer. Recording a zero-size copy is not allowed
    // (VUID-VkBufferCopy-size-01988).
    if (size == 0) {
        return true;
    }

    const auto& stagingBufferInfo = mStaging;
    if (size > stagingBufferInfo.mAllocationSize) {
        GFXSTREAM_ERROR("Failed to read from Buffer:%d, staging buffer too small.", bufferHandle);
        return false;
    }

    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vk->vkBeginCommandBuffer(mCommandBuffer, &beginInfo));

    mDebugUtilsHelper.cmdBeginDebugLabel(mCommandBuffer, "readBufferToBytes(Buffer:%d)",
                                         bufferHandle);

    const VkBufferCopy bufferCopy = {
        .srcOffset = offset,
        .dstOffset = 0,
        .size = size,
    };
    vk->vkCmdCopyBuffer(mCommandBuffer, bufferInfo->buffer, stagingBufferInfo.mBuffer, 1,
                        &bufferCopy);

    mDebugUtilsHelper.cmdEndDebugLabel(mCommandBuffer);

    VK_CHECK(vk->vkEndCommandBuffer(mCommandBuffer));

    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &mCommandBuffer,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };

    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueSubmit(mQueue, 1, &submitInfo, mCommandBufferFence));
    }

    VK_CHECK(waitAndResetCommandBufferFenceLocked(__func__, bufferHandle));

    if (!stagingBufferInfo.mIsHostCoherent) {
        // Invalidate host cache lines to ensure the subsequent readback
        // will see the latest writes made by the GPU.
        const VkDeviceSize rangeSize = alignMappedMemoryRangeSize(
            size, stagingBufferInfo.mAllocationSize,
            mDeviceInfo.physdevProps.limits.nonCoherentAtomSize);
        const VkMappedMemoryRange toInvalidate = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .pNext = nullptr,
            .memory = stagingBufferInfo.mMemory,
            .offset = 0,
            .size = rangeSize,
        };

        VK_CHECK(vk->vkInvalidateMappedMemoryRanges(mDevice, 1, &toInvalidate));
    }

    const void* srcPtr = reinterpret_cast<const void*>(
        reinterpret_cast<const char*>(stagingBufferInfo.mMappedPtr));
    void* dstPtr = outBytes;
    void* dstPtrOffset = reinterpret_cast<void*>(reinterpret_cast<char*>(dstPtr) + offset);
    std::memcpy(dstPtrOffset, srcPtr, size);

    return true;
}

bool VkEmulation::updateBufferFromBytes(uint32_t bufferHandle, uint64_t offset, uint64_t size,
                                        const void* bytes) {
    auto vk = mDvk;

    std::lock_guard<std::mutex> lock(mMutex);

    auto bufferInfo = gfxstream::base::find(mBuffers, bufferHandle);
    if (!bufferInfo) {
        GFXSTREAM_ERROR("Failed to update Buffer:%d, not found.", bufferHandle);
        return false;
    }

    if (bufferInfo->buffer == VK_NULL_HANDLE) {
        GFXSTREAM_ERROR("Failed to update Buffer:%d, VkBuffer is null.", bufferHandle);
        return false;
    }

    if (offset > bufferInfo->size || size > bufferInfo->size - offset) {
        GFXSTREAM_ERROR("Failed to update Buffer:%d, [offset %" PRIu64 ", size %" PRIu64
                        "] out of range of buffer size %" PRIu64 ".",
                        bufferHandle, offset, size, bufferInfo->size);
        return false;
    }

    // Nothing to transfer. Recording a zero-size copy is not allowed
    // (VUID-VkBufferCopy-size-01988).
    if (size == 0) {
        return true;
    }

    const auto& stagingBufferInfo = mStaging;
    if (size > stagingBufferInfo.mAllocationSize) {
        GFXSTREAM_ERROR("Failed to update Buffer:%d, staging buffer too small.", bufferHandle);
        return false;
    }

    const void* srcPtr = bytes;
    const void* srcPtrOffset =
        reinterpret_cast<const void*>(reinterpret_cast<const char*>(srcPtr) + offset);
    void* dstPtr = stagingBufferInfo.mMappedPtr;
    std::memcpy(dstPtr, srcPtrOffset, size);

    if (!stagingBufferInfo.mIsHostCoherent) {
        const VkDeviceSize rangeSize = alignMappedMemoryRangeSize(
            size, stagingBufferInfo.mAllocationSize,
            mDeviceInfo.physdevProps.limits.nonCoherentAtomSize);
        const VkMappedMemoryRange toFlush = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .pNext = nullptr,
            .memory = stagingBufferInfo.mMemory,
            .offset = 0,
            .size = rangeSize,
        };
        VK_CHECK(vk->vkFlushMappedMemoryRanges(mDevice, 1, &toFlush));
    }

    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vk->vkBeginCommandBuffer(mCommandBuffer, &beginInfo));

    mDebugUtilsHelper.cmdBeginDebugLabel(mCommandBuffer, "updateBufferFromBytes(Buffer:%d)",
                                         bufferHandle);

    const VkBufferCopy bufferCopy = {
        .srcOffset = 0,
        .dstOffset = offset,
        .size = size,
    };
    vk->vkCmdCopyBuffer(mCommandBuffer, stagingBufferInfo.mBuffer, bufferInfo->buffer, 1,
                        &bufferCopy);

    mDebugUtilsHelper.cmdEndDebugLabel(mCommandBuffer);

    VK_CHECK(vk->vkEndCommandBuffer(mCommandBuffer));

    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &mCommandBuffer,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };

    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueSubmit(mQueue, 1, &submitInfo, mCommandBufferFence));
    }

    VK_CHECK(waitAndResetCommandBufferFenceLocked(__func__, bufferHandle));

    return true;
}

VkExternalMemoryHandleTypeFlags VkEmulation::transformExternalMemoryHandleTypeFlags_tohost(
    VkExternalMemoryHandleTypeFlags bits) {
    VkExternalMemoryHandleTypeFlags res = bits;

    // Drop OPAQUE_FD_BIT if it was set. Host's default external memory bits
    // may set them again below
    if (bits & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT) {
        res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        res |= getDefaultExternalMemoryHandleType();
    }

#ifdef _WIN32
    res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
#endif

    // Replace guest AHardwareBuffer bits with host's default external memory bits
    if (bits & VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID) {
        res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
        res |= getDefaultExternalMemoryHandleType();
    }

    // Replace guest Zircon VMO bits with host's default external memory bits
    if (bits & VK_EXTERNAL_MEMORY_HANDLE_TYPE_ZIRCON_VMO_BIT_FUCHSIA) {
        res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_ZIRCON_VMO_BIT_FUCHSIA;
        res |= getDefaultExternalMemoryHandleType();
    }

    // Replace guest QNX Screen buffer bits with host's default external memory bits
    if (bits & VK_EXTERNAL_MEMORY_HANDLE_TYPE_SCREEN_BUFFER_BIT_QNX) {
        res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_SCREEN_BUFFER_BIT_QNX;
        res |= getDefaultExternalMemoryHandleType();
    }

    // If the host does not support dmabuf, replace guest Linux DMA_BUF bits with
    // the host's default external memory bits,
    if (!mDeviceInfo.supportsDmaBuf && (bits & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)) {
        res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        res |= getDefaultExternalMemoryHandleType();
    }

    return res;
}

VkExternalMemoryHandleTypeFlags VkEmulation::transformExternalMemoryHandleTypeFlags_fromhost(
    VkExternalMemoryHandleTypeFlags hostBits,
    VkExternalMemoryHandleTypeFlags wantedGuestHandleType) {
    VkExternalMemoryHandleTypeFlags res = hostBits;

    VkExternalMemoryHandleTypeFlagBits handleTypeUsed = getDefaultExternalMemoryHandleType();
    if ((res & handleTypeUsed) == handleTypeUsed) {
        res &= ~handleTypeUsed;
        res |= wantedGuestHandleType;
    }

#ifdef _WIN32
    res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    res &= ~VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
#endif

    return res;
}

VkExternalMemoryProperties VkEmulation::transformExternalMemoryProperties_tohost(
    VkExternalMemoryProperties props) {
    VkExternalMemoryProperties res = props;
    res.exportFromImportedHandleTypes =
        transformExternalMemoryHandleTypeFlags_tohost(props.exportFromImportedHandleTypes);
    res.compatibleHandleTypes =
        transformExternalMemoryHandleTypeFlags_tohost(props.compatibleHandleTypes);
    return res;
}

VkExternalMemoryProperties VkEmulation::transformExternalMemoryProperties_fromhost(
    VkExternalMemoryProperties props, VkExternalMemoryHandleTypeFlags wantedGuestHandleType) {
    VkExternalMemoryProperties res = props;
    res.exportFromImportedHandleTypes = transformExternalMemoryHandleTypeFlags_fromhost(
        props.exportFromImportedHandleTypes, wantedGuestHandleType);
    res.compatibleHandleTypes = transformExternalMemoryHandleTypeFlags_fromhost(
        props.compatibleHandleTypes, wantedGuestHandleType);
    return res;
}

void VkEmulation::setColorBufferCurrentLayout(uint32_t colorBufferHandle, VkImageLayout layout) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!infoPtr) {
        GFXSTREAM_ERROR("Invalid ColorBuffer handle %d.", static_cast<int>(colorBufferHandle));
        return;
    }
    infoPtr->currentLayout = layout;
}

VkImageLayout VkEmulation::getColorBufferCurrentLayout(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!infoPtr) {
        GFXSTREAM_ERROR("Invalid ColorBuffer handle %d.", static_cast<int>(colorBufferHandle));
        return VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return infoPtr->currentLayout;
}

bool VkEmulation::needsImageLayoutAdjustment() const { return !mSwapchainEnabled; }

VkImageLayout VkEmulation::adjustImageLayout(VkImageLayout layout) const {
    if (needsImageLayoutAdjustment() && layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
        return VK_IMAGE_LAYOUT_GENERAL;
    } else {
        return layout;
    }
}

VkResult VkEmulation::waitForInternalFence(const VulkanDispatch* vk, VkDevice device, VkFence fence,
                                           const char* callerName, uint32_t resourceHandle) {
    return waitForInternalFence(vk, device, fence, callerName, resourceHandle,
                                kInternalFenceInitialTimeoutNs, kInternalFenceRetryTimeoutNs,
                                kInternalFenceMaxRetries);
}

VkResult VkEmulation::waitForInternalFence(const VulkanDispatch* vk, VkDevice device, VkFence fence,
                                           const char* callerName, uint32_t resourceHandle,
                                           uint64_t initialTimeoutNs, uint64_t retryTimeoutNs,
                                           uint32_t maxRetries) {
    const char* safeCaller = (callerName != nullptr) ? callerName : "VkEmulation";
    uint64_t elapsedMs = initialTimeoutNs / 1000000ULL;
    VkResult waitRes = vk->vkWaitForFences(device, 1, &fence, VK_TRUE, initialTimeoutNs);
    for (uint32_t attempt = 1; waitRes == VK_TIMEOUT && attempt <= maxRetries; ++attempt) {
        GFXSTREAM_WARNING("%s (handle:%u): vkWaitForFences timed out after %" PRIu64
                          " ms (retry %u/%u); retrying...",
                          safeCaller, resourceHandle, elapsedMs, attempt, maxRetries);
        waitRes = vk->vkWaitForFences(device, 1, &fence, VK_TRUE, retryTimeoutNs);
        elapsedMs += retryTimeoutNs / 1000000ULL;
    }
    if (waitRes == VK_TIMEOUT) {
        GFXSTREAM_ERROR(
            "%s (handle:%u): vkWaitForFences timed out after %u retries (total %" PRIu64
            " ms); failing without calling unbounded vkQueueWaitIdle under VkEmulation::mMutex.",
            safeCaller, resourceHandle, maxRetries, elapsedMs);
    } else if (waitRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s (handle:%u): vkWaitForFences failed with %s (%d).", safeCaller,
                        resourceHandle, string_VkResult(waitRes), static_cast<int>(waitRes));
    }
    return waitRes;
}

VkResult VkEmulation::waitAndResetCommandBufferFenceLocked(const char* callerName,
                                                           uint32_t resourceHandle) {
    const VkResult waitRes =
        waitForInternalFence(mDvk, mDevice, mCommandBufferFence, callerName, resourceHandle);
    if (waitRes != VK_SUCCESS) {
        return waitRes;
    }

    const VkResult resetRes = mDvk->vkResetFences(mDevice, 1, &mCommandBufferFence);
    if (resetRes != VK_SUCCESS) {
        GFXSTREAM_ERROR("%s (handle:%u): vkResetFences failed with %s (%d).",
                        callerName ? callerName : "VkEmulation", resourceHandle,
                        string_VkResult(resetRes), static_cast<int>(resetRes));
    }
    return resetRes;
}

// Allocate a ready to use VkCommandBuffer for queue transfer. The caller needs
// to signal the returned VkFence when the VkCommandBuffer completes.
std::tuple<VkCommandBuffer, VkFence> VkEmulation::allocateQueueTransferCommandBufferLocked() {
    auto vk = mDvk;
    // Check if a command buffer in the pool is ready to use. If the associated
    // VkFence is ready, vkGetFenceStatus will return VK_SUCCESS, and the
    // associated command buffer should be ready to use, so we return that
    // command buffer with the associated VkFence. If the associated VkFence is
    // not ready, vkGetFenceStatus will return VK_NOT_READY, we will continue to
    // search and test the next command buffer. If the VkFence is in an error
    // state, vkGetFenceStatus will return with other VkResult variants, we will
    // abort.
    for (auto& [commandBuffer, fence] : mTransferQueueCommandBufferPool) {
        auto res = vk->vkGetFenceStatus(mDevice, fence);
        if (res == VK_SUCCESS) {
            VK_CHECK(vk->vkResetFences(mDevice, 1, &fence));
            VK_CHECK(vk->vkResetCommandBuffer(commandBuffer,
                                              VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT));
            return std::make_tuple(commandBuffer, fence);
        }
        if (res == VK_NOT_READY) {
            continue;
        }
        // We either have a device lost, or an invalid fence state. For the device lost case,
        // VK_CHECK will ensure we capture the relevant streams.
        VK_CHECK(res);
    }
    VkCommandBuffer commandBuffer;
    VkCommandBufferAllocateInfo allocateInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .pNext = nullptr,
        .commandPool = mCommandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VK_CHECK(vk->vkAllocateCommandBuffers(mDevice, &allocateInfo, &commandBuffer));

    VkFence fence;
    VkFenceCreateInfo fenceCi = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    };
    VK_CHECK(vk->vkCreateFence(mDevice, &fenceCi, nullptr, &fence));

    const int cbIndex = static_cast<int>(mTransferQueueCommandBufferPool.size());
    mTransferQueueCommandBufferPool.emplace_back(commandBuffer, fence);

    mDebugUtilsHelper.addDebugLabel(commandBuffer, "QueueTransferCommandBuffer:CB%d", cbIndex);
    mDebugUtilsHelper.addDebugLabel(fence, "QueueTransferCommandBuffer:Fence%d", cbIndex);

    GFXSTREAM_DEBUG(
        "Create a new command buffer for queue transfer for a total of %d "
        "transfer command buffers",
        (cbIndex + 1));

    return std::make_tuple(commandBuffer, fence);
}

void VkEmulation::releaseColorBufferForGuestUse(uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto infoPtr = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!infoPtr) {
        GFXSTREAM_ERROR("Failed to find ColorBuffer handle %d.",
                        static_cast<int>(colorBufferHandle));
        return;
    }

    const VkImageAspectFlags aspectMask = getFormatAspects(infoPtr->imageCreateInfoShallow.format);
    const bool isDepthStencil =
        (aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
    const auto kGuestUseDefaultImageLayout =
        isDepthStencil ? VK_IMAGE_LAYOUT_GENERAL
                       : adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    if (infoPtr->image == VK_NULL_HANDLE) {
        infoPtr->currentLayout = kGuestUseDefaultImageLayout;
        infoPtr->currentQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        return;
    }

    std::optional<VkImageMemoryBarrier> layoutTransitionBarrier;
    if (infoPtr->currentLayout != kGuestUseDefaultImageLayout) {
        layoutTransitionBarrier = VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = infoPtr->currentLayout,
            .newLayout = kGuestUseDefaultImageLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = infoPtr->image,
            .subresourceRange = {
                .aspectMask = aspectMask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        infoPtr->currentLayout = kGuestUseDefaultImageLayout;
    }

    std::optional<VkImageMemoryBarrier> queueTransferBarrier;
    if (infoPtr->currentQueueFamilyIndex != VK_QUEUE_FAMILY_EXTERNAL) {
        queueTransferBarrier = VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = infoPtr->currentLayout,
            .newLayout = infoPtr->currentLayout,
            .srcQueueFamilyIndex = infoPtr->currentQueueFamilyIndex,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
            .image = infoPtr->image,
            .subresourceRange = {
                .aspectMask = aspectMask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        infoPtr->currentQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    }

    if (!layoutTransitionBarrier && !queueTransferBarrier) {
        return;
    }

    auto vk = mDvk;
    auto [commandBuffer, fence] = allocateQueueTransferCommandBufferLocked();

    VK_CHECK(vk->vkResetCommandBuffer(commandBuffer, 0));

    const VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    VK_CHECK(vk->vkBeginCommandBuffer(commandBuffer, &beginInfo));

    mDebugUtilsHelper.cmdBeginDebugLabel(
        commandBuffer, "releaseColorBufferForGuestUse(ColorBuffer:%d)", colorBufferHandle);

    if (layoutTransitionBarrier) {
        vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &layoutTransitionBarrier.value());
    }
    if (queueTransferBarrier) {
        vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                 &queueTransferBarrier.value());
    }

    mDebugUtilsHelper.cmdEndDebugLabel(commandBuffer);

    VK_CHECK(vk->vkEndCommandBuffer(commandBuffer));

    const VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &commandBuffer,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    {
        gfxstream::base::AutoLock queueLock(*mQueueLock);
        VK_CHECK(vk->vkQueueSubmit(mQueue, 1, &submitInfo, fence));
    }

    VK_CHECK(waitForInternalFence(vk, mDevice, fence, __func__, colorBufferHandle));
}

std::unique_ptr<ColorBufferVkImageInfo> VkEmulation::prepareColorBufferForComposition(
    uint32_t colorBufferHandle, bool colorBufferIsTarget) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Invalid ColorBuffer handle %d.", static_cast<int>(colorBufferHandle));
        return nullptr;
    }

    if (colorBufferInfo->image == VK_NULL_HANDLE || colorBufferInfo->imageView == VK_NULL_HANDLE) {
        GFXSTREAM_ERROR("ColorBuffer %d has no VkImage or VkImageView.",
                        static_cast<int>(colorBufferHandle));
        return nullptr;
    }

    auto compositorInfo = std::make_unique<ColorBufferVkImageInfo>();
    compositorInfo->id = colorBufferInfo->handle;
    compositorInfo->width = colorBufferInfo->imageCreateInfoShallow.extent.width;
    compositorInfo->height = colorBufferInfo->imageCreateInfoShallow.extent.height;
    compositorInfo->image = colorBufferInfo->image;
    compositorInfo->imageView = colorBufferInfo->imageView;
    compositorInfo->imageCreateInfoShallow = colorBufferInfo->imageCreateInfoShallow;
    compositorInfo->imageFormat = colorBufferInfo->format;
    // A composition source is only read. Do not transition it from VK_IMAGE_LAYOUT_UNDEFINED, which
    // allows the driver to discard what the guest rendered (see readColorBufferToBytesLocked()).
    // The layout is unknown if the guest rendered to the ColorBuffer through its own VkImage and the
    // host has not used it yet, for example with GuestVulkanOnly, where on_vkQueueSubmit() does not
    // write back the layouts of the guest's barriers. Assume the default guest layout in that case,
    // as readColorBufferPixelsScaledGpu() does.
    if (!colorBufferIsTarget && colorBufferInfo->currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        colorBufferInfo->currentLayout = adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    compositorInfo->preBorrowLayout = colorBufferInfo->currentLayout;
    compositorInfo->preBorrowQueueFamilyIndex = colorBufferInfo->currentQueueFamilyIndex;
    if (colorBufferIsTarget && mDisplayVk && mDisplayVk->hasBoundSurface()) {
        // Instruct the compositor to perform the layout transition after use so
        // that it is ready to be blitted to the display.
        compositorInfo->postBorrowQueueFamilyIndex = mQueueFamilyIndex;
        compositorInfo->postBorrowLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    } else {
        // Instruct the compositor to perform the queue transfer release after use
        // so that the color buffer can be acquired by the guest.
        compositorInfo->postBorrowQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        compositorInfo->postBorrowLayout = colorBufferInfo->currentLayout;

        if (compositorInfo->postBorrowLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
            compositorInfo->postBorrowLayout = adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }
    }

    colorBufferInfo->currentLayout = compositorInfo->postBorrowLayout;
    colorBufferInfo->currentQueueFamilyIndex = compositorInfo->postBorrowQueueFamilyIndex;

    return compositorInfo;
}

std::unique_ptr<ColorBufferVkImageInfo> VkEmulation::prepareColorBufferForDisplay(
    uint32_t colorBufferHandle) {
    std::lock_guard<std::mutex> lock(mMutex);

    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Invalid ColorBuffer handle %d.", static_cast<int>(colorBufferHandle));
        return nullptr;
    }

    if (colorBufferInfo->image == VK_NULL_HANDLE || colorBufferInfo->imageView == VK_NULL_HANDLE) {
        GFXSTREAM_ERROR("ColorBuffer %d has no VkImage or VkImageView.",
                        static_cast<int>(colorBufferHandle));
        return nullptr;
    }

    auto compositorInfo = std::make_unique<ColorBufferVkImageInfo>();
    compositorInfo->id = colorBufferInfo->handle;
    compositorInfo->width = colorBufferInfo->imageCreateInfoShallow.extent.width;
    compositorInfo->height = colorBufferInfo->imageCreateInfoShallow.extent.height;
    compositorInfo->image = colorBufferInfo->image;
    compositorInfo->imageView = colorBufferInfo->imageView;
    compositorInfo->imageCreateInfoShallow = colorBufferInfo->imageCreateInfoShallow;
    compositorInfo->imageFormat = colorBufferInfo->format;
    // The displayed ColorBuffer is only read as well, see prepareColorBufferForComposition().
    if (colorBufferInfo->currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        colorBufferInfo->currentLayout = adjustImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    compositorInfo->preBorrowLayout = colorBufferInfo->currentLayout;
    compositorInfo->preBorrowQueueFamilyIndex = colorBufferInfo->currentQueueFamilyIndex;

    // Instruct the display to perform the queue transfer release after use so
    // that the color buffer can be acquired by the guest.
    compositorInfo->postBorrowQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    const VkImageAspectFlags aspects =
        getFormatAspects(colorBufferInfo->imageCreateInfoShallow.format);
    const VkImageLayout targetLayout =
        (aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            ? VK_IMAGE_LAYOUT_GENERAL
            : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    compositorInfo->postBorrowLayout = adjustImageLayout(targetLayout);

    colorBufferInfo->currentLayout = compositorInfo->postBorrowLayout;
    colorBufferInfo->currentQueueFamilyIndex = compositorInfo->postBorrowQueueFamilyIndex;

    return compositorInfo;
}

void VkEmulation::updateColorBufferLayoutAndQueue(uint32_t colorBufferHandle, VkImageLayout layout,
                                                  uint32_t queueFamilyIndex) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto colorBufferInfo = gfxstream::base::find(mColorBuffers, colorBufferHandle);
    if (!colorBufferInfo) {
        GFXSTREAM_ERROR("Invalid ColorBuffer handle %d.", static_cast<int>(colorBufferHandle));
        return;
    }
    colorBufferInfo->currentLayout = layout;
    colorBufferInfo->currentQueueFamilyIndex = queueFamilyIndex;
}

std::optional<RepresentativeColorBufferMemoryTypeInfo>
VkEmulation::findRepresentativeColorBufferMemoryTypeIndexLocked() {
    constexpr const uint32_t kArbitraryWidth = 64;
    constexpr const uint32_t kArbitraryHeight = 64;
    constexpr const uint32_t kArbitraryMipLevels = 1;
    constexpr const uint32_t kArbitraryHandle = std::numeric_limits<uint32_t>::max();
    if (!createVkColorBufferLocked(kArbitraryWidth, kArbitraryHeight,
                                   GfxstreamFormat::R8G8B8A8_UNORM,
                                   kArbitraryHandle, true, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                   kArbitraryMipLevels)) {
        GFXSTREAM_ERROR("Failed to setup memory type index test ColorBuffer.");
        return std::nullopt;
    }

    uint32_t hostMemoryTypeIndex = 0;
    if (!getColorBufferAllocationInfoLocked(kArbitraryHandle, nullptr, &hostMemoryTypeIndex,
                                            nullptr, nullptr)) {
        GFXSTREAM_ERROR("Failed to lookup memory type index test ColorBuffer.");
        return std::nullopt;
    }

    if (!teardownVkColorBufferLocked(kArbitraryHandle)) {
        GFXSTREAM_ERROR("Failed to clean up memory type index test ColorBuffer.");
        return std::nullopt;
    }

    EmulatedPhysicalDeviceMemoryProperties helper(mDeviceInfo.memProps, hostMemoryTypeIndex,
                                                  mFeatures);
    uint32_t guestMemoryTypeIndex = helper.getGuestColorBufferMemoryTypeIndex();

    return RepresentativeColorBufferMemoryTypeInfo{
        .hostMemoryTypeIndex = hostMemoryTypeIndex,
        .guestMemoryTypeIndex = guestMemoryTypeIndex,
    };
}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
