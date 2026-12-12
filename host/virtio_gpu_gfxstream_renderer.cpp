// Copyright 2019 The Android Open Source Project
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

extern "C" {
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
}  // extern "C"

#include <cinttypes>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "frame_buffer.h"
#include "gfxstream/strings.h"
#include "gfxstream/common/build_info.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/tracing.h"
#include "gfxstream/host/address_space_graphics.h"
#include "gfxstream/system/System.h"
#ifdef CONFIG_AEMU
#include "host-common/opengles.h"
#endif
#include "render-utils/Renderer.h"
#include "render-utils/RenderLib.h"
#include "render_thread.h"
#include "virtio_gpu_frontend.h"
#include "vulkan/vk_decoder_global_state.h"
#include "vulkan/vk_utils.h"
#include "vulkan/vulkan_dispatch.h"


using namespace std::literals;

using gfxstream::host::FrameBuffer;
using gfxstream::host::LogLevel;
using gfxstream::host::VirtioGpuFrontend;
using gfxstream::Renderer;
using gfxstream::RendererPtr;

namespace {

static VirtioGpuFrontend* sFrontend() {
    static VirtioGpuFrontend* p = new VirtioGpuFrontend;
    return p;
}

std::optional<gfxstream::host::FeatureSet>
ParseGfxstreamFeatures(const int rendererFlags,
                        const std::string& rendererFeatures) {
    if (gfxstream::base::getEnvironmentVariable("ANDROID_GFXSTREAM_EGL") == "1") {
        gfxstream::base::setEnvironmentVariable("ANDROID_EGL_ON_EGL", "1");
        gfxstream::base::setEnvironmentVariable("ANDROID_EMUGL_VERBOSE", "1");
    }
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");

    gfxstream::host::FeatureSet features;
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, EglOnEgl,
        rendererFlags & STREAM_RENDERER_FLAGS_USE_EGL_BIT ||
        gfxstream::base::getEnvironmentVariable("ANDROID_EGL_ON_EGL") == "1");
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(&features, VulkanExternalSync,
                                       rendererFlags & STREAM_RENDERER_FLAGS_VULKAN_EXTERNAL_SYNC);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GlAsyncSwap, false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GlDirectMem, false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GlDma, false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GlesDynamicVersion, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GlPipeChecksum, false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, GuestVulkanOnly,
        (rendererFlags & STREAM_RENDERER_FLAGS_USE_VK_BIT) &&
        !(rendererFlags & STREAM_RENDERER_FLAGS_USE_GLES_BIT));
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, HostComposition, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, NativeTextureDecompression, false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, NoDelayCloseColorBuffer, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, RefCountPipe,
        /*Resources are ref counted via guest file objects.*/ false);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, Surfaceless, rendererFlags & STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, SystemBlob,
        rendererFlags & STREAM_RENDERER_FLAGS_USE_SYSTEM_BLOB);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VirtioGpuFenceContexts, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VirtioGpuNativeSync, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VirtioGpuNext, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, Vulkan,
        rendererFlags & STREAM_RENDERER_FLAGS_USE_VK_BIT);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanBatchedDescriptorSetUpdate, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanAstcEmulation, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanEtc2Emulation, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanIgnoredHandles, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanNativeSwapchain,
        rendererFlags & STREAM_RENDERER_FLAGS_VULKAN_NATIVE_SWAPCHAIN_BIT);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanNullOptionalStrings, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanQueueSubmitWithCommands, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanShaderFloat16Int8, true);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(
        &features, VulkanSnapshots,
        gfxstream::base::getEnvironmentVariable("ANDROID_GFXSTREAM_CAPTURE_VK_SNAPSHOT") == "1");
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(&features, ExternalBlob,
                                            rendererFlags & STREAM_RENDERER_FLAGS_USE_EXTERNAL_BLOB);
    GFXSTREAM_SET_BOOL_FEATURE_ON_CONDITION(&features, VulkanEnsureCachedCoherentMemoryAvailable, true);

    for (const std::string& rendererFeature : gfxstream::Split(rendererFeatures, ",;")) {
        if (rendererFeature.empty()) continue;

        if (!features.processFeatureString(
                rendererFeature, std::string(gfxstream::host::kRendererFeaturesOverrideReason))) {
            GFXSTREAM_ERROR("Could not process the feature string: %s", rendererFeature.c_str());
            return std::nullopt;
        }
    }

    const bool externalBlobOverridden =
        features.ExternalBlob.getReason() == gfxstream::host::kRendererFeaturesOverrideReason;
    if (!externalBlobOverridden &&
        (features.SystemBlob.enabled() || features.VulkanAllocateHostVisibleAsUdmabuf.enabled())) {
        features.ExternalBlob.setEnabled(true);
        features.ExternalBlob.setReason(
            features.SystemBlob.enabled() ? "Required by SystemBlob"
                                          : "Required by VulkanAllocateHostVisibleAsUdmabuf");
    }

    if ((features.SystemBlob.enabled() || features.VulkanAllocateHostVisibleAsUdmabuf.enabled()) &&
        !features.ExternalBlob.enabled()) {
        GFXSTREAM_ERROR("The %s feature requires the ExternalBlob feature.",
                        features.SystemBlob.enabled() ? "SystemBlob"
                                                      : "VulkanAllocateHostVisibleAsUdmabuf");
        return std::nullopt;
    }
    if (features.VulkanNativeSwapchain.enabled() && !features.Vulkan.enabled()) {
        GFXSTREAM_ERROR("can't enable vulkan native swapchain, Vulkan is disabled");
        return std::nullopt;
    }

    return features;
}

