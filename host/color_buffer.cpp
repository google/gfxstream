// Copyright 2022 The Android Open Source Project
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

#include "color_buffer.h"

#if GFXSTREAM_ENABLE_HOST_GLES
#include "host/gl/emulation_gl.h"
#endif
#include <cinttypes>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

#include "frame_buffer.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/host/guest_operations.h"
#include "vulkan/color_buffer_vk.h"
#include "vulkan/vk_common_operations.h"

namespace gfxstream {
namespace host {
namespace {

#if GFXSTREAM_ENABLE_HOST_GLES
using gl::ColorBufferGl;
#endif
using vk::ColorBufferVk;

// ColorBufferVk natively supports YUV images while ColorBufferGl emulates YUV
// with an RGBA texture + conversions. ColorBufferVk also promotes 3-bpp
// R8G8B8_UNORM to 4-bpp R8G8B8A8_UNORM while ColorBufferGl allocates 3-bpp
// GL_RGB8. Neither layout can be shared directly via glTexStorageMem2DEXT().
bool shouldAttemptExternalMemorySharing(GfxstreamFormat format) {
    return !gfxstream::host::IsYuvFormat(format) && format != GfxstreamFormat::R8G8B8_UNORM;
}

// Converts 4-bpp RGBA bytes (promoted by VkEmulation for R8G8B8_UNORM, or uploaded by legacy
// API 33-35 ranchu gralloc RGBX_8888 callers) to tightly packed 3-bpp RGB bytes.
bool maybeConvertVkRgbaToGlRgb(GfxstreamFormat format, uint32_t width, uint32_t height,
                               const void* srcBytes, size_t srcSize, std::vector<uint8_t>* outRgb) {
    if (format != GfxstreamFormat::R8G8B8_UNORM) {
        return false;
    }
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (srcSize != pixelCount * 4) {
        return false;
    }
    outRgb->resize(pixelCount * 3);
    const auto* src = static_cast<const uint8_t*>(srcBytes);
    uint8_t* dst = outRgb->data();
    for (size_t i = 0; i < pixelCount; ++i) {
        dst[i * 3 + 0] = src[i * 4 + 0];
        dst[i * 3 + 1] = src[i * 4 + 1];
        dst[i * 3 + 2] = src[i * 4 + 2];
    }
    return true;
}

struct YuvLayout {
    uint32_t planeCount = 0;  // 2 (semi-planar) or 3 (planar)
    size_t cHeight = 0;       // height / 2 for 4:2:0, height for 4:2:2 (P210)
    size_t yRowBytes = 0;
    size_t cRowBytes = 0;
    size_t yStrideBytes = 0;
    size_t cStrideBytes = 0;
    size_t yOffset = 0;
    size_t c1Offset = 0;
    size_t c2Offset = 0;  // unused when planeCount == 2
    size_t totalBytes = 0;
};

// Computes caller/GL (YUVConverter::getYUVOffsets / packed semi-planar) and Vulkan
// (getFormatTransferInfo) byte layouts for YUV formats (3-plane YV12/YV21 and 2-plane
// NV12/NV21/P010/P210). Returns true iff the caller/GL and Vulkan row strides differ and
// repacking is required (YV12 under goldfish gralloc, YV21 under minigbm, or odd-width
// NV12/NV21/P010/P210 where Vulkan aligns width to 2 pixels).
// Note: Vulkan VkSamplerYcbcrConversion already applies B<->R chroma swizzling for VU formats
// (YV12, NV21, P010) via vk_utils.cpp, so plane/chroma ordering matches YUVConverter and is
// preserved.
bool getYuvLayouts(GfxstreamFormat format, uint32_t width, uint32_t height, YuvLayout* glLayout,
                   YuvLayout* vkLayout) {
    auto alignUp = [](size_t value, size_t alignment) -> size_t {
        return ((value + alignment - 1) / alignment) * alignment;
    };

    if (format == GfxstreamFormat::YV12 || format == GfxstreamFormat::YV21) {
        const size_t cHeight = static_cast<size_t>(height) / 2;
        const bool isMinigbm = (get_gfxstream_guest_android_gralloc() == MINIGBM);
        const size_t yRowBytes = width;
        const size_t cRowBytes = static_cast<size_t>(width) / 2;

        size_t glYStride = width;
        size_t glCStride = cRowBytes;
        if (format == GfxstreamFormat::YV12) {
            glYStride = alignUp(width, isMinigbm ? 32 : 16);
            glCStride = alignUp(glYStride / 2, 16);
        }
        const size_t glYSize = glYStride * height;
        const size_t glCSize = glCStride * cHeight;
        *glLayout = {
            .planeCount = 3,
            .cHeight = cHeight,
            .yRowBytes = yRowBytes,
            .cRowBytes = cRowBytes,
            .yStrideBytes = glYStride,
            .cStrideBytes = glCStride,
            .yOffset = 0,
            .c1Offset = glYSize,
            .c2Offset = glYSize + glCSize,
            .totalBytes = glYSize + 2 * glCSize,
        };

        const size_t vkYStride = isMinigbm ? alignUp(width, 32) : width;
        const size_t vkCStride = vkYStride / 2;
        const size_t vkYSize = vkYStride * height;
        const size_t vkCSize = vkCStride * cHeight;
        *vkLayout = {
            .planeCount = 3,
            .cHeight = cHeight,
            .yRowBytes = yRowBytes,
            .cRowBytes = cRowBytes,
            .yStrideBytes = vkYStride,
            .cStrideBytes = vkCStride,
            .yOffset = 0,
            .c1Offset = vkYSize,
            .c2Offset = vkYSize + vkCSize,
            .totalBytes = vkYSize + 2 * vkCSize,
        };
        return glYStride != vkYStride || glCStride != vkCStride;
    }

    if (format == GfxstreamFormat::NV12 || format == GfxstreamFormat::NV21 ||
        format == GfxstreamFormat::P010 || format == GfxstreamFormat::P210) {
        const size_t cHeight =
            (format == GfxstreamFormat::P210) ? height : (static_cast<size_t>(height) / 2);
        const size_t yBpp =
            (format == GfxstreamFormat::P010 || format == GfxstreamFormat::P210) ? 2 : 1;
        const size_t uvPairBytes = yBpp * 2;
        const size_t yRowBytes = static_cast<size_t>(width) * yBpp;
        const size_t cRowBytes = (static_cast<size_t>(width) / 2) * uvPairBytes;

        const size_t glYStride = yRowBytes;
        const size_t glCStride = cRowBytes;
        const size_t glYSize = glYStride * height;
        const size_t glCSize = glCStride * cHeight;
        *glLayout = {
            .planeCount = 2,
            .cHeight = cHeight,
            .yRowBytes = yRowBytes,
            .cRowBytes = cRowBytes,
            .yStrideBytes = glYStride,
            .cStrideBytes = glCStride,
            .yOffset = 0,
            .c1Offset = glYSize,
            .c2Offset = 0,
            .totalBytes = glYSize + glCSize,
        };

        const size_t vkAlignedW = alignUp(width, 2);
        const size_t vkYStride = vkAlignedW * yBpp;
        const size_t vkCStride = (vkAlignedW / 2) * uvPairBytes;
        const size_t vkYSize = vkYStride * height;
        const size_t vkCSize = vkCStride * cHeight;
        *vkLayout = {
            .planeCount = 2,
            .cHeight = cHeight,
            .yRowBytes = yRowBytes,
            .cRowBytes = cRowBytes,
            .yStrideBytes = vkYStride,
            .cStrideBytes = vkCStride,
            .yOffset = 0,
            .c1Offset = vkYSize,
            .c2Offset = 0,
            .totalBytes = vkYSize + vkCSize,
        };
        return glYStride != vkYStride || glCStride != vkCStride;
    }

    return false;
}

bool repackYuv(uint32_t height, const YuvLayout& srcLayout, const void* srcBytes, size_t srcSize,
               const YuvLayout& dstLayout, std::vector<uint8_t>* outDst) {
    if (srcLayout.planeCount != dstLayout.planeCount ||
        (srcLayout.planeCount != 2 && srcLayout.planeCount != 3) ||
        srcLayout.cHeight != dstLayout.cHeight || srcSize < srcLayout.totalBytes ||
        srcLayout.yRowBytes > srcLayout.yStrideBytes ||
        srcLayout.yRowBytes > dstLayout.yStrideBytes ||
        srcLayout.cRowBytes > srcLayout.cStrideBytes ||
        srcLayout.cRowBytes > dstLayout.cStrideBytes) {
        return false;
    }
    const auto* src = static_cast<const uint8_t*>(srcBytes);
    outDst->assign(dstLayout.totalBytes, 0);
    uint8_t* dst = outDst->data();

    for (size_t row = 0; row < height; ++row) {
        std::memcpy(dst + dstLayout.yOffset + row * dstLayout.yStrideBytes,
                    src + srcLayout.yOffset + row * srcLayout.yStrideBytes, srcLayout.yRowBytes);
    }
    for (size_t row = 0; row < srcLayout.cHeight; ++row) {
        std::memcpy(dst + dstLayout.c1Offset + row * dstLayout.cStrideBytes,
                    src + srcLayout.c1Offset + row * srcLayout.cStrideBytes, srcLayout.cRowBytes);
        if (srcLayout.planeCount == 3) {
            std::memcpy(dst + dstLayout.c2Offset + row * dstLayout.cStrideBytes,
                        src + srcLayout.c2Offset + row * srcLayout.cStrideBytes,
                        srcLayout.cRowBytes);
        }
    }
    return true;
}

#if GFXSTREAM_ENABLE_HOST_GLES
// YUVConverter::getYUVOffsets() only implements NV12, YV12, YV21, and P010; NV21 and P210 hit
// GFXSTREAM_FATAL in ColorBufferGl::getRequiredDataSize()/replaceContents()/readContents() and
// subUpdate(). Depth/stencil formats cannot be read back via GLES glReadPixels (bindFbo attaches
// to GL_COLOR_ATTACHMENT0 and GLES disallows depth/stencil glReadPixels) and D32_FLOAT_S8_UINT
// uses a different byte layout between Vulkan (5 bpp packed) and GL (8 bpp). Keep
// EmulationGl::isFormatSupported() unchanged so VirtioGpuFrontend::fillCaps() continues
// advertising these formats for Vulkan-backed resources.
bool supportsColorBufferGlByteSync(GfxstreamFormat format) {
    switch (format) {
        case GfxstreamFormat::NV21:
        case GfxstreamFormat::P210:
        case GfxstreamFormat::D16_UNORM:
        case GfxstreamFormat::D24_UNORM:
        case GfxstreamFormat::D24_UNORM_S8_UINT:
        case GfxstreamFormat::D32_FLOAT:
        case GfxstreamFormat::D32_FLOAT_S8_UINT:
        case GfxstreamFormat::S8_UINT:
            return false;
        default:
            return true;
    }
}

enum class LayoutConvertStatus {
    NotNeeded,
    Converted,
    Error,
};

LayoutConvertStatus maybeConvertVkToGlBytes(GfxstreamFormat format, uint32_t width, uint32_t height,
                                            const void* srcBytes, size_t srcSize,
                                            std::vector<uint8_t>* outGlBytes,
                                            size_t* outExpectedBytes) {
    *outExpectedBytes = 0;
    if (maybeConvertVkRgbaToGlRgb(format, width, height, srcBytes, srcSize, outGlBytes)) {
        return LayoutConvertStatus::Converted;
    }
    YuvLayout glLayout{};
    YuvLayout vkLayout{};
    if (getYuvLayouts(format, width, height, &glLayout, &vkLayout)) {
        *outExpectedBytes = vkLayout.totalBytes;
        return repackYuv(height, vkLayout, srcBytes, srcSize, glLayout, outGlBytes)
                   ? LayoutConvertStatus::Converted
                   : LayoutConvertStatus::Error;
    }
    return LayoutConvertStatus::NotNeeded;
}
#endif

GfxstreamFormat GfxstreamFormatFromUint32(uint32_t value) {
    if (!IsValidGfxstreamFormat(value)) {
        GFXSTREAM_ERROR("Unsupported gfxstream format: %u", value);
        return GfxstreamFormat::UNKNOWN;
    }
    return static_cast<GfxstreamFormat>(value);
}

uint32_t GfxstreamFormatToUint32(GfxstreamFormat format) {
    return static_cast<uint32_t>(format);
}

}  // namespace

class ColorBuffer::Impl : public LazySnapshotObj<ColorBuffer::Impl> {
   public:
    static std::unique_ptr<Impl> create(gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk,
                                        uint32_t width, uint32_t height, GfxstreamFormat format,
                                        HandleType handle, gfxstream::Stream* stream = nullptr,
                                        bool linear = false);

