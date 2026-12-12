// Copyright 2025 The Android Open Source Project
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

#ifndef VIRTGPU_GFXSTREAM_RENDERER_UNSTABLE_H
#define VIRTGPU_GFXSTREAM_RENDERER_UNSTABLE_H

#include "gfxstream/virtio-gpu-gfxstream-renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

// Enables the host to control which memory types the guest will be allowed to map. For types not
// in the mask, the bits HOST_VISIBLE and HOST_COHERENT will be removed.
#define STREAM_RENDERER_PARAM_HOST_VISIBLE_MEMORY_MASK 8

// Skip android opengles initiation. Used by aemu to skip android opengles initiation.
// aemu does its own initialization in qemu/android/android/android-emu/android/opengles.cpp.
// TODO(joshuaduong): Migrate aemu to use stream_renderer_init without this hack. This will
// require adding more options to customize the feature flags, etc.
#define STREAM_RENDERER_SKIP_OPENGLES_INIT 10

// Information about one device's memory mask.
struct stream_renderer_param_host_visible_memory_mask_entry {
    // Which device the mask applies to.
    struct stream_renderer_device_id device_id;
    // Memory types allowed to be host visible are 1, otherwise 0.
    uint32_t memory_type_mask;
};

// Information about the devices in the system with host visible memory type constraints.
struct stream_renderer_param_host_visible_memory_mask {
    // Points to a stream_renderer_param_host_visible_memory_mask_entry array.
    uint64_t entries;
    // Length of the entries array.
    uint64_t num_entries;
};

// Enables the host to control which GPU is used for rendering.
#define STREAM_RENDERER_PARAM_RENDERING_GPU 9

// STREAM_RENDERER_PARAM_RENDERER_FEATURES: stream_renderer_param::value is a pointer to a null
// terminated string of the form "<feature1 name>:[enabled|disabled],<feature 2 ...>".
#define STREAM_RENDERER_PARAM_RENDERER_FEATURES 11

VG_EXPORT void gfxstream_backend_setup_window(void* native_window_handle, int32_t window_x,
                                              int32_t window_y, int32_t window_width,
                                              int32_t window_height, int32_t fb_width,
                                              int32_t fb_height);

VG_EXPORT void gfxstream_backend_set_screen_mask(int width, int height, const uint8_t* rgbaData);

VG_EXPORT void gfxstream_backend_set_screen_background(int width, int height,
                                                       const uint8_t* rgbaData);

VG_EXPORT void stream_renderer_flush(uint32_t res_handle);

VG_EXPORT void* stream_renderer_platform_create_shared_egl_context(void);
VG_EXPORT int stream_renderer_platform_destroy_shared_egl_context(void*);

struct stream_renderer_resource_info {
    uint32_t handle;
    uint32_t virgl_format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t flags;
    uint32_t tex_id;
    uint32_t stride;
    int drm_fourcc;
};

VG_EXPORT int stream_renderer_resource_get_info(int res_handle,
                                                struct stream_renderer_resource_info* info);

VG_EXPORT int stream_renderer_suspend();

VG_EXPORT int stream_renderer_snapshot(const char* dir);

VG_EXPORT int stream_renderer_restore(const char* dir);

VG_EXPORT int stream_renderer_resume();

// Matches Resource3DInfo in rutabaga_gfx
struct stream_renderer_3d_info {
    uint32_t width;
    uint32_t height;
    uint32_t drm_fourcc;
    uint32_t strides[4];
    uint32_t offsets[4];
    uint64_t modifier;
};

#define STREAM_RENDERER_IMPORT_FLAG_3D_INFO (1 << 0)
#define STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO (1 << 1)
// When set, info_3d.modifier selects the exact image tiling of an imported ColorBuffer:
// DRM_FORMAT_MOD_LINEAR for linear tiling or DRM_FORMAT_MOD_INVALID for implementation-defined
// (optimal) tiling, as reported by stream_renderer_resource_get_modifier() in the exporter.
// Without it, the importer infers the tiling from the memory type.
#define STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER (1 << 2)
// When set, |virgl_format| specifies the Virgl protocol format of the imported 3D resource
// (used for formats such as depth/stencil that have no official DRM fourcc).
#define STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT (1 << 3)
#define STREAM_RENDERER_IMPORT_FLAG_RESOURCE_EXISTS (1 << 30)
#define STREAM_RENDERER_IMPORT_FLAG_PRESERVE_CONTENT (1 << 31)
struct stream_renderer_import_data {
    uint32_t flags;
    struct stream_renderer_3d_info info_3d;
    struct stream_renderer_vulkan_info info_vulkan;
    uint64_t size;
    // Valid only when STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT is set.
    uint32_t virgl_format;
};

VG_EXPORT int stream_renderer_import_resource(
    uint32_t res_handle, const struct stream_renderer_handle* import_handle,
    const struct stream_renderer_import_data* import_data);