std::optional<gfxstream::host::FeatureSet>
GetGfxstreamFeatures(const int rendererFlags,
                     const std::string& rendererFeaturesString,
                     const bool rendererInitializedExternally) {
    if (rendererInitializedExternally) {
#ifdef CONFIG_AEMU
        return FrameBuffer::getFB()->getFeatures();
#else
        GFXSTREAM_FATAL("Unexpected external renderer initialization.");
        return std::nullopt;
#endif
    }
    return ParseGfxstreamFeatures(rendererFlags, rendererFeaturesString);
}


// TODO(b/418238945): Remove this AEMU specific code if possible.
void MaybeConfigureRenderer(gfxstream::RenderLib& rendererLibrary) {
    if (const std::string& s_renderer = gfxstream::base::getEnvironmentVariable("ANDROID_EMU_RENDERER"); !s_renderer.empty()) {

        auto parse_renderer = [](std::string_view renderer) {
            if (renderer == "host"sv || renderer == "on"sv) {
                return SELECTED_RENDERER_HOST;
            } else if (renderer == "swiftshader"sv || renderer == "swiftshader_indirect"sv) {
                return SELECTED_RENDERER_SWIFTSHADER_INDIRECT;
            } else if (renderer == "lavapipe"sv) {
                return SELECTED_RENDERER_LAVAPIPE;
            } else if (renderer == "swangle"sv || renderer == "swangle_indirect"sv ||
                       renderer == "angle"sv || renderer == "angle_indirect"sv) {
                return SELECTED_RENDERER_ANGLE_INDIRECT;
            } else {
                return SELECTED_RENDERER_UNKNOWN;
            }
        };

        SelectedRenderer renderer = parse_renderer(s_renderer);
        if (renderer == SELECTED_RENDERER_UNKNOWN) {
            GFXSTREAM_FATAL("Unknown renderer specified in ANDROID_EMU_RENDERER envvar: ", s_renderer.c_str());
        }
        rendererLibrary.setRenderer(renderer);
    } else {
        // TODO: decouple from init and auto detect needed features in EmulationGl.
        rendererLibrary.setRenderer(SELECTED_RENDERER_SWIFTSHADER_INDIRECT);
    }
}