    static std::unique_ptr<Impl> import(gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk,
                                        HandleType handle,
                                        const struct stream_renderer_handle* importHandle,
                                        const struct stream_renderer_import_data* importData);

    static std::unique_ptr<Impl> onLoad(gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk,
                                        gfxstream::Stream* stream);

    bool onSave(gfxstream::Stream* stream);
    void restore();

    HandleType getHndl() const { return mHandle; }
    uint32_t getWidth() const { return mWidth; }
    uint32_t getHeight() const { return mHeight; }
    GfxstreamFormat getFormat() const { return mFormat; }

    bool readToBytes(int x, int y, int width, int height, GfxstreamFormat pixelsFormat,
                     void* outPixels, uint64_t outPixelsSize);
    void readToBytesScaled(int pixelsWidth, int pixelsHeight, int pixelsRotation, Rect rect,
                           GfxstreamFormat pixelsFormat, void* outPixels,
                           const std::optional<std::array<float, 16>>& colorTransform);
    bool readYuvToBytes(int x, int y, int width, int height, void* outPixels,
                        uint32_t outPixelsSize);

    bool updateFromBytes(int x, int y, int width, int height, GfxstreamFormat pixelsFormat,
                         const void* pixels, std::optional<size_t> pixelsSize,
                         void* metadata = nullptr);
    bool updateGlFromBytes(const void* bytes, std::size_t bytesSize);

    void markGlDirty();
    bool flushFromGl();
    bool flushFromVk();
    bool flushFromVkBytes(const void* bytes, size_t bytesSize);
    bool invalidateForGl();
    bool invalidateForVk();
    bool invalidateForBackend(Backend backend);
    bool flushFromBackend(Backend backend);
    bool importHandle(void* handle, bool preserveContent);

    std::optional<BlobDescriptorInfo> exportBlob();

    gl::ColorBufferGl* getColorBufferGl() const {
#if GFXSTREAM_ENABLE_HOST_GLES
        return mColorBufferGl.get();
#else
        return nullptr;
#endif
    }

