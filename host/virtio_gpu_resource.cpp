// Copyright (C) 2024 The Android Open Source Project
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

#include "virtio_gpu_resource.h"

#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#endif
#include <drm/drm_fourcc.h>

#include <algorithm>
#include <cinttypes>
#include <limits>

#include "frame_buffer.h"
#include "virtio_gpu_format_utils.h"

namespace gfxstream {
namespace host {
namespace {

using gfxstream::base::DescriptorType;
#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
using gfxstream::host::snapshot::VirtioGpuResourceCreateArgs;
using gfxstream::host::snapshot::VirtioGpuResourceCreateBlobArgs;
using gfxstream::host::snapshot::VirtioGpuResourceSnapshot;
#endif

enum pipe_texture_target {
    PIPE_BUFFER,
    PIPE_TEXTURE_1D,
    PIPE_TEXTURE_2D,
    PIPE_TEXTURE_3D,
    PIPE_TEXTURE_CUBE,
    PIPE_TEXTURE_RECT,
    PIPE_TEXTURE_1D_ARRAY,
    PIPE_TEXTURE_2D_ARRAY,
    PIPE_TEXTURE_CUBE_ARRAY,
    PIPE_MAX_TEXTURE_TYPES,
};

/**
 *  Resource binding flags -- state tracker must specify in advance all
 *  the ways a resource might be used.
 */
#define PIPE_BIND_DEPTH_STENCIL (1 << 0)        /* create_surface */
#define PIPE_BIND_RENDER_TARGET (1 << 1)        /* create_surface */
#define PIPE_BIND_BLENDABLE (1 << 2)            /* create_surface */
#define PIPE_BIND_SAMPLER_VIEW (1 << 3)         /* create_sampler_view */
#define PIPE_BIND_VERTEX_BUFFER (1 << 4)        /* set_vertex_buffers */
#define PIPE_BIND_INDEX_BUFFER (1 << 5)         /* draw_elements */
#define PIPE_BIND_CONSTANT_BUFFER (1 << 6)      /* set_constant_buffer */
#define PIPE_BIND_DISPLAY_TARGET (1 << 7)       /* flush_front_buffer */
#define PIPE_BIND_STREAM_OUTPUT (1 << 10)       /* set_stream_output_buffers */
#define PIPE_BIND_CURSOR (1 << 11)              /* mouse cursor */
#define PIPE_BIND_CUSTOM (1 << 12)              /* state-tracker/winsys usages */
#define PIPE_BIND_GLOBAL (1 << 13)              /* set_global_binding */
#define PIPE_BIND_SHADER_BUFFER (1 << 14)       /* set_shader_buffers */
#define PIPE_BIND_SHADER_IMAGE (1 << 15)        /* set_shader_images */
#define PIPE_BIND_COMPUTE_RESOURCE (1 << 16)    /* set_compute_resources */
#define PIPE_BIND_COMMAND_ARGS_BUFFER (1 << 17) /* pipe_draw_info.indirect */
#define PIPE_BIND_QUERY_BUFFER (1 << 18)        /* get_query_result_resource */

static inline uint64_t AlignUpU64(uint64_t n, uint64_t a) { return ((n + a - 1) / a) * a; }

struct ResourceFormatInfo {
    uint32_t drm_fourcc;
    int bpp;
};

// Maps Virgl format IDs to official DRM fourcc codes (or DRM_FORMAT_INVALID for
// depth/stencil formats that have no standard DRM fourcc) and row bpp.
static std::unordered_map<int, struct ResourceFormatInfo> virglFormatInfoMap = {
    {VIRGL_FORMAT_B8G8R8A8_UNORM, {DRM_FORMAT_ARGB8888, 4}},
    {VIRGL_FORMAT_B8G8R8X8_UNORM, {DRM_FORMAT_XRGB8888, 4}},
    {VIRGL_FORMAT_B5G6R5_UNORM, {DRM_FORMAT_RGB565, 2}},
    {VIRGL_FORMAT_R8G8B8A8_UNORM, {DRM_FORMAT_ABGR8888, 4}},
    {VIRGL_FORMAT_R8G8B8X8_UNORM, {DRM_FORMAT_XBGR8888, 4}},
    {VIRGL_FORMAT_R8G8B8_UNORM, {DRM_FORMAT_BGR888, 3}},
    {VIRGL_FORMAT_R8G8_UNORM, {DRM_FORMAT_GR88, 2}},
    {VIRGL_FORMAT_R8_UNORM, {DRM_FORMAT_R8, 1}},
    {VIRGL_FORMAT_R16_UNORM, {DRM_FORMAT_R16, 2}},
    {VIRGL_FORMAT_R16G16B16A16_FLOAT, {DRM_FORMAT_ABGR16161616F, 8}},
    {VIRGL_FORMAT_R10G10B10A2_UNORM, {DRM_FORMAT_ABGR2101010, 4}},
    {VIRGL_FORMAT_NV12, {DRM_FORMAT_NV12, 1}},
    {VIRGL_FORMAT_P010, {DRM_FORMAT_P010, 2}},
    {VIRGL_FORMAT_P210, {DRM_FORMAT_P210, 2}},
    {VIRGL_FORMAT_YV12, {DRM_FORMAT_YVU420, 1}},
    {VIRGL_FORMAT_Z16_UNORM, {DRM_FORMAT_INVALID, 2}},
    {VIRGL_FORMAT_Z24X8_UNORM, {DRM_FORMAT_INVALID, 4}},
    {VIRGL_FORMAT_Z24_UNORM_S8_UINT, {DRM_FORMAT_INVALID, 4}},
    {VIRGL_FORMAT_Z32_FLOAT, {DRM_FORMAT_INVALID, 4}},
    {VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT, {DRM_FORMAT_INVALID, 8}},
};

static std::optional<struct ResourceFormatInfo> VirglFormatInfo(uint32_t virglFormat) {
    auto it = virglFormatInfoMap.find(virglFormat);
    if (virglFormatInfoMap.end() != it) {
        return it->second;
    }
    return std::nullopt;
}

VirtioGpuResourceType GetResourceType(const struct stream_renderer_resource_create_args& args) {
    if (args.target == PIPE_BUFFER && args.bind == VIRGL_BIND_CUSTOM) {
        return VirtioGpuResourceType::PIPE;
    }

    if (args.format != VIRGL_FORMAT_R8_UNORM) {
        return VirtioGpuResourceType::COLOR_BUFFER;
    }
    if (args.bind & VIRGL_BIND_SAMPLER_VIEW) {
        return VirtioGpuResourceType::COLOR_BUFFER;
    }
    if (args.bind & VIRGL_BIND_RENDER_TARGET) {
        return VirtioGpuResourceType::COLOR_BUFFER;
    }
    if (args.bind & VIRGL_BIND_SCANOUT) {
        return VirtioGpuResourceType::COLOR_BUFFER;
    }
    if (args.bind & VIRGL_BIND_CURSOR) {
        return VirtioGpuResourceType::COLOR_BUFFER;
    }
    if (!(args.bind & VIRGL_BIND_LINEAR)) {
        // Always treat large single dimensional R8 requests as buffers, even
        // if they didn't request linear binding
        const uint32_t largeBufferLimit = 16000;
        bool shouldUseBuffer = args.width > largeBufferLimit && args.height == 1 &&
                               args.depth == 1 && args.array_size == 1;
        if (shouldUseBuffer) {
            return VirtioGpuResourceType::BUFFER;
        }
        return VirtioGpuResourceType::COLOR_BUFFER;
    }

    return VirtioGpuResourceType::BUFFER;
}

#if defined(__ANDROID__)
struct AhbDrmFormatInfo {
    uint32_t drmFourcc;
    uint32_t bytesPerPixel;
};

std::optional<AhbDrmFormatInfo> GetAhbDrmFormatInfo(uint32_t ahbFormat) {
    switch (ahbFormat) {
        case AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_ABGR8888, 4};
        case AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_XBGR8888, 4};
        case AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_BGR888, 3};
        case AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_RGB565, 2};
        case 5:  // AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM (VNDK / HAL_PIXEL_FORMAT_BGRA_8888)
            return AhbDrmFormatInfo{DRM_FORMAT_ARGB8888, 4};
        case AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT:
            return AhbDrmFormatInfo{DRM_FORMAT_ABGR16161616F, 8};
        case AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_ABGR2101010, 4};
        case AHARDWAREBUFFER_FORMAT_R8_UNORM:
            return AhbDrmFormatInfo{DRM_FORMAT_R8, 1};
        default:
            return std::nullopt;
    }
}
#endif