RendererPtr InitRenderer(uint32_t displayWidth,
                         uint32_t displayHeight,
                         int rendererFlags,
                         const gfxstream::host::FeatureSet& features) {
    GFXSTREAM_DEBUG("Initializing renderer with width:%u height:%u renderer-flags:0x%x",
                    displayWidth, displayHeight, rendererFlags);

    if (features.VulkanValidation.getValue().has_value() ||
        features.VulkanValidationIncludeFilter.getValue().has_value() ||
        features.VulkanValidationExcludeFilter.getValue().has_value()) {
        gfxstream::host::vk::ensureVulkanValidationLayersEnabled();
    }

    gfxstream::host::vk::vkDispatch(false /* don't use test ICD */);

    static gfxstream::RenderLibPtr sRendererLibrary = gfxstream::initLibrary();
    MaybeConfigureRenderer(*sRendererLibrary);

    RendererPtr renderer = sRendererLibrary->initRenderer(displayWidth, displayHeight, features, true);
    if (!renderer) {
        GFXSTREAM_ERROR("Failed to initialize renderer.");
        return nullptr;
    }

    // Avoid holding an owning reference in order to not block renderer shutdown.
    std::weak_ptr<Renderer> rendererWeak = renderer;
    gfxstream::host::AddressSpaceGraphicsContext::setConsumer(
        gfxstream::ConsumerInterface{
            .create = [rendererWeak](const gfxstream::AsgConsumerCreateInfo& info,
                                     gfxstream::Stream* loadStream) -> gfxstream::ConsumerHandle {
                if (auto renderer = rendererWeak.lock()) {
                    return renderer->addressSpaceGraphicsConsumerCreate(info, loadStream);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                    return nullptr;
                }
            },
            .destroy = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerDestroy(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .preSave = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerPreSave(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .globalPreSave = [rendererWeak]() {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->pauseAllPreSave();
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .save = [rendererWeak](void* consumer, gfxstream::Stream* stream) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerSave(consumer, stream);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .globalPostSave = [rendererWeak]() {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->resumeAll();
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .postSave = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerPostSave(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .postLoad = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .globalPreLoad = []() {
            },
            .reloadRingConfig = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerReloadRingConfig(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
            .waitForPause = [rendererWeak](void* consumer) -> bool {
                if (auto renderer = rendererWeak.lock()) {
                    return renderer->addressSpaceGraphicsConsumerWaitForPause(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                    return false;
                }
            },
            .cancelPreSave = [rendererWeak](void* consumer) {
                if (auto renderer = rendererWeak.lock()) {
                    renderer->addressSpaceGraphicsConsumerCancelPreSave(consumer);
                } else {
                    GFXSTREAM_WARNING("Renderer unavailable. Already shutting down?");
                }
            },
        });

    return renderer;
}

RendererPtr GetRenderer(uint32_t displayWidth,
                        uint32_t displayHeight,
                        int rendererFlags,
                        const gfxstream::host::FeatureSet& features,
                        const bool rendererInitializedExternally) {
    RendererPtr renderer;

    if (rendererInitializedExternally) {
#ifdef CONFIG_AEMU
        renderer = android_getOpenglesRenderer();
#else
        GFXSTREAM_FATAL("Unexpected external renderer initialization.");
        return nullptr;
#endif
    } else {
        renderer = InitRenderer(displayWidth, displayHeight, rendererFlags, features);
    }

    if (!renderer) {
        GFXSTREAM_ERROR("GetRenderer: renderer initialization failed.");
        return nullptr;
    }

    if (!FrameBuffer::waitUntilInitialized()) {
        GFXSTREAM_ERROR("GetRenderer: FrameBuffer failed to initialize or timed out.");
        return nullptr;
    }

    return renderer;
}

}  // namespace

extern "C" {

VG_EXPORT int stream_renderer_resource_create(struct stream_renderer_resource_create_args* args,
                                              struct iovec* iov, uint32_t num_iovs) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_create()");

    return sFrontend()->createResource(args, iov, num_iovs);
}

VG_EXPORT int stream_renderer_import_resource(
    uint32_t res_handle, const struct stream_renderer_handle* import_handle,
    const struct stream_renderer_import_data* import_data) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_import_resource()");

    return sFrontend()->importResource(res_handle, import_handle, import_data);
}

VG_EXPORT void stream_renderer_resource_unref(uint32_t res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_unref()");

    sFrontend()->unrefResource(res_handle);
}

VG_EXPORT void stream_renderer_context_destroy(uint32_t handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_context_destroy()");

    sFrontend()->destroyContext(handle);
}

VG_EXPORT int stream_renderer_submit_cmd(struct stream_renderer_command* cmd) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_submit_cmd()");

    return sFrontend()->processCommand(cmd);
}

VG_EXPORT int stream_renderer_transfer_read_iov(uint32_t handle, uint32_t ctx_id, uint32_t level,
                                                uint32_t stride, uint32_t layer_stride,
                                                struct stream_renderer_box* box, uint64_t offset,
                                                struct iovec* iov, int iovec_cnt) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_transfer_read_iov()");

    return sFrontend()->transferReadIov(handle, offset, box, iov, iovec_cnt);
}

VG_EXPORT int stream_renderer_transfer_write_iov(uint32_t handle, uint32_t ctx_id, int level,
                                                 uint32_t stride, uint32_t layer_stride,
                                                 struct stream_renderer_box* box, uint64_t offset,
                                                 struct iovec* iovec, unsigned int iovec_cnt) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_transfer_write_iov()");

    return sFrontend()->transferWriteIov(handle, offset, box, iovec, iovec_cnt);
}

VG_EXPORT void stream_renderer_get_cap_set(uint32_t set, uint32_t* max_ver, uint32_t* max_size) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_get_cap_set()");

    GFXSTREAM_TRACE_NAME_THREAD("Main Virtio Gpu Thread");

    // `max_ver` not useful
    return sFrontend()->getCapset(set, max_size);
}

VG_EXPORT void stream_renderer_fill_caps(uint32_t set, uint32_t version, void* caps) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_fill_caps()");

    // `version` not useful
    return sFrontend()->fillCaps(set, caps);
}

