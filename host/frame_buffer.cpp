/*
* Copyright (C) 2011-2015 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include "frame_buffer.h"

#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/resource.h>
#endif
#include <time.h>

#include <algorithm>
#include <condition_variable>
#include <future>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if GFXSTREAM_ENABLE_HOST_GLES
#include "host/gl/gles_version_detector.h"
#include "OpenGLESDispatch/DispatchTables.h"
#include "OpenGLESDispatch/EGLDispatch.h"
#include "post_worker_gl.h"
#include "render_control.h"
#include "host/gl/render_thread_info_gl.h"
#include "host/gl/yuv_converter.h"
#include "gl/gles2_dec/gles2_dec.h"
#include "gl/glestranslator/egl/egl_global_info.h"
#endif

#include "color_buffer.h"
#include "gfxstream/ThreadAnnotations.h"
#include "gfxstream/Tracing.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/containers/Lookup.h"
#include "gfxstream/host/display_operations.h"
#include "gfxstream/host/global_state.h"
#include "gfxstream/host/guest_operations.h"
#include "gfxstream/host/hwc2.h"
#include "gfxstream/host/native_sub_window.h"
#include "gfxstream/host/renderer_operations.h"
#include "gfxstream/host/stream_utils.h"
#include "gfxstream/host/tracing.h"
#include "gfxstream/host/vm_operations.h"
#include "gfxstream/host/window_operations.h"
#include "gfxstream/shared_library.h"
#include "gfxstream/synchronization/Lock.h"
#include "gfxstream/system/System.h"
#include "host/gl/context_helper.h"
#include "render-utils/MediaNative.h"
#include "render-utils/snapshot_operations.h"
#include "render_thread_info.h"
#include "sync_thread.h"
#include "vulkan/color_buffer_vk.h"
#include "vulkan/display_vk.h"
#include "vulkan/post_worker_vk.h"
#include "vulkan/vk_common_operations.h"
#include "vulkan/vk_decoder_global_state.h"
#include "vulkan/vk_snapshot_app_filter.h"

namespace gfxstream {
namespace host {
namespace {

using gfxstream::Stream;
using gfxstream::base::AutoLock;
using gfxstream::base::WorkerProcessingResult;
using gfxstream::host::gl::GLESApi;
using gfxstream::host::gl::GLESApi_2;
using gfxstream::host::gl::GLESApi_CM;
#if GFXSTREAM_ENABLE_HOST_GLES
using gfxstream::host::gl::ContextHelper;
using gfxstream::host::gl::DisplaySurfaceGl;
using gfxstream::host::gl::EmulatedEglContext;
using gfxstream::host::gl::EmulatedEglFenceSync;
using gfxstream::host::gl::EmulatedEglWindowSurface;
using gfxstream::host::gl::EmulationGl;
using gfxstream::host::gl::GLES_DISPATCH_MAX_VERSION_2;
using gfxstream::host::gl::GLESDispatchMaxVersion;
using gfxstream::host::gl::PostWorkerGl;
using gfxstream::host::gl::RecursiveScopedContextBind;
using gfxstream::host::gl::TextureDraw;
#endif
using gfxstream::host::vk::AstcEmulationMode;
using gfxstream::host::vk::VkEmulation;
using gfxstream::host::vk::PostWorkerVk;

// Utility functions to handle missing emulationGl without crashing.
// It'll log the function name for better debugging of the cases where
// emulationGl should not be needed, i.e. when vulkan composition is enabled.
#define ENSURE_GL_EMULATION_VOID()  \
    if (!m_emulationGl) { \
        GFXSTREAM_ERROR("%s:%d - GL/EGL emulation not enabled.", __func__, __LINE__); \
        return; \
    }

#define ENSURE_GL_EMULATION_VALUE(val) \
    if (!m_emulationGl) { \
       GFXSTREAM_ERROR("%s:%d - GL/EGL emulation not enabled.", __func__, __LINE__); \
       return (val); \
    }

#define ENSURE_GL_EMULATION_FATAL() \
    if (!m_emulationGl) { \
        GFXSTREAM_FATAL("%s:%d - GL/EGL emulation not enabled.", __func__, __LINE__); \
    }

bool postOnlyOnMainThread() {
#if defined(__APPLE__) && !defined(QEMU_NEXT)
    return true;
#else
    return false;
#endif
}

static FrameBuffer* sFrameBuffer = NULL;

// Limit number of resources for validation and consistency checks
static constexpr uint32_t kNumMaxProcessResources = 5000;
static constexpr uint32_t kNumMaxColorBuffers = 16000;

// Host display ID the guest HWC uses for the outer screen of a foldable
// (is_pixel_fold). It gets its own m_onPost readback buffer, separate from
// the inner display 0.
static constexpr uint32_t kExternalFoldableDisplayId = 6;

// Version and magic numbers for framebuffer stream for validity checks.
// The version lives in render-utils/snapshot_operations.h so that embedders
// (e.g. AEMU's Snapshot.cpp) can fold it into their top-level snapshot version
// and reject old snapshots before loading any state.
static constexpr uint32_t kFramebufferSnapshotVersionNumber = kFramebufferSnapshotVersion;
static constexpr uint32_t kFramebufferSnapshotMagicNumber = 0xC0FFEEEE;

// A condition variable needed to wait for framebuffer initialization.
struct InitializedGlobals {
    std::mutex lock;
    std::condition_variable condVar;
};

enum class FrameBufferInitState : int {
    kPending = 0,
    kInitialized = 1,
    kFailed = 2,
};

// |sInitState| caches the framebuffer initialization state - this way
// the happy path doesn't need to lock the mutex.
static std::atomic<FrameBufferInitState> sInitState{FrameBufferInitState::kPending};

static bool isFrameBufferInitialized() {
    return sInitState.load(std::memory_order_acquire) == FrameBufferInitState::kInitialized;
}

static InitializedGlobals* sGlobals() {
    static InitializedGlobals* g = new InitializedGlobals;
    return g;
}

std::optional<GfxstreamFormat> GetGfxstreamFormat(
        const gfxstream::host::FeatureSet& features,
        const GLenum format,
        const FrameworkFormat frameworkFormat) {
    switch (frameworkFormat) {
        case FRAMEWORK_FORMAT_GL_COMPATIBLE: {
            break;
        }
        case FRAMEWORK_FORMAT_YV12: {
            return GfxstreamFormat::YV12;
        }
        case FRAMEWORK_FORMAT_YUV_420_888: {
            if (features.Yuv420888ToNv21.enabled()) {
                return GfxstreamFormat::NV21;
            } else {
                return GfxstreamFormat::YV21;
            }
        }
        case FRAMEWORK_FORMAT_NV12: {
            return GfxstreamFormat::NV12;
        }
        case FRAMEWORK_FORMAT_P010: {
            return GfxstreamFormat::P010;
        }
        default: {
            GFXSTREAM_ERROR("Unhandled framework format %d", frameworkFormat);
            return std::nullopt;
        }
    }

    switch (format) {
        case GL_RGB:
        case GL_RGB8:
            return GfxstreamFormat::R8G8B8_UNORM;
        case GL_RGB565_OES:
            return GfxstreamFormat::R5G6B5_UNORM;
        case GL_RGBA:
        case GL_RGBA8:
        case GL_RGB5_A1_OES:
        case GL_RGBA4_OES:
            return GfxstreamFormat::R8G8B8A8_UNORM;
        case GL_RGB10_A2:
        case GL_UNSIGNED_INT_10_10_10_2_OES:
            return GfxstreamFormat::R10G10B10A2_UNORM;
        case GL_RGB16F:
            return GfxstreamFormat::R16G16B16_FLOAT;
        case GL_RGBA16F:
            return GfxstreamFormat::R16G16B16A16_FLOAT;
        case GL_R8:
        case GL_RED:
        case GL_LUMINANCE:
            return GfxstreamFormat::R8_UNORM;
        case GL_BGRA_EXT:
            return GfxstreamFormat::B8G8R8A8_UNORM;
        case GL_BGR10_A2_ANGLEX:
            return GfxstreamFormat::B10G10R10A2_UNORM;
        case GL_R16_EXT:
            return GfxstreamFormat::R16_UNORM;
        case GL_RG8:
        case GL_RG:
            return GfxstreamFormat::R8G8_UNORM;
        case GL_DEPTH_COMPONENT:
        case GL_DEPTH_COMPONENT16:
            return GfxstreamFormat::D16_UNORM;
        case GL_DEPTH_COMPONENT24:
            return GfxstreamFormat::D24_UNORM;
        case GL_DEPTH_COMPONENT32F:
            return GfxstreamFormat::D32_FLOAT;
        case GL_DEPTH_STENCIL:
        case GL_DEPTH24_STENCIL8:
            return GfxstreamFormat::D24_UNORM_S8_UINT;
        case GL_DEPTH32F_STENCIL8:
            return GfxstreamFormat::D32_FLOAT_S8_UINT;
        default:
            GFXSTREAM_ERROR("Unhandled GL format %d", format);
            return std::nullopt;
    }
}

std::optional<GfxstreamFormat> GetGfxstreamFormat(
        const gfxstream::host::FeatureSet& features,
        const GLenum format,
        const GLenum type) {
    switch (format) {
        case GL_RGB:
            if (type == GL_UNSIGNED_SHORT_5_6_5) {
                return GfxstreamFormat::R5G6B5_UNORM;
            } else {
                return GfxstreamFormat::R8G8B8_UNORM;
            }
        case GL_RGB8:
            return GfxstreamFormat::R8G8B8_UNORM;
        case GL_RGB565_OES:
            return GfxstreamFormat::R5G6B5_UNORM;
        case GL_RGBA:
        case GL_RGBA8:
        case GL_RGB5_A1_OES:
        case GL_RGBA4_OES:
            return GfxstreamFormat::R8G8B8A8_UNORM;
        case GL_RGB10_A2:
        case GL_UNSIGNED_INT_10_10_10_2_OES:
            return GfxstreamFormat::R10G10B10A2_UNORM;
        case GL_RGB16F:
            return GfxstreamFormat::R16G16B16_FLOAT;
        case GL_RGBA16F:
            return GfxstreamFormat::R16G16B16A16_FLOAT;
        case GL_R8:
        case GL_RED:
        case GL_LUMINANCE:
            return GfxstreamFormat::R8_UNORM;
        case GL_BGRA_EXT:
            return GfxstreamFormat::B8G8R8A8_UNORM;
        case GL_BGR10_A2_ANGLEX:
            return GfxstreamFormat::B10G10R10A2_UNORM;
        case GL_R16_EXT:
            return GfxstreamFormat::R16_UNORM;
        case GL_RG8:
        case GL_RG:
            return GfxstreamFormat::R8G8_UNORM;
        case GL_DEPTH_COMPONENT:
        case GL_DEPTH_COMPONENT16:
            return GfxstreamFormat::D16_UNORM;
        case GL_DEPTH_COMPONENT24:
            return GfxstreamFormat::D24_UNORM;
        case GL_DEPTH_COMPONENT32F:
            return GfxstreamFormat::D32_FLOAT;
        case GL_DEPTH_STENCIL:
        case GL_DEPTH24_STENCIL8:
            return GfxstreamFormat::D24_UNORM_S8_UINT;
        case GL_DEPTH32F_STENCIL8:
            return GfxstreamFormat::D32_FLOAT_S8_UINT;
        default:
            GFXSTREAM_ERROR("Unhandled GL format %d", format);
            return std::nullopt;
    }
}

static std::optional<std::array<float, 16>> GetColorTransform(uint32_t displayId = 0) {
    float displayColorTransformData[16];
    if (get_gfxstream_multi_display_operations().get_color_transform_matrix(
            displayId, displayColorTransformData)) {
        return std::nullopt;
    }

    // Only set it if not identity to allow faster codepaths
    bool isIdentity = true;
    const float eps = 1e-6f;
    for(int i = 0; i < 16; i++) {
        const float expected = (i % 5 == 0) ? 1.0f : 0.0f;
        if (std::abs(displayColorTransformData[i] - expected) > eps) {
            isIdentity = false;
            break;
        }
    }
    if (isIdentity) {
        return std::nullopt;
    }

    std::array<float, 16> matrix;
    std::copy(std::begin(displayColorTransformData), std::end(displayColorTransformData),
                std::begin(matrix));
    return matrix;
}

// Returns the color transform of the display that |colorBuffer| is currently
// assigned to, falling back to display 0 (since composeWithCallback only calls
// setDisplayColorBuffer for displayId != 0, primary display 0's color buffers
// are not tracked in MultiDisplay and get_color_buffer_display returns < 0 for
// them). On a folded Pixel Fold the posted color buffer belongs to the outer
// display while display 0 is powered off, so applying display 0's (all-zero)
// transform would black out the outer display (b/571840024).
static std::optional<std::array<float, 16>> GetColorTransformForColorBuffer(
        uint32_t colorBuffer) {
    uint32_t displayId = 0;
    if (get_gfxstream_multi_display_operations().get_color_buffer_display(colorBuffer,
                                                                          &displayId) < 0) {
        displayId = 0;
    }
    return GetColorTransform(displayId);
}

}  // namespace

static HandleType sNextHandle = 0;

struct BufferRef {
    BufferPtr buffer;
};

#if GFXSTREAM_ENABLE_HOST_GLES
typedef std::unordered_map<uint64_t, gl::EmulatedEglWindowSurfaceSet>
    ProcOwnedEmulatedEglWindowSurfaces;
typedef std::unordered_map<uint64_t, gl::EmulatedEglContextSet> ProcOwnedEmulatedEglContexts;
typedef std::unordered_map<uint64_t, gl::EmulatedEglImageSet> ProcOwnedEmulatedEGLImages;
#endif  // GFXSTREAM_ENABLE_HOST_GLES

struct ReferenceCountedColorBuffer {
    ColorBufferPtr cb;
    uint32_t refcount;  // number of client-side references
    bool opened;
    uint64_t closedTs;
};

typedef std::unordered_map<HandleType, BufferRef> BufferMap;
typedef std::unordered_multiset<HandleType> BufferSet;
typedef std::unordered_map<uint64_t, BufferSet> ProcOwnedBuffers;
typedef std::unordered_map<uint64_t, ColorBufferSet> ProcOwnedColorBuffers;

class FrameBuffer::Impl : public gfxstream::base::EventNotificationSupport<FrameBufferChangeEvent>,
                          public GlobalState {
   public:
    static std::unique_ptr<Impl> Create(FrameBuffer* framebuffer, uint32_t width, uint32_t height,
                                        const FeatureSet& features, bool useSubWindow);

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    ~Impl();

    bool setupSubWindow(FBNativeWindowType p_window, int wx, int wy, int ww, int wh, int fbw,
                        int fbh, float dpr, float zRot, bool deleteExisting, bool hideWindow);

    bool removeSubWindow();

    int getWidth() const { return m_framebufferWidth; }
    int getHeight() const { return m_framebufferHeight; }

    // Set a callback that will be called each time the emulated GPU content
    // is updated. This can be relatively slow with host-based GPU emulation,
    // so only do this when you need to.
    void setPostCallback(Renderer::OnPostCallback onPost, void* onPostContext, uint32_t displayId,
                         bool useBgraReadback = false);

    // Tests and reports if the host supports the format through the allocator
    bool isFormatSupported(GfxstreamFormat format);

    HandleType createColorBuffer(int p_width, int p_height, GfxstreamFormat format);
    HandleType createColorBufferDeprecated(int width, int height,
                                           GLenum internalFormat,
                                           FrameworkFormat frameworkFormat);
    bool createColorBufferWithResourceHandle(int p_width, int p_height,
                                             GfxstreamFormat format, HandleType handle,
                                             bool linear = false);
    bool createColorBufferWithResourceHandleDeprecated(int width, int height,
                                                       GLenum internalFormat,
                                                       FrameworkFormat frameworkFormat,
                                                       HandleType handle);

    HandleType createBuffer(uint64_t size, uint32_t memoryProperty);

    bool createBufferWithResourceHandle(uint64_t size, HandleType handle);

    int openColorBuffer(HandleType p_colorbuffer);

    void closeColorBuffer(HandleType p_colorbuffer);

    void destroyColorBuffer(HandleType p_colorbuffer);

    void closeBuffer(HandleType p_colorbuffer);

    bool importBuffer(HandleType handle, const struct stream_renderer_handle* importHandle,
                      const struct stream_renderer_import_data* importData);
    bool importColorBuffer(HandleType handle, const struct stream_renderer_handle* importHandle,
                           const struct stream_renderer_import_data* importData);

    void createGraphicsProcessResources(uint64_t puid);

    std::shared_ptr<ProcessResources> removeGraphicsProcessResources(uint64_t puid);

    void signalGuestProcessDead(uint64_t puid);
    void enqueueAsyncCleanup(std::function<void()> cleanup);
    bool waitForAllPendingCleanups(
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    bool readBuffer(HandleType p_buffer, uint64_t offset, uint64_t size, void* bytes);

    bool readColorBuffer(HandleType p_colorbuffer, int x, int y, int width, int height,
                         GfxstreamFormat pixelsFormat, void* pixels,
                         uint64_t outPixelsSize = std::numeric_limits<uint64_t>::max());
    void readColorBufferDeprecated(HandleType p_colorbuffer, int x, int y, int width, int height,
                                   GLenum format, GLenum type, void* pixels,
                                   uint64_t outPixelsSize = std::numeric_limits<uint64_t>::max());

    bool readColorBufferYUV(HandleType p_colorbuffer, int x, int y, int width, int height,
                            void* pixels, uint32_t outPixelsSize);

    bool updateBuffer(HandleType p_buffer, uint64_t offset, uint64_t size, void* pixels);

    bool updateColorBuffer(HandleType colorbuffer, int x, int y, int width, int height,
                           GfxstreamFormat pixelsFormat, void* pixels,
                           std::optional<size_t> pixelsSize = std::nullopt);
    bool updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width, int height,
                                     GLenum format, GLenum type, void* pixels,
                                     std::optional<size_t> pixelsSize = std::nullopt);
    bool updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width, int height,
                                     GLenum format, FrameworkFormat frameworkFormat, void* pixels);

    bool post(HandleType p_colorbuffer, bool needLockAndBind = true);

    void postWithCallback(HandleType p_colorbuffer, Post::CompletionCallback callback,
                          bool needLockAndBind = true);
    bool hasGuestPostedAFrame() {
        std::lock_guard<std::mutex> lock(m_guestPostedAFrameLock);
        return m_guestPostedAFrameTime.has_value();
    }
    void resetGuestPostedAFrame() {
        std::lock_guard<std::mutex> lock(m_guestPostedAFrameLock);
        m_guestPostedAFrameTime = std::nullopt;
    }

    void doPostCallback(void* pixels, uint32_t displayId);

    void getPixels(void* pixels, uint32_t bytes, uint32_t displayId);
    void flushReadPipeline(int displayId);
    void ensureReadbackWorker();

    bool asyncReadbackSupported();
    Renderer::ReadPixelsCallback getReadPixelsCallback();
    Renderer::FlushReadPixelPipeline getFlushReadPixelPipeline();

    // Re-post the last ColorBuffer that was displayed through post().
    // This is useful if you detect that the sub-window content needs to
    // be re-displayed for any reason.
    bool repost(bool needLockAndBind = true);

    // Change the rotation of the displayed GPU sub-window.
    void setDisplayRotation(float zRot) {
        if (zRot != m_zRot) {
            m_zRot = zRot;
            repost();
        }
    }

    void setDisplayTranslation(float px, float py) {
        // Sanity check the values to ensure they are between 0 and 1
        const float x = px > 1.f ? 1.f : (px < 0.f ? 0.f : px);
        const float y = py > 1.f ? 1.f : (py < 0.f ? 0.f : py);
        if (x != m_px || y != m_py) {
            m_px = x;
            m_py = y;
            repost();
        }
    }

    void lockContextStructureRead() {
        if (m_emulationGl) {
            m_emulationGl->lockContextStructureRead();
        }
    }
    void unlockContextStructureRead() {
        if (m_emulationGl) {
            m_emulationGl->unlockContextStructureRead();
        }
    }

    // For use with sync threads and otherwise, any time we need a GL context
    // not specifically for drawing, but to obtain certain things about
    // GL state.
    // It can be unsafe / leaky to change the structure of contexts
    // outside the facilities the FrameBuffer class provides.
    void createTrivialContext(HandleType shared, HandleType* contextOut,
                              HandleType* surfOut) NO_THREAD_SAFETY_ANALYSIS;

    void setShuttingDown() {
        m_shuttingDown.store(true, std::memory_order_release);
        FrameBuffer::signalInitializationFailed();
        if (m_emulationVk) {
            m_emulationVk->setShuttingDown();
        }
    }
    bool isShuttingDown() const { return m_shuttingDown; }
    bool compose(uint32_t bufferSize, void* buffer, bool post = true);
    // When false is returned, the callback won't be called. The callback will
    // be called on the PostWorker thread without blocking the current thread.
    AsyncResult composeWithCallback(uint32_t bufferSize, void* buffer,
                                    Post::CompletionCallback callback);

    bool onSave(gfxstream::Stream* stream, const ITextureSaverPtr& textureSaver);
    bool onLoad(gfxstream::Stream* stream, const ITextureLoaderPtr& textureLoader);

    // lock and unlock handles (EmulatedEglContext, ColorBuffer,
    // EmulatedEglWindowSurface)
    void lock() ACQUIRE(m_lock);
    void unlock() RELEASE(m_lock);

    float getDpr() const override { return m_dpr; }
    int windowWidth() const override { return m_windowWidth; }
    int windowHeight() const override { return m_windowHeight; }
    float getPx() const override { return m_px; }
    float getPy() const override { return m_py; }
    int getZrot() const override { return m_zRot; }

    void setScreenMask(int width, int height, const uint8_t* rgbaData);
    void setScreenBackground(int width, int height, const uint8_t* rgbaData);

    void setDisplayLayout(int screenWidth, int screenHeight, const Rect& displayRect);

    void registerVulkanInstance(uint64_t id, std::string_view appName) const override;
    void unregisterVulkanInstance(uint64_t id) const override;

    bool isVulkanEnabled() const { return m_vulkanEnabled; }

    // Saves a screenshot of the previous frame.
    // nChannels should be 3 (RGB) or 4 (RGBA).
    // You must provide a pre-allocated buffer of sufficient
    // size. Returns 0 on success. In the case of failure and if *cPixels != 0
    // you can call this function again with a buffer of size *cPixels. cPixels
    // should usually be at at least desiredWidth * desiredHeight * nChannels.
    //
    // In practice the buffer should be > desiredWidth *
    // desiredHeight * nChannels.
    //
    // Note: Do not call this function again if it fails and *cPixels == 0
    //  swiftshader_indirect does not work with 3 channels
    //
    // This function supports rectangle snipping by
    // providing an |rect| parameter. The default value of {{0,0}, {0,0}}
    // indicates the users wants to snip the entire screen instead of a
    // partial screen.
    // - |rect|  represents a rectangle within the screen defined by
    // desiredWidth and desiredHeight.
    int getScreenshot(unsigned int nChannels, unsigned int* width, unsigned int* height,
                      uint8_t* pixels, size_t* cPixels, int displayId, int desiredWidth,
                      int desiredHeight, int desiredRotation, Rect rect = {{0, 0}, {0, 0}});

    // Saves a screenshot from a color buffer, applies post processing like color transform,
    // display layout and background blending.
    int getColorBufferScreenshot(
        IColorBuffer* cb, int targetWidth, int targetHeight, int skinRotation,
        GfxstreamFormat pixelsFormat, void* outPixels, const Rect& rect,
        const std::optional<std::array<float, 16>>& colorTransform) override;

    void onLastColorBufferRef(uint32_t handle);

    IColorBufferRef findColorBuffer(HandleType p_colorbuffer) override;
    void openColorBufferByWindow(uint32_t colorBufferHandle) override;
    bool closeColorBufferByWindow(uint32_t colorBufferHandle) override;
    uint32_t genHandleLocked() override;
    BufferPtr findBuffer(HandleType p_buffer);

    bool registerProcessCleanupCallback(void* key, uint64_t contextId,
                                        std::function<void()> callback) override;
    bool unregisterProcessCleanupCallback(void* key) override;

    gfxstream::base::Lock& getGlobalLock() override LOCK_RETURNED(m_lock);
    void lockGlobalState() override ACQUIRE(getGlobalLock());
    void unlockGlobalState() override RELEASE(getGlobalLock());

    void invalidateColorBuffer(uint32_t colorBufferHandle) override;
    void flushColorBuffer(uint32_t colorBufferHandle) override;
    void flushColorBufferFromBytes(uint32_t colorBufferHandle, const void* bytes,
                                   size_t bytesSize) override;
    CancelableFuture scheduleAsyncWork(std::function<void()> work,
                                       std::string_view description) override;

    std::shared_ptr<const ProcessResources> getProcessResources(uint64_t puid) override;

    int createDisplay(uint32_t* displayId);
    int createDisplay(uint32_t displayId);
    int destroyDisplay(uint32_t displayId);
    int setDisplayColorBuffer(uint32_t displayId, uint32_t colorBuffer);
    int getDisplayColorBuffer(uint32_t displayId, uint32_t* colorBuffer);
    int getColorBufferDisplay(uint32_t colorBuffer, uint32_t* displayId);
    int getDisplayPose(uint32_t displayId, int32_t* x, int32_t* y, uint32_t* w, uint32_t* h);
    int setDisplayPose(uint32_t displayId, int32_t x, int32_t y, uint32_t w, uint32_t h,
                       uint32_t dpi = 0);
    int getDisplayColorTransform(uint32_t displayId, float outColorTransform[16]);
    int setDisplayColorTransform(uint32_t displayId, const float colorTransform[16]);
    int getDisplayPowerMode(uint32_t displayId, uint32_t* powerMode);
    int setDisplayPowerMode(uint32_t displayId, uint32_t powerMode);
    void getCombinedDisplaySize(int* w, int* h);

    HandleType getLastPostedColorBuffer() { return m_lastPostedColorBuffer; }
    void asyncWaitForGpuVulkanWithCb(uint64_t deviceHandle, uint64_t fenceHandle,
                                     FenceCompletionCallback cb);
    void asyncWaitForGpuVulkanQsriWithCb(uint64_t image, FenceCompletionCallback cb);

    void setGuestManagedColorBufferLifetime(bool guestManaged);
    void logVulkanDeviceLost();

    void setVsyncHz(int vsyncHz);
    void scheduleVsyncTask(VsyncThread::VsyncTask task);
    void setDisplayConfigs(int configId, int w, int h, int dpiX, int dpiY);
    void setDisplayActiveConfig(int configId);
    int getDisplayConfigsCount();
    int getDisplayConfigsParam(int configId, EGLint param);
    int getDisplayActiveConfig();

    bool flushColorBufferFromVk(HandleType colorBufferHandle);
    bool flushColorBufferFromVkBytes(HandleType colorBufferHandle, const void* bytes,
                                     size_t bytesSize);
    bool invalidateColorBufferForVk(HandleType colorBufferHandle);

    std::optional<BlobDescriptorInfo> exportColorBuffer(HandleType colorBufferHandle);
    std::optional<BlobDescriptorInfo> exportBuffer(HandleType bufferHandle);
    std::optional<VulkanInfo> getColorBufferVulkanInfo(HandleType colorBufferHandle);
    std::optional<VulkanInfo> getBufferVulkanInfo(HandleType bufferHandle);
    std::optional<bool> isColorBufferLinearTiling(HandleType colorBufferHandle);
    std::optional<uint64_t> getVulkanAllocationSize(HandleType handle, bool isColorBuffer);

#if GFXSTREAM_ENABLE_HOST_GLES
    // Retrieves the color buffer handle associated with |p_surface|.
    // Returns 0 if there is no such handle.
    HandleType getEmulatedEglWindowSurfaceColorBufferHandle(HandleType p_surface);

    // createTrivialContext(), but with a m_pbufContext
    // as shared, and not adding itself to the context map at all.
    void createSharedTrivialContext(EGLContext* contextOut,
                                    EGLSurface* surfOut) NO_THREAD_SAFETY_ANALYSIS;
    void destroySharedTrivialContext(EGLContext context, EGLSurface surf) NO_THREAD_SAFETY_ANALYSIS;

    // Attach a ColorBuffer to a EmulatedEglWindowSurface instance.
    // See the documentation for EmulatedEglWindowSurface::setColorBuffer().
    // |p_surface| is the target EmulatedEglWindowSurface's handle value.
    // |p_colorbuffer| is the ColorBuffer handle value.
    // Returns true on success, false otherwise.

    bool setEmulatedEglWindowSurfaceColorBuffer(HandleType p_surface, HandleType p_colorbuffer);

    EGLint getEglVersion(EGLint* major, EGLint* minor);

    std::string getEglString(EGLenum name);
    std::string getGlString(EGLenum name);
    std::string getGlesExtensionsString() const;

    void getNumConfigs(int* outNumConfigs, int* outNumAttribs);
    EGLint getConfigs(uint32_t bufferSize, GLuint* buffer);
    EGLint chooseConfig(EGLint* attribs, EGLint* configs, EGLint configsSize);

    // Create a new EmulatedEglContext instance for this display instance.
    // |p_config| is the index of one of the configs returned by getConfigs().
    // |p_share| is either EGL_NO_CONTEXT or the handle of a shared context.
    // |version| specifies the GLES version as a GLESApi enum.
    // Return a new handle value, which will be 0 in case of error.
    HandleType createEmulatedEglContext(int p_config, HandleType p_share,
                                        GLESApi version = GLESApi_CM);

    // Destroy a given EmulatedEglContext instance. |p_context| is its handle
    // value as returned by createEmulatedEglContext().
    void destroyEmulatedEglContext(HandleType p_context);

    // Create a new EmulatedEglWindowSurface instance from this display instance.
    // |p_config| is the index of one of the configs returned by getConfigs().
    // |p_width| and |p_height| are the window dimensions in pixels.
    // Return a new handle value, or 0 in case of error.
    HandleType createEmulatedEglWindowSurface(int p_config, int p_width, int p_height);

    // Destroy a given EmulatedEglWindowSurface instance. |p_surcace| is its
    // handle value as returned by createEmulatedEglWindowSurface().
    void destroyEmulatedEglWindowSurface(HandleType p_surface);

    // Returns the set of ColorBuffers destroyed (for further cleanup)
    std::vector<HandleType> destroyEmulatedEglWindowSurfaceLocked(HandleType p_surface);

    void createEmulatedEglFenceSync(EGLenum type, int destroyWhenSignaled,
                                    uint64_t* outSync = nullptr, uint64_t* outSyncThread = nullptr);

    // Call this function when a render thread terminates to destroy all
    // resources it created. Necessary to avoid leaking host resources
    // when a guest application crashes, for example.
    void drainGlRenderThreadResources();

    // Call this function when a render thread terminates to destroy all
    // the remaining contexts it created. Necessary to avoid leaking host
    // contexts when a guest application crashes, for example.
    void drainGlRenderThreadContexts();

    // Call this function when a render thread terminates to destroy all
    // remaining window surface it created. Necessary to avoid leaking
    // host buffers when a guest application crashes, for example.
    void drainGlRenderThreadSurfaces();

    gl::EmulationGl& getEmulationGl();
    gl::EmulationGl* getEmulationGlPtr();
    bool hasEmulationGl() const { return m_emulationGl != nullptr; }

    vk::VkEmulation& getEmulationVk();
    bool hasEmulationVk() const { return m_emulationVk != nullptr; }

    bool setColorBufferVulkanMode(HandleType colorBufferHandle, uint32_t mode);
    int32_t mapGpaToBufferHandle(uint32_t bufferHandle, uint64_t gpa, uint64_t size);

    bool getRenderOpt(RenderOpt* opt) const;

    EGLContext getGlobalEGLContext() const;

    // Return a TextureDraw instance that can be used with this surfaces
    // and windows created by this instance.
    gl::TextureDraw* getTextureDraw() const;

    bool isFastBlitSupported() const;
    void disableFastBlitForTesting();
    void decColorBufferRefCountNoDestroyForTesting(HandleType p_colorbuffer,
                                                   uint64_t backdateUs = 0);

    // Create an eglImage and return its handle.  Reference:
    // https://www.khronos.org/registry/egl/extensions/KHR/EGL_KHR_image_base.txt
    HandleType createEmulatedEglImage(HandleType context, EGLenum target, GLuint buffer);
    // Call the implementation of eglDestroyImageKHR, return if succeeds or
    // not. Reference:
    // https://www.khronos.org/registry/egl/extensions/KHR/EGL_KHR_image_base.txt
    bool destroyEmulatedEglImage(HandleType image);
    // Copy the content of a EmulatedEglWindowSurface's Pbuffer to its attached
    // ColorBuffer. See the documentation for
    // EmulatedEglWindowSurface::flushColorBuffer().
    // |p_surface| is the target WindowSurface's handle value.
    // Returns true on success, false on failure.
    bool flushEmulatedEglWindowSurfaceColorBuffer(HandleType p_surface);

    GLESDispatchMaxVersion getMaxGlesVersion();

    // Fill GLES usage protobuf
    void fillGLESUsages(android_studio::EmulatorGLESUsages*);

    void* platformCreateSharedEglContext(void) NO_THREAD_SAFETY_ANALYSIS;
    bool platformDestroySharedEglContext(void* context) NO_THREAD_SAFETY_ANALYSIS;

    bool flushColorBufferFromGl(HandleType colorBufferHandle);

    bool invalidateColorBufferForGl(HandleType colorBufferHandle);

    ContextHelper* getPbufferSurfaceContextHelper() const;

    // Bind the current context's EGL_TEXTURE_2D texture to a ColorBuffer
    // instance's EGLImage. This is intended to implement
    // glEGLImageTargetTexture2DOES() for all GLES versions.
    // |p_colorbuffer| is the ColorBuffer's handle value.
    // Returns true on success, false on failure.
    bool bindColorBufferToTexture(HandleType p_colorbuffer);
    bool bindColorBufferToTexture2(HandleType p_colorbuffer);

    // Bind the current context's EGL_RENDERBUFFER_OES render buffer to this
    // ColorBuffer's EGLImage. This is intended to implement
    // glEGLImageTargetRenderbufferStorageOES() for all GLES versions.
    // |p_colorbuffer| is the ColorBuffer's handle value.
    // Returns true on success, false on failure.
    bool bindColorBufferToRenderbuffer(HandleType p_colorbuffer);

    // Equivalent for eglMakeCurrent() for the current display.
    // |p_context|, |p_drawSurface| and |p_readSurface| are the handle values
    // of the context, the draw surface and the read surface, respectively.
    // Returns true on success, false on failure.
    // Note: if all handle values are 0, this is an unbind operation.
    bool bindContext(HandleType p_context, HandleType p_drawSurface,
                     HandleType p_readSurface) override;

    // create a Y texture and a UV texture with width and height, the created
    // texture ids are stored in textures respectively
    void createYUVTextures(uint32_t type, uint32_t count, int width, int height, uint32_t* output);
    void destroyYUVTextures(uint32_t type, uint32_t count, uint32_t* textures);
    void updateYUVTextures(uint32_t type, uint32_t* textures, void* privData, void* func);
    void swapTexturesAndUpdateColorBuffer(uint32_t colorbufferhandle, int x, int y, int width,
                                          int height, uint32_t format, uint32_t type,
                                          uint32_t texturesFormat, uint32_t* textures);

    void asyncWaitForGpuWithCb(uint64_t eglsync, FenceCompletionCallback cb);

    const gl::EGLDispatch* getEglDispatch();
    const gl::GLESv2Dispatch* getGles2Dispatch();
#endif

    // Retrieve the vendor info strings for the GPU driver used for the emulation.
    // On return, |*vendor|, |*renderer| and |*version| will point to strings
    // that are owned by the instance (and must not be freed by the caller).
    // Uses Vulkan emulation's device info when EGL/GLES emulation is not enabled.
    void getDeviceInfo(const char** vendor, const char** renderer, const char** version) const {
        *vendor = m_graphicsAdapterVendor.c_str();
        *renderer = m_graphicsAdapterName.c_str();
        *version = m_graphicsApiVersion.c_str();
    }

    bool getVulkanEmulationDeviceInfo(char** device_name, char** driver_info,
                                      uint32_t* driver_version, uint32_t* api_version,
                                      uint32_t* vendor_id, uint32_t* device_id,
                                      uint32_t* device_type, uint64_t* device_memory) {
        if (!m_emulationVk) {
            GFXSTREAM_WARNING("Requested Vulkan device information without emulation support");
            return false;
        }
        return m_emulationVk->getVulkanEmulationDeviceInfo(device_name, driver_info, driver_version,
                                                           api_version, vendor_id, device_id,
                                                           device_type, device_memory);
    }

    const gfxstream::host::FeatureSet& getFeatures() const { return m_features; }

    RepresentativeColorBufferMemoryTypeInfo getRepresentativeColorBufferMemoryTypeInfo() const;

    void applyScreenshotBackground(const int width, const int height, const int numChannels,
                                   uint8_t* pixelDataInOut);

   private:
    Impl(FrameBuffer* framebuffer, int p_width, int p_height, const FeatureSet& features,
         bool useSubWindow);

    bool removeSubWindow_locked();
    void cleanupGuestProcess(uint64_t puid, std::shared_ptr<GuestProcessResources> processResources,
                             uint32_t attempt = 0);
    // Returns the set of ColorBuffers destroyed (for further cleanup)
    std::vector<HandleType> cleanupProcGLObjects_locked(uint64_t puid, bool forced = false);

    void markOpened(ReferenceCountedColorBuffer* cbRef);
    // Returns true if the color buffer was erased.
    bool closeColorBufferLocked(HandleType p_colorbuffer, bool forced = false);
    // Returns true if this was the last ref and we need to destroy stuff.
    bool decColorBufferRefCountLocked(HandleType p_colorbuffer);
    // Decrease refcount but not destroy the object.
    // Mainly used in post thread, when we need to destroy the object but cannot in post thread.
    void decColorBufferRefCountNoDestroy(HandleType p_colorbuffer);
    // Close all expired color buffers for real.
    // Treat all delayed color buffers as expired if forced=true
    void performDelayedColorBufferCloseLocked(bool forced = false);
    void eraseDelayedCloseColorBufferLocked(HandleType cb, uint64_t ts);

    struct PostResult {
        AsyncResult asyncResult = AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;
        bool postedToMainDisplay = false;
    };

    std::optional<uint32_t> resolveColorBufferDisplayId(HandleType colorBufferHandle) const;
    bool shouldPostColorBufferToMainDisplay(std::optional<uint32_t> displayId) const;
    void recordLastPostedColorBufferLocked(HandleType colorBufferHandle,
                                           std::optional<uint32_t> displayId);
    void recordHeadlessComposeLocked(const void* buffer);
    void enqueueComposeCmdLocked(int composeVersion, uint32_t bufferSize, const void* buffer,
                                 Post::CompletionCallback callback);
#ifndef CONFIG_AEMU
    struct PendingHeadlessCompose {
        int composeVersion = 0;
        HandleType targetHandle = 0;
        std::vector<char> composeBuffer;
        // Handles in m_colorbuffers whose refcount was incremented (and marked
        // opened) while deferred so PostWorker::composeImpl() resolves the
        // exact target and layer buffers even if the guest closes them before
        // the deferred compose is flushed.
        std::vector<HandleType> pinnedHandles;
    };
    bool hasHostConsumerForDisplayLocked(uint32_t displayId) const;
    bool tryDeferHeadlessComposeLocked(uint32_t version, HandleType targetHandle,
                                       uint32_t numLayers, const ComposeLayer* layers,
                                       uint32_t bufferSize, const void* buffer,
                                       std::optional<uint32_t> resolvedDisplayId);
    void releasePendingComposeLocked(PendingHeadlessCompose& pending);
    void erasePendingHeadlessComposeLocked(uint32_t displayId);
    void clearAllPendingHeadlessComposesLocked();
    void drainAndEnqueuePendingHeadlessComposesLocked(bool onlyWithConsumer,
                                                      std::vector<PendingHeadlessCompose>* drained,
                                                      std::vector<std::future<void>>* futures);
    void flushPendingHeadlessComposesLocked(std::optional<AutoLock>& lock, bool onlyWithConsumer,
                                            std::vector<PendingHeadlessCompose>* drained);
#endif
    PostResult postImpl(HandleType p_colorbuffer, Post::CompletionCallback callback,
                        bool needLockAndBind = true, bool repaint = false,
                        std::optional<uint32_t> postedDisplayId = std::nullopt);
    PostResult postImplWithLockMode(HandleType p_colorbuffer, Post::CompletionCallback callback,
                                    bool needLock, bool needBind, bool repaint,
                                    std::optional<uint32_t> postedDisplayId, bool postToSubWin);
    PostResult postImplSync(HandleType p_colorbuffer, bool needLockAndBind = true,
                            bool repaint = false,
                            std::optional<uint32_t> postedDisplayId = std::nullopt);
    void setGuestPostedAFrame() { setGuestPostedAFrameAt(std::chrono::steady_clock::now()); }
    void setGuestPostedAFrameAt(std::chrono::steady_clock::time_point nowTime) {
        uint64_t frameNumber = 0;
        {
            std::lock_guard<std::mutex> lock(m_guestPostedAFrameLock);
            m_guestPostedAFrameTime = nowTime;
            frameNumber = mFrameNumber++;
        }
        m_framebuffer->fireEvent({FrameBufferChange::FrameReady, frameNumber});
    }
    bool createColorBufferWithResourceHandleLocked(int p_width, int p_height,
                                                   GfxstreamFormat format, HandleType handle,
                                                   bool linear = false);
    void registerColorBufferLocked(HandleType handle, ColorBufferPtr cb);
    bool createBufferWithResourceHandleLocked(uint64_t p_size, HandleType handle,
                                              uint32_t memoryProperty);

    void recomputeLayout();
    void setDisplayPoseInSkinUI(int totalHeight);
    void sweepColorBuffersLocked();
    bool drainPendingWorkBeforeSnapshot(const char* operation);

    std::future<void> blockPostWorker(std::future<void> continueSignal);

    FrameBuffer* m_framebuffer = nullptr;
    gfxstream::host::FeatureSet m_features;
    int m_x = 0;
    int m_y = 0;
    int m_framebufferWidth = 0;
    int m_framebufferHeight = 0;
    std::atomic_int m_windowWidth = 0;
    std::atomic_int m_windowHeight = 0;
    // When zoomed in, the size of the content is bigger than the window size, and we only
    // display / store a portion of it.
    int m_windowContentFullWidth = 0;
    int m_windowContentFullHeight = 0;
    float m_dpr = 0;

    bool m_useSubWindow = false;

    bool m_fpsStats = false;
    int m_statsNumFrames = 0;
    long long m_statsStartTime = 0;

    gfxstream::base::Lock m_lock;
    gfxstream::base::Lock m_colorBufferMapLock ACQUIRED_AFTER(m_lock);
    // Guards m_guestPostedAFrameTime and mFrameNumber. Leaf lock: never acquire
    // other locks or fire events while held.
    std::mutex m_guestPostedAFrameLock;
    uint64_t mFrameNumber GUARDED_BY(m_guestPostedAFrameLock) = 0;
    FBNativeWindowType m_nativeWindow = 0;

    std::unordered_map<HandleType, ReferenceCountedColorBuffer> m_colorbuffers;
    BufferMap m_buffers;

    // A collection of color buffers that were closed without any usages
    // (|opened| == false).
    //
    // If a buffer reached |refcount| == 0 while not being |opened|, instead of
    // deleting it we remember the timestamp when this happened. Later, we
    // check if the buffer stayed unopened long enough and if it did, we delete
    // it permanently. On the other hand, if the color buffer was used then
    // we don't care about timestamps anymore.
    //
    // Note: this collection is ordered by |ts| field.
    struct ColorBufferCloseInfo {
        uint64_t ts;          // when we got the close request.
        HandleType cbHandle;  // 0 == already closed, do nothing
    };
    using ColorBufferDelayedClose = std::vector<ColorBufferCloseInfo>;
    ColorBufferDelayedClose m_colorBufferDelayedCloseList;

    EGLNativeWindowType m_subWin = {};
    HandleType m_lastPostedColorBuffer = 0;
    std::optional<uint32_t> m_lastPostedDisplayId;
    HandleType m_lastPrimaryColorBuffer = 0;
    HandleType m_lastExternalFoldableColorBuffer = 0;
    bool m_usesPostCallback = false;
#ifndef CONFIG_AEMU
    // Latest deferred main-display compose per display ID (0, or
    // kExternalFoldableDisplayId on Pixel Fold) while no host consumer is
    // attached for that display. Guarded by m_lock.
    std::map<uint32_t, PendingHeadlessCompose> m_pendingHeadlessCompose;
#endif
    float m_zRot = 0;
    float m_px = 0;
    float m_py = 0;

    // Async readback
    enum class ReadbackCmd {
        Init = 0,
        GetPixels = 1,
        AddRecordDisplay = 2,
        DelRecordDisplay = 3,
        Exit = 4,
    };
    struct Readback {
        ReadbackCmd cmd;
        uint32_t displayId;
        void* pixelsOut;
        uint32_t bytes;
        uint32_t width;
        uint32_t height;
    };
    gfxstream::base::WorkerProcessingResult sendReadbackWorkerCmd(const Readback& readback);
    std::optional<std::chrono::steady_clock::time_point> m_guestPostedAFrameTime
        GUARDED_BY(m_guestPostedAFrameLock);

    struct onPost {
        Renderer::OnPostCallback cb;
        void* context;
        uint32_t displayId;
        uint32_t width;
        uint32_t height;
        std::vector<uint8_t> img;
        bool readBgra;
        // True once a non-repaint frame was queued into the async PBO ring and
        // has not yet been delivered by flushReadPipeline().
        bool hasUnflushedFrame = false;
        // True once the first frame was read back; the first frame is always
        // read back synchronously so static screens deliver immediately.
        bool readbackPrimed = false;
        // True once at least one frame has been delivered to this callback
        // entry since registration (or the last mode resize).
        bool delivered = false;
        // Rate-limits the size-mismatch warning to once per callback entry.
        bool warnedSizeMismatch = false;

        void imageChanged() {
            hasUnflushedFrame = false;
            readbackPrimed = false;
            delivered = false;
            warnedSizeMismatch = false;
        }
    };
    std::map<uint32_t, onPost> m_onPost;

    // Returns true when (width, height) matches one of display 0's modes
    // preconfigured via setDisplayConfigs().
    bool isPreconfiguredDisplay0Size(uint32_t width, uint32_t height) const;
    // Returns the (width, height) with the most pixels among display 0's
    // current size and the modes preconfigured via setDisplayConfigs(): the
    // size m_onPost[0]'s buffers are allocated at so that a mode switch never
    // needs to reallocate them.
    std::pair<uint32_t, uint32_t> largestDisplay0ModeSize(uint32_t currentWidth,
                                                           uint32_t currentHeight) const;
    // Decides which display a posted ColorBuffer belongs to when the caller did
    // not say (e.g. repost() after rotation or snapshot load). Returns nullopt
    // for the default behaviour (display 0 / every non-foldable callback).
    std::optional<uint32_t> resolvePostedDisplayId(HandleType postedColorBufferHandle,
                                                   const ColorBufferPtr& postedColorBuffer,
                                                   std::optional<uint32_t> postedDisplayId) const;
    // Reads `sourceColorBuffer` back into `callbackEntry.img` and invokes the
    // registered post callback for `displayId` when pixels are ready.
    void deliverToPostCallback(uint32_t displayId, onPost& callbackEntry,
                               const ColorBufferPtr& sourceColorBuffer, bool repaint);
    // Fans a posted ColorBuffer out to the matching m_onPost callback(s).
    void dispatchPostCallbacks(HandleType postedColorBufferHandle,
                               const ColorBufferPtr& postedColorBuffer, bool repaint,
                               std::optional<uint32_t> postedDisplayId);
    ReadbackWorker* m_readbackWorker = nullptr;
    gfxstream::base::WorkerThread<Readback> m_readbackThread;
    std::atomic_bool m_readbackThreadStarted = false;

    std::string m_graphicsAdapterVendor;
    std::string m_graphicsAdapterName;
    std::string m_graphicsApiVersion;
    std::string m_graphicsApiExtensions;
    std::string m_graphicsDeviceExtensions;
    std::mutex m_guestProcessResourcesLock;
    std::unordered_map<uint64_t, std::shared_ptr<GuestProcessResources>> m_guestProcessResources
        GUARDED_BY(m_guestProcessResourcesLock);

    // This object manages the cleanup of guest process resources when the process
    // exits. It runs the cleanup in a separate thread to never block the main
    // render thread for a low-priority task.
    class ProcessCleanupThread {
       public:
        using GenericCleanup = std::function<void()>;

        ProcessCleanupThread()
            : mCleanupWorker(
                  []() { GFXSTREAM_TRACE_NAME_THREAD("Gfxstream Process Cleanup Worker"); },
                  [this](Cmd cmd) {
                      using gfxstream::base::WorkerProcessingResult;
                      struct {
                          ProcessCleanupThread* self;
                          WorkerProcessingResult operator()(GenericCleanup work) {
                              work();
                              self->onCleanupFinished();
                              return WorkerProcessingResult::Continue;
                          }
                          WorkerProcessingResult operator()(Exit) {
                              return WorkerProcessingResult::Stop;
                          }
                      } visitor{this};
                      return std::visit(visitor, std::move(cmd));
                  }) {
            mCleanupWorker.start();
        }

        ~ProcessCleanupThread() { stop(); }

        void enqueueCleanup(GenericCleanup command) {
            std::lock_guard<std::mutex> lock(mPendingMutex);
            if (mStopping) {
                return;
            }
            ++mPendingCleanups;
            mCleanupWorker.enqueue(std::move(command));
        }

        void stop() {
            {
                std::lock_guard<std::mutex> lock(mPendingMutex);
                if (!mStopping) {
                    mStopping = true;
                    mCleanupWorker.enqueue(Exit{});
                }
            }
            mCleanupWorker.join();
            {
                std::lock_guard<std::mutex> lock(mPendingMutex);
                mPendingCleanups = 0;
                mStopped = true;
            }
            mPendingCv.notify_all();
        }

        bool waitForCleanup(
            std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
            std::unique_lock<std::mutex> lock(mPendingMutex);
            auto drained = [this]() {
                gfxstream::base::ScopedLockAssertion lockAssertion(mPendingMutex);
                return mPendingCleanups == 0 || mStopped;
            };
            if (timeout.has_value()) {
                return mPendingCv.wait_for(lock, *timeout, drained);
            }
            mPendingCv.wait(lock, drained);
            return true;
        }

       private:
        struct Exit {};
        using Cmd = std::variant<GenericCleanup, Exit>;
        DISALLOW_COPY_AND_ASSIGN(ProcessCleanupThread);

        void onCleanupFinished() {
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(mPendingMutex);
                if (mPendingCleanups > 0 && --mPendingCleanups == 0) {
                    notify = true;
                }
            }
            if (notify) {
                mPendingCv.notify_all();
            }
        }

        std::mutex mPendingMutex;
        std::condition_variable mPendingCv;
        size_t mPendingCleanups GUARDED_BY(mPendingMutex) = 0;
        bool mStopping GUARDED_BY(mPendingMutex) = false;
        bool mStopped GUARDED_BY(mPendingMutex) = false;
        gfxstream::base::WorkerThread<Cmd> mCleanupWorker;
    };
    ProcessCleanupThread m_processCleanupThread;

    // Flag set when emulator is shutting down.
    std::atomic_bool m_shuttingDown = false;

    // When this feature is enabled, open/close operations from gralloc in guest
    // will no longer control the reference counting of color buffers on host.
    // Instead, it will be managed by a file descriptor in the guest kernel. In
    // case all the native handles in guest are destroyed, the pipe will be
    // automatically closed by the kernel. We only need to do reference counting
    // for color buffers attached in window surface.
    bool m_refCountPipeEnabled = false;

    // When this feature is enabled, and m_refCountPipeEnabled == false, color
    // buffer close operations will immediately close the color buffer if host
    // refcount hits 0. This is for use with guest kernels where the color
    // buffer is already tied to a file descriptor in the guest kernel.
    bool m_noDelayCloseColorBufferEnabled = false;

    std::unique_ptr<PostWorker> m_postWorker = {};
    std::atomic_bool m_postThreadStarted = false;
    gfxstream::base::WorkerThread<Post> m_postThread;
    gfxstream::base::WorkerProcessingResult postWorkerFunc(Post& post);
    std::future<void> sendPostWorkerCmd(Post post);

    bool m_vulkanEnabled = false;
    // Whether the guest manages ColorBuffer lifetime
    // so we don't need refcounting on the host side.
    std::atomic<bool> m_guestManagedColorBufferLifetime{false};

    gfxstream::base::MessageChannel<HandleType, 1024> mOutstandingColorBufferDestroys;

    Compositor* m_compositor = nullptr;
    bool m_useVulkanComposition = false;

    std::unique_ptr<vk::VkEmulation> m_emulationVk;

    // The implementation for Vulkan native swapchain. Only initialized when useVulkan is set when
    // calling FrameBuffer::initialize(). DisplayVk is actually owned by VkEmulation.
    vk::DisplayVk* m_displayVk = nullptr;
    VkInstance m_vkInstance = VK_NULL_HANDLE;
    std::unique_ptr<gfxstream::host::RenderDoc> m_renderDoc = nullptr;

    // TODO(b/233939967): Refactor to create DisplayGl and DisplaySurfaceGl
    // and remove usage of non-generic DisplayVk.
    Display* m_display = nullptr;
    std::unique_ptr<DisplaySurface> m_displaySurface;

#if GFXSTREAM_ENABLE_HOST_GLES
    gl::DisplayGl* m_displayGl = nullptr;
#endif

    // CompositorGl.
    // TODO: update RenderDoc to be a DisplaySurfaceUser.
    std::vector<DisplaySurfaceUser*> m_displaySurfaceUsers;

    // UUIDs of physical devices for Vulkan and GLES, respectively.  In most
    // cases, this determines whether we can support zero-copy interop.
    using VkUuid = std::array<uint8_t, VK_UUID_SIZE>;
    VkUuid m_vulkanUUID{};

    int m_vsyncHz = 60;

    // Vsync thread.
    std::unique_ptr<VsyncThread> m_vsyncThread = {};

    struct DisplayConfig {
        int w;
        int h;
        int dpiX;
        int dpiY;
        DisplayConfig() {}
        DisplayConfig(int w, int h, int x, int y) : w(w), h(h), dpiX(x), dpiY(y) {}
    };
    std::map<int, DisplayConfig> mDisplayConfigs;
    int mDisplayActiveConfigId = -1;

    std::unique_ptr<gl::EmulationGl> m_emulationGl;

    // The host associates color buffers with guest processes for memory
    // cleanup. Guest processes are identified with a host generated unique ID.
    // TODO(kaiyili): move all those resources to the ProcessResources struct.
    ProcOwnedColorBuffers m_procOwnedColorBuffers;

    // ScreenBackground, copy of the CPU data
    // TODO: keep and use the GPU blended display image for screenshots and remove this
    struct {
        struct RgbaColor {
            uint8_t r, g, b, a;
        };
        static_assert(sizeof(RgbaColor) == 4);
        int m_width = 0;
        int m_height = 0;
        std::vector<RgbaColor> m_rgbaData;

        void reset() {
            m_width = 0;
            m_height = 0;
            m_rgbaData.clear();
        }

        RgbaColor getPixelSafe(int x, int y) const {
            x = std::max(0, std::min(m_width - 1, x));
            y = std::max(0, std::min(m_height - 1, y));
            const uint32_t pixelIndex = (y * m_width + x);
            return m_rgbaData[pixelIndex];
        }

        RgbaColor bilinearSample(const float u, const float v) const {
            const float x = u * m_width;
            const float y = v * m_height;
            int x0 = static_cast<int>(std::floor(x));
            int y0 = static_cast<int>(std::floor(y));
            int x1 = x0 + 1;
            int y1 = y0 + 1;

            float tx = x - x0;
            float ty = y - y0;

            RgbaColor p00 = getPixelSafe(x0, y0);
            RgbaColor p10 = getPixelSafe(x1, y0);
            RgbaColor p01 = getPixelSafe(x0, y1);
            RgbaColor p11 = getPixelSafe(x1, y1);

            auto lerpComponent = [](uint8_t a, uint8_t b, float t) {
                return static_cast<uint8_t>(a + t * (b - a));
            };

            uint8_t rTop = lerpComponent(p00.r, p10.r, tx);
            uint8_t gTop = lerpComponent(p00.g, p10.g, tx);
            uint8_t bTop = lerpComponent(p00.b, p10.b, tx);

            uint8_t rBottom = lerpComponent(p01.r, p11.r, tx);
            uint8_t gBottom = lerpComponent(p01.g, p11.g, tx);
            uint8_t bBottom = lerpComponent(p01.b, p11.b, tx);

            RgbaColor result;
            result.r = lerpComponent(rTop, rBottom, ty);
            result.g = lerpComponent(gTop, gBottom, ty);
            result.b = lerpComponent(bTop, bBottom, ty);

            return result;
        }
    } mScreenBackgroundImage;
};

std::unique_ptr<FrameBuffer::Impl> FrameBuffer::Impl::Create(FrameBuffer* framebuffer,
                                                             uint32_t width, uint32_t height,
                                                             const FeatureSet& features,
                                                             bool useSubWindow) {
    GFXSTREAM_DEBUG("Creating Framebuffer: %dx%d, useSubWindow=%d", width, height, useSubWindow);

    gfxstream::host::InitializeTracing();

    std::unique_ptr<Impl> impl(new Impl(framebuffer, width, height, features, useSubWindow));
    if (!impl) {
        GFXSTREAM_ERROR("Failed to allocate FrameBuffer::Impl.");
        return nullptr;
    }

    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_DEFAULT_CATEGORY, "FrameBuffer::Impl::Init()");

    const char* ANDROID_EMU_RENDERDOC_ENVVAR = "ANDROID_EMU_RENDERDOC";
    const char* ANDROID_EMU_RENDERDOC_CAPTURE_PATH_TEMPLATE_ENVVAR =
        "ANDROID_EMU_RENDERDOC_CAPTURE_PATH_TEMPLATE";
    const char* ANDROID_EMU_RENDERDOC_LIBRARY_PATH = "ANDROID_EMU_RENDERDOC_LIBRARY_PATH";
    std::unique_ptr<gfxstream::host::RenderDocWithMultipleVkInstances>
        renderDocMultipleVkInstances = nullptr;

    if (!gfxstream::base::getEnvironmentVariable(ANDROID_EMU_RENDERDOC_ENVVAR).empty()) {
        std::string renderDocLibraryPath =
            gfxstream::base::getEnvironmentVariable(ANDROID_EMU_RENDERDOC_LIBRARY_PATH);
        const bool renderDocLibraryPathIsGiven = !renderDocLibraryPath.empty();
        if (!renderDocLibraryPathIsGiven) {
            // Look into default places
#ifdef _WIN32
            renderDocLibraryPath = R"(C:\Program Files\RenderDoc\renderdoc.dll)";
#elif defined(__APPLE__)
            renderDocLibraryPath = "librenderdoc.dylib";
#elif defined(__linux__)
            renderDocLibraryPath = "librenderdoc.so";
#else
            renderDocLibraryPath = "librenderdoc";
#endif
        }

        SharedLibrary* renderdocLib = nullptr;
        renderdocLib = SharedLibrary::open(renderDocLibraryPath.c_str());
        impl->m_renderDoc = gfxstream::host::RenderDoc::create(renderdocLib);
        if (impl->m_renderDoc) {
            renderDocMultipleVkInstances =
                std::make_unique<gfxstream::host::RenderDocWithMultipleVkInstances>(
                    *impl->m_renderDoc);
            if (!renderDocMultipleVkInstances) {
                GFXSTREAM_ERROR(
                    "Failed to initialize RenderDoc with multiple VkInstances. Can't capture any "
                    "information from guest VkInstances with RenderDoc.");
            } else {
                const std::string capturePath = gfxstream::base::getEnvironmentVariable(
                    ANDROID_EMU_RENDERDOC_CAPTURE_PATH_TEMPLATE_ENVVAR);
                if (capturePath.empty()) {
                    GFXSTREAM_INFO(
                        "RenderDoc integration is enabled. Using default capture path, use "
                        "%s to change.",
                        ANDROID_EMU_RENDERDOC_CAPTURE_PATH_TEMPLATE_ENVVAR);
                } else {
                    renderDocMultipleVkInstances->setCaptureFilePathTemplate(capturePath);
                    GFXSTREAM_INFO("RenderDoc integration is enabled. Capture path template: %s",
                                   capturePath.c_str());
                }
            }
        } else {
            std::string errorMsg =
                "ANDROID_EMU_RENDERDOC is set, but RenderDoc integration cannot be enabled.";
            // Give a hint to ask user set an envvar to setup the library path
            if (renderDocLibraryPathIsGiven) {
                errorMsg += " ANDROID_EMU_RENDERDOC_LIBRARY_PATH is set to ";
                errorMsg += renderDocLibraryPath;
            } else {
                errorMsg += " Use ANDROID_EMU_RENDERDOC_LIBRARY_PATH to set correct path";
            }
            GFXSTREAM_ERROR(errorMsg.c_str());
        }
    }

    // Initialize Vulkan emulation state
    //
    // Note: This must happen before any use of s_egl,
    // or it's possible that the existing EGL display and contexts
    // used by underlying EGL driver might become invalid,
    // preventing new contexts from being created that share
    // against those contexts.
    if (impl->m_features.VulkanValidation.getValue().has_value() ||
        impl->m_features.VulkanValidationIncludeFilter.getValue().has_value() ||
        impl->m_features.VulkanValidationExcludeFilter.getValue().has_value()) {
        vk::ensureVulkanValidationLayersEnabled();
    }

    vk::VulkanDispatch* vkDispatch = nullptr;
    if (impl->m_features.Vulkan.enabled()) {
        vkDispatch = vk::vkDispatch(false /* not for testing */);

        impl->m_emulationVk = vk::VkEmulation::create(vkDispatch, impl.get(), impl->m_features);
        if (!impl->m_emulationVk) {
            GFXSTREAM_ERROR(
                "Failed to initialize global Vulkan emulation requested. Try updating your GPU "
                "drivers, using software rendering or disabling Vulkan feature support.");

#ifdef CONFIG_AEMU
            // This happens frequently enough to try to recover by disabling Vulkan support
            if (impl->m_features.VulkanNativeSwapchain.enabled() ||
                impl->m_features.GuestVulkanOnly.enabled()) {
                // Do not try to recover if Vulkan is mandatory for other features
                GFXSTREAM_ERROR(
                    "Requested Vulkan related features, but Vulkan could not be initialized!");
                return nullptr;
            } else {
                GFXSTREAM_WARNING(
                    "Emulator will try disabling Vulkan support, this is an unsupported path.");
                impl->m_vulkanEnabled = false;
                impl->m_vkInstance = VK_NULL_HANDLE;
                impl->m_features.Vulkan.setEnabled(false);
            }
#else
            return nullptr;
#endif
        } else {
            impl->m_vulkanEnabled = true;
            impl->m_features = impl->m_emulationVk->getFeatures();
            if (impl->m_features.VulkanNativeSwapchain.enabled()) {
                impl->m_vkInstance = impl->m_emulationVk->getInstance();
            }

            auto vulkanUuidOpt = impl->m_emulationVk->getDeviceUuid();
            if (vulkanUuidOpt) {
                impl->m_vulkanUUID = *vulkanUuidOpt;
            } else {
                GFXSTREAM_WARNING("Doesn't support id properties, no vulkan device UUID");
            }
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    const bool needEmulationGl = !impl->m_features.GuestVulkanOnly.enabled();
#ifdef CONFIG_AEMU
    // Always initialize EGL/GLES dispatchers for the Android Emulator, as they
    // are needed for offscreen rendering on qemu-level.
    const bool needGlDispatchers = true;
#else
    const bool needGlDispatchers = needEmulationGl;
#endif
    if (needGlDispatchers) {
        if (!EmulationGl::initDispatchers(impl->m_features.EglOnEgl.enabled())) {
            GFXSTREAM_ERROR("Failed to initialize GL dispatchers.");
            return nullptr;
        }

        // Do not initialize GL emulation if the guest is using ANGLE.
        if (needEmulationGl) {
            impl->m_emulationGl =
                EmulationGl::create(width, height, impl->m_features, useSubWindow, impl.get());
            if (!impl->m_emulationGl) {
                GFXSTREAM_ERROR("Failed to initialize GL emulation.");
                return nullptr;
            }
        }
    }
#endif

    impl->m_useVulkanComposition = impl->m_emulationVk &&
        (impl->m_features.GuestVulkanOnly.enabled() || impl->m_features.VulkanNativeSwapchain.enabled());

    uint32_t maxApiVersion = VK_API_VERSION_1_3;
    if (impl->m_emulationVk) {
        std::optional<uint32_t> featureMaxApiVersion =
            impl->m_features.GuestVulkanMaxApiVersion.getValue();
        if (featureMaxApiVersion) {
            GFXSTREAM_DEBUG("%s: Maximum Vulkan API version will be limited", __func__);
            maxApiVersion = featureMaxApiVersion.value();
        } else {
            // Use maximum available by default
            maxApiVersion = impl->m_emulationVk->vulkanInstanceVersion();
            // On Android, CTS will not allow supporting higher Vulkan API versions, limit
            // them by setting up the maximum api version for the emulation.
            // TODO: Use android.hardware.vulkan.version system property
            const int guest_android_api_level = get_gfxstream_guest_android_api_level();
            if (guest_android_api_level != -1 && guest_android_api_level < 37 &&
                maxApiVersion > VK_API_VERSION_1_3) {
                // Older system images should not expose higher than Vulkan 1.3
                GFXSTREAM_DEBUG(
                    "%s: Guest API level: %d, maximum Vulkan API version will be limited to 1.3",
                    __func__, get_gfxstream_guest_android_api_level());
                maxApiVersion = VK_API_VERSION_1_3;
            }
        }
    }

    vk::VkEmulation::Features vkEmulationFeatures = {
        .glInteropSupported = false,  // Set later.
        .deferredCommands =
            gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_DISABLE_DEFERRED_COMMANDS")
                .empty(),
        .createResourceWithRequirements =
            gfxstream::base::getEnvironmentVariable(
                "ANDROID_EMU_VK_DISABLE_USE_CREATE_RESOURCES_WITH_REQUIREMENTS")
                .empty(),
        .useVulkanComposition = impl->m_useVulkanComposition,
        .useVulkanNativeSwapchain = impl->m_features.VulkanNativeSwapchain.enabled(),
        .guestRenderDoc = std::move(renderDocMultipleVkInstances),
        .enableYcbcrEmulation = false,
        .guestVulkanOnly = impl->m_features.GuestVulkanOnly.enabled(),
        .useDedicatedAllocations = false,  // Set later.
        .guestVulkanMaxApiVersion = maxApiVersion,
        .enableProtectedMemoryEmulation = impl->m_features.VulkanProtectedMemoryEmulation.enabled(),
    };

    //
    // Cache the GL strings so we don't have to think about threading or
    // current-context when asked for them.
    //
    bool useVulkanGraphicsDiagInfo = impl->m_emulationVk &&
                                     impl->m_features.VulkanNativeSwapchain.enabled() &&
                                     impl->m_features.GuestVulkanOnly.enabled();

    if (useVulkanGraphicsDiagInfo) {
        impl->m_graphicsAdapterVendor = impl->m_emulationVk->getGpuVendor();
        impl->m_graphicsAdapterName = impl->m_emulationVk->getGpuName();
        impl->m_graphicsApiVersion = impl->m_emulationVk->getGpuVersionString();
        impl->m_graphicsApiExtensions = impl->m_emulationVk->getInstanceExtensionsString();
        impl->m_graphicsDeviceExtensions = impl->m_emulationVk->getDeviceExtensionsString();
#if GFXSTREAM_ENABLE_HOST_GLES
    } else if (impl->m_emulationGl) {
        impl->m_graphicsAdapterVendor = impl->m_emulationGl->getGlesVendor();
        impl->m_graphicsAdapterName = impl->m_emulationGl->getGlesRenderer();
        impl->m_graphicsApiVersion = impl->m_emulationGl->getGlesVersionString();
        impl->m_graphicsApiExtensions = impl->m_emulationGl->getGlesExtensionsString();
        impl->m_graphicsDeviceExtensions = "N/A";
#endif
    } else {
        impl->m_graphicsAdapterVendor = "N/A";
        impl->m_graphicsAdapterName = "N/A";
        impl->m_graphicsApiVersion = "N/A";
        impl->m_graphicsApiExtensions = "N/A";
        impl->m_graphicsDeviceExtensions = "N/A";
    }

    // Attempt to get the device UUID of the gles and match with Vulkan. If
    // they match, interop is possible. If they don't, then don't trust the
    // result of interop query to egl and fall back to CPU copy, as we might
    // have initialized Vulkan devices and GLES contexts from different
    // physical devices.

    bool vulkanInteropSupported = true;
    // First, if the VkEmulation instance doesn't support ext memory capabilities,
    // it won't support uuids.
    if (!impl->m_emulationVk || !impl->m_emulationVk->supportsPhysicalDeviceIDProperties()) {
        vulkanInteropSupported = false;
    }
    if (!impl->m_emulationGl) {
        vulkanInteropSupported = false;
    } else {
#if GFXSTREAM_ENABLE_HOST_GLES
        if (!impl->m_emulationGl->isGlesVulkanInteropSupported()) {
            vulkanInteropSupported = false;
        }
        const auto& glesDeviceUuid = impl->m_emulationGl->getGlesDeviceUuid();
        if (!glesDeviceUuid || glesDeviceUuid != impl->m_vulkanUUID) {
            vulkanInteropSupported = false;
        }
#endif
    }

    if (gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD") == "lavapipe"
            || gfxstream::base::getEnvironmentVariable("ANDROID_EMU_VK_ICD") == "swiftshader") {
        vulkanInteropSupported = false;
        GFXSTREAM_DEBUG("vk icd software rendering, disable interop");
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (vulkanInteropSupported && impl->m_emulationGl && impl->m_emulationGl->isMesa()) {
        // Mesa currently expects dedicated allocations for external memory sharing
        // between GL and VK. See b/265186355.
        vkEmulationFeatures.useDedicatedAllocations = true;
    }
#endif

    GFXSTREAM_DEBUG("glvk interop final: %d", vulkanInteropSupported);
    vkEmulationFeatures.glInteropSupported = vulkanInteropSupported;
    if (impl->m_emulationVk && impl->m_features.Vulkan.enabled()) {
        impl->m_emulationVk->initFeatures(std::move(vkEmulationFeatures));

        auto* display = impl->m_emulationVk->getDisplay();
        if (display) {
            impl->m_displayVk = display;
            impl->m_displaySurfaceUsers.push_back(impl->m_displayVk);
        }
    }

    if (impl->m_emulationVk && impl->m_useVulkanComposition) {
        GFXSTREAM_DEBUG("Performing composition using CompositorVk.");
        impl->m_compositor = impl->m_emulationVk->getCompositor();
    } else {
#if GFXSTREAM_ENABLE_HOST_GLES
        if (impl->m_emulationGl) {
            GFXSTREAM_DEBUG("Performing composition using CompositorGl.");
            impl->m_compositor = impl->m_emulationGl->getCompositor();
        }
#endif
    }
    if (!impl->m_compositor) {
        GFXSTREAM_ERROR("Failed to initialize the compositor.");
        return nullptr;
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (impl->m_emulationGl) {
        auto displayGl = impl->m_emulationGl->getDisplay();
        impl->m_displayGl = displayGl;
        impl->m_displaySurfaceUsers.push_back(displayGl);
    }
#endif

    GFXSTREAM_INFO("Graphics Adapter Vendor %s", impl->m_graphicsAdapterVendor.c_str());
    GFXSTREAM_INFO("Graphics Adapter %s", impl->m_graphicsAdapterName.c_str());
    GFXSTREAM_INFO("Graphics API Version %s", impl->m_graphicsApiVersion.c_str());
    GFXSTREAM_INFO("Graphics API Extensions %s", impl->m_graphicsApiExtensions.c_str());
    GFXSTREAM_INFO("Graphics Device Extensions %s", impl->m_graphicsDeviceExtensions.c_str());

    if (impl->m_useVulkanComposition) {
        impl->m_postWorker.reset(
            new PostWorkerVk(impl.get(), impl->m_compositor, impl->m_displayVk));
    } else {
        const bool shouldPostOnlyOnMainThread = postOnlyOnMainThread();

#if GFXSTREAM_ENABLE_HOST_GLES
        PostWorkerGl* postWorkerGl =
            new PostWorkerGl(shouldPostOnlyOnMainThread, impl.get(), impl->m_compositor,
                             impl->m_displayGl, impl->m_emulationGl.get());
        impl->m_postWorker.reset(postWorkerGl);
        impl->m_displaySurfaceUsers.push_back(postWorkerGl);
#endif
    }

    // VkDecoderGlobalState must be initialized after m_emulationVk initialization is complete
    if (impl->m_vulkanEnabled) {
        vk::VkDecoderGlobalState::initialize(impl->m_emulationVk.get());
    }

    // Start up the single sync thread. If we are using Vulkan native
    // swapchain, then don't initialize SyncThread worker threads with EGL
    // contexts.
    SyncThread::initialize(
        /* hasGL */ impl->m_emulationGl != nullptr);

    // Start the vsync thread
    const uint64_t kOneSecondNs = 1000000000ULL;
    impl->m_vsyncThread.reset(new VsyncThread((uint64_t)kOneSecondNs / (uint64_t)impl->m_vsyncHz));

    if (width == 0 && height == 0) {
        impl->m_lastPostedColorBuffer =
            impl->createColorBuffer(1, 1, GfxstreamFormat::R8G8B8A8_UNORM);
        if (impl->m_lastPostedColorBuffer) {
            impl->openColorBuffer(impl->m_lastPostedColorBuffer);
        }
    }

    // Nothing else to do - we're ready to rock!
    return impl;
}

FrameBuffer::Impl::Impl(FrameBuffer* framebuffer, int p_width, int p_height,
                        const gfxstream::host::FeatureSet& features, bool useSubWindow)
    : m_framebuffer(framebuffer),
      m_features(features),
      m_framebufferWidth(p_width),
      m_framebufferHeight(p_height),
      m_windowWidth(p_width),
      m_windowHeight(p_height),
      m_useSubWindow(useSubWindow),
      m_fpsStats(getenv("SHOW_FPS_STATS") != nullptr),
      m_readbackThread(
        []() {
            GFXSTREAM_TRACE_NAME_THREAD("Gfxstream Readback Worker");
        },
        [this](FrameBuffer::Impl::Readback&& readback) {
            return sendReadbackWorkerCmd(readback);
        }),
      m_refCountPipeEnabled(features.RefCountPipe.enabled()),
      m_noDelayCloseColorBufferEnabled(features.NoDelayCloseColorBuffer.enabled() ||
                                       features.Minigbm.enabled()),
      m_postThread(
        []() {
            GFXSTREAM_TRACE_NAME_THREAD("Gfxstream Post Worker");
        },
        [this](Post&& post) {
            return postWorkerFunc(post);
        }) {
    mDisplayActiveConfigId = 0;
    mDisplayConfigs[0] = {p_width, p_height, 160, 160};
    uint32_t displayId = 0;
    if (createDisplay(&displayId) < 0) {
        GFXSTREAM_ERROR( "Failed to create default display");
    }

    setDisplayPose(displayId, 0, 0, getWidth(), getHeight(), 0);
}

FrameBuffer::Impl::~Impl() {
    m_shuttingDown = true;
    m_processCleanupThread.stop();

    AutoLock fbLock(m_lock);

    m_postThread.enqueue({PostCmd::Exit});
    m_postThread.join();
    m_postWorker.reset();

    // Run other cleanup callbacks
    // Avoid deadlock by first storing a separate list of callbacks
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        for (auto& [_, processResources] : m_guestProcessResources) {
            auto procCallbacks = processResources->takeCleanupCallbacks();
            callbacks.insert(callbacks.end(),
                             std::make_move_iterator(procCallbacks.begin()),
                             std::make_move_iterator(procCallbacks.end()));
        }
    }

    fbLock.unlock();

    for (auto& cb : callbacks) {
        cb();
    }

    fbLock.lock();

    if (m_useSubWindow) {
        removeSubWindow_locked();
    }

    m_readbackThread.enqueue({ReadbackCmd::Exit});
    m_readbackThread.join();

    m_vsyncThread.reset();

    SyncThread::destroy();

#ifndef CONFIG_AEMU
    clearAllPendingHeadlessComposesLocked();
#endif
    sweepColorBuffersLocked();

    m_buffers.clear();
    {
        AutoLock lock(m_colorBufferMapLock);
        m_colorbuffers.clear();
    }
    m_colorBufferDelayedCloseList.clear();

    if (m_emulationGl) {
        m_emulationGl.reset();
    }
    if (m_emulationVk) {
        vk::VkDecoderGlobalState::reset();
        m_emulationVk.reset();
    }
}

WorkerProcessingResult FrameBuffer::Impl::sendReadbackWorkerCmd(const Readback& readback) {
    if (readback.cmd == ReadbackCmd::Exit) {
        if (m_readbackWorker) {
            m_readbackWorker->deinit();
        }
        return WorkerProcessingResult::Stop;
    }
    ensureReadbackWorker();
    if (!m_readbackWorker) {
        GFXSTREAM_ERROR(
            "Skipping readback command %d for display %u: GL ReadbackWorker unavailable",
            static_cast<int>(readback.cmd), readback.displayId);
        return WorkerProcessingResult::Continue;
    }
    switch (readback.cmd) {
    case ReadbackCmd::Init:
        m_readbackWorker->init();
        return WorkerProcessingResult::Continue;
    case ReadbackCmd::GetPixels:
        m_readbackWorker->getPixels(readback.displayId, readback.pixelsOut, readback.bytes);
        return WorkerProcessingResult::Continue;
    case ReadbackCmd::AddRecordDisplay:
        m_readbackWorker->initReadbackForDisplay(readback.displayId, readback.width, readback.height);
        return WorkerProcessingResult::Continue;
    case ReadbackCmd::DelRecordDisplay:
        m_readbackWorker->deinitReadbackForDisplay(readback.displayId);
        return WorkerProcessingResult::Continue;
    case ReadbackCmd::Exit:
        m_readbackWorker->deinit();
        return WorkerProcessingResult::Stop;
    }
    return WorkerProcessingResult::Stop;
}

WorkerProcessingResult FrameBuffer::Impl::postWorkerFunc(Post& post) {
    switch (post.cmd) {
        case PostCmd::Post: {
            // We wrap the callback like this to workaround a bug in the MS STL implementation.
            auto packagePostCmdCallback =
                std::shared_ptr<Post::CompletionCallback>(std::move(post.completionCallback));
            std::unique_ptr<Post::CompletionCallback> postCallback =
                std::make_unique<Post::CompletionCallback>(
                    [packagePostCmdCallback](std::shared_future<void> waitForGpu) {
                        SyncThread::get()->triggerGeneral(
                            [composeCallback = std::move(packagePostCmdCallback), waitForGpu] {
                                (*composeCallback)(waitForGpu);
                            },
                            "Wait for post");
                    });
            m_postWorker->post(post.cb, std::move(postCallback), post.colorTransform);
            decColorBufferRefCountNoDestroy(post.cbHandle);
            break;
        }
        case PostCmd::Viewport:
            m_postWorker->viewport(post.viewport.width,
                                   post.viewport.height);
            break;
        case PostCmd::Compose: {
            std::unique_ptr<FlatComposeRequest> composeRequest;
            std::unique_ptr<Post::CompletionCallback> composeCallback;
            if (post.composeVersion <= 1) {
                composeCallback = std::move(post.completionCallback);
                composeRequest = ToFlatComposeRequest((ComposeDevice*)post.composeBuffer.data());
            } else {
                // std::shared_ptr(std::move(...)) is WA for MSFT STL implementation bug:
                // https://developercommunity.visualstudio.com/t/unable-to-move-stdpackaged-task-into-any-stl-conta/108672
                auto packageComposeCallback =
                    std::shared_ptr<Post::CompletionCallback>(std::move(post.completionCallback));
                composeCallback = std::make_unique<Post::CompletionCallback>(
                    [packageComposeCallback](
                        std::shared_future<void> waitForGpu) {
                        SyncThread::get()->triggerGeneral(
                            [composeCallback = std::move(packageComposeCallback), waitForGpu] {
                                (*composeCallback)(waitForGpu);
                            },
                            "Wait for host composition");
                    });
                composeRequest = ToFlatComposeRequest((ComposeDevice_v2*)post.composeBuffer.data());
            }
            m_postWorker->compose(std::move(composeRequest), std::move(composeCallback));
            break;
        }
        case PostCmd::Clear:
            m_postWorker->clear();
            break;
        case PostCmd::Screenshot:
            m_postWorker->screenshot(
                    post.screenshot.cb, post.screenshot.screenwidth,
                    post.screenshot.screenheight,
                    post.screenshot.rotation,
                    post.screenshot.pixelsFormat,
                    post.screenshot.pixels, post.screenshot.rect,
                    post.colorTransform);
            decColorBufferRefCountNoDestroy(post.cbHandle);
            break;
        case PostCmd::Block:
            m_postWorker->block(std::move(post.block->scheduledSignal),
                                std::move(post.block->continueSignal));
            break;
        case PostCmd::Exit:
            m_postWorker->exit();
            return WorkerProcessingResult::Stop;
        default:
            break;
    }
    return WorkerProcessingResult::Continue;
}

std::future<void> FrameBuffer::Impl::sendPostWorkerCmd(Post post) {
    if (!m_postThreadStarted.load(std::memory_order_acquire)) {
        m_postThread.start();
        m_postThreadStarted.store(true, std::memory_order_release);
    }

    bool shouldPostOnlyOnMainThread = postOnlyOnMainThread();
    // If we want to run only in the main thread and we are actually running
    // in the main thread already, don't use the PostWorker thread. Ideally,
    // PostWorker should handle this and dispatch directly, but we'll need to
    // transfer ownership of the thread to PostWorker.
    // TODO(lfy): do that refactor
    // For now, this fixes a screenshot issue on macOS.
    std::future<void> res = std::async(std::launch::deferred, [] {});
    res.wait();
    if (shouldPostOnlyOnMainThread && (PostCmd::Screenshot == post.cmd) &&
        get_gfxstream_window_operations().is_current_thread_ui_thread()) {
        getColorBufferScreenshot(post.cb, post.screenshot.screenwidth, post.screenshot.screenheight,
                                 post.screenshot.rotation, post.screenshot.pixelsFormat,
                                 post.screenshot.pixels, post.screenshot.rect, post.colorTransform);
    } else {
        std::future<void> completeFuture =
            m_postThread.enqueue(Post(std::move(post)));
        if (!shouldPostOnlyOnMainThread ||
            (PostCmd::Screenshot == post.cmd &&
             !get_gfxstream_window_operations().is_current_thread_ui_thread())) {
            res = std::move(completeFuture);
        }
    }
    return res;
}

void FrameBuffer::Impl::setPostCallback(Renderer::OnPostCallback onPost, void* onPostContext,
                                        uint32_t displayId, bool useBgraReadback) {
    AutoLock lock(m_lock);
    // Latch that this embedder uses post callbacks (even when opting in via a
    // deferred nullptr registration) so headless compose() tracks the latest
    // main-display ColorBuffer without changing virtio-gpu / stream_renderer
    // callers that never call setPostCallback().
    m_usesPostCallback = true;
    if (onPost) {
        uint32_t w, h;
        if (!get_gfxstream_multi_display_operations().get_display_info(
                displayId, nullptr, nullptr, &w, &h, nullptr, nullptr, nullptr)) {
            GFXSTREAM_ERROR("display %d not exist, cancelling OnPost callback", displayId);
            return;
        }
        if (m_onPost.find(displayId) != m_onPost.end()) {
            GFXSTREAM_ERROR("display %d already configured for recording", displayId);
            return;
        }
        if (hasEmulationGl() && !m_readbackThreadStarted.load(std::memory_order_acquire)) {
            m_readbackThread.start();
            m_readbackThread.enqueue({ ReadbackCmd::Init });
            m_readbackThreadStarted.store(true, std::memory_order_release);
        }
        uint32_t allocW = w;
        uint32_t allocH = h;
        if (displayId == 0) {
            std::tie(allocW, allocH) = largestDisplay0ModeSize(w, h);
        }
        m_onPost[displayId].cb = onPost;
        m_onPost[displayId].context = onPostContext;
        m_onPost[displayId].displayId = displayId;
        m_onPost[displayId].width = w;
        m_onPost[displayId].height = h;
        m_onPost[displayId].img.resize(4ULL * allocW * allocH);
        m_onPost[displayId].readBgra = useBgraReadback;
        if (m_readbackThreadStarted.load(std::memory_order_acquire)) {
            std::future<void> completeFuture = m_readbackThread.enqueue(
                {ReadbackCmd::AddRecordDisplay, displayId, nullptr, 0, allocW, allocH});
            completeFuture.wait();
        }
    } else {
        if (m_readbackThreadStarted.load(std::memory_order_acquire)) {
            std::future<void> completeFuture =
                m_readbackThread.enqueue({ReadbackCmd::DelRecordDisplay, displayId});
            completeFuture.wait();
        }
        m_onPost.erase(displayId);
    }
}

static void subWindowRepaint(void* param) {
    GFXSTREAM_DEBUG("call repost from subWindowRepaint callback");
    auto fb = static_cast<FrameBuffer*>(param);
    fb->repost();
}

namespace {

class ScopedPromise {
   public:
    ~ScopedPromise() { mPromise.set_value(); }
    std::future<void> getFuture() { return mPromise.get_future(); }
    DISALLOW_COPY_ASSIGN_AND_MOVE(ScopedPromise);
    static std::tuple<std::unique_ptr<ScopedPromise>, std::future<void>> create() {
        auto scopedPromise = std::unique_ptr<ScopedPromise>(new ScopedPromise());
        auto future = scopedPromise->mPromise.get_future();
        return std::make_tuple(std::move(scopedPromise), std::move(future));
    }

   private:
    ScopedPromise() = default;
    std::promise<void> mPromise;
};

}  // namespace

bool FrameBuffer::Impl::setupSubWindow(FBNativeWindowType p_window, int wx, int wy, int ww, int wh,
                                       int fbw, int fbh, float dpr, float zRot, bool deleteExisting,
                                       bool hideWindow) {
    GFXSTREAM_DEBUG("Begin setupSubWindow");
    if (!m_useSubWindow) {
        GFXSTREAM_ERROR("%s: Cannot create native sub-window in this configuration\n",
                        __FUNCTION__);
        return false;
    }

    // Do a quick check before even taking the lock - maybe we don't need to
    // do anything here.

    const bool shouldCreateSubWindow = !m_subWin || deleteExisting;

    // On Mac, since window coordinates are Y-up and not Y-down, the
    // subwindow may not change dimensions, but because the main window
    // did, the subwindow technically needs to be re-positioned. This
    // can happen on rotation, so a change in Z-rotation can be checked
    // for this case. However, this *should not* be done on Windows/Linux,
    // because the functions used to resize a native window on those hosts
    // will block if the shape doesn't actually change, freezing the
    // emulator.
    const bool shouldMoveSubWindow =
        !shouldCreateSubWindow &&
        !(m_x == wx && m_y == wy && m_windowWidth == ww && m_windowHeight == wh && m_dpr == dpr
#if defined(__APPLE__)
          && m_zRot == zRot
#endif
        );

    const bool redrawSubwindow =
        shouldCreateSubWindow || shouldMoveSubWindow || m_zRot != zRot || m_dpr != dpr ||
        m_windowContentFullWidth != fbw || m_windowContentFullHeight != fbh;
    if (!shouldCreateSubWindow && !shouldMoveSubWindow && !redrawSubwindow) {
        assert(isFrameBufferInitialized());
        GFXSTREAM_DEBUG("Exit setupSubWindow (nothing to do)");
        return true;
    }

    std::unique_ptr<ScopedPromise> postWorkerContinueSignal;
    std::future<void> postWorkerContinueSignalFuture;
    std::tie(postWorkerContinueSignal, postWorkerContinueSignalFuture) = ScopedPromise::create();
    {
        blockPostWorker(std::move(postWorkerContinueSignalFuture)).wait();
    }
    if (m_displayVk) {
        m_displayVk->drainQueues();
    }

    AutoLock mutex(m_lock);
    if (deleteExisting) {
        removeSubWindow_locked();
    }

    bool success = false;

    // If the subwindow doesn't exist, create it with the appropriate dimensions
    if (!m_subWin) {
        // Create native subwindow for FB display output
        m_x = wx;
        m_y = wy;
        m_windowWidth = ww;
        m_windowHeight = wh;

        if (!hideWindow) {
            m_subWin = createSubWindow(p_window, m_x, m_y, m_windowWidth, m_windowHeight, dpr,
                                       subWindowRepaint, m_framebuffer, hideWindow);
        }
        if (m_subWin) {
            m_nativeWindow = p_window;

            if (m_displayVk) {
                m_displaySurface = m_emulationVk->createDisplaySurface(
                    m_subWin, m_windowWidth * dpr, m_windowHeight * dpr);
            } else if (m_emulationGl) {
#if GFXSTREAM_ENABLE_HOST_GLES
                m_displaySurface = m_emulationGl->createWindowSurface(m_windowWidth * dpr,
                                                                      m_windowHeight * dpr,
                                                                      m_subWin);
#endif
            } else {
                GFXSTREAM_FATAL("Unhandled window surface creation.");
            }

            if (m_displaySurface) {
                // Some backends use a default display surface. Unbind from that before
                // binding the new display surface. which potentially needs to be unbound.
                for (auto* displaySurfaceUser : m_displaySurfaceUsers) {
                    displaySurfaceUser->unbindFromSurface();
                }

                // TODO: Make RenderDoc a DisplaySurfaceUser.
                if (m_displayVk) {
                    if (m_renderDoc) {
                        m_renderDoc->call(gfxstream::host::RenderDoc::kSetActiveWindow,
                                          RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE(m_vkInstance),
                                          reinterpret_cast<RENDERDOC_WindowHandle>(m_subWin));
                    }
                }

                m_px = 0;
                m_py = 0;
                for (auto* displaySurfaceUser : m_displaySurfaceUsers) {
                    displaySurfaceUser->bindToSurface(m_displaySurface.get());
                }
                success = true;
            } else {
                // Display surface creation failed.
                if (m_emulationGl) {
                    // NOTE: This can typically happen with software-only renderers like OSMesa.
                    destroySubWindow(m_subWin);
                    m_subWin = (EGLNativeWindowType)0;
                } else {
                    GFXSTREAM_FATAL("Failed to create DisplaySurface.");
                }
            }
        }
    }

    // At this point, if the subwindow doesn't exist, it is because it either
    // couldn't be created
    // in the first place or the EGLSurface couldn't be created.
    if (m_subWin) {
        if (!shouldMoveSubWindow) {
            // Ensure that at least viewport parameters are properly updated.
            success = true;
        } else {
            // Only attempt to update window geometry if anything has actually
            // changed.
            m_x = wx;
            m_y = wy;
            m_windowWidth = ww;
            m_windowHeight = wh;

            {
                success = moveSubWindow(m_nativeWindow, m_subWin, m_x, m_y, m_windowWidth,
                                        m_windowHeight, dpr);
            }
            m_displaySurface->updateSize(m_windowWidth * dpr, m_windowHeight * dpr);
        }
        // We are safe to unblock the PostWorker thread now, because we have completed all the
        // operations that could modify the state of the m_subWin. We need to unblock the PostWorker
        // here because we may need to send and wait for other tasks dispatched to the PostWorker
        // later, e.g. the viewport command or the post command issued later.
        postWorkerContinueSignal.reset();

#ifndef CONFIG_AEMU
        std::vector<PendingHeadlessCompose> drainedPending;
        if (success && redrawSubwindow && !m_pendingHeadlessCompose.empty()) {
            // Flush deferred headless composes before posting the last frame
            // onto the newly attached subwindow (and any m_onPost callbacks).
            // Enqueue under m_lock so m_postThread's FIFO order places them
            // ahead of any concurrent guest compose, then drop m_lock while
            // waiting for completion.
            std::vector<std::future<void>> composeFutures;
            drainAndEnqueuePendingHeadlessComposesLocked(
                /*onlyWithConsumer=*/false, &drainedPending, &composeFutures);
            mutex.unlock();
            for (std::future<void>& future : composeFutures) {
                future.wait();
            }
            mutex.lock();
            if (!m_subWin) {
                GFXSTREAM_WARNING(
                    "setupSubWindow: subwindow was removed while flushing %zu deferred headless "
                    "compose(s)",
                    drainedPending.size());
                success = false;
            }
        }
#endif

        if (success && redrawSubwindow) {
            // Subwin creation or movement was successful,
            // update viewport and z rotation and draw
            // the last posted color buffer.
            m_dpr = dpr;
            m_zRot = zRot;
            if (m_displayVk == nullptr) {
                Post postCmd;
                postCmd.cmd = PostCmd::Viewport;
                postCmd.viewport.width = fbw;
                postCmd.viewport.height = fbh;
                sendPostWorkerCmd(std::move(postCmd));

                if (m_lastPostedColorBuffer) {
                    GFXSTREAM_DEBUG("setupSubwindow: draw last posted cb");
                    postImpl(m_lastPostedColorBuffer,
                        [](std::shared_future<void> waitForGpu) {}, false);
                } else {
                    Post clearCmd;
                    clearCmd.cmd = PostCmd::Clear;
                    sendPostWorkerCmd(std::move(clearCmd));
                }
            } else {
                if (m_lastPostedColorBuffer) {
                    GFXSTREAM_DEBUG("setupSubwindow: draw last posted cb");
                    postImpl(m_lastPostedColorBuffer,
                        [](std::shared_future<void> waitForGpu) {
                            waitForGpu.wait();
                        }, false);
                }
            }
            m_windowContentFullWidth = fbw;
            m_windowContentFullHeight = fbh;
        }
#ifndef CONFIG_AEMU
        for (PendingHeadlessCompose& pending : drainedPending) {
            releasePendingComposeLocked(pending);
        }
#endif
    }

    mutex.unlock();

    // Nobody ever checks for the return code, so there will be no retries or
    // even aborted run; if we don't mark the framebuffer as initialized here
    // its users will hang forever; if we do mark it, they will crash - which
    // is a better outcome (crash report == bug fixed).
    {
        std::lock_guard<std::mutex> lock(sGlobals()->lock);
        sInitState.store(FrameBufferInitState::kInitialized, std::memory_order_release);
    }
    sGlobals()->condVar.notify_all();

    GFXSTREAM_DEBUG("Exit setupSubWindow (successful setup)");
    return success;
}

bool FrameBuffer::Impl::removeSubWindow() {
    if (!m_useSubWindow) {
        GFXSTREAM_ERROR("Cannot remove native sub-window in this configuration");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(sGlobals()->lock);
        const FrameBufferInitState nextState = m_shuttingDown.load(std::memory_order_acquire)
                                                   ? FrameBufferInitState::kFailed
                                                   : FrameBufferInitState::kPending;
        sInitState.store(nextState, std::memory_order_release);
    }
    sGlobals()->condVar.notify_all();

    std::unique_ptr<ScopedPromise> postWorkerContinueSignal;
    std::future<void> postWorkerContinueSignalFuture;
    std::tie(postWorkerContinueSignal, postWorkerContinueSignalFuture) = ScopedPromise::create();
    {
        blockPostWorker(std::move(postWorkerContinueSignalFuture)).wait();
    }
    if (m_displayVk) {
        m_displayVk->drainQueues();
    }

    AutoLock mutex(m_lock);
    return removeSubWindow_locked();
}

bool FrameBuffer::Impl::removeSubWindow_locked() {
    if (!m_useSubWindow) {
        GFXSTREAM_ERROR("Cannot remove native sub-window in this configuration");
        return false;
    }
    bool removed = false;
    if (m_subWin) {
        for (auto* displaySurfaceUser : m_displaySurfaceUsers) {
            displaySurfaceUser->unbindFromSurface();
        }
        m_displaySurface.reset();

        destroySubWindow(m_subWin);

        m_subWin = (EGLNativeWindowType)0;
        removed = true;
    }
    return removed;
}

uint32_t FrameBuffer::Impl::genHandleLocked() NO_THREAD_SAFETY_ANALYSIS {
    HandleType id;
    do {
        id = ++sNextHandle;
    } while (id == 0 ||
#if GFXSTREAM_ENABLE_HOST_GLES
             (m_emulationGl && m_emulationGl->isHandleInUse(id)) ||
#endif
             m_colorbuffers.find(id) != m_colorbuffers.end() ||
             m_buffers.find(id) != m_buffers.end());

    return id;
}

bool FrameBuffer::Impl::isFormatSupported(GfxstreamFormat format) {
    bool supported = true;
    if (m_emulationGl) {
        supported &= m_emulationGl->isFormatSupported(format);
    }
    if (m_emulationVk) {
        supported &= m_emulationVk->isFormatSupported(format);
    }
    return supported;
}

HandleType FrameBuffer::Impl::createColorBuffer(int p_width, int p_height, GfxstreamFormat format) {
    AutoLock mutex(m_lock);
    sweepColorBuffersLocked();
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    HandleType handle = genHandleLocked();
    if (!createColorBufferWithResourceHandleLocked(p_width, p_height, format, handle)) {
        GFXSTREAM_ERROR("Failed to create color buffer with resource handle");
        return 0;
    }
    return handle;
}

HandleType FrameBuffer::Impl::createColorBufferDeprecated(int width, int height,
                                                          GLenum internalFormat,
                                                          FrameworkFormat frameworkFormat) {
    auto formatOpt = GetGfxstreamFormat(m_features, internalFormat, frameworkFormat);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Failed to convert gl-format:%d framework-format:%d", internalFormat,
                        frameworkFormat);
        return 0;
    }
    auto format = *formatOpt;
    return createColorBuffer(width, height, format);
}