// Fills `outHandle` from an exported descriptor for stream_renderer_export_blob():
// owned descriptors are transferred out of ManagedDescriptor to the VMM, while
// Android PLATFORM_AHB handles are returned borrowed for the lifetime of the
// resource (owned internally by the ColorBuffer/Buffer or mBlobMemory).
// Returns 0 on success, -EINVAL if the descriptor could not be obtained.
int fillExportHandle(uint32_t resourceId, struct stream_renderer_handle* outHandle,
                     BlobDescriptorType& descriptorInfo) {
    if (!outHandle) {
        return -EINVAL;
    }
    if (auto* managed = std::get_if<ManagedDescriptor>(&descriptorInfo.descriptor)) {
        auto rawDescriptorOpt = managed->release();
        if (!rawDescriptorOpt) {
            return -EINVAL;
        }
        auto rawDescriptor = *rawDescriptorOpt;
#ifdef _WIN32
        outHandle->os_handle = static_cast<int64_t>(reinterpret_cast<intptr_t>(rawDescriptor));
#else
        if (rawDescriptor < 0) {
            return -EINVAL;
        }
        outHandle->os_handle = static_cast<int64_t>(rawDescriptor);
#endif
        outHandle->handle_type = descriptorInfo.streamHandleType;
        return 0;
    }
    const ExternalHandleType rawHandle = std::get<ExternalHandleType>(descriptorInfo.descriptor);
    if (descriptorInfo.streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB && rawHandle == 0) {
        GFXSTREAM_ERROR("Failed to export resource %u: null AHardwareBuffer handle.", resourceId);
        return -EINVAL;
    }
    outHandle->os_handle = rawHandle;
    outHandle->handle_type = descriptorInfo.streamHandleType;
    return 0;
}

}  // namespace

/*static*/
std::optional<VirtioGpuResource> VirtioGpuResource::Create(
    const struct stream_renderer_resource_create_args* args, struct iovec* iov, uint32_t num_iovs) {

    const auto resourceType = GetResourceType(*args);
    GFXSTREAM_DEBUG("resource id: %u, type: %d", args->handle, (int)resourceType);
    if (resourceType == VirtioGpuResourceType::BLOB) {
        GFXSTREAM_ERROR("Failed to create resource: encountered blob.");
        return std::nullopt;
    }

    if (resourceType == VirtioGpuResourceType::PIPE) {
        // Frontend only resource.
    } else if (resourceType == VirtioGpuResourceType::BUFFER) {
        const uint64_t bufferSize =
            static_cast<uint64_t>(args->width) * static_cast<uint64_t>(args->height);
        if (!FrameBuffer::getFB()->createBufferWithResourceHandle(bufferSize, args->handle)) {
            GFXSTREAM_ERROR("Failed to create buffer with resource handle %d.", args->handle);
            return std::nullopt;
        }
    } else if (resourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        auto formatOpt = ToGfxstreamFormat(args->format);
        if (!formatOpt) {
            GFXSTREAM_ERROR("Failed to create resource: unsupported format %d", args->format);
            return std::nullopt;
        }
        auto format = *formatOpt;
        const bool linear = (args->bind & VIRGL_BIND_LINEAR) != 0;

        if (!FrameBuffer::getFB()->createColorBufferWithResourceHandle(args->width, args->height,
                                                                       format, args->handle, linear)) {
            const std::string formatString = ToString(format);
            GFXSTREAM_ERROR("Failed to create color buffer with resource handle %d. (%dx%d, format: %s)",
                            args->handle, args->width, args->height, formatString.c_str());
            return std::nullopt;
        }
        FrameBuffer::getFB()->setGuestManagedColorBufferLifetime(true /* guest manages lifetime */);
        FrameBuffer::getFB()->openColorBuffer(args->handle);
    } else {
        GFXSTREAM_ERROR("Failed to create resource: unhandled type.");
        return std::nullopt;
    }

    VirtioGpuResource resource;
    resource.mId = args->handle;
    resource.mResourceType = resourceType;
    resource.mCreateArgs = *args;

    resource.AttachIov(iov, num_iovs);

    return resource;
}

/*static*/ VirtioGpuResourceType VirtioGpuResource::ClassifyImportResourceType(
    const struct stream_renderer_import_data& importData) {
    if (!(importData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_INFO)) {
        return VirtioGpuResourceType::BUFFER;
    }
    const bool isR8Format = (importData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT)
                                ? (importData.virgl_format == VIRGL_FORMAT_R8_UNORM)
                                : (importData.info_3d.drm_fourcc == DRM_FORMAT_R8);
    if (isR8Format && importData.info_3d.height == 1) {
        return VirtioGpuResourceType::BUFFER;
    }
    return VirtioGpuResourceType::COLOR_BUFFER;
}

/*static*/ std::optional<struct stream_renderer_resource_create_args>
VirtioGpuResource::BuildImportedCreateArgs(uint32_t resourceId, VirtioGpuResourceType resourceType,
                                           const struct stream_renderer_import_data& importData) {
    if (!(importData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_INFO)) {
        return std::nullopt;
    }
    std::optional<uint32_t> virglFormatOpt;
    if (importData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
        if (ToGfxstreamFormat(importData.virgl_format).has_value()) {
            virglFormatOpt = importData.virgl_format;
        }
    } else {
        virglFormatOpt = DrmFourccToVirglFormat(importData.info_3d.drm_fourcc);
    }
    if (!virglFormatOpt) {
        if (importData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
            GFXSTREAM_WARNING(
                "Imported resource %u has unmapped 3D virgl_format %u; leaving 3D metadata unset.",
                resourceId, importData.virgl_format);
        } else {
            GFXSTREAM_WARNING(
                "Imported resource %u has unmapped 3D format (drm_fourcc=0x%x); leaving 3D "
                "metadata unset.",
                resourceId, importData.info_3d.drm_fourcc);
        }
        return std::nullopt;
    }
    struct stream_renderer_resource_create_args createArgs = {};
    createArgs.handle = resourceId;
    createArgs.target =
        (resourceType == VirtioGpuResourceType::BUFFER) ? PIPE_BUFFER : PIPE_TEXTURE_2D;
    createArgs.format = *virglFormatOpt;
    createArgs.bind = (resourceType == VirtioGpuResourceType::BUFFER) ? VIRGL_BIND_LINEAR
                                                                      : VIRGL_BIND_RENDER_TARGET;
    // Match the backend import, which clamps zero ColorBuffer dimensions to 1 and
    // sizes Buffers by importData.size.
    if (resourceType == VirtioGpuResourceType::BUFFER) {
        createArgs.width = importData.info_3d.width != 0
                               ? importData.info_3d.width
                               : static_cast<uint32_t>(std::min<uint64_t>(
                                     importData.size, std::numeric_limits<uint32_t>::max()));
        createArgs.height = 1;
    } else {
        createArgs.width = std::max<uint32_t>(importData.info_3d.width, 1);
        createArgs.height = std::max<uint32_t>(importData.info_3d.height, 1);
    }
    createArgs.depth = 1;
    createArgs.array_size = 1;
    return createArgs;
}