VG_EXPORT int stream_renderer_resource_attach_iov(int res_handle, struct iovec* iov, int num_iovs) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_attach_iov()");

    return sFrontend()->attachIov(res_handle, iov, num_iovs);
}

VG_EXPORT void stream_renderer_resource_detach_iov(int res_handle, struct iovec** iov,
                                                   int* num_iovs) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_detach_iov()");

    return sFrontend()->detachIov(res_handle);
}

VG_EXPORT void stream_renderer_ctx_attach_resource(int ctx_id, int res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_ctx_attach_resource()");

    sFrontend()->attachResource(ctx_id, res_handle);
}

VG_EXPORT void stream_renderer_ctx_detach_resource(int ctx_id, int res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_ctx_detach_resource()");

    sFrontend()->detachResource(ctx_id, res_handle);
}

VG_EXPORT int stream_renderer_resource_get_info(int res_handle,
                                                struct stream_renderer_resource_info* info) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_get_info()");

    return sFrontend()->getResourceInfo(res_handle, info);
}

VG_EXPORT void stream_renderer_flush(uint32_t res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_flush()");

    sFrontend()->flushResource(res_handle);
}

VG_EXPORT int stream_renderer_create_blob(uint32_t ctx_id, uint32_t res_handle,
                                          const struct stream_renderer_create_blob* create_blob,
                                          const struct iovec* iovecs, uint32_t num_iovs,
                                          const struct stream_renderer_handle* handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_create_blob()");

    return sFrontend()->createBlob(ctx_id, res_handle, create_blob, handle);
}

VG_EXPORT int stream_renderer_export_blob(uint32_t res_handle,
                                          struct stream_renderer_handle* handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_export_blob()");

    return sFrontend()->exportBlob(res_handle, handle);
}

VG_EXPORT int stream_renderer_resource_map(uint32_t res_handle, void** hvaOut, uint64_t* sizeOut) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_map()");

    return sFrontend()->resourceMap(res_handle, hvaOut, sizeOut);
}

VG_EXPORT int stream_renderer_resource_unmap(uint32_t res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_unmap()");

    return sFrontend()->resourceUnmap(res_handle);
}

VG_EXPORT int stream_renderer_context_create(uint32_t ctx_id, uint32_t nlen, const char* name,
                                             uint32_t context_init) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_context_create()");

    return sFrontend()->createContext(ctx_id, nlen, name, context_init);
}

VG_EXPORT int stream_renderer_create_fence(const struct stream_renderer_fence* fence) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_create_fence()");

    if (fence->flags & STREAM_RENDERER_FLAG_FENCE_SHAREABLE) {
        int ret = sFrontend()->acquireContextFence(fence->ctx_id, fence->fence_id);
        if (ret) {
            return ret;
        }
    }

    if (fence->flags & STREAM_RENDERER_FLAG_FENCE_RING_IDX) {
        sFrontend()->createFence(fence->fence_id, VirtioGpuRingContextSpecific{
                                                      .mCtxId = fence->ctx_id,
                                                      .mRingIdx = fence->ring_idx,
                                                  });
    } else {
        sFrontend()->createFence(fence->fence_id, VirtioGpuRingGlobal{});
    }

    return 0;
}

VG_EXPORT int stream_renderer_export_fence(uint64_t fence_id,
                                           struct stream_renderer_handle* handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_export_fence()");

    return sFrontend()->exportFence(fence_id, handle);
}

VG_EXPORT void* stream_renderer_platform_create_shared_egl_context() {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_platform_create_shared_egl_context()");

    return sFrontend()->platformCreateSharedEglContext();
}

VG_EXPORT int stream_renderer_platform_destroy_shared_egl_context(void* context) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_platform_destroy_shared_egl_context()");

    return sFrontend()->platformDestroySharedEglContext(context);
}

VG_EXPORT int stream_renderer_resource_map_info(uint32_t res_handle, uint32_t* map_info) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_map_info()");

    return sFrontend()->resourceMapInfo(res_handle, map_info);
}