    vk::ColorBufferVk* getColorBufferVk() const { return mColorBufferVk.get(); }

   private:
    Impl(HandleType, uint32_t width, uint32_t height, GfxstreamFormat format);

    bool isCrossProcessSharedLocked() const { return mImportedFromVk || mExportedCrossProcess; }
    bool readYuvFromVk(int x, int y, int width, int height, void* outPixels,
                       uint64_t outPixelsSize);
    bool flushFromGlLocked();
    bool flushFromVkLocked();
    bool flushFromVkBytesLocked(const void* bytes, size_t bytesSize);
    bool invalidateForVkLocked();

    const HandleType mHandle;
    const uint32_t mWidth;
    const uint32_t mHeight;
    const GfxstreamFormat mFormat;

#if GFXSTREAM_ENABLE_HOST_GLES
    // If GL emulation is enabled.
    std::unique_ptr<ColorBufferGl> mColorBufferGl;
#endif

    // If Vk emulation is enabled.
    std::unique_ptr<ColorBufferVk> mColorBufferVk;

    // Protects mGlTexDirty and cross-backend GL/VK synchronization against
    // concurrent PostWorker and render/RPC thread access.
    std::mutex mSyncMutex;
    bool mGlAndVkAreSharingExternalMemory = false;
    bool mGlTexDirty = false;
    bool mImportedFromVk = false;
    bool mExportedCrossProcess = false;
    bool mHasVkImageBacking = true;