bool FrameBuffer::Impl::createColorBufferWithResourceHandle(int p_width, int p_height,
                                                            GfxstreamFormat format,
                                                            HandleType handle,
                                                            bool linear) {
    {
        AutoLock mutex(m_lock);
        sweepColorBuffersLocked();

        AutoLock colorBufferMapLock(m_colorBufferMapLock);

        // Check for handle collision
        if (m_colorbuffers.count(handle) != 0) {
            GFXSTREAM_ERROR("ColorBuffer:%d already exists!", handle);
            return false;
        }

        if (!createColorBufferWithResourceHandleLocked(p_width, p_height, format, handle, linear)) {
            GFXSTREAM_ERROR("Could not create color buffer");
            return false;
        }
    }

    return true;
}

bool FrameBuffer::Impl::createColorBufferWithResourceHandleDeprecated(
    int width, int height, GLenum internalFormat, FrameworkFormat frameworkFormat,
    HandleType handle) {
    auto formatOpt = GetGfxstreamFormat(m_features, internalFormat, frameworkFormat);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Failed to convert gl-format:%d framework-format:%d", internalFormat,
                        frameworkFormat);
        return false;
    }
    auto format = *formatOpt;
    return createColorBufferWithResourceHandle(width, height, format, handle);
}

void FrameBuffer::Impl::registerColorBufferLocked(HandleType handle, ColorBufferPtr cb) {
    assert(m_colorbuffers.count(handle) == 0);
    // When guest feature flag RefCountPipe is on, no reference counting is
    // needed. We only memoize the mapping from handle to ColorBuffer.
    // Explicitly set refcount to 1 to avoid the colorbuffer being added to
    // m_colorBufferDelayedCloseList in FrameBuffer::Impl::onLoad().
    if (m_refCountPipeEnabled) {
        m_colorbuffers.try_emplace(handle, ReferenceCountedColorBuffer{std::move(cb), 1, false, 0});
    } else {
        const int apiLevel = get_gfxstream_guest_android_api_level();
        // pre-O and post-O use different color buffer memory management
        // logic
        if (apiLevel > 0 && apiLevel < 26) {
            m_colorbuffers.try_emplace(handle,
                                       ReferenceCountedColorBuffer{std::move(cb), 1, false, 0});

            RenderThreadInfo* tInfo = RenderThreadInfo::get();
            uint64_t puid = tInfo ? tInfo->m_puid : 0;
            if (puid) {
                m_procOwnedColorBuffers[puid].insert(handle);
            }
        } else {
            m_colorbuffers.try_emplace(handle,
                                       ReferenceCountedColorBuffer{std::move(cb), 0, false, 0});
        }
    }
}