VG_EXPORT int stream_renderer_vulkan_info(uint32_t res_handle,
                                          struct stream_renderer_vulkan_info* vulkan_info) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_vulkan_info()");

    return sFrontend()->vulkanInfo(res_handle, vulkan_info);
}

VG_EXPORT int stream_renderer_resource_get_modifier(uint32_t res_handle, uint64_t* modifier) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_get_modifier()");

    return sFrontend()->getResourceModifier(res_handle, modifier);
}

VG_EXPORT int stream_renderer_resource_get_allocation_size(uint32_t res_handle, uint64_t* size) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_get_allocation_size()");

    return sFrontend()->getResourceAllocationSize(res_handle, size);
}

VG_EXPORT int stream_renderer_resource_sync_linear(uint32_t res_handle) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_resource_sync_linear()");

    return sFrontend()->syncResourceLinear(res_handle);
}

VG_EXPORT void stream_renderer_set_missing_resource_callback(
    stream_renderer_missing_resource_callback cb, void* user_data) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_set_missing_resource_callback()");

    sFrontend()->setMissingResourceCallback(cb, user_data);
}

VG_EXPORT int stream_renderer_suspend() {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_suspend()");

    // TODO: move pauseAllPreSave() here after kumquat updated.

    return 0;
}

VG_EXPORT int stream_renderer_snapshot(const char* dir) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_snapshot()");

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
    return sFrontend()->snapshot(dir);
#else
    GFXSTREAM_ERROR("Snapshot save requested without support.");
    return -EINVAL;
#endif
}

VG_EXPORT int stream_renderer_restore(const char* dir) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_restore()");

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
    return sFrontend()->restore(dir);
#else
    GFXSTREAM_ERROR("Snapshot save requested without support.");
    return -EINVAL;
#endif
}

VG_EXPORT int stream_renderer_resume() {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_resume()");

    // TODO: move resumeAll() here after kumquat updated.

    return 0;
}

VG_EXPORT int stream_renderer_get_metrics(struct GfxstreamMetrics* metrics) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_get_metrics()");

    if (!metrics) {
        return -EINVAL;
    }

    metrics->render_thread_count = gfxstream::host::RenderThread::getActiveRenderThreadsCount();
    return 0;
}

VG_EXPORT int stream_renderer_enumerate_non_snapshottable_vulkan_apps(
    void* user_data, stream_renderer_vulkan_app_callback callback) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY,
                          "stream_renderer_enumerate_non_snapshottable_vulkan_apps()");

    if (!callback) {
        return -EINVAL;
    }

    auto* vkState = gfxstream::host::vk::VkDecoderGlobalState::tryGet();
    if (!vkState) {
        return 0;
    }

    const std::vector<gfxstream::host::vk::NonSnapshottableVulkanAppInfo> apps =
        vkState->getNonSnapshottableVulkanApps();
    for (const auto& app : apps) {
        GFXSTREAM_VERBOSE("Non-snapshottable Vulkan app: package='%s' app='%s' ctx=%u pid=%" PRIu64
                          " reason='%s'",
                          app.packageName.c_str(), app.applicationName.c_str(), app.contextId,
                          app.guestPid, app.reason.c_str());
        const struct stream_renderer_vulkan_app_info info = {
            .ctx_id = app.contextId,
            .guest_pid = app.guestPid,
            .package_name = app.packageName.c_str(),
            .reason = app.reason.c_str(),
        };
        callback(user_data, &info);
    }
    return 0;
}