    static constexpr uint32_t kSnapshotMagicNumber = 0xCAFEFACE;
};

ColorBuffer::Impl::Impl(HandleType handle, uint32_t width, uint32_t height, GfxstreamFormat format)
    : mHandle(handle), mWidth(width), mHeight(height), mFormat(format) {}

/*static*/
std::unique_ptr<ColorBuffer::Impl> ColorBuffer::Impl::create(
    gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk, uint32_t width, uint32_t height,
    GfxstreamFormat format, HandleType handle, gfxstream::Stream* stream, bool linear) {
    if (format == GfxstreamFormat::UNKNOWN) {
        GFXSTREAM_ERROR("Invalid format for color buffer %u, with size %ux%u", handle, width,
                        height);
        return nullptr;
    }
    std::unique_ptr<Impl> colorBuffer(new Impl(handle, width, height, format));

    if (stream) {
        // When vk snapshot enabled, mNeedRestore will be touched and set to false immediately.
        colorBuffer->mNeedRestore = true;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (emulationGl) {
        if (stream) {
            colorBuffer->mColorBufferGl = emulationGl->loadColorBuffer(stream);
        } else {
            colorBuffer->mColorBufferGl =
                emulationGl->createColorBuffer(width, height, format, handle);
        }
        if (!colorBuffer->mColorBufferGl) {
            GFXSTREAM_ERROR("Failed to initialize ColorBufferGl.");
            return nullptr;
        }
    }
#endif

    if (emulationVk) {
#if GFXSTREAM_ENABLE_HOST_GLES
        const bool vulkanOnly = colorBuffer->mColorBufferGl == nullptr;
#else
        const bool vulkanOnly = true;
#endif
        const uint32_t memoryProperty = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            (linear ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : 0);
        const uint32_t mipLevels = 1;
        colorBuffer->mColorBufferVk = vk::ColorBufferVk::create(
            *emulationVk, handle, width, height, format, vulkanOnly, memoryProperty, mipLevels);
        if (!colorBuffer->mColorBufferVk) {
            if (emulationGl) {
                // Historically, ColorBufferVk setup was deferred until the first actual Vulkan
                // usage. This allowed ColorBufferVk setup failures to be unintentionally avoided.
            } else {
                GFXSTREAM_ERROR("Failed to initialize ColorBufferVk.");
                return nullptr;
            }
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (colorBuffer->mColorBufferGl && colorBuffer->mColorBufferVk &&
        format == GfxstreamFormat::R8G8B8_UNORM) {
        // Prevent ColorBufferGl::subUpdate() from reformatting the GL texture away from
        // R8G8B8_UNORM while ColorBufferVk owns the canonical 3-bpp format.
        colorBuffer->mColorBufferGl->disableFormatCheck();
    }

    bool vkSnapshotEnabled = emulationVk && emulationVk->getFeatures().VulkanSnapshots.enabled();

    if ((!stream || vkSnapshotEnabled) && colorBuffer->mColorBufferGl &&
        colorBuffer->mColorBufferVk && shouldAttemptExternalMemorySharing(format)) {
        colorBuffer->touch();
        auto memoryExport = emulationVk->exportColorBufferMemory(handle);
        if (memoryExport) {
            if (colorBuffer->mColorBufferGl->importMemory(
                    memoryExport->handleInfo.toManagedDescriptor(), memoryExport->size,
                    memoryExport->dedicatedAllocation, memoryExport->linearTiling)) {
                colorBuffer->mGlAndVkAreSharingExternalMemory = true;
                emulationVk->setColorBufferGlExported(handle, true);
            } else {
                GFXSTREAM_ERROR("Failed to import memory to ColorBufferGl:%d", handle);
            }
        }
    }
#endif

    if (colorBuffer->mColorBufferVk && stream) {
        auto behavior = colorBuffer->mGlAndVkAreSharingExternalMemory
                            ? vk::LoadImageBehavior::SkipImageContent
                            : vk::LoadImageBehavior::LoadImageContent;
        if (!colorBuffer->mColorBufferVk->onLoad(stream, behavior)) {
            GFXSTREAM_ERROR("ColorBufferVk could not be loaded");
            return nullptr;
        }
    }

    return colorBuffer;
}

/*static*/
std::unique_ptr<ColorBuffer::Impl> ColorBuffer::Impl::import(
    gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk, HandleType handle,
    const struct stream_renderer_handle* importHandle,
    const struct stream_renderer_import_data* importData) {
    if (!emulationVk) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer:%u: VkEmulation not available.", handle);
        return nullptr;
    }
    if (!importHandle || !importData) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer:%u: missing import data.", handle);
        return nullptr;
    }

    std::optional<GfxstreamFormat> formatOpt;
    if (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
        formatOpt = GetGfxstreamFormatFromVirglFormat(importData->virgl_format);
    } else {
        formatOpt = GetGfxstreamFormatFromDrmFormat(importData->info_3d.drm_fourcc);
    }
    if (!formatOpt) {
        if (importData->flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
            GFXSTREAM_ERROR("Failed to import ColorBuffer:%u: unsupported virgl_format %u.", handle,
                            importData->virgl_format);
        } else {
            GFXSTREAM_ERROR("Failed to import ColorBuffer:%u: unsupported drm_fourcc 0x%x.", handle,
                            importData->info_3d.drm_fourcc);
        }
        return nullptr;
    }
    const GfxstreamFormat format = *formatOpt;

    auto colorBufferVk = vk::ColorBufferVk::import(*emulationVk, handle, importHandle, importData);
    if (!colorBufferVk) {
        GFXSTREAM_ERROR("Failed to import ColorBufferVk:%u.", handle);
        return nullptr;
    }

    const uint32_t width = importData->info_3d.width ? importData->info_3d.width : 1;
    const uint32_t height = importData->info_3d.height ? importData->info_3d.height : 1;

    std::unique_ptr<Impl> colorBuffer(new Impl(handle, width, height, format));
    colorBuffer->mColorBufferVk = std::move(colorBufferVk);
    // Platform AHB imports leave cbInfo.image == VK_NULL_HANDLE in VkEmulation::importColorBuffer()
    // so they cannot sync pixels via mColorBufferVk byte readback/updates.
    const bool hasVkImageBacking = (importHandle->handle_type != STREAM_HANDLE_TYPE_PLATFORM_AHB);
    colorBuffer->mHasVkImageBacking = hasVkImageBacking;
    colorBuffer->mImportedFromVk = hasVkImageBacking;

#if GFXSTREAM_ENABLE_HOST_GLES
    // Imported ColorBuffers may intentionally omit a GL backing (AHB, formats without GL byte
    // sync, or GL creation failure). Snapshotting imported resources with EmulationGl enabled is
    // not supported because onSave() skips the GL record while create(stream) always loads one;
    // callers such as VulkanProcessIsolation disable snapshots.
    if (hasVkImageBacking && emulationGl && emulationGl->isFormatSupported(format) &&
        supportsColorBufferGlByteSync(format)) {
        colorBuffer->mColorBufferGl = emulationGl->createColorBuffer(width, height, format, handle);
        if (!colorBuffer->mColorBufferGl) {
            GFXSTREAM_WARNING(
                "ColorBuffer::import(%u): failed to initialize ColorBufferGl; using Vulkan-only "
                "backing.",
                handle);
        } else {
            if (format == GfxstreamFormat::R8G8B8_UNORM) {
                colorBuffer->mColorBufferGl->disableFormatCheck();
            }
            if (shouldAttemptExternalMemorySharing(format) &&
                emulationGl->isGlesVulkanInteropSupported() &&
                emulationVk->isGlInteropSupported()) {
                auto memoryExport = emulationVk->exportColorBufferMemory(handle);
                if (memoryExport) {
                    if (colorBuffer->mColorBufferGl->importMemory(
                            memoryExport->handleInfo.toManagedDescriptor(), memoryExport->size,
                            memoryExport->dedicatedAllocation, memoryExport->linearTiling,
                            /*preserveContents=*/false)) {
                        colorBuffer->mGlAndVkAreSharingExternalMemory = true;
                        emulationVk->setColorBufferGlExported(handle, true);
                    } else {
                        GFXSTREAM_ERROR("Failed to import memory to ColorBufferGl:%d", handle);
                    }
                }
            }
        }
        // Populate the unshared GL texture from the imported Vulkan backing so GL consumers
        // reading getColorBufferGl() before an explicit invalidateForGl() do not see uninitialized
        // pixels.
        if (colorBuffer->mColorBufferGl && colorBuffer->mImportedFromVk &&
            !colorBuffer->mGlAndVkAreSharingExternalMemory) {
            if (!colorBuffer->flushFromVk()) {
                GFXSTREAM_WARNING(
                    "ColorBuffer::import(%u): failed initial Vulkan-to-GL sync for unshared "
                    "ColorBufferGl.",
                    handle);
            }
        }
    }
#else
    (void)emulationGl;
#endif

    return colorBuffer;
}

/*static*/
std::unique_ptr<ColorBuffer::Impl> ColorBuffer::Impl::onLoad(gl::EmulationGl* emulationGl,
                                                             vk::VkEmulation* emulationVk,
                                                             gfxstream::Stream* stream) {
    const uint32_t magic = stream->getBe32();
    if (magic != kSnapshotMagicNumber) {
        GFXSTREAM_ERROR("Invalid color buffer snapshot magic number: 0x%x", magic);
        return nullptr;
    }
    const auto handle = static_cast<HandleType>(stream->getBe32());
    const auto width = static_cast<uint32_t>(stream->getBe32());
    const auto height = static_cast<uint32_t>(stream->getBe32());
    const auto format = GfxstreamFormatFromUint32(stream->getBe32());
    GFXSTREAM_DEBUG("snapshot load: color buffer %u, (%ux%u %s)", handle, width, height,
                    ToString(format).c_str());

    std::unique_ptr<Impl> colorBuffer =
        Impl::create(emulationGl, emulationVk, width, height, format, handle, stream);

    if (stream->hasErrors()) {
        GFXSTREAM_ERROR("ColorBuffer::Impl::onLoad failed due to stream errors: %s",
                        stream->getErrors().value_or("unknown error").c_str());
        return nullptr;
    }

    return colorBuffer;
}

bool ColorBuffer::Impl::onSave(gfxstream::Stream* stream) {
    GFXSTREAM_DEBUG("snapshot save: color buffer %u, (%ux%u %s)", getHndl(), mWidth, mHeight,
                    ToString(mFormat).c_str());

    stream->putBe32(kSnapshotMagicNumber);
    stream->putBe32(getHndl());
    stream->putBe32(mWidth);
    stream->putBe32(mHeight);
    stream->putBe32(GfxstreamFormatToUint32(mFormat));

    if (mFormat == GfxstreamFormat::UNKNOWN) {
        GFXSTREAM_ERROR("Colorbuffer save failed, unknown format");
        return false;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl) {
        if (!mColorBufferGl->onSave(stream)) {
            return false;
        }
    }
#endif
    if (mColorBufferVk) {
        auto behavior = mGlAndVkAreSharingExternalMemory ? vk::SaveImageBehavior::SkipImageContent
                                                         : vk::SaveImageBehavior::SaveImageContent;
        if (!mColorBufferVk->onSave(stream, behavior)) {
            return false;
        }
    }

    return true;
}

void ColorBuffer::Impl::restore() {
#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl) {
        mColorBufferGl->restore();
    }
#endif
}

bool ColorBuffer::Impl::readToBytes(int x, int y, int width, int height,
                                    GfxstreamFormat pixelsFormat, void* outPixels,
                                    uint64_t outPixelsSize) {
    touch();

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        if (isCrossProcessSharedLocked() && mColorBufferVk && mHasVkImageBacking &&
            !mGlAndVkAreSharingExternalMemory && !mGlTexDirty) {
            if (!flushFromVkLocked()) {
                return false;
            }
        }
        return mColorBufferGl->readPixels(x, y, width, height, pixelsFormat, outPixels,
                                          outPixelsSize);
    }
#endif

    if (mColorBufferVk) {
        if (mFormat == GfxstreamFormat::R8G8B8_UNORM &&
            pixelsFormat == GfxstreamFormat::R8G8B8_UNORM && width > 0 && height > 0 && x == 0 &&
            y == 0 && static_cast<uint32_t>(width) == mWidth &&
            static_cast<uint32_t>(height) == mHeight) {
            const uint64_t pixelCount =
                static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
            if (pixelCount > std::numeric_limits<size_t>::max() / 4) {
                GFXSTREAM_ERROR("ColorBuffer:%u RGB8 readback size overflow (%dx%d).", mHandle,
                                width, height);
                return false;
            }
            const uint64_t rgbSize = pixelCount * 3;
            if (outPixelsSize < rgbSize) {
                GFXSTREAM_ERROR("ColorBuffer:%u RGB8 readback buffer too small: required %" PRIu64
                                " bytes, actual %" PRIu64 " bytes.",
                                mHandle, rgbSize, outPixelsSize);
                return false;
            }
            std::vector<uint8_t> vkBytes;
            if (!mColorBufferVk->readToBytes(&vkBytes)) {
                return false;
            }
            if (vkBytes.size() == rgbSize) {
                std::memcpy(outPixels, vkBytes.data(), static_cast<size_t>(rgbSize));
                return true;
            }
            std::vector<uint8_t> packedRgb;
            if (maybeConvertVkRgbaToGlRgb(mFormat, mWidth, mHeight, vkBytes.data(), vkBytes.size(),
                                          &packedRgb)) {
                std::memcpy(outPixels, packedRgb.data(), packedRgb.size());
                return true;
            }
            GFXSTREAM_ERROR(
                "ColorBuffer:%u RGB8 readback returned unexpected VK size: got %zu bytes, "
                "expected %" PRIu64 " or %" PRIu64 " bytes.",
                mHandle, vkBytes.size(), rgbSize, pixelCount * 4);
            return false;
        }
        if (gfxstream::host::IsYuvFormat(mFormat)) {
            return readYuvFromVk(x, y, width, height, outPixels, outPixelsSize);
        }
        return mColorBufferVk->readToBytes(x, y, width, height, outPixels, outPixelsSize);
    }