bool FrameBuffer::Impl::createColorBufferWithResourceHandleLocked(int p_width, int p_height,
                                                                  GfxstreamFormat format,
                                                                  HandleType handle,
                                                                  bool linear) {
    ColorBufferPtr cb = ColorBuffer::create(m_emulationGl.get(), m_emulationVk.get(), p_width,
                                            p_height, format, handle, nullptr /*stream*/, linear);
    if (cb.get() == nullptr) {
        GFXSTREAM_ERROR("Failed to create ColorBuffer:%d format:%d with:%d height:%d", handle,
                        format, p_width, p_height);
        return false;
    }

    registerColorBufferLocked(handle, std::move(cb));
    return true;
}

HandleType FrameBuffer::Impl::createBuffer(uint64_t p_size, uint32_t memoryProperty) {
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    HandleType handle = genHandleLocked();
    if (!createBufferWithResourceHandleLocked(p_size, handle, memoryProperty)) {
        GFXSTREAM_ERROR("Failed to create buffer");
        return 0;
    }
    return handle;
}

bool FrameBuffer::Impl::createBufferWithResourceHandle(uint64_t size, HandleType handle) {
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    return createBufferWithResourceHandleLocked(size, handle, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

bool FrameBuffer::Impl::createBufferWithResourceHandleLocked(uint64_t p_size, HandleType handle,
                                                             uint32_t memoryProperty) {
    if (m_buffers.count(handle) != 0) {
        GFXSTREAM_ERROR("Buffer already exists with handle %d", handle);
        return false;
    }

    BufferPtr buffer(Buffer::create(m_emulationGl.get(), m_emulationVk.get(), p_size, handle));
    if (!buffer) {
        GFXSTREAM_ERROR("Create buffer failed.");
        return false;
    }

    m_buffers[handle] = {std::move(buffer)};

    return true;
}

int FrameBuffer::Impl::openColorBuffer(HandleType p_colorbuffer) {
    // When guest feature flag RefCountPipe is on, no reference counting is
    // needed.
    if (m_refCountPipeEnabled) return 0;

    RenderThreadInfo* tInfo = RenderThreadInfo::get();

    AutoLock mutex(m_lock);

    {
        AutoLock colorBuffermapLock(m_colorBufferMapLock);
        auto c = m_colorbuffers.find(p_colorbuffer);
        if (c == m_colorbuffers.end()) {
            // bad colorbuffer handle
            GFXSTREAM_ERROR("FB: openColorBuffer cb handle %d not found", p_colorbuffer);
            return -1;
        }
        c->second.refcount++;
        markOpened(&c->second);
    }

    uint64_t puid = tInfo ? tInfo->m_puid : 0;
    if (puid) {
        m_procOwnedColorBuffers[puid].insert(p_colorbuffer);
    }
    return 0;
}

void FrameBuffer::Impl::closeColorBuffer(HandleType p_colorbuffer) {
    // When guest feature flag RefCountPipe is on, no reference counting is
    // needed.
    if (m_refCountPipeEnabled) {
        return;
    }

    RenderThreadInfo* tInfo = RenderThreadInfo::get();

    std::vector<HandleType> toCleanup;

    AutoLock mutex(m_lock);
    uint64_t puid = tInfo ? tInfo->m_puid : 0;
    if (puid) {
        auto ite = m_procOwnedColorBuffers.find(puid);
        if (ite != m_procOwnedColorBuffers.end()) {
            const auto& cb = ite->second.find(p_colorbuffer);
            if (cb != ite->second.end()) {
                ite->second.erase(cb);
                if (closeColorBufferLocked(p_colorbuffer)) {
                    toCleanup.push_back(p_colorbuffer);
                }
            }
        }
    } else {
        if (closeColorBufferLocked(p_colorbuffer)) {
            toCleanup.push_back(p_colorbuffer);
        }
    }
}

void FrameBuffer::Impl::destroyColorBuffer(HandleType p_colorbuffer) {
    AutoLock mutex(m_lock);
    if (m_refCountPipeEnabled) {
        decColorBufferRefCountLocked(p_colorbuffer);
        return;
    }
    for (auto procIt = m_procOwnedColorBuffers.begin(); procIt != m_procOwnedColorBuffers.end();) {
        procIt->second.erase(p_colorbuffer);
        if (procIt->second.empty()) {
            procIt = m_procOwnedColorBuffers.erase(procIt);
        } else {
            ++procIt;
        }
    }
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        auto c = m_colorbuffers.find(p_colorbuffer);
        if (c != m_colorbuffers.end()) {
            if (c->second.closedTs != 0) {
                eraseDelayedCloseColorBufferLocked(c->first, c->second.closedTs);
            }
            m_colorbuffers.erase(c);
        }
    }
    performDelayedColorBufferCloseLocked(false);
}

void FrameBuffer::Impl::closeBuffer(HandleType p_buffer) {
    AutoLock mutex(m_lock);

    auto it = m_buffers.find(p_buffer);
    if (it == m_buffers.end()) {
        GFXSTREAM_ERROR("Failed to find Buffer:%d", p_buffer);
        return;
    }

    m_buffers.erase(it);
}

bool FrameBuffer::Impl::importBuffer(
    HandleType handle, const struct stream_renderer_handle* importHandle,
    const struct stream_renderer_import_data* importData) {
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    if (m_buffers.count(handle) != 0) {
        GFXSTREAM_ERROR("Buffer already exists with handle %d", handle);
        return false;
    }

    BufferPtr buffer(
        Buffer::import(m_emulationGl.get(), m_emulationVk.get(), handle, importHandle, importData));
    if (!buffer) {
        GFXSTREAM_ERROR("Import buffer %d failed.", handle);
        return false;
    }

    m_buffers[handle] = {std::move(buffer)};

    return true;
}

bool FrameBuffer::Impl::importColorBuffer(
    HandleType handle, const struct stream_renderer_handle* importHandle,
    const struct stream_renderer_import_data* importData) {
    AutoLock mutex(m_lock);
    sweepColorBuffersLocked();

    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    if (m_colorbuffers.count(handle) != 0) {
        GFXSTREAM_ERROR("ColorBuffer:%d already exists!", handle);
        return false;
    }

    ColorBufferPtr cb = ColorBuffer::import(m_emulationGl.get(), m_emulationVk.get(), handle,
                                            importHandle, importData);
    if (cb.get() == nullptr) {
        GFXSTREAM_ERROR("Failed to import ColorBuffer:%d", handle);
        return false;
    }

    registerColorBufferLocked(handle, std::move(cb));
    return true;
}

bool FrameBuffer::Impl::closeColorBufferLocked(HandleType p_colorbuffer, bool forced) {
    // When guest feature flag RefCountPipe is on, no reference counting is
    // needed.
    if (m_refCountPipeEnabled) {
        return false;
    }
    bool deleted = false;
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);

        if (m_noDelayCloseColorBufferEnabled) forced = true;

        auto c = m_colorbuffers.find(p_colorbuffer);
        if (c == m_colorbuffers.end()) {
            // This is harmless: it is normal for guest system to issue
            // closeColorBuffer command when the color buffer is already
            // garbage collected on the host. (we don't have a mechanism
            // to give guest a notice yet)
            return false;
        }

        // The guest can and will gralloc_alloc/gralloc_free and then
        // gralloc_register a buffer, due to API level (O+) or
        // timing issues.
        // So, we don't actually close the color buffer when refcount
        // reached zero, unless it has been opened at least once already.
        // Instead, put it on a 'delayed close' list to return to it later.
        if (--c->second.refcount == 0) {
            if (forced) {
                eraseDelayedCloseColorBufferLocked(c->first, c->second.closedTs);
                m_colorbuffers.erase(c);
                deleted = true;
            } else {
                c->second.closedTs = gfxstream::base::getUnixTimeUs();
                m_colorBufferDelayedCloseList.push_back({c->second.closedTs, p_colorbuffer});
            }
        }
    }

    performDelayedColorBufferCloseLocked(false);

    return deleted;
}