VG_EXPORT int stream_renderer_init(struct stream_renderer_param* stream_renderer_params,
                                   uint64_t num_params) {
    // Required parameters.
    std::unordered_set<uint64_t> required_params{STREAM_RENDERER_PARAM_USER_DATA,
                                                 STREAM_RENDERER_PARAM_RENDERER_FLAGS,
                                                 STREAM_RENDERER_PARAM_FENCE_CALLBACK};

    // String names of the parameters.
    std::unordered_map<uint64_t, std::string> param_strings{
        {STREAM_RENDERER_PARAM_USER_DATA, "USER_DATA"},
        {STREAM_RENDERER_PARAM_RENDERER_FLAGS, "RENDERER_FLAGS"},
        {STREAM_RENDERER_PARAM_FENCE_CALLBACK, "FENCE_CALLBACK"},
        {STREAM_RENDERER_PARAM_WIN0_WIDTH, "WIN0_WIDTH"},
        {STREAM_RENDERER_PARAM_WIN0_HEIGHT, "WIN0_HEIGHT"},
        {STREAM_RENDERER_PARAM_DEBUG_CALLBACK, "DEBUG_CALLBACK"},
        {STREAM_RENDERER_PARAM_DEBUG_CALLBACK_EX, "DEBUG_CALLBACK_EX"},
        {STREAM_RENDERER_SKIP_OPENGLES_INIT, "SKIP_OPENGLES_INIT"},
    };

    // Print full values for these parameters:
    // Values here must not be pointers (e.g. callback functions), to avoid potentially identifying
    // someone via ASLR. Pointers in ASLR are randomized on boot, which means pointers may be
    // different between users but similar across a single user's sessions.
    // As a convenience, any value <= 4096 is also printed, to catch small or null pointer errors.
    std::unordered_set<uint64_t> printed_param_values{STREAM_RENDERER_PARAM_RENDERER_FLAGS,
                                                      STREAM_RENDERER_PARAM_WIN0_WIDTH,
                                                      STREAM_RENDERER_PARAM_WIN0_HEIGHT};

    // We may have unknown parameters, so this function is lenient.
    auto get_param_string = [&](uint64_t key) -> std::string {
        auto param_string = param_strings.find(key);
        if (param_string != param_strings.end()) {
            return param_string->second;
        } else {
            return "Unknown param with key=" + std::to_string(key);
        }
    };

    // Initialization data.
    uint32_t display_width = 0;
    uint32_t display_height = 0;
    void* renderer_cookie = nullptr;
    int renderer_flags = 0;
    std::string renderer_features_str;
    stream_renderer_fence_callback fence_callback = nullptr;
    stream_renderer_debug_callback log_callback = nullptr;
    stream_renderer_debug_callback_ex log_callback_ex = nullptr;
    bool rendererInitializedExternally = false;

    // Iterate all parameters that we support.
    GFXSTREAM_DEBUG("Reading stream renderer parameters:");
    for (uint64_t i = 0; i < num_params; ++i) {
        stream_renderer_param& param = stream_renderer_params[i];

        // Print out parameter we are processing. See comment above `printed_param_values` before
        // adding new prints.
        if (printed_param_values.find(param.key) != printed_param_values.end() ||
            param.value <= 4096) {
            GFXSTREAM_DEBUG("%s - %llu", get_param_string(param.key).c_str(),
                            static_cast<unsigned long long>(param.value));
        } else {
            // If not full value, print that it was passed.
            GFXSTREAM_DEBUG("%s", get_param_string(param.key).c_str());
        }

        // Removing every param we process will leave required_params empty if all provided.
        required_params.erase(param.key);

        switch (param.key) {
            case STREAM_RENDERER_PARAM_NULL:
                break;
            case STREAM_RENDERER_PARAM_USER_DATA: {
                renderer_cookie = reinterpret_cast<void*>(static_cast<uintptr_t>(param.value));
                break;
            }
            case STREAM_RENDERER_PARAM_RENDERER_FLAGS: {
                renderer_flags = static_cast<int>(param.value);
                break;
            }
            case STREAM_RENDERER_PARAM_FENCE_CALLBACK: {
                fence_callback = reinterpret_cast<stream_renderer_fence_callback>(
                    static_cast<uintptr_t>(param.value));
                break;
            }
            case STREAM_RENDERER_PARAM_WIN0_WIDTH: {
                display_width = static_cast<uint32_t>(param.value);
                break;
            }
            case STREAM_RENDERER_PARAM_WIN0_HEIGHT: {
                display_height = static_cast<uint32_t>(param.value);
                break;
            }
            case STREAM_RENDERER_PARAM_DEBUG_CALLBACK: {
                log_callback = reinterpret_cast<stream_renderer_debug_callback>(
                    static_cast<uintptr_t>(param.value));
                break;
            }
            case STREAM_RENDERER_PARAM_DEBUG_CALLBACK_EX: {
                GFXSTREAM_DEBUG("STREAM_RENDERER_PARAM_DEBUG_CALLBACK_EX passed");
                log_callback_ex = reinterpret_cast<stream_renderer_debug_callback_ex>(
                    static_cast<uintptr_t>(param.value));
                break;
            }
            case STREAM_RENDERER_SKIP_OPENGLES_INIT: {
                // AEMU currently does its own initialization in
                // qemu/android/android-emu/android/opengles.cpp.
                rendererInitializedExternally = static_cast<bool>(param.value);
                break;
            }
            case STREAM_RENDERER_PARAM_RENDERER_FEATURES: {
                renderer_features_str =
                    std::string(reinterpret_cast<const char*>(static_cast<uintptr_t>(param.value)));
                break;
            }
            default: {
                // We skip any parameters we don't recognize.
                GFXSTREAM_ERROR(
                    "Skipping unknown parameter key: %llu. May need to upgrade gfxstream.",
                    static_cast<unsigned long long>(param.key));
                break;
            }
        }
    }

    if (log_callback_ex) {
        gfxstream::host::SetGfxstreamLogCallback([log_callback_ex, log_user_data = renderer_cookie](
                                                     LogLevel level, const char* file, int line,
                                                     const char* function, const char* message) {
            stream_renderer_debug_ex log_info = {
                .file = file,
                .line = line,
                .function = function,
                .message = message,
            };

            switch (level) {
                case LogLevel::kFatal: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_ERROR;
                    break;
                }
                case LogLevel::kError: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_ERROR;
                    break;
                }
                case LogLevel::kWarning: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_WARN;
                    break;
                }
                case LogLevel::kInfo: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_INFO;
                    break;
                }
                case LogLevel::kDebug: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_DEBUG;
                    break;
                }
                case LogLevel::kVerbose: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_DEBUG;
                    break;
                }
            }

            log_callback_ex(log_user_data, &log_info);
        });
    } else if (log_callback) {
        gfxstream::host::SetGfxstreamLogCallback([log_callback, log_user_data = renderer_cookie](
                                                     LogLevel level, const char* file, int line,
                                                     const char* function, const char* message) {
            const std::string formatted =
                GetDefaultFormattedLog(level, file, line, function, message);

            stream_renderer_debug log_info = {
                .message = formatted.c_str(),
            };

            switch (level) {
                case LogLevel::kFatal: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_ERROR;
                    break;
                }
                case LogLevel::kError: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_ERROR;
                    break;
                }
                case LogLevel::kWarning: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_WARN;
                    break;
                }
                case LogLevel::kInfo: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_INFO;
                    break;
                }
                case LogLevel::kDebug: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_DEBUG;
                    break;
                }
                case LogLevel::kVerbose: {
                    log_info.debug_type = STREAM_RENDERER_DEBUG_DEBUG;
                    break;
                }
            }

            log_callback(log_user_data, &log_info);
        });
    }

    const std::string build_id = gfxstream::GetGfxstreamBuildId();
    GFXSTREAM_INFO("Gfxstream Renderer Version: %s", build_id.c_str());

    GFXSTREAM_DEBUG("Finished reading parameters");

    // Some required params not found.
    if (required_params.size() > 0) {
        GFXSTREAM_ERROR("Missing required parameters:");
        for (uint64_t param : required_params) {
            GFXSTREAM_ERROR("%s", get_param_string(param).c_str());
        }
        GFXSTREAM_ERROR("Failing initialization intentionally");
        return -EINVAL;
    }

