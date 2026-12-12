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
#include <mutex>
#include <optional>
#include <vector>

#include "frame_buffer.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/gfxstream_format.h"
#include "vulkan/color_buffer_vk.h"
#include "vulkan/vk_common_operations.h"
#include <cinttypes>

namespace gfxstream {
namespace host {
namespace {

#if GFXSTREAM_ENABLE_HOST_GLES
using gl::ColorBufferGl;
#endif
using vk::ColorBufferVk;

// ColorBufferVk natively supports YUV images. However, ColorBufferGl
// needs to emulate YUV support by having an underlying RGBA texture
// and adding in additional YUV<->RGBA conversions when needed. The
// memory should not be shared between the VK YUV image and the GL RGBA
// texture.
bool shouldAttemptExternalMemorySharing(GfxstreamFormat format) {
    return !gfxstream::host::IsYuvFormat(format);
}

// ColorBufferGl::importMemory() only imports GL_HANDLE_TYPE_OPAQUE_WIN32_EXT on
// Windows and GL_HANDLE_TYPE_OPAQUE_FD_EXT on POSIX (never DMA-BUF handles).
bool isGlImportableExternalHandleType(uint32_t streamHandleType) {
#ifdef _WIN32
    return streamHandleType == STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32;
#else
    return streamHandleType == STREAM_HANDLE_TYPE_MEM_OPAQUE_FD;
#endif
}

#if GFXSTREAM_ENABLE_HOST_GLES
// YUVConverter::getYUVOffsets() only implements NV12, YV12, YV21, and P010; NV21 and P210 hit
// GFXSTREAM_FATAL in ColorBufferGl::getRequiredDataSize()/replaceContents()/readContents() and
// subUpdate(). Keep EmulationGl::isFormatSupported() unchanged so VirtioGpuFrontend::fillCaps()
// continues advertising VIRGL_FORMAT_P210 for Vulkan-backed resources.
bool supportsColorBufferGlByteSync(GfxstreamFormat format) {
    return format != GfxstreamFormat::NV21 && format != GfxstreamFormat::P210;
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
    bool vkSnapshotEnabled = emulationVk && emulationVk->getFeatures().VulkanSnapshots.enabled();

    if ((!stream || vkSnapshotEnabled) && colorBuffer->mColorBufferGl &&
        colorBuffer->mColorBufferVk && shouldAttemptExternalMemorySharing(format)) {
        colorBuffer->touch();
        auto memoryExport = emulationVk->exportColorBufferMemory(handle);
        if (memoryExport) {
            if (!isGlImportableExternalHandleType(memoryExport->handleInfo.streamHandleType)) {
                (void)memoryExport->handleInfo.toBlobDescriptorValue();
            } else if (colorBuffer->mColorBufferGl->importMemory(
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
        } else if (shouldAttemptExternalMemorySharing(format) &&
                   isGlImportableExternalHandleType(importHandle->handle_type) &&
                   emulationGl->isGlesVulkanInteropSupported() &&
                   emulationVk->isGlInteropSupported()) {
            auto memoryExport = emulationVk->exportColorBufferMemory(handle);
            if (memoryExport) {
                if (!isGlImportableExternalHandleType(memoryExport->handleInfo.streamHandleType)) {
                    (void)memoryExport->handleInfo.toBlobDescriptorValue();
                } else if (colorBuffer->mColorBufferGl->importMemory(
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

bool ColorBuffer::Impl::readYuvToBytes(int x, int y, int width, int height, void* outPixels,
                                       uint32_t outPixelsSize) {
    touch();

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        if (!mColorBufferGl->canReadYuvContents()) {
            if (mColorBufferVk && mHasVkImageBacking && !mGlTexDirty) {
                return mColorBufferVk->readToBytes(x, y, width, height, outPixels, outPixelsSize);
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
        return mColorBufferVk->readToBytes(x, y, width, height, outPixels, outPixelsSize);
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

    const bool isPartialUpdate = x != 0 || y != 0 || width != static_cast<int>(mWidth) ||
                                 height != static_cast<int>(mHeight);

#if GFXSTREAM_ENABLE_HOST_GLES
    if (mColorBufferGl && (supportsColorBufferGlByteSync(mFormat) || !mColorBufferVk)) {
        std::lock_guard<std::mutex> lock(mSyncMutex);
        if (!isPartialUpdate && pixelsSize.has_value() && pixelsFormat == mFormat) {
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
            "Skipping GL-to-VK flush for unsupported GL YUV format on ColorBuffer:%d.", mHandle);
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
    if (!mColorBufferGl->replaceContents(contents.data(), contents.size())) {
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
        if (!mColorBufferGl->replaceContents(bytes, bytesSize)) {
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
        GFXSTREAM_WARNING("Skipping GL-to-VK sync for unsupported GL YUV format on ColorBuffer:%d.",
                          mHandle);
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

    if (!mColorBufferVk->updateFromBytes(contents)) {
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

bool ColorBuffer::flushFromGl() { return mImpl->flushFromGl(); }

bool ColorBuffer::flushFromVk() { return mImpl->flushFromVk(); }

bool ColorBuffer::flushFromVkBytes(const void* bytes, size_t bytesSize) {
    return mImpl->flushFromVkBytes(bytes, bytesSize);
}

std::optional<BlobDescriptorInfo> ColorBuffer::exportBlob() { return mImpl->exportBlob(); }

}  // namespace host
}  // namespace gfxstream