/*static*/ std::optional<VirtioGpuResource> VirtioGpuResource::Create(
    const gfxstream::host::FeatureSet& features, uint32_t pageSize, uint32_t contextId,
    uint32_t resourceId, const struct stream_renderer_resource_create_args* createArgs,
    const struct stream_renderer_create_blob* createBlobArgs,
    const struct stream_renderer_handle* handle) {
    const bool isGuestHandleBlob =
        createBlobArgs->blob_id != 0 && features.ExternalBlob.enabled() &&
        createBlobArgs->blob_mem == STREAM_BLOB_MEM_GUEST &&
        (createBlobArgs->blob_flags & STREAM_BLOB_FLAG_CREATE_GUEST_HANDLE);
    if (isGuestHandleBlob) {
        if (createArgs != nullptr) {
            GFXSTREAM_ERROR("Failed to create blob %u (ctx=%u, blob_id=%" PRIu64
                            "): external guest handle cannot be combined with 3D resource args.",
                            resourceId, contextId, createBlobArgs->blob_id);
            return std::nullopt;
        }
        if (!handle) {
            GFXSTREAM_ERROR("Failed to create blob %u (ctx=%u, blob_id=%" PRIu64
                            "): missing external guest handle.",
                            resourceId, contextId, createBlobArgs->blob_id);
            return std::nullopt;
        }
#if defined(__linux__) || defined(__QNX__)
        if (handle->os_handle < 0 || handle->os_handle > std::numeric_limits<int>::max()) {
            GFXSTREAM_ERROR("Failed to create blob %u (ctx=%u, blob_id=%" PRIu64
                            "): invalid guest handle fd %" PRId64 ".",
                            resourceId, contextId, createBlobArgs->blob_id, handle->os_handle);
            return std::nullopt;
        }
#elif defined(_WIN32)
        if (handle->os_handle == 0 || handle->os_handle == -1) {
            GFXSTREAM_ERROR("Failed to create blob %u (ctx=%u, blob_id=%" PRIu64
                            "): invalid Win32 guest handle %" PRId64 ".",
                            resourceId, contextId, createBlobArgs->blob_id, handle->os_handle);
            return std::nullopt;
        }
#else
        GFXSTREAM_ERROR("Failed to create blob: unimplemented external blob.");
        return std::nullopt;
#endif
    }

    VirtioGpuResource resource;
    bool ownsBackendResource = false;
    struct BackendResourceGuard {
        VirtioGpuResource* resource = nullptr;
        bool* active = nullptr;
        ~BackendResourceGuard() {
            if (*active) {
                if (auto* fb = FrameBuffer::getFB()) {
                    if (resource->mResourceType == VirtioGpuResourceType::BUFFER) {
                        fb->closeBuffer(resource->mId);
                    } else if (resource->mResourceType == VirtioGpuResourceType::COLOR_BUFFER) {
                        fb->destroyColorBuffer(resource->mId);
                    }
                }
            }
        }
    } backendGuard{&resource, &ownsBackendResource};

    std::optional<BlobDescriptorInfo> descriptorInfoOpt;
    bool descriptorFromBackendExport = false;

    if (createArgs != nullptr) {
        auto resourceType = GetResourceType(*createArgs);
        if (resourceType != VirtioGpuResourceType::BUFFER &&
            resourceType != VirtioGpuResourceType::COLOR_BUFFER) {
            GFXSTREAM_ERROR("failed to create blob resource: unhandled type.");
            return std::nullopt;
        }

        auto resourceOpt = Create(createArgs, nullptr, 0);
        if (!resourceOpt) {
            return std::nullopt;
        }
        resource = std::move(*resourceOpt);
        ownsBackendResource = true;

        if (resourceType == VirtioGpuResourceType::BUFFER) {
            descriptorInfoOpt = FrameBuffer::getFB()->exportBuffer(resourceId);
        } else {
            descriptorInfoOpt = FrameBuffer::getFB()->exportColorBuffer(resourceId);
        }
        descriptorFromBackendExport = descriptorInfoOpt.has_value();
    } else {
        resource.mResourceType = VirtioGpuResourceType::BLOB;
    }

    resource.mId = resourceId;
    resource.mCreateBlobArgs = *createBlobArgs;
    if (contextId != 0) {
        resource.mCreateContextId = contextId;
    }

    if (createBlobArgs->blob_id == 0) {
        RingBlobMemory memory;
        if (features.ExternalBlob.enabled()) {
            memory = RingBlob::CreateWithShmem(resourceId, createBlobArgs->size);
        } else {
            memory = RingBlob::CreateWithHostMemory(resourceId, createBlobArgs->size, pageSize);
        }
        if (!memory) {
            GFXSTREAM_ERROR("Failed to create blob: failed to create ring blob.");
            return std::nullopt;
        }
        resource.mBlobMemory.emplace(std::move(memory));
    } else if (isGuestHandleBlob) {
#if defined(__linux__) || defined(__QNX__)
        ManagedDescriptor managedHandle(static_cast<DescriptorType>(handle->os_handle));
        ExternalObjectManager::get()->addBlobDescriptorInfo(
            contextId, createBlobArgs->blob_id, std::move(managedHandle), handle->handle_type, 0,
            std::nullopt);
#elif defined(_WIN32)
        ManagedDescriptor managedHandle(
            reinterpret_cast<DescriptorType>(static_cast<intptr_t>(handle->os_handle)));
        ExternalObjectManager::get()->addBlobDescriptorInfo(contextId, createBlobArgs->blob_id,
                                                            std::move(managedHandle),
                                                            handle->handle_type, 0, std::nullopt);
#endif
    } else {
        // ExternalBlob picks the map_blob transport (descriptor vs. host-visible mapping); it
        // does not gate scanout, so a ColorBuffer's descriptor may be registered regardless of
        // the feature. Probe for it before falling back to a mapping.
        if (!descriptorInfoOpt) {
            descriptorInfoOpt = ExternalObjectManager::get()->removeBlobDescriptorInfo(
                contextId, createBlobArgs->blob_id);
        }
        if (descriptorInfoOpt) {
#if defined(__ANDROID__)
            // exportBuffer()/exportColorBuffer() return non-owning PLATFORM_AHB pointers; acquire a
            // reference right before transferring ownership to mBlobMemory so its deleter can
            // unconditionally release both those and vkGetMemoryAndroidHardwareBufferANDROID refs.
            if (descriptorFromBackendExport && descriptorInfoOpt->descriptorInfo.streamHandleType ==
                                                   STREAM_HANDLE_TYPE_PLATFORM_AHB) {
                if (auto* raw = std::get_if<ExternalHandleType>(
                        &descriptorInfoOpt->descriptorInfo.descriptor)) {
                    auto* ahb = reinterpret_cast<AHardwareBuffer*>(static_cast<uintptr_t>(*raw));
                    if (ahb != nullptr) {
                        AHardwareBuffer_acquire(ahb);
                    }
                }
            }
            auto deleter = [](BlobDescriptorInfo* p) {
                if (p && p->descriptorInfo.streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB) {
                    if (auto* raw =
                            std::get_if<ExternalHandleType>(&p->descriptorInfo.descriptor)) {
                        auto* ahb =
                            reinterpret_cast<AHardwareBuffer*>(static_cast<uintptr_t>(*raw));
                        if (ahb != nullptr) {
                            AHardwareBuffer_release(ahb);
                        }
                    }
                }
                delete p;
            };
            resource.mBlobMemory.emplace(
                ExternalMemoryInfo(new BlobDescriptorInfo(std::move(*descriptorInfoOpt)), deleter));
#else
            (void)descriptorFromBackendExport;
            resource.mBlobMemory.emplace(
                std::make_shared<BlobDescriptorInfo>(std::move(*descriptorInfoOpt)));
#endif
        } else {
            auto memoryMappingOpt =
                ExternalObjectManager::get()->removeMapping(contextId, createBlobArgs->blob_id);
            if (!memoryMappingOpt) {
                GFXSTREAM_ERROR("Failed to create blob: no external blob descriptor or mapping.");
                return std::nullopt;
            }
            resource.mBlobMemory.emplace(std::move(*memoryMappingOpt));
        }
    }

    ownsBackendResource = false;
    return resource;
}

/*static*/ std::optional<VirtioGpuResource> VirtioGpuResource::Create(
    uint32_t resourceId, const struct stream_renderer_handle* importHandle,
    const struct stream_renderer_import_data* importData) {
    if (!importHandle || !importData) {
        GFXSTREAM_ERROR("Failed to import resource %u: missing import handle or data.", resourceId);
        return std::nullopt;
    }

    if (!FrameBuffer::getFB()) {
        GFXSTREAM_ERROR("Failed to import resource %u: FrameBuffer not initialized.", resourceId);
        return std::nullopt;
    }

    // Copy field-by-field so callers compiled against the prior 112-byte
    // stream_renderer_import_data layout (without virgl_format) never trigger an
    // out-of-bounds read when STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT is unset.
    struct stream_renderer_import_data resolvedImportData = {};
    resolvedImportData.flags = importData->flags;
    resolvedImportData.info_3d = importData->info_3d;
    resolvedImportData.info_vulkan = importData->info_vulkan;
    resolvedImportData.size = importData->size;
    if (resolvedImportData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT) {
        resolvedImportData.virgl_format = importData->virgl_format;
    }
    const bool isPlatformAhb =
#if defined(__ANDROID__)
        (importHandle->handle_type == STREAM_HANDLE_TYPE_PLATFORM_AHB);
#else
        false;
#endif
#if defined(__ANDROID__)
    if (isPlatformAhb && !(resolvedImportData.flags & STREAM_RENDERER_IMPORT_FLAG_3D_INFO) &&
        reinterpret_cast<void*>(static_cast<uintptr_t>(importHandle->os_handle)) != nullptr) {
        auto* ahb = static_cast<AHardwareBuffer*>(
            reinterpret_cast<void*>(static_cast<uintptr_t>(importHandle->os_handle)));
        AHardwareBuffer_Desc ahbDesc = {};
        AHardwareBuffer_describe(ahb, &ahbDesc);
        auto fmtInfo = GetAhbDrmFormatInfo(ahbDesc.format);
        if (!fmtInfo) {
            GFXSTREAM_ERROR(
                "Failed to import AHB resource %u: unsupported AHardwareBuffer format %u.",
                resourceId, ahbDesc.format);
            return std::nullopt;
        }
        const uint64_t strideBytes =
            static_cast<uint64_t>(ahbDesc.stride) * static_cast<uint64_t>(fmtInfo->bytesPerPixel);
        if (strideBytes > UINT32_MAX) {
            GFXSTREAM_ERROR("Failed to import AHB resource %u: stride overflow (%" PRIu64 ").",
                            resourceId, strideBytes);
            return std::nullopt;
        }
        resolvedImportData.flags |= STREAM_RENDERER_IMPORT_FLAG_3D_INFO;
        resolvedImportData.info_3d.width = ahbDesc.width;
        resolvedImportData.info_3d.height = ahbDesc.height;
        resolvedImportData.info_3d.drm_fourcc = fmtInfo->drmFourcc;
        resolvedImportData.info_3d.strides[0] = static_cast<uint32_t>(strideBytes);
    }
#endif

    // Platform AHB handles are always imported as ColorBuffers (importBuffer does not support
    // AHB), including 1D R8 AHBs that ClassifyImportResourceType would otherwise classify as
    // BUFFER.
    const auto resourceType = isPlatformAhb ? VirtioGpuResourceType::COLOR_BUFFER
                                            : ClassifyImportResourceType(resolvedImportData);
    if (resourceType == VirtioGpuResourceType::BUFFER) {
        if (!FrameBuffer::getFB()->importBuffer(resourceId, importHandle, &resolvedImportData)) {
            GFXSTREAM_ERROR("Failed to import buffer %u into FrameBuffer.", resourceId);
            return std::nullopt;
        }
    } else if (resourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        if (!FrameBuffer::getFB()->importColorBuffer(resourceId, importHandle,
                                                     &resolvedImportData)) {
            GFXSTREAM_ERROR("Failed to import color buffer %u into FrameBuffer.", resourceId);
            return std::nullopt;
        }
        FrameBuffer::getFB()->setGuestManagedColorBufferLifetime(true /* guest manages lifetime */);
        FrameBuffer::getFB()->openColorBuffer(resourceId);
    } else {
        GFXSTREAM_ERROR("Failed to import resource %u: unhandled type %d.", resourceId,
                        static_cast<int>(resourceType));
        return std::nullopt;
    }

    VirtioGpuResource resource;
    resource.mId = resourceId;
    resource.mResourceType = resourceType;
    resource.mCreateArgs = BuildImportedCreateArgs(resourceId, resourceType, resolvedImportData);
    return resource;
}

int VirtioGpuResource::Destroy() {
    if (mResourceType == VirtioGpuResourceType::BUFFER) {
        FrameBuffer::getFB()->closeBuffer(mId);
    } else if (mResourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        FrameBuffer::getFB()->closeColorBuffer(mId);
    }
    return 0;
}

int VirtioGpuResource::ImportHandle(const struct stream_renderer_handle* handle,
                                    const struct stream_renderer_import_data* import_data) {
    if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER) {
        GFXSTREAM_ERROR(
            "Failed to ImportResource: importing external handles to existing resources is only "
            "supported for ColorBuffer resources.");
        return -EINVAL;
    }

    auto colorBufferPtr = FrameBuffer::getFB()->findColorBuffer(mId);
    if (!colorBufferPtr) {
        GFXSTREAM_ERROR("Failed to ImportResource: could not find colorBuffer for res_handle: %d",
                        mId);
        return -EINVAL;
    }

    const bool preserveContent =
        (import_data->flags & STREAM_RENDERER_IMPORT_FLAG_PRESERVE_CONTENT);
    bool importSuccess = false;
    switch (handle->handle_type) {
#if GFXSTREAM_ENABLE_HOST_GLES
        case STREAM_HANDLE_TYPE_PLATFORM_EGL_NATIVE_PIXMAP:
            importSuccess = colorBufferPtr->importHandle(reinterpret_cast<void*>(handle->os_handle),
                                                         preserveContent);
            break;
#endif
        default:
            GFXSTREAM_ERROR(
                "Unsupported handle_type: 0x%x, specified for importing to resource: %d",
                handle->handle_type, mId);
            return -EINVAL;
    }

    return (importSuccess ? 0 : -EINVAL);
}

void VirtioGpuResource::AttachIov(struct iovec* iov, uint32_t num_iovs) {
    mIovs.clear();
    mLinear.clear();

    if (!iov || num_iovs == 0) {
        return;
    }

    size_t linearSize = 0;
    mIovs.reserve(num_iovs);
    for (uint32_t i = 0; i < num_iovs; ++i) {
        if (!SafeAddSizeT(linearSize, iov[i].iov_len, &linearSize)) {
            GFXSTREAM_ERROR("Failed to attach iov: total iov length overflows size_t for resource %d",
                            mId);
            mIovs.clear();
            return;
        }
        mIovs.push_back(iov[i]);
    }

    if (linearSize > 0) {
        mLinear.resize(linearSize, 0);
    }
}

void VirtioGpuResource::AttachToContext(VirtioGpuContextId contextId) {
    mAttachedToContexts.insert(contextId);
    mLatestAttachedContext = contextId;
}

void VirtioGpuResource::DetachFromContext(VirtioGpuContextId contextId) {
    mAttachedToContexts.erase(contextId);
    if (mLatestAttachedContext == contextId) {
        if (mAttachedToContexts.empty()) {
            mLatestAttachedContext.reset();
        } else {
            mLatestAttachedContext = *mAttachedToContexts.begin();
        }
        mHostPipe = nullptr;
    }
}

std::unordered_set<VirtioGpuContextId> VirtioGpuResource::GetAttachedContexts() const {
    return mAttachedToContexts;
}

void VirtioGpuResource::DetachIov() {
    mIovs.clear();
    mLinear.clear();
}

int VirtioGpuResource::Map(void** outAddress, uint64_t* outSize) {
    if (!mBlobMemory) {
        GFXSTREAM_ERROR("Failed to map resource %d: no blob memory to map.", mId);
        return -EINVAL;
    }

    void* hva = nullptr;
    uint64_t hvaSize = 0;

    if (std::holds_alternative<RingBlobMemory>(*mBlobMemory)) {
        auto& memory = std::get<RingBlobMemory>(*mBlobMemory);
        hva = memory->map();
        hvaSize = memory->size();
    } else if (std::holds_alternative<ExternalMemoryMapping>(*mBlobMemory)) {
        if (!mCreateBlobArgs) {
            GFXSTREAM_ERROR("failed to map resource %d: missing args.", mId);
            return -EINVAL;
        }
        auto& memory = std::get<ExternalMemoryMapping>(*mBlobMemory);
        hva = memory.addr;
        hvaSize = mCreateBlobArgs->size;
    } else {
        GFXSTREAM_ERROR("failed to map resource %d: no mappable memory.", mId);
        return -EINVAL;
    }

    if (outAddress) {
        *outAddress = hva;
    }
    if (outSize) {
        *outSize = hvaSize;
    }
    return 0;
}

int VirtioGpuResource::GetInfo(struct stream_renderer_resource_info* outInfo) const {
    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to get info: resource %d missing args.", mId);
        return ENOENT;
    }

    auto formatInfo = VirglFormatInfo(mCreateArgs->format);
    if (!formatInfo) {
        return EINVAL;
    }

    outInfo->drm_fourcc = formatInfo->drm_fourcc;
    // YV12 luma rows are 32-byte aligned to match GetTransferSize() and the
    // YUV converter's plane layout; every other format uses 16-byte alignment.
    const uint64_t strideAlignment = mCreateArgs->format == VIRGL_FORMAT_YV12 ? 32ULL : 16ULL;
    const uint64_t stride = AlignUpU64(
        static_cast<uint64_t>(mCreateArgs->width) * static_cast<uint64_t>(formatInfo->bpp),
        strideAlignment);
    if (stride > std::numeric_limits<uint32_t>::max()) {
        GFXSTREAM_ERROR("Failed to get info for resource %u: stride %" PRIu64
                        " overflows uint32_t (width=%u, format=%u).",
                        mId, stride, mCreateArgs->width, mCreateArgs->format);
        return EINVAL;
    }
    outInfo->stride = static_cast<uint32_t>(stride);
    outInfo->virgl_format = mCreateArgs->format;
    outInfo->handle = mCreateArgs->handle;
    outInfo->height = mCreateArgs->height;
    outInfo->width = mCreateArgs->width;
    outInfo->depth = mCreateArgs->depth;
    outInfo->flags = mCreateArgs->flags;
    outInfo->tex_id = 0;
    return 0;
}