#if GFXSTREAM_UNSTABLE_VULKAN_EXTERNAL_SYNC
    renderer_flags |= STREAM_RENDERER_FLAGS_VULKAN_EXTERNAL_SYNC;
#endif

    auto featuresOpt = GetGfxstreamFeatures(renderer_flags,
                                            renderer_features_str,
                                            rendererInitializedExternally);
    if (!featuresOpt) {
        GFXSTREAM_ERROR("Failed to initialize: failed to get Gfxstream features.");
        return -EINVAL;
    }
    gfxstream::host::FeatureSet features = std::move(*featuresOpt);

    gfxstream::host::InitializeTracing();

    // Set non product-specific callbacks
    gfxstream::host::vk::vk_util::setVkCheckCallbacks(
        std::make_unique<gfxstream::host::vk::vk_util::VkCheckCallbacks>(
            gfxstream::host::vk::vk_util::VkCheckCallbacks{
                .onVkErrorDeviceLost =
                    []() {
                        auto fb = FrameBuffer::getFB();
                        if (!fb) {
                            GFXSTREAM_ERROR(
                                "FrameBuffer not yet initialized. Dropping device lost event");
                            return;
                        }
                        fb->logVulkanDeviceLost();
                    },
            }));

    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_STREAM_RENDERER_CATEGORY, "stream_renderer_init()");

    auto renderer = GetRenderer(display_width, display_height, renderer_flags, features,
                                rendererInitializedExternally);
    if (!renderer) {
        GFXSTREAM_ERROR("Failed to initialize Gfxstream renderer!");
        return -EINVAL;
    }

    if (auto* fb = FrameBuffer::getFB()) {
        features = fb->getFeatures();
    }

    if (!features.MinimalLogging.enabled()) {
        GFXSTREAM_INFO("Gfxstream features:");

        for (const auto& [_, featureInfo] : features.map) {
            GFXSTREAM_INFO("    %s: %s (%s)", featureInfo->getName().c_str(),
                           featureInfo->getValueReadable().c_str(),
                           featureInfo->getReason().c_str());
        }
    }

    const int initRes = sFrontend()->init(renderer, renderer_cookie, features, fence_callback);
    if (initRes < 0) {
        GFXSTREAM_ERROR("Failed to initialize gfxstream frontend!");
        return initRes;
    }

    GFXSTREAM_INFO("Gfxstream initialized successfully!");
    return 0;
}