void FrameBuffer::Impl::decColorBufferRefCountNoDestroy(HandleType p_colorbuffer) {
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    auto c = m_colorbuffers.find(p_colorbuffer);
    if (c == m_colorbuffers.end()) {
        return;
    }

    if (--c->second.refcount == 0) {
        c->second.closedTs = gfxstream::base::getUnixTimeUs();
        m_colorBufferDelayedCloseList.push_back({c->second.closedTs, p_colorbuffer});
    }
}

void FrameBuffer::Impl::performDelayedColorBufferCloseLocked(bool forced) {
    // Let's wait just long enough to make sure it's not because of instant
    // timestamp change (end of previous second -> beginning of a next one),
    // but not for long - this is a workaround for race conditions, and they
    // are quick.
    static constexpr uint64_t kColorBufferClosingDelayUs = 1000000LL;

    const auto now = gfxstream::base::getUnixTimeUs();
    std::vector<ColorBufferPtr> toDestroy;
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        auto it = m_colorBufferDelayedCloseList.begin();
        for (; it != m_colorBufferDelayedCloseList.end() &&
               (forced || it->ts + kColorBufferClosingDelayUs <= now);
             ++it) {
            if (it->cbHandle == 0) {
                continue;
            }
            const auto cb = m_colorbuffers.find(it->cbHandle);
            if (cb == m_colorbuffers.end() || cb->second.refcount != 0 ||
                cb->second.closedTs != it->ts) {
                continue;
            }
            toDestroy.push_back(std::move(cb->second.cb));
            m_colorbuffers.erase(cb);
        }
        m_colorBufferDelayedCloseList.erase(m_colorBufferDelayedCloseList.begin(), it);
    }
}

void FrameBuffer::Impl::eraseDelayedCloseColorBufferLocked(HandleType cb, uint64_t ts) {
    // Find the first delayed buffer with a timestamp <= |ts|
    auto it = std::lower_bound(
                  m_colorBufferDelayedCloseList.begin(),
                  m_colorBufferDelayedCloseList.end(), ts,
                  [](const ColorBufferCloseInfo& ci, uint64_t ts) {
        return ci.ts < ts;
    });
    while (it != m_colorBufferDelayedCloseList.end() &&
           it->ts == ts) {
        // if this is the one we need - clear it out.
        if (it->cbHandle == cb) {
            it->cbHandle = 0;
            break;
        }
        ++it;
    }
}

void FrameBuffer::Impl::createGraphicsProcessResources(uint64_t puid) {
    bool inserted = false;
    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        inserted = m_guestProcessResources.try_emplace(puid, GuestProcessResources::create()).second;
    }
    if (!inserted) {
        GFXSTREAM_WARNING("Failed to create process resource for puid %" PRIu64 ".", puid);
    }
}

std::shared_ptr<ProcessResources> FrameBuffer::Impl::removeGraphicsProcessResources(uint64_t puid) {
    std::shared_ptr<ProcessResources> res;
    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        if (auto node = m_guestProcessResources.extract(puid)) {
            res = std::move(node.mapped());
        }
    }
    if (!res) {
        GFXSTREAM_WARNING("Failed to find process resource for puid %" PRIu64 ".", puid);
        return nullptr;
    }
    return res;
}

void FrameBuffer::Impl::signalGuestProcessDead(uint64_t puid) {
    std::shared_ptr<GuestProcessResources> processResources = removeGraphicsProcessResources(puid);
    if (processResources) {
        processResources->setGuestProcessDead(true);
    }

    enqueueAsyncCleanup([this, puid, processResources = std::move(processResources)]() mutable {
        this->cleanupGuestProcess(puid, std::move(processResources), /*attempt=*/0);
    });
}

void FrameBuffer::Impl::enqueueAsyncCleanup(std::function<void()> cleanup) {
    m_processCleanupThread.enqueueCleanup(std::move(cleanup));
}

bool FrameBuffer::Impl::waitForAllPendingCleanups(
    std::optional<std::chrono::milliseconds> timeout) {
    return m_processCleanupThread.waitForCleanup(timeout);
}

void FrameBuffer::Impl::cleanupGuestProcess(uint64_t puid,
                                            std::shared_ptr<GuestProcessResources> processResources,
                                            uint32_t attempt) {
    static constexpr auto kWaitSlice = std::chrono::seconds(2);
    static constexpr uint32_t kMaxRetries = 10;
    static constexpr uint64_t kPollIntervalUs = 10000;

    const GuestProcessResources* guestProcessResources = processResources.get();
    const auto hasRenderThreadForProcess = [puid, guestProcessResources]() {
        bool exists = false;
        RenderThreadInfo::forAllRenderThreadInfos(
            [puid, guestProcessResources, &exists](RenderThreadInfo* i) {
                if ((guestProcessResources && i->m_processResources)
                        ? (i->m_processResources.get() == guestProcessResources)
                        : (i->m_puid == puid)) {
                    exists = true;
                }
            });
        return exists;
    };

    const auto deadline = std::chrono::steady_clock::now() + kWaitSlice;
    bool renderThreadWithThisPuidExists = hasRenderThreadForProcess();
    while (renderThreadWithThisPuidExists && !m_shuttingDown &&
           std::chrono::steady_clock::now() < deadline) {
        gfxstream::base::sleepUs(kPollIntervalUs);
        renderThreadWithThisPuidExists = hasRenderThreadForProcess();
    }

    if (renderThreadWithThisPuidExists && !m_shuttingDown) {
        if (attempt < kMaxRetries) {
            GFXSTREAM_ERROR(
                "cleanupGuestProcess: RenderThread for puid %" PRIu64
                " still alive after attempt %u/%u; requeuing cleanup so other processes are not "
                "blocked.",
                puid, attempt + 1, kMaxRetries + 1);
            enqueueAsyncCleanup([this, puid, processResources = std::move(processResources),
                                 nextAttempt = attempt + 1]() mutable {
                this->cleanupGuestProcess(puid, std::move(processResources), nextAttempt);
            });
        } else {
            GFXSTREAM_ERROR(
                "cleanupGuestProcess: RenderThread for puid %" PRIu64
                " still alive after %u attempts; abandoning cleanup to prevent permanent worker "
                "wedge or use-after-free.",
                puid, kMaxRetries + 1);
        }
        return;
    }

    AutoLock mutex(m_lock);

    cleanupProcGLObjects_locked(puid);

    // Run other cleanup callbacks
    // Avoid deadlock by first storing a separate list of callbacks
    std::vector<std::function<void()>> callbacks;
    if (guestProcessResources) {
        callbacks = guestProcessResources->takeCleanupCallbacks();
    }

    mutex.unlock();

    for (auto& cb : callbacks) {
        cb();
    }
    if (m_emulationVk && puid <= UINT32_MAX) {
        vk::VkDecoderGlobalState::get()->cleanupContextExportedSemaphoreSyncs(
            static_cast<uint32_t>(puid));
    }
}

std::vector<HandleType> FrameBuffer::Impl::cleanupProcGLObjects_locked(uint64_t puid, bool forced)
    NO_THREAD_SAFETY_ANALYSIS {
    sweepColorBuffersLocked();
    std::vector<HandleType> colorBuffersToCleanup;
    {
        std::unique_ptr<RecursiveScopedContextBind> bind = nullptr;
#if GFXSTREAM_ENABLE_HOST_GLES
        if (m_emulationGl) {
            bind = std::make_unique<RecursiveScopedContextBind>(getPbufferSurfaceContextHelper());
        }
        // Clean up GLES window surfaces and contexts
        if (m_emulationGl) {
            auto colorBuffers = m_emulationGl->cleanupProcGLObjects(puid);
            bind.reset();
            for (auto cb : colorBuffers) {
                if (!m_guestManagedColorBufferLifetime.load(std::memory_order_acquire)) {
                    if (m_refCountPipeEnabled) {
                        if (decColorBufferRefCountLocked(cb)) {
                            colorBuffersToCleanup.push_back(cb);
                        }
                    } else {
                        if (closeColorBufferLocked(cb, forced)) {
                            colorBuffersToCleanup.push_back(cb);
                        }
                    }
                }
            }
        }
#endif

        // Clean up color buffers.
        // A color buffer needs to be closed as many times as it is opened by
        // the guest process, to give the correct reference count.
        // (Note that a color buffer can be shared across guest processes.)
        {
            if (!m_guestManagedColorBufferLifetime.load(std::memory_order_acquire)) {
                auto procIte = m_procOwnedColorBuffers.find(puid);
                if (procIte != m_procOwnedColorBuffers.end()) {
                    for (auto cb : procIte->second) {
                        if (closeColorBufferLocked(cb, forced)) {
                            colorBuffersToCleanup.push_back(cb);
                        }
                    }
                    m_procOwnedColorBuffers.erase(procIte);
                }
            }
        }
    }

    return colorBuffersToCleanup;
}

void FrameBuffer::Impl::markOpened(ReferenceCountedColorBuffer* cbRef) {
    cbRef->opened = true;
    eraseDelayedCloseColorBufferLocked(cbRef->cb->getHndl(), cbRef->closedTs);
    cbRef->closedTs = 0;
}

bool FrameBuffer::Impl::readBuffer(HandleType handle, uint64_t offset, uint64_t size, void* bytes) {
    AutoLock mutex(m_lock);

    BufferPtr buffer = findBuffer(handle);
    if (!buffer) {
        GFXSTREAM_ERROR("Failed to read buffer: buffer %d not found.", handle);
        return false;
    }

    return buffer->readToBytes(offset, size, bytes);
}

bool FrameBuffer::Impl::readColorBuffer(HandleType p_colorbuffer, int x, int y, int width,
                                        int height, GfxstreamFormat pixelsFormat, void* outPixels,
                                        uint64_t outPixelsSize) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_DEFAULT_CATEGORY, "FrameBuffer::Impl::readColorBuffer()",
                          "ColorBuffer", p_colorbuffer);

    AutoLock mutex(m_lock);

    IColorBufferRef colorBuffer = findColorBuffer(p_colorbuffer);
    if (!colorBuffer) {
        // bad colorbuffer handle
        return false;
    }

    return colorBuffer->readToBytes(x, y, width, height, pixelsFormat, outPixels, outPixelsSize);
}

void FrameBuffer::Impl::readColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                                  int height, GLenum pixelsFormat,
                                                  GLenum pixelsType,
                                                  void* pixels, uint64_t pixelsSize) {

    auto formatOpt = GetGfxstreamFormat(m_features, pixelsFormat, pixelsType);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Unsupported pixel-format:%d pixel-type:%d",
                        pixelsFormat, pixelsType);
        return;
    }
    auto format = *formatOpt;
    readColorBuffer(colorbuffer, x, y, width, height, format, pixels, pixelsSize);
}

bool FrameBuffer::Impl::readColorBufferYUV(HandleType p_colorbuffer, int x, int y, int width,
                                           int height, void* outPixels, uint32_t outPixelsSize) {
    AutoLock mutex(m_lock);

    auto colorBuffer = findColorBuffer(p_colorbuffer);
    if (!colorBuffer) {
        // bad colorbuffer handle
        return false;
    }

    return colorBuffer->readYuvToBytes(x, y, width, height, outPixels, outPixelsSize);
}

bool FrameBuffer::Impl::updateBuffer(HandleType p_buffer, uint64_t offset, uint64_t size,
                                     void* bytes) {
    AutoLock mutex(m_lock);

    BufferPtr buffer = findBuffer(p_buffer);
    if (!buffer) {
        GFXSTREAM_ERROR("Failed to update buffer: buffer %d not found.", p_buffer);
        return false;
    }

    return buffer->updateFromBytes(offset, size, bytes);
}

bool FrameBuffer::Impl::updateColorBuffer(HandleType p_colorbuffer, int x, int y, int width,
                                          int height, GfxstreamFormat pixelsFormat, void* pixels,
                                          std::optional<size_t> pixelsSize) {
    GFXSTREAM_TRACE_EVENT(GFXSTREAM_TRACE_DEFAULT_CATEGORY,
                          "FrameBuffer::Impl::updateColorBuffer()", "ColorBuffer", p_colorbuffer);

    if (width == 0 || height == 0) {
        return false;
    }

    AutoLock mutex(m_lock);

    auto colorBuffer = findColorBuffer(p_colorbuffer);
    if (!colorBuffer) {
        // bad colorbuffer handle
        return false;
    }

    return pixelsSize.has_value()
               ? colorBuffer->updateFromBytes(x, y, width, height, pixelsFormat, pixels,
                                              *pixelsSize, nullptr)
               : colorBuffer->updateFromBytes(x, y, width, height, pixelsFormat, pixels);
}

bool FrameBuffer::Impl::updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                                    int height, GLenum pixelsFormat,
                                                    GLenum pixelsType, void* pixels,
                                                    std::optional<size_t> pixelsSize) {
    auto formatOpt = GetGfxstreamFormat(m_features, pixelsFormat, pixelsType);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Unsupported gl-format:%d gl-type:%d",
                        pixelsFormat, pixelsType);
        return false;
    }
    auto format = *formatOpt;
    return updateColorBuffer(colorbuffer, x, y, width, height, format, pixels, pixelsSize);
}

bool FrameBuffer::Impl::updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                 int height, GLenum internalFormat, FrameworkFormat frameworkFormat,
                                 void* pixels) {
    auto formatOpt = GetGfxstreamFormat(m_features, internalFormat, frameworkFormat);
    if (!formatOpt) {
        GFXSTREAM_ERROR("Unsupported gl-format:%d framework-format:%d",
                        internalFormat, frameworkFormat);
        return false;
    }
    auto format = *formatOpt;
    return updateColorBuffer(colorbuffer, x, y, width, height, format, pixels);
}

std::optional<uint32_t> FrameBuffer::Impl::resolveColorBufferDisplayId(
    HandleType colorBufferHandle) const {
    if (colorBufferHandle == 0) {
        return std::nullopt;
    }
    const auto& multiDisplay = get_gfxstream_multi_display_operations();
    uint32_t displayId = 0;
    if (multiDisplay.get_color_buffer_display != nullptr &&
        multiDisplay.get_color_buffer_display(colorBufferHandle, &displayId) == 0) {
        return displayId;
    }
    return std::nullopt;
}

bool FrameBuffer::Impl::shouldPostColorBufferToMainDisplay(
    std::optional<uint32_t> displayId) const {
    if (!displayId.has_value() || *displayId == 0) {
        return true;
    }
    const auto& multiDisplay = get_gfxstream_multi_display_operations();
    const bool isPixelFold = multiDisplay.is_pixel_fold != nullptr && multiDisplay.is_pixel_fold();
    return isPixelFold && *displayId == kExternalFoldableDisplayId;
}

bool FrameBuffer::Impl::post(HandleType p_colorbuffer, bool needLockAndBind) {
    PostResult res = postImplSync(p_colorbuffer, needLockAndBind);
    if (res.postedToMainDisplay) {
        setGuestPostedAFrame();
    }
    return res.asyncResult.Succeeded();
}

void FrameBuffer::Impl::postWithCallback(HandleType p_colorbuffer,
                                         Post::CompletionCallback callback, bool needLockAndBind) {
    PostResult res = postImpl(p_colorbuffer, callback, needLockAndBind);
    if (res.postedToMainDisplay) {
        setGuestPostedAFrame();
    }

    if (!res.asyncResult.CallbackScheduledOrFired()) {
        // Ensure the completion callback always fires when PostCmd::Post is not scheduled.
        std::shared_future<void> callbackRes = std::async(std::launch::deferred, [] {});
        callback(callbackRes);
    }
}

FrameBuffer::Impl::PostResult FrameBuffer::Impl::postImplSync(
    HandleType p_colorbuffer, bool needLockAndBind, bool repaint,
    std::optional<uint32_t> postedDisplayId) {
    std::promise<void> promise;
    std::future<void> completeFuture = promise.get_future();
    PostResult posted = postImpl(
        p_colorbuffer,
        [&](std::shared_future<void> waitForGpu) {
            waitForGpu.wait();
            promise.set_value();
        },
        needLockAndBind, repaint, postedDisplayId);
    if (posted.asyncResult.CallbackScheduledOrFired()) {
        completeFuture.wait();
    }

    return posted;
}

void FrameBuffer::Impl::recordLastPostedColorBufferLocked(HandleType colorBufferHandle,
                                                          std::optional<uint32_t> displayId) {
    m_lastPostedColorBuffer = colorBufferHandle;
    m_lastPostedDisplayId = displayId;
    if (displayId.has_value() && *displayId == kExternalFoldableDisplayId) {
        m_lastExternalFoldableColorBuffer = colorBufferHandle;
    } else {
        m_lastPrimaryColorBuffer = colorBufferHandle;
    }
}

FrameBuffer::Impl::PostResult FrameBuffer::Impl::postImpl(HandleType p_colorbuffer,
                                                          Post::CompletionCallback callback,
                                                          bool needLockAndBind, bool repaint,
                                                          std::optional<uint32_t> postedDisplayId) {
    return postImplWithLockMode(p_colorbuffer, std::move(callback), needLockAndBind,
                                needLockAndBind, repaint, postedDisplayId,
                                /*postToSubWin=*/true);
}

FrameBuffer::Impl::PostResult FrameBuffer::Impl::postImplWithLockMode(
    HandleType p_colorbuffer, Post::CompletionCallback callback, bool needLock, bool needBind,
    bool repaint, std::optional<uint32_t> postedDisplayId, bool postToSubWin) {
    ColorBufferPtr colorBuffer = nullptr;
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        auto c = m_colorbuffers.find(p_colorbuffer);
        if (c != m_colorbuffers.end()) {
            colorBuffer = c->second.cb;
            c->second.refcount++;
            markOpened(&c->second);
        }
    }
    if (!colorBuffer) {
        return {AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED, /*postedToMainDisplay=*/false};
    }

    // rcFBPost carries no display ID; consult MultiDisplay so secondary-display
    // CLIENT compositions (rcSetDisplayColorBuffer + rcFBPost) do not overwrite
    // display 0's m_lastPostedColorBuffer or main host window, while allowing
    // display 0 and Pixel Fold's outer display 6 to post.
    const std::optional<uint32_t> effectiveDisplayId =
        postedDisplayId.has_value() ? postedDisplayId : resolveColorBufferDisplayId(p_colorbuffer);
    if (!shouldPostColorBufferToMainDisplay(effectiveDisplayId)) {
        colorBuffer->touch();
        decColorBufferRefCountLocked(p_colorbuffer);
        return {AsyncResult::OK_AND_CALLBACK_NOT_SCHEDULED, /*postedToMainDisplay=*/false};
    }

    std::optional<AutoLock> lock;
    if (needLock) {
        lock.emplace(m_lock);
    }
    if (!repaint) {
#ifndef CONFIG_AEMU
        // Release any superseded deferred compose before binding the GL context so
        // decColorBufferRefCountLocked() acquires m_colorBufferMapLock before the
        // GL context mutex (matching createColorBuffer()'s canonical lock order).
        erasePendingHeadlessComposeLocked(effectiveDisplayId.value_or(0));
#endif
        recordLastPostedColorBufferLocked(p_colorbuffer, effectiveDisplayId);
    }
#if GFXSTREAM_ENABLE_HOST_GLES
    std::optional<RecursiveScopedContextBind> bind;
    if (needBind && m_emulationGl) {
        bind.emplace(getPbufferSurfaceContextHelper());
    }