int VirtioGpuResource::GetModifier(uint64_t* outModifier) const {
    if (!outModifier) {
        GFXSTREAM_ERROR("Failed to get modifier for resource %u: null output.", mId);
        return -EINVAL;
    }
    if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER) {
        GFXSTREAM_ERROR("Failed to get modifier for resource %u: not a ColorBuffer.", mId);
        return -EINVAL;
    }
    auto* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR("Failed to get modifier for resource %u: FrameBuffer not initialized.",
                        mId);
        return -EINVAL;
    }
    const std::optional<bool> linear = fb->isColorBufferLinearTiling(mId);
    if (!linear) {
        GFXSTREAM_ERROR("Failed to get modifier for resource %u: no Vulkan image.", mId);
        return -EINVAL;
    }
    *outModifier = *linear ? DRM_FORMAT_MOD_LINEAR : DRM_FORMAT_MOD_INVALID;
    return 0;
}

int VirtioGpuResource::GetAllocationSize(uint64_t* outSize) const {
    if (!outSize) {
        GFXSTREAM_ERROR("Failed to get allocation size for resource %u: null output.", mId);
        return -EINVAL;
    }
    if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER &&
        mResourceType != VirtioGpuResourceType::BUFFER) {
        GFXSTREAM_ERROR(
            "Failed to get allocation size for resource %u: not a ColorBuffer or Buffer.", mId);
        return -EINVAL;
    }
    auto* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR(
            "Failed to get allocation size for resource %u: FrameBuffer not initialized.", mId);
        return -EINVAL;
    }
    const std::optional<uint64_t> size =
        fb->getVulkanAllocationSize(mId, mResourceType == VirtioGpuResourceType::COLOR_BUFFER);
    if (!size) {
        GFXSTREAM_ERROR("Failed to get allocation size for resource %u: no Vulkan allocation.",
                        mId);
        return -EINVAL;
    }
    *outSize = *size;
    return 0;
}

int VirtioGpuResource::GetVulkanInfo(struct stream_renderer_vulkan_info* outInfo) const {
    if (!outInfo) {
        GFXSTREAM_ERROR("Failed to get Vulkan info for resource %u: null output.", mId);
        return -EINVAL;
    }
    auto fillVulkanInfo = [outInfo](const VulkanInfo& memoryVulkanInfo) {
        outInfo->memory_index = memoryVulkanInfo.memoryIndex;
        memcpy(outInfo->device_id.device_uuid, memoryVulkanInfo.deviceUUID,
               sizeof(outInfo->device_id.device_uuid));
        memcpy(outInfo->device_id.driver_uuid, memoryVulkanInfo.driverUUID,
               sizeof(outInfo->device_id.driver_uuid));
    };

    if (!mBlobMemory) {
        if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER &&
            mResourceType != VirtioGpuResourceType::BUFFER) {
            return -EINVAL;
        }
        auto* fb = FrameBuffer::getFB();
        if (!fb) {
            GFXSTREAM_ERROR(
                "Failed to get Vulkan info for resource %u: FrameBuffer not initialized.", mId);
            return -EINVAL;
        }
        std::optional<VulkanInfo> vkInfoOpt = (mResourceType == VirtioGpuResourceType::COLOR_BUFFER)
                                                  ? fb->getColorBufferVulkanInfo(mId)
                                                  : fb->getBufferVulkanInfo(mId);
        if (!vkInfoOpt) {
            GFXSTREAM_ERROR("Failed to get Vulkan info for resource %u: no Vulkan info available.",
                            mId);
            return -EINVAL;
        }
        fillVulkanInfo(*vkInfoOpt);
        return 0;
    }

    if (!std::holds_alternative<ExternalMemoryInfo>(*mBlobMemory)) {
        return -EINVAL;
    }
    const auto& memory = std::get<ExternalMemoryInfo>(*mBlobMemory);
    if (!memory->vulkanInfoOpt) {
        return -EINVAL;
    }
    fillVulkanInfo(*memory->vulkanInfoOpt);
    return 0;
}

int VirtioGpuResource::GetCaching(uint32_t* outCaching) const {
    if (!mBlobMemory) {
        GFXSTREAM_ERROR("failed to get caching for resource %d: no blob memory", mId);
        return -EINVAL;
    }

    if (std::holds_alternative<ExternalMemoryMapping>(*mBlobMemory)) {
        auto& memory = std::get<ExternalMemoryMapping>(*mBlobMemory);
        *outCaching = memory.caching;
        return 0;
    } else if (std::holds_alternative<ExternalMemoryInfo>(*mBlobMemory)) {
        auto& memory = std::get<ExternalMemoryInfo>(*mBlobMemory);
        *outCaching = memory->caching;
        return 0;
    } else if (std::holds_alternative<RingBlobMemory>(*mBlobMemory)) {
        *outCaching = STREAM_RENDERER_MAP_CACHE_CACHED;
        return 0;
    }

    GFXSTREAM_ERROR("failed to get caching for resource %d: unhandled type?", mId);
    return -EINVAL;
}

// Corresponds to Virtio GPU "TransferFromHost" commands and VMM requests to
// copy into display buffers.
int VirtioGpuResource::TransferRead(uint64_t offset, stream_renderer_box* box,
                                    std::optional<std::vector<struct iovec>> iovs) {
    if (!box) {
        GFXSTREAM_ERROR("Failed to transfer: missing box.");
        return -EINVAL;
    }

    // First, copy from the underlying backend resource to this resource's linear buffer:
    int ret = 0;
    if (mResourceType == VirtioGpuResourceType::BLOB) {
        GFXSTREAM_ERROR("Failed to transfer: unexpected blob.");
        return -EINVAL;
    } else if (mResourceType == VirtioGpuResourceType::PIPE) {
        ret = ReadFromPipeToLinear(offset, box);
    } else if (mResourceType == VirtioGpuResourceType::BUFFER) {
        ret = ReadFromBufferToLinear(offset, box);
    } else if (mResourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        // VMM display fallback (e.g. non-AHB DMA_BUF ColorBuffers) calls TransferRead with
        // caller-supplied target iovs on ColorBuffers that have no guest AttachIov backing.
        // Prefer importing the dmabuf directly in the Wayland bridge or crosvm GPU display and
        // blitting to an AHB instead of falling back to CPU TransferRead when supported.
        // Lazily allocate a linear staging buffer only when caller-supplied iovs are valid
        // and large enough to hold the full ColorBuffer transfer.
        if (mIovs.empty() && iovs && mCreateArgs) {
            if (box->w == 0U || box->h == 0U || box->x > mCreateArgs->width ||
                box->y > mCreateArgs->height || box->w > mCreateArgs->width - box->x ||
                box->h > mCreateArgs->height - box->y) {
                GFXSTREAM_ERROR(
                    "Failed to transfer: invalid box (%u,%u,%u,%u) for resource %d (%ux%u).",
                    box->x, box->y, box->w, box->h, mId, mCreateArgs->width, mCreateArgs->height);
                return -EINVAL;
            }
            size_t totalIovSize = 0;
            for (const auto& iov : *iovs) {
                if (iov.iov_len > 0 && !iov.iov_base) {
                    GFXSTREAM_ERROR("Failed to transfer: null caller iov base for resource %d.",
                                    mId);
                    return -EINVAL;
                }
                if (!SafeAddSizeT(totalIovSize, iov.iov_len, &totalIovSize)) {
                    GFXSTREAM_ERROR(
                        "Failed to transfer: caller iov length overflows for resource %d.", mId);
                    return -EINVAL;
                }
            }
            const size_t requiredSize =
                GetTransferSize(mCreateArgs->format, mCreateArgs->width, mCreateArgs->height, 0, 0,
                                mCreateArgs->width, mCreateArgs->height);
            const size_t transferStart =
                GetTransferOffset(mCreateArgs->format, mCreateArgs->width, mCreateArgs->height,
                                  box->x, box->y, box->w, box->h);
            const size_t transferLength =
                GetTransferSize(mCreateArgs->format, mCreateArgs->width, mCreateArgs->height,
                                box->x, box->y, box->w, box->h);
            size_t requiredIovSize = 0;
            if (!ToGfxstreamFormat(mCreateArgs->format) || requiredSize == 0 ||
                requiredSize == std::numeric_limits<size_t>::max() ||
                requiredSize > std::numeric_limits<uint32_t>::max() ||
                transferStart == std::numeric_limits<size_t>::max() || transferLength == 0 ||
                transferLength == std::numeric_limits<size_t>::max() ||
                !SafeAddSizeT(transferStart, transferLength, &requiredIovSize) ||
                requiredIovSize > requiredSize || requiredIovSize > totalIovSize) {
                GFXSTREAM_ERROR(
                    "Failed to transfer: invalid or undersized caller iovs for resource %d "
                    "(total=%zu, required_iov=%zu, surface=%zu).",
                    mId, totalIovSize, requiredIovSize, requiredSize);
                return -EINVAL;
            }
            if (!FrameBuffer::getFB()) {
                GFXSTREAM_ERROR("Failed to transfer: FrameBuffer is not initialized.");
                return -EINVAL;
            }
            if (mLinear.empty()) {
                mLinear.resize(requiredSize, 0);
            }
        }
        ret = ReadFromColorBufferToLinear(offset, box);
    } else {
        GFXSTREAM_ERROR("Failed to transfer: unhandled resource type.");
        return -EINVAL;
    }
    if (ret != 0) {
        GFXSTREAM_ERROR("Failed to transfer: failed to sync with backend resource.");
        return ret;
    }

    // Second, copy from this resource's linear buffer to the desired iov:
    if (iovs) {
        ret = TransferToIov(offset, box, *iovs);
    } else {
        ret = TransferToIov(offset, box, mIovs);
    }
    if (ret != 0) {
        GFXSTREAM_ERROR("Failed to transfer: failed to copy to iov.");
    }
    return ret;
}