    GFXSTREAM_FATAL("%s: No ColorBuffer impl", __func__);
    return false;
}

void ColorBuffer::Impl::readToBytesScaled(
    int pixelsWidth, int pixelsHeight, int pixelsRotation, Rect rect, GfxstreamFormat pixelsFormat,
    void* outPixels, const std::optional<std::array<float, 16>>& colorTransform) {
    touch();

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        if (isCrossProcessSharedLocked() && mColorBufferVk && mHasVkImageBacking &&
            !mGlAndVkAreSharingExternalMemory && !mGlTexDirty) {
            if (!flushFromVkLocked()) {
                return;
            }
        }
        mColorBufferGl->readPixelsScaled(pixelsWidth, pixelsHeight, pixelsRotation, rect,
                                         pixelsFormat, outPixels, colorTransform);
        return;
    }
#endif

    if (mColorBufferVk) {
        mColorBufferVk->readPixelsScaled(pixelsWidth, pixelsHeight, pixelsRotation, rect,
                                         pixelsFormat, outPixels, colorTransform);
        return;
    }

    GFXSTREAM_FATAL("%s: No ColorBuffer impl", __func__);
}

bool ColorBuffer::Impl::readYuvFromVk(int x, int y, int width, int height, void* outPixels,
                                      uint64_t outPixelsSize) {
    YuvLayout glLayout{};
    YuvLayout vkLayout{};
    if (getYuvLayouts(mFormat, mWidth, mHeight, &glLayout, &vkLayout)) {
        if (x != 0 || y != 0 || width != static_cast<int>(mWidth) ||
            height != static_cast<int>(mHeight)) {
            GFXSTREAM_ERROR(
                "Failed to read YUV ColorBuffer:%u (%ux%u): unhandled subrect (%d,%d %dx%d).",
                mHandle, mWidth, mHeight, x, y, width, height);
            return false;
        }
        if (outPixelsSize < glLayout.totalBytes) {
            GFXSTREAM_ERROR(
                "Failed to read YUV ColorBuffer:%u: output buffer too small (required %zu, "
                "actual %" PRIu64 ").",
                mHandle, glLayout.totalBytes, outPixelsSize);
            return false;
        }
        std::vector<uint8_t> vkBytes;
        if (!mColorBufferVk->readToBytes(&vkBytes)) {
            return false;
        }
        std::vector<uint8_t> glBytes;
        if (!repackYuv(mHeight, vkLayout, vkBytes.data(), vkBytes.size(), glLayout, &glBytes)) {
            GFXSTREAM_ERROR("Failed to repack YUV ColorBuffer:%u from Vulkan layout (%zu bytes).",
                            mHandle, vkBytes.size());
            return false;
        }
        std::memcpy(outPixels, glBytes.data(), glBytes.size());
        return true;
    }
    return mColorBufferVk->readToBytes(x, y, width, height, outPixels, outPixelsSize);
}

bool ColorBuffer::Impl::readYuvToBytes(int x, int y, int width, int height, void* outPixels,
                                       uint32_t outPixelsSize) {
    touch();

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        if (!mColorBufferGl->canReadYuvContents()) {
            if (mColorBufferVk && mHasVkImageBacking && !mGlTexDirty) {
                return readYuvFromVk(x, y, width, height, outPixels, outPixelsSize);
            }
            GFXSTREAM_ERROR(
                "Failed to read YUV ColorBuffer:%d: glGetTexImage is unavailable and GL backing "
                "cannot be read back.",
                mHandle);
            return false;
        }
        if (isCrossProcessSharedLocked() && mColorBufferVk && mHasVkImageBacking &&
            !mGlAndVkAreSharingExternalMemory && !mGlTexDirty) {
            if (!flushFromVkLocked()) {
                return false;
            }
        }
        return mColorBufferGl->readPixelsYUVCached(x, y, width, height, outPixels, outPixelsSize);
    }
#endif

    if (mColorBufferVk) {
        return readYuvFromVk(x, y, width, height, outPixels, outPixelsSize);
    }

    GFXSTREAM_FATAL("%s: No ColorBuffer impl", __func__);
    return false;
}