#endif
    AsyncResult ret = AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;

    colorBuffer->touch();
    const bool shouldPostToSubWin = m_subWin && postToSubWin;
    if (shouldPostToSubWin) {
        Post postCmd;
        postCmd.cmd = PostCmd::Post;
        postCmd.cb = colorBuffer.get();
        postCmd.cbHandle = p_colorbuffer;
        postCmd.colorTransform = GetColorTransform(effectiveDisplayId.value_or(0));
        postCmd.completionCallback = std::make_unique<Post::CompletionCallback>(callback);
        sendPostWorkerCmd(std::move(postCmd));
        ret = AsyncResult::OK_AND_CALLBACK_SCHEDULED;
    } else {
        // If there is no sub-window (or this repost target only primes an
        // older display's post callback), don't display anything; the client
        // relies on m_onPost to get the pixels instead.
        ret = AsyncResult::OK_AND_CALLBACK_NOT_SCHEDULED;
    }

    //
    // output FPS and performance usage statistics
    //
    if (m_fpsStats) {
        long long currTime = gfxstream::base::getHighResTimeUs() / 1000;
        m_statsNumFrames++;
        if (currTime - m_statsStartTime >= 1000) {
            if (m_fpsStats) {
                float dt = (float)(currTime - m_statsStartTime) / 1000.0f;
                GFXSTREAM_INFO("FPS: %5.3f \n", (float)m_statsNumFrames / dt);
                m_statsNumFrames = 0;
            }
            m_statsStartTime = currTime;
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    bind.reset();
#endif

    //
    // Send framebuffer (without FPS overlay) to callback.
    // Note: The classic emulator (CONFIG_AEMU) presents via m_subWin (PostWorker)
    // and serves gRPC screenshots via getScreenshot(), leaving m_onPost empty
    // unless screen recording or legacy shared-memory forwarding is active.
    //
    if (!m_onPost.empty()) {
        dispatchPostCallbacks(p_colorbuffer, colorBuffer, repaint, effectiveDisplayId);
    }

    if (!shouldPostToSubWin) {
        decColorBufferRefCountLocked(p_colorbuffer);
    }

    return {ret, /*postedToMainDisplay=*/true};
}

bool FrameBuffer::Impl::isPreconfiguredDisplay0Size(uint32_t width, uint32_t height) const {
    for (const auto& [configId, config] : mDisplayConfigs) {
        if (config.w > 0 && config.h > 0 && static_cast<uint32_t>(config.w) == width &&
            static_cast<uint32_t>(config.h) == height) {
            return true;
        }
    }
    return false;
}

std::pair<uint32_t, uint32_t> FrameBuffer::Impl::largestDisplay0ModeSize(
    uint32_t currentWidth, uint32_t currentHeight) const {
    uint32_t largestWidth = currentWidth;
    uint32_t largestHeight = currentHeight;
    for (const auto& [configId, config] : mDisplayConfigs) {
        if (config.w <= 0 || config.h <= 0) {
            continue;
        }
        const auto cfgW = static_cast<uint32_t>(config.w);
        const auto cfgH = static_cast<uint32_t>(config.h);
        if (uint64_t{cfgW} * uint64_t{cfgH} > uint64_t{largestWidth} * uint64_t{largestHeight}) {
            largestWidth = cfgW;
            largestHeight = cfgH;
        }
    }
    return {largestWidth, largestHeight};
}

// Figures out which display a posted ColorBuffer belongs to.
//
// compose() always passes the display id explicitly, so this only has work to
// do for repost() (rotation, screen background changes, snapshot load), which
// re-posts m_lastPostedColorBuffer without saying which display it came from.
// On a non-foldable device every such repost belongs to display 0. On a
// foldable (is_pixel_fold) it may be the outer screen, which has to go to
// m_onPost[6] rather than m_onPost[0]:
//   1. Ask the display table which display currently shows this ColorBuffer.
//   2. Otherwise, fall back to matching the ColorBuffer size against the outer
//      display's callback, as long as it does not also match the inner one.
std::optional<uint32_t> FrameBuffer::Impl::resolvePostedDisplayId(
    HandleType postedColorBufferHandle, const ColorBufferPtr& postedColorBuffer,
    std::optional<uint32_t> postedDisplayId) const {
    if (postedDisplayId.has_value()) {
        return postedDisplayId;
    }
    const auto& multiDisplay = get_gfxstream_multi_display_operations();
    const bool isPixelFold = multiDisplay.is_pixel_fold != nullptr && multiDisplay.is_pixel_fold();
    if (!isPixelFold) {
        return std::nullopt;
    }

    uint32_t displayShowingColorBuffer = 0;
    if (multiDisplay.get_color_buffer_display != nullptr &&
        multiDisplay.get_color_buffer_display(postedColorBufferHandle,
                                              &displayShowingColorBuffer) == 0 &&
        displayShowingColorBuffer != 0) {
        return displayShowingColorBuffer;
    }

    const uint32_t postedWidth = postedColorBuffer->getWidth();
    const uint32_t postedHeight = postedColorBuffer->getHeight();
    auto outerCallback = m_onPost.find(kExternalFoldableDisplayId);
    const bool matchesOuterDisplay = outerCallback != m_onPost.end() &&
                                     postedWidth == outerCallback->second.width &&
                                     postedHeight == outerCallback->second.height;
    if (!matchesOuterDisplay) {
        return std::nullopt;
    }
    auto innerCallback = m_onPost.find(0);
    // Without a display 0 callback nothing can claim the frame as display 0's,
    // so a preconfigured display 0 mode size must not swallow an outer-display post.
    const bool matchesInnerDisplay =
        innerCallback != m_onPost.end() &&
        ((postedWidth == innerCallback->second.width &&
          postedHeight == innerCallback->second.height) ||
         isPreconfiguredDisplay0Size(postedWidth, postedHeight));
    // Same size on both screens is ambiguous; keep the display 0 default.
    return matchesInnerDisplay ? std::nullopt : std::optional<uint32_t>(kExternalFoldableDisplayId);
}

static bool readColorBufferVkForPost(uint32_t displayId, ColorBuffer* sourceColorBuffer,
                                     vk::ColorBufferVk* colorBufferVk,
                                     std::vector<uint8_t>& outPixels, bool readBgra) {
    const GfxstreamFormat format = sourceColorBuffer->getFormat();
    // VkEmulation::GetInternalFormatLocked promotes R8G8B8_UNORM to 4-bpp
    // VK_FORMAT_R8G8B8A8_UNORM, so readToBytes produces 4-bpp RGBA bytes for it.
    const bool isRgba4Bpp =
        (format == GfxstreamFormat::R8G8B8A8_UNORM || format == GfxstreamFormat::R8G8B8X8_UNORM ||
         format == GfxstreamFormat::R8G8B8_UNORM);
    const bool isBgra4Bpp = (format == GfxstreamFormat::B8G8R8A8_UNORM);
    if (!isRgba4Bpp && !isBgra4Bpp) {
        GFXSTREAM_ERROR(
            "Skipping onPost for display %u: unsupported Vulkan ColorBuffer:%u format %s",
            displayId, sourceColorBuffer->getHndl(), ToString(format).c_str());
        return false;
    }
    const uint32_t sourceWidth = sourceColorBuffer->getWidth();
    const uint32_t sourceHeight = sourceColorBuffer->getHeight();
    const uint64_t readBytes64 = uint64_t{4} * sourceWidth * sourceHeight;
    if (readBytes64 > outPixels.size()) {
        GFXSTREAM_ERROR(
            "Skipping onPost for display %u: ColorBuffer:%u readback buffer too small "
            "(%" PRIu64 " > %zu)",
            displayId, sourceColorBuffer->getHndl(), readBytes64, outPixels.size());
        return false;
    }
    const size_t readBytes = static_cast<size_t>(readBytes64);
    sourceColorBuffer->touch();
    if (!colorBufferVk->readToBytes(0, 0, sourceWidth, sourceHeight, outPixels.data(), readBytes)) {
        GFXSTREAM_ERROR("Failed Vulkan readback for display %u (ColorBuffer:%u %ux%u)", displayId,
                        sourceColorBuffer->getHndl(), sourceWidth, sourceHeight);
        return false;
    }
    if ((isRgba4Bpp && readBgra) || (isBgra4Bpp && !readBgra)) {
        uint8_t* pixels = outPixels.data();
        for (size_t i = 0; i < readBytes; i += 4) {
            std::swap(pixels[i], pixels[i + 2]);
        }
    }
    return true;
}

// Reads `sourceColorBuffer` back into the host-side pixel buffer of one post
// callback and invokes that callback once pixels are available.
//
// Each callback entry owns a fixed-size pixel buffer (and GL PBO ring when
// async readback is enabled) sized at setPostCallback() time. For display 0,
// that buffer and PBO ring are pre-allocated once to the largest mode in
// mDisplayConfigs so switching between preconfigured display 0 modes updates
// (width, height) and re-primes the PBO ring without reallocating buffers.
// Any unconfigured size is skipped rather than read out of bounds.
//
// Classic emulator note: recording display 0 while folded means outer-screen
// frames hit the size check and are skipped instead of corrupting m_onPost[0].
void FrameBuffer::Impl::deliverToPostCallback(uint32_t displayId, onPost& callbackEntry,
                                              const ColorBufferPtr& sourceColorBuffer,
                                              bool repaint) {
    const uint32_t sourceWidth = sourceColorBuffer->getWidth();
    const uint32_t sourceHeight = sourceColorBuffer->getHeight();
    if (sourceWidth != callbackEntry.width || sourceHeight != callbackEntry.height) {
        const size_t requiredBytes = 4ULL * sourceWidth * sourceHeight;
        if (displayId == 0 && isPreconfiguredDisplay0Size(sourceWidth, sourceHeight) &&
            requiredBytes <= callbackEntry.img.size()) {
            callbackEntry.width = sourceWidth;
            callbackEntry.height = sourceHeight;
            callbackEntry.imageChanged();
        } else {
            if (!callbackEntry.warnedSizeMismatch) {
                callbackEntry.warnedSizeMismatch = true;
                GFXSTREAM_WARNING(
                    "Skipping onPost for display %u: ColorBuffer %ux%u != callback %ux%u",
                    displayId, sourceWidth, sourceHeight, callbackEntry.width,
                    callbackEntry.height);
            }
            return;
        }
    }

    ensureReadbackWorker();
    if (!asyncReadbackSupported()) {
        if (m_readbackWorker) {
            m_readbackWorker->doNextReadbackSync(sourceColorBuffer.get(), callbackEntry.img.data(),
                                                 callbackEntry.readBgra);
        } else if (vk::ColorBufferVk* colorBufferVk = sourceColorBuffer->getColorBufferVk()) {
            if (!readColorBufferVkForPost(displayId, sourceColorBuffer.get(), colorBufferVk,
                                          callbackEntry.img, callbackEntry.readBgra)) {
                return;
            }
        } else {
            GFXSTREAM_ERROR("Skipping onPost for display %u: no GL or Vulkan readback backend",
                            displayId);
            return;
        }
        doPostCallback(callbackEntry.img.data(), displayId);
        return;
    }

    const bool readSynchronously = repaint || !callbackEntry.readbackPrimed;
    callbackEntry.readbackPrimed = true;
    const auto readbackResult =
        m_readbackWorker->doNextReadback(displayId, sourceColorBuffer.get(),
                                         callbackEntry.img.data(), readSynchronously,
                                         callbackEntry.readBgra);
    callbackEntry.hasUnflushedFrame = !readSynchronously;
    if (readbackResult == ReadbackWorker::DoNextReadbackResult::OK_READY_FOR_READ) {
        doPostCallback(callbackEntry.img.data(), displayId);
    }
}

// Delivers a newly posted ColorBuffer to the post callback(s) in m_onPost.
//
// m_onPost maps a display id to the callback an embedder registered for that
// display via setPostCallback(). This function decides which of those
// callbacks should see `postedColorBuffer`:
//
//   Case 1: the post targets a non-zero display (today only the outer foldable
//           screen, display 6). Only that display's callback is invoked.
//
//   Case 2: the post targets display 0 (the common case, including every post
//           on a non-foldable device). m_onPost[0] receives `postedColorBuffer`
//           directly. Any other registered callback (classic multi-display
//           recording of displays 1..5) receives whatever ColorBuffer its own
//           display currently shows, looked up through getDisplayColorBuffer().
//           On a foldable, display 6's callback is skipped in this case: the
//           outer screen only updates through Case 1.
void FrameBuffer::Impl::dispatchPostCallbacks(HandleType postedColorBufferHandle,
                                              const ColorBufferPtr& postedColorBuffer, bool repaint,
                                              std::optional<uint32_t> postedDisplayId) {
    const auto& multiDisplay = get_gfxstream_multi_display_operations();
    const bool isPixelFold = multiDisplay.is_pixel_fold != nullptr && multiDisplay.is_pixel_fold();
    postedDisplayId =
        resolvePostedDisplayId(postedColorBufferHandle, postedColorBuffer, postedDisplayId);

    // Case 1: a post for a specific non-zero display.
    if (postedDisplayId.has_value() && *postedDisplayId != 0) {
        auto targetCallback = m_onPost.find(*postedDisplayId);
        if (targetCallback != m_onPost.end()) {
            deliverToPostCallback(targetCallback->first, targetCallback->second, postedColorBuffer,
                                  repaint);
        }
        return;
    }

    // Case 2: a post for display 0.
    for (auto& [callbackDisplayId, callbackEntry] : m_onPost) {
        if (isPixelFold && callbackDisplayId == kExternalFoldableDisplayId) {
            continue;
        }
        ColorBufferPtr sourceColorBuffer;
        if (callbackDisplayId == 0) {
            sourceColorBuffer = postedColorBuffer;
        } else {
            uint32_t displayColorBufferHandle = 0;
            if (getDisplayColorBuffer(callbackDisplayId, &displayColorBufferHandle) < 0) {
                GFXSTREAM_ERROR("Failed to get color buffer for display %d, skip onPost",
                                callbackDisplayId);
                continue;
            }
            sourceColorBuffer =
                std::static_pointer_cast<ColorBuffer>(findColorBuffer(displayColorBufferHandle));
            if (!sourceColorBuffer) {
                GFXSTREAM_ERROR("Failed to find ColorBuffer %d, skip onPost",
                                displayColorBufferHandle);
                continue;
            }
        }
        deliverToPostCallback(callbackDisplayId, callbackEntry, sourceColorBuffer, repaint);
    }
}

void FrameBuffer::Impl::doPostCallback(void* pixels, uint32_t displayId) {
    auto iter = m_onPost.find(displayId);
    if (iter == m_onPost.end()) {
        GFXSTREAM_ERROR("Cannot find post callback function for display %d", displayId);
        return;
    }
    iter->second.delivered = true;
    iter->second.cb(iter->second.context, displayId, iter->second.width, iter->second.height, -1,
                    GL_RGBA, GL_UNSIGNED_BYTE, (unsigned char*)pixels);
}

void FrameBuffer::Impl::getPixels(void* pixels, uint32_t bytes, uint32_t displayId) {
    const auto& iter = m_onPost.find(displayId);
    if (iter == m_onPost.end()) {
        GFXSTREAM_ERROR("Display %d not configured for recording yet", displayId);
        return;
    }
    if (!m_readbackThreadStarted.load(std::memory_order_acquire)) {
        GFXSTREAM_ERROR("Cannot read pixels for display %u: GL readback thread is not started",
                        displayId);
        return;
    }
    std::future<void> completeFuture =
        m_readbackThread.enqueue({ReadbackCmd::GetPixels, displayId, pixels, bytes});
    completeFuture.wait();
}

// Delivers the last pipelined async readback for `displayId` to its post
// callback. Embedders call this on a timer when the guest stops posting, so
// the final frame does not get stuck in the PBO ring. It is a no-op when the
// display has no callback, nothing pending, or async readback is unavailable.
void FrameBuffer::Impl::flushReadPipeline(int displayId) {
    // Classic emulator callers (GpuFrameBridge::notify) release their own timer
    // lock before invoking flushReadPipeline, so acquiring m_lock here is safe
    // and serializes m_onPost access with setPostCallback() and postImpl().
    AutoLock lock(m_lock);
    auto callbackEntry = m_onPost.find(displayId);
    if (callbackEntry == m_onPost.end() || !callbackEntry->second.hasUnflushedFrame) {
        return;
    }
    if (!asyncReadbackSupported()) {
        return;
    }

    ensureReadbackWorker();
    if (!m_readbackWorker) {
        return;
    }

    const auto flushResult = m_readbackWorker->flushPipeline(displayId);
    // OK_NOT_READY_FOR_READ means a concurrent getPixels() holds the buffer;
    // keep the frame marked pending so the next flush retries it.
    if (flushResult != ReadbackWorker::FlushResult::OK_NOT_READY_FOR_READ) {
        callbackEntry->second.hasUnflushedFrame = false;
    }
    if (flushResult == ReadbackWorker::FlushResult::OK_READY_FOR_READ) {
        doPostCallback(nullptr, displayId);
    }
}

void FrameBuffer::Impl::ensureReadbackWorker() {
#if GFXSTREAM_ENABLE_HOST_GLES
    if (!m_readbackWorker && m_emulationGl) {
        m_readbackWorker = m_emulationGl->getReadbackWorker();
    }
#endif
}

static void sFrameBuffer_ReadPixelsCallback(void* pixels, uint32_t bytes, uint32_t displayId) {
    FrameBuffer::getFB()->getPixels(pixels, bytes, displayId);
}

static void sFrameBuffer_FlushReadPixelPipeline(int displayId) {
    FrameBuffer::getFB()->flushReadPipeline(displayId);
}

bool FrameBuffer::Impl::asyncReadbackSupported() {
#if GFXSTREAM_ENABLE_HOST_GLES
    return m_emulationGl && m_emulationGl->isAsyncReadbackSupported();
#else
    return false;
#endif
}

Renderer::ReadPixelsCallback FrameBuffer::Impl::getReadPixelsCallback() {
    return sFrameBuffer_ReadPixelsCallback;
}

Renderer::FlushReadPixelPipeline FrameBuffer::Impl::getFlushReadPixelPipeline() {
    return sFrameBuffer_FlushReadPixelPipeline;
}

bool FrameBuffer::Impl::repost(bool needLockAndBind) {
    GFXSTREAM_DEBUG("Reposting framebuffer.");
    if (!isFrameBufferInitialized()) {
        if (m_displayVk) {
            setGuestPostedAFrame();
            return true;
        }
        GFXSTREAM_DEBUG("No repost: no last posted color buffer");
        GFXSTREAM_DEBUG("No repost: initialization is not finished.");
        return false;
    }

    struct RepostTarget {
        HandleType handle;
        std::optional<uint32_t> displayId;
        bool postToSubWin;
    };
    std::vector<std::future<void>> pendingFutures;
    bool reposted = false;
    bool postedToMainDisplay = false;
    bool hadTarget = false;

    {
        std::optional<AutoLock> lock;
        if (needLockAndBind) {
            lock.emplace(m_lock);
        }

#ifndef CONFIG_AEMU
        // Flush deferred headless composes for displays that now have a host
        // consumer before selecting and posting targets. Enqueueing under
        // m_lock guarantees m_postThread executes an older deferred frame
        // before any newer guest compose that arrives once m_lock is dropped,
        // and never re-enters compose()'s deferral gate. Keep drained pinned
        // handles alive until postImplWithLockMode() returns so a guest-closed
        // target survives through delivery.
        std::vector<PendingHeadlessCompose> drainedPending;
        if (needLockAndBind) {
            flushPendingHeadlessComposesLocked(lock, /*onlyWithConsumer=*/true, &drainedPending);
        } else if (!m_pendingHeadlessCompose.empty()) {
            GFXSTREAM_WARNING(
                "repost(needLockAndBind=false) called with %zu deferred headless compose(s) "
                "pending; skipping flush because m_lock cannot be released by this caller",
                m_pendingHeadlessCompose.size());
        }
#endif

        const auto& multiDisplay = get_gfxstream_multi_display_operations();
        const bool isPixelFold =
            multiDisplay.is_pixel_fold != nullptr && multiDisplay.is_pixel_fold();
        const bool hasSubWin = m_subWin != (EGLNativeWindowType)0;

        std::vector<RepostTarget> targets;
        targets.reserve(2);

        if (!isPixelFold) {
            if (m_lastPostedColorBuffer != 0) {
                targets.push_back(
                    {m_lastPostedColorBuffer, m_lastPostedDisplayId, /*postToSubWin=*/true});
            }
        } else {
            const bool hasFoldableCallback =
                m_onPost.find(kExternalFoldableDisplayId) != m_onPost.end();
            const bool hasNonFoldableCallback =
                hasSubWin || m_onPost.empty() ||
                std::any_of(m_onPost.begin(), m_onPost.end(), [](const auto& entry) {
                    return entry.first != kExternalFoldableDisplayId;
                });
            const bool lastWasFoldable = m_lastPostedDisplayId.has_value() &&
                                         *m_lastPostedDisplayId == kExternalFoldableDisplayId;

            // Post any older foldable display whose callback has not yet received
            // its frame (or is the only attached display) first as callback-only,
            // and the most recently posted display last so callers observe recency
            // order without flashing the older display onto m_subWin.
            if (lastWasFoldable) {
                auto primaryIt = m_onPost.find(0);
                if (m_lastPrimaryColorBuffer != 0 &&
                    m_lastPrimaryColorBuffer != m_lastPostedColorBuffer &&
                    primaryIt != m_onPost.end() &&
                    (!primaryIt->second.delivered || (!hasSubWin && !hasFoldableCallback))) {
                    targets.push_back({m_lastPrimaryColorBuffer, 0u, /*postToSubWin=*/false});
                }
                if (m_lastPostedColorBuffer != 0 &&
                    (hasSubWin || m_onPost.empty() || hasFoldableCallback)) {
                    targets.push_back(
                        {m_lastPostedColorBuffer, m_lastPostedDisplayId, /*postToSubWin=*/true});
                }
            } else {
                auto foldableIt = m_onPost.find(kExternalFoldableDisplayId);
                if (m_lastExternalFoldableColorBuffer != 0 &&
                    m_lastExternalFoldableColorBuffer != m_lastPostedColorBuffer &&
                    foldableIt != m_onPost.end() &&
                    (!foldableIt->second.delivered || !hasNonFoldableCallback)) {
                    targets.push_back({m_lastExternalFoldableColorBuffer,
                                       kExternalFoldableDisplayId, /*postToSubWin=*/false});
                }
                if (m_lastPostedColorBuffer != 0 &&
                    (hasNonFoldableCallback || !m_lastPostedDisplayId.has_value())) {
                    targets.push_back(
                        {m_lastPostedColorBuffer, m_lastPostedDisplayId, /*postToSubWin=*/true});
                }
            }
        }

        hadTarget = !targets.empty();
        if (hadTarget) {
            GFXSTREAM_DEBUG("Has last posted colorbuffer and is initialized; post.");
        }
        for (const RepostTarget& target : targets) {
            auto promise = std::make_shared<std::promise<void>>();
            std::future<void> completeFuture = promise->get_future();
            PostResult res = postImplWithLockMode(
                target.handle,
                [promise](std::shared_future<void> waitForGpu) {
                    waitForGpu.wait();
                    promise->set_value();
                },
                /*needLock=*/false, /*needBind=*/needLockAndBind, /*repaint=*/true,
                target.displayId, target.postToSubWin);
            if (res.asyncResult.CallbackScheduledOrFired()) {
                pendingFutures.push_back(std::move(completeFuture));
            }
            if (res.postedToMainDisplay) {
                postedToMainDisplay = true;
            }
            reposted = reposted || res.asyncResult.Succeeded();
        }
#ifndef CONFIG_AEMU
        for (PendingHeadlessCompose& pending : drainedPending) {
            releasePendingComposeLocked(pending);
        }
#endif
    }

    for (std::future<void>& future : pendingFutures) {
        future.wait();
    }
    if (postedToMainDisplay) {
        setGuestPostedAFrame();
    }
    if (hadTarget) {
        return reposted;
    }
    if (m_displayVk) {
        setGuestPostedAFrame();
        return true;
    }
    GFXSTREAM_DEBUG("No repost: no last posted color buffer");
    return false;
}

template <class Collection>
static void saveProcOwnedCollection(Stream* stream, const Collection& c) {
    // Exclude empty handle lists from saving as they add no value but only
    // increase the snapshot size; keep the format compatible with
    // gfxstream::saveCollection() though.
    const int count = std::count_if(
        c.begin(), c.end(),
        [](const typename Collection::value_type& pair) { return !pair.second.empty(); });
    stream->putBe32(count);
    for (const auto& pair : c) {
        if (pair.second.empty()) {
            continue;
        }
        stream->putBe64(pair.first);
        saveCollection(stream, pair.second, [](Stream* s, HandleType h) { s->putBe32(h); });
    }
}

template <class Collection>
static void loadProcOwnedCollection(Stream* stream, Collection* c) {
    loadCollection(stream, c, [](Stream* stream) -> typename Collection::value_type {
        const uint64_t processId = stream->getBe64();
        typename Collection::mapped_type handles;
        loadCollection(stream, &handles, [](Stream* s) { return s->getBe32(); });
        return {processId, std::move(handles)};
    });
}

int FrameBuffer::Impl::getScreenshot(unsigned int nChannels, unsigned int* width,
                                     unsigned int* height, uint8_t* pixels, size_t* cPixels,
                                     int displayId, int desiredWidth, int desiredHeight,
                                     int desiredRotation, Rect rect) {
#ifdef CONFIG_AEMU
   if (get_gfxstream_should_skip_draw()) {
        *width = 0;
        *height = 0;
        *cPixels = 0;
        return -1;
    }
#else
    return 0;
#endif

    AutoLock mutex(m_lock);
    uint32_t w, h, cb;
    if (!get_gfxstream_multi_display_operations().get_display_info(displayId, nullptr, nullptr, &w,
                                                                   &h, nullptr, nullptr, nullptr)) {
        GFXSTREAM_ERROR("Screenshot of invalid display %d", displayId);
        *width = 0;
        *height = 0;
        *cPixels = 0;
        return -1;
    }
    if (nChannels != 3 && nChannels != 4) {
        GFXSTREAM_ERROR("Screenshot only support 3(RGB) or 4(RGBA) channels");
        *width = 0;
        *height = 0;
        *cPixels = 0;
        return -1;
    }
    get_gfxstream_multi_display_operations().get_display_color_buffer(displayId, &cb);
    if (displayId == 0) {
        cb = m_lastPostedColorBuffer;
    }
    IColorBufferRef colorBuffer = findColorBuffer(cb);
    if (!colorBuffer) {
        *width = 0;
        *height = 0;
        *cPixels = 0;
        return -1;
    }

    // Find screen resolution based on desired resolution and display layout
    std::optional<Compositor::DisplayLayout> displayLayout = m_compositor->getDisplayLayout();
    int screenWidth = (desiredWidth != 0)
                          ? desiredWidth
                          : (displayLayout.has_value() ? displayLayout->screenWidth : w);
    int screenHeight = (desiredHeight != 0)
                           ? desiredHeight
                           : (displayLayout.has_value() ? displayLayout->screenHeight : h);

    bool useSnipping = (rect.size.w != 0 && rect.size.h != 0);
    if (useSnipping) {
        if (desiredWidth == 0 || desiredHeight == 0) {
            GFXSTREAM_ERROR(
                "Must provide non-zero desiredWidth and desireRectanlge "
                "when using rectangle snipping");
            *width = 0;
            *height = 0;
            *cPixels = 0;
            return -1;
        }
        if ((rect.pos.x < 0 || rect.pos.y < 0) ||
            (desiredWidth < rect.pos.x + rect.size.w || desiredHeight < rect.pos.y + rect.size.h)) {
            return -1;
        }
    }

    if (useSnipping) {
        *width = rect.size.w;
        *height = rect.size.h;
    } else {
        *width = screenWidth;
        *height = screenHeight;
    }

    // Clamp to something the GL/Vk backends can actually allocate, and
    // compute the byte count in 64-bit so a hostile desiredWidth/Height
    // (poisoned via rcSetDisplayPose + unauthenticated gRPC) cannot wrap
    // `needed` and bypass the size check below.
    constexpr unsigned int kMaxScreenshotDim = 1 << 16;
    if (*width  <= 0 || *width  > kMaxScreenshotDim ||
        *height <= 0 || *height > kMaxScreenshotDim) {
        *cPixels = 0;
        return -1;
    }

    const uint64_t needed64 =
        useSnipping ? (uint64_t)nChannels * rect.size.w * rect.size.h
                    : (uint64_t)nChannels * (*width) * (*height);

    if (needed64 > SIZE_MAX || *cPixels < (size_t)needed64) {
        *cPixels = needed64;
        return Renderer::GET_SCREENSHOT_RESULT_PIXELS_SIZE;
    }
    *cPixels = needed64;
    if (desiredRotation == GFXSTREAM_ROTATION_90 || desiredRotation == GFXSTREAM_ROTATION_270) {
        std::swap(*width, *height);
        std::swap(screenWidth, screenHeight);
        std::swap(rect.size.w, rect.size.h);
    }
    // Transform the x, y coordinates given the rotation.
    // Assume (0, 0) represents the top left corner of the screen.
    if (useSnipping) {
        int x = 0, y = 0;
        switch (desiredRotation) {
            case GFXSTREAM_ROTATION_0:
                x = rect.pos.x;
                y = rect.pos.y;
                break;
            case GFXSTREAM_ROTATION_90:
                x = rect.pos.y;
                y = rect.pos.x;
                break;
            case GFXSTREAM_ROTATION_180:
                x = screenWidth - rect.pos.x - rect.size.w;
                y = rect.pos.y;
                break;
            case GFXSTREAM_ROTATION_270:
                x = rect.pos.y;
                y = screenHeight - rect.pos.x - rect.size.h;
                break;
        }
        rect.pos.x = x;
        rect.pos.y = y;
    }

    GfxstreamFormat format = nChannels == 3 ? GfxstreamFormat::R8G8B8_UNORM : GfxstreamFormat::R8G8B8A8_UNORM;
    Post scrCmd;
    scrCmd.cmd = PostCmd::Screenshot;
    scrCmd.screenshot.cb = colorBuffer.get();
    scrCmd.screenshot.screenwidth = screenWidth;
    scrCmd.screenshot.screenheight = screenHeight;
    scrCmd.screenshot.rotation = desiredRotation;
    scrCmd.screenshot.pixelsFormat = format;
    scrCmd.screenshot.pixels = pixels;
    scrCmd.screenshot.rect = rect;
    scrCmd.colorTransform = GetColorTransformForColorBuffer(cb);

    std::future<void> completeFuture = sendPostWorkerCmd(std::move(scrCmd));

    mutex.unlock();
    completeFuture.wait();
    return 0;
}

int FrameBuffer::Impl::getColorBufferScreenshot(
    IColorBuffer* cb, int targetWidth, int targetHeight, int skinRotation,
    GfxstreamFormat pixelsFormat, void* outPixels, const Rect& rect,
    const std::optional<std::array<float, 16>>& colorTransform) {
    uint8_t* outPixelsRGBA = reinterpret_cast<uint8_t*>(outPixels);
    const int numChannels = (pixelsFormat == GfxstreamFormat::R8G8B8_UNORM) ? 3 : 4;

    // Adjust display rendering if a layout is given
    Rect scaledDisplayRect = {};
    if (m_compositor->getScaledDisplayRect(scaledDisplayRect, targetWidth, targetHeight)) {
        // Read the color buffer into a temporary storage
        std::vector<uint8_t> tempBuffer;
        if (scaledDisplayRect.size.w > 0 && scaledDisplayRect.size.h > 0) {
            tempBuffer.resize(scaledDisplayRect.size.w * scaledDisplayRect.size.h * numChannels);
            cb->readToBytesScaled(scaledDisplayRect.size.w, scaledDisplayRect.size.h, skinRotation,
                                  rect, pixelsFormat, tempBuffer.data(), colorTransform);
        }

        // Copy color buffer into solid black background, based on display layout parameters
        // TODO(b/485981055): optimize this
        for (int y = 0; y < targetHeight; y++) {
            for (int x = 0; x < targetWidth; x++) {
                const int outPixelIndex = y * targetWidth + x;
                const int cbX = (x - scaledDisplayRect.pos.x);
                const int cbY = (y - scaledDisplayRect.pos.y);

                // Check if the pixel is inside the display area
                const bool sampleCB = cbX >= 0 && cbX < scaledDisplayRect.size.w && cbY >= 0 &&
                                      cbY < scaledDisplayRect.size.h;
                const int cbPixelIndex = cbY * scaledDisplayRect.size.w + cbX;
                for (int c = 0; c < numChannels; c++) {
                    if (sampleCB) {
                        outPixelsRGBA[outPixelIndex * numChannels + c] =
                            tempBuffer[cbPixelIndex * numChannels + c];
                    } else {
                        // outside of the display area, put black with solid alpha
                        outPixelsRGBA[outPixelIndex * numChannels + c] = (c == 3) ? 255 : 0;
                    }
                }
            }
        }
    } else {
        // Optimized path, directly load the color buffer into the output pixels
        cb->readToBytesScaled(targetWidth, targetHeight, skinRotation, rect, pixelsFormat,
                              outPixels, colorTransform);
    }

    applyScreenshotBackground(targetWidth, targetHeight, numChannels, outPixelsRGBA);

    return 0;
}

void FrameBuffer::Impl::onLastColorBufferRef(uint32_t handle) {
    if (!mOutstandingColorBufferDestroys.trySend((HandleType)handle)) {
        GFXSTREAM_ERROR(
            "warning: too many outstanding "
            "color buffer destroys. leaking handle 0x%x",
            handle);
    }
}

bool FrameBuffer::Impl::decColorBufferRefCountLocked(HandleType p_colorbuffer) {
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    const auto& it = m_colorbuffers.find(p_colorbuffer);
    if (it != m_colorbuffers.end()) {
        it->second.refcount -= 1;
        if (it->second.refcount == 0) {
            m_colorbuffers.erase(p_colorbuffer);
            return true;
        }
    }
    return false;
}

void FrameBuffer::Impl::recordHeadlessComposeLocked(const void* buffer) {
    const auto* composeDevice = static_cast<const ComposeDevice*>(buffer);
    HandleType targetHandle = 0;
    std::optional<uint32_t> displayId;
    if (composeDevice->version == 1) {
        targetHandle = composeDevice->targetHandle;
        displayId = resolveColorBufferDisplayId(targetHandle);
    } else if (composeDevice->version == 2) {
        const auto* composeDeviceV2 = static_cast<const ComposeDevice_v2*>(buffer);
        targetHandle = composeDeviceV2->targetHandle;
        displayId = composeDeviceV2->displayId;
    }
    if (targetHandle == 0 || !shouldPostColorBufferToMainDisplay(displayId)) {
        return;
    }
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        if (m_colorbuffers.find(targetHandle) == m_colorbuffers.end()) {
            return;
        }
    }
    recordLastPostedColorBufferLocked(targetHandle, displayId);
}

void FrameBuffer::Impl::enqueueComposeCmdLocked(int composeVersion, uint32_t bufferSize,
                                                const void* buffer,
                                                Post::CompletionCallback callback) {
    Post composeCmd;
    composeCmd.cmd = PostCmd::Compose;
    composeCmd.composeVersion = composeVersion;
    composeCmd.composeBuffer.resize(bufferSize);
    memcpy(composeCmd.composeBuffer.data(), buffer, bufferSize);
    composeCmd.completionCallback = std::make_unique<Post::CompletionCallback>(std::move(callback));
    sendPostWorkerCmd(std::move(composeCmd));
}

#ifndef CONFIG_AEMU
namespace {

struct ParsedComposeHeader {
    uint32_t version = 0;
    HandleType targetHandle = 0;
    uint32_t numLayers = 0;
    const ComposeLayer* layers = nullptr;
    std::optional<uint32_t> displayId;
};

std::optional<ParsedComposeHeader> parseComposeHeader(uint32_t bufferSize, const void* buffer) {
    if (buffer == nullptr) {
        GFXSTREAM_ERROR("FrameBuffer::compose: null compose buffer (bufferSize=%u)", bufferSize);
        return std::nullopt;
    }
    if (bufferSize < sizeof(ComposeDevice)) {
        GFXSTREAM_ERROR(
            "FrameBuffer::compose: buffer too small for ComposeDevice header (%u < %zu bytes)",
            bufferSize, sizeof(ComposeDevice));
        return std::nullopt;
    }
    const auto* v1 = static_cast<const ComposeDevice*>(buffer);
    if (v1->version == 1) {
        const size_t maxLayers = (bufferSize - sizeof(ComposeDevice)) / sizeof(ComposeLayer);
        if (v1->numLayers > maxLayers) {
            GFXSTREAM_ERROR(
                "FrameBuffer::compose: truncated v1 packet (numLayers=%u exceeds max %zu for %u "
                "bytes)",
                v1->numLayers, maxLayers, bufferSize);
            return std::nullopt;
        }
        return ParsedComposeHeader{
            .version = 1,
            .targetHandle = v1->targetHandle,
            .numLayers = v1->numLayers,
            .layers = v1->layer,
            .displayId = std::nullopt,
        };
    }
    if (v1->version == 2) {
        if (bufferSize < sizeof(ComposeDevice_v2)) {
            GFXSTREAM_ERROR(
                "FrameBuffer::compose: buffer too small for ComposeDevice_v2 header (%u < %zu "
                "bytes)",
                bufferSize, sizeof(ComposeDevice_v2));
            return std::nullopt;
        }
        const auto* v2 = static_cast<const ComposeDevice_v2*>(buffer);
        const size_t maxLayers = (bufferSize - sizeof(ComposeDevice_v2)) / sizeof(ComposeLayer);
        if (v2->numLayers > maxLayers) {
            GFXSTREAM_ERROR(
                "FrameBuffer::compose: truncated v2 packet (numLayers=%u exceeds max %zu for %u "
                "bytes)",
                v2->numLayers, maxLayers, bufferSize);
            return std::nullopt;
        }
        return ParsedComposeHeader{
            .version = 2,
            .targetHandle = v2->targetHandle,
            .numLayers = v2->numLayers,
            .layers = v2->layer,
            .displayId = v2->displayId,
        };
    }
    GFXSTREAM_ERROR("yet to handle composition device version: %u", v1->version);
    return std::nullopt;
}

}  // namespace

bool FrameBuffer::Impl::hasHostConsumerForDisplayLocked(uint32_t displayId) const {
    if (m_subWin != (EGLNativeWindowType)0) {
        return true;
    }
    if (m_onPost.empty()) {
        return false;
    }
    const auto& multiDisplay = get_gfxstream_multi_display_operations();
    const bool isPixelFold = multiDisplay.is_pixel_fold != nullptr && multiDisplay.is_pixel_fold();
    if (isPixelFold && displayId == kExternalFoldableDisplayId) {
        return m_onPost.find(kExternalFoldableDisplayId) != m_onPost.end();
    }
    // Display 0 posts fan out to all non-foldable-outer callbacks in
    // dispatchPostCallbacks(), so any such callback consumes display 0.
    return std::any_of(m_onPost.begin(), m_onPost.end(), [isPixelFold](const auto& entry) {
        return !isPixelFold || entry.first != kExternalFoldableDisplayId;
    });
}

bool FrameBuffer::Impl::tryDeferHeadlessComposeLocked(uint32_t version, HandleType targetHandle,
                                                      uint32_t numLayers,
                                                      const ComposeLayer* layers,
                                                      uint32_t bufferSize, const void* buffer,
                                                      std::optional<uint32_t> resolvedDisplayId) {
    if (targetHandle == 0) {
        return false;
    }
    const uint32_t displayId = resolvedDisplayId.value_or(0);
    PendingHeadlessCompose pending;
    pending.composeVersion = static_cast<int>(version);
    pending.targetHandle = targetHandle;
    pending.pinnedHandles.reserve(static_cast<size_t>(numLayers) + 1);
    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        auto targetIt = m_colorbuffers.find(targetHandle);
        if (targetIt == m_colorbuffers.end()) {
            return false;
        }
        targetIt->second.refcount++;
        markOpened(&targetIt->second);
        pending.pinnedHandles.push_back(targetHandle);

        for (uint32_t i = 0; i < numLayers; ++i) {
            if (layers[i].composeMode == HWC2_COMPOSITION_SOLID_COLOR) {
                continue;
            }
            const HandleType cbHandle = layers[i].cbHandle;
            auto layerIt = m_colorbuffers.find(cbHandle);
            if (layerIt == m_colorbuffers.end()) {
                continue;
            }
            layerIt->second.refcount++;
            markOpened(&layerIt->second);
            pending.pinnedHandles.push_back(cbHandle);
        }
    }
    const auto* bytes = static_cast<const char*>(buffer);
    pending.composeBuffer.assign(bytes, bytes + bufferSize);

    // Pin the new frame's handles before releasing the previous deferred
    // frame's handles so shared buffers never transiently drop to refcount 0.
    erasePendingHeadlessComposeLocked(displayId);
    m_pendingHeadlessCompose.insert_or_assign(displayId, std::move(pending));
    recordLastPostedColorBufferLocked(targetHandle, resolvedDisplayId);
    return true;
}

void FrameBuffer::Impl::releasePendingComposeLocked(PendingHeadlessCompose& pending) {
    for (HandleType handle : pending.pinnedHandles) {
        decColorBufferRefCountLocked(handle);
    }
    pending.pinnedHandles.clear();
}

void FrameBuffer::Impl::erasePendingHeadlessComposeLocked(uint32_t displayId) {
    auto it = m_pendingHeadlessCompose.find(displayId);
    if (it == m_pendingHeadlessCompose.end()) {
        return;
    }
    PendingHeadlessCompose old = std::move(it->second);
    m_pendingHeadlessCompose.erase(it);
    releasePendingComposeLocked(old);
}

void FrameBuffer::Impl::clearAllPendingHeadlessComposesLocked() {
    std::map<uint32_t, PendingHeadlessCompose> old;
    old.swap(m_pendingHeadlessCompose);
    for (auto& [_, pending] : old) {
        releasePendingComposeLocked(pending);
    }
}

void FrameBuffer::Impl::drainAndEnqueuePendingHeadlessComposesLocked(
    bool onlyWithConsumer, std::vector<PendingHeadlessCompose>* drained,
    std::vector<std::future<void>>* futures) {
    for (auto it = m_pendingHeadlessCompose.begin(); it != m_pendingHeadlessCompose.end();) {
        if (onlyWithConsumer && !hasHostConsumerForDisplayLocked(it->first)) {
            ++it;
            continue;
        }
        auto promise = std::make_shared<std::promise<void>>();
        futures->push_back(promise->get_future());
        enqueueComposeCmdLocked(
            it->second.composeVersion, static_cast<uint32_t>(it->second.composeBuffer.size()),
            it->second.composeBuffer.data(), [promise](std::shared_future<void> waitForGpu) {
                waitForGpu.wait();
                promise->set_value();
            });
        drained->push_back(std::move(it->second));
        it = m_pendingHeadlessCompose.erase(it);
    }
}

void FrameBuffer::Impl::flushPendingHeadlessComposesLocked(
    std::optional<AutoLock>& lock, bool onlyWithConsumer,
    std::vector<PendingHeadlessCompose>* drained) {
    while (true) {
        std::vector<std::future<void>> composeFutures;
        drainAndEnqueuePendingHeadlessComposesLocked(onlyWithConsumer, drained, &composeFutures);
        if (composeFutures.empty()) {
            break;
        }
        lock.reset();
        for (std::future<void>& future : composeFutures) {
            future.wait();
        }
        lock.emplace(m_lock);
    }
}
#endif

bool FrameBuffer::Impl::compose(uint32_t bufferSize, void* buffer, bool needPost) {
#ifdef CONFIG_AEMU
    std::promise<void> promise;
    std::future<void> completeFuture = promise.get_future();
    auto composeRes =
        composeWithCallback(bufferSize, buffer, [&](std::shared_future<void> waitForGpu) {
            waitForGpu.wait();
            promise.set_value();
        });
    if (!composeRes.Succeeded()) {
        return false;
    }

    if (composeRes.CallbackScheduledOrFired()) {
        completeFuture.wait();
    }
#else
    const std::optional<ParsedComposeHeader> header = parseComposeHeader(bufferSize, buffer);
    if (!header.has_value()) {
        return false;
    }
    if (header->version == 2 && header->displayId.value_or(0) != 0) {
        setDisplayColorBuffer(header->displayId.value_or(0), header->targetHandle);
    }
    std::future<void> completeFuture;
    {
        AutoLock lock(m_lock);
        const std::optional<uint32_t> resolvedDisplayId =
            (header->version == 2) ? header->displayId
                                   : resolveColorBufferDisplayId(header->targetHandle);
        const bool isMainDisplay = shouldPostColorBufferToMainDisplay(resolvedDisplayId);
        const uint32_t mainDisplayId = resolvedDisplayId.value_or(0);

        // Defer headless main-display composition for post-callback embedders
        // (e.g. legacy goldfish-gpu on API <= 36 with -no-window) when no host
        // consumer is watching this display. Only the latest request per main
        // display is retained; it is flushed on repost(), setupSubWindow(),
        // setScreenBackground(), or onSave(). Secondary/virtual displays and
        // needPost=false calls are never deferred.
        if (needPost && m_usesPostCallback && isMainDisplay &&
            !hasHostConsumerForDisplayLocked(mainDisplayId)) {
            if (tryDeferHeadlessComposeLocked(header->version, header->targetHandle,
                                              header->numLayers, header->layers, bufferSize, buffer,
                                              resolvedDisplayId)) {
                return true;
            }
            // Unknown/zero targetHandle: fall through without overwriting any
            // valid pending deferred compose so existing behavior is preserved.
        } else if (isMainDisplay) {
            auto pendingIt = m_pendingHeadlessCompose.find(mainDisplayId);
            if (pendingIt != m_pendingHeadlessCompose.end()) {
                bool supersedes = (pendingIt->second.targetHandle == header->targetHandle);
                if (!supersedes && needPost && header->targetHandle != 0) {
                    AutoLock colorBufferMapLock(m_colorBufferMapLock);
                    supersedes =
                        (m_colorbuffers.find(header->targetHandle) != m_colorbuffers.end());
                }
                if (supersedes) {
                    erasePendingHeadlessComposeLocked(mainDisplayId);
                }
            }
        }
        auto promise = std::make_shared<std::promise<void>>();
        completeFuture = promise->get_future();
        enqueueComposeCmdLocked(static_cast<int>(header->version), bufferSize, buffer,
                                [promise](std::shared_future<void> waitForGpu) {
                                    waitForGpu.wait();
                                    promise->set_value();
                                });
    }
    completeFuture.wait();
#endif

    // Posting after compose is needed when the host presents composed frames
    // via a subwindow (m_subWin), a registered post callback (m_onPost, used by
    // the goldfish-gpu RenderLib consumer on API <= 36), or the classic AEMU
    // host (CONFIG_AEMU, where headless getScreenshot() also reads
    // m_lastPostedColorBuffer). The virtio-gpu / stream_renderer path has
    // neither a subwindow nor a post callback, keeping compose-only behaviour.
    bool shouldPost = false;
    if (needPost) {
#ifdef CONFIG_AEMU
        shouldPost = true;
#else
        AutoLock lock(m_lock);
        shouldPost = (m_subWin != (EGLNativeWindowType)0) || !m_onPost.empty();
        if (!shouldPost && m_usesPostCallback) {
            recordHeadlessComposeLocked(buffer);
        }
#endif
    }
    if (shouldPost) {
        ComposeDevice* composeDevice = (ComposeDevice*)buffer;

        switch (composeDevice->version) {
            case 1: {
                post(composeDevice->targetHandle, true);
                break;
            }
            case 2: {
                ComposeDevice_v2* composeDeviceV2 = (ComposeDevice_v2*)buffer;
                // Only primary display 0 and the outer foldable display 6 drive
                // host window/console posts. Classic emulator subwindow rendering
                // (m_subWin), m_lastPostedColorBuffer, and FrameReady events are
                // unchanged for both displays while avoiding non-main displays
                // overwriting the primary or foldable main window.
                if (shouldPostColorBufferToMainDisplay(composeDeviceV2->displayId)) {
                    PostResult res = postImplSync(composeDeviceV2->targetHandle, true,
                                                  /*repaint=*/false, composeDeviceV2->displayId);
                    if (res.postedToMainDisplay) {
                        setGuestPostedAFrame();
                    }
                }
                break;
            }
            default: {
                return false;
            }
        }
    }

    return true;
}

AsyncResult FrameBuffer::Impl::composeWithCallback(uint32_t bufferSize, void* buffer,
                                                   Post::CompletionCallback callback) {
    ComposeDevice* p = (ComposeDevice*)buffer;
    AutoLock mutex(m_lock);

    switch (p->version) {
        case 1: {
            enqueueComposeCmdLocked(1, bufferSize, buffer, std::move(callback));
            return AsyncResult::OK_AND_CALLBACK_SCHEDULED;
        }

        case 2: {
            // support for multi-display
            ComposeDevice_v2* p2 = (ComposeDevice_v2*)buffer;
            if (p2->displayId != 0) {
                mutex.unlock();
                setDisplayColorBuffer(p2->displayId, p2->targetHandle);
                mutex.lock();
            }
            enqueueComposeCmdLocked(2, bufferSize, buffer, std::move(callback));
            return AsyncResult::OK_AND_CALLBACK_SCHEDULED;
        }

        default:
            GFXSTREAM_ERROR("yet to handle composition device version: %d", p->version);
            return AsyncResult::FAIL_AND_CALLBACK_NOT_SCHEDULED;
    }
}

bool FrameBuffer::Impl::onSave(Stream* stream,
                               const ITextureSaverPtr& textureSaver) NO_THREAD_SAFETY_ANALYSIS {
#ifndef CONFIG_AEMU
    // Flush deferred headless composes before process cleanup and before saving
    // m_colorbuffers so target textures hold the latest frame and pinned
    // refcounts are dropped before serialization. Render threads are already
    // paused by RendererImpl::save().
    {
        std::vector<PendingHeadlessCompose> drained;
        std::vector<std::future<void>> composeFutures;
        {
            AutoLock lock(m_lock);
            drainAndEnqueuePendingHeadlessComposesLocked(
                /*onlyWithConsumer=*/false, &drained, &composeFutures);
        }
        for (std::future<void>& future : composeFutures) {
            future.wait();
        }
        if (!drained.empty()) {
            AutoLock lock(m_lock);
            for (PendingHeadlessCompose& pending : drained) {
                releasePendingComposeLocked(pending);
            }
        }
    }
#endif
    if (!drainPendingWorkBeforeSnapshot("onSave")) {
        return false;
    }

    AutoLock mutex(m_lock);
    // Flush pending RefCountPipe closes and expired delayed-close ColorBuffers before
    // preSave()/serialization so dead buffers and their EGLImages are neither written to the
    // snapshot nor resurrected on load. Only force-flush unexpired delayed closes when the guest
    // has no re-open grace period (RefCountPipe or NoDelayCloseColorBuffer), and keep the delay
    // when postOnlyOnMainThread() dispatches async UI-thread posts carrying raw IColorBuffer*.
    sweepColorBuffersLocked();
    const bool forceDelayedClose =
        (m_refCountPipeEnabled || m_noDelayCloseColorBufferEnabled) && !postOnlyOnMainThread();
    if (forceDelayedClose) {
        performDelayedColorBufferCloseLocked(true);
    }

    // Refuse snapshot save before mutating GL save stage (preSave) or writing
    // stream bytes if any non-snapshottable Vulkan app is still active (for both
    // VulkanSnapshots disabled on legacy and unsupported Vulkan apps on minigbm).
    if (auto* vkState = vk::VkDecoderGlobalState::tryGet()) {
        const auto unsupportedApps = vkState->getNonSnapshottableVulkanApps();
        if (!unsupportedApps.empty()) {
            GFXSTREAM_ERROR(
                "snapshot save: aborting because %zu non-snapshottable Vulkan app(s) are still "
                "running: %s. Close the listed Vulkan app(s) before retrying snapshot save.",
                unsupportedApps.size(),
                vk::formatNonSnapshottableVulkanApps(unsupportedApps).c_str());
            return false;
        }
    }

    GFXSTREAM_DEBUG("snapshot save: save framebuffer");
    stream->putBe32(kFramebufferSnapshotVersionNumber);

    std::unique_ptr<RecursiveScopedContextBind> bind;
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        // Some snapshot commands try using GL.
        bind = std::make_unique<RecursiveScopedContextBind>(getPbufferSurfaceContextHelper());
        if (!bind->isOk()) {
            GFXSTREAM_ERROR("Failed to make context current for saving snapshot.");
        }

        // eglPreSaveContext labels all guest context textures to be saved
        // (textures created by the host are not saved!)
        // eglSaveAllImages labels all EGLImages (both host and guest) to be saved
        // and save all labeled textures and EGLImages.
        m_emulationGl->preSave(stream, textureSaver);
    }
#endif

    // Don't save subWindow's x/y/w/h here - those are related to the current
    // emulator UI state, not guest state that we're saving.
    stream->putBe32(m_framebufferWidth);
    stream->putBe32(m_framebufferHeight);
    stream->putFloat(m_dpr);
    stream->putBe32(mDisplayActiveConfigId);
    GFXSTREAM_DEBUG("snapshot save: saving %zu display configs", mDisplayConfigs.size());
    saveCollection(stream, mDisplayConfigs,
                   [](Stream* s, const std::map<int, DisplayConfig>::value_type& pair) {
                       s->putBe32(pair.first);
                       s->putBe32(pair.second.w);
                       s->putBe32(pair.second.h);
                       s->putBe32(pair.second.dpiX);
                       s->putBe32(pair.second.dpiY);
                   });

    // Save display ids created through createDisplay
    std::vector<uint32_t> displayIds;
    int32_t currentId = -1;
    uint32_t nextId;
    while (get_gfxstream_multi_display_operations().get_next_display_info(
        currentId, &nextId, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        displayIds.push_back(nextId);
        currentId = nextId;
    }

    GFXSTREAM_DEBUG("snapshot save: saving %zu displays", displayIds.size());
    stream->putBe32(displayIds.size());
    for (uint32_t id : displayIds) {
        stream->putBe32(id);
    }

    stream->putBe32(m_useSubWindow);
    stream->putBe32(/*Obsolete m_eglContextInitialized =*/1);

    stream->putBe32(m_fpsStats);
    stream->putBe32(m_statsNumFrames);
    stream->putBe64(m_statsStartTime);

    // Save all contexts.
    // Note: some of the contexts might not be restored yet. In such situation
    // we skip reading from GPU (for non-texture objects) or force a restore in
    // previous eglPreSaveContext and eglSaveAllImages calls (for texture
    // objects).
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->saveContexts(stream);
    }
#endif

    // We don't need to save |m_colorBufferCloseTsMap| here - there's enough
    // information to reconstruct it when loading.
    uint64_t now = gfxstream::base::getUnixTimeUs();
    bind.reset();

    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        const size_t colorBufferCount = m_colorbuffers.size();
        if (colorBufferCount > kNumMaxColorBuffers) {
            GFXSTREAM_ERROR("snapshot save: too many color buffers: %zu", colorBufferCount);
            return false;
        }
        GFXSTREAM_DEBUG("snapshot save: save %zu color buffers", colorBufferCount);
        stream->putByte(m_guestManagedColorBufferLifetime.load(std::memory_order_acquire));
        bool colorBuffersSaved =
            trySaveCollection(stream, m_colorbuffers, kNumMaxColorBuffers,
                              [now](Stream* s, const auto& pair) {
                                  if (!pair.second.cb->onSave(s)) {
                                      return false;
                                  }
                                  s->putBe32(pair.second.refcount);
                                  s->putByte(pair.second.opened);
                                  s->putBe32(std::max<uint64_t>(0, now - pair.second.closedTs));
                                  return true;
                              });

        if (!colorBuffersSaved) {
            GFXSTREAM_ERROR("snapshot save: could not save %zu color buffers", colorBufferCount);
            return false;
        }
    }
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        bind = std::make_unique<RecursiveScopedContextBind>(getPbufferSurfaceContextHelper());
        if (!bind->isOk()) {
            GFXSTREAM_ERROR("Failed to make context current for saving snapshot.");
        }
    }
#endif
    stream->putBe32(m_lastPostedColorBuffer);
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->saveWindowSurfaces(stream);
    }
#endif

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->saveProcOwnedWindowSurfaces(stream);
    }
#endif
    saveProcOwnedCollection(stream, m_procOwnedColorBuffers);
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->saveProcOwnedImages(stream);
        m_emulationGl->saveProcOwnedContexts(stream);
    }
#endif

    // save process owned resources
    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        size_t procResourceCount = m_guestProcessResources.size();
        if (procResourceCount > kNumMaxProcessResources) {
            GFXSTREAM_ERROR("snapshot save: too many process owned resources: %zu",
                            procResourceCount);
            return false;
        }
        GFXSTREAM_DEBUG("snapshot save: save %zu process owned resources", procResourceCount);
        stream->putBe64(procResourceCount);
        for (const auto& element : m_guestProcessResources) {
            stream->putBe64(element.first);
            stream->putBe32(element.second->getSequenceNumberPtr()->load());
        }
    }

    // Save Vulkan state
    if (m_features.VulkanSnapshots.enabled() && vk::VkDecoderGlobalState::get()) {
        GFXSTREAM_DEBUG("snapshot save: save decoder global state");
        bool res = vk::VkDecoderGlobalState::get()->save(stream);
        if (!res) {
            return false;
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->postSave(stream);
        EmulatedEglFenceSync::onSave(stream);
    }
#endif

    // Finish with a magic number to be able to verify load later on.
    stream->putBe32(kFramebufferSnapshotMagicNumber);

    if (stream->hasErrors()) {
        GFXSTREAM_ERROR("snapshot save: stream has errors: %s", stream->getErrors().value_or("unknown error").c_str());
        return false;
    }

    return true;
}

bool FrameBuffer::Impl::onLoad(Stream* stream,
                               const ITextureLoaderPtr& textureLoader) NO_THREAD_SAFETY_ANALYSIS {
    if (!drainPendingWorkBeforeSnapshot("onLoad")) {
        return false;
    }
    AutoLock lock(m_lock);

    GFXSTREAM_DEBUG("snapshot load: load framebuffer");
    const uint32_t versionSaved = stream->getBe32();
    if (versionSaved != kFramebufferSnapshotVersionNumber) {
        // The global snapshot version should be updated when changing the version for the
        // framebuffer here in order to avoid this situation.
        GFXSTREAM_ERROR("Unsupported snapshot version: 0x%x (Version supported: 0x%x)",
                        versionSaved, kFramebufferSnapshotVersionNumber);
        return false;
    }

    // cleanups
    {
#ifndef CONFIG_AEMU
        clearAllPendingHeadlessComposesLocked();
#endif
        sweepColorBuffersLocked();

        bool cleanupComplete = false;
        bool hasCleanupCallbacks = false;
        {
            std::lock_guard<std::mutex> lockGuestProcessResources(m_guestProcessResourcesLock);
            for (const auto& [_, processResources] : m_guestProcessResources) {
                if (processResources->hasCleanupCallbacks()) {
                    hasCleanupCallbacks = true;
                    break;
                }
            }
        }
        bool hasUnqueuedColorBuffers = false;
        {
            AutoLock colorBufferMapLock(m_colorBufferMapLock);
            hasUnqueuedColorBuffers =
                m_colorbuffers.size() > m_colorBufferDelayedCloseList.size();
        }
        if (!hasCleanupCallbacks && m_procOwnedColorBuffers.empty() &&
#if GFXSTREAM_ENABLE_HOST_GLES
            (!m_emulationGl || !m_emulationGl->hasProcOwnedResources()) &&
#endif
            (
#if GFXSTREAM_ENABLE_HOST_GLES
                (m_emulationGl && m_emulationGl->hasContextsOrWindowSurfaces()) ||
#endif
                hasUnqueuedColorBuffers)) {
            // we are likely on a legacy system image, which does not have
            // process owned objects. We need to force cleanup everything.
            // Call clearContextsAndWindowSurfaces() outside m_colorBufferMapLock
            // so the helper context bind and mContextStructureLock do not nest
            // under the map lock.
#if GFXSTREAM_ENABLE_HOST_GLES
            if (m_emulationGl) {
                m_emulationGl->clearContextsAndWindowSurfaces();
            }
#endif
            {
                AutoLock colorBufferMapLock(m_colorBufferMapLock);
                m_colorbuffers.clear();
            }
            cleanupComplete = true;
        }
        if (!cleanupComplete) {
            std::vector<HandleType> colorBuffersToCleanup;

#if GFXSTREAM_ENABLE_HOST_GLES
            if (m_emulationGl) {
                auto glPuids = m_emulationGl->getGLPUIDs();
                for (uint64_t puid : glPuids) {
                    auto cleanupHandles = cleanupProcGLObjects_locked(puid, true);
                    colorBuffersToCleanup.insert(colorBuffersToCleanup.end(),
                                                 cleanupHandles.begin(), cleanupHandles.end());
                }
            }
#endif
            while (m_procOwnedColorBuffers.size()) {
                auto cleanupHandles =
                    cleanupProcGLObjects_locked(m_procOwnedColorBuffers.begin()->first, true);
                colorBuffersToCleanup.insert(colorBuffersToCleanup.end(), cleanupHandles.begin(),
                                             cleanupHandles.end());
            }

            std::vector<std::function<void()>> cleanupCallbacks;
            std::vector<std::shared_ptr<GuestProcessResources>> evictedProcessResources;
            std::unordered_set<const ProcessResources*> staleProcessResources;
            {
                std::lock_guard<std::mutex> lockGuestProcessResources(m_guestProcessResourcesLock);
                evictedProcessResources.reserve(m_guestProcessResources.size());
                staleProcessResources.reserve(m_guestProcessResources.size());
                for (auto& [_, processResources] : m_guestProcessResources) {
                    auto procCallbacks = processResources->takeCleanupCallbacks();
                    cleanupCallbacks.insert(cleanupCallbacks.end(),
                                            std::make_move_iterator(procCallbacks.begin()),
                                            std::make_move_iterator(procCallbacks.end()));
                    staleProcessResources.insert(processResources.get());
                    evictedProcessResources.push_back(std::move(processResources));
                }
                m_guestProcessResources.clear();
            }

            performDelayedColorBufferCloseLocked(true);

            lock.unlock();

            // Clear stale pre-load ProcessResources on threads that ran onLoad() before
            // FrameBuffer::onLoad(). Keep evictedProcessResources alive across the sweep to
            // avoid address reuse, then release them before running cleanup callbacks.
            RenderThreadInfo::refreshProcessResourcesAfterLoad(staleProcessResources, {});
            evictedProcessResources.clear();

            for (auto& cb : cleanupCallbacks) {
                cb();
            }

            lock.lock();
            cleanupComplete = true;
        }
#if GFXSTREAM_ENABLE_HOST_GLES
        if (m_emulationGl) {
            const auto stale = m_emulationGl->getGlResourceCounts();
            if (!stale.empty()) {
                GFXSTREAM_WARNING(
                    "FrameBuffer::onLoad: clearing stale GL state left after per-process teardown "
                    "(contexts=%zu, windows=%zu, images=%zu, procOwnedContexts=%zu, "
                    "procOwnedWindows=%zu, procOwnedImages=%zu)",
                    stale.contexts, stale.windows, stale.images, stale.procOwnedContexts,
                    stale.procOwnedWindows, stale.procOwnedImages);
                m_emulationGl->clearContextsAndWindowSurfaces();
            }
        }
#endif
        {
            AutoLock colorBufferMapLock(m_colorBufferMapLock);
            if (!m_colorbuffers.empty()) {
                GFXSTREAM_ERROR("warning: on load, stale colorbuffers: %zu", m_colorbuffers.size());
                m_colorbuffers.clear();
            }
            m_colorBufferDelayedCloseList.clear();
        }
#if GFXSTREAM_ENABLE_HOST_GLES
        if (m_emulationGl) {
            RecursiveScopedContextBind bind(getPbufferSurfaceContextHelper());
            if (!bind.isOk()) {
                GFXSTREAM_ERROR("Failed to make context current for loading snapshot.");
            }
            m_emulationGl->loadAllImages(stream, textureLoader);
        }
#endif
    }
    // See comment about subwindow position in onSave().
    m_framebufferWidth = stream->getBe32();
    m_framebufferHeight = stream->getBe32();
    m_dpr = stream->getFloat();
    mDisplayActiveConfigId = stream->getBe32();
    loadCollection(stream, &mDisplayConfigs,
                   [](Stream* s) -> std::map<int, DisplayConfig>::value_type {
                       int idx = static_cast<int>(s->getBe32());
                       int w = static_cast<int>(s->getBe32());
                       int h = static_cast<int>(s->getBe32());
                       int dpiX = static_cast<int>(s->getBe32());
                       int dpiY = static_cast<int>(s->getBe32());
                       return {idx, {w, h, dpiX, dpiY}};
                   });
    GFXSTREAM_DEBUG("snapshot load: loaded %zu display configs", mDisplayConfigs.size());

    uint32_t numDisplays = stream->getBe32();
    for (uint32_t i = 0; i < numDisplays; ++i) {
        uint32_t displayId = stream->getBe32();
        get_gfxstream_multi_display_operations().create_display(&displayId);
    }
    GFXSTREAM_DEBUG("snapshot load: loaded %u displays", numDisplays);

    // TODO: resize the window
    //
    m_useSubWindow = stream->getBe32();
    /*Obsolete m_eglContextInitialized =*/stream->getBe32();

    m_fpsStats = stream->getBe32();
    m_statsNumFrames = stream->getBe32();
    m_statsStartTime = stream->getBe64();

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        if (!m_emulationGl->loadContexts(stream)) {
            GFXSTREAM_ERROR("Failed to load GL contexts.");
            return false;
        }
    }
#endif

    auto now = gfxstream::base::getUnixTimeUs();
    {
        GFXSTREAM_DEBUG("snapshot load: load color buffers");
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        m_guestManagedColorBufferLifetime.store(stream->getByte() != 0, std::memory_order_release);
        bool colorBuffersLoaded = tryLoadCollection(
            stream, &m_colorbuffers, kNumMaxColorBuffers,
            [this, now](Stream* stream)
                -> std::optional<std::pair<HandleType, ReferenceCountedColorBuffer>> {
                ColorBufferPtr cb =
                    ColorBuffer::onLoad(m_emulationGl.get(), m_emulationVk.get(), stream);
                if (!cb) {
                    GFXSTREAM_ERROR("Cannot load color buffer for the snapshot!");
                    return std::nullopt;
                }
                const HandleType handle = cb->getHndl();
                const unsigned refCount = stream->getBe32();
                const bool opened = stream->getByte();
                const uint64_t closedTs = now - stream->getBe32();
                if (refCount == 0) {
                    m_colorBufferDelayedCloseList.push_back({closedTs, handle});
                }
                return std::make_optional(std::make_pair(
                    handle,
                    ReferenceCountedColorBuffer{std::move(cb), refCount, opened, closedTs}));
            });

        if (!colorBuffersLoaded) {
            GFXSTREAM_ERROR("snapshot load: could not load color buffers");
            return false;
        }
        GFXSTREAM_DEBUG("snapshot load: %zu color buffers loaded", m_colorbuffers.size());
    }
    m_lastPostedColorBuffer = static_cast<HandleType>(stream->getBe32());
    m_lastPostedDisplayId = std::nullopt;
    m_lastPrimaryColorBuffer = 0;
    m_lastExternalFoldableColorBuffer = 0;
    GFXSTREAM_DEBUG("Got lasted posted color buffer from snapshot");

    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
#if GFXSTREAM_ENABLE_HOST_GLES
        if (m_emulationGl) {
            if (!m_emulationGl->loadWindowSurfaces(stream,
                                                   [this](uint32_t handle) -> IColorBufferRef {
                                                       auto it = m_colorbuffers.find(handle);
                                                       if (it == m_colorbuffers.end())
                                                           return nullptr;
                                                       return it->second.cb;
                                                   })) {
                GFXSTREAM_ERROR("Failed to load GL window surfaces.");
                return false;
            }
        }
#endif
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->loadProcOwnedWindowSurfaces(stream);
    }
#endif
    loadProcOwnedCollection(stream, &m_procOwnedColorBuffers);
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->loadProcOwnedImages(stream);
        m_emulationGl->loadProcOwnedContexts(stream);
    }
#endif

    // load process owned resources
    {
        uint64_t resourceCount = stream->getBe64();
        if (resourceCount > kNumMaxProcessResources) {
            GFXSTREAM_ERROR("%s:%d - too many process resources in snapshot: %" PRIu64, __func__,
                            __LINE__, resourceCount);
            return false;
        }
        for (uint64_t i = 0; i < resourceCount; i++) {
            uint64_t puid = stream->getBe64();
            uint32_t sequenceNumber = stream->getBe32();
            std::unique_ptr<GuestProcessResources> processResources = GuestProcessResources::create();
            processResources->getSequenceNumberPtr()->store(sequenceNumber);
            {
                std::lock_guard<std::mutex> lockGuestProcessResources(m_guestProcessResourcesLock);
                m_guestProcessResources.emplace(puid, std::move(processResources));
            }
        }
        GFXSTREAM_DEBUG("snapshot load: loaded %zu process resources", resourceCount);
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        m_emulationGl->postLoad(stream);
    }

    registerTriggerWait();
#endif

    {
        AutoLock colorBufferMapLock(m_colorBufferMapLock);
        std::unique_ptr<RecursiveScopedContextBind> bind;
#if GFXSTREAM_ENABLE_HOST_GLES
        if (m_emulationGl) {
            // Some snapshot commands try using GL.
            bind = std::make_unique<RecursiveScopedContextBind>(getPbufferSurfaceContextHelper());
            if (!bind->isOk()) {
                GFXSTREAM_ERROR("Failed to make context current for loading snapshot.");
            }
        }
#endif

        for (auto& it : m_colorbuffers) {
            if (it.second.cb) {
                it.second.cb->touch();
            }
        }
    }

    // Restore Vulkan state
    if (m_features.VulkanSnapshots.enabled() && vk::VkDecoderGlobalState::get()) {
        GFXSTREAM_DEBUG("snapshot load: load decoder global state");
        lock.unlock();
        GfxApiLogger gfxLogger;
        const bool vkLoaded = vk::VkDecoderGlobalState::get()->load(stream, gfxLogger);
        lock.lock();
        if (!vkLoaded) {
            // The stream position is undefined after a failed load, so any further reads
            // (including the trailing magic number check) would be meaningless.
            GFXSTREAM_ERROR("%s:%d - failed to load Vulkan decoder global state.", __func__,
                            __LINE__);
            return false;
        }
    }

    repost(false);

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_emulationGl) {
        EmulatedEglFenceSync::onLoad(stream);
    }
#endif

    // Check if the stream is read correctly by checking a magic number at the end of the stream.
    uint32_t magicNumberLoaded = stream->getBe32();
    if (magicNumberLoaded != kFramebufferSnapshotMagicNumber) {
        GFXSTREAM_ERROR("%s:%d - framebuffer snapshot magic number mismatch: 0x%x", __func__,
                        __LINE__, magicNumberLoaded);
        return false;
    }

    if (stream->hasErrors()) {
        GFXSTREAM_ERROR("%s:%d - stream has errors: %s", __func__, __LINE__, stream->getErrors().value_or("unknown error").c_str());
        return false;
    }

    std::unordered_map<uint64_t, std::shared_ptr<const ProcessResources>> restoredProcessResources;
    {
        std::lock_guard<std::mutex> lockGuestProcessResources(m_guestProcessResourcesLock);
        restoredProcessResources.reserve(m_guestProcessResources.size());
        for (const auto& [puid, processResources] : m_guestProcessResources) {
            restoredProcessResources.emplace(puid, processResources);
        }
    }

    // Re-attach restored ProcessResources outside m_lock and m_guestProcessResourcesLock so
    // RenderThreadInfo registry and VkDecoderGlobalState metadata updates cannot invert locks.
    lock.unlock();
    RenderThreadInfo::refreshProcessResourcesAfterLoad({}, restoredProcessResources);

    GFXSTREAM_DEBUG("snapshot load: framebuffer loaded successfully");

    return true;
    // TODO: restore memory management
}

void FrameBuffer::Impl::lock() { m_lock.lock(); }

void FrameBuffer::Impl::unlock() { m_lock.unlock(); }

gfxstream::base::Lock& FrameBuffer::Impl::getGlobalLock() { return m_lock; }

void FrameBuffer::Impl::lockGlobalState() { lock(); }

void FrameBuffer::Impl::unlockGlobalState() { unlock(); }

IColorBufferRef FrameBuffer::Impl::findColorBuffer(HandleType p_colorbuffer) {
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    auto it = m_colorbuffers.find(p_colorbuffer);
    if (it == m_colorbuffers.end()) {
        return nullptr;
    }
    return std::dynamic_pointer_cast<ColorBuffer>(it->second.cb);
}

void FrameBuffer::Impl::openColorBufferByWindow(uint32_t colorBufferHandle) {
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    auto c = m_colorbuffers.find(colorBufferHandle);
    if (c != m_colorbuffers.end()) {
        markOpened(&c->second);
        if (!m_guestManagedColorBufferLifetime.load(std::memory_order_acquire)) {
            c->second.refcount++;
        }
    }
}

bool FrameBuffer::Impl::closeColorBufferByWindow(uint32_t colorBufferHandle) {
    if (!m_guestManagedColorBufferLifetime.load(std::memory_order_acquire)) {
        if (m_refCountPipeEnabled) {
            return decColorBufferRefCountLocked(colorBufferHandle);
        } else {
            return closeColorBufferLocked(colorBufferHandle);
        }
    }
    return false;
}

BufferPtr FrameBuffer::Impl::findBuffer(HandleType p_buffer) {
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    auto it = m_buffers.find(p_buffer);
    if (it == m_buffers.end()) {
        return nullptr;
    }
    return it->second.buffer;
}

bool FrameBuffer::Impl::registerProcessCleanupCallback(void* key, uint64_t contextId,
                                                       std::function<void()> cb) {
    RenderThreadInfo* tInfo = RenderThreadInfo::get();
    if (tInfo && tInfo->m_puid == contextId && tInfo->m_processResources) {
        if (!tInfo->m_processResources->addCleanupCallback(key, std::move(cb))) {
            GFXSTREAM_ERROR("%s: tried to override existing key %p ", __func__, key);
            return false;
        }
        return true;
    }

    std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
    auto it = m_guestProcessResources.find(contextId);
    if (it == m_guestProcessResources.end()) {
        GFXSTREAM_ERROR("%s: failed to find process resources for context %llu", __func__,
                        (unsigned long long)contextId);
        return false;
    }
    if (!it->second->addCleanupCallback(key, std::move(cb))) {
        GFXSTREAM_ERROR("%s: tried to override existing key %p ", __func__, key);
        return false;
    }
    return true;
}