int VirtioGpuResource::ReadToLinear() {
    if (mLinear.empty()) {
        GFXSTREAM_ERROR("Failed to sync resource %u to linear: no attached backing.", mId);
        return -EINVAL;
    }
    struct stream_renderer_box unusedBox = {};
    int ret = 0;
    if (mResourceType == VirtioGpuResourceType::BUFFER) {
        ret = ReadFromBufferToLinear(0, &unusedBox);
    } else if (mResourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        ret = ReadFromColorBufferToLinear(0, &unusedBox);
    } else {
        GFXSTREAM_ERROR("Failed to sync resource %u to linear: unsupported resource type %d.", mId,
                        static_cast<int>(mResourceType));
        return -EINVAL;
    }
    return ret > 0 ? -ret : ret;
}

// Corresponds to Virtio GPU "TransferToHost" commands.
int VirtioGpuResource::TransferWrite(uint64_t offset, stream_renderer_box* box,
                                     std::optional<std::vector<struct iovec>> iovs) {
    if (!box) {
        GFXSTREAM_ERROR("Failed to transfer: missing box.");
        return -EINVAL;
    }

    // First, copy from the desired iov to this resource's linear buffer:
    int ret = 0;
    if (iovs) {
        ret = TransferFromIov(offset, box, *iovs);
    } else {
        ret = TransferFromIov(offset, box, mIovs);
    }
    if (ret != 0) {
        GFXSTREAM_ERROR("Failed to transfer: failed to copy from iov.");
        return ret;
    }

    // Second, copy from this resource's linear buffer to the underlying backend resource:
    if (mResourceType == VirtioGpuResourceType::BLOB) {
        GFXSTREAM_ERROR("Failed to transfer: unexpected blob.");
        return -EINVAL;
    } else if (mResourceType == VirtioGpuResourceType::PIPE) {
        return WriteToPipeFromLinear(offset, box);
    } else if (mResourceType == VirtioGpuResourceType::BUFFER) {
        return WriteToBufferFromLinear(offset, box);
    } else if (mResourceType == VirtioGpuResourceType::COLOR_BUFFER) {
        return WriteToColorBufferFromLinear(offset, box);
    } else {
        GFXSTREAM_ERROR("Failed to transfer: unhandled resource type.");
        return -EINVAL;
    }
}

int VirtioGpuResource::ReadFromPipeToLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::PIPE) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not PIPE.", mId);
        return -EINVAL;
    }

    if (!mHostPipe) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing PIPE.", mId);
        return -EINVAL;
    }

    if (!box) {
        GFXSTREAM_ERROR("Failed to transfer: missing box.");
        return -EINVAL;
    }

    if (static_cast<size_t>(box->x) > mLinear.size() ||
        static_cast<size_t>(box->w) > mLinear.size() - static_cast<size_t>(box->x)) {
        GFXSTREAM_ERROR("mLinear is too small for pipe read! size: %zu, x: %u, w: %u",
                        mLinear.size(), box->x, box->w);
        return -EINVAL;
    }

    return mHostPipe->TransferFromHost(mLinear.data() + static_cast<size_t>(box->x), box->w);
}

int VirtioGpuResource::WriteToPipeFromLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::PIPE) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not PIPE.", mId);
        return -EINVAL;
    }

    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing args.", mId);
        return -EINVAL;
    }

    auto hostPipe = mHostPipe;
    if (!mHostPipe) {
        GFXSTREAM_ERROR("No hostPipe");
        return -EINVAL;
    }

    if (!box) {
        GFXSTREAM_ERROR("Failed to transfer: missing box.");
        return -EINVAL;
    }

    if (static_cast<size_t>(box->x) > mLinear.size() ||
        static_cast<size_t>(box->w) > mLinear.size() - static_cast<size_t>(box->x)) {
        GFXSTREAM_ERROR("mLinear is too small for pipe write! size: %zu, x: %u, w: %u",
                        mLinear.size(), box->x, box->w);
        return -EINVAL;
    }

    return mHostPipe->TransferToHost(mLinear.data() + static_cast<size_t>(box->x), box->w);
}

int VirtioGpuResource::ReadFromBufferToLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::BUFFER) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not BUFFER.", mId);
        return -EINVAL;
    }

    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing args.", mId);
        return -EINVAL;
    }

    const uint64_t requiredSize =
        static_cast<uint64_t>(mCreateArgs->width) * static_cast<uint64_t>(mCreateArgs->height);
    if (requiredSize == 0 || requiredSize > mLinear.size()) {
        GFXSTREAM_ERROR("mLinear is too small! size: %zu, required: %" PRIu64, mLinear.size(),
                        requiredSize);
        return -EINVAL;
    }

    auto* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR("Failed to transfer: FrameBuffer is not initialized for buffer %u.", mId);
        return -EINVAL;
    }
    if (!fb->readBuffer(mCreateArgs->handle, 0, requiredSize, mLinear.data())) {
        GFXSTREAM_ERROR("Failed to read buffer %u to linear.", mId);
        return -EINVAL;
    }
    return 0;
}

int VirtioGpuResource::WriteToBufferFromLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::BUFFER) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not BUFFER.", mId);
        return -EINVAL;
    }

    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing args.", mId);
        return -EINVAL;
    }

    const uint64_t requiredSize =
        static_cast<uint64_t>(mCreateArgs->width) * static_cast<uint64_t>(mCreateArgs->height);
    if (requiredSize == 0 || requiredSize > mLinear.size()) {
        GFXSTREAM_ERROR("mLinear is too small! size: %zu, required: %" PRIu64, mLinear.size(),
                        requiredSize);
        return -EINVAL;
    }

    auto* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR("Failed to transfer: FrameBuffer is not initialized for buffer %u.", mId);
        return -EINVAL;
    }
    if (!fb->updateBuffer(mCreateArgs->handle, 0, requiredSize, mLinear.data())) {
        GFXSTREAM_ERROR("Failed to update buffer %u from linear.", mId);
        return -EINVAL;
    }
    return 0;
}

int VirtioGpuResource::ReadFromColorBufferToLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not COLOR_BUFFER.", mId);
        return -EINVAL;
    }

    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing args.", mId);
        return -EINVAL;
    }

    auto formatOpt = ToGfxstreamFormat(mCreateArgs->format);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Failed to transfer: unsupported format %d", mCreateArgs->format);
        return -EINVAL;
    }
    auto format = *formatOpt;

    const size_t requiredSize = GetTransferSize(mCreateArgs->format, mCreateArgs->width,
                                                mCreateArgs->height, 0, 0,
                                                mCreateArgs->width, mCreateArgs->height);
    if (requiredSize == 0 || mLinear.size() < requiredSize) {
        GFXSTREAM_ERROR("mLinear is too small! size: %zu, required: %zu", mLinear.size(),
                        requiredSize);
        return -EINVAL;
    }

    FrameBuffer* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR("Failed to transfer: FrameBuffer is not initialized.");
        return -EINVAL;
    }

    // We always xfer the whole thing again from GL
    // since it's fiddly to calc / copy-out subregions
    bool ok = false;
    if (IsYuvFormat(format)) {
        ok = fb->readColorBufferYUV(mCreateArgs->handle, 0, 0, mCreateArgs->width,
                                    mCreateArgs->height, mLinear.data(), mLinear.size());
    } else {
        ok = fb->readColorBuffer(mCreateArgs->handle, 0, 0, mCreateArgs->width, mCreateArgs->height,
                                 format, mLinear.data(), mLinear.size());
    }
    if (!ok) {
        GFXSTREAM_ERROR("Failed to read ColorBuffer %u to linear.", mId);
        return -EINVAL;
    }

    return 0;
}

int VirtioGpuResource::WriteToColorBufferFromLinear(uint64_t offset, stream_renderer_box* box) {
    if (mResourceType != VirtioGpuResourceType::COLOR_BUFFER) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d is not COLOR_BUFFER.", mId);
        return -EINVAL;
    }

    if (!mCreateArgs) {
        GFXSTREAM_ERROR("Failed to transfer: resource %d missing args.", mId);
        return -EINVAL;
    }

    auto formatOpt = ToGfxstreamFormat(mCreateArgs->format);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Failed to transfer: unsupported format %d", mCreateArgs->format);
        return -EINVAL;
    }
    auto format = *formatOpt;

    const size_t requiredSize = GetTransferSize(mCreateArgs->format, mCreateArgs->width,
                                                mCreateArgs->height, 0, 0,
                                                mCreateArgs->width, mCreateArgs->height);
    if (requiredSize == 0 || mLinear.size() < requiredSize) {
        GFXSTREAM_ERROR("mLinear is too small! size: %zu, required: %zu", mLinear.size(),
                        requiredSize);
        return -EINVAL;
    }

    FrameBuffer* fb = FrameBuffer::getFB();
    if (!fb) {
        GFXSTREAM_ERROR("Failed to transfer: FrameBuffer is not initialized.");
        return -EINVAL;
    }

    // We always xfer the whole thing again to GL
    // since it's fiddly to calc / copy-out subregions
    if (!fb->updateColorBuffer(mCreateArgs->handle, 0, 0, mCreateArgs->width, mCreateArgs->height,
                               format, mLinear.data(), mLinear.size())) {
        GFXSTREAM_ERROR("Failed to update ColorBuffer %u from linear.", mId);
        return -EINVAL;
    }
    return 0;
}

int VirtioGpuResource::TransferToIov(uint64_t offset, const stream_renderer_box* box,
                                     std::optional<std::vector<struct iovec>> iovs) {
    if (iovs) {
        return TransferWithIov(offset, box, *iovs, TransferDirection::LINEAR_TO_IOV);
    } else {
        return TransferWithIov(offset, box, mIovs, TransferDirection::LINEAR_TO_IOV);
    }
}

int VirtioGpuResource::TransferFromIov(uint64_t offset, const stream_renderer_box* box,
                                       std::optional<std::vector<struct iovec>> iovs) {
    if (iovs) {
        return TransferWithIov(offset, box, *iovs, TransferDirection::IOV_TO_LINEAR);
    } else {
        return TransferWithIov(offset, box, mIovs, TransferDirection::IOV_TO_LINEAR);
    }
}

int VirtioGpuResource::TransferWithIov(uint64_t offset, const stream_renderer_box* box,
                                       const std::vector<struct iovec>& iovs,
                                       TransferDirection direction) {
    if (!mCreateArgs || !box) {
        GFXSTREAM_ERROR("failed to transfer: missing resource args.");
        return -EINVAL;
    }
    if (box->x > mCreateArgs->width || box->y > mCreateArgs->height) {
        GFXSTREAM_ERROR("failed to transfer: box out of range of resource");
        return -EINVAL;
    }
    if (box->w == 0U || box->h == 0U) {
        GFXSTREAM_ERROR("failed to transfer: empty transfer");
        return -EINVAL;
    }
    if (box->w > mCreateArgs->width - box->x || box->h > mCreateArgs->height - box->y) {
        GFXSTREAM_ERROR("failed to transfer: box overflows resource dimensions");
        return -EINVAL;
    }

    size_t linearBase =
        GetTransferOffset(mCreateArgs->format, mCreateArgs->width, mCreateArgs->height,
                          box->x, box->y, box->w, box->h);
    size_t start = linearBase;
    size_t length =
        GetTransferSize(mCreateArgs->format, mCreateArgs->width, mCreateArgs->height,
                        box->x, box->y, box->w, box->h);
    if (length == 0) {
        GFXSTREAM_ERROR("failed to transfer: nothing to transfer");
        return -EINVAL;
    }

    if (start > mLinear.size() || length > mLinear.size() - start) {
        GFXSTREAM_ERROR("failed to transfer: start + length overflows!");
        return -EINVAL;
    }
    const size_t end = start + length;

    uint32_t iovIndex = 0;
    size_t iovOffset = 0;
    size_t written = 0;
    char* linear = static_cast<char*>(mLinear.data());

    while (written < length) {
        if (iovIndex >= iovs.size()) {
            GFXSTREAM_ERROR("failed to transfer: write request overflowed iovs");
            return -EINVAL;
        }

        const char* iovBase_const = static_cast<const char*>(iovs[iovIndex].iov_base);
        char* iovBase = static_cast<char*>(iovs[iovIndex].iov_base);
        size_t iovLen = iovs[iovIndex].iov_len;
        size_t iovOffsetEnd = 0;
        if (!SafeAddSizeT(iovOffset, iovLen, &iovOffsetEnd)) {
            GFXSTREAM_ERROR("failed to transfer: iov offset overflows");
            return -EINVAL;
        }

        auto lower_intersect = std::max(iovOffset, start);
        auto upper_intersect = std::min(iovOffsetEnd, end);
        if (lower_intersect < upper_intersect) {
            size_t toWrite = upper_intersect - lower_intersect;
            switch (direction) {
                case TransferDirection::IOV_TO_LINEAR:
                    memcpy(linear + lower_intersect, iovBase_const + lower_intersect - iovOffset,
                           toWrite);
                    break;
                case TransferDirection::LINEAR_TO_IOV:
                    memcpy(iovBase + lower_intersect - iovOffset, linear + lower_intersect,
                           toWrite);
                    break;
                default:
                    GFXSTREAM_ERROR("failed to transfer: invalid synchronization dir");
                    return -EINVAL;
            }
            written += toWrite;
        }
        ++iovIndex;
        iovOffset = iovOffsetEnd;
    }

    return 0;
}

int VirtioGpuResource::ExportBlob(struct stream_renderer_handle* outHandle) {
    if (!outHandle) {
        GFXSTREAM_ERROR("Failed to export blob for resource %u: null output handle.", mId);
        return -EINVAL;
    }
    // For non-blob COLOR_BUFFER and BUFFER resources (CREATE_3D path), there is no mBlobMemory
    // set. Attempt to export the ColorBuffer or Buffer's external memory.
    if (!mBlobMemory && (mResourceType == VirtioGpuResourceType::COLOR_BUFFER ||
                         mResourceType == VirtioGpuResourceType::BUFFER)) {
        auto* fb = FrameBuffer::getFB();
        if (!fb) {
            GFXSTREAM_ERROR("Failed to export blob for resource %u: FrameBuffer not initialized.",
                            mId);
            return -EINVAL;
        }
        std::optional<BlobDescriptorInfo> descriptorInfoOpt =
            (mResourceType == VirtioGpuResourceType::COLOR_BUFFER) ? fb->exportColorBuffer(mId)
                                                                   : fb->exportBuffer(mId);
        if (!descriptorInfoOpt) {
            return -EINVAL;
        }
        return fillExportHandle(mId, outHandle, descriptorInfoOpt->descriptorInfo);
    }

    if (!mBlobMemory) {
        return -EINVAL;
    }

    if (std::holds_alternative<RingBlobMemory>(*mBlobMemory)) {
        auto& memory = std::get<RingBlobMemory>(*mBlobMemory);
        if (!memory->isExportable()) {
            return -EINVAL;
        }

        // Handle ownership transferred to VMM, Gfxstream keeps the mapping.
#ifdef _WIN32
        outHandle->os_handle =
            static_cast<int64_t>(reinterpret_cast<intptr_t>(memory->releaseHandle()));
#else
        outHandle->os_handle = static_cast<int64_t>(memory->releaseHandle());
#endif
        outHandle->handle_type = STREAM_HANDLE_TYPE_MEM_SHM;
        return 0;
    } else if (std::holds_alternative<ExternalMemoryInfo>(*mBlobMemory)) {
        auto& memory = std::get<ExternalMemoryInfo>(*mBlobMemory);
        int ret = fillExportHandle(mId, outHandle, memory->descriptorInfo);
        if (ret != 0) {
            GFXSTREAM_ERROR("failed to export blob for resource %u: failed to get raw handle.",
                            mId);
        }
        return ret;
    }

    return -EINVAL;
}

std::shared_ptr<RingBlob> VirtioGpuResource::ShareRingBlob() {
    if (!mBlobMemory) {
        return nullptr;
    }
    if (!std::holds_alternative<RingBlobMemory>(*mBlobMemory)) {
        return nullptr;
    }
    return std::get<RingBlobMemory>(*mBlobMemory);
}

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