bool ColorBuffer::Impl::updateFromBytes(int x, int y, int width, int height,
                                        GfxstreamFormat pixelsFormat, const void* pixels,
                                        std::optional<size_t> pixelsSize, void* metadata) {
    touch();

    if (!pixels) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer:%u: null pixels pointer.", mHandle);
        return false;
    }

    // Legacy API 33-35 ranchu gralloc allocates RGBX_8888 as R8G8B8_UNORM (GL_RGB8) but uploads
    // R8G8B8A8_UNORM (GL_RGBA). Pack 4-bpp RGBA updates to 3-bpp RGB for both GL+Vk (where
    // ColorBufferGl::disableFormatCheck() keeps GL_RGB8) and Vulkan-only ColorBuffers (where
    // VkEmulation::updateColorBufferFromBytesLocked() expects 3-bpp RGB before expanding to RGBA).
    std::vector<uint8_t> packedRgb;
    if (mColorBufferVk && mFormat == GfxstreamFormat::R8G8B8_UNORM &&
        pixelsFormat == GfxstreamFormat::R8G8B8A8_UNORM) {
        if (x < 0 || y < 0 || width <= 0 || height <= 0 ||
            static_cast<uint64_t>(x) + static_cast<uint64_t>(width) > mWidth ||
            static_cast<uint64_t>(y) + static_cast<uint64_t>(height) > mHeight) {
            GFXSTREAM_ERROR(
                "Failed to update R8G8B8 ColorBuffer:%u: rect (%d,%d %dx%d) out of bounds for "
                "%ux%u.",
                mHandle, x, y, width, height, mWidth, mHeight);
            return false;
        }
        const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        if (pixelCount > std::numeric_limits<size_t>::max() / 4) {
            GFXSTREAM_ERROR("Failed to update R8G8B8 ColorBuffer:%u: rect size overflow.", mHandle);
            return false;
        }
        const size_t requiredRgbaBytes = static_cast<size_t>(pixelCount * 4);
        if (pixelsSize.has_value() && *pixelsSize < requiredRgbaBytes) {
            GFXSTREAM_ERROR(
                "Failed to update R8G8B8 ColorBuffer:%u: RGBA input buffer size %zu is smaller "
                "than required %zu bytes.",
                mHandle, *pixelsSize, requiredRgbaBytes);
            return false;
        }
        if (!maybeConvertVkRgbaToGlRgb(GfxstreamFormat::R8G8B8_UNORM, static_cast<uint32_t>(width),
                                       static_cast<uint32_t>(height), pixels, requiredRgbaBytes,
                                       &packedRgb)) {
            return false;
        }
        pixelsFormat = GfxstreamFormat::R8G8B8_UNORM;
        pixels = packedRgb.data();
        pixelsSize = packedRgb.size();
    }

    const bool isPartialUpdate = x != 0 || y != 0 || width != static_cast<int>(mWidth) ||
                                 height != static_cast<int>(mHeight);

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        const bool cannotReadYuvGl = !mColorBufferGl->canReadYuvContents();
        // Legacy goldfish gralloc callers pass R8G8B8A8_UNORM with YUV payloads, relying on
        // ColorBufferGl::subUpdate() using m_format instead of pixelsFormat.
        const bool isYuvPayloadFormat =
            gfxstream::host::IsYuvFormat(mFormat) &&
            (pixelsFormat == mFormat || pixelsFormat == GfxstreamFormat::R8G8B8A8_UNORM);
        if (!isPartialUpdate && (isCrossProcessSharedLocked() || cannotReadYuvGl) &&
            mColorBufferVk && mHasVkImageBacking && !mGlAndVkAreSharingExternalMemory &&
            isYuvPayloadFormat) {
            // Update the Vulkan YUV backing directly so full-frame YUV updates never depend on GL
            // YUV texture readback (glGetTexImage is unavailable on non-ANGLE GLES), both before
            // and after cross-process export/import.
            YuvLayout glLayout{};
            YuvLayout vkLayout{};
            bool vkRes = false;
            if (getYuvLayouts(mFormat, mWidth, mHeight, &glLayout, &vkLayout)) {
                const size_t srcSize = pixelsSize.value_or(glLayout.totalBytes);
                std::vector<uint8_t> vkBytes;
                if (!repackYuv(mHeight, glLayout, pixels, srcSize, vkLayout, &vkBytes)) {
                    GFXSTREAM_ERROR(
                        "Failed to update YUV ColorBuffer:%u: input buffer size %zu is smaller "
                        "than required %zu bytes.",
                        mHandle, srcSize, glLayout.totalBytes);
                    return false;
                }
                vkRes = mColorBufferVk->updateFromBytes(vkBytes);
            } else {
                const size_t requiredBytes = mColorBufferGl->getRequiredDataSize();
                if (pixelsSize.has_value() && *pixelsSize < requiredBytes) {
                    GFXSTREAM_ERROR(
                        "Failed to update YUV ColorBuffer:%u: input buffer size %zu is smaller "
                        "than required %zu bytes.",
                        mHandle, *pixelsSize, requiredBytes);
                    return false;
                }
                vkRes =
                    pixelsSize.has_value()
                        ? mColorBufferVk->updateFromBytes(x, y, width, height, pixels, *pixelsSize)
                        : mColorBufferVk->updateFromBytes(x, y, width, height, pixels);
            }
            if (!vkRes) {
                return false;
            }
            // The full-frame Vulkan write above succeeded, so GL holds nothing newer to flush.
            mGlTexDirty = false;
            return mColorBufferGl->subUpdate(x, y, width, height, pixelsFormat, pixels, metadata);
        }
        if (mColorBufferVk && mHasVkImageBacking && !mGlAndVkAreSharingExternalMemory &&
            cannotReadYuvGl) {
            // Partial or mismatched-format YUV updates on an unshared ColorBuffer would need GL
            // YUV texture readback to sync back to Vulkan; reject before mutating GL or setting
            // mGlTexDirty = true so subsequent VK-to-GL syncs and exportBlob() are not stalled.
            GFXSTREAM_ERROR(
                "Failed to update YUV ColorBuffer:%d: glGetTexImage is unavailable to sync GL "
                "changes back to Vulkan.",
                mHandle);
            return false;
        }
        if (!isPartialUpdate && pixelsSize.has_value() &&
            (pixelsFormat == mFormat || isYuvPayloadFormat)) {
            const size_t requiredBytes = mColorBufferGl->getRequiredDataSize();
            if (*pixelsSize < requiredBytes) {
                GFXSTREAM_ERROR(
                    "Failed to update ColorBuffer:%u: input buffer size %zu is smaller than "
                    "required %zu bytes.",
                    mHandle, *pixelsSize, requiredBytes);
                return false;
            }
        }
        if (isPartialUpdate && isCrossProcessSharedLocked() && mColorBufferVk &&
            mHasVkImageBacking && !mGlAndVkAreSharingExternalMemory && !mGlTexDirty) {
            if (!flushFromVkLocked()) {
                return false;
            }
        }
        bool res = mColorBufferGl->subUpdate(x, y, width, height, pixelsFormat, pixels, metadata);
        if (res) {
            return flushFromGlLocked();
        }
        return res;
    }
#endif

    if (mColorBufferVk) {
        if (!isPartialUpdate && gfxstream::host::IsYuvFormat(mFormat)) {
            YuvLayout glLayout{};
            YuvLayout vkLayout{};
            if (getYuvLayouts(mFormat, mWidth, mHeight, &glLayout, &vkLayout)) {
                const size_t srcSize = pixelsSize.value_or(glLayout.totalBytes);
                std::vector<uint8_t> vkBytes;
                if (!repackYuv(mHeight, glLayout, pixels, srcSize, vkLayout, &vkBytes)) {
                    GFXSTREAM_ERROR(
                        "Failed to update YUV ColorBuffer:%u: input buffer size %zu is smaller "
                        "than required %zu bytes.",
                        mHandle, srcSize, glLayout.totalBytes);
                    return false;
                }
                return mColorBufferVk->updateFromBytes(vkBytes);
            }
        }
        return pixelsSize.has_value()
                   ? mColorBufferVk->updateFromBytes(x, y, width, height, pixels, *pixelsSize)
                   : mColorBufferVk->updateFromBytes(x, y, width, height, pixels);
    }

    GFXSTREAM_FATAL("%s: No ColorBuffer impl", __func__);
    return false;
}

bool ColorBuffer::Impl::updateGlFromBytes(const void* bytes, std::size_t bytesSize) {
#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && supportsColorBufferGlByteSync(mFormat)) {
        touch();
        std::lock_guard<std::mutex> lock(mSyncMutex);

        return mColorBufferGl->replaceContents(bytes, bytesSize);
    }
#endif

    return true;
}

bool ColorBuffer::Impl::invalidateForBackend(Backend backend) {
    return backend == Backend::VK ? invalidateForVk() : invalidateForGl();
}

bool ColorBuffer::Impl::flushFromBackend(Backend backend) {
    return backend == Backend::VK ? flushFromVk() : flushFromGl();
}

bool ColorBuffer::Impl::importHandle(void* handle, bool preserveContent) {
#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl) {
        return mColorBufferGl->importEglNativePixmap(handle, preserveContent);
    }
#endif
    return false;
}

void ColorBuffer::Impl::markGlDirty() {
#if GFXSTREAM_ENABLE_HOST_GLES
    std::lock_guard<std::mutex> lock(mSyncMutex);
    if (!(mColorBufferGl && mColorBufferVk && mHasVkImageBacking)) {
        return;
    }
    if (mGlAndVkAreSharingExternalMemory) {
        return;
    }
    if (!supportsColorBufferGlByteSync(mFormat) || !mColorBufferGl->canReadYuvContents()) {
        return;
    }
    mGlTexDirty = true;
#endif
}

bool ColorBuffer::Impl::flushFromGl() {
    std::lock_guard<std::mutex> lock(mSyncMutex);
    return flushFromGlLocked();
}

bool ColorBuffer::Impl::flushFromGlLocked() {
    if (!(mColorBufferGl && mColorBufferVk && mHasVkImageBacking)) {
        return true;
    }

    if (mGlAndVkAreSharingExternalMemory) {
        return true;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (!supportsColorBufferGlByteSync(mFormat)) {
        GFXSTREAM_WARNING(
            "Skipping GL-to-VK flush for unsupported GL format %s on ColorBuffer:%d.",
            ToString(mFormat).c_str(), mHandle);
        return false;
    }
    if (!mColorBufferGl->canReadYuvContents()) {
        // Avoid setting mGlTexDirty = true when GL YUV texture readback is unavailable, which
        // would permanently stall subsequent VK-to-GL syncs and exportBlob().
        GFXSTREAM_WARNING(
            "Skipping GL-to-VK flush for YUV ColorBuffer:%d: glGetTexImage is unavailable.",
            mHandle);
        return false;
    }
#endif

    // ColorBufferGl is currently considered the "main" backing. If this changes,
    // the "main"  should be updated from the current contents of the GL backing.
    mGlTexDirty = true;
    if (isCrossProcessSharedLocked()) {
        // Propagate GL writes back to the shared cross-process Vulkan backing immediately and
        // clear mGlTexDirty so subsequent reads still pick up peer-process Vulkan updates.
        return invalidateForVkLocked();
    }
    return true;
}

bool ColorBuffer::Impl::flushFromVk() {
    std::lock_guard<std::mutex> lock(mSyncMutex);
    return flushFromVkLocked();
}

bool ColorBuffer::Impl::flushFromVkLocked() {
    if (!(mColorBufferGl && mColorBufferVk && mHasVkImageBacking)) {
        return true;
    }

    if (mGlAndVkAreSharingExternalMemory) {
        return true;
    }
#if GFXSTREAM_ENABLE_HOST_GLES
    if (!supportsColorBufferGlByteSync(mFormat)) {
        mGlTexDirty = false;
        return true;
    }
#endif
    std::vector<uint8_t> contents;
    if (!mColorBufferVk->readToBytes(&contents)) {
        GFXSTREAM_ERROR("Failed to get VK contents for ColorBuffer:%d", mHandle);
        return false;
    }

    if (contents.empty()) {
        return false;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    std::vector<uint8_t> convertedGl;
    const void* uploadData = contents.data();
    size_t uploadSize = contents.size();
    size_t expectedBytes = 0;
    const LayoutConvertStatus convStatus = maybeConvertVkToGlBytes(
        mFormat, mWidth, mHeight, uploadData, uploadSize, &convertedGl, &expectedBytes);
    if (convStatus == LayoutConvertStatus::Error) {
        const std::string fmtStr = ToString(mFormat);
        GFXSTREAM_ERROR(
            "Failed to convert VK contents to GL layout for ColorBuffer:%d "
            "(format=%s, %ux%u, got %zu bytes, expected >= %zu).",
            mHandle, fmtStr.c_str(), mWidth, mHeight, uploadSize, expectedBytes);
        return false;
    }
    if (convStatus == LayoutConvertStatus::Converted) {
        uploadData = convertedGl.data();
        uploadSize = convertedGl.size();
    }
    if (!mColorBufferGl->replaceContents(uploadData, uploadSize)) {
        GFXSTREAM_ERROR("Failed to set GL contents for ColorBuffer:%d", mHandle);
        return false;
    }
#endif
    mGlTexDirty = false;
    return true;
}

bool ColorBuffer::Impl::flushFromVkBytes(const void* bytes, size_t bytesSize) {
    std::lock_guard<std::mutex> lock(mSyncMutex);
    return flushFromVkBytesLocked(bytes, bytesSize);
}

bool ColorBuffer::Impl::flushFromVkBytesLocked(const void* bytes, size_t bytesSize) {
    if (!(mColorBufferGl && mColorBufferVk)) {
        return true;
    }

    if (mGlAndVkAreSharingExternalMemory) {
        return true;
    }
#if GFXSTREAM_ENABLE_HOST_GLES
    if (!supportsColorBufferGlByteSync(mFormat)) {
        mGlTexDirty = false;
        return true;
    }
    if (mColorBufferGl) {
        std::vector<uint8_t> convertedGl;
        const void* uploadData = bytes;
        size_t uploadSize = bytesSize;
        size_t expectedBytes = 0;
        const LayoutConvertStatus convStatus = maybeConvertVkToGlBytes(
            mFormat, mWidth, mHeight, uploadData, uploadSize, &convertedGl, &expectedBytes);
        if (convStatus == LayoutConvertStatus::Error) {
            const std::string fmtStr = ToString(mFormat);
            GFXSTREAM_ERROR(
                "Failed to convert VK bytes to GL layout for ColorBuffer:%d "
                "(format=%s, %ux%u, got %zu bytes, expected >= %zu).",
                mHandle, fmtStr.c_str(), mWidth, mHeight, uploadSize, expectedBytes);
            return false;
        }
        if (convStatus == LayoutConvertStatus::Converted) {
            uploadData = convertedGl.data();
            uploadSize = convertedGl.size();
        }
        if (!mColorBufferGl->replaceContents(uploadData, uploadSize)) {
            GFXSTREAM_ERROR("Failed to update ColorBuffer:%d GL backing from VK bytes.", mHandle);
            return false;
        }
    }
#endif
    mGlTexDirty = false;
    return true;
}

bool ColorBuffer::Impl::invalidateForGl() {
    std::lock_guard<std::mutex> lock(mSyncMutex);
    if (!(mColorBufferGl && mColorBufferVk && mHasVkImageBacking)) {
        return true;
    }

    if (mGlAndVkAreSharingExternalMemory) {
        return true;
    }

    if (isCrossProcessSharedLocked() && !mGlTexDirty) {
        return flushFromVkLocked();
    }

    // ColorBufferGl is currently considered the "main" backing. If this changes,
    // the GL backing should be updated from the "main" backing.
    return true;
}

bool ColorBuffer::Impl::invalidateForVk() {
    std::lock_guard<std::mutex> lock(mSyncMutex);
    return invalidateForVkLocked();
}

bool ColorBuffer::Impl::invalidateForVkLocked() {
    if (!(mColorBufferGl && mColorBufferVk && mHasVkImageBacking)) {
        return true;
    }

    if (mGlAndVkAreSharingExternalMemory) {
        return true;
    }

    if (!mGlTexDirty) {
        return true;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (!supportsColorBufferGlByteSync(mFormat)) {
        GFXSTREAM_WARNING("Skipping GL-to-VK sync for unsupported GL format %s on ColorBuffer:%d.",
                          ToString(mFormat).c_str(), mHandle);
        return false;
    }
    if (!mColorBufferGl->canReadYuvContents()) {
        GFXSTREAM_WARNING(
            "Skipping GL-to-VK sync for YUV ColorBuffer:%d: glGetTexImage is unavailable.",
            mHandle);
        return false;
    }
    std::vector<uint8_t> contents;
    if (!mColorBufferGl->readContents(&contents)) {
        GFXSTREAM_ERROR("Failed to get GL contents size for ColorBuffer:%d", mHandle);
        return false;
    }

    YuvLayout glLayout{};
    YuvLayout vkLayout{};
    std::vector<uint8_t> vkContents;
    if (getYuvLayouts(mFormat, mWidth, mHeight, &glLayout, &vkLayout)) {
        if (!repackYuv(mHeight, glLayout, contents.data(), contents.size(), vkLayout,
                       &vkContents)) {
            const std::string fmtStr = ToString(mFormat);
            GFXSTREAM_ERROR(
                "Failed to repack GL contents to VK layout for ColorBuffer:%d "
                "(format=%s, %ux%u, got %zu bytes, expected >= %zu).",
                mHandle, fmtStr.c_str(), mWidth, mHeight, contents.size(), glLayout.totalBytes);
            return false;
        }
    }
    if (!mColorBufferVk->updateFromBytes(vkContents.empty() ? contents : vkContents)) {
        GFXSTREAM_ERROR("Failed to set VK contents for ColorBuffer:%d", mHandle);
        return false;
    }
#endif
    mGlTexDirty = false;
    return true;
}

std::optional<BlobDescriptorInfo> ColorBuffer::Impl::exportBlob() {
    if (!mColorBufferVk) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mSyncMutex);
#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && mHasVkImageBacking && !mGlAndVkAreSharingExternalMemory) {
        if (mGlTexDirty && !invalidateForVkLocked()) {
            return std::nullopt;
        }
    }
#endif

    auto blob = mColorBufferVk->exportBlob();
#if GFXSTREAM_ENABLE_HOST_GLES
    if (blob && mColorBufferGl && mHasVkImageBacking && !mGlAndVkAreSharingExternalMemory) {
        mExportedCrossProcess = true;
    }
#endif
    return blob;
}

////////////////////////////////////////////////////////////////////////////////////////////////

/*static*/
std::shared_ptr<ColorBuffer> ColorBuffer::create(gl::EmulationGl* emulationGl,
                                                 vk::VkEmulation* emulationVk, uint32_t width,
                                                 uint32_t height, GfxstreamFormat format,
                                                 HandleType handle, gfxstream::Stream* stream,
                                                 bool linear) {
    std::shared_ptr<ColorBuffer> colorbuffer(new ColorBuffer());

    colorbuffer->mImpl = ColorBuffer::Impl::create(emulationGl, emulationVk, width, height, format,
                                                   handle, stream, linear);
    if (!colorbuffer->mImpl) {
        return nullptr;
    }
    if (stream && stream->hasErrors()) {
        GFXSTREAM_ERROR("ColorBuffer::create failed due to stream errors: %s",
                        stream->getErrors().value_or("unknown error").c_str());
        return nullptr;
    }

    return colorbuffer;
}

/*static*/
std::shared_ptr<ColorBuffer> ColorBuffer::import(
    gl::EmulationGl* emulationGl, vk::VkEmulation* emulationVk, HandleType handle,
    const struct stream_renderer_handle* importHandle,
    const struct stream_renderer_import_data* importData) {
    std::shared_ptr<ColorBuffer> colorbuffer(new ColorBuffer());

    colorbuffer->mImpl =
        ColorBuffer::Impl::import(emulationGl, emulationVk, handle, importHandle, importData);
    if (!colorbuffer->mImpl) {
        return nullptr;
    }

    return colorbuffer;
}

/*static*/
std::shared_ptr<ColorBuffer> ColorBuffer::onLoad(gl::EmulationGl* emulationGl,
                                                 vk::VkEmulation* emulationVk,
                                                 gfxstream::Stream* stream) {
    std::shared_ptr<ColorBuffer> colorbuffer(new ColorBuffer());

    colorbuffer->mImpl = ColorBuffer::Impl::onLoad(emulationGl, emulationVk, stream);
    if (!colorbuffer->mImpl) {
        return nullptr;
    }
    if (stream && stream->hasErrors()) {
        GFXSTREAM_ERROR("ColorBuffer::onLoad failed due to stream errors: %s",
                        stream->getErrors().value_or("unknown error").c_str());
        return nullptr;
    }
    colorbuffer->mNeedRestore = true;

    return colorbuffer;
}

ColorBuffer::~ColorBuffer() = default;

bool ColorBuffer::onSave(gfxstream::Stream* stream) {
    return mImpl->onSave(stream);
}

void ColorBuffer::restore() { mImpl->touch(); }

void ColorBuffer::touch() { mImpl->touch(); }

HandleType ColorBuffer::getHndl() const { return mImpl->getHndl(); }

gl::ColorBufferGl* ColorBuffer::getColorBufferGl() { return mImpl->getColorBufferGl(); }

vk::ColorBufferVk* ColorBuffer::getColorBufferVk() { return mImpl->getColorBufferVk(); }

uint32_t ColorBuffer::getWidth() const { return mImpl->getWidth(); }

uint32_t ColorBuffer::getHeight() const { return mImpl->getHeight(); }

GfxstreamFormat ColorBuffer::getFormat() const { return mImpl->getFormat(); }

bool ColorBuffer::readToBytes(int x, int y, int width, int height, GfxstreamFormat pixelsFormat,
                              void* outPixels, uint64_t outPixelsSize) {
    return mImpl->readToBytes(x, y, width, height, pixelsFormat, outPixels, outPixelsSize);
}

void ColorBuffer::readToBytesScaled(int pixelsWidth, int pixelsHeight, int pixelsRotation,
                                    const Rect& rect, GfxstreamFormat pixelsFormat, void* outPixels,
                                    const std::optional<std::array<float, 16>>& colorTransform) {
    mImpl->readToBytesScaled(pixelsWidth, pixelsHeight, pixelsRotation, rect, pixelsFormat,
                             outPixels, colorTransform);
}

bool ColorBuffer::readYuvToBytes(int x, int y, int width, int height, void* outPixels,
                                 uint32_t outPixelsSize) {
    return mImpl->readYuvToBytes(x, y, width, height, outPixels, outPixelsSize);
}

bool ColorBuffer::updateFromBytes(int x, int y, int width, int height, GfxstreamFormat pixelsFormat,
                                  const void* pixels, void* metadata) {
    return mImpl->updateFromBytes(x, y, width, height, pixelsFormat, pixels, std::nullopt,
                                  metadata);
}

bool ColorBuffer::updateFromBytes(int x, int y, int width, int height, GfxstreamFormat pixelsFormat,
                                  const void* pixels, size_t pixelsSize, void* metadata) {
    return mImpl->updateFromBytes(x, y, width, height, pixelsFormat, pixels, pixelsSize, metadata);
}

bool ColorBuffer::updateGlFromBytes(const void* bytes, std::size_t bytesSize) {
    return mImpl->updateGlFromBytes(bytes, bytesSize);
}

bool ColorBuffer::invalidateForBackend(Backend backend) {
    return mImpl->invalidateForBackend(backend);
}

bool ColorBuffer::flushFromBackend(Backend backend) {
    return mImpl->flushFromBackend(backend);
}

bool ColorBuffer::importHandle(void* handle, bool preserveContent) {
    return mImpl->importHandle(handle, preserveContent);
}

void ColorBuffer::markGlDirty() { mImpl->markGlDirty(); }

bool ColorBuffer::flushFromGl() { return mImpl->flushFromGl(); }

bool ColorBuffer::flushFromVk() { return mImpl->flushFromVk(); }

bool ColorBuffer::flushFromVkBytes(const void* bytes, size_t bytesSize) {
    return mImpl->flushFromVkBytes(bytes, bytesSize);
}

std::optional<BlobDescriptorInfo> ColorBuffer::exportBlob() { return mImpl->exportBlob(); }

}  // namespace host
}  // namespace gfxstream