bool FrameBuffer::Impl::unregisterProcessCleanupCallback(void* key) {
    RenderThreadInfo* tInfo = RenderThreadInfo::get();
    if (tInfo && tInfo->m_processResources) {
        if (tInfo->m_processResources->removeCleanupCallback(key)) {
            return true;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        for (const auto& [_, processResources] : m_guestProcessResources) {
            if (tInfo && processResources == tInfo->m_processResources) {
                continue;
            }
            if (processResources->removeCleanupCallback(key)) {
                return true;
            }
        }
    }

    GFXSTREAM_ERROR(
        "%s: tried to erase nonexistent key %p "
        "associated with process %llu",
        __func__, key, (unsigned long long)(tInfo ? tInfo->m_puid : 0));
    return false;
}

void FrameBuffer::Impl::invalidateColorBuffer(uint32_t colorBufferHandle) {
    invalidateColorBufferForVk(colorBufferHandle);
}

void FrameBuffer::Impl::flushColorBuffer(uint32_t colorBufferHandle) {
    flushColorBufferFromVk(colorBufferHandle);
}

void FrameBuffer::Impl::flushColorBufferFromBytes(uint32_t colorBufferHandle, const void* bytes,
                                                  size_t bytesSize) {
    flushColorBufferFromVkBytes(colorBufferHandle, bytes, bytesSize);
}

CancelableFuture FrameBuffer::Impl::scheduleAsyncWork(std::function<void()> work,
                                                      std::string_view description) {
    auto promise = std::make_shared<AutoCancelingPromise>();
    auto future = promise->GetFuture();
    SyncThread::get()->triggerGeneral(
        [promise = std::move(promise), work = std::move(work)]() mutable {
            work();
            promise->MarkComplete();
        },
        std::string(description));
    return future;
}

std::shared_ptr<const ProcessResources> FrameBuffer::Impl::getProcessResources(uint64_t puid) {
    {
        std::lock_guard<std::mutex> lock(m_guestProcessResourcesLock);
        auto i = m_guestProcessResources.find(puid);
        if (i != m_guestProcessResources.end()) {
            return i->second;
        }
    }
    GFXSTREAM_ERROR("Failed to find process owned resources for puid %" PRIu64 ".", puid);
    return nullptr;
}

int FrameBuffer::Impl::createDisplay(uint32_t* displayId) {
    return get_gfxstream_multi_display_operations().create_display(displayId);
}

int FrameBuffer::Impl::createDisplay(uint32_t displayId) {
    return get_gfxstream_multi_display_operations().create_display(&displayId);
}

int FrameBuffer::Impl::destroyDisplay(uint32_t displayId) {
    const int rc = get_gfxstream_multi_display_operations().destroy_display(displayId);
#ifndef CONFIG_AEMU
    if (rc == 0) {
        AutoLock lock(m_lock);
        erasePendingHeadlessComposeLocked(displayId);
    }
#endif
    return rc;
}

int FrameBuffer::Impl::setDisplayColorBuffer(uint32_t displayId, uint32_t colorBuffer) {
    return get_gfxstream_multi_display_operations().set_display_color_buffer(displayId,
                                                                             colorBuffer);
}

int FrameBuffer::Impl::getDisplayColorBuffer(uint32_t displayId, uint32_t* colorBuffer) {
    return get_gfxstream_multi_display_operations().get_display_color_buffer(displayId,
                                                                             colorBuffer);
}

int FrameBuffer::Impl::getColorBufferDisplay(uint32_t colorBuffer, uint32_t* displayId) {
    return get_gfxstream_multi_display_operations().get_color_buffer_display(colorBuffer,
                                                                             displayId);
}

int FrameBuffer::Impl::getDisplayPose(uint32_t displayId, int32_t* x, int32_t* y, uint32_t* w,
                                      uint32_t* h) {
    return get_gfxstream_multi_display_operations().get_display_pose(displayId, x, y, w, h);
}

int FrameBuffer::Impl::setDisplayPose(uint32_t displayId, int32_t x, int32_t y, uint32_t w,
                                      uint32_t h, uint32_t dpi) {
    return get_gfxstream_multi_display_operations().set_display_pose(displayId, x, y, w, h, dpi);
}

int FrameBuffer::Impl::getDisplayColorTransform(uint32_t displayId, float outColorTransform[16]) {
    return get_gfxstream_multi_display_operations().get_color_transform_matrix(displayId,
                                                                               outColorTransform);
}

int FrameBuffer::Impl::setDisplayColorTransform(uint32_t displayId,
                                                const float colorTransform[16]) {
    return get_gfxstream_multi_display_operations().set_color_transform_matrix(displayId,
                                                                               colorTransform);
}

int FrameBuffer::Impl::getDisplayPowerMode(uint32_t displayId, uint32_t* powerMode) {
    return get_gfxstream_multi_display_operations().get_display_power_mode(displayId, powerMode);
}

int FrameBuffer::Impl::setDisplayPowerMode(uint32_t displayId, uint32_t powerMode) {
    return get_gfxstream_multi_display_operations().set_display_power_mode(displayId, powerMode);
}


void FrameBuffer::Impl::sweepColorBuffersLocked() {
    HandleType handleToDestroy = 0;
    while (mOutstandingColorBufferDestroys.tryReceive(&handleToDestroy)) {
        decColorBufferRefCountLocked(handleToDestroy);
    }
    performDelayedColorBufferCloseLocked(false);
}

bool FrameBuffer::Impl::drainPendingWorkBeforeSnapshot(const char* operation) {
    const auto timeout = FrameBuffer::kDefaultCleanupTimeout;
    const auto timeoutMs = static_cast<long long>(timeout.count());
    if (!waitForAllPendingCleanups(timeout)) {
        GFXSTREAM_ERROR(
            "FrameBuffer::%s: timed out after %lld ms waiting for pending process cleanups; "
            "aborting snapshot to avoid racing with teardown. Check for wedged render threads.",
            operation, timeoutMs);
        return false;
    }
    if (m_postThreadStarted.load(std::memory_order_acquire) &&
        !m_postThread.waitQueuedItems(timeout)) {
        GFXSTREAM_ERROR(
            "FrameBuffer::%s: timed out after %lld ms waiting for queued post-thread work; "
            "aborting snapshot to avoid racing with post-thread refcount drops. Check for a "
            "stalled host display post.",
            operation, timeoutMs);
        return false;
    }
    return true;
}

std::future<void> FrameBuffer::Impl::blockPostWorker(std::future<void> continueSignal) {
    std::promise<void> scheduled;
    std::future<void> scheduledFuture = scheduled.get_future();
    Post postCmd = {
        .cmd = PostCmd::Block,
        .block = std::make_unique<Post::Block>(Post::Block{
            .scheduledSignal = std::move(scheduled),
            .continueSignal = std::move(continueSignal),
        }),
    };
    sendPostWorkerCmd(std::move(postCmd));
    return scheduledFuture;
}

void FrameBuffer::Impl::asyncWaitForGpuVulkanWithCb(uint64_t deviceHandle, uint64_t fenceHandle,
                                                    FenceCompletionCallback cb) {
    SyncThread::get()->triggerWaitVkWithCompletionCallback(
        vk::Boxed<VkDevice>::fromRaw(deviceHandle), vk::Boxed<VkFence>::fromRaw(fenceHandle),
        std::move(cb));
}

void FrameBuffer::Impl::asyncWaitForGpuVulkanQsriWithCb(uint64_t image,
                                                        FenceCompletionCallback cb) {
    SyncThread::get()->triggerWaitVkQsriWithCompletionCallback(
        vk::Boxed<VkImage>::fromRaw(image), std::move(cb));
}

void FrameBuffer::Impl::setGuestManagedColorBufferLifetime(bool guestManaged) {
    m_guestManagedColorBufferLifetime.store(guestManaged, std::memory_order_release);
}

void FrameBuffer::Impl::logVulkanDeviceLost() {
    if (!m_emulationVk) {
        GFXSTREAM_FATAL("Device lost without VkEmulation?");
    }
    m_emulationVk->onVkDeviceLost();
}

void FrameBuffer::logVulkanDeviceLost() { mImpl->logVulkanDeviceLost(); }

void FrameBuffer::Impl::setVsyncHz(int vsyncHz) {
    const uint64_t kOneSecondNs = 1000000000ULL;
    m_vsyncHz = vsyncHz;
    if (m_vsyncThread) {
        m_vsyncThread->setPeriod(kOneSecondNs / (uint64_t)m_vsyncHz);
    }
}

void FrameBuffer::Impl::scheduleVsyncTask(VsyncThread::VsyncTask task) {
    if (!m_vsyncThread) {
        GFXSTREAM_ERROR("%s: warning: no vsync thread exists", __func__);
        task(0);
        return;
    }

    m_vsyncThread->schedule(task);
}

void FrameBuffer::Impl::setDisplayConfigs(int configId, int w, int h, int dpiX, int dpiY) {
    AutoLock mutex(m_lock);
    mDisplayConfigs[configId] = {w, h, dpiX, dpiY};
    if (w > 0 && h > 0) {
        auto it = m_onPost.find(0);
        const auto cfgW = static_cast<uint32_t>(w);
        const auto cfgH = static_cast<uint32_t>(h);
        const size_t requiredBytes = 4ULL * cfgW * cfgH;
        if (it != m_onPost.end() && requiredBytes > it->second.img.size()) {
            // Only the backing buffer grows: the record keeps its current (active)
            // width and height until the first frame of the new mode switches it in place.
            it->second.img.resize(requiredBytes);
            it->second.imageChanged();
            if (m_readbackThreadStarted.load(std::memory_order_acquire)) {
                std::future<void> delFuture =
                    m_readbackThread.enqueue({ReadbackCmd::DelRecordDisplay, 0});
                delFuture.wait();
                std::future<void> addFuture = m_readbackThread.enqueue(
                    {ReadbackCmd::AddRecordDisplay, 0, nullptr, 0, cfgW, cfgH});
                addFuture.wait();
            }
        }
    }
    GFXSTREAM_INFO("Setting display: %d configuration to: %dx%d, dpi: %dx%d ", configId, w, h, dpiX,
                   dpiY);
}

void FrameBuffer::Impl::setDisplayActiveConfig(int configId) {
    AutoLock mutex(m_lock);
    if (mDisplayConfigs.find(configId) == mDisplayConfigs.end()) {
        GFXSTREAM_ERROR("config %d not set", configId);
        return;
    }
    mDisplayActiveConfigId = configId;
    m_framebufferWidth = mDisplayConfigs[configId].w;
    m_framebufferHeight = mDisplayConfigs[configId].h;
    setDisplayPose(0, 0, 0, getWidth(), getHeight(), 0);
    GFXSTREAM_INFO("%s: id:%d, %dx%d", __func__, configId, m_framebufferWidth, m_framebufferHeight);
}

int FrameBuffer::Impl::getDisplayConfigsCount() {
    AutoLock mutex(m_lock);
    return mDisplayConfigs.size();
}

int FrameBuffer::Impl::getDisplayConfigsParam(int configId, EGLint param) {
    AutoLock mutex(m_lock);
    if (mDisplayConfigs.find(configId) == mDisplayConfigs.end()) {
        return -1;
    }
    switch (param) {
        case FB_WIDTH:
            return mDisplayConfigs[configId].w;
        case FB_HEIGHT:
            return mDisplayConfigs[configId].h;
        case FB_XDPI:
            return mDisplayConfigs[configId].dpiX;
        case FB_YDPI:
            return mDisplayConfigs[configId].dpiY;
        case FB_FPS:
            return 60;
        case FB_MIN_SWAP_INTERVAL:
            return -1;
        case FB_MAX_SWAP_INTERVAL:
            return -1;
        default:
            return -1;
    }
}

int FrameBuffer::Impl::getDisplayActiveConfig() {
    AutoLock mutex(m_lock);
    return mDisplayActiveConfigId >= 0 ? mDisplayActiveConfigId : -1;
}

bool FrameBuffer::Impl::flushColorBufferFromVk(HandleType colorBufferHandle) {
    AutoLock mutex(m_lock);
    ColorBufferPtr colorBuffer =
        std::static_pointer_cast<ColorBuffer>(findColorBuffer(colorBufferHandle));
    if (!colorBuffer) {
        GFXSTREAM_ERROR("%s: Failed to find ColorBuffer:%d", __func__, colorBufferHandle);
        return false;
    }
    return colorBuffer->flushFromVk();
}

bool FrameBuffer::Impl::flushColorBufferFromVkBytes(HandleType colorBufferHandle, const void* bytes,
                                                    size_t bytesSize) {
    AutoLock mutex(m_lock);

    ColorBufferPtr colorBuffer =
        std::static_pointer_cast<ColorBuffer>(findColorBuffer(colorBufferHandle));
    if (!colorBuffer) {
        GFXSTREAM_ERROR("%s: Failed to find ColorBuffer:%d", __func__, colorBufferHandle);
        return false;
    }
    return colorBuffer->flushFromVkBytes(bytes, bytesSize);
}

bool FrameBuffer::Impl::invalidateColorBufferForVk(HandleType colorBufferHandle) {
    // It reads contents from GL, which requires a context lock.
    // Also we should not do this in PostWorkerGl, otherwise it will deadlock.
    //
    // b/283524158
    // b/273986739
    AutoLock mutex(m_lock);
    auto colorBuffer = findColorBuffer(colorBufferHandle);
    if (!colorBuffer) {
        GFXSTREAM_ERROR("Failed to find ColorBuffer: %d", colorBufferHandle);
        return false;
    }
    return colorBuffer->invalidateForBackend(Backend::VK);
}

std::optional<BlobDescriptorInfo> FrameBuffer::Impl::exportColorBuffer(
    HandleType colorBufferHandle) {
    AutoLock mutex(m_lock);

    auto colorBuffer = findColorBuffer(colorBufferHandle);
    if (!colorBuffer) {
        return std::nullopt;
    }

    return colorBuffer->exportBlob();
}

std::optional<BlobDescriptorInfo> FrameBuffer::Impl::exportBuffer(HandleType bufferHandle) {
    AutoLock mutex(m_lock);

    BufferPtr buffer = findBuffer(bufferHandle);
    if (!buffer) {
        return std::nullopt;
    }

    return buffer->exportBlob();
}

std::optional<VulkanInfo> FrameBuffer::Impl::getColorBufferVulkanInfo(
    HandleType colorBufferHandle) {
    if (!m_emulationVk) {
        return std::nullopt;
    }
    return m_emulationVk->getColorBufferVulkanInfo(colorBufferHandle);
}

std::optional<bool> FrameBuffer::Impl::isColorBufferLinearTiling(HandleType colorBufferHandle) {
    if (!m_emulationVk) {
        return std::nullopt;
    }
    const auto tiling = m_emulationVk->getColorBufferTiling(colorBufferHandle);
    if (!tiling) {
        return std::nullopt;
    }
    return *tiling == VK_IMAGE_TILING_LINEAR || *tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
}

std::optional<uint64_t> FrameBuffer::Impl::getVulkanAllocationSize(HandleType handle,
                                                                   bool isColorBuffer) {
    if (!m_emulationVk) {
        return std::nullopt;
    }
    VkDeviceSize size = 0;
    const bool found =
        isColorBuffer
            ? m_emulationVk->getColorBufferAllocationInfo(handle, &size, nullptr, nullptr, nullptr)
            : m_emulationVk->getBufferAllocationInfo(handle, &size, nullptr, nullptr);
    if (!found || size == 0) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(size);
}

std::optional<VulkanInfo> FrameBuffer::Impl::getBufferVulkanInfo(HandleType bufferHandle) {
    if (!m_emulationVk) {
        return std::nullopt;
    }
    return m_emulationVk->getBufferVulkanInfo(bufferHandle);
}

bool FrameBuffer::Impl::setColorBufferVulkanMode(HandleType colorBufferHandle, uint32_t mode) {
    if (!m_emulationVk) {
        GFXSTREAM_FATAL("VK emulation not enabled.");
        return false;
    }

    return m_emulationVk->setColorBufferVulkanMode(colorBufferHandle, mode);
}

int32_t FrameBuffer::Impl::mapGpaToBufferHandle(uint32_t bufferHandle, uint64_t gpa,
                                                uint64_t size) {
    if (!m_emulationVk) {
        GFXSTREAM_FATAL("VK emulation not enabled.");
        return false;
    }

    return m_emulationVk->mapGpaToBufferHandle(bufferHandle, gpa, size);
}

#if GFXSTREAM_ENABLE_HOST_GLES
HandleType FrameBuffer::Impl::getEmulatedEglWindowSurfaceColorBufferHandle(HandleType p_surface)
    NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(0);
    AutoLock mutex(m_lock);
    return m_emulationGl->getWindowSurfaceColorBufferHandle(p_surface);
}

void FrameBuffer::Impl::setScreenMask(int width, int height, const uint8_t* rgbaData) {
    m_compositor->setScreenMask(width, height, rgbaData);
}

void FrameBuffer::Impl::setScreenBackground(int width, int height, const uint8_t* rgbaData) {
    // Avoid processing the call before initializing or after finalizing the framebuffer
    if (!isFrameBufferInitialized()) {
        GFXSTREAM_DEBUG("%s called in an invalid state.", __func__);
        return;
    }

    size_t prevImageSize = mScreenBackgroundImage.m_rgbaData.size();
    if (rgbaData) {
        mScreenBackgroundImage.m_width = width;
        mScreenBackgroundImage.m_height = height;
        mScreenBackgroundImage.m_rgbaData.resize(width * height);
        memcpy(mScreenBackgroundImage.m_rgbaData.data(), rgbaData, width * height * 4);
    } else {
        mScreenBackgroundImage.reset();
    }

    m_compositor->setScreenBackground(width, height, rgbaData);

    //  Try to update the display at least 30 times a second, in case the guest is not
    //  updating the display
    HandleType lastPosted = 0;
    {
        AutoLock lock(m_lock);
        lastPosted = m_lastPostedColorBuffer;
    }
    if (lastPosted) {
        const std::chrono::milliseconds maxUpdateLatency(1000 / 30);
        const auto nowTime = std::chrono::steady_clock::now();
        bool shouldRepost = false;
        {
            std::lock_guard<std::mutex> lock(m_guestPostedAFrameLock);
            shouldRepost = !m_guestPostedAFrameTime ||
                           (nowTime - m_guestPostedAFrameTime.value()) > maxUpdateLatency;
        }
        if (prevImageSize != mScreenBackgroundImage.m_rgbaData.size()) {
            // Always repost if the image size has changed, e.g. disabling background image
            shouldRepost = true;
        }
        if (shouldRepost) {
            // This is same as calling repost(), but without redundant checks and logging
#ifndef CONFIG_AEMU
            std::vector<PendingHeadlessCompose> drainedPending;
            std::future<void> completeFuture;
            bool waitForPost = false;
            {
                std::optional<AutoLock> lock;
                lock.emplace(m_lock);
                flushPendingHeadlessComposesLocked(lock, /*onlyWithConsumer=*/true,
                                                   &drainedPending);
                lastPosted = m_lastPostedColorBuffer;
                if (lastPosted) {
                    auto promise = std::make_shared<std::promise<void>>();
                    completeFuture = promise->get_future();
                    PostResult res = postImplWithLockMode(
                        lastPosted,
                        [promise](std::shared_future<void> waitForGpu) {
                            waitForGpu.wait();
                            promise->set_value();
                        },
                        /*needLock=*/false, /*needBind=*/true, /*repaint=*/true,
                        m_lastPostedDisplayId, /*postToSubWin=*/true);
                    waitForPost = res.asyncResult.CallbackScheduledOrFired();
                }
                for (PendingHeadlessCompose& pending : drainedPending) {
                    releasePendingComposeLocked(pending);
                }
            }
            if (waitForPost) {
                completeFuture.wait();
            }
#else
            postImplSync(lastPosted, true, true);
#endif
            setGuestPostedAFrameAt(nowTime);
        }
    }
}

void FrameBuffer::Impl::setDisplayLayout(int screenWidth, int screenHeight,
                                         const Rect& displayRect) {
    AutoLock mutex(m_lock);
    m_compositor->setDisplayLayout(screenWidth, screenHeight, displayRect);
}

#ifdef CONFIG_AEMU
void FrameBuffer::Impl::registerVulkanInstance(uint64_t id, std::string_view appName) const {
    auto* tInfo = RenderThreadInfo::get();
    std::string process_name;
    if (tInfo && tInfo->m_processName.has_value()) {
        process_name = tInfo->m_processName.value();
        // for deqp: com.drawelements.deqp:testercore
        // remove the ":testercore" for deqp
        auto position = process_name.find(":");
        if (position != std::string::npos) {
            process_name = process_name.substr(0, position);
        }
    } else if(appName.size()) {
        process_name = std::string(appName);
    }
    get_gfxstream_vm_operations().register_vulkan_instance(id, process_name.c_str());
}

void FrameBuffer::Impl::unregisterVulkanInstance(uint64_t id) const {
    get_gfxstream_vm_operations().unregister_vulkan_instance(id);
}
#else
void FrameBuffer::Impl::registerVulkanInstance(uint64_t /*id*/,
                                               std::string_view /*appName*/) const {}
void FrameBuffer::Impl::unregisterVulkanInstance(uint64_t /*id*/) const {}
#endif

void FrameBuffer::Impl::createTrivialContext(HandleType shared, HandleType* contextOut,
                                             HandleType* surfOut) NO_THREAD_SAFETY_ANALYSIS {
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    if (m_emulationGl) {
        m_emulationGl->createTrivialContext(shared, contextOut, surfOut);
    }
}

void FrameBuffer::Impl::createSharedTrivialContext(EGLContext* contextOut,
                                                   EGLSurface* surfOut) NO_THREAD_SAFETY_ANALYSIS {
    AutoLock mutex(m_lock);
    if (m_emulationGl) {
        m_emulationGl->createSharedTrivialContext(contextOut, surfOut);
    }
}

void FrameBuffer::Impl::destroySharedTrivialContext(EGLContext context,
                                                    EGLSurface surface) NO_THREAD_SAFETY_ANALYSIS {
    AutoLock mutex(m_lock);
    if (m_emulationGl) {
        m_emulationGl->destroySharedTrivialContext(context, surface);
    }
}

bool FrameBuffer::Impl::setEmulatedEglWindowSurfaceColorBuffer(
    HandleType p_surface, HandleType p_colorbuffer) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(false);
    AutoLock mutex(m_lock);
    return m_emulationGl->setEmulatedEglWindowSurfaceColorBuffer(p_surface, p_colorbuffer);
}

std::string FrameBuffer::Impl::getEglString(EGLenum name) {
    ENSURE_GL_EMULATION_VALUE("");
    return m_emulationGl->getEglString(name);
}

std::string FrameBuffer::Impl::getGlString(EGLenum name) {
    ENSURE_GL_EMULATION_VALUE("");
    return m_emulationGl->getGlString(name);
}

GLESDispatchMaxVersion FrameBuffer::Impl::getMaxGlesVersion() {
    ENSURE_GL_EMULATION_VALUE(GLES_DISPATCH_MAX_VERSION_2);
    return m_emulationGl->getGlesMaxDispatchVersion();
}

std::string FrameBuffer::Impl::getGlesExtensionsString() const {
    if (!m_emulationGl) {
        return "<no GL emulation>";
    }
    return m_emulationGl->getGlesExtensionsString();
}

EGLint FrameBuffer::Impl::getEglVersion(EGLint* major, EGLint* minor) {
    ENSURE_GL_EMULATION_VALUE(EGL_FALSE);
    m_emulationGl->getEglVersion(major, minor);
    return EGL_TRUE;
}

void FrameBuffer::Impl::getNumConfigs(int* outNumConfigs, int* outNumAttribs) {
    ENSURE_GL_EMULATION_VOID();
    m_emulationGl->getEmulationEglConfigs().getPackInfo(outNumConfigs, outNumAttribs);
}

EGLint FrameBuffer::Impl::getConfigs(uint32_t bufferSize, GLuint* buffer) {
    ENSURE_GL_EMULATION_VALUE(0);
    return m_emulationGl->getEmulationEglConfigs().packConfigs(bufferSize, buffer);
}

EGLint FrameBuffer::Impl::chooseConfig(EGLint* attribs, EGLint* configs, EGLint configsSize) {
    ENSURE_GL_EMULATION_VALUE(0);
    return m_emulationGl->getEmulationEglConfigs().chooseConfig(attribs, configs, configsSize);
}

HandleType FrameBuffer::Impl::createEmulatedEglContext(int config, HandleType shareContextHandle,
                                                       GLESApi version) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(0);
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    return m_emulationGl->createEmulatedEglContext(config, shareContextHandle, version);
}

void FrameBuffer::Impl::destroyEmulatedEglContext(HandleType contextHandle)
    NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VOID();
    AutoLock mutex(m_lock);
    sweepColorBuffersLocked();

    m_emulationGl->destroyEmulatedEglContext(contextHandle);
}

HandleType FrameBuffer::Impl::createEmulatedEglWindowSurface(
    int p_config, int p_width, int p_height) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(0);
    AutoLock mutex(m_lock);
    AutoLock colorBufferMapLock(m_colorBufferMapLock);

    return m_emulationGl->createEmulatedEglWindowSurface(p_config, p_width, p_height);
}

void FrameBuffer::Impl::destroyEmulatedEglWindowSurface(HandleType p_surface) {
    if (m_shuttingDown) {
        return;
    }
    AutoLock mutex(m_lock);
    destroyEmulatedEglWindowSurfaceLocked(p_surface);
}

std::vector<HandleType> FrameBuffer::Impl::destroyEmulatedEglWindowSurfaceLocked(
    HandleType p_surface) NO_THREAD_SAFETY_ANALYSIS {
    std::vector<HandleType> colorBuffersToCleanUp;
    auto colorBuffers = m_emulationGl->destroyEmulatedEglWindowSurface(p_surface);
    for (auto cb : colorBuffers) {
        if (!m_guestManagedColorBufferLifetime.load(std::memory_order_acquire)) {
            if (m_refCountPipeEnabled) {
                if (decColorBufferRefCountLocked(cb)) {
                    colorBuffersToCleanUp.push_back(cb);
                }
            } else {
                if (closeColorBufferLocked(cb)) {
                    colorBuffersToCleanUp.push_back(cb);
                }
            }
        }
    }
    return colorBuffersToCleanUp;
}

void FrameBuffer::Impl::createEmulatedEglFenceSync(EGLenum type, int destroyWhenSignaled,
                                                   uint64_t* outSync, uint64_t* outSyncThread) {
    // Never return the raw host SyncThread* heap address to the guest; rcTriggerWait only
    // checks for low Vulkan sentinels (1, 2) and dispatches via SyncThread::get() directly.
    constexpr uint64_t kEmulatedSyncThreadToken = 0x1000ULL;
    if (outSync) {
        *outSync = 0;
    }
    if (outSyncThread) {
        *outSyncThread = SyncThread::get() ? kEmulatedSyncThreadToken : 0;
    }

    if (m_emulationGl) {
        if (outSync) {
            gl::RenderThreadInfoGl* const info = gl::RenderThreadInfoGl::get();
            if (!info) {
                GFXSTREAM_FATAL("RenderThreadGL not available.");
            }
            if (!info->currContext) {
                uint32_t syncContext;
                uint32_t syncSurface;
                createTrivialContext(0,  // There is no context to share.
                                     &syncContext, &syncSurface);
                bindContext(syncContext, syncSurface, syncSurface);
                // This context is then cleaned up when the render thread exits.
            }
            *outSync = m_emulationGl->createEmulatedEglFenceSync(type, destroyWhenSignaled);
        }
    } else if (m_emulationVk) {
        // No-op: compose operations using this callback will be waited on the futures
        // generated before processing later rc commands. This ensures CPU and GPU
        // synchronization is established for non-async compose scenarios, where this
        // codepath is used via HostFrameComposer on non-virtiogpu/minigbm images.
        // Egl fences are not used on newer images with virtiogpu/minigbm.
    } else {
        GFXSTREAM_FATAL("Unimplemented");
    }
}

void FrameBuffer::Impl::drainGlRenderThreadResources() {
    // If we're already exiting then snapshot should not contain
    // this thread information at all.
    if (isShuttingDown()) {
        return;
    }

    AutoLock mutex(m_lock);
    sweepColorBuffersLocked();
    if (m_emulationGl) {
        m_emulationGl->drainRenderThreadResources();
    }
}

void FrameBuffer::Impl::drainGlRenderThreadContexts() NO_THREAD_SAFETY_ANALYSIS {
    if (isShuttingDown()) {
        return;
    }

    AutoLock mutex(m_lock);
    if (m_emulationGl) {
        m_emulationGl->drainRenderThreadContexts();
    }
}

void FrameBuffer::Impl::drainGlRenderThreadSurfaces() NO_THREAD_SAFETY_ANALYSIS {
    if (isShuttingDown()) {
        return;
    }

    AutoLock mutex(m_lock);
    if (m_emulationGl) {
        m_emulationGl->drainRenderThreadSurfaces();
    }
}

EmulationGl& FrameBuffer::Impl::getEmulationGl() {
    ENSURE_GL_EMULATION_FATAL();
    return *m_emulationGl;
}

gl::EmulationGl* FrameBuffer::Impl::getEmulationGlPtr() { return m_emulationGl.get(); }

VkEmulation& FrameBuffer::Impl::getEmulationVk() {
    if (!m_emulationVk) {
        GFXSTREAM_FATAL("Vulkan emulation is not enabled.");
    }
    return *m_emulationVk;
}

bool FrameBuffer::Impl::getRenderOpt(RenderOpt* opt) const {
    ENSURE_GL_EMULATION_VALUE(false);
    return m_emulationGl->getRenderOpt(opt);
}

EGLContext FrameBuffer::Impl::getGlobalEGLContext() const {
    ENSURE_GL_EMULATION_VALUE(0);
    return m_emulationGl->getGlobalEGLContext();
}

TextureDraw* FrameBuffer::Impl::getTextureDraw() const {
    ENSURE_GL_EMULATION_VALUE(nullptr);
    return m_emulationGl->getTextureDraw();
}

bool FrameBuffer::Impl::isFastBlitSupported() const {
    ENSURE_GL_EMULATION_VALUE(false);
    return m_emulationGl->isFastBlitSupported();
}

void FrameBuffer::Impl::disableFastBlitForTesting() {
    ENSURE_GL_EMULATION_VOID();
    m_emulationGl->disableFastBlitForTesting();
}

void FrameBuffer::Impl::decColorBufferRefCountNoDestroyForTesting(HandleType p_colorbuffer,
                                                                  uint64_t backdateUs) {
    decColorBufferRefCountNoDestroy(p_colorbuffer);
    if (backdateUs == 0) {
        return;
    }
    AutoLock colorBufferMapLock(m_colorBufferMapLock);
    auto c = m_colorbuffers.find(p_colorbuffer);
    if (c == m_colorbuffers.end() || c->second.refcount != 0) {
        return;
    }
    const uint64_t oldTs = c->second.closedTs;
    const uint64_t newTs = (oldTs > backdateUs) ? (oldTs - backdateUs) : 0;
    c->second.closedTs = newTs;
    for (auto it = m_colorBufferDelayedCloseList.rbegin();
         it != m_colorBufferDelayedCloseList.rend(); ++it) {
        if (it->cbHandle == p_colorbuffer && it->ts == oldTs) {
            it->ts = newTs;
            break;
        }
    }
    std::stable_sort(
        m_colorBufferDelayedCloseList.begin(), m_colorBufferDelayedCloseList.end(),
        [](const ColorBufferCloseInfo& a, const ColorBufferCloseInfo& b) { return a.ts < b.ts; });
}

HandleType FrameBuffer::Impl::createEmulatedEglImage(HandleType contextHandle, EGLenum target,
                                                     GLuint buffer) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(0);
    AutoLock mutex(m_lock);
    return m_emulationGl->createEmulatedEglImage(contextHandle, target,
                                                 reinterpret_cast<EGLClientBuffer>(buffer));
}

bool FrameBuffer::Impl::destroyEmulatedEglImage(HandleType imageHandle) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(false);
    AutoLock mutex(m_lock);
    return m_emulationGl->destroyEmulatedEglImage(imageHandle);
}

bool FrameBuffer::Impl::flushEmulatedEglWindowSurfaceColorBuffer(HandleType p_surface)
    NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(false);
    AutoLock mutex(m_lock);
    return m_emulationGl->flushEmulatedEglWindowSurfaceColorBuffer(p_surface);
}

void FrameBuffer::Impl::fillGLESUsages(android_studio::EmulatorGLESUsages* usages) {
    if (m_emulationGl) {
        m_emulationGl->fillGlesUsages(usages);
    }
}

void* FrameBuffer::Impl::platformCreateSharedEglContext(void) {
    ENSURE_GL_EMULATION_VALUE(nullptr);
    AutoLock lock(m_lock);
    return m_emulationGl->platformCreateSharedEglContext();
}

bool FrameBuffer::Impl::platformDestroySharedEglContext(void* underlyingContext) {
    ENSURE_GL_EMULATION_VALUE(false);
    AutoLock lock(m_lock);
    return m_emulationGl->platformDestroySharedEglContext(underlyingContext);
}

bool FrameBuffer::Impl::flushColorBufferFromGl(HandleType colorBufferHandle) {
    ColorBufferPtr colorBuffer =
        std::static_pointer_cast<ColorBuffer>(findColorBuffer(colorBufferHandle));
    if (!colorBuffer) {
        GFXSTREAM_ERROR("%s: Failed to find ColorBuffer:%d", __func__, colorBufferHandle);
        return false;
    }
    return colorBuffer->flushFromGl();
}

bool FrameBuffer::Impl::invalidateColorBufferForGl(HandleType colorBufferHandle) {
    auto colorBuffer = findColorBuffer(colorBufferHandle);
    if (!colorBuffer) {
        GFXSTREAM_ERROR("Failed to find ColorBuffer: %d", colorBufferHandle);
        return false;
    }
    return colorBuffer->invalidateForBackend(Backend::GL);
}

ContextHelper* FrameBuffer::Impl::getPbufferSurfaceContextHelper() const {
    ENSURE_GL_EMULATION_VALUE(nullptr);
    auto* pbufferSurface = m_emulationGl->getPbufferSurface();
    if (!pbufferSurface) {
        GFXSTREAM_FATAL("EGL emulation pbuffer surface not available.");
    }
    const auto* displaySurfaceGl =
        reinterpret_cast<const DisplaySurfaceGl*>(pbufferSurface->getImpl());

    return displaySurfaceGl->getContextHelper();
}

bool FrameBuffer::Impl::bindColorBufferToTexture(HandleType colorBufferHandle) {
    ENSURE_GL_EMULATION_VALUE(false);

    IColorBufferRef colorBuffer = findColorBuffer(colorBufferHandle);

    AutoLock mutex(m_lock);
    return m_emulationGl->bindColorBufferToTexture(colorBuffer.get());
}

bool FrameBuffer::Impl::bindColorBufferToTexture2(HandleType colorBufferHandle) {
    ENSURE_GL_EMULATION_VALUE(false);

    IColorBufferRef colorBuffer = findColorBuffer(colorBufferHandle);

    // This is only called when using multi window display
    // It will deadlock when posting from main thread.
    std::unique_ptr<AutoLock> mutex;
    if (!postOnlyOnMainThread()) {
        mutex = std::make_unique<AutoLock>(m_lock);
    }

    return m_emulationGl->bindColorBufferToTexture2(colorBuffer.get());
}

bool FrameBuffer::Impl::bindColorBufferToRenderbuffer(HandleType colorBufferHandle) {
    ENSURE_GL_EMULATION_VALUE(false);

    IColorBufferRef colorBuffer = findColorBuffer(colorBufferHandle);

    AutoLock mutex(m_lock);
    return m_emulationGl->bindColorBufferToRenderbuffer(colorBuffer.get());
}

bool FrameBuffer::Impl::bindContext(HandleType p_context, HandleType p_drawSurface,
                                    HandleType p_readSurface) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VALUE(false);
    if (m_shuttingDown) {
        return false;
    }

    AutoLock mutex(m_lock);

    if (!p_context && !p_drawSurface && !p_readSurface) {
        sweepColorBuffersLocked();
    }

    return m_emulationGl->bindContext(p_context, p_drawSurface, p_readSurface);
}

void FrameBuffer::Impl::createYUVTextures(uint32_t type, uint32_t count, int width, int height,
                                          uint32_t* output) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VOID();
    AutoLock mutex(m_lock);
    m_emulationGl->createYUVTextures(type, count, width, height, output);
}

void FrameBuffer::Impl::destroyYUVTextures(uint32_t type, uint32_t count,
                                           uint32_t* textures) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VOID();
    AutoLock mutex(m_lock);
    m_emulationGl->destroyYUVTextures(type, count, textures);
}

void FrameBuffer::Impl::updateYUVTextures(uint32_t type, uint32_t* textures, void* privData,
                                          void* func) NO_THREAD_SAFETY_ANALYSIS {
    ENSURE_GL_EMULATION_VOID();
    AutoLock mutex(m_lock);
    m_emulationGl->updateYUVTextures(type, textures, privData, func);
}

void FrameBuffer::Impl::swapTexturesAndUpdateColorBuffer(uint32_t p_colorbuffer, int x, int y,
                                                         int width, int height, uint32_t format,
                                                         uint32_t type, uint32_t texturesType,
                                                         uint32_t* textures) {
    AutoLock mutex(m_lock);
    IColorBufferRef colorBuffer = findColorBuffer(p_colorbuffer);
    if (!colorBuffer) {
        // bad colorbuffer handle
        return;
    }
#if GFXSTREAM_ENABLE_HOST_GLES
    m_emulationGl->swapTexturesAndUpdateColorBuffer(colorBuffer.get(), format, type, texturesType,
                                                    textures);
#endif
}

void FrameBuffer::Impl::asyncWaitForGpuWithCb(uint64_t eglsync, FenceCompletionCallback cb) {
    if (!EmulatedEglFenceSync::acquireFromHandle(eglsync)) {
        GFXSTREAM_ERROR("err: fence sync 0x%llx not found", (unsigned long long)eglsync);
        return;
    }

    SyncThread::get()->triggerWaitWithCompletionCallback(eglsync, std::move(cb));
}

const gl::GLESv2Dispatch* FrameBuffer::Impl::getGles2Dispatch() {
    return EmulationGl::getGles2Dispatch();
}

const gl::EGLDispatch* FrameBuffer::Impl::getEglDispatch() {
    return EmulationGl::getEglDispatch();
}

#endif  // GFXSTREAM_ENABLE_HOST_GLES

RepresentativeColorBufferMemoryTypeInfo
FrameBuffer::Impl::getRepresentativeColorBufferMemoryTypeInfo() const {
    if (!m_emulationVk) {
        GFXSTREAM_FATAL("VK emulation not enabled.");
    }

    return m_emulationVk->getRepresentativeColorBufferMemoryTypeInfo();
}

void FrameBuffer::Impl::applyScreenshotBackground(const int width, const int height,
                                                  const int numChannels, uint8_t* pixelDataInOut) {
    if (!pixelDataInOut) {
        return;
    }

    auto screenBlendComponent = [](uint8_t sourceComponent, uint8_t backgroundComponent) {
        const int s = static_cast<int>(sourceComponent);
        const int b = static_cast<int>(backgroundComponent);
        const int invertedProduct = (255 - s) * (255 - b);
        const int roundedProduct = (invertedProduct + 127) / 255;
        return static_cast<uint8_t>(255 - roundedProduct);
    };

    if (mScreenBackgroundImage.m_rgbaData.size()) {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                // Provide normalized coords as the background may have a
                // different resolution
                const auto backgroundSampled = mScreenBackgroundImage.bilinearSample(
                    ((float)x + 0.5f) / width, ((float)y + 0.5f) / height);

                const int inputIndex = (y * width + x) * numChannels;
                pixelDataInOut[inputIndex + 0] =
                    screenBlendComponent(pixelDataInOut[inputIndex + 0], backgroundSampled.r);
                pixelDataInOut[inputIndex + 1] =
                    screenBlendComponent(pixelDataInOut[inputIndex + 1], backgroundSampled.g);
                pixelDataInOut[inputIndex + 2] =
                    screenBlendComponent(pixelDataInOut[inputIndex + 2], backgroundSampled.b);
            }
        }
    }
}

FrameBuffer::~FrameBuffer() = default;

/*static*/
bool FrameBuffer::initialize(int width, int height, const FeatureSet& features, bool useSubWindow) {
    GFXSTREAM_DEBUG("FrameBuffer::initialize()");

    if (sFrameBuffer) {
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(sGlobals()->lock);
        sInitState.store(FrameBufferInitState::kPending, std::memory_order_release);
    }

    std::unique_ptr<FrameBuffer> framebuffer(new FrameBuffer());

    framebuffer->mImpl =
        FrameBuffer::Impl::Create(framebuffer.get(), width, height, features, useSubWindow);
    if (!framebuffer->mImpl) {
        GFXSTREAM_ERROR("Failed to initialize FrameBuffer().");
        signalInitializationFailed();
        return false;
    }

    sFrameBuffer = framebuffer.release();

    {
        std::lock_guard<std::mutex> lock(sGlobals()->lock);
        sInitState.store(FrameBufferInitState::kInitialized, std::memory_order_release);
    }
    sGlobals()->condVar.notify_all();

    return true;
}

/*static*/
void FrameBuffer::signalInitializationFailed() {
    {
        std::lock_guard<std::mutex> lock(sGlobals()->lock);
        if (sInitState.load(std::memory_order_acquire) == FrameBufferInitState::kInitialized) {
            return;
        }
        sInitState.store(FrameBufferInitState::kFailed, std::memory_order_release);
    }
    sGlobals()->condVar.notify_all();
}

/*static*/
bool FrameBuffer::waitUntilInitialized(std::optional<std::chrono::milliseconds> timeout) {
    const FrameBufferInitState fastState = sInitState.load(std::memory_order_acquire);
    if (fastState == FrameBufferInitState::kInitialized) {
        return true;
    }
    if (fastState == FrameBufferInitState::kFailed) {
        return false;
    }

    std::unique_lock<std::mutex> l(sGlobals()->lock);
    auto isSettled = []() {
        return sInitState.load(std::memory_order_acquire) != FrameBufferInitState::kPending;
    };
    if (timeout.has_value()) {
        if (!sGlobals()->condVar.wait_for(l, *timeout, isSettled)) {
            GFXSTREAM_ERROR(
                "FrameBuffer::waitUntilInitialized: timed out after %lld ms waiting for "
                "FrameBuffer initialization.",
                static_cast<long long>(timeout->count()));
            return false;
        }
    } else {
        sGlobals()->condVar.wait(l, isSettled);
    }

    const FrameBufferInitState finalState = sInitState.load(std::memory_order_acquire);
    if (finalState != FrameBufferInitState::kInitialized) {
        GFXSTREAM_ERROR("FrameBuffer::waitUntilInitialized: FrameBuffer initialization failed.");
        return false;
    }
    return true;
}

/*static*/
void FrameBuffer::finalize() {
    FrameBuffer* framebuffer = sFrameBuffer;
    sFrameBuffer = nullptr;
    if (framebuffer) {
        delete framebuffer;
    }

    std::lock_guard<std::mutex> lock(sGlobals()->lock);
    sInitState.store(FrameBufferInitState::kPending, std::memory_order_release);
}

/*static*/
FrameBuffer* FrameBuffer::getFB() { return sFrameBuffer; }

GlobalState* FrameBuffer::getGlobalState() { return mImpl.get(); }

bool FrameBuffer::setupSubWindow(FBNativeWindowType p_window, int wx, int wy, int ww, int wh,
                                 int fbw, int fbh, float dpr, float zRot, bool deleteExisting,
                                 bool hideWindow) {
    return mImpl->setupSubWindow(p_window, wx, wy, ww, wh, fbw, fbh, dpr, zRot, deleteExisting,
                                 hideWindow);
}

bool FrameBuffer::removeSubWindow() { return mImpl->removeSubWindow(); }

int FrameBuffer::getWidth() const { return mImpl->getWidth(); }

int FrameBuffer::getHeight() const { return mImpl->getHeight(); }

void FrameBuffer::setPostCallback(Renderer::OnPostCallback onPost, void* onPostContext,
                                  uint32_t displayId, bool useBgraReadback) {
    mImpl->setPostCallback(onPost, onPostContext, displayId, useBgraReadback);
}

bool FrameBuffer::isFormatSupported(GfxstreamFormat format) {
    return mImpl->isFormatSupported(format);
}

HandleType FrameBuffer::createColorBuffer(int width, int height, GfxstreamFormat format) {
    return mImpl->createColorBuffer(width, height, format);
}

HandleType FrameBuffer::createColorBufferDeprecated(int width, int height, GLenum internalFormat,
                                                    FrameworkFormat frameworkFormat) {
    return mImpl->createColorBufferDeprecated(width, height, internalFormat, frameworkFormat);
}

bool FrameBuffer::createColorBufferWithResourceHandle(int width, int height, GfxstreamFormat format,
                                                      HandleType handle, bool linear) {
    return mImpl->createColorBufferWithResourceHandle(width, height, format, handle, linear);
}

bool FrameBuffer::createColorBufferWithResourceHandleDeprecated(int width, int height,
                                                                GLenum internalFormat,
                                                                FrameworkFormat frameworkFormat,
                                                                HandleType handle) {
    return mImpl->createColorBufferWithResourceHandleDeprecated(width, height, internalFormat,
                                                                frameworkFormat, handle);
}

HandleType FrameBuffer::createBuffer(uint64_t size, uint32_t memoryProperty) {
    return mImpl->createBuffer(size, memoryProperty);
}

bool FrameBuffer::createBufferWithResourceHandle(uint64_t size, HandleType handle) {
    return mImpl->createBufferWithResourceHandle(size, handle);
}

int FrameBuffer::openColorBuffer(HandleType p_colorbuffer) {
    return mImpl->openColorBuffer(p_colorbuffer);
}

void FrameBuffer::closeColorBuffer(HandleType p_colorbuffer) {
    mImpl->closeColorBuffer(p_colorbuffer);
}

void FrameBuffer::destroyColorBuffer(HandleType p_colorbuffer) {
    mImpl->destroyColorBuffer(p_colorbuffer);
}

void FrameBuffer::closeBuffer(HandleType p_buffer) { mImpl->closeBuffer(p_buffer); }

bool FrameBuffer::importBuffer(HandleType handle, const struct stream_renderer_handle* importHandle,
                               const struct stream_renderer_import_data* importData) {
    return mImpl->importBuffer(handle, importHandle, importData);
}

bool FrameBuffer::importColorBuffer(HandleType handle,
                                    const struct stream_renderer_handle* importHandle,
                                    const struct stream_renderer_import_data* importData) {
    return mImpl->importColorBuffer(handle, importHandle, importData);
}

void FrameBuffer::createGraphicsProcessResources(uint64_t puid) {
    mImpl->createGraphicsProcessResources(puid);
}

std::shared_ptr<ProcessResources> FrameBuffer::removeGraphicsProcessResources(uint64_t puid) {
    return mImpl->removeGraphicsProcessResources(puid);
}

void FrameBuffer::signalGuestProcessDead(uint64_t puid) { mImpl->signalGuestProcessDead(puid); }

void FrameBuffer::enqueueAsyncCleanup(std::function<void()> cleanup) {
    mImpl->enqueueAsyncCleanup(std::move(cleanup));
}

bool FrameBuffer::waitForAllPendingCleanups(
    std::optional<std::chrono::milliseconds> timeout) {
    return mImpl->waitForAllPendingCleanups(timeout);
}

bool FrameBuffer::readBuffer(HandleType p_buffer, uint64_t offset, uint64_t size, void* bytes) {
    return mImpl->readBuffer(p_buffer, offset, size, bytes);
}

bool FrameBuffer::readColorBuffer(HandleType p_colorbuffer, int x, int y, int width, int height,
                                  GfxstreamFormat pixelsFormat, void* pixels,
                                  uint64_t outPixelsSize) {
    return mImpl->readColorBuffer(p_colorbuffer, x, y, width, height, pixelsFormat, pixels,
                                  outPixelsSize);
}

void FrameBuffer::readColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                            int height, GLenum pixelsFormat, GLenum pixelsType,
                                            void* pixels, uint64_t pixelsSize) {
    mImpl->readColorBufferDeprecated(colorbuffer, x, y, width, height, pixelsFormat, pixelsType,
                                     pixels, pixelsSize);
}

bool FrameBuffer::readColorBufferYUV(HandleType p_colorbuffer, int x, int y, int width, int height,
                                     void* pixels, uint32_t outPixelsSize) {
    return mImpl->readColorBufferYUV(p_colorbuffer, x, y, width, height, pixels, outPixelsSize);
}

bool FrameBuffer::updateBuffer(HandleType p_buffer, uint64_t offset, uint64_t size, void* pixels) {
    return mImpl->updateBuffer(p_buffer, offset, size, pixels);
}

bool FrameBuffer::updateColorBuffer(HandleType colorbuffer, int x, int y, int width, int height,
                                    GfxstreamFormat pixelsFormat, void* pixels) {
    return mImpl->updateColorBuffer(colorbuffer, x, y, width, height, pixelsFormat, pixels);
}

bool FrameBuffer::updateColorBuffer(HandleType colorbuffer, int x, int y, int width, int height,
                                    GfxstreamFormat pixelsFormat, void* pixels, size_t pixelsSize) {
    return mImpl->updateColorBuffer(colorbuffer, x, y, width, height, pixelsFormat, pixels,
                                    pixelsSize);
}

bool FrameBuffer::updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                              int height, GLenum format, GLenum type,
                                              void* pixels) {
    return mImpl->updateColorBufferDeprecated(colorbuffer, x, y, width, height, format, type,
                                              pixels);
}

bool FrameBuffer::updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                              int height, GLenum format, GLenum type, void* pixels,
                                              size_t pixelsSize) {
    return mImpl->updateColorBufferDeprecated(colorbuffer, x, y, width, height, format, type,
                                              pixels, pixelsSize);
}

bool FrameBuffer::updateColorBufferDeprecated(HandleType colorbuffer, int x, int y, int width,
                                              int height, GLenum internalFormat,
                                              FrameworkFormat frameworkFormat, void* pixels) {
    return mImpl->updateColorBufferDeprecated(colorbuffer, x, y, width, height, internalFormat,
                                              frameworkFormat, pixels);
}

bool FrameBuffer::post(HandleType p_colorbuffer, bool needLockAndBind) {
    return mImpl->post(p_colorbuffer, needLockAndBind);
}

void FrameBuffer::postWithCallback(HandleType p_colorbuffer, Post::CompletionCallback callback,
                                   bool needLockAndBind) {
    mImpl->postWithCallback(p_colorbuffer, callback, needLockAndBind);
}

bool FrameBuffer::hasGuestPostedAFrame() { return mImpl->hasGuestPostedAFrame(); }

void FrameBuffer::resetGuestPostedAFrame() { mImpl->resetGuestPostedAFrame(); }

void FrameBuffer::doPostCallback(void* pixels, uint32_t displayId) {
    mImpl->doPostCallback(pixels, displayId);
}

void FrameBuffer::getPixels(void* pixels, uint32_t bytes, uint32_t displayId) {
    mImpl->getPixels(pixels, bytes, displayId);
}

void FrameBuffer::flushReadPipeline(int displayId) { mImpl->flushReadPipeline(displayId); }

void FrameBuffer::ensureReadbackWorker() { mImpl->ensureReadbackWorker(); }

bool FrameBuffer::asyncReadbackSupported() { return mImpl->asyncReadbackSupported(); }

Renderer::ReadPixelsCallback FrameBuffer::getReadPixelsCallback() {
    return mImpl->getReadPixelsCallback();
}

Renderer::FlushReadPixelPipeline FrameBuffer::getFlushReadPixelPipeline() {
    return mImpl->getFlushReadPixelPipeline();
}

bool FrameBuffer::repost(bool needLockAndBind) { return mImpl->repost(needLockAndBind); }

void FrameBuffer::setDisplayRotation(float zRot) { mImpl->setDisplayRotation(zRot); }

void FrameBuffer::setDisplayTranslation(float px, float py) {
    mImpl->setDisplayTranslation(px, py);
}

void FrameBuffer::lockContextStructureRead() { mImpl->lockContextStructureRead(); }

void FrameBuffer::unlockContextStructureRead() { mImpl->unlockContextStructureRead(); }

void FrameBuffer::createTrivialContext(HandleType shared, HandleType* contextOut,
                                       HandleType* surfOut) {
    mImpl->createTrivialContext(shared, contextOut, surfOut);
}

void FrameBuffer::setShuttingDown() { mImpl->setShuttingDown(); }

bool FrameBuffer::isShuttingDown() { return mImpl->isShuttingDown(); }

bool FrameBuffer::compose(uint32_t bufferSize, void* buffer, bool post) {
    return mImpl->compose(bufferSize, buffer, post);
}

AsyncResult FrameBuffer::composeWithCallback(uint32_t bufferSize, void* buffer,
                                             Post::CompletionCallback callback) {
    return mImpl->composeWithCallback(bufferSize, buffer, callback);
}

bool FrameBuffer::onSave(gfxstream::Stream* stream, const ITextureSaverPtr& textureSaver) {
    return mImpl->onSave(stream, textureSaver);
}

bool FrameBuffer::onLoad(gfxstream::Stream* stream, const ITextureLoaderPtr& textureLoader) {
    return mImpl->onLoad(stream, textureLoader);
}

void FrameBuffer::lock() NO_THREAD_SAFETY_ANALYSIS { mImpl->lock(); }

void FrameBuffer::unlock() NO_THREAD_SAFETY_ANALYSIS { mImpl->unlock(); }

float FrameBuffer::getDpr() const { return mImpl->getDpr(); }

int FrameBuffer::windowWidth() const { return mImpl->windowWidth(); }

int FrameBuffer::windowHeight() const { return mImpl->windowHeight(); }

float FrameBuffer::getPx() const { return mImpl->getPx(); }

float FrameBuffer::getPy() const { return mImpl->getPy(); }

int FrameBuffer::getZrot() const { return mImpl->getZrot(); }

void FrameBuffer::setScreenMask(int width, int height, const uint8_t* rgbaData) {
    mImpl->setScreenMask(width, height, rgbaData);
}

void FrameBuffer::setScreenBackground(int width, int height, const uint8_t* rgbaData) {
    mImpl->setScreenBackground(width, height, rgbaData);
}

void FrameBuffer::setDisplayLayout(int screenWidth, int screenHeight, const Rect& displayRect) {
    mImpl->setDisplayLayout(screenWidth, screenHeight, displayRect);
}

#ifdef CONFIG_AEMU
void FrameBuffer::registerVulkanInstance(uint64_t id, const char* appName) const {
    mImpl->registerVulkanInstance(id, appName ? appName : "");
}

void FrameBuffer::unregisterVulkanInstance(uint64_t id) const {
    mImpl->unregisterVulkanInstance(id);
}
#endif  // ifdef CONFIG_AEMU

bool FrameBuffer::isVulkanEnabled() const { return mImpl->isVulkanEnabled(); }

int FrameBuffer::getScreenshot(unsigned int nChannels, unsigned int* width, unsigned int* height,
                               uint8_t* pixels, size_t* cPixels, int displayId, int desiredWidth,
                               int desiredHeight, int desiredRotation, Rect rect) {
    return mImpl->getScreenshot(nChannels, width, height, pixels, cPixels, displayId, desiredWidth,
                                desiredHeight, desiredRotation, rect);
}

int FrameBuffer::getColorBufferScreenshot(
    IColorBuffer* cb, int targetWidth, int targetHeight, int skinRotation,
    GfxstreamFormat pixelsFormat, void* outPixels, const Rect& rect,
    const std::optional<std::array<float, 16>>& colorTransform) {
    return mImpl->getColorBufferScreenshot(cb, targetWidth, targetHeight, skinRotation,
                                           pixelsFormat, outPixels, rect, colorTransform);
}

void FrameBuffer::onLastColorBufferRef(uint32_t handle) { mImpl->onLastColorBufferRef(handle); }

IColorBufferRef FrameBuffer::findColorBuffer(HandleType p_colorbuffer) {
    return mImpl->findColorBuffer(p_colorbuffer);
}

BufferPtr FrameBuffer::findBuffer(HandleType p_buffer) { return mImpl->findBuffer(p_buffer); }

bool FrameBuffer::registerProcessCleanupCallback(void* key, uint64_t contextId,
                                                 std::function<void()> callback) {
    return mImpl->registerProcessCleanupCallback(key, contextId, std::move(callback));
}

bool FrameBuffer::unregisterProcessCleanupCallback(void* key) {
    return mImpl->unregisterProcessCleanupCallback(key);
}

std::shared_ptr<const ProcessResources> FrameBuffer::getProcessResources(uint64_t puid) {
    return mImpl->getProcessResources(puid);
}

int FrameBuffer::createDisplay(uint32_t* displayId) { return mImpl->createDisplay(displayId); }

int FrameBuffer::createDisplay(uint32_t displayId) { return mImpl->createDisplay(displayId); }

int FrameBuffer::destroyDisplay(uint32_t displayId) { return mImpl->destroyDisplay(displayId); }

int FrameBuffer::setDisplayColorBuffer(uint32_t displayId, uint32_t colorBuffer) {
    return mImpl->setDisplayColorBuffer(displayId, colorBuffer);
}

int FrameBuffer::getDisplayColorBuffer(uint32_t displayId, uint32_t* colorBuffer) {
    return mImpl->getDisplayColorBuffer(displayId, colorBuffer);
}

int FrameBuffer::getColorBufferDisplay(uint32_t colorBuffer, uint32_t* displayId) {
    return mImpl->getColorBufferDisplay(colorBuffer, displayId);
}

int FrameBuffer::getDisplayPose(uint32_t displayId, int32_t* x, int32_t* y, uint32_t* w,
                                uint32_t* h) {
    return mImpl->getDisplayPose(displayId, x, y, w, h);
}

int FrameBuffer::setDisplayPose(uint32_t displayId, int32_t x, int32_t y, uint32_t w, uint32_t h,
                                uint32_t dpi) {
    return mImpl->setDisplayPose(displayId, x, y, w, h, dpi);
}

int FrameBuffer::getDisplayColorTransform(uint32_t displayId, float outColorTransform[16]) {
    return mImpl->getDisplayColorTransform(displayId, outColorTransform);
}

int FrameBuffer::setDisplayColorTransform(uint32_t displayId, const float colorTransform[16]) {
    return mImpl->setDisplayColorTransform(displayId, colorTransform);
}

int FrameBuffer::getDisplayPowerMode(uint32_t displayId, uint32_t* powerMode) {
    return mImpl->getDisplayPowerMode(displayId, powerMode);
}

int FrameBuffer::setDisplayPowerMode(uint32_t displayId, uint32_t powerMode) {
    return mImpl->setDisplayPowerMode(displayId, powerMode);
}


HandleType FrameBuffer::getLastPostedColorBuffer() { return mImpl->getLastPostedColorBuffer(); }

void FrameBuffer::asyncWaitForGpuVulkanWithCb(uint64_t deviceHandle, uint64_t fenceHandle,
                                              FenceCompletionCallback cb) {
    mImpl->asyncWaitForGpuVulkanWithCb(deviceHandle, fenceHandle, cb);
}

void FrameBuffer::asyncWaitForGpuVulkanQsriWithCb(uint64_t image, FenceCompletionCallback cb) {
    mImpl->asyncWaitForGpuVulkanQsriWithCb(image, cb);
}

void FrameBuffer::setGuestManagedColorBufferLifetime(bool guestManaged) {
    mImpl->setGuestManagedColorBufferLifetime(guestManaged);
}

void FrameBuffer::setVsyncHz(int vsyncHz) { mImpl->setVsyncHz(vsyncHz); }

void FrameBuffer::scheduleVsyncTask(VsyncThread::VsyncTask task) { mImpl->scheduleVsyncTask(task); }

void FrameBuffer::setDisplayConfigs(int configId, int w, int h, int dpiX, int dpiY) {
    mImpl->setDisplayConfigs(configId, w, h, dpiX, dpiY);
}

void FrameBuffer::setDisplayActiveConfig(int configId) { mImpl->setDisplayActiveConfig(configId); }

int FrameBuffer::getDisplayConfigsCount() { return mImpl->getDisplayConfigsCount(); }

int FrameBuffer::getDisplayConfigsParam(int configId, EGLint param) {
    return mImpl->getDisplayConfigsParam(configId, param);
}

int FrameBuffer::getDisplayActiveConfig() { return mImpl->getDisplayActiveConfig(); }

bool FrameBuffer::flushColorBufferFromVk(HandleType colorBufferHandle) {
    return mImpl->flushColorBufferFromVk(colorBufferHandle);
}

bool FrameBuffer::flushColorBufferFromVkBytes(HandleType colorBufferHandle, const void* bytes,
                                              size_t bytesSize) {
    return mImpl->flushColorBufferFromVkBytes(colorBufferHandle, bytes, bytesSize);
}

bool FrameBuffer::invalidateColorBufferForVk(HandleType colorBufferHandle) {
    return mImpl->invalidateColorBufferForVk(colorBufferHandle);
}

std::optional<BlobDescriptorInfo> FrameBuffer::exportColorBuffer(HandleType colorBufferHandle) {
    return mImpl->exportColorBuffer(colorBufferHandle);
}

std::optional<BlobDescriptorInfo> FrameBuffer::exportBuffer(HandleType bufferHandle) {
    return mImpl->exportBuffer(bufferHandle);
}

std::optional<VulkanInfo> FrameBuffer::getColorBufferVulkanInfo(HandleType colorBufferHandle) {
    return mImpl->getColorBufferVulkanInfo(colorBufferHandle);
}

std::optional<bool> FrameBuffer::isColorBufferLinearTiling(HandleType colorBufferHandle) {
    return mImpl->isColorBufferLinearTiling(colorBufferHandle);
}

std::optional<uint64_t> FrameBuffer::getVulkanAllocationSize(HandleType handle,
                                                             bool isColorBuffer) {
    return mImpl->getVulkanAllocationSize(handle, isColorBuffer);
}

std::optional<VulkanInfo> FrameBuffer::getBufferVulkanInfo(HandleType bufferHandle) {
    return mImpl->getBufferVulkanInfo(bufferHandle);
}

bool FrameBuffer::hasEmulationGl() const { return mImpl->hasEmulationGl(); }

bool FrameBuffer::hasEmulationVk() const { return mImpl->hasEmulationVk(); }

bool FrameBuffer::setColorBufferVulkanMode(HandleType colorBufferHandle, uint32_t mode) {
    return mImpl->setColorBufferVulkanMode(colorBufferHandle, mode);
}

int32_t FrameBuffer::mapGpaToBufferHandle(uint32_t bufferHandle, uint64_t gpa, uint64_t size) {
    return mImpl->mapGpaToBufferHandle(bufferHandle, gpa, size);
}

#if GFXSTREAM_ENABLE_HOST_GLES

gl::EmulationGl* FrameBuffer::getEmulationGl() {
    return mImpl ? mImpl->getEmulationGlPtr() : nullptr;
}

HandleType FrameBuffer::getEmulatedEglWindowSurfaceColorBufferHandle(HandleType p_surface) {
    return mImpl->getEmulatedEglWindowSurfaceColorBufferHandle(p_surface);
}

void FrameBuffer::createSharedTrivialContext(EGLContext* contextOut, EGLSurface* surfOut) {
    mImpl->createSharedTrivialContext(contextOut, surfOut);
}

void FrameBuffer::destroySharedTrivialContext(EGLContext context, EGLSurface surf) {
    mImpl->destroySharedTrivialContext(context, surf);
}

bool FrameBuffer::setEmulatedEglWindowSurfaceColorBuffer(HandleType p_surface,
                                                         HandleType p_colorbuffer) {
    return mImpl->setEmulatedEglWindowSurfaceColorBuffer(p_surface, p_colorbuffer);
}

std::string FrameBuffer::getEglString(EGLenum name) { return mImpl->getEglString(name); }

std::string FrameBuffer::getGlString(EGLenum name) { return mImpl->getGlString(name); }

GLESDispatchMaxVersion FrameBuffer::getMaxGlesVersion() { return mImpl->getMaxGlesVersion(); }

std::string FrameBuffer::getGlesExtensionsString() const {
    return mImpl->getGlesExtensionsString();
}

EGLint FrameBuffer::getEglVersion(EGLint* major, EGLint* minor) {
    return mImpl->getEglVersion(major, minor);
}

void FrameBuffer::getNumConfigs(int* outNumConfigs, int* outNumAttribs) {
    mImpl->getNumConfigs(outNumConfigs, outNumAttribs);
}

EGLint FrameBuffer::getConfigs(uint32_t bufferSize, GLuint* buffer) {
    return mImpl->getConfigs(bufferSize, buffer);
}

EGLint FrameBuffer::chooseConfig(EGLint* attribs, EGLint* configs, EGLint configsSize) {
    return mImpl->chooseConfig(attribs, configs, configsSize);
}

void FrameBuffer::getDeviceInfo(const char** vendor, const char** renderer,
                               const char** version) const {
    mImpl->getDeviceInfo(vendor, renderer, version);
}

HandleType FrameBuffer::createEmulatedEglContext(int p_config, HandleType p_share,
                                                 GLESApi version) {
    return mImpl->createEmulatedEglContext(p_config, p_share, version);
}

void FrameBuffer::destroyEmulatedEglContext(HandleType p_context) {
    mImpl->destroyEmulatedEglContext(p_context);
}

HandleType FrameBuffer::createEmulatedEglWindowSurface(int p_config, int p_width, int p_height) {
    return mImpl->createEmulatedEglWindowSurface(p_config, p_width, p_height);
}

void FrameBuffer::destroyEmulatedEglWindowSurface(HandleType p_surface) {
    mImpl->destroyEmulatedEglWindowSurface(p_surface);
}

std::vector<HandleType> FrameBuffer::destroyEmulatedEglWindowSurfaceLocked(HandleType p_surface) {
    return mImpl->destroyEmulatedEglWindowSurfaceLocked(p_surface);
}

void FrameBuffer::createEmulatedEglFenceSync(EGLenum type, int destroyWhenSignaled,
                                             uint64_t* outSync, uint64_t* outSyncThread) {
    mImpl->createEmulatedEglFenceSync(type, destroyWhenSignaled, outSync, outSyncThread);
}

void FrameBuffer::drainGlRenderThreadResources() { mImpl->drainGlRenderThreadResources(); }

void FrameBuffer::drainGlRenderThreadContexts() { mImpl->drainGlRenderThreadContexts(); }

void FrameBuffer::drainGlRenderThreadSurfaces() { mImpl->drainGlRenderThreadSurfaces(); }

bool FrameBuffer::getRenderOpt(RenderOpt* opt) const { return mImpl->getRenderOpt(opt); }

EGLContext FrameBuffer::getGlobalEGLContext() const { return mImpl->getGlobalEGLContext(); }

bool FrameBuffer::isFastBlitSupported() const { return mImpl->isFastBlitSupported(); }

void FrameBuffer::disableFastBlitForTesting() { mImpl->disableFastBlitForTesting(); }

void FrameBuffer::decColorBufferRefCountNoDestroyForTesting(HandleType p_colorbuffer,
                                                            uint64_t backdateUs) {
    mImpl->decColorBufferRefCountNoDestroyForTesting(p_colorbuffer, backdateUs);
}

bool FrameBuffer::postOnlyOnMainThreadForTesting() const { return postOnlyOnMainThread(); }

HandleType FrameBuffer::createEmulatedEglImage(HandleType context, EGLenum target, GLuint buffer) {
    return mImpl->createEmulatedEglImage(context, target, buffer);
}

EGLBoolean FrameBuffer::destroyEmulatedEglImage(HandleType image) {
    return mImpl->destroyEmulatedEglImage(image);
}

bool FrameBuffer::flushEmulatedEglWindowSurfaceColorBuffer(HandleType p_surface) {
    return mImpl->flushEmulatedEglWindowSurfaceColorBuffer(p_surface);
}

void FrameBuffer::fillGLESUsages(android_studio::EmulatorGLESUsages* usages) {
    mImpl->fillGLESUsages(usages);
}

void* FrameBuffer::platformCreateSharedEglContext(void) {
    return mImpl->platformCreateSharedEglContext();
}

bool FrameBuffer::platformDestroySharedEglContext(void* context) {
    return mImpl->platformDestroySharedEglContext(context);
}

bool FrameBuffer::flushColorBufferFromGl(HandleType colorBufferHandle) {
    return mImpl->flushColorBufferFromGl(colorBufferHandle);
}

bool FrameBuffer::invalidateColorBufferForGl(HandleType colorBufferHandle) {
    return mImpl->invalidateColorBufferForGl(colorBufferHandle);
}

bool FrameBuffer::bindColorBufferToTexture(HandleType p_colorbuffer) {
    return mImpl->bindColorBufferToTexture(p_colorbuffer);
}

bool FrameBuffer::bindColorBufferToTexture2(HandleType p_colorbuffer) {
    return mImpl->bindColorBufferToTexture2(p_colorbuffer);
}

bool FrameBuffer::bindColorBufferToRenderbuffer(HandleType p_colorbuffer) {
    return mImpl->bindColorBufferToRenderbuffer(p_colorbuffer);
}

bool FrameBuffer::bindContext(HandleType p_context, HandleType p_drawSurface,
                              HandleType p_readSurface) {
    return mImpl->bindContext(p_context, p_drawSurface, p_readSurface);
}

void FrameBuffer::createYUVTextures(uint32_t type, uint32_t count, int width, int height,
                                    uint32_t* output) {
    mImpl->createYUVTextures(type, count, width, height, output);
}

void FrameBuffer::destroyYUVTextures(uint32_t type, uint32_t count, uint32_t* textures) {
    mImpl->destroyYUVTextures(type, count, textures);
}

void FrameBuffer::updateYUVTextures(uint32_t type, uint32_t* textures, void* privData, void* func) {
    mImpl->updateYUVTextures(type, textures, privData, func);
}

bool FrameBuffer::getVulkanEmulationDeviceInfo(char** device_name, char** driver_info,
                                               uint32_t* driver_version, uint32_t* api_version,
                                               uint32_t* vendor_id, uint32_t* device_id,
                                               uint32_t* device_type, uint64_t* device_memory) {
    return mImpl->getVulkanEmulationDeviceInfo(device_name, driver_info, driver_version,
                                               api_version, vendor_id, device_id, device_type,
                                               device_memory);
}

void FrameBuffer::swapTexturesAndUpdateColorBuffer(uint32_t colorBufferHandle, int x, int y,
                                                   int width, int height, uint32_t format,
                                                   uint32_t type, uint32_t texturesFormat,
                                                   uint32_t* textures) {
    mImpl->swapTexturesAndUpdateColorBuffer(colorBufferHandle, x, y, width, height, format, type,
                                            texturesFormat, textures);
}

void FrameBuffer::asyncWaitForGpuWithCb(uint64_t eglsync, FenceCompletionCallback cb) {
    mImpl->asyncWaitForGpuWithCb(eglsync, cb);
}

const void* FrameBuffer::getEglDispatch() { return mImpl->getEglDispatch(); }

const void* FrameBuffer::getGles2Dispatch() { return mImpl->getGles2Dispatch(); }

#endif

const FeatureSet& FrameBuffer::getFeatures() const { return mImpl->getFeatures(); }

RepresentativeColorBufferMemoryTypeInfo FrameBuffer::getRepresentativeColorBufferMemoryTypeInfo()
    const {
    return mImpl->getRepresentativeColorBufferMemoryTypeInfo();
}

void FrameBuffer::applyScreenshotBackground(const int width, const int height,
                                            const int numChannels, uint8_t* pixelDataInOut) {
    return mImpl->applyScreenshotBackground(width, height, numChannels, pixelDataInOut);
}

}  // namespace host
}  // namespace gfxstream