std::optional<VirtioGpuResourceSnapshot> VirtioGpuResource::Snapshot() const {
    VirtioGpuResourceSnapshot resourceSnapshot;
    resourceSnapshot.set_id(mId);
    resourceSnapshot.set_type(static_cast<::gfxstream::host::snapshot::VirtioGpuResourceType>(mResourceType));

    if (mCreateArgs) {
        VirtioGpuResourceCreateArgs* snapshotCreateArgs = resourceSnapshot.mutable_create_args();
        snapshotCreateArgs->set_id(mCreateArgs->handle);
        snapshotCreateArgs->set_target(mCreateArgs->target);
        snapshotCreateArgs->set_format(mCreateArgs->format);
        snapshotCreateArgs->set_bind(mCreateArgs->bind);
        snapshotCreateArgs->set_width(mCreateArgs->width);
        snapshotCreateArgs->set_height(mCreateArgs->height);
        snapshotCreateArgs->set_depth(mCreateArgs->depth);
        snapshotCreateArgs->set_array_size(mCreateArgs->array_size);
        snapshotCreateArgs->set_last_level(mCreateArgs->last_level);
        snapshotCreateArgs->set_nr_samples(mCreateArgs->nr_samples);
        snapshotCreateArgs->set_flags(mCreateArgs->flags);
    }

    if (mCreateBlobArgs) {
        auto* snapshotCreateArgs = resourceSnapshot.mutable_create_blob_args();
        snapshotCreateArgs->set_mem(mCreateBlobArgs->blob_mem);
        snapshotCreateArgs->set_flags(mCreateBlobArgs->blob_flags);
        snapshotCreateArgs->set_id(mCreateBlobArgs->blob_id);
        snapshotCreateArgs->set_size(mCreateBlobArgs->size);
    }

    if (mBlobMemory) {
        if (std::holds_alternative<RingBlobMemory>(*mBlobMemory)) {
            auto& memory = std::get<RingBlobMemory>(*mBlobMemory);

            auto snapshotRingBlobOpt = memory->Snapshot();
            if (!snapshotRingBlobOpt) {
                GFXSTREAM_ERROR("Failed to snapshot ring blob for resource %d.", mId);
                return std::nullopt;
            }
            resourceSnapshot.mutable_ring_blob()->Swap(&*snapshotRingBlobOpt);
        } else if (std::holds_alternative<ExternalMemoryInfo>(*mBlobMemory)) {
            if (!mCreateBlobArgs) {
                GFXSTREAM_ERROR("Failed to snapshot resource %d: missing blob args?", mId);
                return std::nullopt;
            }
            auto snapshotDescriptorInfo = resourceSnapshot.mutable_external_memory_descriptor();
            auto contextId = mCreateContextId ? mCreateContextId : mLatestAttachedContext;
            if (contextId) {
                snapshotDescriptorInfo->set_context_id(*contextId);
            }
            snapshotDescriptorInfo->set_blob_id(mCreateBlobArgs->blob_id);
        } else if (std::holds_alternative<ExternalMemoryMapping>(*mBlobMemory)) {
            if (!mCreateBlobArgs) {
                GFXSTREAM_ERROR("Failed to snapshot resource %d: missing blob args?", mId);
                return std::nullopt;
            }
            auto snapshotDescriptorInfo = resourceSnapshot.mutable_external_memory_mapping();
            auto contextId = mCreateContextId ? mCreateContextId : mLatestAttachedContext;
            if (contextId) {
                snapshotDescriptorInfo->set_context_id(*contextId);
            }
            snapshotDescriptorInfo->set_blob_id(mCreateBlobArgs->blob_id);
        }
    }

    if (mLatestAttachedContext) {
        resourceSnapshot.set_latest_attached_context(*mLatestAttachedContext);
    }

    resourceSnapshot.mutable_attached_contexts()->Add(mAttachedToContexts.begin(),
                                                      mAttachedToContexts.end());

    return resourceSnapshot;
}

/*static*/ std::optional<VirtioGpuResource> VirtioGpuResource::Restore(
    const VirtioGpuResourceSnapshot& resourceSnapshot) {
    VirtioGpuResource resource = {};
    resource.mId = resourceSnapshot.id();
    resource.mResourceType = static_cast<VirtioGpuResourceType>(resourceSnapshot.type());

    if (resourceSnapshot.has_create_args()) {
        const auto& createArgsSnapshot = resourceSnapshot.create_args();
        resource.mCreateArgs = {
            .handle = createArgsSnapshot.id(),
            .target = createArgsSnapshot.target(),
            .format = createArgsSnapshot.format(),
            .bind = createArgsSnapshot.bind(),
            .width = createArgsSnapshot.width(),
            .height = createArgsSnapshot.height(),
            .depth = createArgsSnapshot.depth(),
            .array_size = createArgsSnapshot.array_size(),
            .last_level = createArgsSnapshot.last_level(),
            .nr_samples = createArgsSnapshot.nr_samples(),
            .flags = createArgsSnapshot.flags(),
        };
    }

    if (resourceSnapshot.has_create_blob_args()) {
        const auto& createArgsSnapshot = resourceSnapshot.create_blob_args();
        resource.mCreateBlobArgs = {
            .blob_mem = createArgsSnapshot.mem(),
            .blob_flags = createArgsSnapshot.flags(),
            .blob_id = createArgsSnapshot.id(),
            .size = createArgsSnapshot.size(),
        };
    }

    if (resourceSnapshot.has_ring_blob()) {
        auto resourceRingBlobOpt = RingBlob::Restore(resourceSnapshot.ring_blob());
        if (!resourceRingBlobOpt) {
            GFXSTREAM_ERROR("Failed to restore ring blob for resource %d", resource.mId);
            return std::nullopt;
        }
        resource.mBlobMemory.emplace(std::move(*resourceRingBlobOpt));
    } else if (resourceSnapshot.has_external_memory_descriptor()) {
        const auto& snapshotDescriptorInfo = resourceSnapshot.external_memory_descriptor();
        if (snapshotDescriptorInfo.has_context_id()) {
            resource.mCreateContextId = snapshotDescriptorInfo.context_id();
            auto descriptorInfoOpt = ExternalObjectManager::get()->removeBlobDescriptorInfo(
                snapshotDescriptorInfo.context_id(), snapshotDescriptorInfo.blob_id());
            if (!descriptorInfoOpt) {
                GFXSTREAM_ERROR("Failed to restore resource: failed to find blob descriptor info.");
                return std::nullopt;
            }

            resource.mBlobMemory.emplace(
                std::make_shared<BlobDescriptorInfo>(std::move(*descriptorInfoOpt)));
        }
    } else if (resourceSnapshot.has_external_memory_mapping()) {
        const auto& snapshotDescriptorInfo = resourceSnapshot.external_memory_mapping();
        if (snapshotDescriptorInfo.has_context_id()) {
            resource.mCreateContextId = snapshotDescriptorInfo.context_id();
            auto memoryMappingOpt = ExternalObjectManager::get()->removeMapping(
                snapshotDescriptorInfo.context_id(), snapshotDescriptorInfo.blob_id());
            if (memoryMappingOpt) {
                resource.mBlobMemory.emplace(std::move(*memoryMappingOpt));
            }
        }
        if (!resource.mBlobMemory && resource.mCreateBlobArgs && resource.mCreateBlobArgs->size > 0) {
            GFXSTREAM_WARNING(
                "Restoring fallback host memory (size=%llu) for orphaned blob resource %d "
                "(ctx=%d, blob=%llu)",
                static_cast<unsigned long long>(resource.mCreateBlobArgs->size), resource.mId,
                snapshotDescriptorInfo.has_context_id()
                    ? static_cast<int>(snapshotDescriptorInfo.context_id())
                    : -1,
                static_cast<unsigned long long>(snapshotDescriptorInfo.blob_id()));
            resource.mOrphanedBlobMemory =
                std::make_shared<AlignedMemory>(65536, resource.mCreateBlobArgs->size);
            if (resource.mOrphanedBlobMemory->addr) {
                std::memset(resource.mOrphanedBlobMemory->addr, 0, resource.mCreateBlobArgs->size);
                resource.mBlobMemory.emplace(HostMemInfo{
                    .addr = resource.mOrphanedBlobMemory->addr,
                    .caching = STREAM_RENDERER_MAP_CACHE_CACHED,
                });
            }
        }
    }

    if (resourceSnapshot.has_latest_attached_context()) {
        resource.mLatestAttachedContext = resourceSnapshot.latest_attached_context();
    } else {
        resource.mLatestAttachedContext = std::nullopt;
    }

    resource.mAttachedToContexts.insert(resourceSnapshot.attached_contexts().begin(),
                                        resourceSnapshot.attached_contexts().end());

    return resource;
}

#endif  // #ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

}  // namespace host
}  // namespace gfxstream