VG_EXPORT void gfxstream_backend_setup_window(void* native_window_handle, int32_t window_x,
                                              int32_t window_y, int32_t window_width,
                                              int32_t window_height, int32_t fb_width,
                                              int32_t fb_height) {
    sFrontend()->setupWindow(native_window_handle, window_x, window_y, window_width,
                               window_height, fb_width, fb_height);
}

VG_EXPORT void stream_renderer_teardown() {
    GFXSTREAM_INFO("Gfxstream shutting down.");
    sFrontend()->teardown();
    GFXSTREAM_INFO("Gfxstream shut down completed!");
}

VG_EXPORT void gfxstream_backend_set_screen_mask(int width, int height,
                                                 const uint8_t* rgbaData) {
    sFrontend()->setScreenMask(width, height, rgbaData);
}

VG_EXPORT void gfxstream_backend_set_screen_background(int width, int height,
                                                       const uint8_t* rgbaData) {
    sFrontend()->setScreenBackground(width, height, rgbaData);
}

static_assert(sizeof(struct stream_renderer_device_id) == 32,
              "stream_renderer_device_id must be 32 bytes");
static_assert(offsetof(struct stream_renderer_device_id, device_uuid) == 0,
              "stream_renderer_device_id.device_uuid must be at offset 0");
static_assert(offsetof(struct stream_renderer_device_id, driver_uuid) == 16,
              "stream_renderer_device_id.driver_uuid must be at offset 16");

static_assert(sizeof(struct stream_renderer_vulkan_info) == 36,
              "stream_renderer_vulkan_info must be 36 bytes");
static_assert(offsetof(struct stream_renderer_vulkan_info, memory_index) == 0,
              "stream_renderer_vulkan_info.memory_index must be at offset 0");
static_assert(offsetof(struct stream_renderer_vulkan_info, device_id) == 4,
              "stream_renderer_vulkan_info.device_id must be at offset 4");

static_assert(sizeof(struct stream_renderer_param_host_visible_memory_mask_entry) == 36,
              "stream_renderer_param_host_visible_memory_mask_entry must be 36 bytes");
static_assert(offsetof(struct stream_renderer_param_host_visible_memory_mask_entry, device_id) == 0,
              "stream_renderer_param_host_visible_memory_mask_entry.device_id must be at offset 0");
static_assert(
    offsetof(struct stream_renderer_param_host_visible_memory_mask_entry, memory_type_mask) == 32,
    "stream_renderer_param_host_visible_memory_mask_entry.memory_type_mask must be at offset 32");

static_assert(sizeof(struct stream_renderer_param_host_visible_memory_mask) == 16,
              "stream_renderer_param_host_visible_memory_mask must be 16 bytes");
static_assert(offsetof(struct stream_renderer_param_host_visible_memory_mask, entries) == 0,
              "stream_renderer_param_host_visible_memory_mask.entries must be at offset 0");
static_assert(offsetof(struct stream_renderer_param_host_visible_memory_mask, num_entries) == 8,
              "stream_renderer_param_host_visible_memory_mask.num_entries must be at offset 8");

static_assert(sizeof(struct stream_renderer_param) == 16, "stream_renderer_param must be 16 bytes");
static_assert(offsetof(struct stream_renderer_param, key) == 0,
              "stream_renderer_param.key must be at offset 0");
static_assert(offsetof(struct stream_renderer_param, value) == 8,
              "stream_renderer_param.value must be at offset 8");

static_assert(sizeof(struct GfxstreamMetrics) == 4, "GfxstreamMetrics must be 4 bytes");
static_assert(offsetof(struct GfxstreamMetrics, render_thread_count) == 0,
              "GfxstreamMetrics.render_thread_count must be at offset 0");

}  // extern "C"