// Exports the host sync object (e.g. a sync file) attached to |fence_id|, which must have been
// created with STREAM_RENDERER_FLAG_FENCE_SHAREABLE right after the guest acquired a sync object
// with GFXSTREAM_ACQUIRE_SYNC. Each fence can be exported once, and the caller takes ownership of
// handle->os_handle. Returns 0 on success, or -EINVAL if |fence_id| has no exportable sync object.
VG_EXPORT int stream_renderer_export_fence(uint64_t fence_id,
                                           struct stream_renderer_handle* handle);

// Reports the layout of the host image backing ColorBuffer resource |res_handle| as
// DRM_FORMAT_MOD_LINEAR (linear tiling) or DRM_FORMAT_MOD_INVALID (implementation-defined
// tiling), for use with STREAM_RENDERER_IMPORT_FLAG_3D_MODIFIER when importing the resource in
// another process. Returns 0 on success, or -EINVAL if |modifier| is null, the resource is
// unknown or not a ColorBuffer, or it has no Vulkan image.
VG_EXPORT int stream_renderer_resource_get_modifier(uint32_t res_handle, uint64_t* modifier);

// Reports the size in bytes of the host memory allocation backing 3D ColorBuffer or Buffer
// resource |res_handle|, which is the stream_renderer_import_data::size to use when importing a
// handle from stream_renderer_export_blob() in another process. Returns 0 on success, or -EINVAL
// if |size| is null, the resource is unknown or not a ColorBuffer/Buffer, or it has no Vulkan
// allocation.
VG_EXPORT int stream_renderer_resource_get_allocation_size(uint32_t res_handle, uint64_t* size);

// Copies the current host contents of 3D resource |res_handle| into its attached backing so a
// following partial stream_renderer_transfer_write_iov() preserves the bytes it does not cover.
// Used when another process may have modified the shared resource since the last transfer.
// Returns 0 on success, or -EINVAL if the resource is unknown or has no attached backing.
VG_EXPORT int stream_renderer_resource_sync_linear(uint32_t res_handle);

// Callback invoked when a guest Vulkan renderer operation (such as
// VkNativeBufferANDROID / VkImportColorBufferGOOGLE / VkImportBufferGOOGLE)
// references a ColorBuffer or Buffer |res_handle| that has not yet been
// imported into this process. Never invoked synchronously from VMM-thread
// stream_renderer_* metadata queries (such as
// stream_renderer_resource_get_allocation_size()).
//
// Threading: invoked on a renderer thread (for example an ASG RenderThread)
// with no VkEmulation or VkDecoderGlobalState mutex held. Because
// stream_renderer_* entry points are externally synchronized by the VMM, the
// callback must marshal stream_renderer_import_resource(|res_handle|, ...) onto
// the VMM thread (never calling stream_renderer_* concurrently with other VMM
// operations) and return 0 on success (or a negative errno if the resource
// cannot be imported), after which the renderer retries the lookup once. The
// callback must not call stream_renderer_set_missing_resource_callback().
typedef int (*stream_renderer_missing_resource_callback)(void* user_data, uint32_t res_handle);

// Registers (or clears, when |cb| is NULL) the callback invoked when a
// referenced ColorBuffer or Buffer resource is not yet present in this process.
// Clearing or replacing waits for any in-flight callback invocations to finish
// and therefore must not be called from inside the callback itself; if the
// callback marshals stream_renderer_import_resource() onto the VMM thread, the
// embedder must cancel/unblock any pending marshaled requests before calling
// stream_renderer_set_missing_resource_callback(NULL, NULL) or
// stream_renderer_teardown() on the VMM thread. Call after
// stream_renderer_init(); stream_renderer_teardown() also clears the callback.
VG_EXPORT void stream_renderer_set_missing_resource_callback(
    stream_renderer_missing_resource_callback cb, void* user_data);

struct GfxstreamMetrics {
    uint32_t render_thread_count;
};

VG_EXPORT int stream_renderer_get_metrics(struct GfxstreamMetrics* metrics);

// Describes a live guest Vulkan process whose state cannot be saved into a snapshot
// (for example, VulkanSnapshots is disabled or the process uses an unsupported Vulkan
// version or deny-listed package). |package_name| and |reason| are always non-null
// NUL-terminated strings (empty when unknown), with ASCII control characters replaced
// by spaces and length capped to 256 bytes (not validated as UTF-8), and are valid
// only for the duration of the |stream_renderer_vulkan_app_callback| invocation.
struct stream_renderer_vulkan_app_info {
    uint32_t ctx_id;
    uint64_t guest_pid;
    const char* package_name;
    const char* reason;
};

typedef void (*stream_renderer_vulkan_app_callback)(
    void* user_data, const struct stream_renderer_vulkan_app_info* info);

// Enumerates currently active non-snapshottable guest Vulkan processes and invokes
// |callback(user_data, &info)| once per deduplicated entry. |callback| is invoked
// after releasing internal VkDecoderGlobalState locking. Callers must serialize
// calls against stream_renderer_init() and stream_renderer_teardown(). Returns 0
// on success (including when Vulkan state has not been initialized yet), or -EINVAL
// if |callback| is null.
VG_EXPORT int stream_renderer_enumerate_non_snapshottable_vulkan_apps(
    void* user_data, stream_renderer_vulkan_app_callback callback);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif
