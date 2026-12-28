// Copyright (C) 2018 The Android Open Source Project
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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "frame_buffer.h"

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "gfxstream/common/logging.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/files/PathUtils.h"
#include "gfxstream/host/address_space_graphics.h"
#include "gfxstream/host/color_buffer_interface.h"
#include "gfxstream/host/display_operations.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/file_stream.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/host/guest_operations.h"
#include "gfxstream/host/hwc2.h"
#include "gfxstream/host/mem_stream.h"
#include "gfxstream/host/testing/GLSnapshotTesting.h"
#include "gfxstream/host/testing/GLTestUtils.h"
#include "gfxstream/host/testing/OSWindow.h"
#include "gfxstream/host/testing/SampleApplication.h"
#include "gfxstream/host/testing/ShaderUtils.h"
#include "gfxstream/host/window_operations.h"
#include "gfxstream/strings.h"
#include "gfxstream/system/System.h"
#include "gfxstream/host/address_space_graphics.h"
#include "gfxstream/host/graphics_driver_lock.h"
#include "OpenGLESDispatch/DispatchTables.h"
#include "common/gl_dispatch.h"
#include "common/gles_context.h"
#include "common/gles_pointer.h"
#include "common/object_name_space.h"
#include "common/saveable_texture.h"
#include "gfxstream/host/stream_utils.h"
#include "host/gl/gles2_dec/gles2_opcodes.h"
#undef OP_last
#include "OpenGLESDispatch/DispatchTables.h"
#include "host/gl/color_buffer_gl.h"
#include "host/gl/context_helper.h"
#include "host/gl/emulated_egl_fence_sync.h"
#include "host/gl/emulation_gl.h"
#include "host/gl/gles_version_detector.h"
#include "host/gl/yuv_converter.h"
#include "host/vulkan/trivial_stream.h"
#include "goldfish_vk_marshaling.h"
#include "host/renderControl_dec/renderControl_opcodes.h"
#include "host/vulkan/vk_common_operations.h"
#include "host/vulkan/vk_decoder_global_state.h"
#include "host/vulkan/vulkan_dispatch.h"
#undef OP_last
#include "render_channel_impl.h"
#include "render_control.h"
#include "render_thread.h"
#include "render_thread_info.h"
#include "sync_thread.h"
#include "renderer_impl.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "virtgpu_gfxstream_protocol.h"
#include "virtio_gpu_context.h"
#include "virtio_gpu_format_utils.h"
#include "virtio_gpu_resource.h"
#include "gfxstream/host/address_space_device.h"
#include "render-utils/address_space_operations.h"

#ifdef _MSC_VER
#include "gfxstream/msvc.h"
#else
#include <sys/time.h>
#endif

namespace gfxstream {
namespace host {
namespace {

using gfxstream::host::FeatureSet;
using gfxstream::host::StdioStream;
using gl::EGLDispatch;
using gl::GLESApi_3_0;
using gl::LazyLoadedEGLDispatch;
using gl::LazyLoadedGLESv2Dispatch;

class FrameBufferTest : public ::testing::Test {
  public:
    FrameBufferTest() = default;

  protected:
    static void SetUpTestSuite() {
        ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue())
            << "Failed to configured graphics test environment!";
    }

    void SetUp() override {
        if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
            GTEST_SKIP() << "Skipping GLES test in gles_none test environment.";
        }
        const EGLDispatch* egl = LazyLoadedEGLDispatch::get();
        ASSERT_NE(nullptr, egl);
        ASSERT_NE(nullptr, LazyLoadedGLESv2Dispatch::get());

        bool useHostGpu = shouldUseHostGpu();
        mWindow = createOrGetTestWindow(mXOffset, mYOffset, mWidth, mHeight);
        mUseSubWindow = mWindow != nullptr;

        FeatureSet features = {};
        features.EglOnEgl.setEnabled(!useHostGpu);

        if (mUseSubWindow) {
            ASSERT_NE(nullptr, mWindow->getFramebufferNativeWindow());

            EXPECT_TRUE(
                FrameBuffer::initialize(mWidth, mHeight, features, mUseSubWindow));
            mFb = FrameBuffer::getFB();
            EXPECT_NE(nullptr, mFb);

            mFb->setupSubWindow(
                (FBNativeWindowType)(uintptr_t)
                mWindow->getFramebufferNativeWindow(),
                0, 0,
                mWidth, mHeight, mWidth, mHeight,
                mWindow->getDevicePixelRatio(), 0, false, false);
            mWindow->messageLoop();
        } else {
            gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
            EXPECT_TRUE(
                FrameBuffer::initialize(mWidth, mHeight, features, mUseSubWindow));
            mFb = FrameBuffer::getFB();
            ASSERT_NE(nullptr, mFb);
        }
        EXPECT_EQ(EGL_SUCCESS, egl->eglGetError());

        mRenderThreadInfo = new RenderThreadInfo();
        mRenderThreadInfo->initGl(mFb->getEmulationGl());
    }

    virtual void TearDown() override {
        if (!mFb) {
            return;
        }
        FrameBuffer::finalize();
        mFb = nullptr;

        delete mRenderThreadInfo;
        EXPECT_EQ(EGL_SUCCESS, LazyLoadedEGLDispatch::get()->eglGetError())
                << "FrameBufferTest TearDown found EGL error";
    }

    void saveSnapshot() {
        mSnapshotStream = std::make_unique<MemStream>();
        mSnapshotTextureSaverLoader = std::make_shared<InMemoryTextureSaverLoader>();
        mFb->onSave(mSnapshotStream.get(), mSnapshotTextureSaverLoader);

    }

    void loadSnapshot() {
        // unbind so load will destroy previous objects
        mFb->bindContext(0, 0, 0);

        mSnapshotStream->rewind();
        mFb->onLoad(mSnapshotStream.get(), mSnapshotTextureSaverLoader);

    }

    bool mUseSubWindow = false;
    OSWindow* mWindow = nullptr;
    FrameBuffer* mFb = nullptr;
    RenderThreadInfo* mRenderThreadInfo = nullptr;

    std::unique_ptr<MemStream> mSnapshotStream;
    std::shared_ptr<InMemoryTextureSaverLoader> mSnapshotTextureSaverLoader;

    int mWidth = 256;
    int mHeight = 256;
    int mXOffset= 400;
    int mYOffset= 400;
};

// Tests that framebuffer initialization and finalization works.
TEST_F(FrameBufferTest, FrameBufferBasic) {
}

// Reproduces the spurious "TextureDraw::TextureDraw: GL error=0x500" error logged during
// EmulationGl initialization on ANGLE-on-Lavapipe when GL_NUM_DEVICE_UUIDS_EXT is queried without
// checking the host driver's GL_EXT_memory_object / GL_EXT_semaphore extensions or clearing
// glGetError() (b/593774949).
TEST(FrameBufferInitTest, NoTextureDrawGlError) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment());
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
        GTEST_SKIP() << "Requires a GLES driver.";
    }

    ASSERT_NE(nullptr, LazyLoadedEGLDispatch::get());
    ASSERT_NE(nullptr, LazyLoadedGLESv2Dispatch::get());

    std::mutex logMu;
    std::vector<std::string> errorLogs;
    struct ScopedLogCallbackReset {
        ~ScopedLogCallbackReset() {
            gfxstream::host::SetGfxstreamLogCallback(
                [](gfxstream::host::LogLevel level, const char* file, int line,
                   const char* function, const char* message) {
                    FILE* f = (level <= gfxstream::host::LogLevel::kWarning) ? stderr : stdout;
                    fprintf(f, "%s\n",
                            gfxstream::host::GetDefaultFormattedLog(level, file, line, function,
                                                                    message)
                                .c_str());
                });
        }
    } logCallbackGuard;

    gfxstream::host::SetGfxstreamLogCallback(
        [&](gfxstream::host::LogLevel level, const char* file, int line, const char* function,
            const char* message) {
            const std::string formatted =
                gfxstream::host::GetDefaultFormattedLog(level, file, line, function, message);
            if (level <= gfxstream::host::LogLevel::kError) {
                std::lock_guard<std::mutex> lock(logMu);
                errorLogs.push_back(formatted);
            }
            FILE* f = (level <= gfxstream::host::LogLevel::kWarning) ? stderr : stdout;
            fprintf(f, "%s\n", formatted.c_str());
        });

    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    gfxstream::host::FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());

    const bool initialized = FrameBuffer::initialize(256, 256, features, /*useSubWindow=*/false);
    struct ScopedFrameBufferFinalize {
        bool active = false;
        ~ScopedFrameBufferFinalize() {
            if (active) {
                FrameBuffer::finalize();
            }
        }
    } fbGuard{initialized};
    ASSERT_TRUE(initialized);

    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    ASSERT_NE(nullptr, fb->getEmulationGl());
    {
        auto rti = std::make_unique<RenderThreadInfo>();
        rti->initGl(fb->getEmulationGl());
        const HandleType ctx = fb->createEmulatedEglContext(0, 0, GLESApi_3_0);
        const HandleType surf = fb->createEmulatedEglWindowSurface(0, 16, 16);
        struct ScopedContextCleanup {
            FrameBuffer* fb = nullptr;
            HandleType ctx = 0;
            HandleType surf = 0;
            bool bound = false;
            ~ScopedContextCleanup() {
                if (bound) {
                    EXPECT_TRUE(fb->bindContext(0, 0, 0));
                }
                if (ctx != 0) {
                    fb->destroyEmulatedEglContext(ctx);
                }
                if (surf != 0) {
                    fb->destroyEmulatedEglWindowSurface(surf);
                }
            }
        } ctxGuard{fb, ctx, surf, false};
        ASSERT_NE(0u, ctx);
        ASSERT_NE(0u, surf);
        ASSERT_TRUE(fb->bindContext(ctx, surf, surf));
        ctxGuard.bound = true;

        GLDispatch& hostDispatch = GLEScontext::dispatcher();
        hostDispatch.glGetError();
        const std::string hostExts = getHostExtensionsString(&hostDispatch);
        hostDispatch.glGetError();
        if ((gfxstream::HasExtension(hostExts, "GL_EXT_memory_object") ||
             gfxstream::HasExtension(hostExts, "GL_EXT_semaphore")) &&
            hostDispatch.glGetUnsignedBytei_vEXT != nullptr) {
            GLint numDeviceUuids = 0;
            hostDispatch.glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &numDeviceUuids);
            if (hostDispatch.glGetError() == GL_NO_ERROR && numDeviceUuids == 1) {
                gl::EmulationGl::GlesUuid expectedUuid{};
                hostDispatch.glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, expectedUuid.data());
                if (hostDispatch.glGetError() == GL_NO_ERROR) {
                    EXPECT_EQ(fb->getEmulationGl()->getGlesDeviceUuid(), expectedUuid);
                }
            }
        } else {
            EXPECT_FALSE(fb->getEmulationGl()->getGlesDeviceUuid().has_value());
        }
    }

    {
        std::lock_guard<std::mutex> lock(logMu);
        for (const auto& err : errorLogs) {
            EXPECT_EQ(err.find("TextureDraw::TextureDraw: GL error="), std::string::npos)
                << "Unexpected GL error leaked into TextureDraw initialization: " << err;
        }
    }
}

TEST(EmulationGlDeviceUuidTest, QueryGlesDeviceUuidRespectsHostExtensionsAndDispatch) {
    struct FakeHostGlState {
        std::string extensionsString;
        std::vector<std::string> indexedExtensions;
        std::vector<GLenum> queuedErrors;
        size_t nextErrorIndex = 0;
        GLint numDeviceUuids = 1;
        int numDeviceUuidsQueries = 0;
        GLenum errorOnNumUuids = GL_NO_ERROR;
        GLenum errorOnGetUuid = GL_NO_ERROR;
        gl::EmulationGl::GlesUuid uuid = {0, 1, 2,  3,  4,  5,  6,  7,
                                          8, 9, 10, 11, 12, 13, 14, 15};

        void reset() { *this = FakeHostGlState{}; }
        bool hasPendingErrors() const { return nextErrorIndex < queuedErrors.size(); }
    };

    static FakeHostGlState* sState = nullptr;
    FakeHostGlState state;
    sState = &state;

    GLDispatch& dispatch = GLEScontext::dispatcher();
    struct ScopedHostDispatchOverride {
        decltype(GLDispatch::glGetError) origGetError = GLDispatch::glGetError;
        decltype(GLDispatch::glGetIntegerv) origGetIntegerv = GLDispatch::glGetIntegerv;
        decltype(GLDispatch::glGetString) origGetString = GLDispatch::glGetString;
        decltype(GLDispatch::glGetStringi) origGetStringi = GLDispatch::glGetStringi;
        decltype(GLDispatch::glGetUnsignedBytei_vEXT) origGetUnsignedBytei =
            GLDispatch::glGetUnsignedBytei_vEXT;

        ~ScopedHostDispatchOverride() {
            GLDispatch::glGetError = origGetError;
            GLDispatch::glGetIntegerv = origGetIntegerv;
            GLDispatch::glGetString = origGetString;
            GLDispatch::glGetStringi = origGetStringi;
            GLDispatch::glGetUnsignedBytei_vEXT = origGetUnsignedBytei;
            sState = nullptr;
        }
    } dispatchGuard;

    auto fakeGetError = []() -> GLenum {
        if (sState->nextErrorIndex < sState->queuedErrors.size()) {
            return sState->queuedErrors[sState->nextErrorIndex++];
        }
        return GL_NO_ERROR;
    };
    auto fakeGetIntegerv = [](GLenum pname, GLint* data) {
        if (pname == GL_NUM_EXTENSIONS) {
            *data = static_cast<GLint>(sState->indexedExtensions.size());
        } else if (pname == GL_NUM_DEVICE_UUIDS_EXT) {
            ++sState->numDeviceUuidsQueries;
            *data = sState->numDeviceUuids;
            if (sState->errorOnNumUuids != GL_NO_ERROR) {
                sState->queuedErrors.push_back(sState->errorOnNumUuids);
            }
        }
    };
    auto fakeGetString = [](GLenum name) -> const GLubyte* {
        if (name == GL_EXTENSIONS) {
            return reinterpret_cast<const GLubyte*>(sState->extensionsString.c_str());
        }
        return nullptr;
    };
    auto fakeGetStringi = [](GLenum name, GLint index) -> const GLubyte* {
        if (name == GL_EXTENSIONS && index >= 0 &&
            static_cast<size_t>(index) < sState->indexedExtensions.size()) {
            return reinterpret_cast<const GLubyte*>(sState->indexedExtensions[index].c_str());
        }
        return nullptr;
    };
    auto fakeGetUnsignedBytei = [](GLenum target, GLuint index, GLubyte* data) {
        if (target == GL_DEVICE_UUID_EXT && index == 0) {
            memcpy(data, sState->uuid.data(), sState->uuid.size());
            if (sState->errorOnGetUuid != GL_NO_ERROR) {
                sState->queuedErrors.push_back(sState->errorOnGetUuid);
            }
        }
    };

    GLDispatch::glGetError = fakeGetError;
    GLDispatch::glGetIntegerv = fakeGetIntegerv;
    GLDispatch::glGetString = fakeGetString;
    GLDispatch::glGetStringi = fakeGetStringi;
    GLDispatch::glGetUnsignedBytei_vEXT = fakeGetUnsignedBytei;

    // Positive path: GL_EXT_memory_object advertised via glGetString.
    state.extensionsString = "GL_OES_EGL_image GL_EXT_memory_object";
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), state.uuid);
    EXPECT_EQ(1, state.numDeviceUuidsQueries);
    EXPECT_FALSE(state.hasPendingErrors());

    // Positive path: GL_EXT_semaphore advertised via glGetStringi with a stale prior error.
    state.reset();
    state.indexedExtensions = {"GL_OES_EGL_image", "GL_EXT_semaphore"};
    state.queuedErrors = {GL_INVALID_OPERATION};
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), state.uuid);
    EXPECT_EQ(1, state.numDeviceUuidsQueries);
    EXPECT_FALSE(state.hasPendingErrors());

    // Negative path: prefix-only extensions must not match or query GL_NUM_DEVICE_UUIDS_EXT.
    state.reset();
    state.extensionsString = "GL_EXT_memory_object_fd GL_EXT_semaphore_fd";
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), std::nullopt);
    EXPECT_EQ(0, state.numDeviceUuidsQueries);

    // Negative path: missing host glGetUnsignedBytei_vEXT pointer must not yield a zeroed UUID.
    state.reset();
    state.extensionsString = "GL_EXT_memory_object";
    GLDispatch::glGetUnsignedBytei_vEXT = nullptr;
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), std::nullopt);
    EXPECT_EQ(0, state.numDeviceUuidsQueries);
    GLDispatch::glGetUnsignedBytei_vEXT = fakeGetUnsignedBytei;

    // Negative path: multiple reported UUIDs are ignored.
    state.reset();
    state.extensionsString = "GL_EXT_memory_object";
    state.numDeviceUuids = 2;
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), std::nullopt);

    // Negative path: GL errors from either query suppress the UUID and are cleared.
    state.reset();
    state.extensionsString = "GL_EXT_memory_object";
    state.errorOnNumUuids = GL_INVALID_ENUM;
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), std::nullopt);
    EXPECT_FALSE(state.hasPendingErrors());

    state.reset();
    state.extensionsString = "GL_EXT_memory_object";
    state.errorOnGetUuid = GL_INVALID_VALUE;
    EXPECT_EQ(gl::EmulationGl::queryGlesDeviceUuid(dispatch), std::nullopt);
    EXPECT_FALSE(state.hasPendingErrors());
}

// Tests the creation of a single color buffer for the framebuffer.
TEST_F(FrameBufferTest, CreateColorBuffer) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    // FramBuffer::finalize handles color buffer destruction here
}

// Tests both creation and closing a color buffer.
TEST_F(FrameBufferTest, CreateCloseColorBuffer) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    mFb->closeColorBuffer(handle);
}

// Tests create, open, and close color buffer.
TEST_F(FrameBufferTest, CreateOpenCloseColorBuffer) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));
    mFb->closeColorBuffer(handle);
}

// Tests that the color buffer can be update with a test pattern and that
// the test pattern can be read back from the color buffer.
TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forRead.data(),
                         forRead.size());

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(), forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_BGRA8888) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::B8G8R8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::B8G8R8A8_UNORM,
                           forUpdate.data());

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::B8G8R8A8_UNORM,
                         forRead.data(), forRead.size());

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(), forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_ReadYUV420) {
    HandleType handle = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::YV21);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead = createTestPatternRGBA8888(mWidth, mHeight);
    memset(forRead.data(), 0x0, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));
    memset(forRead.data(), 0xff, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_ReadNV12) {
    HandleType handle = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::NV12);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead = createTestPatternRGBA8888(mWidth, mHeight);
    memset(forRead.data(), 0x0, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));
    memset(forRead.data(), 0xff, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_ReadNV12TOYUV420) {
    // nv12
    mWidth = 8;
    mHeight = 8;
    HandleType handle_nv12 = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::NV12);
    EXPECT_NE((HandleType)0, handle_nv12);
    EXPECT_EQ(0, mFb->openColorBuffer(handle_nv12));

    uint8_t forUpdate[] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                           1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                           1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                           1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                           2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3,
                           2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3};

    uint8_t golden[] = {
            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
            3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    };

    mFb->updateColorBuffer(handle_nv12, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate);

    // yuv420
    HandleType handle_yuv420 = mFb->createColorBuffer(
            mWidth, mHeight, GfxstreamFormat::YV21);
    EXPECT_NE((HandleType)0, handle_yuv420);
    EXPECT_EQ(0, mFb->openColorBuffer(handle_yuv420));

    uint32_t textures[2] = {1, 2};

    mFb->swapTexturesAndUpdateColorBuffer(handle_nv12, 0, 0, mWidth, mHeight,
                                          GL_RGBA, GL_UNSIGNED_BYTE,
                                          FRAMEWORK_FORMAT_NV12, textures);
    mFb->swapTexturesAndUpdateColorBuffer(handle_yuv420, 0, 0, mWidth, mHeight,
                                          GL_RGBA, GL_UNSIGNED_BYTE,
                                          FRAMEWORK_FORMAT_NV12, textures);

    uint8_t forRead[sizeof(golden)];
    memset(forRead, 0x0, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle_yuv420, 0, 0, mWidth, mHeight, forRead,
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(
            ImageMatches(mWidth, mHeight * 3 / 2, 1, mWidth, golden, forRead));

    mFb->closeColorBuffer(handle_nv12);
    mFb->closeColorBuffer(handle_yuv420);
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_ReadYV12) {
    mWidth = 20 * 16;
    HandleType handle = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::YV12);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead = createTestPatternRGBA8888(mWidth, mHeight);
    memset(forRead.data(), 0x0, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));
    memset(forRead.data(), 0xff, mWidth * mHeight * 3 / 2);
    mFb->readColorBufferYUV(handle, 0, 0, mWidth, mHeight, forRead.data(),
                            mWidth * mHeight * 3 / 2);

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, ColorBufferGlReplaceContentsRejectsUndersizedBuffer) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    // 100x100 YV12 requires 16-byte (or 32-byte under minigbm) luma/chroma row alignment
    // (>= 17,600 bytes), whereas an unaligned 4:2:0 buffer is only 15,000 bytes (b/511631253).
    constexpr uint32_t kYv12Width = 100;
    constexpr uint32_t kYv12Height = 100;
    gl::YUVConverter yv12Converter(kYv12Width, kYv12Height, GfxstreamFormat::YV12);
    const uint32_t yv12NeededBytes = yv12Converter.getDataSize();
    constexpr size_t kUnalignedYv12Bytes = kYv12Width * kYv12Height * 3 / 2;
    EXPECT_GT(yv12NeededBytes, kUnalignedYv12Bytes);

    // P010 uses 2 bytes per sample (3 * w * h bytes total).
    gl::YUVConverter p010Converter(16, 16, GfxstreamFormat::P010);
    EXPECT_EQ(p010Converter.getDataSize(), 16u * 16u * 3u);

    auto yv12Cb = mFb->getEmulationGl()->createColorBuffer(
        kYv12Width, kYv12Height, GfxstreamFormat::YV12, /*handle=*/1001);
    ASSERT_NE(nullptr, yv12Cb);

    std::vector<uint8_t> undersizedBuf(kUnalignedYv12Bytes, 0);
    EXPECT_FALSE(yv12Cb->replaceContents(undersizedBuf.data(), undersizedBuf.size()));

    std::vector<uint8_t> fullBuf(yv12NeededBytes, 0);
    EXPECT_TRUE(yv12Cb->replaceContents(fullBuf.data(), fullBuf.size()));
}

TEST_F(FrameBufferTest, YuvConverterHandlesNv21AndRejectsUnsupportedFormats) {
    // NV21 (0x18) is supported end-to-end by YUVConverter (packed 4:2:0, 1.5 bytes/pixel).
    gl::YUVConverter nv21Converter(16, 16, GfxstreamFormat::NV21);
    EXPECT_EQ(nv21Converter.getDataSize(), 16u * 16u * 3u / 2u);

    // Unsupported formats (e.g. out-of-range enum or P210, which is not yet wired into
    // YUVConverter::getYUVOffsets) must fail cleanly without aborting or triggering UB.
    const GfxstreamFormat unsupportedFormats[] = {
        GfxstreamFormat::P210,
        static_cast<GfxstreamFormat>(0xFF),
    };
    EXPECT_FALSE(IsYuvFormat(static_cast<GfxstreamFormat>(0xFF)));
    EXPECT_FALSE(IsInterleavedChromaYuvFormat(static_cast<GfxstreamFormat>(0xFF)));
    EXPECT_EQ(ToString(static_cast<GfxstreamFormat>(0xFF)), "UNKNOWN");
    for (GfxstreamFormat format : unsupportedFormats) {
        gl::YUVConverter converter(16, 16, format);
        EXPECT_EQ(converter.getDataSize(), 0u);
        std::vector<uint8_t> buf(16 * 16 * 4, 0);
        EXPECT_FALSE(converter.readPixels(buf.data(), buf.size()));
    }

    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    // Valid-to-invalid transition on an initialized YUVConverter must fail without
    // corrupting its format/state or breaking subsequent valid conversions.
    {
        gl::RecursiveScopedContextBind context(
            mFb->getEmulationGl()->getPbufferSurfaceContextHelper());
        ASSERT_TRUE(context.isOk());
        gl::YUVConverter conv(16, 16, GfxstreamFormat::YV12);
        const uint32_t expectedSize = conv.getDataSize();
        ASSERT_GT(expectedSize, 0u);
        std::vector<char> yv12Chars(expectedSize, 0x40);
        std::vector<char> p210Chars(16 * 16 * 4, 0x20);
        ASSERT_TRUE(conv.drawConvertFromFormat(
            GfxstreamFormat::YV12, 0, 0, 16, 16, yv12Chars.data()));
        EXPECT_FALSE(conv.drawConvertFromFormat(
            GfxstreamFormat::P210, 0, 0, 16, 16, p210Chars.data()));
        EXPECT_EQ(conv.getDataSize(), expectedSize);
        EXPECT_TRUE(conv.drawConvertFromFormat(
            GfxstreamFormat::YV12, 0, 0, 16, 16, yv12Chars.data()));
    }

    // Verify ColorBufferGl accepts YV12/NV21 and rejects unsupported P210 without aborting.
    auto yv12Cb = mFb->getEmulationGl()->createColorBuffer(
        16, 16, GfxstreamFormat::YV12, /*handle=*/1002);
    ASSERT_NE(nullptr, yv12Cb);
    gl::YUVConverter yv12Converter(16, 16, GfxstreamFormat::YV12);
    std::vector<uint8_t> yv12Buf(yv12Converter.getDataSize(), 0x40);
    EXPECT_TRUE(yv12Cb->replaceContents(yv12Buf.data(), yv12Buf.size()));

    auto p210Cb = mFb->getEmulationGl()->createColorBuffer(
        16, 16, GfxstreamFormat::P210, /*handle=*/1003);
    ASSERT_NE(nullptr, p210Cb);
    std::vector<uint8_t> buf(16 * 16 * 4, 0);
    EXPECT_FALSE(p210Cb->replaceContents(buf.data(), buf.size()));
    EXPECT_FALSE(p210Cb->subUpdate(0, 0, 16, 16, GfxstreamFormat::P210, buf.data()));
    std::vector<uint8_t> out;
    EXPECT_FALSE(p210Cb->readContents(&out));

    auto nv21Cb = mFb->getEmulationGl()->createColorBuffer(
        16, 16, GfxstreamFormat::NV21, /*handle=*/1004);
    ASSERT_NE(nullptr, nv21Cb);
    std::vector<uint8_t> nv21Buf(16 * 16 * 3 / 2, 0x80);
    EXPECT_TRUE(nv21Cb->replaceContents(nv21Buf.data(), nv21Buf.size()));
}

TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_RGB888ReadAsRGBA) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    constexpr uint32_t kW = 16;
    constexpr uint32_t kH = 16;
    HandleType handle = mFb->createColorBuffer(kW, kH, GfxstreamFormat::R8G8B8_UNORM);
    ASSERT_NE((HandleType)0, handle);
    ASSERT_EQ(0, mFb->openColorBuffer(handle));

    std::vector<uint8_t> rgbIn(kW * kH * 3);
    for (size_t i = 0; i < kW * kH; ++i) {
        rgbIn[i * 3 + 0] = 0x22;
        rgbIn[i * 3 + 1] = 0x66;
        rgbIn[i * 3 + 2] = 0xCC;
    }
    mFb->updateColorBuffer(handle, 0, 0, kW, kH, GfxstreamFormat::R8G8B8_UNORM, rgbIn.data());

    // Read back as RGBA, BGRA, and RGB888 to verify both cross-format probing
    // and that PixelReadFormats caches each (source, output) format pair separately.
    std::vector<uint8_t> rgbaOut(kW * kH * 4, 0);
    mFb->readColorBuffer(handle, 0, 0, kW, kH, GfxstreamFormat::R8G8B8A8_UNORM, rgbaOut.data(),
                         rgbaOut.size());
    EXPECT_EQ(rgbaOut[0], 0x22);
    EXPECT_EQ(rgbaOut[1], 0x66);
    EXPECT_EQ(rgbaOut[2], 0xCC);
    EXPECT_EQ(rgbaOut[3], 0xFF);

    std::vector<uint8_t> bgraOut(kW * kH * 4, 0);
    mFb->readColorBuffer(handle, 0, 0, kW, kH, GfxstreamFormat::B8G8R8A8_UNORM, bgraOut.data(),
                         bgraOut.size());
    EXPECT_EQ(bgraOut[0], 0xCC);
    EXPECT_EQ(bgraOut[1], 0x66);
    EXPECT_EQ(bgraOut[2], 0x22);
    EXPECT_EQ(bgraOut[3], 0xFF);

    std::vector<uint8_t> rgbOut(kW * kH * 3, 0);
    mFb->readColorBuffer(handle, 0, 0, kW, kH, GfxstreamFormat::R8G8B8_UNORM, rgbOut.data(),
                         rgbOut.size());
    EXPECT_EQ(rgbOut[0], 0x22);
    EXPECT_EQ(rgbOut[1], 0x66);
    EXPECT_EQ(rgbOut[2], 0xCC);

    mFb->closeColorBuffer(handle);
}

// bug: 110105029
// Tests that color buffer updates should not fail if there is a format change.
// Needed to accomodate format-changing behavior from the guest gralloc.
TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_FormatChange) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forRead.data(),
                         forRead.size());

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(),
                             forRead.data()));

    mFb->closeColorBuffer(handle);
}

// Regression test for b/462496183: ensure compatibility with older guests that
// are not using virtio gpu and are instead still using GLenums for format params.
TEST_F(FrameBufferTest, CreateOpenUpdateCloseColorBuffer_RGB565) {
    constexpr const uint32_t kWidth = 1024;
    constexpr const uint32_t kHeight = 1024;

    HandleType colorBufferHandle =
        mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::R5G6B5_UNORM);
    ASSERT_THAT(colorBufferHandle, ::testing::Ne(0));

    for (int i = 0; i < 10; i++) {
        constexpr const uint32_t kBpp = 2;
        std::vector<uint8_t> buffer(kWidth * kHeight * kBpp);

        mFb->readColorBufferDeprecated(colorBufferHandle, 0, 0, kWidth, kHeight,
                                       GL_RGB, GL_UNSIGNED_SHORT_5_6_5, buffer.data(),
                                       buffer.size());
        mFb->updateColorBufferDeprecated(colorBufferHandle, 0, 0, kWidth, kHeight,
                                         GL_RGB, GL_UNSIGNED_SHORT_5_6_5, buffer.data());
    }

    mFb->closeColorBuffer(colorBufferHandle);
}

TEST_F(FrameBufferTest, ReadColorBufferDeprecatedRejectsUndersizedBuffer) {
    HandleType handle = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                           forUpdate.data());

    const size_t fullBytes = static_cast<size_t>(mWidth) * mHeight * 4;
    const size_t smallBytes = 16;
    constexpr uint8_t kSentinel = 0xAA;
    std::vector<uint8_t> bufWithGuard(fullBytes, kSentinel);

    // Passing pixelsSize smaller than width * height * bpp must not write past pixelsSize
    // (b/288556299).
    mFb->readColorBufferDeprecated(handle, 0, 0, mWidth, mHeight, GL_RGBA, GL_UNSIGNED_BYTE,
                                   bufWithGuard.data(), smallBytes);

    for (size_t i = smallBytes; i < bufWithGuard.size(); ++i) {
        ASSERT_EQ(kSentinel, bufWithGuard[i]) << "OOB write at byte " << i;
    }

    mFb->closeColorBuffer(handle);
}

// Tests obtaining EGL configs from FrameBuffer.
TEST_F(FrameBufferTest, Configs) {
    EGLint numConfigs = 0;
    EGLint numAttribs = 0;
    mFb->getNumConfigs(&numConfigs, &numAttribs);
    EXPECT_GE(numConfigs, 0);

    std::vector<GLuint> buffer((numConfigs + 1) * numAttribs, 0);
    mFb->getConfigs(buffer.size(), buffer.data());
}

// Tests creating GL context from FrameBuffer.
TEST_F(FrameBufferTest, CreateEmulatedEglContext) {
    HandleType handle = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    EXPECT_NE((HandleType)0, handle);
}

// Tests creating window surface from FrameBuffer.
TEST_F(FrameBufferTest, CreateEmulatedEglWindowSurface) {
    HandleType handle = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_NE((HandleType)0, handle);
}

// Tests eglMakeCurrent from FrameBuffer.
TEST_F(FrameBufferTest, CreateBindEmulatedEglContext) {
    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_TRUE(mFb->bindContext(context, surface, surface));
}

// A basic blit test that simulates what the guest system does in one pass
// of draw + eglSwapBuffers:
// 1. Draws in OpenGL with glClear.
// 2. Calls flushEmulatedEglWindowSurfaceColorBuffer(), which is the "backing operation" of
// ANativeWindow::queueBuffer in the guest.
// 3. Calls post() with the resulting color buffer, the backing operation of fb device "post"
// in the guest.
TEST_F(FrameBufferTest, BasicBlit) {
    auto gl = LazyLoadedGLESv2Dispatch::get();

    HandleType colorBuffer =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);

    EXPECT_TRUE(mFb->bindContext(context, surface, surface));
    EXPECT_TRUE(mFb->setEmulatedEglWindowSurfaceColorBuffer(surface, colorBuffer));

    float colors[3][4] = {
        { 1.0f, 0.0f, 0.0f, 1.0f},
        { 0.0f, 1.0f, 0.0f, 1.0f},
        { 0.0f, 0.0f, 1.0f, 1.0f},
    };

    for (int i = 0; i < 3; i++) {
        float* color = colors[i];

        gl->glClearColor(color[0], color[1], color[2], color[3]);
        gl->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        mFb->flushEmulatedEglWindowSurfaceColorBuffer(surface);

        TestTexture targetBuffer =
            createTestTextureRGBA8888SingleColor(
                mWidth, mHeight, color[0], color[1], color[2], color[3]);

        TestTexture forRead =
            createTestTextureRGBA8888SingleColor(
                mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);

        mFb->readColorBuffer(colorBuffer, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                             forRead.data(), forRead.size());

        EXPECT_TRUE(
            ImageMatches(
                mWidth, mHeight, 4, mWidth,
                targetBuffer.data(), forRead.data()));

        if (mUseSubWindow) {
            mFb->post(colorBuffer);
            mWindow->messageLoop();
        }
    }

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->closeColorBuffer(colorBuffer);
    mFb->closeColorBuffer(colorBuffer);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Tests that snapshot works with an empty FrameBuffer.
TEST_F(FrameBufferTest, SnapshotSmokeTest) {
    saveSnapshot();
    loadSnapshot();
}

// Tests that the snapshot restores the clear color state, by changing the clear
// color in between save and load. If this fails, it means failure to restore a
// number of different states from GL contexts.
TEST_F(FrameBufferTest, SnapshotPreserveColorClear) {
    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_TRUE(mFb->bindContext(context, surface, surface));

    auto gl = LazyLoadedGLESv2Dispatch::get();
    gl->glClearColor(1, 1, 1, 1);
    gl->glClear(GL_COLOR_BUFFER_BIT);
    EXPECT_TRUE(compareGlobalGlFloatv(gl, GL_COLOR_CLEAR_VALUE, {1, 1, 1, 1}));

    saveSnapshot();

    gl->glClearColor(0.5, 0.5, 0.5, 0.5);
    EXPECT_TRUE(compareGlobalGlFloatv(gl, GL_COLOR_CLEAR_VALUE,
                                      {0.5, 0.5, 0.5, 0.5}));

    loadSnapshot();
    EXPECT_TRUE(mFb->bindContext(context, surface, surface));

    EXPECT_TRUE(compareGlobalGlFloatv(gl, GL_COLOR_CLEAR_VALUE, {1, 1, 1, 1}));
}

class ScopedGlFinishCounter {
   public:
    explicit ScopedGlFinishCounter(gl::GLESv2Dispatch* dispatch)
        : mDispatch(dispatch), mPrev(dispatch->glFinish) {
        sActiveOrig = mPrev;
        sCalls.store(0, std::memory_order_relaxed);
        mDispatch->glFinish = &OnGlFinish;
    }
    ~ScopedGlFinishCounter() {
        mDispatch->glFinish = mPrev;
        sActiveOrig = nullptr;
    }
    int calls() const { return sCalls.load(std::memory_order_relaxed); }

   private:
    static void KHRONOS_APIENTRY OnGlFinish() {
        sCalls.fetch_add(1, std::memory_order_relaxed);
        if (sActiveOrig) {
            sActiveOrig();
        }
    }

    gl::GLESv2Dispatch* mDispatch;
    gl::glFinish_t mPrev;
    static inline gl::glFinish_t sActiveOrig = nullptr;
    static inline std::atomic<int> sCalls{0};
};

TEST_F(FrameBufferTest, SnapshotLoadDefersFinishBeforeSnapshotUntilContextBound) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585979583).";
    }

    constexpr uint64_t kTestPuid = 42ULL;
    mFb->createGraphicsProcessResources(kTestPuid);
    mRenderThreadInfo->setPuid(kTestPuid);
    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    ASSERT_TRUE(mFb->bindContext(ctx, surface, surface));

    MemStream threadStream1;
    saveSnapshot();
    mRenderThreadInfo->onSave(&threadStream1);

    loadSnapshot();
    // Wait for background texture restore (runs on its own auxiliary context) to clear
    // m_textureMap without binding this idle render thread's GL context.
    mSnapshotTextureSaverLoader->join();
    threadStream1.rewind();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&threadStream1));
    ASSERT_TRUE(mRenderThreadInfo->m_glInfo.has_value());
    EXPECT_TRUE(mRenderThreadInfo->m_glInfo->m_needsContextBindFromLoad);

    // Simulate a second snapshot save while this render thread is still idle (no GL command has
    // triggered postLoadRefreshCurrentContextSurfacePtrs() / eglMakeCurrent yet): glFinish() must
    // not be dispatched until the context is actually bound.
    ASSERT_EQ(&gl::s_gles2, LazyLoadedGLESv2Dispatch::get());
    {
        ScopedGlFinishCounter finishCounter(&gl::s_gles2);
        mRenderThreadInfo->m_glInfo->finishBeforeSnapshot();
        EXPECT_EQ(0, finishCounter.calls());
    }

    // Also verify deferred handles survive onSave() when smart pointers are not populated yet.
    mRenderThreadInfo->m_glInfo->currContext.reset();
    mRenderThreadInfo->m_glInfo->currDrawSurf.reset();
    mRenderThreadInfo->m_glInfo->currReadSurf.reset();

    MemStream threadStream2;
    saveSnapshot();
    mRenderThreadInfo->onSave(&threadStream2);

    // Reload the second snapshot and verify the deferred context/surface handles were preserved.
    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    threadStream2.rewind();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&threadStream2));
    mRenderThreadInfo->postLoadRefreshCurrentContextSurfacePtrs();
    EXPECT_FALSE(mRenderThreadInfo->m_glInfo->m_needsContextBindFromLoad);
    ASSERT_NE(nullptr, mRenderThreadInfo->m_glInfo->currContext);
    EXPECT_EQ(ctx, mRenderThreadInfo->m_glInfo->currContext->getHndl());
    ASSERT_NE(nullptr, mRenderThreadInfo->m_glInfo->currDrawSurf);
    EXPECT_EQ(surface, mRenderThreadInfo->m_glInfo->currDrawSurf->getHndl());

    // Once bound, finishBeforeSnapshot() must dispatch glFinish() again.
    {
        ScopedGlFinishCounter finishCounter(&gl::s_gles2);
        mRenderThreadInfo->m_glInfo->finishBeforeSnapshot();
        EXPECT_EQ(1, finishCounter.calls());
    }

    ASSERT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
    mRenderThreadInfo->setPuid(0);
    mFb->removeGraphicsProcessResources(kTestPuid);
}

TEST_F(FrameBufferTest, SnapshotLoadFailedContextBindUpdatesPendingState) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585979583).";
    }

    constexpr uint64_t kTestPuid = 42ULL;
    constexpr HandleType kMissingHandle = 0xDEADBEEFu;
    mFb->createGraphicsProcessResources(kTestPuid);
    mRenderThreadInfo->setPuid(kTestPuid);
    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);

    auto writeGlThreadStream = [](MemStream* s, HandleType c, HandleType d, HandleType r) {
        s->putBe32(c);
        s->putBe32(d);
        s->putBe32(r);
        s->putBe32(0);  // empty m_contextSet
        s->putBe32(0);  // empty m_windowSet
        s->putBe64(kTestPuid);
        s->putBe64(0);  // obsolete syncThreadAlias
        s->rewind();
    };

    auto& glInfo = *mRenderThreadInfo->m_glInfo;

    // 1. Unresolved context handle (ctx == 0) with valid surfaces: bind fails, pending load bind
    //    and stale *HandleFromLoad values are cleared so a later onSave() writes 0 for ctx.
    MemStream badCtxStream;
    writeGlThreadStream(&badCtxStream, kMissingHandle, surface, surface);
    ASSERT_TRUE(glInfo.onLoad(&badCtxStream));
    glInfo.postLoadRefreshCurrentContextSurfacePtrs();
    EXPECT_FALSE(glInfo.m_needsContextBindFromLoad);
    EXPECT_EQ(nullptr, glInfo.currContext);
    EXPECT_EQ((HandleType)0, glInfo.currContextHandleFromLoad);
    EXPECT_EQ((HandleType)0, glInfo.currDrawSurfHandleFromLoad);
    EXPECT_EQ((HandleType)0, glInfo.currReadSurfHandleFromLoad);
    MemStream resavedBadCtx;
    glInfo.onSave(&resavedBadCtx);
    resavedBadCtx.rewind();
    EXPECT_EQ((HandleType)0, resavedBadCtx.getBe32());

    // 2. Valid context handle (ctx != 0) with unresolved surfaces: bind fails, guard remains set
    //    and finishBeforeSnapshot() continues to skip glFinish().
    MemStream badSurfStream;
    writeGlThreadStream(&badSurfStream, ctx, kMissingHandle, kMissingHandle);
    ASSERT_TRUE(glInfo.onLoad(&badSurfStream));
    glInfo.postLoadRefreshCurrentContextSurfacePtrs();
    EXPECT_TRUE(glInfo.m_needsContextBindFromLoad);
    ASSERT_NE(nullptr, glInfo.currContext);
    EXPECT_EQ(ctx, glInfo.currContextHandleFromLoad);
    EXPECT_EQ(kMissingHandle, glInfo.currDrawSurfHandleFromLoad);
    {
        ScopedGlFinishCounter finishCounter(&gl::s_gles2);
        glInfo.finishBeforeSnapshot();
        EXPECT_EQ(0, finishCounter.calls());
    }

    ASSERT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
    mRenderThreadInfo->setPuid(0);
    mFb->removeGraphicsProcessResources(kTestPuid);
}

// Tests that snapshot works to save the state of a single ColorBuffer; we
// upload a test pattern to the ColorBuffer, take a snapshot, load it, and
// verify that the contents are the same.
TEST_F(FrameBufferTest, SnapshotSingleColorBuffer) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    saveSnapshot();
    loadSnapshot();

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forRead.data(),
                         forRead.size());

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(), forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, SnapshotBackToBackColorBufferPreservesPixels) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, handle);
    ASSERT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture expected = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                           expected.data());

    saveSnapshot();
    loadSnapshot();

    // Save again before reading the loaded ColorBuffer: interrupt/join the background loader so
    // GlobalNameSpace::m_textureMap is cleared cleanly while retaining the loader so
    // SaveableTexture::onSave() -> touch() can lazily restore untouched textures.
    auto firstLoader = mSnapshotTextureSaverLoader;
    firstLoader->interrupt();
    firstLoader->join();
    saveSnapshot();
    firstLoader.reset();

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    TestTexture actual =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                         actual.data(), actual.size());
    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, expected.data(), actual.data()));

    // After restore() frees m_levelData/m_loader and marks the texture dirty, a subsequent save
    // (with the previous loader released) must still read back identical pixels from the GPU.
    saveSnapshot();
    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    TestTexture actualAfterRestore =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                         actualAfterRestore.data(), actualAfterRestore.size());
    EXPECT_TRUE(
        ImageMatches(mWidth, mHeight, 4, mWidth, expected.data(), actualAfterRestore.data()));

    mFb->closeColorBuffer(handle);
}

TEST(SaveableTextureTest, RestoreAndOnSaveSafeWhenLoaderNullOrExpired) {
    // Expired/unretained loader: invokes loader once, releases captured closure, and serializes
    // m_target = 0 instead of asserting or dereferencing an empty m_levelData.
    int loaderCalls = 0;
    auto token = std::make_shared<int>(1);
    std::weak_ptr<int> weakToken = token;
    SaveableTexture expiredTex(
        nullptr, [&loaderCalls, captured = std::move(token)](SaveableTexture*) { ++loaderCalls; });
    EXPECT_FALSE(weakToken.expired());

    MemStream expiredStream;
    expiredTex.onSave(&expiredStream);
    EXPECT_EQ(1, loaderCalls);
    EXPECT_TRUE(weakToken.expired());
    EXPECT_TRUE(expiredTex.isDirty());

    // Repeated restore() and onSave() calls after m_loader is cleared must remain safe no-ops.
    expiredTex.restore();
    EXPECT_EQ(1, loaderCalls);
    MemStream secondStream;
    expiredTex.onSave(&secondStream);
    secondStream.rewind();
    EXPECT_EQ(0u, secondStream.getBe32());

    // Null loader must also be handled cleanly without aborting.
    SaveableTexture nullLoaderTex(nullptr, SaveableTexture::loader_t{});
    MemStream nullStream;
    nullLoaderTex.onSave(&nullStream);
    nullLoaderTex.restore();
    EXPECT_TRUE(nullLoaderTex.isDirty());
    EXPECT_FALSE(nullLoaderTex.hasCpuData());
    nullStream.rewind();
    EXPECT_EQ(0u, nullStream.getBe32());
}

TEST_F(FrameBufferTest, SaveableTextureRestoreReleasesCpuDataAndLoader) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    ASSERT_TRUE(mFb->bindContext(ctx, surface, surface));

    MemStream texStream;
    constexpr uint32_t kDim = 2;
    texStream.putBe32(GL_TEXTURE_2D);
    texStream.putBe32(kDim);
    texStream.putBe32(kDim);
    texStream.putBe32(0);  // depth
    texStream.putBe32(GL_RGBA);
    texStream.putBe32(GL_RGBA);
    texStream.putBe32(GL_UNSIGNED_BYTE);
    texStream.putBe32(0);  // border
    texStream.putBe32(0);  // texStorageLevels
    texStream.putBe32(0);  // maxMipmapLevel
    texStream.putBe32(kDim);
    texStream.putBe32(kDim);
    const std::vector<unsigned char> pixels(kDim * kDim * 4, 0xAB);
    saveBuffer(&texStream, pixels);
    texStream.putBe32(0);  // empty m_texParam
    texStream.rewind();

    GlobalNameSpace globalNameSpace;
    auto token = std::make_shared<int>(1);
    std::weak_ptr<int> weakToken = token;
    bool hadCpuDataAfterLoad = false;
    {
        SaveableTexture tex(&globalNameSpace, [&texStream, &hadCpuDataAfterLoad,
                                               captured = std::move(token)](SaveableTexture* self) {
            self->loadFromStream(&texStream);
            hadCpuDataAfterLoad = self->hasCpuData();
        });
        EXPECT_FALSE(weakToken.expired());
        EXPECT_FALSE(tex.hasCpuData());
        EXPECT_FALSE(tex.isDirty());

        tex.touch();
        EXPECT_TRUE(hadCpuDataAfterLoad);
        EXPECT_NE(0u, tex.getGlobalName());
        EXPECT_TRUE(weakToken.expired());
        EXPECT_FALSE(tex.hasCpuData());
        EXPECT_TRUE(tex.isDirty());
    }

    ASSERT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// bug: 111360779
// Tests that the ColorBuffer is successfully updated even if a reformat happens
// on restore; the reformat may mess up the texture restore logic.
// In ColorBuffer::subUpdate, this test is known to fail if touch() is moved after the
// reformat.
TEST_F(FrameBufferTest, SnapshotColorBufferSubUpdateRestore) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);

    saveSnapshot();
    loadSnapshot();

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forRead.data(),
                         forRead.size());

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(), forRead.data()));

    mFb->closeColorBuffer(handle);
}

// Tests rate of draw calls with no guest/host communication, but with translator.
static constexpr uint32_t kDrawCallLimit = 50000;

TEST_F(FrameBufferTest, DrawCallRate) {
    HandleType colorBuffer =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);

    EXPECT_TRUE(mFb->bindContext(context, surface, surface));
    EXPECT_TRUE(mFb->setEmulatedEglWindowSurfaceColorBuffer(surface, colorBuffer));

    auto gl = LazyLoadedGLESv2Dispatch::get();

    constexpr char vshaderSrc[] = R"(#version 300 es
    precision highp float;

    layout (location = 0) in vec2 pos;
    layout (location = 1) in vec3 color;

    uniform mat4 transform;

    out vec3 color_varying;

    void main() {
        gl_Position = transform * vec4(pos, 0.0, 1.0);
        color_varying = (transform * vec4(color, 1.0)).xyz;
    }
    )";
    constexpr char fshaderSrc[] = R"(#version 300 es
    precision highp float;

    in vec3 color_varying;

    out vec4 fragColor;

    void main() {
        fragColor = vec4(color_varying, 1.0);
    }
    )";

    GLuint program = compileAndLinkShaderProgram(vshaderSrc, fshaderSrc);

    GLint transformLoc = gl->glGetUniformLocation(program, "transform");

    struct VertexAttributes {
        float position[2];
        float color[3];
    };

    const VertexAttributes vertexAttrs[] = {
        { { -0.5f, -0.5f,}, { 0.2, 0.1, 0.9, }, },
        { { 0.5f, -0.5f,}, { 0.8, 0.3, 0.1,}, },
        { { 0.0f, 0.5f,}, { 0.1, 0.9, 0.6,}, },
    };

    GLuint buffer;
    gl->glGenBuffers(1, &buffer);
    gl->glBindBuffer(GL_ARRAY_BUFFER, buffer);
    gl->glBufferData(GL_ARRAY_BUFFER, sizeof(vertexAttrs), vertexAttrs,
                     GL_STATIC_DRAW);

    gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE,
                          sizeof(VertexAttributes), 0);
    gl->glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE,
                              sizeof(VertexAttributes),
                              (GLvoid*)offsetof(VertexAttributes, color));
    gl->glEnableVertexAttribArray(0);
    gl->glEnableVertexAttribArray(1);

    gl->glUseProgram(program);

    gl->glClearColor(0.2f, 0.2f, 0.3f, 0.0f);
    gl->glViewport(0, 0, 1, 1);

    float matrix[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };

    gl->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    uint32_t drawCount = 0;

    auto cpuTimeStart = gfxstream::base::cpuTime();

    while (drawCount < kDrawCallLimit) {
        gl->glUniformMatrix4fv(transformLoc, 1, GL_FALSE, matrix);
        gl->glBindBuffer(GL_ARRAY_BUFFER, buffer);
        gl->glDrawArrays(GL_TRIANGLES, 0, 3);
        ++drawCount;
    }

    gl->glFinish();

    auto cpuTime = gfxstream::base::cpuTime() - cpuTimeStart;

    uint64_t duration_us = cpuTime.wall_time_us;
    // uint64_t duration_cpu_us = cpuTime.usageUs();

    float ms = duration_us / 1000.0f;
    float sec = duration_us / 1000000.0f;
    float drawCallHz = (float)kDrawCallLimit / sec;

    printf("Drew %u times in %f ms. Rate: %f Hz\n", kDrawCallLimit, ms, drawCallHz);

    // android::perflogger::logDrawCallOverheadTest(
    //     (const char*)gl->glGetString(GL_VENDOR),
    //     (const char*)gl->glGetString(GL_RENDERER),
    //     (const char*)gl->glGetString(GL_VERSION),
    //     "drawArrays", "decoder",
    //     kDrawCallLimit,
    //     (long)drawCallHz,
    //     duration_us,
    //     duration_cpu_us);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->closeColorBuffer(colorBuffer);
    mFb->closeColorBuffer(colorBuffer);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Tests rate of draw calls with only the host driver and no translator.
TEST_F(FrameBufferTest, HostDrawCallRate) {
    HandleType colorBuffer =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);

    EXPECT_TRUE(mFb->bindContext(context, surface, surface));
    EXPECT_TRUE(mFb->setEmulatedEglWindowSurfaceColorBuffer(surface, colorBuffer));

    auto gl = LazyLoadedGLESv2Dispatch::get();

    uint64_t duration_us, duration_cpu_us;
    gl->glTestHostDriverPerformance(kDrawCallLimit, &duration_us, &duration_cpu_us);

    float ms = duration_us / 1000.0f;
    float sec = duration_us / 1000000.0f;
    float drawCallHz = kDrawCallLimit / sec;

    printf("Drew %u times in %f ms. Rate: %f Hz\n", kDrawCallLimit, ms, drawCallHz);

    // android::perflogger::logDrawCallOverheadTest(
    //     (const char*)gl->glGetString(GL_VENDOR),
    //     (const char*)gl->glGetString(GL_RENDERER),
    //     (const char*)gl->glGetString(GL_VERSION),
    //     "drawArrays", "host",
    //     kDrawCallLimit,
    //     (long)drawCallHz,
    //     duration_us,
    //     duration_cpu_us);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->closeColorBuffer(colorBuffer);
    mFb->closeColorBuffer(colorBuffer);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Tests Vulkan interop query.
TEST_F(FrameBufferTest, VulkanInteropQuery) {
    auto egl = LazyLoadedEGLDispatch::get();

    EXPECT_NE(nullptr, egl->eglQueryVulkanInteropSupportANDROID);

    EGLBoolean supported =
        egl->eglQueryVulkanInteropSupportANDROID();

    // Disregard the result for now
    (void)supported;
}

// Tests ColorBuffer with GL_BGRA input.
TEST_F(FrameBufferTest, CreateColorBufferBGRA) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::B8G8R8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    // FramBuffer::finalize handles color buffer destruction here
}

// Test ColorBuffer with GL_RGBA, but read back as GL_BGRA, so that R/B are switched.
// TODO: This doesn't work on NVIDIA EGL, it issues GL_INVALID_OPERATION if the format doesn't
// match.
TEST_F(FrameBufferTest, DISABLED_ReadColorBufferSwitchRedBlue) {
    HandleType handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->openColorBuffer(handle));

    TestTexture forUpdate = createTestPatternRGBA8888(mWidth, mHeight);
    mFb->updateColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate.data());

    TestTexture forRead =
        createTestTextureRGBA8888SingleColor(mWidth, mHeight, 0.0f, 0.0f, 0.0f, 0.0f);
    // Switch red and blue
    mFb->readColorBuffer(handle, 0, 0, mWidth, mHeight, GfxstreamFormat::B8G8R8A8_UNORM,
                         forRead.data(), forRead.size());

    // Switch them back, so we get the original image
    uint8_t* forReadBytes = forRead.data();

    for (int row = 0; row < mHeight; ++row) {
        for (int col = 0; col < mWidth; ++col) {
            uint8_t* pixel = forReadBytes + mWidth * 4 * row + col * 4;
            // In RGBA8:
            //    3 2 1 0
            // 0xAABBGGRR on little endian systems
            // R component: pixel[0]
            // B component: pixel[2]
            uint8_t r = pixel[0];
            uint8_t b = pixel[2];
            pixel[0] = b;
            pixel[2] = r;
        }
    }

    EXPECT_TRUE(ImageMatches(mWidth, mHeight, 4, mWidth, forUpdate.data(), forRead.data()));

    mFb->closeColorBuffer(handle);
}

TEST_F(FrameBufferTest, CreateMultiDisplay) {
    uint32_t id = 1;
    mFb->createDisplay(&id);
    EXPECT_EQ(0, mFb->createDisplay(&id));
    EXPECT_EQ(0, mFb->destroyDisplay(id));
}

TEST_F(FrameBufferTest, BindMultiDisplayColorBuffer) {
    uint32_t id = 2;
    EXPECT_EQ(0, mFb->createDisplay(&id));
    uint32_t handle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_NE((HandleType)0, handle);
    EXPECT_EQ(0, mFb->setDisplayColorBuffer(2, handle));
    uint32_t getHandle = 0;
    mFb->getDisplayColorBuffer(id, &getHandle);
    EXPECT_EQ(handle, getHandle);
    uint32_t getId = 0;
    mFb->getColorBufferDisplay(handle, &getId);
    EXPECT_EQ(id, getId);
    mFb->closeColorBuffer(handle);
    EXPECT_EQ(0, mFb->destroyDisplay(id));
}

TEST_F(FrameBufferTest, SetMultiDisplayPosition) {
    uint32_t id = FrameBuffer::s_invalidIdMultiDisplay;
    mFb->createDisplay(&id);
    EXPECT_NE((uint32_t)0, id);
    uint32_t w = mWidth / 2, h = mHeight / 2;
    EXPECT_EQ(0, mFb->setDisplayPose(id, -1, -1, w, h));
    int32_t x, y;
    uint32_t width, height;
    EXPECT_EQ(0, mFb->getDisplayPose(id, &x, &y, &width, &height));
    EXPECT_EQ(w, width);
    EXPECT_EQ(h, height);
    EXPECT_EQ(0, mFb->destroyDisplay(id));
}

TEST_F(FrameBufferTest, SetMultiDisplayColorTransform) {
    uint32_t id = FrameBuffer::s_invalidIdMultiDisplay;
    mFb->createDisplay(&id);
    EXPECT_NE((uint32_t)0, id);
    const float colorTransform[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    EXPECT_EQ(0, mFb->setDisplayColorTransform(id, colorTransform));
    float colorTransformReadback[16] = {};
    EXPECT_EQ(0, mFb->getDisplayColorTransform(id, colorTransformReadback));
    for (int i = 0; i < 16; i++) {
        EXPECT_EQ(colorTransform[i], colorTransformReadback[i]);
    }
    EXPECT_EQ(0, mFb->destroyDisplay(id));
}

TEST_F(FrameBufferTest, ComposeMultiDisplay) {
    LazyLoadedGLESv2Dispatch::get();

    HandleType context = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_TRUE(mFb->bindContext(context, surface, surface));

    HandleType cb0 =
        mFb->createColorBuffer(mWidth/2, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    TestTexture forUpdate0 = createTestTextureRGBA8888SingleColor(mWidth/2, mHeight, 1.0f, 1.0f, 1.0f, 1.0f);
    EXPECT_EQ(0, mFb->openColorBuffer(cb0));
    mFb->updateColorBuffer(cb0, 0, 0, mWidth/2, mHeight, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate0.data());

    uint32_t cb1 =
        mFb->createColorBuffer(mWidth/2, mHeight/2, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(0, mFb->openColorBuffer(cb1));
    TestTexture forUpdate1 = createTestTextureRGBA8888SingleColor(mWidth/2, mHeight/2, 1.0f, 0.0f, 0.0f, 1.0f);
    mFb->updateColorBuffer(cb1, 0, 0, mWidth/2, mHeight/2, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate1.data());

    uint32_t cb2 =
        mFb->createColorBuffer(mWidth/4, mHeight/2, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(0, mFb->openColorBuffer(cb2));
    TestTexture forUpdate2 = createTestTextureRGBA8888SingleColor(mWidth/4, mHeight/2, 0.0f, 1.0f, 0.0f, 1.0f);
    mFb->updateColorBuffer(cb2, 0, 0, mWidth/4, mHeight/2, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate2.data());

    uint32_t cb3 =
        mFb->createColorBuffer(mWidth/4, mHeight/4, GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(0, mFb->openColorBuffer(cb3));
    TestTexture forUpdate3 = createTestTextureRGBA8888SingleColor(mWidth/4, mHeight/4, 0.0f, 0.0f, 1.0f, 1.0f);
    mFb->updateColorBuffer(cb3, 0, 0, mWidth/4, mHeight/4, GfxstreamFormat::R8G8B8A8_UNORM, forUpdate3.data());

    FrameBuffer::DisplayInfo info[] =
    {{cb1, -1, -1, (uint32_t)mWidth/2, (uint32_t)mHeight/2, 240},
     {cb2, -1, -1, (uint32_t)mWidth/4, (uint32_t)mHeight/2, 240},
     {cb3, -1, -1, (uint32_t)mWidth/4, (uint32_t)mHeight/4, 240}};

    uint32_t ids[] = {1, 2, 3};
    for (uint32_t i = 0; i < 3 ; i++) {
        EXPECT_EQ(0, mFb->createDisplay(&ids[i]));
        EXPECT_EQ(0, mFb->setDisplayPose(ids[i],
                                         info[i].pos_x,
                                         info[i].pos_y,
                                         info[i].width,
                                         info[i].height));
        EXPECT_EQ(0, mFb->setDisplayColorBuffer(ids[i], info[i].cb));
    }

    if (mUseSubWindow) {
        mFb->post(cb0);
        mWindow->messageLoop();
    }

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->closeColorBuffer(cb0);
    mFb->closeColorBuffer(cb1);
    mFb->closeColorBuffer(cb2);
    mFb->closeColorBuffer(cb3);
    mFb->destroyDisplay(ids[0]);
    mFb->destroyDisplay(ids[1]);
    mFb->destroyDisplay(ids[2]);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

class RenderThreadDeadlockTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue())
            << "Failed to configure graphics test environment!";
    }

    void SetUp() override {
        if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
            GTEST_SKIP() << "Skipping GLES test in gles_none test environment.";
        }
        const EGLDispatch* egl = LazyLoadedEGLDispatch::get();
        ASSERT_NE(nullptr, egl);
        ASSERT_NE(nullptr, LazyLoadedGLESv2Dispatch::get());

        bool useHostGpu = shouldUseHostGpu();

        FeatureSet features = {};
        features.EglOnEgl.setEnabled(!useHostGpu);
        features.Vulkan.setEnabled(true);
        features.VulkanQueueSubmitWithCommands.setEnabled(true);

        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
        EXPECT_TRUE(FrameBuffer::initialize(256, 256, features, false));
    }

    void TearDown() override {
        if (IsSkipped()) {
            return;
        }
        AddressSpaceGraphicsContext::clear();
        AddressSpaceGraphicsContext::setConsumer({});
        FrameBuffer::finalize();
    }
};

TEST_F(RenderThreadDeadlockTest, ReproDeadlockOnTeardown) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    const uint32_t contextId = 12345;
    fb->createGraphicsProcessResources(contextId);

    auto channel = std::make_unique<RenderChannelImpl>(nullptr, contextId);
    ASSERT_NE(nullptr, channel->renderThread());

    RenderChannel::Buffer buffer;
    uint32_t flags = 0;
    uint32_t opcode = 200000000; // OP_vkCreateInstance
    uint32_t packetLen = 12;
    uint32_t seqno = 2;

    buffer.resize(16);
    std::memcpy(buffer.data(), &flags, sizeof(flags));
    std::memcpy(buffer.data() + 4, &opcode, sizeof(opcode));
    std::memcpy(buffer.data() + 8, &packetLen, sizeof(packetLen));
    std::memcpy(buffer.data() + 12, &seqno, sizeof(seqno));

    channel->tryWrite(std::move(buffer));

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto teardownPromise = std::make_shared<std::promise<void>>();
    std::future<void> teardownFuture = teardownPromise->get_future();

    std::thread teardownThread(
        [fb, channel = std::move(channel), teardownPromise]() mutable {
            fb->signalGuestProcessDead(contextId);
            fb->waitForAllPendingCleanups();
            channel->stop();
            channel.reset();
            teardownPromise->set_value();
        });

    std::future_status status = teardownFuture.wait_for(std::chrono::seconds(3));
    if (status == std::future_status::timeout) {
        teardownThread.detach();
        ADD_FAILURE() << "Deadlock detected! Channel teardown timed out after 3 seconds.";
    } else {
        teardownThread.join();
    }
}

TEST_F(RenderThreadDeadlockTest, ReproAsgFullMessageChannelDeadlockOnTeardown) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [](const AsgConsumerCreateInfo& info, Stream* loadStream) -> ConsumerHandle {
            auto* thread = new RenderThread(info, loadStream);
            thread->start();
            return static_cast<void*>(thread);
        },
        .destroy = [](void* consumer) {
            auto* thread = static_cast<RenderThread*>(consumer);
            thread->waitForFinished();
            {
                gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
                thread->sendExitSignal();
                thread->wait();
            }
            delete thread;
        },
        .preSave = [](void*) {},
        .globalPreSave = []() {},
        .save = [](void*, Stream*) {},
        .globalPostSave = []() {},
        .postSave = [](void*) {},
        .postLoad = [](void*) {},
        .globalPreLoad = []() {},
        .reloadRingConfig = [](void*) {},
    });

    const uint32_t contextId = 12346;
    fb->createGraphicsProcessResources(contextId);

    auto asgMemory =
        std::make_shared<std::vector<uint8_t>>(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    AddressSpaceCreateInfo createInfo = {
        .handle = 1,
        .type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS,
        .createRenderThread = true,
        .externalAddr = asgMemory->data(),
        .externalAddrSize = static_cast<uint64_t>(asgMemory->size()),
        .virtioGpuContextId = contextId,
        .virtioGpuCapsetId = 0,
        .contextName = "test-asg",
        .contextNameSize = 8,
    };
    auto asg = std::make_unique<AddressSpaceGraphicsContext>(createInfo);

    char* ringStorage = reinterpret_cast<char*>(asgMemory->data());
    char* writeBuffer = ringStorage + kAsgConsumerRingStorageSize;
    auto* toHostRing = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, to_host));

    uint32_t flags = 0;
    uint32_t opcode = 200000000;  // OP_vkCreateInstance
    uint32_t packetLen = 12;
    uint32_t seqno = 2;
    std::memcpy(writeBuffer, &flags, sizeof(flags));
    std::memcpy(writeBuffer + 4, &opcode, sizeof(opcode));
    std::memcpy(writeBuffer + 8, &packetLen, sizeof(packetLen));
    std::memcpy(writeBuffer + 12, &seqno, sizeof(seqno));

    asg_type1_xfer xfer = {
        .offset = 0,
        .size = 16,
    };
    ASSERT_EQ(1, ring_buffer_write(toHostRing, &xfer, sizeof(xfer), 1));

    // Wake up RenderThread so it enters VkDecoder::Impl::decode and spins on seqno = 2,
    // then send additional ASG_NOTIFY_AVAILABLE pings to fill mConsumerMessages (capacity 4).
    AddressSpaceDevicePingInfo pingInfo = {
        .metadata = ASG_NOTIFY_AVAILABLE,
    };
    asg->perform(&pingInfo);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    for (int i = 0; i < 6; ++i) {
        asg->perform(&pingInfo);
    }

    auto teardownPromise = std::make_shared<std::promise<void>>();
    std::future<void> teardownFuture = teardownPromise->get_future();

    std::thread teardownThread(
        [fb, asg = std::move(asg), asgMemory, teardownPromise]() mutable {
            fb->signalGuestProcessDead(contextId);
            asg.reset();
            fb->waitForAllPendingCleanups();
            AddressSpaceGraphicsContext::clear();
            teardownPromise->set_value();
        });

    std::future_status status = teardownFuture.wait_for(std::chrono::seconds(3));
    if (status == std::future_status::timeout) {
        teardownThread.detach();
        ADD_FAILURE() << "Deadlock detected! ASG teardown timed out after 3 seconds.";
    } else {
        teardownThread.join();
    }
}

// ASGs historically used a fixed capacity message queue which would lead to deadlocks
// if the queue became full but the consumer could not be awoken until the queue was
// drained (e.g. b/329287602).
TEST_F(RenderThreadDeadlockTest, CoalescedAsgConsumerStateFlags) {
    ConsumerCallbacks capturedCallbacks = {};
    bool destroyObservedExitStatus = false;

    ConsumerInterface iface = {
        .create = [&](const AsgConsumerCreateInfo& info, Stream*) -> ConsumerHandle {
            capturedCallbacks = info.callbacks;
            return reinterpret_cast<ConsumerHandle>(0x1);
        },
        .destroy = [&](ConsumerHandle) {
            if (capturedCallbacks.onUnavailableRead) {
                destroyObservedExitStatus =
                    (capturedCallbacks.onUnavailableRead() == AsgOnUnavailableReadStatus::kExit);
            }
        },
        .preSave = [](ConsumerHandle) {},
        .globalPreSave = []() {},
        .save = [](ConsumerHandle, Stream*) {},
        .globalPostSave = []() {},
        .postSave = [](ConsumerHandle) {},
        .postLoad = [](ConsumerHandle) {},
        .globalPreLoad = []() {},
        .reloadRingConfig = [](ConsumerHandle) {},
    };
    AddressSpaceGraphicsContext::setConsumer(iface);

    std::vector<char> externalStorage(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    AddressSpaceCreateInfo createInfo = {};
    createInfo.handle = 1;
    createInfo.type = static_cast<uint32_t>(AddressSpaceDeviceType::VirtioGpuGraphics);
    createInfo.createRenderThread = true;
    createInfo.externalAddr = externalStorage.data();
    createInfo.externalAddrSize = externalStorage.size();
    createInfo.virtioGpuContextId = 1;

    auto context = std::make_unique<AddressSpaceGraphicsContext>(createInfo);
    ASSERT_TRUE(static_cast<bool>(capturedCallbacks.onUnavailableRead));

    // Sending more than 4 ASG_NOTIFY_AVAILABLE pings without the consumer draining
    // onUnavailableRead() must not block and should coalesce into a single wakeup.
    for (int i = 0; i < 16; ++i) {
        AddressSpaceDevicePingInfo pingInfo = {};
        pingInfo.metadata = ASG_NOTIFY_AVAILABLE;
        context->perform(&pingInfo);
    }
    EXPECT_EQ(AsgOnUnavailableReadStatus::kContinue, capturedCallbacks.onUnavailableRead());

    // Subsequent notifications + snapshot transitions must not block and must preserve
    // priority ordering (PreSave -> PostSave -> Wakeup).
    for (int i = 0; i < 16; ++i) {
        AddressSpaceDevicePingInfo pingInfo = {};
        pingInfo.metadata = ASG_NOTIFY_AVAILABLE;
        context->perform(&pingInfo);
    }
    context->preSave();
    EXPECT_EQ(AsgOnUnavailableReadStatus::kPauseForSnapshot,
              capturedCallbacks.onUnavailableRead());

    context->postSave();
    EXPECT_EQ(AsgOnUnavailableReadStatus::kResumeAfterSnapshot,
              capturedCallbacks.onUnavailableRead());
    EXPECT_EQ(AsgOnUnavailableReadStatus::kContinue, capturedCallbacks.onUnavailableRead());

    // Flood notifications again and destroy context without draining wakeup; exit must take
    // precedence and never block.
    for (int i = 0; i < 16; ++i) {
        AddressSpaceDevicePingInfo pingInfo = {};
        pingInfo.metadata = ASG_NOTIFY_AVAILABLE;
        context->perform(&pingInfo);
    }
    context.reset();
    EXPECT_TRUE(destroyObservedExitStatus);

    AddressSpaceGraphicsContext::clear();
    AddressSpaceGraphicsContext::setConsumer({});
}

TEST_F(RenderThreadDeadlockTest, ReloadProcessResourcesAfterRcSetPuid) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);

    const uint32_t contextId = 12347;
    const uint64_t collidingPuid = 1;
    fb->createGraphicsProcessResources(contextId);
    fb->createGraphicsProcessResources(collidingPuid);

    auto channel = std::make_unique<RenderChannelImpl>(nullptr, contextId);
    ASSERT_NE(nullptr, channel->renderThread());

    // First packet on a RenderChannel starts with a 4-byte flags header.
    RenderChannel::Buffer initAndSetPuid;
    const uint32_t flags = 0;
    const uint32_t setPuidOpcode = OP_rcSetPuid;
    const uint32_t setPuidPacketLen = 16;
    initAndSetPuid.resize(sizeof(flags) + setPuidPacketLen);
    std::memcpy(initAndSetPuid.data(), &flags, sizeof(flags));
    std::memcpy(initAndSetPuid.data() + 4, &setPuidOpcode, sizeof(setPuidOpcode));
    std::memcpy(initAndSetPuid.data() + 8, &setPuidPacketLen, sizeof(setPuidPacketLen));
    std::memcpy(initAndSetPuid.data() + 12, &collidingPuid, sizeof(collidingPuid));
    ASSERT_EQ(RenderChannel::IoResult::Ok, channel->tryWrite(std::move(initAndSetPuid)));

    auto sendRcGetRendererVersionAndWait = [&]() {
        RenderChannel::Buffer req;
        const uint32_t opcode = OP_rcGetRendererVersion;
        const uint32_t packetLen = 8;
        req.resize(packetLen);
        std::memcpy(req.data(), &opcode, sizeof(opcode));
        std::memcpy(req.data() + 4, &packetLen, sizeof(packetLen));
        ASSERT_EQ(RenderChannel::IoResult::Ok, channel->tryWrite(std::move(req)));

        size_t bytesRead = 0;
        const auto deadlineUs = gfxstream::base::getUnixTimeUs() + 3'000'000;
        while (bytesRead < sizeof(GLint)) {
            RenderChannel::Buffer resp;
            ASSERT_EQ(RenderChannel::IoResult::Ok, channel->readBefore(&resp, deadlineUs));
            bytesRead += resp.size();
        }
    };

    sendRcGetRendererVersionAndWait();

    channel->renderThread()->pausePreSnapshot();
    MemStream stream;
    channel->onSave(&stream);
    channel->renderThread()->resume();

    // Trigger mNeedReloadProcessResources in the render loop.
    sendRcGetRendererVersionAndWait();

    // Destroying the colliding pipe puid must not block on this channel's RenderThread,
    // nor cause this channel's RenderThread to exit.
    fb->signalGuestProcessDead(collidingPuid);
    EXPECT_TRUE(fb->waitForAllPendingCleanups(std::chrono::milliseconds(500)));
    EXPECT_FALSE(channel->renderThread()->isFinished());

    fb->signalGuestProcessDead(contextId);
    channel->stop();
    channel.reset();
    EXPECT_TRUE(fb->waitForAllPendingCleanups(std::chrono::milliseconds(500)));
}

TEST_F(RenderThreadDeadlockTest, AsgRenderThreadCancelPausePreSnapshotAndAbortRecovery) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);

    const uint32_t contextId = 12348;
    fb->createGraphicsProcessResources(contextId);

    struct SharedState {
        std::mutex mu;
        std::condition_variable cv;
        int unavailableCalls = 0;
        int pauseStatusReturned = 0;
        RenderThread* renderThread = nullptr;
    };
    auto state = std::make_shared<SharedState>();

    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [state](const AsgConsumerCreateInfo& info, Stream* loadStream) -> ConsumerHandle {
            AsgConsumerCreateInfo wrappedInfo = info;
            auto origOnUnavailable = info.callbacks.onUnavailableRead;
            wrappedInfo.callbacks.onUnavailableRead = [state, origOnUnavailable]() {
                {
                    std::lock_guard<std::mutex> lock(state->mu);
                    ++state->unavailableCalls;
                    state->cv.notify_all();
                }
                const auto status = origOnUnavailable();
                if (status == AsgOnUnavailableReadStatus::kPauseForSnapshot) {
                    std::lock_guard<std::mutex> lock(state->mu);
                    ++state->pauseStatusReturned;
                    state->cv.notify_all();
                }
                return status;
            };
            auto* thread = new RenderThread(wrappedInfo, loadStream);
            {
                std::lock_guard<std::mutex> lock(state->mu);
                state->renderThread = thread;
            }
            thread->start();
            return static_cast<ConsumerHandle>(thread);
        },
        .destroy = [fb](ConsumerHandle consumer) {
            auto* thread = static_cast<RenderThread*>(consumer);
            fb->signalGuestProcessDead(contextId);
            thread->waitForFinished();
            {
                gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
                thread->sendExitSignal();
                thread->wait();
            }
            delete thread;
        },
        .preSave = [](ConsumerHandle consumer) {
            static_cast<RenderThread*>(consumer)->pausePreSnapshot();
        },
        .globalPreSave = []() {},
        .save = [](ConsumerHandle consumer, Stream* stream) {
            static_cast<RenderThread*>(consumer)->save(stream);
        },
        .globalPostSave = []() {},
        .postSave = [](ConsumerHandle consumer) {
            static_cast<RenderThread*>(consumer)->resume();
        },
        .postLoad = [](ConsumerHandle) {},
        .globalPreLoad = []() {},
        .reloadRingConfig = [](ConsumerHandle consumer) {
            static_cast<RenderThread*>(consumer)->addressSpaceGraphicsReloadRingConfig();
        },
        .waitForPause = [](ConsumerHandle consumer) -> bool {
            static_cast<RenderThread*>(consumer)->waitForPausePreSnapshot();
            return true;
        },
        .cancelPreSave = [](ConsumerHandle consumer) {
            static_cast<RenderThread*>(consumer)->cancelPausePreSnapshot();
        },
    });

    auto asgMemory = std::make_shared<std::vector<char>>(
        kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    AddressSpaceCreateInfo createInfo = {};
    createInfo.handle = 1;
    createInfo.type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS;
    createInfo.createRenderThread = true;
    createInfo.externalAddr = asgMemory->data();
    createInfo.externalAddrSize = asgMemory->size();
    createInfo.virtioGpuContextId = contextId;
    auto asg = std::make_unique<AddressSpaceGraphicsContext>(createInfo);

    // Wait for RenderThread::main() to enter its startup flags read loop (onUnavailableRead).
    {
        std::unique_lock<std::mutex> lock(state->mu);
        ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds(5),
                                       [&] { return state->unavailableCalls >= 1; }));
        ASSERT_NE(state->renderThread, nullptr);
    }

    // 1. cancelPausePreSnapshot() on SnapshotState::Empty is a safe no-op.
    state->renderThread->cancelPausePreSnapshot();
    EXPECT_FALSE(state->renderThread->isFinished());

    // 2. Startup flags loop: exercise preSave -> waitForPreSave (SnapshotState::Finished) ->
    //    cancelPreSave, plus rapid preSave -> cancelPreSave (StartSaving / abort recovery).
    ASSERT_TRUE(asg->preSave());
    ASSERT_TRUE(asg->waitForPreSave());
    asg->cancelPreSave();
    EXPECT_FALSE(state->renderThread->isFinished());

    for (int i = 0; i < 8; ++i) {
        ASSERT_TRUE(asg->preSave());
        if (i % 2 == 0) {
            std::this_thread::yield();
        }
        asg->cancelPreSave();
    }
    EXPECT_FALSE(state->renderThread->isFinished());

    // 3. Send startup 4-byte flags + OP_rcGetRendererVersion over ASG ring so RenderThread enters
    //    its main packet loop (attach view-only without mutating ringStorage while RenderThread runs).
    char* ringStorage = asgMemory->data();
    char* writeBuffer = ringStorage + kAsgConsumerRingStorageSize;
    struct asg_context guestCtx = {};
    guestCtx.to_host = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, to_host));
    guestCtx.to_host_large_xfer.ring = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, to_host_large_xfer));
    guestCtx.from_host_large_xfer.ring = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, from_host_large_xfer));
    guestCtx.buffer = writeBuffer;
    guestCtx.buffer_size = kAsgWriteBufferSize;
    guestCtx.host_state = reinterpret_cast<asg_host_state*>(&guestCtx.to_host->state);
    guestCtx.ring_config = reinterpret_cast<asg_ring_config*>(guestCtx.to_host->config);
    ring_buffer_init_view_only(&guestCtx.to_host_large_xfer.view,
                               reinterpret_cast<uint8_t*>(writeBuffer), kAsgWriteBufferSize);
    ring_buffer_init_view_only(&guestCtx.from_host_large_xfer.view,
                               reinterpret_cast<uint8_t*>(writeBuffer), kAsgWriteBufferSize);

    uint32_t writeOffset = 0;
    auto sendRingBytes = [&](const void* data, uint32_t len) {
        std::memcpy(writeBuffer + writeOffset, data, len);
        asg_type1_xfer xfer = {.offset = writeOffset, .size = len};
        writeOffset += len;
        ASSERT_EQ(1, ring_buffer_write(guestCtx.to_host, &xfer, sizeof(xfer), 1));
        AddressSpaceDevicePingInfo notifyPing = {.metadata = ASG_NOTIFY_AVAILABLE};
        asg->perform(&notifyPing);
    };
    auto waitRingReply = [&](size_t expectedBytes) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (ring_buffer_available_read(guestCtx.from_host_large_xfer.ring,
                                          &guestCtx.from_host_large_xfer.view) < expectedBytes) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::vector<uint8_t> reply(expectedBytes, 0);
        ASSERT_EQ(1, ring_buffer_view_read(guestCtx.from_host_large_xfer.ring,
                                           &guestCtx.from_host_large_xfer.view,
                                           reply.data(), reply.size(), 1));
    };

    struct {
        uint32_t flags = 0;
        uint32_t opcode = OP_rcGetRendererVersion;
        uint32_t packetLen = 8;
    } firstMsg;
    static_assert(sizeof(firstMsg) == 12);
    sendRingBytes(&firstMsg, sizeof(firstMsg));
    waitRingReply(sizeof(GLint));

    // Wait for RenderThread::main() to block in onUnavailableRead() inside the main packet loop.
    int callsAfterFirstReply = 0;
    {
        std::lock_guard<std::mutex> lock(state->mu);
        callsAfterFirstReply = state->unavailableCalls;
    }
    {
        AddressSpaceDevicePingInfo wakePing = {.metadata = ASG_NOTIFY_AVAILABLE};
        asg->perform(&wakePing);
        std::unique_lock<std::mutex> lock(state->mu);
        ASSERT_TRUE(state->cv.wait_for(
            lock, std::chrono::seconds(5),
            [&] { return state->unavailableCalls > callsAfterFirstReply; }));
    }

    // 4. Main packet loop: exercise back-to-back preSave -> waitForPreSave -> cancelPreSave ->
    //    preSave -> waitForPreSave -> postSave (ensuring doSnapshotOp() exits before a subsequent
    //    pausePreSnapshot() starts) plus rapid preSave -> cancelPreSave abort recovery.
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(asg->preSave());
        ASSERT_TRUE(asg->waitForPreSave());
        asg->cancelPreSave();
        ASSERT_TRUE(asg->preSave());
        ASSERT_TRUE(asg->waitForPreSave());
        ASSERT_TRUE(asg->postSave());
    }
    EXPECT_FALSE(state->renderThread->isFinished());

    for (int i = 0; i < 8; ++i) {
        ASSERT_TRUE(asg->preSave());
        if (i % 2 == 0) {
            std::this_thread::yield();
        }
        asg->cancelPreSave();
    }
    EXPECT_FALSE(state->renderThread->isFinished());

    // 5. Verify RenderThread remains alive and decodes a second OP_rcGetRendererVersion packet
    //    (exercising mNeedReloadProcessResources reload).
    struct {
        uint32_t opcode = OP_rcGetRendererVersion;
        uint32_t packetLen = 8;
    } secondMsg;
    sendRingBytes(&secondMsg, sizeof(secondMsg));
    waitRingReply(sizeof(GLint));
    EXPECT_FALSE(state->renderThread->isFinished());

    asg.reset();
    AddressSpaceGraphicsContext::clear();
    AddressSpaceGraphicsContext::setConsumer({});
    EXPECT_TRUE(fb->waitForAllPendingCleanups(std::chrono::milliseconds(500)));
}

TEST_F(RenderThreadDeadlockTest, RendererImplAsgFailedLoadCleansUpParkedPostLoadThreads) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);

    const uint32_t ctxId1 = 12351;
    const uint32_t ctxId2 = 12352;
    fb->createGraphicsProcessResources(ctxId1);
    fb->createGraphicsProcessResources(ctxId2);

    auto renderer = std::make_shared<RendererImpl>();
    std::vector<char> mem1(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    std::vector<char> mem2(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    struct CleanupGuard {
        FrameBuffer* fb = nullptr;
        uint32_t id1 = 0;
        uint32_t id2 = 0;
        ~CleanupGuard() {
            GetAsgOperations().clear();
            AddressSpaceGraphicsContext::clear();
            AddressSpaceGraphicsContext::setConsumer({});
            gfxstream_address_space_set_load_resources({});
            if (fb) {
                fb->signalGuestProcessDead(id1);
                fb->signalGuestProcessDead(id2);
                fb->waitForAllPendingCleanups(std::chrono::milliseconds(500));
            }
        }
    } guard{fb, ctxId1, ctxId2};

    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [renderer](const AsgConsumerCreateInfo& info, Stream* loadStream) {
            return renderer->addressSpaceGraphicsConsumerCreate(info, loadStream);
        },
        .destroy = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerDestroy(consumer);
        },
        .preSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerPreSave(consumer);
        },
        .globalPreSave = [renderer]() { renderer->pauseAllPreSave(); },
        .save = [renderer](void* consumer, Stream* stream) {
            renderer->addressSpaceGraphicsConsumerSave(consumer, stream);
        },
        .globalPostSave = [renderer]() { renderer->resumeAll(); },
        .postSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerPostSave(consumer);
        },
        .postLoad = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(consumer);
        },
        .globalPreLoad = []() {},
        .reloadRingConfig = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerReloadRingConfig(consumer);
        },
        .waitForPause = [renderer](void* consumer) {
            return renderer->addressSpaceGraphicsConsumerWaitForPause(consumer);
        },
        .cancelPreSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerCancelPreSave(consumer);
        },
    });

    auto ops = GetAsgOperations();

    auto makeCtx = [&](uint32_t ctxId, std::vector<char>* mem) {
        AddressSpaceCreateInfo ci = {};
        ci.handle = ops.gen_handle();
        ci.type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS;
        ci.createRenderThread = true;
        ci.externalAddr = mem->data();
        ci.externalAddrSize = mem->size();
        ci.virtioGpuContextId = ctxId;
        ops.create_instance(ci);
        return ci.handle;
    };
    const uint32_t h1 = makeCtx(ctxId1, &mem1);
    const uint32_t h2 = makeCtx(ctxId2, &mem2);

    MemStream saved;
    ASSERT_EQ(gfxstream_address_space_save_memory_state(&saved), 0);
    ASSERT_GT(saved.writtenSize(), 16u);

    // Truncate inside the second context's RenderThread payload so the first context loads,
    // starts a parked RenderThread, and registers in mAdditionalPostLoadRenderThreads, while the
    // second context fails with stream->hasErrors() and triggers full rollback + resumeAll().
    MemStream truncated(saved.writtenSize() - 4);
    ASSERT_EQ(truncated.write(saved.buffer().data(), saved.writtenSize() - 4),
              static_cast<ssize_t>(saved.writtenSize() - 4));
    truncated.rewind();

    AddressSpaceDeviceLoadResources loadResources;
    loadResources.contextExternalMemoryMap[h1] = {mem1.data(), mem1.size()};
    loadResources.contextExternalMemoryMap[h2] = {mem2.data(), mem2.size()};
    ASSERT_EQ(gfxstream_address_space_set_load_resources(std::move(loadResources)), 0);

    EXPECT_NE(gfxstream_address_space_load_memory_state(&truncated), 0);
    renderer->resumeAll();

    // Corrupting the inner RenderThread mStream (ReadBuffer m_validData > m_size) while keeping
    // the outer saveStream length intact must cause RenderThread::loadSnapshot() to detect
    // mStream->hasErrors() and mark the RenderThread finished instead of restoring corrupt state.
    MemStream corruptInner;
    corruptInner.putByte(1);
    MemStream badPayload;
    badPayload.putBe32(64);        // ReadBuffer m_size
    badPayload.putBe32(0x7fffffff); // Invalid ReadBuffer m_validData > m_size
    saveStream(&corruptInner, badPayload);
    corruptInner.rewind();

    std::atomic<int> unavailableReadCalls{0};
    AsgConsumerCreateInfo directInfo = {};
    directInfo.version = 1;
    directInfo.ring_storage = mem1.data();
    directInfo.buffer = mem1.data() + kAsgConsumerRingStorageSize;
    directInfo.buffer_size = kAsgWriteBufferSize;
    directInfo.buffer_flush_interval = kAsgWriteStepSize;
    directInfo.callbacks.onUnavailableRead = [&unavailableReadCalls] {
        ++unavailableReadCalls;
        return AsgOnUnavailableReadStatus::kExit;
    };
    directInfo.virtioGpuContextId = ctxId1;
    void* badConsumer = renderer->addressSpaceGraphicsConsumerCreate(directInfo, &corruptInner);
    ASSERT_NE(badConsumer, nullptr);
    renderer->addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(badConsumer);
    renderer->resumeAll();
    auto* badThread = static_cast<RenderThread*>(badConsumer);
    badThread->waitForFinished();
    EXPECT_TRUE(badThread->isFinished());
    EXPECT_EQ(unavailableReadCalls.load(), 0);
    renderer->addressSpaceGraphicsConsumerDestroy(badConsumer);
}

// Builds a decoder wire packet: [opcode, packetLen, payload...], with packetLen patched in.
class WirePacket {
  public:
    explicit WirePacket(uint32_t opcode) {
        Put32(opcode);
        Put32(0);
    }
    WirePacket& Put32(uint32_t v) {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        mBytes.insert(mBytes.end(), p, p + sizeof(v));
        Patch();
        return *this;
    }
    WirePacket& PutBytes(const void* data, size_t len) {
        if (len == 0) {
            return *this;
        }
        const auto* p = static_cast<const uint8_t*>(data);
        mBytes.insert(mBytes.end(), p, p + len);
        Patch();
        return *this;
    }
    // Appends a wire buffer: its 32-bit size followed by its bytes.
    WirePacket& PutBuffer(const void* data, size_t len) {
        Put32(static_cast<uint32_t>(len));
        return PutBytes(data, len);
    }
    uint8_t* data() { return mBytes.data(); }
    size_t size() const { return mBytes.size(); }

  private:
    void Patch() {
        if (mBytes.size() < 8) {
            return;
        }
        const uint32_t len = static_cast<uint32_t>(mBytes.size());
        std::memcpy(mBytes.data() + 4, &len, sizeof(len));
    }
    std::vector<uint8_t> mBytes;
};

namespace {

constexpr uint64_t kSyncReadTimeoutUs = 3'000'000;
constexpr auto kPreloadWaitTimeout = std::chrono::seconds(5);
constexpr auto kCleanupWaitTimeout = std::chrono::seconds(5);
constexpr auto kCleanupPendingCheckDelay = std::chrono::milliseconds(30);

// Ensures RenderChannelImpl::stop() and cancelPausePreSnapshot() run on scope exit so an early
// ASSERT_* failure cannot deadlock in ~RenderChannelImpl()'s waitForFinished().
struct RenderChannelGuard {
    std::unique_ptr<RenderChannelImpl> channel;

    RenderChannelGuard() = default;
    explicit RenderChannelGuard(std::unique_ptr<RenderChannelImpl> ch) : channel(std::move(ch)) {}
    RenderChannelGuard(RenderChannelGuard&&) noexcept = default;
    RenderChannelGuard& operator=(RenderChannelGuard&&) noexcept = default;
    RenderChannelGuard(const RenderChannelGuard&) = delete;
    RenderChannelGuard& operator=(const RenderChannelGuard&) = delete;

    void stopAndReset() {
        if (channel) {
            if (auto* thread = channel->renderThread()) {
                thread->cancelPausePreSnapshot();
            }
            channel->stop();
            channel.reset();
        }
    }

    ~RenderChannelGuard() { stopAndReset(); }
};

void sendInitPacketsAndSync(RenderChannelImpl* channel, std::optional<uint64_t> setPuid,
                            std::optional<std::string_view> processName = std::nullopt) {
    RenderChannel::Buffer req;
    const auto appendBytes = [&req](const void* data, size_t size) {
        const size_t offset = req.size();
        req.resize(offset + size);
        std::memcpy(req.data() + offset, data, size);
    };
    const auto appendPacket = [&appendBytes](WirePacket& pkt) {
        appendBytes(pkt.data(), pkt.size());
    };

    // Initial 4-byte flags header required before the first GL/RC command on a RenderChannel.
    const uint32_t flags = 0;
    appendBytes(&flags, sizeof(flags));

    if (setPuid) {
        WirePacket pkt(OP_rcSetPuid);
        pkt.PutBytes(&*setPuid, sizeof(*setPuid));
        appendPacket(pkt);
    }

    if (processName) {
        static constexpr char kProcessNameKey[] = "process_name";
        const uint32_t valueSize = static_cast<uint32_t>(processName->size());
        WirePacket pkt(OP_rcSetProcessMetadata);
        pkt.PutBuffer(kProcessNameKey, sizeof(kProcessNameKey))
            .PutBuffer(processName->data(), valueSize)
            .Put32(valueSize);
        appendPacket(pkt);
    }

    WirePacket versionPkt(OP_rcGetRendererVersion);
    appendPacket(versionPkt);
    ASSERT_EQ(RenderChannel::IoResult::Ok, channel->tryWrite(std::move(req)));

    size_t bytesRead = 0;
    const auto deadlineUs = gfxstream::base::getUnixTimeUs() + kSyncReadTimeoutUs;
    while (bytesRead < sizeof(GLint)) {
        RenderChannel::Buffer resp;
        ASSERT_EQ(RenderChannel::IoResult::Ok, channel->readBefore(&resp, deadlineUs));
        bytesRead += resp.size();
    }
}

MemStream saveRenderChannelStream(uint32_t ctxId, std::optional<uint64_t> setPuid) {
    RenderChannelGuard guard(std::make_unique<RenderChannelImpl>(nullptr, ctxId));
    EXPECT_NE(nullptr, guard.channel->renderThread());
    sendInitPacketsAndSync(guard.channel.get(), setPuid);
    guard.channel->renderThread()->pausePreSnapshot();
    MemStream stream;
    guard.channel->onSave(&stream);
    guard.channel->renderThread()->resume();
    guard.stopAndReset();
    stream.rewind();
    return stream;
}

RenderChannelGuard startPausedRenderChannel(
    uint32_t ctxId, std::optional<std::string_view> processName = std::nullopt) {
    RenderChannelGuard guard(std::make_unique<RenderChannelImpl>(nullptr, ctxId));
    EXPECT_NE(nullptr, guard.channel->renderThread());
    sendInitPacketsAndSync(guard.channel.get(), std::nullopt, processName);
    guard.channel->renderThread()->pausePreSnapshot();
    MemStream stream;
    guard.channel->onSave(&stream);
    return guard;
}

std::unordered_map<uint64_t, std::vector<const ProcessResources*>>
collectRenderThreadProcessResources(const RenderThreadInfo* exclude = nullptr,
                                    bool verifyVkSync = false) {
    std::unordered_map<uint64_t, std::vector<const ProcessResources*>> byPuid;
    RenderThreadInfo::forAllRenderThreadInfos([&](RenderThreadInfo* info) {
        if (info == exclude) {
            return;
        }
        const auto res = info->getProcessResources();
        if (verifyVkSync) {
            EXPECT_TRUE(info->m_vkInfo.has_value());
            if (info->m_vkInfo) {
                EXPECT_EQ(res.get(), info->m_vkInfo->m_processResources.get());
            }
        }
        byPuid[info->getPuid()].push_back(res.get());
    });
    return byPuid;
}

bool waitForRenderThreadBindings(
    const RenderThreadInfo* exclude,
    std::initializer_list<std::pair<uint64_t, const ProcessResources*>> expected,
    std::chrono::milliseconds timeout = kPreloadWaitTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto byPuid = collectRenderThreadProcessResources(exclude);
        const bool allMatched =
            std::all_of(expected.begin(), expected.end(), [&](const auto& entry) {
                const auto it = byPuid.find(entry.first);
                return it != byPuid.end() &&
                       std::find(it->second.begin(), it->second.end(), entry.second) !=
                           it->second.end();
            });
        if (allMatched) {
            return true;
        }
        std::this_thread::yield();
    }
    return false;
}

}  // namespace

// Guards against cross-thread races when restored RenderThreads start up (running
// m_vkInfo.emplace() and onLoad()) concurrently with FrameBuffer::onLoad(); meaningful under TSan.
TEST_F(RenderThreadDeadlockTest, ConcurrentRenderThreadStartupDuringSnapshotLoadIsRaceFree) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationGl() || !fb->hasEmulationVk()) {
        GTEST_SKIP() << "Requires both GL and Vulkan emulation (b/585980063).";
    }

    constexpr uint32_t kSharedCtxId = 12361;
    constexpr uint32_t kSnapshotOnlyCtxId = 12362;
    constexpr uint64_t kLegacyPuid = 0x100000201ULL;

    fb->createGraphicsProcessResources(kSharedCtxId);
    fb->createGraphicsProcessResources(kSnapshotOnlyCtxId);
    fb->createGraphicsProcessResources(kLegacyPuid);

    struct SavedSpec {
        uint32_t ctxId;
        MemStream stream;
    };
    std::vector<SavedSpec> specs;
    specs.push_back({kSharedCtxId, saveRenderChannelStream(kSharedCtxId, std::nullopt)});
    specs.push_back({kSharedCtxId, saveRenderChannelStream(kSharedCtxId, std::nullopt)});
    specs.push_back(
        {kSnapshotOnlyCtxId, saveRenderChannelStream(kSnapshotOnlyCtxId, std::nullopt)});
    specs.push_back(
        {kSnapshotOnlyCtxId, saveRenderChannelStream(kSnapshotOnlyCtxId, std::nullopt)});
    specs.push_back({RenderThread::INVALID_CONTEXT_ID,
                     saveRenderChannelStream(RenderThread::INVALID_CONTEXT_ID, kLegacyPuid)});
    specs.push_back({RenderThread::INVALID_CONTEXT_ID,
                     saveRenderChannelStream(RenderThread::INVALID_CONTEXT_ID, kLegacyPuid)});

    MemStream fbStream;
    auto textureSaverLoader = std::make_shared<InMemoryTextureSaverLoader>();
    fb->onSave(&fbStream, textureSaverLoader);

    fb->removeGraphicsProcessResources(kSnapshotOnlyCtxId);
    std::weak_ptr<const ProcessResources> preLoadSharedWeak = fb->getProcessResources(kSharedCtxId);
    std::weak_ptr<const ProcessResources> preLoadLegacyWeak = fb->getProcessResources(kLegacyPuid);
    ASSERT_FALSE(preLoadSharedWeak.expired());
    ASSERT_FALSE(preLoadLegacyWeak.expired());

    // Start all restored RenderThreads (which call m_vkInfo.emplace() and tInfo->onLoad()
    // asynchronously) immediately before FrameBuffer::onLoad() with no barrier so startup races
    // directly with FrameBuffer::onLoad() under TSAN.
    std::vector<RenderChannelGuard> restoredChannels;
    restoredChannels.reserve(specs.size());
    for (auto& spec : specs) {
        spec.stream.rewind();
        restoredChannels.emplace_back(
            std::make_unique<RenderChannelImpl>(&spec.stream, spec.ctxId));
    }

    fbStream.rewind();
    ASSERT_TRUE(fb->onLoad(&fbStream, textureSaverLoader));
    textureSaverLoader->join();

    // Resume every thread without sending any commands; doSnapshotOp() refreshes ProcessResources
    // on the owning thread before resume() returns.
    for (auto& guard : restoredChannels) {
        guard.channel->renderThread()->resume();
    }

    const auto postLoadShared = fb->getProcessResources(kSharedCtxId);
    const auto postLoadSnapshotOnly = fb->getProcessResources(kSnapshotOnlyCtxId);
    const auto postLoadLegacy = fb->getProcessResources(kLegacyPuid);
    ASSERT_NE(nullptr, postLoadShared);
    ASSERT_NE(nullptr, postLoadSnapshotOnly);
    ASSERT_NE(nullptr, postLoadLegacy);
    EXPECT_TRUE(preLoadSharedWeak.expired());
    EXPECT_TRUE(preLoadLegacyWeak.expired());

    const auto byPuid = collectRenderThreadProcessResources(/*exclude=*/nullptr,
                                                            /*verifyVkSync=*/true);
    auto expectBindings = [&](uint64_t puid, const ProcessResources* expected, size_t count) {
        const auto it = byPuid.find(puid);
        ASSERT_NE(it, byPuid.end());
        EXPECT_EQ(std::vector<const ProcessResources*>(count, expected), it->second);
    };
    expectBindings(kSharedCtxId, postLoadShared.get(), 2);
    expectBindings(kSnapshotOnlyCtxId, postLoadSnapshotOnly.get(), 2);
    expectBindings(kLegacyPuid, postLoadLegacy.get(), 2);

    restoredChannels.clear();
    fb->removeGraphicsProcessResources(kSharedCtxId);
    fb->removeGraphicsProcessResources(kSnapshotOnlyCtxId);
    fb->removeGraphicsProcessResources(kLegacyPuid);
}

// Guards live RenderThreads paused in saveSnapshot() across an in-place FrameBuffer::onLoad(),
// verifying both resume() (including m_processName re-propagation) and cancelPausePreSnapshot().
TEST_F(RenderThreadDeadlockTest, PausedRenderThreadRefreshesProcessResourcesOnResumeAndCancel) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationGl() || !fb->hasEmulationVk()) {
        GTEST_SKIP() << "Requires both GL and Vulkan emulation (b/585980063).";
    }

    constexpr uint32_t kPausedCtxId = 12363;
    constexpr uint32_t kCancelPausedCtxId = 12364;
    fb->createGraphicsProcessResources(kPausedCtxId);
    fb->createGraphicsProcessResources(kCancelPausedCtxId);

    RenderChannelGuard pausedChannel = startPausedRenderChannel(kPausedCtxId, "paused-proc");
    RenderChannelGuard cancelPausedChannel = startPausedRenderChannel(kCancelPausedCtxId);

    MemStream fbStream;
    auto textureSaverLoader = std::make_shared<InMemoryTextureSaverLoader>();
    fb->onSave(&fbStream, textureSaverLoader);

    std::weak_ptr<const ProcessResources> preLoadPausedWeak = fb->getProcessResources(kPausedCtxId);
    std::weak_ptr<const ProcessResources> preLoadCancelPausedWeak =
        fb->getProcessResources(kCancelPausedCtxId);
    ASSERT_FALSE(preLoadPausedWeak.expired());
    ASSERT_FALSE(preLoadCancelPausedWeak.expired());

    fbStream.rewind();
    ASSERT_TRUE(fb->onLoad(&fbStream, textureSaverLoader));
    textureSaverLoader->join();

    pausedChannel.channel->renderThread()->resume();
    cancelPausedChannel.channel->renderThread()->cancelPausePreSnapshot();

    const auto postLoadPaused = fb->getProcessResources(kPausedCtxId);
    const auto postLoadCancelPaused = fb->getProcessResources(kCancelPausedCtxId);
    ASSERT_NE(nullptr, postLoadPaused);
    ASSERT_NE(nullptr, postLoadCancelPaused);
    EXPECT_TRUE(preLoadPausedWeak.expired());
    EXPECT_TRUE(preLoadCancelPausedWeak.expired());
    EXPECT_EQ(std::optional<std::string>("paused-proc"), postLoadPaused->getProcessName());

    const auto byPuid = collectRenderThreadProcessResources(/*exclude=*/nullptr,
                                                            /*verifyVkSync=*/true);
    ASSERT_NE(byPuid.find(kPausedCtxId), byPuid.end());
    EXPECT_EQ(std::vector<const ProcessResources*>{postLoadPaused.get()},
              byPuid.at(kPausedCtxId));
    ASSERT_NE(byPuid.find(kCancelPausedCtxId), byPuid.end());
    EXPECT_EQ(std::vector<const ProcessResources*>{postLoadCancelPaused.get()},
              byPuid.at(kCancelPausedCtxId));

    pausedChannel.stopAndReset();
    cancelPausedChannel.stopAndReset();
    fb->removeGraphicsProcessResources(kPausedCtxId);
    fb->removeGraphicsProcessResources(kCancelPausedCtxId);
}

namespace seqno_drain_test {

constexpr auto kWaitTimeout = std::chrono::seconds(3);
constexpr auto kSettleDelay = std::chrono::milliseconds(50);

std::vector<uint8_t> BuildVkTraceAsyncPacket(uint32_t seqno, uint64_t traceId) {
    std::vector<uint8_t> pkt(20, 0);
    const uint32_t opcode = OP_vkTraceAsyncGOOGLE;
    const uint32_t packetLen = static_cast<uint32_t>(pkt.size());
    std::memcpy(pkt.data(), &opcode, sizeof(opcode));
    std::memcpy(pkt.data() + 4, &packetLen, sizeof(packetLen));
    std::memcpy(pkt.data() + 8, &seqno, sizeof(seqno));
    std::memcpy(pkt.data() + 12, &traceId, sizeof(traceId));
    return pkt;
}

std::vector<uint8_t> BuildVkEnumerateInstanceVersionPacket(uint32_t seqno) {
    std::vector<uint8_t> pkt(16, 0);
    const uint32_t opcode = OP_vkEnumerateInstanceVersion;
    const uint32_t packetLen = static_cast<uint32_t>(pkt.size());
    const uint32_t apiVersionIn = 0;
    std::memcpy(pkt.data(), &opcode, sizeof(opcode));
    std::memcpy(pkt.data() + 4, &packetLen, sizeof(packetLen));
    std::memcpy(pkt.data() + 8, &seqno, sizeof(seqno));
    std::memcpy(pkt.data() + 12, &apiVersionIn, sizeof(apiVersionIn));
    return pkt;
}

asg_context AttachAsgView(char* ringStorage) {
    char* writeBuffer = ringStorage + kAsgConsumerRingStorageSize;
    asg_context ctx = {};
    ctx.to_host = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, to_host));
    ctx.to_host_large_xfer.ring = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, to_host_large_xfer));
    ctx.from_host_large_xfer.ring = reinterpret_cast<struct ring_buffer*>(
        ringStorage + offsetof(struct asg_ring_storage, from_host_large_xfer));
    ctx.buffer = writeBuffer;
    ctx.buffer_size = kAsgWriteBufferSize;
    ctx.host_state = reinterpret_cast<asg_host_state*>(&ctx.to_host->state);
    ctx.ring_config = reinterpret_cast<asg_ring_config*>(ctx.to_host->config);
    ring_buffer_init_view_only(&ctx.to_host_large_xfer.view,
                               reinterpret_cast<uint8_t*>(writeBuffer), kAsgWriteBufferSize);
    ring_buffer_init_view_only(&ctx.from_host_large_xfer.view,
                               reinterpret_cast<uint8_t*>(writeBuffer), kAsgWriteBufferSize);
    return ctx;
}

void SendAsgBytes(const std::function<void()>& notifyHost, asg_context& ctx, uint32_t& writeOffset,
                  const void* data, uint32_t len) {
    ASSERT_LE(writeOffset + len, ctx.buffer_size);
    std::memcpy(ctx.buffer + writeOffset, data, len);
    asg_type1_xfer xfer = {.offset = writeOffset, .size = len};
    writeOffset += len;
    ASSERT_EQ(1, ring_buffer_write(ctx.to_host, &xfer, sizeof(xfer), 1));
    notifyHost();
}

bool WaitAsgToHostDrained(const asg_context& ctx, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (ring_buffer_available_read(ctx.to_host, 0) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

bool WaitAsgReplyBytes(asg_context& ctx, size_t expectedBytes, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (ring_buffer_available_read(ctx.from_host_large_xfer.ring,
                                      &ctx.from_host_large_xfer.view) < expectedBytes) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::vector<uint8_t> reply(expectedBytes, 0);
    return ring_buffer_view_read(ctx.from_host_large_xfer.ring, &ctx.from_host_large_xfer.view,
                                 reply.data(), reply.size(), 1) == 1;
}

bool PerformAsgHandshake(const std::function<void()>& notifyHost, asg_context& ctx,
                         uint32_t& writeOffset) {
    struct {
        uint32_t flags = 0;
        uint32_t opcode = OP_rcGetRendererVersion;
        uint32_t packetLen = 8;
    } msg;
    static_assert(sizeof(msg) == 12);
    SendAsgBytes(notifyHost, ctx, writeOffset, &msg, sizeof(msg));
    return WaitAsgReplyBytes(ctx, sizeof(GLint), kWaitTimeout);
}

struct AsgTestEndpoint {
    std::vector<char> mem;
    asg_context ctx = {};
    address_space_device_control_ops ops = {};
    uint32_t handle = 0;
    uint32_t writeOffset = 0;

    AsgTestEndpoint(address_space_device_control_ops asgOps, uint32_t ctxId, const char* name)
        : mem(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0), ops(asgOps) {
        AddressSpaceCreateInfo ci = {};
        ci.handle = ops.gen_handle();
        ci.type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS;
        ci.createRenderThread = true;
        ci.externalAddr = mem.data();
        ci.externalAddrSize = mem.size();
        ci.virtioGpuContextId = ctxId;
        ci.contextName = name;
        ci.contextNameSize = static_cast<uint32_t>(std::strlen(name));
        ops.create_instance(ci);
        handle = ci.handle;
        ctx = AttachAsgView(mem.data());
    }

    void notify() {
        AddressSpaceDevicePingInfo ping = {.metadata = ASG_NOTIFY_AVAILABLE};
        ops.ping_at_hva(handle, &ping);
    }

    bool performHandshake() {
        return PerformAsgHandshake([this] { notify(); }, ctx, writeOffset);
    }

    void sendBytes(const void* data, uint32_t len) {
        SendAsgBytes([this] { notify(); }, ctx, writeOffset, data, len);
    }

    bool waitToHostDrained(std::chrono::milliseconds timeout) const {
        return WaitAsgToHostDrained(ctx, timeout);
    }

    bool waitReplyBytes(size_t expectedBytes, std::chrono::milliseconds timeout) {
        return WaitAsgReplyBytes(ctx, expectedBytes, timeout);
    }
};

struct AsgProcessGuard {
    FrameBuffer* fb = nullptr;
    uint32_t ctxId = 0;
    bool signalDeadOnExit = true;

    ~AsgProcessGuard() {
        if (fb && signalDeadOnExit) {
            fb->signalGuestProcessDead(ctxId);
        }
        GetAsgOperations().clear();
        AddressSpaceGraphicsContext::clear();
        AddressSpaceGraphicsContext::setConsumer({});
        if (fb) {
            fb->waitForAllPendingCleanups(std::chrono::seconds(2));
        }
    }
};

struct ScopedJoinThread {
    std::thread thread;
    std::function<void()> onTeardown;

    ~ScopedJoinThread() {
        if (onTeardown) {
            onTeardown();
        }
        if (thread.joinable()) {
            thread.join();
        }
    }
};

void InstallRendererConsumer(const std::shared_ptr<RendererImpl>& renderer) {
    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [renderer](const AsgConsumerCreateInfo& info, Stream* loadStream) {
            return renderer->addressSpaceGraphicsConsumerCreate(info, loadStream);
        },
        .destroy = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerDestroy(consumer);
        },
        .preSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerPreSave(consumer);
        },
        .globalPreSave = [renderer]() { renderer->pauseAllPreSave(); },
        .save = [renderer](void* consumer, Stream* stream) {
            renderer->addressSpaceGraphicsConsumerSave(consumer, stream);
        },
        .globalPostSave = [renderer]() { renderer->resumeAll(); },
        .postSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerPostSave(consumer);
        },
        .postLoad = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(consumer);
        },
        .globalPreLoad = []() {},
        .reloadRingConfig = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerReloadRingConfig(consumer);
        },
        .waitForPause = [renderer](void* consumer) {
            return renderer->addressSpaceGraphicsConsumerWaitForPause(consumer);
        },
        .cancelPreSave = [renderer](void* consumer) {
            renderer->addressSpaceGraphicsConsumerCancelPreSave(consumer);
        },
    });
}

}  // namespace seqno_drain_test

TEST_F(RenderThreadDeadlockTest, AsgDestroyDrainsOutOfOrderVkPacketForLiveProcess) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    constexpr uint32_t kCtxId = 12371;
    fb->createGraphicsProcessResources(kCtxId);
    auto renderer = std::make_shared<RendererImpl>();
    seqno_drain_test::InstallRendererConsumer(renderer);
    auto ops = GetAsgOperations();

    seqno_drain_test::AsgTestEndpoint exitingThread(ops, kCtxId, "deqp-exiting");
    seqno_drain_test::AsgTestEndpoint siblingThread(ops, kCtxId, "deqp-sibling");
    // Declared after endpoints so ASG RenderThreads stop before backing memory is freed.
    seqno_drain_test::AsgProcessGuard guard{fb, kCtxId};

    ASSERT_TRUE(exitingThread.performHandshake());
    ASSERT_TRUE(siblingThread.performHandshake());

    auto* seqnoPtr = fb->getProcessResources(kCtxId)->getSequenceNumberPtr();
    ASSERT_EQ(0u, seqnoPtr->load());

    // Exiting guest thread flushes async seqno=2 while sibling still holds seqno=1, then waits
    // until host RingStream::type1Read() empties to_host (matching ~AddressSpaceStream) before
    // releasing its virtio-gpu ring blob.
    const auto asyncSeqno2 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/2, /*traceId=*/102);
    exitingThread.sendBytes(asyncSeqno2.data(), static_cast<uint32_t>(asyncSeqno2.size()));
    ASSERT_TRUE(exitingThread.waitToHostDrained(seqno_drain_test::kWaitTimeout));

    std::atomic<bool> destroyStarted{false};
    std::atomic<bool> destroyDone{false};
    auto destroyPromise = std::make_shared<std::promise<void>>();
    std::future<void> destroyFuture = destroyPromise->get_future();
    seqno_drain_test::ScopedJoinThread destroyWorker{
        std::thread([ops, handle = exitingThread.handle, &destroyStarted, &destroyDone,
                     destroyPromise]() {
            destroyStarted.store(true, std::memory_order_release);
            ops.destroy_handle(handle);
            destroyDone.store(true, std::memory_order_release);
            destroyPromise->set_value();
        }),
        [fb, &destroyDone]() {
            if (!destroyDone.load(std::memory_order_acquire)) {
                fb->signalGuestProcessDead(kCtxId);
            }
        },
    };

    const auto startDeadline = std::chrono::steady_clock::now() + seqno_drain_test::kWaitTimeout;
    while (!destroyStarted.load(std::memory_order_acquire)) {
        ASSERT_LT(std::chrono::steady_clock::now(), startDeadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(seqno_drain_test::kSettleDelay);
    EXPECT_FALSE(destroyDone.load(std::memory_order_acquire))
        << "ASG destroy skipped pending out-of-order seqno=2 for a live process";

    // Sibling now submits seqno=1 and synchronous seqno=3; exitingThread must execute seqno=2
    // before exiting so seqno=3 does not deadlock behind a skipped sequence number.
    const auto asyncSeqno1 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/1, /*traceId=*/101);
    const auto syncSeqno3 = seqno_drain_test::BuildVkEnumerateInstanceVersionPacket(/*seqno=*/3);
    std::vector<uint8_t> siblingBatch;
    siblingBatch.insert(siblingBatch.end(), asyncSeqno1.begin(), asyncSeqno1.end());
    siblingBatch.insert(siblingBatch.end(), syncSeqno3.begin(), syncSeqno3.end());
    siblingThread.sendBytes(siblingBatch.data(), static_cast<uint32_t>(siblingBatch.size()));

    EXPECT_EQ(std::future_status::ready, destroyFuture.wait_for(seqno_drain_test::kWaitTimeout))
        << "Exiting ASG handle did not finish draining after seqno=1 arrived";
    EXPECT_TRUE(siblingThread.waitReplyBytes(sizeof(uint32_t) + sizeof(VkResult),
                                             seqno_drain_test::kWaitTimeout))
        << "Sibling thread stalled waiting for skipped seqno=2 before seqno=3";
    const auto seqnoDeadline = std::chrono::steady_clock::now() + seqno_drain_test::kWaitTimeout;
    while (seqnoPtr->load(std::memory_order_acquire) < 3u &&
           std::chrono::steady_clock::now() < seqnoDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(3u, seqnoPtr->load(std::memory_order_acquire));
}

TEST_F(RenderThreadDeadlockTest, AsgDestroyUnblocksPromptlyWhenGuestProcessDies) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    constexpr uint32_t kCtxId = 12372;
    fb->createGraphicsProcessResources(kCtxId);
    auto renderer = std::make_shared<RendererImpl>();
    seqno_drain_test::InstallRendererConsumer(renderer);
    auto ops = GetAsgOperations();

    seqno_drain_test::AsgTestEndpoint stuckThread(ops, kCtxId, "dying-proc-thread");
    seqno_drain_test::AsgProcessGuard guard{fb, kCtxId};

    ASSERT_TRUE(stuckThread.performHandshake());

    const auto asyncSeqno2 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/2, /*traceId=*/202);
    stuckThread.sendBytes(asyncSeqno2.data(), static_cast<uint32_t>(asyncSeqno2.size()));
    ASSERT_TRUE(stuckThread.waitToHostDrained(seqno_drain_test::kWaitTimeout));

    std::atomic<bool> destroyStarted{false};
    std::atomic<bool> destroyDone{false};
    auto destroyPromise = std::make_shared<std::promise<void>>();
    std::future<void> destroyFuture = destroyPromise->get_future();
    seqno_drain_test::ScopedJoinThread destroyWorker{
        std::thread([ops, handle = stuckThread.handle, &destroyStarted, &destroyDone,
                     destroyPromise]() {
            destroyStarted.store(true, std::memory_order_release);
            ops.destroy_handle(handle);
            destroyDone.store(true, std::memory_order_release);
            destroyPromise->set_value();
        }),
        [fb, &destroyDone]() {
            if (!destroyDone.load(std::memory_order_acquire)) {
                fb->signalGuestProcessDead(kCtxId);
            }
        },
    };

    const auto startDeadline = std::chrono::steady_clock::now() + seqno_drain_test::kWaitTimeout;
    while (!destroyStarted.load(std::memory_order_acquire)) {
        ASSERT_LT(std::chrono::steady_clock::now(), startDeadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(seqno_drain_test::kSettleDelay);
    EXPECT_FALSE(destroyDone.load(std::memory_order_acquire));

    // Context teardown marks the guest process dead synchronously, which must unblock the
    // graceful drain well before the 5 s fallback timeout.
    fb->signalGuestProcessDead(kCtxId);
    guard.signalDeadOnExit = false;

    EXPECT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::seconds(2)))
        << "ASG destroy did not unblock promptly after guest process death";
}

TEST_F(RenderThreadDeadlockTest, RenderThreadWaitForFinishedGracefullyTimesOutWithoutStoppingDecoders) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    constexpr uint32_t kCtxId = 12373;
    fb->createGraphicsProcessResources(kCtxId);

    std::mutex threadMu;
    RenderThread* capturedThread = nullptr;
    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [&threadMu, &capturedThread](const AsgConsumerCreateInfo& info,
                                               Stream* loadStream) -> ConsumerHandle {
            auto* thread = new RenderThread(info, loadStream);
            {
                std::lock_guard<std::mutex> lock(threadMu);
                capturedThread = thread;
            }
            thread->start();
            return static_cast<ConsumerHandle>(thread);
        },
        .destroy = [](ConsumerHandle consumer) {
            auto* thread = static_cast<RenderThread*>(consumer);
            thread->waitForFinished();
            {
                gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
                thread->sendExitSignal();
                thread->wait();
            }
            delete thread;
        },
        .preSave = [](ConsumerHandle) {},
        .globalPreSave = []() {},
        .save = [](ConsumerHandle, Stream*) {},
        .globalPostSave = []() {},
        .postSave = [](ConsumerHandle) {},
        .postLoad = [](ConsumerHandle) {},
        .globalPreLoad = []() {},
        .reloadRingConfig = [](ConsumerHandle) {},
    });

    std::vector<char> asgMemory(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    AddressSpaceCreateInfo createInfo = {};
    createInfo.handle = 1;
    createInfo.type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS;
    createInfo.createRenderThread = true;
    createInfo.externalAddr = asgMemory.data();
    createInfo.externalAddrSize = asgMemory.size();
    createInfo.virtioGpuContextId = kCtxId;
    createInfo.contextName = "graceful-timeout";
    createInfo.contextNameSize = 16;

    auto asg = std::make_unique<AddressSpaceGraphicsContext>(createInfo);
    struct LocalGuard {
        FrameBuffer* fb = nullptr;
        uint32_t ctxId = 0;
        std::unique_ptr<AddressSpaceGraphicsContext>* asg = nullptr;
        ~LocalGuard() {
            if (fb) {
                fb->signalGuestProcessDead(ctxId);
            }
            if (asg) {
                asg->reset();
            }
            AddressSpaceGraphicsContext::clear();
            AddressSpaceGraphicsContext::setConsumer({});
            if (fb) {
                fb->waitForAllPendingCleanups(std::chrono::seconds(2));
            }
        }
    } guard{fb, kCtxId, &asg};

    RenderThread* thread = nullptr;
    {
        std::lock_guard<std::mutex> lock(threadMu);
        thread = capturedThread;
    }
    ASSERT_NE(nullptr, thread);

    asg_context guestCtx = seqno_drain_test::AttachAsgView(asgMemory.data());
    uint32_t writeOffset = 0;
    auto notify = [&asg]() {
        AddressSpaceDevicePingInfo ping = {.metadata = ASG_NOTIFY_AVAILABLE};
        asg->perform(&ping);
    };
    ASSERT_TRUE(seqno_drain_test::PerformAsgHandshake(notify, guestCtx, writeOffset));

    const auto asyncSeqno2 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/2, /*traceId=*/302);
    seqno_drain_test::SendAsgBytes(notify, guestCtx, writeOffset, asyncSeqno2.data(),
                                   static_cast<uint32_t>(asyncSeqno2.size()));
    ASSERT_TRUE(seqno_drain_test::WaitAsgToHostDrained(guestCtx, seqno_drain_test::kWaitTimeout));

    // Bounded graceful wait must time out without forcing decoders to stop or skipping seqno=2.
    EXPECT_FALSE(thread->waitForFinishedGracefully(std::chrono::milliseconds(50)));
    EXPECT_FALSE(thread->isFinished());

    // Advance seqno=1 and verify the thread still decodes seqno=2 (proving waitForFinishedGracefully
    // left mDecodersShouldStop false).
    auto* seqnoPtr = fb->getProcessResources(kCtxId)->getSequenceNumberPtr();
    seqnoPtr->store(1u, std::memory_order_release);
    const auto seqnoDeadline = std::chrono::steady_clock::now() + seqno_drain_test::kWaitTimeout;
    while (seqnoPtr->load(std::memory_order_acquire) < 2u &&
           std::chrono::steady_clock::now() < seqnoDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(2u, seqnoPtr->load(std::memory_order_acquire));

    // Queue another blocked packet (seqno=4 without seqno=3) and verify forced waitForFinished()
    // via ASG destruction unblocks and exits cleanly.
    const auto asyncSeqno4 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/4, /*traceId=*/304);
    seqno_drain_test::SendAsgBytes(notify, guestCtx, writeOffset, asyncSeqno4.data(),
                                   static_cast<uint32_t>(asyncSeqno4.size()));
    ASSERT_TRUE(seqno_drain_test::WaitAsgToHostDrained(guestCtx, seqno_drain_test::kWaitTimeout));
    std::this_thread::sleep_for(seqno_drain_test::kSettleDelay);

    std::atomic<bool> destroyDone{false};
    auto destroyPromise = std::make_shared<std::promise<void>>();
    std::future<void> destroyFuture = destroyPromise->get_future();
    seqno_drain_test::ScopedJoinThread destroyWorker{
        std::thread([asgToDestroy = std::move(asg), &destroyDone, destroyPromise]() mutable {
            asgToDestroy.reset();
            destroyDone.store(true, std::memory_order_release);
            destroyPromise->set_value();
        }),
        [fb, &destroyDone]() {
            if (!destroyDone.load(std::memory_order_acquire)) {
                fb->signalGuestProcessDead(kCtxId);
            }
        },
    };
    EXPECT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::seconds(2)));
}

TEST_F(RenderThreadDeadlockTest, VirtioGpuContextDestroyUnblocksStuckAsgHandlePromptly) {
    auto fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    if (!fb->hasEmulationVk()) {
        GTEST_SKIP() << "Vulkan emulation not supported on this host.";
    }

    constexpr uint32_t kCtxId = 12374;
    constexpr uint32_t kResourceId = 1;
    auto renderer = std::make_shared<RendererImpl>();
    seqno_drain_test::InstallRendererConsumer(renderer);
    auto ops = GetAsgOperations();

    FeatureSet blobFeatures = {};
    struct stream_renderer_create_blob blobArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = 0,
        .size = kAsgConsumerRingStorageSize + kAsgWriteBufferSize,
    };
    auto resourceOpt = VirtioGpuResource::Create(blobFeatures, /*pageSize=*/4096, kCtxId,
                                                 kResourceId, /*createArgs=*/nullptr, &blobArgs,
                                                 /*handle=*/nullptr);
    ASSERT_TRUE(resourceOpt.has_value());

    auto contextOpt =
        VirtioGpuContext::Create(renderer, kCtxId, "ctx-destroy-seqno", /*capsetId=*/0);
    ASSERT_TRUE(contextOpt.has_value());
    seqno_drain_test::AsgProcessGuard guard{fb, kCtxId};

    ASSERT_EQ(0, contextOpt->CreateAddressSpaceGraphicsInstance(ops, *resourceOpt));
    const auto asgIt = contextOpt->AsgInstances().find(kResourceId);
    ASSERT_NE(asgIt, contextOpt->AsgInstances().end());
    const uint32_t asgHandle = asgIt->second;

    void* mappedAddr = nullptr;
    uint64_t mappedSize = 0;
    ASSERT_EQ(0, resourceOpt->Map(&mappedAddr, &mappedSize));
    ASSERT_NE(nullptr, mappedAddr);

    asg_context guestCtx = seqno_drain_test::AttachAsgView(static_cast<char*>(mappedAddr));
    uint32_t writeOffset = 0;
    auto notify = [ops, asgHandle]() {
        AddressSpaceDevicePingInfo ping = {.metadata = ASG_NOTIFY_AVAILABLE};
        ops.ping_at_hva(asgHandle, &ping);
    };
    ASSERT_TRUE(seqno_drain_test::PerformAsgHandshake(notify, guestCtx, writeOffset));

    const auto asyncSeqno2 = seqno_drain_test::BuildVkTraceAsyncPacket(/*seqno=*/2, /*traceId=*/402);
    seqno_drain_test::SendAsgBytes(notify, guestCtx, writeOffset, asyncSeqno2.data(),
                                   static_cast<uint32_t>(asyncSeqno2.size()));
    ASSERT_TRUE(seqno_drain_test::WaitAsgToHostDrained(guestCtx, seqno_drain_test::kWaitTimeout));
    std::this_thread::sleep_for(seqno_drain_test::kSettleDelay);

    // VirtioGpuContext::Destroy() must mark the process dead before destroying remaining ASG
    // handles so a RenderThread stuck on a missing seqno exits promptly instead of waiting 5 s.
    std::atomic<bool> destroyDone{false};
    auto destroyPromise = std::make_shared<std::promise<void>>();
    std::future<void> destroyFuture = destroyPromise->get_future();
    seqno_drain_test::ScopedJoinThread destroyWorker{
        std::thread([&contextOpt, ops, &destroyDone, destroyPromise]() {
            EXPECT_EQ(0, contextOpt->Destroy(ops));
            destroyDone.store(true, std::memory_order_release);
            destroyPromise->set_value();
        }),
        [fb, &destroyDone]() {
            if (!destroyDone.load(std::memory_order_acquire)) {
                fb->signalGuestProcessDead(kCtxId);
            }
        },
    };
    ASSERT_EQ(std::future_status::ready, destroyFuture.wait_for(std::chrono::seconds(2)))
        << "VirtioGpuContext::Destroy did not unblock stuck ASG handle promptly";
    guard.signalDeadOnExit = false;
}

TEST_F(FrameBufferTest, CleanupProcGLObjects) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    const uint64_t testPuid = 42;
    mRenderThreadInfo->setPuid(testPuid);
    EXPECT_EQ(testPuid, mRenderThreadInfo->m_glInfo->m_puid);

    HandleType context = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    EXPECT_NE((HandleType)0, context);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    EXPECT_TRUE(mFb->getEmulationGl()->hasProcOwnedResources());

    // Simulate render thread exit for this process before cleanupProcGLObjects
    mRenderThreadInfo->setPuid(0);
    mFb->signalGuestProcessDead(testPuid);
    mFb->waitForAllPendingCleanups();

    EXPECT_FALSE(mFb->getEmulationGl()->hasProcOwnedResources());
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());

    // Verify fallback thread context and surface tracking when puid == 0
    HandleType threadContext = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    EXPECT_NE((HandleType)0, threadContext);
    HandleType threadSurface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    EXPECT_NE((HandleType)0, threadSurface);
    EXPECT_TRUE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    mFb->drainGlRenderThreadResources();
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
}

TEST_F(FrameBufferTest, SnapshotPreserves64BitGuestPuidAndProcCleanup) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    // Re-initialize with NoDelayCloseColorBuffer so per-process ColorBuffer teardown is observed
    // immediately without waiting for the 1s delayed-close timer or an extra snapshot sweep.
    delete mRenderThreadInfo;
    mRenderThreadInfo = nullptr;
    FrameBuffer::finalize();
    mFb = nullptr;

    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.NoDelayCloseColorBuffer.setEnabled(true);
    ASSERT_TRUE(FrameBuffer::initialize(mWidth, mHeight, features, mUseSubWindow));
    mFb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, mFb);
    if (mUseSubWindow) {
        mFb->setupSubWindow((FBNativeWindowType)(uintptr_t)mWindow->getFramebufferNativeWindow(), 0,
                            0, mWidth, mHeight, mWidth, mHeight, mWindow->getDevicePixelRatio(), 0,
                            false, false);
        mWindow->messageLoop();
    }
    mRenderThreadInfo = new RenderThreadInfo();
    mRenderThreadInfo->initGl(mFb->getEmulationGl());

    constexpr uint64_t kTestPuid = 0x100000042ULL;
    mFb->createGraphicsProcessResources(kTestPuid);
    mRenderThreadInfo->setPuid(kTestPuid);

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    HandleType cb = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, cb);
    ASSERT_EQ(0, mFb->openColorBuffer(cb));

    MemStream threadStream;
    saveSnapshot();
    mRenderThreadInfo->onSave(&threadStream);

    // Clear thread-level puid and process resources before loading to confirm onLoad() restores
    // both even when VulkanSnapshots is disabled.
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    threadStream.rewind();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&threadStream));
    EXPECT_EQ(kTestPuid, mRenderThreadInfo->getPuid());
    EXPECT_NE(nullptr, mRenderThreadInfo->getProcessResources());

    const auto glPuids = mFb->getEmulationGl()->getGLPUIDs();
    EXPECT_NE(glPuids.end(), std::find(glPuids.begin(), glPuids.end(), kTestPuid));

    // Verify per-process cleanup finds the 64-bit puid entries in both EmulationGl and FrameBuffer.
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);
    mFb->signalGuestProcessDead(kTestPuid);
    mFb->waitForAllPendingCleanups();
    EXPECT_FALSE(mFb->getEmulationGl()->hasProcOwnedResources());
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    EXPECT_EQ(nullptr, mFb->findColorBuffer(cb));

    mFb->removeGraphicsProcessResources(kTestPuid);
}

TEST_F(FrameBufferTest, RenderThreadInfoOnLoadVulkanSnapshotsAndFallbacks) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    delete mRenderThreadInfo;
    mRenderThreadInfo = nullptr;
    FrameBuffer::finalize();
    mFb = nullptr;

    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.VulkanSnapshots.setEnabled(true);
    ASSERT_TRUE(FrameBuffer::initialize(mWidth, mHeight, features, mUseSubWindow));
    mFb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, mFb);
    if (mUseSubWindow) {
        mFb->setupSubWindow((FBNativeWindowType)(uintptr_t)mWindow->getFramebufferNativeWindow(), 0,
                            0, mWidth, mHeight, mWidth, mHeight, mWindow->getDevicePixelRatio(), 0,
                            false, false);
        mWindow->messageLoop();
    }
    mRenderThreadInfo = new RenderThreadInfo();
    mRenderThreadInfo->initGl(mFb->getEmulationGl());

    constexpr uint64_t kOuterPuid = 0x200000077ULL;
    constexpr uint64_t kGlFallbackPuid = 0x300000088ULL;
    constexpr uint32_t kVkCtxId = 777u;
    mFb->createGraphicsProcessResources(kOuterPuid);
    mFb->createGraphicsProcessResources(kGlFallbackPuid);
    mFb->createGraphicsProcessResources(kVkCtxId);

    auto writeThreadStream = [](MemStream* s, uint64_t outerPuid, std::optional<uint64_t> glPuid,
                                std::optional<uint32_t> vkCtxId) {
        s->putBe64(outerPuid);
        if (glPuid.has_value()) {
            s->putBe32(1);
            s->putBe32(0);
            s->putBe32(0);
            s->putBe32(0);
            s->putBe32(0);
            s->putBe32(0);
            s->putBe64(*glPuid);
            s->putBe64(0);
        } else {
            s->putBe32(0);
        }
        if (vkCtxId.has_value()) {
            s->putBe32(1);
            s->putBe32(*vkCtxId);
        } else {
            s->putBe32(0);
        }
        s->rewind();
    };

    // 1. VulkanSnapshots on: 64-bit outer m_puid round-trips and takes precedence over m_glInfo.
    mRenderThreadInfo->setPuid(kOuterPuid);
    mRenderThreadInfo->m_glInfo->m_puid = 0x11ULL;
    MemStream outerStream;
    mRenderThreadInfo->onSave(&outerStream);

    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);
    outerStream.rewind();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&outerStream));
    EXPECT_EQ(kOuterPuid, mRenderThreadInfo->getPuid());
    EXPECT_EQ(kOuterPuid, mRenderThreadInfo->m_glInfo->m_puid);
    EXPECT_EQ(mFb->getProcessResources(kOuterPuid).get(),
              mRenderThreadInfo->getProcessResources().get());

    // 2. Pre-attached processResources must be preserved across onLoad().
    std::shared_ptr<ProcessResources> preAttached = ProcessResources::create();
    ASSERT_NE(preAttached.get(), mFb->getProcessResources(kOuterPuid).get());
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(preAttached);
    outerStream.rewind();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&outerStream));
    EXPECT_EQ(kOuterPuid, mRenderThreadInfo->getPuid());
    EXPECT_EQ(preAttached.get(), mRenderThreadInfo->getProcessResources().get());

    // 3. VulkanSnapshots on with outer m_puid == 0: falls back to m_glInfo->m_puid.
    MemStream glFallbackStream;
    writeThreadStream(&glFallbackStream, /*outerPuid=*/0, kGlFallbackPuid, std::nullopt);
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&glFallbackStream));
    EXPECT_EQ(kGlFallbackPuid, mRenderThreadInfo->getPuid());
    EXPECT_EQ(mFb->getProcessResources(kGlFallbackPuid).get(),
              mRenderThreadInfo->getProcessResources().get());

    // 4. m_vkInfo->ctx_id fallback: valid ctx_id restores puid and processResources.
    //    Initialize VkDecoderGlobalState before m_vkInfo.emplace() constructs VkDecoder.
    vk::VulkanDispatch* vk =
        vk::vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(nullptr, vk);
    FeatureSet vkFeatures = {};
    vkFeatures.GlDirectMem.setEnabled(true);
    vkFeatures.VulkanSnapshots.setEnabled(true);
    auto vkEmu = vk::VkEmulation::create(vk, {}, vkFeatures);
    ASSERT_NE(nullptr, vkEmu);
    vk::VkDecoderGlobalState::initialize(vkEmu.get());
    struct VkStateGuard {
        RenderThreadInfo* info;
        ~VkStateGuard() {
            info->m_vkInfo.reset();
            vk::VkDecoderGlobalState::reset();
        }
    } vkStateGuard{mRenderThreadInfo};

    MemStream vkFallbackStream;
    writeThreadStream(&vkFallbackStream, /*outerPuid=*/0, std::nullopt, kVkCtxId);
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->m_vkInfo.reset();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&vkFallbackStream));
    EXPECT_EQ(static_cast<uint64_t>(kVkCtxId), mRenderThreadInfo->getPuid());
    EXPECT_EQ(mFb->getProcessResources(kVkCtxId).get(),
              mRenderThreadInfo->getProcessResources().get());

    // 5. m_vkInfo->ctx_id == INVALID_CONTEXT_ID must not be adopted as a guest puid.
    MemStream invalidVkStream;
    writeThreadStream(&invalidVkStream, /*outerPuid=*/0, std::nullopt,
                      RenderThread::INVALID_CONTEXT_ID);
    mRenderThreadInfo->setPuid(0);
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->m_vkInfo.reset();
    ASSERT_TRUE(mRenderThreadInfo->onLoad(&invalidVkStream));
    EXPECT_EQ(0ULL, mRenderThreadInfo->getPuid());
    EXPECT_EQ(nullptr, mRenderThreadInfo->getProcessResources());

    mRenderThreadInfo->m_vkInfo.reset();
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->setPuid(0);
    mFb->removeGraphicsProcessResources(kOuterPuid);
    mFb->removeGraphicsProcessResources(kGlFallbackPuid);
    mFb->removeGraphicsProcessResources(kVkCtxId);
}

// Guards idle RenderThreads restored before FrameBuffer::onLoad() (shared, snapshot-only,
// preload-only, and virtio-gpu mContextId precedence), verifying cleanupGuestProcess() tracking.
TEST_F(FrameBufferTest, SnapshotResumeRefreshesPreloadedRenderThreadProcessResources) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    constexpr uint64_t kSharedPuid = 0x100000101ULL;
    constexpr uint64_t kSnapshotOnlyPuid = 0x100000102ULL;
    constexpr uint64_t kPreloadOnlyPuid = 0x100000103ULL;
    constexpr uint32_t kVirtioCtxId = 12360u;
    constexpr uint64_t kCollidingPipePuid = 77ULL;

    mFb->createGraphicsProcessResources(kSharedPuid);
    mFb->createGraphicsProcessResources(kSnapshotOnlyPuid);
    mFb->createGraphicsProcessResources(kPreloadOnlyPuid);
    mFb->createGraphicsProcessResources(kVirtioCtxId);
    mFb->createGraphicsProcessResources(kCollidingPipePuid);

    MemStream sharedStream = saveRenderChannelStream(RenderThread::INVALID_CONTEXT_ID, kSharedPuid);
    MemStream snapshotOnlyStream =
        saveRenderChannelStream(RenderThread::INVALID_CONTEXT_ID, kSnapshotOnlyPuid);
    MemStream preloadOnlyStream =
        saveRenderChannelStream(RenderThread::INVALID_CONTEXT_ID, kPreloadOnlyPuid);
    MemStream virtioStream = saveRenderChannelStream(kVirtioCtxId, kCollidingPipePuid);

    // Exclude kPreloadOnlyPuid from the saved FrameBuffer snapshot.
    mFb->removeGraphicsProcessResources(kPreloadOnlyPuid);
    saveSnapshot();

    // Mutate pre-load process map so kSnapshotOnlyPuid is absent and kPreloadOnlyPuid is stale.
    mFb->removeGraphicsProcessResources(kSnapshotOnlyPuid);
    mFb->createGraphicsProcessResources(kPreloadOnlyPuid);

    std::weak_ptr<const ProcessResources> preLoadSharedWeak;
    std::weak_ptr<const ProcessResources> preLoadOnlyWeak;
    std::weak_ptr<const ProcessResources> preLoadVirtioWeak;
    const ProcessResources* preLoadSharedPtr = nullptr;
    const ProcessResources* preLoadOnlyPtr = nullptr;
    const ProcessResources* preLoadVirtioPtr = nullptr;
    {
        auto sharedRes = mFb->getProcessResources(kSharedPuid);
        auto onlyRes = mFb->getProcessResources(kPreloadOnlyPuid);
        auto virtioRes = mFb->getProcessResources(kVirtioCtxId);
        ASSERT_NE(nullptr, sharedRes);
        ASSERT_NE(nullptr, onlyRes);
        ASSERT_NE(nullptr, virtioRes);
        preLoadSharedWeak = sharedRes;
        preLoadOnlyWeak = onlyRes;
        preLoadVirtioWeak = virtioRes;
        preLoadSharedPtr = sharedRes.get();
        preLoadOnlyPtr = onlyRes.get();
        preLoadVirtioPtr = virtioRes.get();
    }

    // Load all 4 RenderThreads BEFORE FrameBuffer::onLoad() and wait until each has completed
    // RenderThreadInfo::onLoad() against the pre-load process map and reached Finished.
    RenderChannelGuard sharedChannel(
        std::make_unique<RenderChannelImpl>(&sharedStream, RenderThread::INVALID_CONTEXT_ID));
    RenderChannelGuard snapshotOnlyChannel(
        std::make_unique<RenderChannelImpl>(&snapshotOnlyStream, RenderThread::INVALID_CONTEXT_ID));
    RenderChannelGuard preloadOnlyChannel(
        std::make_unique<RenderChannelImpl>(&preloadOnlyStream, RenderThread::INVALID_CONTEXT_ID));
    RenderChannelGuard virtioChannel(
        std::make_unique<RenderChannelImpl>(&virtioStream, kVirtioCtxId));

    ASSERT_TRUE(waitForRenderThreadBindings(
        mRenderThreadInfo, {{kSharedPuid, preLoadSharedPtr},
                            {kSnapshotOnlyPuid, nullptr},
                            {kPreloadOnlyPuid, preLoadOnlyPtr},
                            {kCollidingPipePuid, preLoadVirtioPtr}}));
    // All 4 threads have passed setPuid() inside doSnapshotOp() (InProgress or Finished), so
    // waitForPausePreSnapshot() deterministically waits for SnapshotState::Finished before
    // FrameBuffer::onLoad() runs.
    sharedChannel.channel->renderThread()->waitForPausePreSnapshot();
    snapshotOnlyChannel.channel->renderThread()->waitForPausePreSnapshot();
    preloadOnlyChannel.channel->renderThread()->waitForPausePreSnapshot();
    virtioChannel.channel->renderThread()->waitForPausePreSnapshot();

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();

    // Resume all 4 idle threads without sending any guest commands. Each owning RenderThread
    // must swap out stale pre-load ProcessResources synchronously before resume() returns.
    sharedChannel.channel->renderThread()->resume();
    snapshotOnlyChannel.channel->renderThread()->resume();
    preloadOnlyChannel.channel->renderThread()->resume();
    virtioChannel.channel->renderThread()->resume();

    const auto postLoadShared = mFb->getProcessResources(kSharedPuid);
    const auto postLoadSnapshotOnly = mFb->getProcessResources(kSnapshotOnlyPuid);
    const auto postLoadVirtio = mFb->getProcessResources(kVirtioCtxId);
    ASSERT_NE(nullptr, postLoadShared);
    ASSERT_NE(nullptr, postLoadSnapshotOnly);
    ASSERT_NE(nullptr, postLoadVirtio);
    EXPECT_TRUE(preLoadSharedWeak.expired());
    EXPECT_TRUE(preLoadOnlyWeak.expired());
    EXPECT_TRUE(preLoadVirtioWeak.expired());

    const auto postByPuid = collectRenderThreadProcessResources(mRenderThreadInfo);
    auto expectSingleBinding = [&](uint64_t puid, const ProcessResources* expected) {
        const auto it = postByPuid.find(puid);
        ASSERT_NE(it, postByPuid.end());
        EXPECT_EQ(std::vector<const ProcessResources*>{expected}, it->second);
    };
    expectSingleBinding(kSharedPuid, postLoadShared.get());
    expectSingleBinding(kSnapshotOnlyPuid, postLoadSnapshotOnly.get());
    expectSingleBinding(kPreloadOnlyPuid, nullptr);
    expectSingleBinding(kCollidingPipePuid, postLoadVirtio.get());

    // An idle restored thread must be tracked by pointer in cleanupGuestProcess() immediately
    // after resume(), without waiting for a first guest command.
    mFb->signalGuestProcessDead(kSharedPuid);
    EXPECT_FALSE(mFb->waitForAllPendingCleanups(kCleanupPendingCheckDelay));
    sharedChannel.stopAndReset();
    EXPECT_TRUE(mFb->waitForAllPendingCleanups(kCleanupWaitTimeout));

    // Destroying the colliding pipe puid must not block on the virtio-gpu channel (keyed by
    // kVirtioCtxId).
    mFb->signalGuestProcessDead(kCollidingPipePuid);
    EXPECT_TRUE(mFb->waitForAllPendingCleanups(kCleanupWaitTimeout));

    snapshotOnlyChannel.stopAndReset();
    preloadOnlyChannel.stopAndReset();
    virtioChannel.stopAndReset();
    mFb->removeGraphicsProcessResources(kSnapshotOnlyPuid);
    mFb->removeGraphicsProcessResources(kVirtioCtxId);
}

TEST_F(FrameBufferTest, RenderThreadLoopSkipsInvalidContextIdPuid) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    auto channel = std::make_unique<RenderChannelImpl>(nullptr, RenderThread::INVALID_CONTEXT_ID);
    ASSERT_NE(nullptr, channel->renderThread());

    // Send the 4-byte flags header plus OP_rcGetRendererVersion so RenderThread::main() enters its
    // decode loop and processes a full command before we inspect its RenderThreadInfo.
    RenderChannel::Buffer req;
    const uint32_t flags = 0;
    const uint32_t opcode = OP_rcGetRendererVersion;
    const uint32_t packetLen = 8;
    req.resize(sizeof(flags) + packetLen);
    std::memcpy(req.data(), &flags, sizeof(flags));
    std::memcpy(req.data() + 4, &opcode, sizeof(opcode));
    std::memcpy(req.data() + 8, &packetLen, sizeof(packetLen));
    ASSERT_EQ(RenderChannel::IoResult::Ok, channel->tryWrite(std::move(req)));

    size_t bytesRead = 0;
    const auto deadlineUs = gfxstream::base::getUnixTimeUs() + 3'000'000;
    while (bytesRead < sizeof(GLint)) {
        RenderChannel::Buffer resp;
        ASSERT_EQ(RenderChannel::IoResult::Ok, channel->readBefore(&resp, deadlineUs));
        bytesRead += resp.size();
    }

    bool foundWorker = false;
    uint64_t workerPuid = RenderThread::INVALID_CONTEXT_ID;
    uint64_t workerGlPuid = RenderThread::INVALID_CONTEXT_ID;
    RenderThreadInfo::forAllRenderThreadInfos([&](RenderThreadInfo* info) {
        if (info == mRenderThreadInfo) {
            return;
        }
        foundWorker = true;
        workerPuid = info->getPuid();
        workerGlPuid = info->m_glInfo ? info->m_glInfo->m_puid : 0;
    });
    EXPECT_TRUE(foundWorker);
    EXPECT_EQ(0ULL, workerPuid);
    EXPECT_EQ(0ULL, workerGlPuid);

    channel->stop();
    channel.reset();
}

TEST_F(FrameBufferTest, SnapshotLoadClearsStaleUnownedEglImageAfterProcTeardown) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled (b/585980063).";
    }

    // Save a clean snapshot with no live GL objects.
    saveSnapshot();

    // Create a process-owned context and surface so onLoad() takes the per-process teardown branch
    // rather than the legacy-image force-cleanup shortcut.
    constexpr uint64_t kTestPuid = 42ULL;
    mFb->createGraphicsProcessResources(kTestPuid);
    mRenderThreadInfo->setPuid(kTestPuid);
    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    ASSERT_TRUE(mFb->bindContext(ctx, surface, surface));

    const auto* gl = LazyLoadedGLESv2Dispatch::get();
    GLuint tex = 0;
    gl->glGenTextures(1, &tex);
    ASSERT_NE(0u, tex);
    gl->glBindTexture(GL_TEXTURE_2D, tex);
    const uint8_t pixel[4] = {0x11, 0x22, 0x33, 0xFF};
    gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    gl->glBindTexture(GL_TEXTURE_2D, 0);

    // Create an EGL image with puid == 0 so it is tracked in mImages but excluded from
    // mProcOwnedEmulatedEglImages and survives per-process teardown during onLoad().
    mRenderThreadInfo->setPuid(0);
    HandleType orphanImage = mFb->createEmulatedEglImage(ctx, EGL_GL_TEXTURE_2D_KHR, tex);
    ASSERT_NE((HandleType)0, orphanImage);
    ASSERT_TRUE(mFb->bindContext(0, 0, 0));

    const auto before = mFb->getEmulationGl()->getGlResourceCounts();
    EXPECT_EQ(1u, before.contexts);
    EXPECT_EQ(1u, before.windows);
    EXPECT_EQ(1u, before.images);
    EXPECT_EQ(1u, before.procOwnedContexts);
    EXPECT_EQ(1u, before.procOwnedWindows);
    EXPECT_EQ(0u, before.procOwnedImages);
    EXPECT_TRUE(mFb->getEmulationGl()->hasProcOwnedResources());

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();

    EXPECT_TRUE(mFb->getEmulationGl()->getGlResourceCounts().empty());
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    EXPECT_FALSE(mFb->destroyEmulatedEglImage(orphanImage));
}

TEST_F(FrameBufferTest, CreateEmulatedEglFenceSyncWithoutCurrentContext) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    auto& glInfo = *mRenderThreadInfo->m_glInfo;
    ASSERT_EQ(nullptr, glInfo.currContext);
    ASSERT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());

    uint64_t sync = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, false, &sync);
    EXPECT_NE(0u, sync);

    EXPECT_NE(nullptr, glInfo.currContext);
    EXPECT_EQ(1u, glInfo.m_contextSet.size());
    EXPECT_EQ(1u, glInfo.m_windowSet.size());

    auto fenceSync = gl::EmulatedEglFenceSync::acquireFromHandle(sync);
    ASSERT_NE(nullptr, fenceSync);
    fenceSync->releaseGuestRef();

    mFb->drainGlRenderThreadResources();
    EXPECT_EQ(nullptr, glInfo.currContext);
    EXPECT_TRUE(glInfo.m_contextSet.empty());
    EXPECT_TRUE(glInfo.m_windowSet.empty());
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
}

TEST_F(FrameBufferTest, ReusePuidBeforeAsyncCleanupCompletes) {
    const uint64_t testPuid = 99;
    mFb->createGraphicsProcessResources(testPuid);
    std::shared_ptr<const ProcessResources> firstProcResources = mFb->getProcessResources(testPuid);
    ASSERT_NE(nullptr, firstProcResources);
    EXPECT_FALSE(firstProcResources->isGuestProcessDead());

    mRenderThreadInfo->setPuid(testPuid);
    mRenderThreadInfo->setProcessResources(firstProcResources);

    bool firstCleanupRan = false;
    int firstKey = 1;
    mFb->registerProcessCleanupCallback(&firstKey, testPuid, [&]() {
        firstCleanupRan = true;
    });

    // Signal first process dead while its RenderThreadInfo is still active.
    mFb->signalGuestProcessDead(testPuid);
    EXPECT_TRUE(firstProcResources->isGuestProcessDead());

    // Immediately reuse the same puid for a new guest process before the first cleanup finishes.
    mFb->createGraphicsProcessResources(testPuid);
    std::shared_ptr<const ProcessResources> secondProcResources =
        mFb->getProcessResources(testPuid);
    ASSERT_NE(nullptr, secondProcResources);
    EXPECT_NE(firstProcResources, secondProcResources);
    EXPECT_FALSE(secondProcResources->isGuestProcessDead());

    bool secondCleanupRan = false;
    int secondKey = 2;
    mRenderThreadInfo->setProcessResources(secondProcResources);
    mFb->registerProcessCleanupCallback(&secondKey, testPuid, [&]() {
        secondCleanupRan = true;
    });

    // Having switched mRenderThreadInfo to secondProcResources, the first process has no active
    // RenderThreadInfo anymore, so its async cleanup can complete without touching secondProcResources.
    mFb->waitForAllPendingCleanups();
    EXPECT_TRUE(firstCleanupRan);
    EXPECT_FALSE(secondCleanupRan);
    EXPECT_EQ(secondProcResources, mFb->getProcessResources(testPuid));

    // Now clean up the second process.
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->setPuid(0);
    mFb->signalGuestProcessDead(testPuid);
    mFb->waitForAllPendingCleanups();
    EXPECT_TRUE(secondCleanupRan);
}

TEST_F(FrameBufferTest, StuckRenderThreadDoesNotBlockOtherGuestProcessCleanup) {
    const uint64_t stuckPuid = 101;
    const uint64_t healthyPuid = 102;
    mFb->createGraphicsProcessResources(stuckPuid);
    mFb->createGraphicsProcessResources(healthyPuid);

    auto stuckResources = mFb->getProcessResources(stuckPuid);
    auto healthyResources = mFb->getProcessResources(healthyPuid);
    ASSERT_NE(nullptr, stuckResources);
    ASSERT_NE(nullptr, healthyResources);

    std::promise<void> healthyCleanupPromise;
    std::future<void> healthyCleanupFuture = healthyCleanupPromise.get_future();
    int healthyKey = 1;
    mRenderThreadInfo->setPuid(healthyPuid);
    mRenderThreadInfo->setProcessResources(healthyResources);
    mFb->registerProcessCleanupCallback(&healthyKey, healthyPuid,
                                        [&]() { healthyCleanupPromise.set_value(); });

    std::promise<void> stuckCleanupPromise;
    std::future<void> stuckCleanupFuture = stuckCleanupPromise.get_future();
    std::atomic<bool> stuckCleanupRan{false};
    int stuckKey = 2;
    mRenderThreadInfo->setPuid(stuckPuid);
    mRenderThreadInfo->setProcessResources(stuckResources);
    mFb->registerProcessCleanupCallback(&stuckKey, stuckPuid, [&]() {
        stuckCleanupRan.store(true);
        stuckCleanupPromise.set_value();
    });

    // Signal stuckPuid dead first while mRenderThreadInfo still keeps its RenderThread alive,
    // then signal healthyPuid dead behind it on m_processCleanupThread.
    mFb->signalGuestProcessDead(stuckPuid);
    mFb->signalGuestProcessDead(healthyPuid);

    // healthyPuid cleanup must run after stuckPuid's bounded wait slice requeues it, without
    // prematurely running stuckPuid's cleanup while its RenderThreadInfo is still live.
    ASSERT_EQ(std::future_status::ready, healthyCleanupFuture.wait_for(std::chrono::seconds(6)));
    EXPECT_FALSE(stuckCleanupRan.load());

    // Once stuckPuid's RenderThreadInfo exits, the requeued cleanup runs and completes.
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->setPuid(0);
    ASSERT_EQ(std::future_status::ready, stuckCleanupFuture.wait_for(std::chrono::seconds(6)));
    EXPECT_TRUE(stuckCleanupRan.load());
    EXPECT_TRUE(mFb->waitForAllPendingCleanups(std::chrono::seconds(2)));
}

TEST_F(FrameBufferTest, WaitForAllPendingCleanupsDoesNotReturnTrueWhileCleanupRequeued) {
    const uint64_t stuckPuid = 103;
    mFb->createGraphicsProcessResources(stuckPuid);
    auto stuckResources = mFb->getProcessResources(stuckPuid);
    ASSERT_NE(nullptr, stuckResources);

    std::promise<void> stuckCleanupPromise;
    std::future<void> stuckCleanupFuture = stuckCleanupPromise.get_future();
    std::atomic<bool> stuckCleanupRan{false};
    int stuckKey = 3;
    mRenderThreadInfo->setPuid(stuckPuid);
    mRenderThreadInfo->setProcessResources(stuckResources);
    mFb->registerProcessCleanupCallback(&stuckKey, stuckPuid, [&]() {
        stuckCleanupRan.store(true);
        stuckCleanupPromise.set_value();
    });

    mFb->signalGuestProcessDead(stuckPuid);

    // While stuckPuid's RenderThread is still alive, waitForAllPendingCleanups(4s) must time out
    // (return false) rather than returning true when attempt 0 requeues attempt 1 behind the
    // WorkerThread sync sentinel.
    const bool drainedWhileStuck = mFb->waitForAllPendingCleanups(std::chrono::seconds(4));
    EXPECT_FALSE(drainedWhileStuck);
    EXPECT_FALSE(stuckCleanupRan.load());

    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->setPuid(0);
    ASSERT_EQ(std::future_status::ready, stuckCleanupFuture.wait_for(std::chrono::seconds(6)));
    EXPECT_TRUE(mFb->waitForAllPendingCleanups(std::chrono::seconds(2)));
}

TEST_F(FrameBufferTest, FinalizeWhileStuckCleanupActiveStopsCleanlyWithoutHanging) {
    const uint64_t stuckPuid = 104;
    mFb->createGraphicsProcessResources(stuckPuid);
    auto stuckResources = mFb->getProcessResources(stuckPuid);
    ASSERT_NE(nullptr, stuckResources);

    mRenderThreadInfo->setPuid(stuckPuid);
    mRenderThreadInfo->setProcessResources(stuckResources);
    mFb->signalGuestProcessDead(stuckPuid);

    // Give the cleanup worker a moment to enter its wait slice while mRenderThreadInfo is still
    // attached, then finalize FrameBuffer and verify teardown completes promptly without wedging.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto start = std::chrono::steady_clock::now();
    FrameBuffer::finalize();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    mFb = nullptr;
    mRenderThreadInfo->setProcessResources(nullptr);
    mRenderThreadInfo->setPuid(0);
    delete mRenderThreadInfo;
    mRenderThreadInfo = nullptr;

    EXPECT_LT(elapsed, std::chrono::seconds(3));
}


TEST_F(FrameBufferTest, HeadlessPostAndDrainRenderThreadSurfaces) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType postCb = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, postCb);
    EXPECT_EQ(0, mFb->openColorBuffer(postCb));
    EXPECT_TRUE(mFb->post(postCb));
    EXPECT_EQ(postCb, mFb->getLastPostedColorBuffer());
    mFb->closeColorBuffer(postCb);

    mRenderThreadInfo->setPuid(0);
    HandleType surfaceCb = mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, surfaceCb);
    EXPECT_EQ(0, mFb->openColorBuffer(surfaceCb));

    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    EXPECT_TRUE(mFb->setEmulatedEglWindowSurfaceColorBuffer(surface, surfaceCb));
    EXPECT_EQ(surfaceCb, mFb->getEmulatedEglWindowSurfaceColorBufferHandle(surface));
    mFb->closeColorBuffer(surfaceCb);

    mFb->drainGlRenderThreadSurfaces();
    EXPECT_FALSE(mFb->getEmulationGl()->hasContextsOrWindowSurfaces());
    EXPECT_EQ((HandleType)0, mFb->getEmulatedEglWindowSurfaceColorBufferHandle(surface));
}

TEST_F(FrameBufferTest, CrossVersionRebindClearsContextData) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx2 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx2);
    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);

    // Bind GLES2 context, then rebind to GLES1 context and destroy GLES2 context.
    EXPECT_TRUE(mFb->bindContext(ctx2, surface, surface));
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));
    mFb->destroyEmulatedEglContext(ctx2);

    float dummyData[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    // m_gl2Dec.m_contextData must have been cleared on cross-version rebind so this does not UAF.
    mRenderThreadInfo->m_glInfo->m_gl2Dec.glVertexAttribPointerData(
        &mRenderThreadInfo->m_glInfo->m_gl2Dec, 0, 4, GL_FLOAT, GL_FALSE, 0, dummyData,
        sizeof(dummyData));

    // Reverse direction: rebind from GLES1 to a new GLES2 context and destroy GLES1 context.
    HandleType ctx2b = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx2b);
    EXPECT_TRUE(mFb->bindContext(ctx2b, surface, surface));
    mFb->destroyEmulatedEglContext(ctx1);

    mRenderThreadInfo->m_glInfo->m_glDec.glVertexPointerData(
        &mRenderThreadInfo->m_glInfo->m_glDec, 4, GL_FLOAT, 0, dummyData, sizeof(dummyData));

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx2b);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, CrossVersionTranslatorCallRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx2 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx2);
    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);

    // Bind GLES2 context and invoke GLES1 GET_CTX_CM() entry points via m_glDec.
    EXPECT_TRUE(mFb->bindContext(ctx2, surface, surface));
    (void)mRenderThreadInfo->m_glInfo->m_gl2Dec.glGetError();

    const GLfloat ambient[4] = {0.2f, 0.3f, 0.4f, 1.0f};
    GLfloat outParams[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    mRenderThreadInfo->m_glInfo->m_glDec.glLightfv(GL_LIGHT0, GL_AMBIENT, ambient);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, mRenderThreadInfo->m_glInfo->m_gl2Dec.glGetError());

    mRenderThreadInfo->m_glInfo->m_glDec.glGetLightfv(GL_LIGHT0, GL_AMBIENT, outParams);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, mRenderThreadInfo->m_glInfo->m_gl2Dec.glGetError());
    EXPECT_EQ(-1.0f, outParams[0]);

    // Bind GLES1 context and invoke a GLES2 GET_CTX_V2() entry point via m_gl2Dec.
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));
    (void)mRenderThreadInfo->m_glInfo->m_glDec.glGetError();

    mRenderThreadInfo->m_glInfo->m_gl2Dec.glUseProgram(0);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, mRenderThreadInfo->m_glInfo->m_glDec.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglContext(ctx2);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, EglFenceSyncWithGles1Context) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);

    auto& glDec = mRenderThreadInfo->m_glInfo->m_glDec;
    auto& gl2Dec = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));
    (void)glDec.glGetError();

    // EGL_KHR_fence_sync / EGL_KHR_wait_sync are valid with a GLES 1.1 context current,
    // even though the EGL translator routes them through the GLESv2 iface's internal_gl*Sync.
    constexpr uint64_t kWaitTimeoutNs = 5'000'000'000ULL;
    uint64_t syncHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, false, &syncHandle);
    EXPECT_NE(0u, syncHandle);
    EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

    if (syncHandle != 0) {
        auto fenceSync = gl::EmulatedEglFenceSync::acquireFromHandle(syncHandle);
        ASSERT_NE(nullptr, fenceSync);

        fenceSync->waitAsync();
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

        EXPECT_EQ(EGL_CONDITION_SATISFIED_KHR, fenceSync->wait(kWaitTimeoutNs));
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

        EXPECT_TRUE(fenceSync->isSignaled());
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

        fenceSync->releaseGuestRef();
        fenceSync.reset();
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());
    }

    // Also call eglGetSyncAttribKHR directly since EmulatedEglFenceSync::isSignaled()
    // returns true on EGL_FALSE.
    const EGLDispatch* egl = LazyLoadedEGLDispatch::get();
    EGLDisplay dpy = mFb->getEmulationGl()->getEglDisplay();
    EGLSyncKHR eglSync = egl->eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, nullptr);
    EXPECT_NE(EGL_NO_SYNC_KHR, eglSync);
    EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());
    if (eglSync != EGL_NO_SYNC_KHR) {
        EXPECT_EQ(EGL_CONDITION_SATISFIED_KHR,
                  egl->eglClientWaitSyncKHR(dpy, eglSync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                                            kWaitTimeoutNs));
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

        EGLint status = EGL_NONE;
        EXPECT_EQ((EGLBoolean)EGL_TRUE,
                  egl->eglGetSyncAttribKHR(dpy, eglSync, EGL_SYNC_STATUS_KHR, &status));
        EXPECT_EQ(EGL_SIGNALED_KHR, status);
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());

        EXPECT_EQ((EGLBoolean)EGL_TRUE, egl->eglDestroySyncKHR(dpy, eglSync));
        EXPECT_EQ((GLenum)GL_NO_ERROR, glDec.glGetError());
    }

    // Guest-facing GLES 3.0 sync entry points must still reject a GLES 1.1 context.
    EXPECT_EQ(nullptr, gl2Dec.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0));
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, glDec.glGetError());

    EXPECT_EQ((GLenum)GL_WAIT_FAILED, gl2Dec.glClientWaitSync(nullptr, 0, 0));
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, glDec.glGetError());

    gl2Dec.glWaitSync(nullptr, 0, GL_TIMEOUT_IGNORED);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, glDec.glGetError());

    gl2Dec.glDeleteSync(nullptr);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, glDec.glGetError());

    GLint syncVal = -1;
    gl2Dec.glGetSynciv(nullptr, GL_SYNC_STATUS, sizeof(syncVal), nullptr, &syncVal);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, glDec.glGetError());
    EXPECT_EQ(-1, syncVal);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, DeletedVboInVertexPointerDoesNotUaf) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    GLuint vbo = 0;
    gl1.glGenBuffers(1, &vbo);
    ASSERT_NE(0u, vbo);
    gl1.glBindBuffer(GL_ARRAY_BUFFER, vbo);

    GLfixed verts[9] = {
        0, 0, 0,
        0x10000, 0, 0,
        0, 0x10000, 0,
    };
    gl1.glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointerOffset(&gl1, 3, GL_FIXED, 0, 0);

    // Deleting the VBO must not leave GLESpointer with a dangling GLESbuffer* pointer.
    gl1.glDeleteBuffers(1, &vbo);
    gl1.glDrawArrays(GL_TRIANGLES, 0, 3);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl1.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1DrawArraysOutOfBoundsVertexPointerRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    GLfloat smallVerts[3] = {0.0f, 0.0f, 0.0f};
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointerData(&gl1, 3, GL_FLOAT, 0, smallVerts, sizeof(smallVerts));
    (void)gl1.glGetError();

    // Requesting 10000 vertices from a 1-vertex buffer must be rejected.
    gl1.glDrawArrays(GL_TRIANGLES, 0, 10000);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl1.glGetError());

    // Negative first index must be rejected with GL_INVALID_VALUE.
    gl1.glDrawArrays(GL_TRIANGLES, -1, 1);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl1.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1DrawArraysNeededBytesExceedingInt32MaxRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    GLfloat smallVerts[6] = {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
    };
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    // Use a large stride (0x40000000) with a client pointer so that totalVerts (3) is within
    // INT32_MAX / 16, but neededBytes ((3 - 1) * 0x40000000 + 12) exceeds INT32_MAX.
    gl1.glVertexPointerWithDataSize(3, GL_FLOAT, 0x40000000, smallVerts, sizeof(smallVerts));
    (void)gl1.glGetError();

    gl1.glDrawArrays(GL_TRIANGLES, 0, 3);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl1.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1DrawElementsOutOfBoundsIboOffsetRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    GLfloat verts[9] = {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
    };
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointerData(&gl1, 3, GL_FLOAT, 0, verts, sizeof(verts));

    GLuint ibo = 0;
    gl1.glGenBuffers(1, &ibo);
    ASSERT_NE(0u, ibo);
    gl1.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    GLushort indices[3] = {0, 1, 2};
    gl1.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    (void)gl1.glGetError();

    // Out-of-bounds byte offset into the 6-byte IBO must be rejected.
    gl1.glDrawElementsOffset(&gl1, GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 0x100000);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl1.glGetError());

    gl1.glDeleteBuffers(1, &ibo);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, DrawElementsDataExceedingDatalenRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType ctx2 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx2);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);

    GLfloat verts[12] = {
        0.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
    };
    GLushort smallIndices[3] = {0, 1, 2};

    // GLES1 s_glDrawElementsData with count * 2 > datalen must return without OOB read.
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));
    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointerData(&gl1, 4, GL_FLOAT, 0, verts, sizeof(verts));
    gl1.glDrawElementsData(&gl1, GL_TRIANGLES, 100000, GL_UNSIGNED_SHORT, smallIndices,
                           sizeof(smallIndices));

    // GLES2/3 s_glDrawElementsData and s_glDrawElementsInstancedDataAEMU with count * 2 > datalen.
    EXPECT_TRUE(mFb->bindContext(ctx2, surface, surface));
    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    gl2.glEnableVertexAttribArray(0);
    gl2.glVertexAttribPointerData(&gl2, 0, 4, GL_FLOAT, GL_FALSE, 0, verts, sizeof(verts));
    gl2.glDrawElementsData(&gl2, GL_TRIANGLES, 100000, GL_UNSIGNED_SHORT, smallIndices,
                           sizeof(smallIndices));
    gl2.glDrawElementsInstancedDataAEMU(&gl2, GL_TRIANGLES, 100000, GL_UNSIGNED_SHORT, smallIndices,
                                        1, sizeof(smallIndices));

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglContext(ctx2);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1ConvertIndirectLargeUintIndexRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    GLfixed fixedVerts[12] = {
        0, 0, 0, 0x10000,
        0x10000, 0, 0, 0x10000,
        0, 0x10000, 0, 0x10000,
    };
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointerData(&gl1, 4, GL_FIXED, 0, fixedVerts, sizeof(fixedVerts));
    (void)gl1.glGetError();

    // Index 0x40000000u would overflow 32-bit attribSize * maxElements in convertIndirect.
    GLuint hugeIndices[3] = {0u, 1u, 0x40000000u};
    gl1.glDrawElementsData(&gl1, GL_TRIANGLES, 3, GL_UNSIGNED_INT, hugeIndices,
                           sizeof(hugeIndices));
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl1.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles2ValidateAtt0PreDrawLargeUintIndexDoesNotOverflow) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx2 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_2);
    ASSERT_NE((HandleType)0, ctx2);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx2, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    GLfloat verts[12] = {
        0.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
    };
    // Leave attribute 0 disabled and enable attribute 1 with a client array so
    // drawWithEmulations enters both needClientVBOSetup and needAtt0PreDrawValidation().
    gl2.glDisableVertexAttribArray(0);
    gl2.glEnableVertexAttribArray(1);
    gl2.glVertexAttribPointerData(&gl2, 1, 4, GL_FLOAT, GL_FALSE, 0, verts, sizeof(verts));
    (void)gl2.glGetError();

    // Huge GL_UNSIGNED_INT index must be rejected with GL_OUT_OF_MEMORY instead of overflowing 4 * newLen.
    GLuint hugeIndices[3] = {0u, 1u, 0x40000000u};
    gl2.glDrawElementsData(&gl2, GL_TRIANGLES, 3, GL_UNSIGNED_INT, hugeIndices,
                           sizeof(hugeIndices));
    EXPECT_EQ((GLenum)GL_OUT_OF_MEMORY, gl2.glGetError());

    // Bound IBO with non-zero byte offset must resolve against the IBO buffer rather than
    // dereferencing the integer offset as a host pointer.
    GLuint ibo = 0;
    gl2.glGenBuffers(1, &ibo);
    ASSERT_NE(0u, ibo);
    gl2.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    GLushort paddedIndices[5] = {0xffff, 0xffff, 0, 1, 2};
    gl2.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(paddedIndices), paddedIndices, GL_STATIC_DRAW);
    (void)gl2.glGetError();

    gl2.glDrawElementsOffset(&gl2, GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 4);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());

    // Out-of-bounds IBO offset must fail with GL_INVALID_OPERATION.
    gl2.glDrawElementsOffset(&gl2, GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 0x10000);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    gl2.glDeleteBuffers(1, &ibo);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx2);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles3InvalidateFramebufferWithZeroAttachments) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx3 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx3);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx3, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    gl2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    (void)gl2.glGetError();

    // A count of 0 is a legal no-op. It used to index an empty std::vector, which hardened libc++
    // turns into a trap that kills the emulator (b/582922278). The decoder always passes a
    // non-null pointer, even for an empty list, so try that as well as a null one.
    const GLenum unusedAttachment = GL_COLOR;
    gl2.glInvalidateFramebuffer(GL_FRAMEBUFFER, 0, nullptr);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    gl2.glInvalidateFramebuffer(GL_FRAMEBUFFER, 0, &unusedAttachment);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    gl2.glInvalidateSubFramebuffer(GL_FRAMEBUFFER, 0, nullptr, 0, 0, 1, 1);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    gl2.glInvalidateSubFramebuffer(GL_FRAMEBUFFER, 0, &unusedAttachment, 0, 0, 1, 1);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());

    // A negative count is GL_INVALID_VALUE.
    gl2.glInvalidateFramebuffer(GL_FRAMEBUFFER, -1, nullptr);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());
    gl2.glInvalidateSubFramebuffer(GL_FRAMEBUFFER, -1, nullptr, 0, 0, 1, 1);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());

    // Non-empty lists still reach the driver intact: GL_COLOR/GL_DEPTH/GL_STENCIL are translated
    // for the emulated default framebuffer, and user FBO attachments are passed through as is.
    const GLenum defaultFbAttachments[] = {GL_COLOR, GL_DEPTH, GL_STENCIL};
    gl2.glInvalidateFramebuffer(GL_FRAMEBUFFER, 3, defaultFbAttachments);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    GLuint fbo = 0;
    gl2.glGenFramebuffers(1, &fbo);
    gl2.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    const GLenum fboAttachment = GL_COLOR_ATTACHMENT0;
    gl2.glInvalidateSubFramebuffer(GL_FRAMEBUFFER, 1, &fboAttachment, 0, 0, 1, 1);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    gl2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gl2.glDeleteFramebuffers(1, &fbo);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx3);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1CompressedTexSubImage2DOverflowRejected) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    std::vector<uint8_t> dummyData(1024 + 64, 0);
    (void)gl1.glGetError();

    // width = 0x40000010, height = 1 would overflow 32-bit width * height * 4 in uncompressTexture.
    gl1.glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0x40000010, 1, GL_PALETTE8_RGBA8_OES,
                                  static_cast<GLsizei>(dummyData.size()), dummyData.data());
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl1.glGetError());

    // imageSize smaller than the 1024-byte palette for GL_PALETTE8_RGBA8_OES must also be rejected.
    gl1.glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_PALETTE8_RGBA8_OES, 16,
                                  dummyData.data());
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl1.glGetError());

    // level > 0 in glCompressedTexSubImage2D must allocate for the full width x height rather
    // than shifting width/height down by level and causing glTexSubImage2D to overread.
    gl1.glCompressedTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 8, 8, GL_PALETTE8_RGBA8_OES,
                                  static_cast<GLsizei>(dummyData.size()), dummyData.data());
    (void)gl1.glGetError();

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1GetLightAndMaterialInvalidEnumDoesNotLeakStack) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
    ASSERT_NE((HandleType)0, ctx1);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx1, surface, surface));

    auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
    (void)gl1.glGetError();

    // Invalid light index must fail with GL_INVALID_ENUM and leave params untouched.
    GLfixed lightParams[4] = {-12345, -12345, -12345, -12345};
    gl1.glGetLightxv(GL_LIGHT0 + 8, GL_AMBIENT, lightParams);
    EXPECT_EQ((GLenum)GL_INVALID_ENUM, gl1.glGetError());
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(-12345, lightParams[i]);
    }

    // 1-component light query (GL_SPOT_EXPONENT) must only write params[0] and not clobber params[1].
    gl1.glLightx(GL_LIGHT0, GL_SPOT_EXPONENT, 5 << 16);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl1.glGetError());
    GLfixed spotExpAndSentinel[2] = {-1, 0x77777777};
    gl1.glGetLightxv(GL_LIGHT0, GL_SPOT_EXPONENT, spotExpAndSentinel);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl1.glGetError());
    EXPECT_EQ(5 << 16, spotExpAndSentinel[0]);
    EXPECT_EQ(0x77777777, spotExpAndSentinel[1]);

    // Invalid material face must fail with GL_INVALID_ENUM and leave params untouched.
    GLfixed matParams[4] = {-54321, -54321, -54321, -54321};
    gl1.glGetMaterialxv(0, GL_AMBIENT, matParams);
    EXPECT_EQ((GLenum)GL_INVALID_ENUM, gl1.glGetError());
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(-54321, matParams[i]);
    }

    // Valid glGetMaterialxv must convert floats to fixed-point via F2X.
    gl1.glGetMaterialxv(GL_FRONT, GL_DIFFUSE, matParams);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl1.glGetError());
    EXPECT_EQ(0x10000, matParams[3]);

    // GL_AMBIENT_AND_DIFFUSE is not a valid getter parameter for glGetMaterial(f/x)v per
    // Section 6.1.3 of the GLES 1.1 spec, and must fail with GL_INVALID_ENUM leaving params untouched.
    GLfixed ambientAndDiffuseParams[4] = {-999, -999, -999, -999};
    gl1.glGetMaterialxv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, ambientAndDiffuseParams);
    EXPECT_EQ((GLenum)GL_INVALID_ENUM, gl1.glGetError());
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(-999, ambientAndDiffuseParams[i]);
    }

    // GL_EMISSION is not a valid glLightxv parameter and must fail with GL_INVALID_ENUM without
    // reading past a 1-element buffer.
    GLfixed oneFixed = 0x10000;
    gl1.glLightxv(GL_LIGHT0, GL_EMISSION, &oneFixed);
    EXPECT_EQ((GLenum)GL_INVALID_ENUM, gl1.glGetError());

    // glTexEnviv + glGetTexEnviv / glGetTexEnvfv on GL_TEXTURE_ENV_COLOR must copy all 4 elements
    // and convert properly across int/float types.
    GLint envColorIn[4] = {10, 20, 30, 40};
    gl1.glTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envColorIn);
    GLint envColorOutI[4] = {};
    gl1.glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envColorOutI);
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(envColorIn[i], envColorOutI[i]);
    }
    GLfixed envModeX[2] = {-1, 0x55555555};
    gl1.glGetTexEnvxv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, envModeX);
    EXPECT_EQ((GLfixed)GL_MODULATE, envModeX[0]);
    EXPECT_EQ(0x55555555, envModeX[1]);

    // glGetTexGenxvOES / glGetTexGenfvOES on GL_TEXTURE_GEN_MODE_OES must return the unscaled
    // enum value and only write params[0].
    gl1.glTexGeniOES(GL_TEXTURE_GEN_STR_OES, GL_TEXTURE_GEN_MODE_OES, GL_REFLECTION_MAP_OES);
    GLfixed texGenModeX[2] = {-1, 0x66666666};
    gl1.glGetTexGenxvOES(GL_TEXTURE_GEN_STR_OES, GL_TEXTURE_GEN_MODE_OES, texGenModeX);
    EXPECT_EQ((GLfixed)GL_REFLECTION_MAP_OES, texGenModeX[0]);
    EXPECT_EQ(0x66666666, texGenModeX[1]);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx1);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles2CrossVaoClientPointerDataRetainedWithoutUaf) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    GLuint vaos[2] = {0, 0};
    gl2.glGenVertexArrays(2, vaos);
    ASSERT_NE(0u, vaos[0]);
    ASSERT_NE(0u, vaos[1]);

    GLfloat smallVerts[12] = {
        0.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
    };
    gl2.glBindVertexArray(vaos[0]);
    gl2.glEnableVertexAttribArray(0);
    gl2.glVertexAttribPointerData(&gl2, 0, 4, GL_FLOAT, GL_FALSE, 0, smallVerts,
                                  sizeof(smallVerts));

    // Switch to vao[1] and upload a larger buffer to attribute 0, forcing m_contextData
    // to reallocate its per-attribute staging buffer for index 0.
    std::vector<GLfloat> largeVerts(4096, 0.5f);
    gl2.glBindVertexArray(vaos[1]);
    gl2.glEnableVertexAttribArray(0);
    gl2.glVertexAttribPointerData(&gl2, 0, 4, GL_FLOAT, GL_FALSE, 0, largeVerts.data(),
                                  static_cast<GLuint>(largeVerts.size() * sizeof(GLfloat)));

    // Rebinding vao[0] and drawing must use vao[0]'s owned copy rather than a dangling
    // pointer into m_contextData's old buffer.
    gl2.glBindVertexArray(vaos[0]);
    (void)gl2.glGetError();
    gl2.glDrawArrays(GL_TRIANGLES, 0, 3);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());

    gl2.glBindVertexArray(0);
    gl2.glDeleteVertexArrays(2, vaos);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, GlesPointerOnLoadClampsValuesAndPreservesStreamAlignment) {
    MemStream stream;
    stream.putBe32(4);                      // m_size
    stream.putBe32(GL_FLOAT);               // m_type
    stream.putBe32(0);                      // m_stride
    stream.putByte(0);                      // m_enabled
    stream.putByte(0);                      // m_normalize
    stream.putByte(GLESpointer::VALUE);     // m_attribType
    stream.putBe32(0);                      // m_bufferName
    stream.putBe32(0);                      // m_buffOffset
    stream.putByte(0);                      // m_isInt
    stream.putBe32(0);                      // m_divisor
    stream.putBe32(0);                      // m_bindingIndex
    stream.putBe32(0);                      // m_reloffset

    constexpr uint32_t kExcessValueCount = 10;
    stream.putBe32(kExcessValueCount);      // m_valueCount (> 4)
    for (uint32_t i = 0; i < kExcessValueCount; ++i) {
        GLfloat val = static_cast<GLfloat>(i + 1);
        stream.write(&val, sizeof(GLfloat));
    }
    constexpr uint32_t kSentinel = 0x12345678u;
    stream.putBe32(kSentinel);

    GLESpointer ptr(&stream);
    EXPECT_EQ(4u, ptr.getValueCount());
    const GLfloat* values = ptr.getValues();
    ASSERT_NE(nullptr, values);
    EXPECT_FLOAT_EQ(1.0f, values[0]);
    EXPECT_FLOAT_EQ(2.0f, values[1]);
    EXPECT_FLOAT_EQ(3.0f, values[2]);
    EXPECT_FLOAT_EQ(4.0f, values[3]);
    EXPECT_EQ(kSentinel, stream.getBe32());

    // Negative serialized m_dataSize (0xFFFFFFFF / -1) on an ARRAY pointer must not throw
    // std::bad_alloc and must reset dataSize / dataCapacity to 0 and arrayData to nullptr.
    MemStream negArrayStream;
    negArrayStream.putBe32(4);                      // m_size
    negArrayStream.putBe32(GL_FLOAT);               // m_type
    negArrayStream.putBe32(0);                      // m_stride
    negArrayStream.putByte(0);                      // m_enabled
    negArrayStream.putByte(0);                      // m_normalize
    negArrayStream.putByte(GLESpointer::ARRAY);     // m_attribType
    negArrayStream.putBe32(0);                      // m_bufferName
    negArrayStream.putBe32(0xFFFFFFFFu);            // m_dataSize (-1 when signed)
    negArrayStream.putBe32(0);                      // m_buffOffset
    negArrayStream.putByte(0);                      // m_isInt
    negArrayStream.putBe32(0);                      // m_divisor
    negArrayStream.putBe32(0);                      // m_bindingIndex
    negArrayStream.putBe32(0);                      // m_reloffset
    negArrayStream.putBe32(0);                      // m_valueCount

    GLESpointer negArrayPtr(&negArrayStream);
    EXPECT_EQ(GLESpointer::ARRAY, negArrayPtr.getAttribType());
    EXPECT_EQ(0, negArrayPtr.getDataSize());
    EXPECT_EQ(0u, negArrayPtr.getDataCapacity());
    EXPECT_EQ(nullptr, negArrayPtr.getArrayData());
    EXPECT_EQ(nullptr, negArrayPtr.getData());
}

TEST_F(FrameBufferTest, GlesPointerSetArrayAndCopyMoveSemantics) {
    GLfloat verts[4] = {1.0f, 2.0f, 3.0f, 4.0f};

    // 1. setArray with data != nullptr && dataSize == 0 retains m_data without copying.
    GLESpointer unownedPtr;
    unownedPtr.setArray(4, GL_FLOAT, 0, verts, 0);
    EXPECT_EQ(verts, unownedPtr.getArrayData());
    EXPECT_EQ(verts, unownedPtr.getData());
    EXPECT_EQ(0, unownedPtr.getDataSize());

    // 2. setArray with data == nullptr && dataSize > 0 resets m_dataSize to 0 and m_data to nullptr.
    GLESpointer nullPtr;
    nullPtr.setArray(4, GL_FLOAT, 0, nullptr, 64);
    EXPECT_EQ(nullptr, nullPtr.getArrayData());
    EXPECT_EQ(nullptr, nullPtr.getData());
    EXPECT_EQ(0, nullPtr.getDataSize());
    EXPECT_EQ(0u, nullPtr.getDataCapacity());

    // Null-array onSave/onLoad round-trip must write/read size 0 cleanly.
    MemStream nullStream;
    nullPtr.onSave(&nullStream);
    GLESpointer loadedNullPtr(&nullStream);
    EXPECT_EQ(nullptr, loadedNullPtr.getData());
    EXPECT_EQ(0, loadedNullPtr.getDataSize());

    // 3. Copy constructor and copy assignment re-bind m_data to the new instance's m_ownData.
    GLESpointer copyAssigned;
    {
        GLESpointer original;
        original.setArray(4, GL_FLOAT, 0, verts, sizeof(verts));
        ASSERT_NE(nullptr, original.getData());
        EXPECT_NE(verts, original.getData());

        GLESpointer copyConstructed(original);
        EXPECT_NE(original.getData(), copyConstructed.getData());
        EXPECT_EQ(0, memcmp(copyConstructed.getData(), verts, sizeof(verts)));

        copyAssigned = original;
        EXPECT_NE(original.getData(), copyAssigned.getData());
        EXPECT_EQ(0, memcmp(copyAssigned.getData(), verts, sizeof(verts)));

        // Overwrite original; copies must retain their own buffer and data.
        GLfloat otherVerts[4] = {9.0f, 8.0f, 7.0f, 6.0f};
        original.setArray(4, GL_FLOAT, 0, otherVerts, sizeof(otherVerts));
        EXPECT_EQ(0, memcmp(copyConstructed.getData(), verts, sizeof(verts)));
    }
    EXPECT_EQ(0, memcmp(copyAssigned.getData(), verts, sizeof(verts)));

    // 4. Move constructor and move assignment transfer ownership and point m_data to the new buffer.
    GLESpointer moveConstructed(std::move(copyAssigned));
    EXPECT_EQ(nullptr, copyAssigned.getData());
    EXPECT_EQ(0, copyAssigned.getDataSize());
    ASSERT_NE(nullptr, moveConstructed.getData());
    EXPECT_EQ(static_cast<GLsizei>(sizeof(verts)), moveConstructed.getDataSize());
    EXPECT_EQ(0, memcmp(moveConstructed.getData(), verts, sizeof(verts)));

    GLESpointer moveAssigned;
    moveAssigned = std::move(moveConstructed);
    EXPECT_EQ(nullptr, moveConstructed.getData());
    EXPECT_EQ(0, moveConstructed.getDataSize());
    ASSERT_NE(nullptr, moveAssigned.getData());
    EXPECT_EQ(static_cast<GLsizei>(sizeof(verts)), moveAssigned.getDataSize());
    EXPECT_EQ(0, memcmp(moveAssigned.getData(), verts, sizeof(verts)));

    // 5. Reconfiguring an ARRAY pointer via setValue clears owned array data and preserves VALUE state across copy/move.
    GLfloat constVals[4] = {10.0f, 20.0f, 30.0f, 40.0f};
    moveAssigned.setValue(4, constVals);
    EXPECT_EQ(GLESpointer::VALUE, moveAssigned.getAttribType());
    EXPECT_EQ(nullptr, moveAssigned.getArrayData());
    EXPECT_EQ(0, moveAssigned.getDataSize());
    EXPECT_EQ(moveAssigned.getValues(), moveAssigned.getData());

    GLESpointer valueCopied(moveAssigned);
    EXPECT_EQ(GLESpointer::VALUE, valueCopied.getAttribType());
    EXPECT_EQ(nullptr, valueCopied.getArrayData());
    EXPECT_EQ(0, valueCopied.getDataSize());
    EXPECT_EQ(valueCopied.getValues(), valueCopied.getData());

    GLESpointer valueMoved(std::move(valueCopied));
    EXPECT_EQ(GLESpointer::VALUE, valueMoved.getAttribType());
    EXPECT_EQ(nullptr, valueMoved.getArrayData());
    EXPECT_EQ(0, valueMoved.getDataSize());
    EXPECT_EQ(valueMoved.getValues(), valueMoved.getData());
}


TEST_F(FrameBufferTest, Gles3GetIntegeriVAndVertexAttribMaxIndexBoundsChecked) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_1);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    const GLenum kIndexedTargets[] = {
        GL_TRANSFORM_FEEDBACK_BUFFER_BINDING,
        GL_UNIFORM_BUFFER_BINDING,
        GL_ATOMIC_COUNTER_BUFFER_BINDING,
        GL_SHADER_STORAGE_BUFFER_BINDING,
    };
    for (GLenum target : kIndexedTargets) {
        GLint val32 = -1;
        gl2.glGetIntegeri_v(target, 0x7fffffffu, &val32);
        EXPECT_EQ(0, val32);

        GLint64 val64 = -1;
        gl2.glGetInteger64i_v(target, 0x7fffffffu, &val64);
        EXPECT_EQ(0, val64);
    }

    // Attribute index 16 (== kMaxVertexAttributes) must not index past the 16-element
    // VAO attribute vector.
    constexpr GLuint kOutOfBoundsAttrib = 16;
    GLfloat verts[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    (void)gl2.glGetError();
    gl2.glEnableVertexAttribArray(kOutOfBoundsAttrib);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());
    gl2.glDisableVertexAttribArray(kOutOfBoundsAttrib);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());
    gl2.glVertexAttribPointerData(&gl2, kOutOfBoundsAttrib, 4, GL_FLOAT, GL_FALSE, 0, verts,
                                  sizeof(verts));
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());
    gl2.glVertexAttribBinding(kOutOfBoundsAttrib, 0);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());
    gl2.glVertexAttribFormat(kOutOfBoundsAttrib, 4, GL_FLOAT, GL_FALSE, 0);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.glGetError());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles2DetachShaderWithProgramHandleDoesNotConfuseTypes) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_1);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    GLuint prog1 = gl2.glCreateProgram_dec(&gl2);
    GLuint prog2 = gl2.glCreateProgram_dec(&gl2);
    ASSERT_NE(0u, prog1);
    ASSERT_NE(0u, prog2);
    (void)gl2.glGetError();

    // 1. Attempting to attach a program handle as a shader must fail with GL_INVALID_OPERATION.
    gl2.glAttachShader_dec(&gl2, prog1, prog2);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    // 2. Attempting to detach a program handle as a shader must fail with GL_INVALID_OPERATION.
    gl2.glDetachShader_dec(&gl2, prog1, prog2);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    // 3. Attaching and detaching a valid shader handle exercises s_detachShader cleanly.
    GLuint vs = gl2.glCreateShader_dec(&gl2, GL_VERTEX_SHADER);
    ASSERT_NE(0u, vs);
    gl2.glAttachShader_dec(&gl2, prog1, vs);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());
    gl2.glDetachShader_dec(&gl2, prog1, vs);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.glGetError());

    // 4. Passing a shader handle instead of a program handle to program APIs must be
    // rejected with GL_INVALID_OPERATION without type confusion.
    gl2.glUseProgram_dec(&gl2, vs);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    (void)gl2.glGetUniformLocation_dec(&gl2, vs, "u_test");
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    gl2.glProgramUniform1i_dec(&gl2, vs, 0, 1);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.glGetError());

    gl2.glDeleteShader_dec(&gl2, vs);
    gl2.glDeleteProgram_dec(&gl2, prog1);
    gl2.glDeleteProgram_dec(&gl2, prog2);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Verifies that guest API levels below 34 (before GL2Encoder added GL_TEXTURE_BUFFER support in
// Android 14 / API 34) strip both GL_EXT_texture_buffer and GL_OES_texture_buffer while keeping
// unrelated extensions intact.
TEST(GlesExtensionFilterTest, StripsTextureBufferExtensionsBelowApi34) {
    const std::string kHostExts =
        "GL_OES_EGL_sync GL_EXT_texture_buffer GL_OES_depth24 GL_OES_texture_buffer "
        "GL_EXT_shader_framebuffer_fetch ";
    for (const int apiLevel : {24, 28, 32, 33}) {
        EXPECT_EQ(gl::filterExtensionsBasedOnGuestApiLevel(apiLevel, kHostExts),
                  "GL_OES_EGL_sync GL_OES_depth24 GL_EXT_shader_framebuffer_fetch ")
            << "API " << apiLevel;
    }
}

// Verifies that Android 14+ guests (API >= 34) and unknown/unset guest API levels (<= 0, default
// -1) preserve GL_EXT_texture_buffer and GL_OES_texture_buffer unchanged.
TEST(GlesExtensionFilterTest, PreservesTextureBufferExtensionsFromApi34AndWhenUnset) {
    const std::string kHostExts =
        "GL_OES_EGL_sync GL_EXT_texture_buffer GL_OES_depth24 GL_OES_texture_buffer "
        "GL_EXT_shader_framebuffer_fetch ";
    for (const int apiLevel : {-1, 0, 34, 35, 36}) {
        EXPECT_EQ(gl::filterExtensionsBasedOnGuestApiLevel(apiLevel, kHostExts), kHostExts)
            << "API " << apiLevel;
    }
}

// Verifies exact-token matching so extensions that only share a prefix (such as
// GL_EXT_texture_buffer_object) are preserved, and empty strings are handled safely.
TEST(GlesExtensionFilterTest, UsesExactTokenMatchingAndHandlesEmptyInput) {
    EXPECT_EQ(gl::filterExtensionsBasedOnGuestApiLevel(
                  28,
                  "GL_EXT_texture_buffer_object GL_EXT_texture_buffer "
                  "GL_EXT_texture_buffer_object_rgb32 GL_OES_texture_buffer "),
              "GL_EXT_texture_buffer_object GL_EXT_texture_buffer_object_rgb32 ");
    EXPECT_EQ(gl::filterExtensionsBasedOnGuestApiLevel(28, ""), "");
}

// Verifies both end-to-end extension gating rules in EmulationGl::getGlString(GL_EXTENSIONS):
// (1) ES 2.0 and ES 3.0 contexts omit GL_EXT_texture_buffer and GL_OES_texture_buffer even on
// API >= 34 or unset API levels, and (2) ES 3.1 contexts strip both extensions for guest API < 34
// while preserving host-supported texture_buffer extensions for API >= 34 and unset (-1).
TEST(FrameBufferInitTest, TextureBufferExtensionsGatedOnGles31AndGuestApi34) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment());
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
        GTEST_SKIP() << "Requires a GLES driver.";
    }
    ASSERT_NE(nullptr, LazyLoadedEGLDispatch::get());
    ASSERT_NE(nullptr, LazyLoadedGLESv2Dispatch::get());

    const int savedApiLevel = get_gfxstream_guest_android_api_level();
    struct ApiLevelGuard {
        int level;
        ~ApiLevelGuard() { set_gfxstream_guest_android_api_level(level); }
    } apiLevelGuard{savedApiLevel};

    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.GlesDynamicVersion.setEnabled(true);

    const bool initialized = FrameBuffer::initialize(256, 256, features, /*useSubWindow=*/false);
    struct ScopedFrameBufferFinalize {
        bool active = false;
        ~ScopedFrameBufferFinalize() {
            if (active) {
                FrameBuffer::finalize();
            }
        }
    } fbGuard{initialized};
    ASSERT_TRUE(initialized);

    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    ASSERT_NE(nullptr, fb->getEmulationGl());

    auto rti = std::make_unique<RenderThreadInfo>();
    rti->initGl(fb->getEmulationGl());

    const HandleType surf = fb->createEmulatedEglWindowSurface(0, 16, 16);
    ASSERT_NE(0u, surf);
    struct ScopedSurfaceCleanup {
        FrameBuffer* fb = nullptr;
        HandleType surf = 0;
        ~ScopedSurfaceCleanup() {
            if (surf != 0) {
                fb->destroyEmulatedEglWindowSurface(surf);
            }
        }
    } surfGuard{fb, surf};

    auto withBoundContext = [&](gl::GLESApi api, auto&& fn) {
        const HandleType ctx = fb->createEmulatedEglContext(0, 0, api);
        ASSERT_NE(0u, ctx);
        struct ScopedContextCleanup {
            FrameBuffer* fb = nullptr;
            HandleType ctx = 0;
            bool bound = false;
            ~ScopedContextCleanup() {
                if (bound) {
                    EXPECT_TRUE(fb->bindContext(0, 0, 0));
                }
                if (ctx != 0) {
                    fb->destroyEmulatedEglContext(ctx);
                }
            }
        } ctxGuard{fb, ctx, false};
        ASSERT_TRUE(fb->bindContext(ctx, surf, surf));
        ctxGuard.bound = true;
        fn();
    };

    const gl::GLESDispatchMaxVersion maxVersion = fb->getEmulationGl()->getGlesMaxDispatchVersion();

    // (1) ES 2.0 and ES 3.0 contexts must never advertise texture_buffer extensions, even when the
    // guest API level is >= 34 or unset (-1).
    for (const gl::GLESApi api : {gl::GLESApi_2, gl::GLESApi_3_0}) {
        if (api == gl::GLESApi_3_0 && maxVersion < gl::GLES_DISPATCH_MAX_VERSION_3_0) {
            continue;
        }
        withBoundContext(api, [&]() {
            for (const int apiLevel : {-1, 34}) {
                set_gfxstream_guest_android_api_level(apiLevel);
                const std::string exts = fb->getGlString(GL_EXTENSIONS);
                EXPECT_FALSE(gfxstream::HasExtension(exts, "GL_EXT_texture_buffer"))
                    << "GLESApi=" << static_cast<int>(api) << " API=" << apiLevel;
                EXPECT_FALSE(gfxstream::HasExtension(exts, "GL_OES_texture_buffer"))
                    << "GLESApi=" << static_cast<int>(api) << " API=" << apiLevel;
            }
        });
    }

    // (2) ES 3.1 contexts strip texture_buffer extensions for guest API < 34 and preserve any
    // host-supported texture_buffer extensions for API >= 34 and unset (-1).
    if (maxVersion >= gl::GLES_DISPATCH_MAX_VERSION_3_1) {
        withBoundContext(gl::GLESApi_3_1, [&]() {
            GLDispatch& hostDispatch = GLEScontext::dispatcher();
            const std::string hostExts = getHostExtensionsString(&hostDispatch);
            const bool hostHasExtTextureBuffer =
                gfxstream::HasExtension(hostExts, "GL_EXT_texture_buffer");
            const bool hostHasOesTextureBuffer =
                gfxstream::HasExtension(hostExts, "GL_OES_texture_buffer");

            for (const int apiLevel : {28, 32, 33}) {
                set_gfxstream_guest_android_api_level(apiLevel);
                const std::string exts = fb->getGlString(GL_EXTENSIONS);
                EXPECT_FALSE(gfxstream::HasExtension(exts, "GL_EXT_texture_buffer"))
                    << "API=" << apiLevel;
                EXPECT_FALSE(gfxstream::HasExtension(exts, "GL_OES_texture_buffer"))
                    << "API=" << apiLevel;
            }

            set_gfxstream_guest_android_api_level(-1);
            const std::string extsUnset = fb->getGlString(GL_EXTENSIONS);
            set_gfxstream_guest_android_api_level(34);
            const std::string extsApi34 = fb->getGlString(GL_EXTENSIONS);
            EXPECT_EQ(extsUnset, extsApi34);

            for (const int apiLevel : {-1, 34, 35}) {
                set_gfxstream_guest_android_api_level(apiLevel);
                const std::string exts = fb->getGlString(GL_EXTENSIONS);
                if (hostHasExtTextureBuffer) {
                    EXPECT_TRUE(gfxstream::HasExtension(exts, "GL_EXT_texture_buffer"))
                        << "API=" << apiLevel;
                }
                if (hostHasOesTextureBuffer) {
                    EXPECT_TRUE(gfxstream::HasExtension(exts, "GL_OES_texture_buffer"))
                        << "API=" << apiLevel;
                }
            }
        });
    }
}

TEST_F(FrameBufferTest, Gles2RawArrayOfPointersOpcodesRejectedWithInvalidOperation) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    vk::TrivialStream ioStream;
    ChecksumCalculator checksumCalc;
    (void)gl2.getGLerror();

    struct RawPointerArrayCase {
        uint32_t opcode;
        uint32_t lastWord;
    };
    const RawPointerArrayCase kCases[] = {
        {OP_glShaderSource, 0},                                   // size_length = 0
        {OP_glGetUniformIndices, 0},                              // size_uniformIndices = 0
        {OP_glTransformFeedbackVaryings, GL_INTERLEAVED_ATTRIBS}, // bufferMode
    };
    for (const auto& testCase : kCases) {
        uint32_t packet[8] = {
            testCase.opcode,
            32,                  // packetLen
            1,                   // shader / program
            1,                   // count / uniformCount
            8,                   // byte size of pointer array
            0xdeadbeefu,         // bogus pointer low 32 bits
            0xdeadbeefu,         // bogus pointer high 32 bits
            testCase.lastWord,
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // OP_glCreateShaderProgramv with bogus guest pointer address 0xdeadbeefdeadbeef.
    // Also verify OP_glGetError over the wire drains the pending GL_INVALID_OPERATION.
    {
        uint32_t packet[7] = {
            OP_glCreateShaderProgramv,
            28,                // packetLen
            GL_VERTEX_SHADER,  // type
            1,                 // count
            8,                 // size_strings
            0xdeadbeefu,       // bogus pointer low 32 bits
            0xdeadbeefu,       // bogus pointer high 32 bits
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        uint32_t getErrPacket[2] = {OP_glGetError, 8};
        EXPECT_EQ(sizeof(getErrPacket),
                  gl2.decode(getErrPacket, sizeof(getErrPacket), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles2MapAndUnmapBufferDirectRejectedWithInvalidOperation) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    GLuint vbo = 0;
    gl2.glGenBuffers_dec(&gl2, 1, &vbo);
    ASSERT_NE(0u, vbo);
    gl2.glBindBuffer(GL_ARRAY_BUFFER, vbo);
    uint8_t initData[64] = {};
    gl2.glBufferData(GL_ARRAY_BUFFER, sizeof(initData), initData, GL_DYNAMIC_DRAW);
    (void)gl2.getGLerror();

    uint64_t mappedAddr = gl2.glMapBufferRangeDirect(&gl2, GL_ARRAY_BUFFER, 0, sizeof(initData),
                                                     GL_MAP_WRITE_BIT, 0x100000);
    EXPECT_EQ(0u, mappedAddr);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

    GLboolean unmapRes = GL_TRUE;
    gl2.glUnmapBufferDirect(&gl2, GL_ARRAY_BUFFER, 0, sizeof(initData), GL_MAP_WRITE_BIT,
                            0x100000, 0xdeadbeef0000ULL, &unmapRes);
    EXPECT_EQ((GLboolean)GL_FALSE, unmapRes);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

    gl2.glFlushMappedBufferRangeDirect(&gl2, GL_ARRAY_BUFFER, 0, sizeof(initData),
                                       GL_MAP_WRITE_BIT);
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

    gl2.glBindBuffer(GL_ARRAY_BUFFER, 0);
    gl2.glDeleteBuffers_dec(&gl2, 1, &vbo);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, ComposePostsTargetColorBufferWhenNeedPostIsTrue) {
    HandleType targetHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, targetHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(targetHandle));

    struct PostContext {
        int count = 0;
        int width = 0;
        int height = 0;
    } postCtx;

    mFb->setPostCallback(
        [](void* context, uint32_t /*displayId*/, int width, int height, int /*ydir*/,
           int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
            auto* ctx = static_cast<PostContext*>(context);
            ++ctx->count;
            ctx->width = width;
            ctx->height = height;
        },
        &postCtx, /*displayId=*/0, /*useBgraReadback=*/false);

    std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
    composeDev->version = 2;
    composeDev->displayId = 0;
    composeDev->targetHandle = targetHandle;
    composeDev->numLayers = 1;
    composeDev->layer[0].cbHandle = 0;
    composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    composeDev->layer[0].displayFrame = {0, 0, mWidth, mHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(mWidth),
                                 static_cast<float>(mHeight)};
    composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    composeDev->layer[0].alpha = 1.0f;
    composeDev->layer[0].color = {255, 0, 0, 255};
    composeDev->layer[0].transform = HWC_TRANSFORM_NONE;

    mFb->resetGuestPostedAFrame();
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/false));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(0, postCtx.count);

    std::vector<uint8_t> readPixels(static_cast<size_t>(mWidth) * mHeight * 4, 0);
    mFb->readColorBuffer(targetHandle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                         readPixels.data(), readPixels.size());
    EXPECT_EQ(255u, readPixels[0]);
    EXPECT_EQ(0u, readPixels[1]);
    EXPECT_EQ(0u, readPixels[2]);
    EXPECT_EQ(255u, readPixels[3]);

    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    if (!mUseSubWindow) {
        if (mFb->asyncReadbackSupported()) {
            mFb->flushReadPipeline(0);
        }
        EXPECT_GE(postCtx.count, 1);
        EXPECT_EQ(mWidth, postCtx.width);
        EXPECT_EQ(mHeight, postCtx.height);
    }

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(targetHandle);
}

#if !defined(CONFIG_AEMU)
// Without a subwindow or post callback (the virtio-gpu / stream_renderer path
// and every non-emulator target), compose(post=true) must only compose: it
// never posts.
TEST_F(FrameBufferTest, ComposeWithNeedPostDoesNotPostWithoutPostCallback) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    HandleType targetHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, targetHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(targetHandle));

    std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
    composeDev->version = 2;
    composeDev->displayId = 0;
    composeDev->targetHandle = targetHandle;
    composeDev->numLayers = 1;
    composeDev->layer[0].cbHandle = 0;
    composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    composeDev->layer[0].displayFrame = {0, 0, mWidth, mHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(mWidth),
                                 static_cast<float>(mHeight)};
    composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    composeDev->layer[0].alpha = 1.0f;
    composeDev->layer[0].color = {0, 255, 0, 255};
    composeDev->layer[0].transform = HWC_TRANSFORM_NONE;

    mFb->resetGuestPostedAFrame();
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    // Callers that never call setPostCallback() (e.g. virtio-gpu) keep compose-only behavior.
    EXPECT_EQ((HandleType)0, mFb->getLastPostedColorBuffer());

    // The composition itself still happened.
    std::vector<uint8_t> readPixels(static_cast<size_t>(mWidth) * mHeight * 4, 0);
    mFb->readColorBuffer(targetHandle, 0, 0, mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                         readPixels.data(), readPixels.size());
    EXPECT_EQ(0u, readPixels[0]);
    EXPECT_EQ(255u, readPixels[1]);
    EXPECT_EQ(0u, readPixels[2]);
    EXPECT_EQ(255u, readPixels[3]);

    mFb->closeColorBuffer(targetHandle);
}

TEST_F(FrameBufferTest, HeadlessComposeTracksLastColorBufferAfterPostCallbackOptIn) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    HandleType targetHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, targetHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(targetHandle));

    // Opt into post-callback tracking via a deferred nullptr call (no readback thread yet).
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
    composeDev->version = 2;
    composeDev->displayId = 0;
    composeDev->targetHandle = targetHandle;
    composeDev->numLayers = 1;
    composeDev->layer[0].cbHandle = 0;
    composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    composeDev->layer[0].displayFrame = {0, 0, mWidth, mHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(mWidth),
                                 static_cast<float>(mHeight)};
    composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    composeDev->layer[0].alpha = 1.0f;
    composeDev->layer[0].color = {0, 255, 0, 255};
    composeDev->layer[0].transform = HWC_TRANSFORM_NONE;

    mFb->resetGuestPostedAFrame();
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(targetHandle, mFb->getLastPostedColorBuffer());

    // Attaching a post callback later and calling repost() must deliver the
    // ColorBuffer composed while headless.
    struct RepostContext {
        FrameBuffer* fb = nullptr;
        int count = 0;
        std::vector<uint8_t> firstPixel;
    } repostCtx{mFb};
    mFb->setPostCallback(
        [](void* context, uint32_t displayId, int width, int height, int /*ydir*/, int /*format*/,
           int /*type*/, unsigned char* pixels) {
            auto* ctx = static_cast<RepostContext*>(context);
            ++ctx->count;
            if (width <= 0 || height <= 0) {
                return;
            }
            const size_t bytes = static_cast<size_t>(width) * height * 4;
            if (ctx->fb->asyncReadbackSupported()) {
                std::vector<uint8_t> buf(bytes, 0);
                ctx->fb->getPixels(buf.data(), static_cast<uint32_t>(bytes), displayId);
                ctx->firstPixel.assign(buf.begin(), buf.begin() + 4);
            } else if (pixels != nullptr) {
                ctx->firstPixel.assign(pixels, pixels + 4);
            }
        },
        &repostCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_GE(repostCtx.count, 1);
    ASSERT_EQ(4u, repostCtx.firstPixel.size());
    EXPECT_EQ(0u, repostCtx.firstPixel[0]);
    EXPECT_EQ(255u, repostCtx.firstPixel[1]);
    EXPECT_EQ(0u, repostCtx.firstPixel[2]);
    EXPECT_EQ(255u, repostCtx.firstPixel[3]);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);

    mFb->closeColorBuffer(targetHandle);
}

TEST_F(FrameBufferTest, HeadlessComposeIgnoresUnknownAndSecondaryV1Targets) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType primaryHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType secondaryHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, primaryHandle);
    ASSERT_NE((HandleType)0, secondaryHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(primaryHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(secondaryHandle));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    uint32_t secondaryDisplayId = 1;
    ASSERT_EQ(0, mFb->createDisplay(&secondaryDisplayId));
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(secondaryDisplayId, secondaryHandle));

    std::vector<uint8_t> v2Buf(sizeof(ComposeDevice_v2), 0);
    auto* v2 = reinterpret_cast<ComposeDevice_v2*>(v2Buf.data());
    v2->version = 2;
    v2->displayId = 0;
    v2->targetHandle = primaryHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    ASSERT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    // 1. Unknown/stale targetHandle must not clobber the last valid frame.
    v2->targetHandle = 0xdeadbeef;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    EXPECT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    // 2. Compose v1 targeting a secondary display must not clobber display 0.
    std::vector<uint8_t> v1Buf(sizeof(ComposeDevice), 0);
    auto* v1 = reinterpret_cast<ComposeDevice*>(v1Buf.data());
    v1->version = 1;
    v1->targetHandle = secondaryHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v1Buf.size()), v1Buf.data(), /*post=*/true));
    EXPECT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    mFb->closeColorBuffer(secondaryHandle);
    mFb->closeColorBuffer(primaryHandle);
}

TEST_F(FrameBufferTest, HeadlessComposeTracksFoldableDisplay6WithoutOverwritingDisplay0) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const int kOuterWidth = 128;
    const int kOuterHeight = 320;
    const HandleType innerHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType outerHandle =
        mFb->createColorBuffer(kOuterWidth, kOuterHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, innerHandle);
    ASSERT_NE((HandleType)0, outerHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(innerHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(outerHandle));

    uint32_t outerDisplayId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerDisplayId));
    ASSERT_EQ(6u, outerDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOuterWidth, kOuterHeight, 420));

    struct ScopedDisplayOps {
        gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
        ~ScopedDisplayOps() { set_gfxstream_multi_display_operations(saved); }
    } scopedOps;
    gfxstream_multi_display_ops pixelFoldOps = scopedOps.saved;
    pixelFoldOps.is_pixel_fold = []() { return true; };
    set_gfxstream_multi_display_operations(pixelFoldOps);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    std::vector<uint8_t> v2Buf(sizeof(ComposeDevice_v2), 0);
    auto* v2 = reinterpret_cast<ComposeDevice_v2*>(v2Buf.data());
    v2->version = 2;
    v2->displayId = 0;
    v2->targetHandle = innerHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    ASSERT_EQ(innerHandle, mFb->getLastPostedColorBuffer());

    // Headless outer display 6 compose updates m_lastPostedColorBuffer symmetrically
    // with postImpl() (for snapshot onSave()) while preserving display 0's handle.
    v2->displayId = 6;
    v2->targetHandle = outerHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    EXPECT_EQ(outerHandle, mFb->getLastPostedColorBuffer());

    struct OrderCtx {
        std::vector<uint32_t> order;
    } orderCtx;
    auto cb = +[](void* context, uint32_t displayId, int /*w*/, int /*h*/, int /*ydir*/,
                  int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        static_cast<OrderCtx*>(context)->order.push_back(displayId);
    };
    mFb->setPostCallback(cb, &orderCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    mFb->setPostCallback(cb, &orderCtx, /*displayId=*/6, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ(outerHandle, mFb->getLastPostedColorBuffer());
    ASSERT_EQ(2u, orderCtx.order.size());
    EXPECT_EQ(0u, orderCtx.order[0]);
    EXPECT_EQ(6u, orderCtx.order[1]);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(outerHandle);
    mFb->closeColorBuffer(innerHandle);
}

TEST_F(FrameBufferTest, FoldableRepostPreservesDisplay0AfterOuterPostAndMaintainsRecencyOrder) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const int kOuterWidth = 128;
    const int kOuterHeight = 320;
    const HandleType innerHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType outerHandle =
        mFb->createColorBuffer(kOuterWidth, kOuterHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, innerHandle);
    ASSERT_NE((HandleType)0, outerHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(innerHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(outerHandle));

    uint32_t outerDisplayId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerDisplayId));
    ASSERT_EQ(6u, outerDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOuterWidth, kOuterHeight, 420));

    struct ScopedDisplayOps {
        gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
        ~ScopedDisplayOps() { set_gfxstream_multi_display_operations(saved); }
    } scopedOps;
    gfxstream_multi_display_ops pixelFoldOps = scopedOps.saved;
    pixelFoldOps.is_pixel_fold = []() { return true; };
    set_gfxstream_multi_display_operations(pixelFoldOps);

    struct RecCtx {
        std::vector<uint32_t> order;
    } rec;
    auto cb = +[](void* context, uint32_t displayId, int /*w*/, int /*h*/, int /*ydir*/,
                  int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        static_cast<RecCtx*>(context)->order.push_back(displayId);
    };

    std::vector<uint8_t> v2Buf(sizeof(ComposeDevice_v2), 0);
    auto* v2 = reinterpret_cast<ComposeDevice_v2*>(v2Buf.data());
    v2->version = 2;

    // 1. Folded with display 6 attached, display 0 detached: outer post must not clobber display 0.
    mFb->setPostCallback(cb, &rec, /*displayId=*/6, /*useBgraReadback=*/false);
    v2->displayId = 0;
    v2->targetHandle = innerHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    v2->displayId = 6;
    v2->targetHandle = outerHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));

    // Unfold: detach display 6, attach display 0, and repost.
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    rec.order.clear();
    mFb->setPostCallback(cb, &rec, /*displayId=*/0, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ(std::vector<uint32_t>{0u}, rec.order);

    // 2. Unfolded display 0 draws last: repost with both callbacks attached must deliver 0 last.
    v2->displayId = 0;
    v2->targetHandle = innerHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    mFb->setPostCallback(cb, &rec, /*displayId=*/6, /*useBgraReadback=*/false);
    rec.order.clear();
    EXPECT_TRUE(mFb->repost());
    ASSERT_EQ(2u, rec.order.size());
    EXPECT_EQ(6u, rec.order[0]);
    EXPECT_EQ(0u, rec.order[1]);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(outerHandle);
    mFb->closeColorBuffer(innerHandle);
}

TEST_F(FrameBufferTest, NonFoldRepostDeliversToDisplay6Callback) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const int kSecondaryWidth = 128;
    const int kSecondaryHeight = 320;
    const HandleType primaryHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType secondaryHandle =
        mFb->createColorBuffer(kSecondaryWidth, kSecondaryHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, primaryHandle);
    ASSERT_NE((HandleType)0, secondaryHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(primaryHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(secondaryHandle));

    uint32_t secondaryDisplayId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&secondaryDisplayId));
    ASSERT_EQ(6u, secondaryDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kSecondaryWidth, kSecondaryHeight, 420));
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(6, secondaryHandle));

    struct ScopedDisplayOps {
        gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
        ~ScopedDisplayOps() { set_gfxstream_multi_display_operations(saved); }
    } scopedOps;
    gfxstream_multi_display_ops nonFoldOps = scopedOps.saved;
    nonFoldOps.is_pixel_fold = []() { return false; };
    set_gfxstream_multi_display_operations(nonFoldOps);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    std::vector<uint8_t> v2Buf(sizeof(ComposeDevice_v2), 0);
    auto* v2 = reinterpret_cast<ComposeDevice_v2*>(v2Buf.data());
    v2->version = 2;
    v2->displayId = 0;
    v2->targetHandle = primaryHandle;
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(v2Buf.size()), v2Buf.data(), /*post=*/true));
    ASSERT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    // On a non-fold device, display 6 is a normal secondary display: repost()
    // of display 0 must still fan out to an attached display-6 callback.
    std::vector<uint32_t> delivered;
    auto cb = +[](void* context, uint32_t displayId, int /*w*/, int /*h*/, int /*ydir*/,
                  int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        static_cast<std::vector<uint32_t>*>(context)->push_back(displayId);
    };
    mFb->setPostCallback(cb, &delivered, /*displayId=*/6, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ(std::vector<uint32_t>{6u}, delivered);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    mFb->closeColorBuffer(secondaryHandle);
    mFb->closeColorBuffer(primaryHandle);
}

namespace {

std::vector<uint8_t> makeSolidComposeV1(HandleType targetHandle, int width, int height,
                                        hwc_color_t color) {
    std::vector<uint8_t> buf(sizeof(ComposeDevice) + sizeof(ComposeLayer), 0);
    auto* dev = reinterpret_cast<ComposeDevice*>(buf.data());
    dev->version = 1;
    dev->targetHandle = targetHandle;
    dev->numLayers = 1;
    dev->layer[0].cbHandle = 0;
    dev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    dev->layer[0].displayFrame = {0, 0, width, height};
    dev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
    dev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    dev->layer[0].alpha = 1.0f;
    dev->layer[0].color = color;
    dev->layer[0].transform = HWC_TRANSFORM_NONE;
    return buf;
}

std::vector<uint8_t> makeSolidComposeV2(uint32_t displayId, HandleType targetHandle, int width,
                                        int height, hwc_color_t color) {
    std::vector<uint8_t> buf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* dev = reinterpret_cast<ComposeDevice_v2*>(buf.data());
    dev->version = 2;
    dev->displayId = displayId;
    dev->targetHandle = targetHandle;
    dev->numLayers = 1;
    dev->layer[0].cbHandle = 0;
    dev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    dev->layer[0].displayFrame = {0, 0, width, height};
    dev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
    dev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    dev->layer[0].alpha = 1.0f;
    dev->layer[0].color = color;
    dev->layer[0].transform = HWC_TRANSFORM_NONE;
    return buf;
}

std::vector<uint8_t> makeLayerComposeV2(uint32_t displayId, HandleType targetHandle,
                                        HandleType layerHandle, int width, int height) {
    std::vector<uint8_t> buf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* dev = reinterpret_cast<ComposeDevice_v2*>(buf.data());
    dev->version = 2;
    dev->displayId = displayId;
    dev->targetHandle = targetHandle;
    dev->numLayers = 1;
    dev->layer[0].cbHandle = layerHandle;
    dev->layer[0].composeMode = HWC2_COMPOSITION_DEVICE;
    dev->layer[0].displayFrame = {0, 0, width, height};
    dev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
    dev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    dev->layer[0].alpha = 1.0f;
    dev->layer[0].color = {0, 0, 0, 255};
    dev->layer[0].transform = HWC_TRANSFORM_NONE;
    return buf;
}

void fillColorBufferRgba(FrameBuffer* fb, HandleType handle, int width, int height,
                         hwc_color_t color) {
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = color.r;
        pixels[i + 1] = color.g;
        pixels[i + 2] = color.b;
        pixels[i + 3] = color.a;
    }
    fb->updateColorBuffer(handle, 0, 0, width, height, GfxstreamFormat::R8G8B8A8_UNORM,
                          pixels.data());
}

std::array<uint8_t, 4> readFirstPixelRgba(FrameBuffer* fb, HandleType handle, int width,
                                          int height) {
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0);
    fb->readColorBuffer(handle, 0, 0, width, height, GfxstreamFormat::R8G8B8A8_UNORM, pixels.data(),
                        pixels.size());
    return {pixels[0], pixels[1], pixels[2], pixels[3]};
}

struct ScopedPixelFoldOps {
    gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
    explicit ScopedPixelFoldOps(bool isFold) {
        gfxstream_multi_display_ops ops = saved;
        ops.is_pixel_fold = isFold ? +[]() { return true; } : +[]() { return false; };
        set_gfxstream_multi_display_operations(ops);
    }
    ~ScopedPixelFoldOps() { set_gfxstream_multi_display_operations(saved); }
};

struct PixelCaptureContext {
    FrameBuffer* fb = nullptr;
    std::mutex mu;
    int count = 0;
    std::array<uint8_t, 4> lastPixel = {0, 0, 0, 0};
    bool hasPixel = false;

    static void onPost(void* context, uint32_t displayId, int width, int height, int /*ydir*/,
                       int /*format*/, int /*type*/, unsigned char* pixels) {
        auto* ctx = static_cast<PixelCaptureContext*>(context);
        std::array<uint8_t, 4> px = {0, 0, 0, 0};
        bool got = false;
        if (width > 0 && height > 0) {
            const size_t bytes = static_cast<size_t>(width) * height * 4;
            if (ctx->fb->asyncReadbackSupported()) {
                std::vector<uint8_t> buf(bytes, 0);
                ctx->fb->getPixels(buf.data(), static_cast<uint32_t>(bytes), displayId);
                px = {buf[0], buf[1], buf[2], buf[3]};
                got = true;
            } else if (pixels != nullptr) {
                px = {pixels[0], pixels[1], pixels[2], pixels[3]};
                got = true;
            }
        }
        std::lock_guard<std::mutex> lock(ctx->mu);
        ++ctx->count;
        if (got) {
            ctx->lastPixel = px;
            ctx->hasPixel = true;
        }
    }
};

}  // namespace

TEST_F(FrameBufferTest, HeadlessComposeDefersUntilConsumerAttachesAndReposts) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);
    mFb->resetGuestPostedAFrame();

    // Deferred while no consumer is attached: target stays black.
    auto green = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(target, mFb->getLastPostedColorBuffer());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // repost() without any attached consumer keeps the compose deferred.
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // A newer headless compose supersedes the earlier deferred frame.
    auto blue = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 0, 255, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(blue.size()), blue.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // Attaching a consumer and calling repost() flushes the latest deferred compose.
    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_GE(ctx.count, 1);
    EXPECT_TRUE(ctx.hasPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 255, 255}), ctx.lastPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 255, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeWithoutPostSupersedesSameTargetOnly) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target1 =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType target2 =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target1);
    ASSERT_NE((HandleType)0, target2);
    ASSERT_EQ(0, mFb->openColorBuffer(target1));
    ASSERT_EQ(0, mFb->openColorBuffer(target2));
    fillColorBufferRgba(mFb, target1, mWidth, mHeight, {0, 0, 0, 255});
    fillColorBufferRgba(mFb, target2, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    // Defer blue onto target1.
    auto blue = makeSolidComposeV2(0, target1, mWidth, mHeight, {0, 0, 255, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(blue.size()), blue.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target1, mWidth, mHeight));

    // compose(post=false) onto a different target runs immediately and does not
    // discard target1's pending deferred compose.
    auto green = makeSolidComposeV2(0, target2, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/false));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}),
              readFirstPixelRgba(mFb, target2, mWidth, mHeight));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target1, mWidth, mHeight));

    // compose(post=false) onto the same target supersedes the pending blue frame.
    auto red = makeSolidComposeV2(0, target1, mWidth, mHeight, {255, 0, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(red.size()), red.data(), /*post=*/false));
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}),
              readFirstPixelRgba(mFb, target1, mWidth, mHeight));

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}), ctx.lastPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}),
              readFirstPixelRgba(mFb, target1, mWidth, mHeight));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target2);
    mFb->closeColorBuffer(target1);
}

TEST_F(FrameBufferTest, HeadlessComposeDirectPostSupersedesPendingCompose) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target1 =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType target2 =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target1);
    ASSERT_NE((HandleType)0, target2);
    ASSERT_EQ(0, mFb->openColorBuffer(target1));
    ASSERT_EQ(0, mFb->openColorBuffer(target2));
    fillColorBufferRgba(mFb, target1, mWidth, mHeight, {0, 0, 0, 255});
    fillColorBufferRgba(mFb, target2, mWidth, mHeight, {255, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto blue = makeSolidComposeV2(0, target1, mWidth, mHeight, {0, 0, 255, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(blue.size()), blue.data(), /*post=*/true));
    ASSERT_TRUE(mFb->post(target2));

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}), ctx.lastPixel);
    // Deferred blue compose for target1 was discarded when target2 was posted.
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target1, mWidth, mHeight));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target2);
    mFb->closeColorBuffer(target1);
}

TEST_F(FrameBufferTest, HeadlessComposeDefersPerFoldableDisplayAndNotSecondary) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    constexpr int kOtherW = 128;
    constexpr int kOtherH = 128;
    const HandleType inner =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType outer =
        mFb->createColorBuffer(kOtherW, kOtherH, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType secondary =
        mFb->createColorBuffer(kOtherW, kOtherH, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, inner);
    ASSERT_NE((HandleType)0, outer);
    ASSERT_NE((HandleType)0, secondary);
    ASSERT_EQ(0, mFb->openColorBuffer(inner));
    ASSERT_EQ(0, mFb->openColorBuffer(outer));
    ASSERT_EQ(0, mFb->openColorBuffer(secondary));
    fillColorBufferRgba(mFb, inner, mWidth, mHeight, {0, 0, 0, 255});
    fillColorBufferRgba(mFb, outer, kOtherW, kOtherH, {0, 0, 0, 255});
    fillColorBufferRgba(mFb, secondary, kOtherW, kOtherH, {0, 0, 0, 255});

    uint32_t outerId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerId));
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOtherW, kOtherH, 420));
    uint32_t secId = 1;
    ASSERT_EQ(0, mFb->createDisplay(&secId));
    ASSERT_EQ(0, mFb->setDisplayPose(1, 0, 0, kOtherW, kOtherH, 420));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    {
        ScopedPixelFoldOps fold(/*isFold=*/true);
        auto innerGreen = makeSolidComposeV2(0, inner, mWidth, mHeight, {0, 255, 0, 255});
        auto outerBlue = makeSolidComposeV2(6, outer, kOtherW, kOtherH, {0, 0, 255, 255});
        auto secYellow = makeSolidComposeV2(1, secondary, kOtherW, kOtherH, {255, 255, 0, 255});
        ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(innerGreen.size()), innerGreen.data(),
                                 /*post=*/true));
        ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(outerBlue.size()), outerBlue.data(),
                                 /*post=*/true));
        ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(secYellow.size()), secYellow.data(),
                                 /*post=*/true));

        // Primary (0) and foldable outer (6) are deferred; secondary (1) runs eagerly.
        EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
                  readFirstPixelRgba(mFb, inner, mWidth, mHeight));
        EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
                  readFirstPixelRgba(mFb, outer, kOtherW, kOtherH));
        EXPECT_EQ((std::array<uint8_t, 4>{255, 255, 0, 255}),
                  readFirstPixelRgba(mFb, secondary, kOtherW, kOtherH));

        // Attaching only display 0 flushes display 0 and leaves display 6 deferred.
        PixelCaptureContext innerCtx{mFb};
        mFb->setPostCallback(&PixelCaptureContext::onPost, &innerCtx, /*displayId=*/0,
                             /*useBgraReadback=*/false);
        EXPECT_TRUE(mFb->repost());
        EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}), innerCtx.lastPixel);
        EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
                  readFirstPixelRgba(mFb, outer, kOtherW, kOtherH));

        // A new outer compose while display 0 is attached stays deferred.
        auto outerRed = makeSolidComposeV2(6, outer, kOtherW, kOtherH, {255, 0, 0, 255});
        ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(outerRed.size()), outerRed.data(),
                                 /*post=*/true));
        EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
                  readFirstPixelRgba(mFb, outer, kOtherW, kOtherH));

        PixelCaptureContext outerCtx{mFb};
        mFb->setPostCallback(&PixelCaptureContext::onPost, &outerCtx, /*displayId=*/6,
                             /*useBgraReadback=*/false);
        EXPECT_TRUE(mFb->repost());
        EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}), outerCtx.lastPixel);

        mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
        mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    }

    // On a non-fold device, display 6 is a normal secondary display and must not be deferred.
    {
        ScopedPixelFoldOps nonFold(/*isFold=*/false);
        fillColorBufferRgba(mFb, outer, kOtherW, kOtherH, {0, 0, 0, 255});
        auto cyan = makeSolidComposeV2(6, outer, kOtherW, kOtherH, {0, 255, 255, 255});
        ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(cyan.size()), cyan.data(), /*post=*/true));
        EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 255, 255}),
                  readFirstPixelRgba(mFb, outer, kOtherW, kOtherH));
    }

    mFb->destroyDisplay(1);
    mFb->destroyDisplay(6);
    mFb->closeColorBuffer(secondary);
    mFb->closeColorBuffer(outer);
    mFb->closeColorBuffer(inner);
}

TEST_F(FrameBufferTest, HeadlessComposeOnSaveFlushesAndOnLoadClears) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto green = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // onSave() must flush deferred composes before serializing textures.
    saveSnapshot();
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // Defer a newer red frame after saving; onLoad() must discard it and restore green.
    auto red = makeSolidComposeV2(0, target, mWidth, mHeight, {255, 0, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(red.size()), red.data(), /*post=*/true));
    loadSnapshot();

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}), ctx.lastPixel);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeDestroyDisplayClearsPending) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    constexpr int kOuterW = 128;
    constexpr int kOuterH = 128;
    const HandleType outer =
        mFb->createColorBuffer(kOuterW, kOuterH, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, outer);
    ASSERT_EQ(0, mFb->openColorBuffer(outer));
    fillColorBufferRgba(mFb, outer, kOuterW, kOuterH, {0, 0, 0, 255});

    uint32_t outerId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerId));
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOuterW, kOuterH, 420));

    ScopedPixelFoldOps fold(/*isFold=*/true);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto blue = makeSolidComposeV2(6, outer, kOuterW, kOuterH, {0, 0, 255, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(blue.size()), blue.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, outer, kOuterW, kOuterH));

    ASSERT_EQ(0, mFb->destroyDisplay(6));
    // Saving must not replay the destroyed display's stale deferred compose.
    saveSnapshot();
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, outer, kOuterW, kOuterH));

    mFb->closeColorBuffer(outer);
}

TEST_F(FrameBufferTest, HeadlessComposeV1DefersUntilConsumerAttachesAndReposts) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType primary =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType secondary =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, primary);
    ASSERT_NE((HandleType)0, secondary);
    ASSERT_EQ(0, mFb->openColorBuffer(primary));
    ASSERT_EQ(0, mFb->openColorBuffer(secondary));
    fillColorBufferRgba(mFb, primary, mWidth, mHeight, {0, 0, 0, 255});
    fillColorBufferRgba(mFb, secondary, mWidth, mHeight, {0, 0, 0, 255});

    uint32_t secDisplayId = 1;
    ASSERT_EQ(0, mFb->createDisplay(&secDisplayId));
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(secDisplayId, secondary));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    // v1 primary compose defers until a consumer attaches and reposts.
    auto green = makeSolidComposeV1(primary, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));
    EXPECT_EQ(primary, mFb->getLastPostedColorBuffer());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, primary, mWidth, mHeight));

    // v1 secondary compose resolves to display 1 and runs eagerly without clobbering display 0.
    auto yellow = makeSolidComposeV1(secondary, mWidth, mHeight, {255, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(yellow.size()), yellow.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{255, 255, 0, 255}),
              readFirstPixelRgba(mFb, secondary, mWidth, mHeight));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, primary, mWidth, mHeight));
    EXPECT_EQ(primary, mFb->getLastPostedColorBuffer());

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_TRUE(ctx.hasPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}), ctx.lastPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}),
              readFirstPixelRgba(mFb, primary, mWidth, mHeight));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->destroyDisplay(secDisplayId);
    mFb->closeColorBuffer(secondary);
    mFb->closeColorBuffer(primary);
}

TEST_F(FrameBufferTest, HeadlessComposeRejectsTruncatedBufferAndPreservesValidPending) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto green = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));

    // Null buffer and short headers must be rejected.
    EXPECT_FALSE(mFb->compose(0, nullptr, /*post=*/true));
    EXPECT_FALSE(
        mFb->compose(static_cast<uint32_t>(sizeof(ComposeDevice)), nullptr, /*post=*/true));

    std::vector<uint8_t> shortHeader(sizeof(ComposeDevice) - 1, 0);
    EXPECT_FALSE(
        mFb->compose(static_cast<uint32_t>(shortHeader.size()), shortHeader.data(), /*post=*/true));

    // v2 version tag with buffer smaller than ComposeDevice_v2 header must be rejected.
    std::vector<uint8_t> shortV2Header(sizeof(ComposeDevice), 0);
    reinterpret_cast<ComposeDevice*>(shortV2Header.data())->version = 2;
    EXPECT_FALSE(mFb->compose(static_cast<uint32_t>(shortV2Header.size()), shortV2Header.data(),
                              /*post=*/true));

    // Truncated v1 packet claiming more layers than fit in bufferSize must be rejected.
    std::vector<uint8_t> truncatedV1(sizeof(ComposeDevice), 0);
    auto* badV1 = reinterpret_cast<ComposeDevice*>(truncatedV1.data());
    badV1->version = 1;
    badV1->targetHandle = target;
    badV1->numLayers = 1;
    EXPECT_FALSE(
        mFb->compose(static_cast<uint32_t>(truncatedV1.size()), truncatedV1.data(), /*post=*/true));

    // Truncated v2 packet claiming more layers than fit in bufferSize must be rejected.
    std::vector<uint8_t> truncated(sizeof(ComposeDevice_v2), 0);
    auto* bad = reinterpret_cast<ComposeDevice_v2*>(truncated.data());
    bad->version = 2;
    bad->displayId = 0;
    bad->targetHandle = target;
    bad->numLayers = 10;
    EXPECT_FALSE(
        mFb->compose(static_cast<uint32_t>(truncated.size()), truncated.data(), /*post=*/true));

    // Unknown compose device version must be rejected.
    std::vector<uint8_t> unknownVersion(sizeof(ComposeDevice_v2), 0);
    reinterpret_cast<ComposeDevice_v2*>(unknownVersion.data())->version = 99;
    EXPECT_FALSE(mFb->compose(static_cast<uint32_t>(unknownVersion.size()), unknownVersion.data(),
                              /*post=*/true));

    // Unknown targetHandle preserves the prior valid pending compose and returns true.
    auto unknown = makeSolidComposeV2(0, 0xdeadbeef, mWidth, mHeight, {255, 0, 0, 255});
    EXPECT_TRUE(mFb->compose(static_cast<uint32_t>(unknown.size()), unknown.data(), /*post=*/true));

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}), ctx.lastPixel);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeFlushesOnSetScreenBackground) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto green = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // Without an attached host consumer, setScreenBackground() must keep the compose deferred.
    const std::array<uint8_t, 4> bgPixel = {10, 20, 30, 255};
    mFb->setScreenBackground(1, 1, bgPixel.data());
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    // With a consumer attached (even without an explicit repost()), setScreenBackground() must
    // flush the deferred compose before reposting m_lastPostedColorBuffer.
    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    mFb->setScreenBackground(0, 0, nullptr);
    EXPECT_GE(ctx.count, 1);
    EXPECT_TRUE(ctx.hasPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}), ctx.lastPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeFlushesOnSetupSubWindow) {
    if (!mUseSubWindow || mWindow == nullptr) {
        GTEST_SKIP() << "Requires a native subwindow";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);
    ASSERT_TRUE(mFb->removeSubWindow());

    auto green = makeSolidComposeV2(0, target, mWidth, mHeight, {0, 255, 0, 255});
    ASSERT_TRUE(mFb->compose(static_cast<uint32_t>(green.size()), green.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    ASSERT_TRUE(mFb->setupSubWindow(
        (FBNativeWindowType)(uintptr_t)mWindow->getFramebufferNativeWindow(), 0, 0, mWidth, mHeight,
        mWidth, mHeight, mWindow->getDevicePixelRatio(), 0, /*deleteExisting=*/false,
        /*hideWindow=*/false));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 255, 0, 255}),
              readFirstPixelRgba(mFb, target, mWidth, mHeight));

    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeConcurrentAttachDetachAndCompose) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    constexpr uint8_t kNumFrames = 40;
    constexpr int kMaxViewerCycles = 30;
    std::atomic<bool> start{false};
    std::atomic<bool> writerDone{false};
    PixelCaptureContext ctx{mFb};

    std::thread writer([&]() {
        RenderThreadInfo rti;
        rti.initGl(mFb->getEmulationGl());
        while (!start.load(std::memory_order_acquire)) {
        }
        for (uint8_t i = 1; i <= kNumFrames; ++i) {
            auto buf = makeSolidComposeV2(0, target, mWidth, mHeight, {i, 0, 0, 255});
            EXPECT_TRUE(mFb->compose(static_cast<uint32_t>(buf.size()), buf.data(), /*post=*/true));
            std::this_thread::yield();
        }
        writerDone.store(true, std::memory_order_release);
    });

    std::thread viewer([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int cycle = 0; cycle < kMaxViewerCycles && !writerDone.load(std::memory_order_acquire);
             ++cycle) {
            mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                                 /*useBgraReadback=*/false);
            std::this_thread::yield();
            mFb->repost();
            std::this_thread::yield();
            mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
            std::this_thread::yield();
        }
    });

    start.store(true, std::memory_order_release);
    writer.join();
    viewer.join();

    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->repost());
    EXPECT_EQ((std::array<uint8_t, 4>{kNumFrames, 0, 0, 255}), ctx.lastPixel);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferTest, HeadlessComposeConcurrentGuestPostedFrameAndEvents) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Subwindow mode posts directly to m_subWin without m_onPost";
    }
    const HandleType target =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));
    fillColorBufferRgba(mFb, target, mWidth, mHeight, {0, 0, 0, 255});

    PixelCaptureContext ctx{mFb};
    mFb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                         /*useBgraReadback=*/false);
    mFb->resetGuestPostedAFrame();

    std::mutex eventMutex;
    std::vector<uint64_t> frameNumbers;
    gfxstream::base::RaiiEventListener<FrameBuffer, FrameBufferChangeEvent> listener(
        mFb, [&](const FrameBufferChangeEvent evt) {
            if (evt.change == FrameBufferChange::FrameReady) {
                std::lock_guard<std::mutex> lock(eventMutex);
                frameNumbers.push_back(evt.frameNumber);
            }
        });

    constexpr uint8_t kNumFrames = 40;
    constexpr int kMaxViewerCycles = 40;
    std::atomic<bool> start{false};
    std::atomic<bool> writerDone{false};

    std::thread writer([&]() {
        RenderThreadInfo rti;
        rti.initGl(mFb->getEmulationGl());
        while (!start.load(std::memory_order_acquire)) {
        }
        for (uint8_t i = 1; i <= kNumFrames; ++i) {
            auto buf = makeSolidComposeV2(0, target, mWidth, mHeight, {i, 0, 0, 255});
            EXPECT_TRUE(mFb->compose(static_cast<uint32_t>(buf.size()), buf.data(), /*post=*/true));
            std::this_thread::yield();
        }
        writerDone.store(true, std::memory_order_release);
    });

    std::thread viewer([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int cycle = 0; cycle < kMaxViewerCycles && !writerDone.load(std::memory_order_acquire);
             ++cycle) {
            mFb->repost();
            (void)mFb->hasGuestPostedAFrame();
            mFb->resetGuestPostedAFrame();
            std::this_thread::yield();
        }
    });

    start.store(true, std::memory_order_release);
    writer.join();
    viewer.join();

    EXPECT_TRUE(mFb->repost());
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ((std::array<uint8_t, 4>{kNumFrames, 0, 0, 255}), ctx.lastPixel);

    {
        std::lock_guard<std::mutex> lock(eventMutex);
        EXPECT_GE(frameNumbers.size(), static_cast<size_t>(kNumFrames));
        std::unordered_set<uint64_t> uniqueFrameNumbers(frameNumbers.begin(), frameNumbers.end());
        EXPECT_EQ(frameNumbers.size(), uniqueFrameNumbers.size());
    }

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST(FrameBufferDeferredComposeTest, PinsClosedLayerAndTargetUntilFlushAndReleasesAfter) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment());
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
        GTEST_SKIP() << "Requires a GLES driver.";
    }
    constexpr int kSize = 64;
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.NoDelayCloseColorBuffer.setEnabled(true);

    const bool initialized =
        FrameBuffer::initialize(kSize, kSize, features, /*useSubWindow=*/false);
    struct ScopedFinalize {
        bool active = false;
        ~ScopedFinalize() {
            if (active) {
                FrameBuffer::finalize();
            }
        }
    } guard{initialized};
    ASSERT_TRUE(initialized);

    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    auto rti = std::make_unique<RenderThreadInfo>();
    rti->initGl(fb->getEmulationGl());

    const HandleType target = fb->createColorBuffer(kSize, kSize, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType layer = fb->createColorBuffer(kSize, kSize, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, target);
    ASSERT_NE((HandleType)0, layer);
    ASSERT_EQ(0, fb->openColorBuffer(target));
    ASSERT_EQ(0, fb->openColorBuffer(layer));
    fillColorBufferRgba(fb, target, kSize, kSize, {0, 0, 0, 255});
    fillColorBufferRgba(fb, layer, kSize, kSize, {255, 0, 255, 255});

    fb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto req = makeLayerComposeV2(0, target, layer, kSize, kSize);
    ASSERT_TRUE(fb->compose(static_cast<uint32_t>(req.size()), req.data(), /*post=*/true));
    EXPECT_EQ((std::array<uint8_t, 4>{0, 0, 0, 255}), readFirstPixelRgba(fb, target, kSize, kSize));

    // Close both layer and target while deferred; NoDelayCloseColorBuffer would
    // destroy them immediately unless the deferred compose pinned their refcounts.
    fb->closeColorBuffer(layer);
    fb->closeColorBuffer(target);

    PixelCaptureContext ctx{fb};
    fb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                        /*useBgraReadback=*/false);
    EXPECT_TRUE(fb->repost());
    EXPECT_TRUE(ctx.hasPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 255, 255}), ctx.lastPixel);

    // Pinned refs must have been released after repost() finished delivering.
    EXPECT_EQ(-1, fb->openColorBuffer(layer));
    EXPECT_EQ(-1, fb->openColorBuffer(target));

    fb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
}

TEST(FrameBufferDeferredComposeTest, DirectPostSupersedesClosedPendingTargetAndReleasesRefs) {
    ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment());
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
        GTEST_SKIP() << "Requires a GLES driver.";
    }
    constexpr int kSize = 64;
    gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.NoDelayCloseColorBuffer.setEnabled(true);

    const bool initialized =
        FrameBuffer::initialize(kSize, kSize, features, /*useSubWindow=*/false);
    struct ScopedFinalize {
        bool active = false;
        ~ScopedFinalize() {
            if (active) {
                FrameBuffer::finalize();
            }
        }
    } guard{initialized};
    ASSERT_TRUE(initialized);

    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    auto rti = std::make_unique<RenderThreadInfo>();
    rti->initGl(fb->getEmulationGl());

    const HandleType pendingTarget =
        fb->createColorBuffer(kSize, kSize, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType pendingLayer =
        fb->createColorBuffer(kSize, kSize, GfxstreamFormat::R8G8B8A8_UNORM);
    const HandleType directTarget =
        fb->createColorBuffer(kSize, kSize, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, pendingTarget);
    ASSERT_NE((HandleType)0, pendingLayer);
    ASSERT_NE((HandleType)0, directTarget);
    ASSERT_EQ(0, fb->openColorBuffer(pendingTarget));
    ASSERT_EQ(0, fb->openColorBuffer(pendingLayer));
    ASSERT_EQ(0, fb->openColorBuffer(directTarget));
    fillColorBufferRgba(fb, pendingTarget, kSize, kSize, {0, 0, 0, 255});
    fillColorBufferRgba(fb, pendingLayer, kSize, kSize, {0, 0, 255, 255});
    fillColorBufferRgba(fb, directTarget, kSize, kSize, {255, 0, 0, 255});

    fb->setPostCallback(nullptr, nullptr, /*displayId=*/0, /*useBgraReadback=*/false);

    auto req = makeLayerComposeV2(0, pendingTarget, pendingLayer, kSize, kSize);
    ASSERT_TRUE(fb->compose(static_cast<uint32_t>(req.size()), req.data(), /*post=*/true));

    // Close both pinned handles while deferred, then supersede with a direct post()
    // so erasePendingHeadlessComposeLocked() destroys the last refs before post()
    // binds the GL context.
    fb->closeColorBuffer(pendingLayer);
    fb->closeColorBuffer(pendingTarget);

    ASSERT_TRUE(fb->post(directTarget));
    EXPECT_EQ(-1, fb->openColorBuffer(pendingLayer));
    EXPECT_EQ(-1, fb->openColorBuffer(pendingTarget));

    PixelCaptureContext ctx{fb};
    fb->setPostCallback(&PixelCaptureContext::onPost, &ctx, /*displayId=*/0,
                        /*useBgraReadback=*/false);
    EXPECT_TRUE(fb->repost());
    EXPECT_TRUE(ctx.hasPixel);
    EXPECT_EQ((std::array<uint8_t, 4>{255, 0, 0, 255}), ctx.lastPixel);

    fb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    fb->closeColorBuffer(directTarget);
}
#endif

TEST_F(FrameBufferTest, ComposePostsDisplay0AndDisplay6ToSeparatePostCallbacks) {
    const int kOuterWidth = 128;
    const int kOuterHeight = 320;
    HandleType innerHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, innerHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(innerHandle));

    HandleType outerHandle =
        mFb->createColorBuffer(kOuterWidth, kOuterHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, outerHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(outerHandle));

    uint32_t outerDisplayId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerDisplayId));
    ASSERT_EQ(6u, outerDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOuterWidth, kOuterHeight, 420));

    struct PostContext {
        int count = 0;
        uint32_t displayId = 99;
        int width = 0;
        int height = 0;
    } innerCtx, outerCtx;

    auto onPostCb = +[](void* context, uint32_t displayId, int width, int height, int /*ydir*/,
                        int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        auto* ctx = static_cast<PostContext*>(context);
        ++ctx->count;
        ctx->displayId = displayId;
        ctx->width = width;
        ctx->height = height;
    };

    mFb->setPostCallback(onPostCb, &innerCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    mFb->setPostCallback(onPostCb, &outerCtx, /*displayId=*/6, /*useBgraReadback=*/false);

    std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
    composeDev->version = 2;
    composeDev->displayId = 6;
    composeDev->targetHandle = outerHandle;
    composeDev->numLayers = 1;
    composeDev->layer[0].cbHandle = 0;
    composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    composeDev->layer[0].displayFrame = {0, 0, kOuterWidth, kOuterHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(kOuterWidth),
                                 static_cast<float>(kOuterHeight)};
    composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    composeDev->layer[0].alpha = 1.0f;
    composeDev->layer[0].color = {0, 255, 0, 255};
    composeDev->layer[0].transform = HWC_TRANSFORM_NONE;

    mFb->resetGuestPostedAFrame();
    // Not a pixel-fold device: only display 0 is ever posted.
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());

    struct ScopedDisplayOps {
        gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
        ~ScopedDisplayOps() { set_gfxstream_multi_display_operations(saved); }
    } scopedOps;
    gfxstream_multi_display_ops pixelFoldOps = scopedOps.saved;
    pixelFoldOps.is_pixel_fold = []() { return true; };
    set_gfxstream_multi_display_operations(pixelFoldOps);

    // Virtual display 1 does not post onto either physical console buffer.
    composeDev->displayId = 1;
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());

    // Outer display 6 posts exclusively to m_onPost[6] and primes its PBO ring on the very
    // first frame so static outer screens do not wait 3 frames before firing doPostCallback.
    composeDev->displayId = 6;
    composeDev->targetHandle = outerHandle;
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    if (!mUseSubWindow) {
        EXPECT_EQ(0, innerCtx.count);
        EXPECT_EQ(1, outerCtx.count);
        EXPECT_EQ(6u, outerCtx.displayId);
        EXPECT_EQ(kOuterWidth, outerCtx.width);
        EXPECT_EQ(kOuterHeight, outerCtx.height);

        // A subsequent non-primed frame marks hasUnflushedFrame; flushReadPipeline(6) delivers it
        // once and a repeat flush is a no-op.
        EXPECT_TRUE(mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(),
                                 /*post=*/true));
        if (mFb->asyncReadbackSupported()) {
            mFb->flushReadPipeline(0);
            mFb->flushReadPipeline(6);
            const int countAfterFlush = outerCtx.count;
            EXPECT_GE(countAfterFlush, 2);
            mFb->flushReadPipeline(6);
            EXPECT_EQ(countAfterFlush, outerCtx.count);
        }
        EXPECT_EQ(0, innerCtx.count);
    }

    // Inner display 0 posts exclusively to m_onPost[0], leaving m_onPost[6] untouched.
    const int outerCountBeforeInner = outerCtx.count;
    composeDev->displayId = 0;
    composeDev->targetHandle = innerHandle;
    composeDev->layer[0].displayFrame = {0, 0, mWidth, mHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(mWidth),
                                 static_cast<float>(mHeight)};
    EXPECT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    if (!mUseSubWindow) {
        if (mFb->asyncReadbackSupported()) {
            mFb->flushReadPipeline(0);
            mFb->flushReadPipeline(6);
        }
        EXPECT_GE(innerCtx.count, 1);
        EXPECT_EQ(0u, innerCtx.displayId);
        EXPECT_EQ(mWidth, innerCtx.width);
        EXPECT_EQ(mHeight, innerCtx.height);
        EXPECT_EQ(outerCountBeforeInner, outerCtx.count);
    }

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->destroyDisplay(6);
    mFb->closeColorBuffer(outerHandle);
    mFb->closeColorBuffer(innerHandle);
}

TEST_F(FrameBufferTest, Display0PreconfiguredModesSwitchWithoutReallocationAndSkipUnconfiguredSize) {
    if (mUseSubWindow) {
        GTEST_SKIP() << "Post callbacks are not delivered with a sub-window; nothing to assert.";
    }
    const int kUnfoldedWidth = 320;
    const int kUnfoldedHeight = 280;
    const int kTabletWidth = 300;
    const int kTabletHeight = 200;
    const int kDesktopWidth = 360;
    const int kDesktopHeight = 260;
    const int kUnconfiguredWidth = 140;
    const int kUnconfiguredHeight = 310;

    mFb->setDisplayConfigs(0, mWidth, mHeight, 420, 420);
    mFb->setDisplayConfigs(1, kUnfoldedWidth, kUnfoldedHeight, 420, 420);
    mFb->setDisplayConfigs(2, kTabletWidth, kTabletHeight, 240, 240);
    mFb->setDisplayActiveConfig(0);

    HandleType phoneHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, phoneHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(phoneHandle));

    HandleType unfoldedHandle =
        mFb->createColorBuffer(kUnfoldedWidth, kUnfoldedHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, unfoldedHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(unfoldedHandle));

    HandleType tabletHandle =
        mFb->createColorBuffer(kTabletWidth, kTabletHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, tabletHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(tabletHandle));

    HandleType desktopHandle =
        mFb->createColorBuffer(kDesktopWidth, kDesktopHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, desktopHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(desktopHandle));

    HandleType unconfiguredHandle = mFb->createColorBuffer(kUnconfiguredWidth, kUnconfiguredHeight,
                                                           GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, unconfiguredHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(unconfiguredHandle));

    struct PostContext {
        int count = 0;
        uint32_t displayId = 99;
        int width = 0;
        int height = 0;
    } postCtx;

    auto onPostCb = +[](void* context, uint32_t displayId, int width, int height, int /*ydir*/,
                        int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        auto* ctx = static_cast<PostContext*>(context);
        ++ctx->count;
        ctx->displayId = displayId;
        ctx->width = width;
        ctx->height = height;
    };

    mFb->setPostCallback(onPostCb, &postCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    // Registering a larger display 0 config after setPostCallback() also pre-expands m_onPost[0].
    mFb->setDisplayConfigs(3, kDesktopWidth, kDesktopHeight, 160, 160);

    auto composeDisplay0 = [&](HandleType targetHandle, int w, int h) {
        std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
        auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
        composeDev->version = 2;
        composeDev->displayId = 0;
        composeDev->targetHandle = targetHandle;
        composeDev->numLayers = 1;
        composeDev->layer[0].cbHandle = 0;
        composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
        composeDev->layer[0].displayFrame = {0, 0, w, h};
        composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
        composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
        composeDev->layer[0].alpha = 1.0f;
        composeDev->layer[0].color = {0, 128, 255, 255};
        composeDev->layer[0].transform = HWC_TRANSFORM_NONE;
        return mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(),
                            /*post=*/true);
    };

    EXPECT_TRUE(composeDisplay0(phoneHandle, mWidth, mHeight));
    if (!mUseSubWindow) {
        EXPECT_EQ(1, postCtx.count);
        EXPECT_EQ(0u, postCtx.displayId);
        EXPECT_EQ(mWidth, postCtx.width);
        EXPECT_EQ(mHeight, postCtx.height);
    }

    // Switching to the larger preconfigured unfolded mode primes immediately on its first frame.
    EXPECT_TRUE(composeDisplay0(unfoldedHandle, kUnfoldedWidth, kUnfoldedHeight));
    if (!mUseSubWindow) {
        EXPECT_EQ(2, postCtx.count);
        EXPECT_EQ(0u, postCtx.displayId);
        EXPECT_EQ(kUnfoldedWidth, postCtx.width);
        EXPECT_EQ(kUnfoldedHeight, postCtx.height);
    }

    // Switching to the preconfigured tablet mode also delivers immediately on its first frame.
    EXPECT_TRUE(composeDisplay0(tabletHandle, kTabletWidth, kTabletHeight));
    if (!mUseSubWindow) {
        EXPECT_EQ(3, postCtx.count);
        EXPECT_EQ(0u, postCtx.displayId);
        EXPECT_EQ(kTabletWidth, postCtx.width);
        EXPECT_EQ(kTabletHeight, postCtx.height);
    }

    // Switching to config 3 (registered after setPostCallback) also delivers immediately.
    EXPECT_TRUE(composeDisplay0(desktopHandle, kDesktopWidth, kDesktopHeight));
    if (!mUseSubWindow) {
        EXPECT_EQ(4, postCtx.count);
        EXPECT_EQ(0u, postCtx.displayId);
        EXPECT_EQ(kDesktopWidth, postCtx.width);
        EXPECT_EQ(kDesktopHeight, postCtx.height);
    }

    // An unconfigured size is rejected and does not overwrite m_onPost[0].
    const int countBeforeUnconfigured = postCtx.count;
    EXPECT_TRUE(composeDisplay0(unconfiguredHandle, kUnconfiguredWidth, kUnconfiguredHeight));
    if (!mUseSubWindow) {
        EXPECT_EQ(countBeforeUnconfigured, postCtx.count);
        EXPECT_EQ(kDesktopWidth, postCtx.width);
        EXPECT_EQ(kDesktopHeight, postCtx.height);
    }

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(unconfiguredHandle);
    mFb->closeColorBuffer(desktopHandle);
    mFb->closeColorBuffer(tabletHandle);
    mFb->closeColorBuffer(unfoldedHandle);
    mFb->closeColorBuffer(phoneHandle);
}

TEST_F(FrameBufferTest, PostSecondaryDisplayDoesNotOverwritePrimaryDisplay0) {
    const int kSecondaryWidth = 160;
    const int kSecondaryHeight = 120;
    const uint32_t kSecondaryDisplayId = 7;

    // Untracked primary ColorBuffer defaults to display 0.
    HandleType untrackedPrimaryHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, untrackedPrimaryHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(untrackedPrimaryHandle));

    HandleType primaryHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, primaryHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(primaryHandle));
    std::vector<uint8_t> primaryPixels(static_cast<size_t>(mWidth) * mHeight * 4, 0);
    for (size_t i = 0; i < primaryPixels.size(); i += 4) {
        primaryPixels[i + 0] = 255;
        primaryPixels[i + 1] = 0;
        primaryPixels[i + 2] = 0;
        primaryPixels[i + 3] = 255;
    }
    EXPECT_TRUE(mFb->updateColorBuffer(primaryHandle, 0, 0, mWidth, mHeight,
                                       GfxstreamFormat::R8G8B8A8_UNORM, primaryPixels.data()));

    HandleType secondaryHandle =
        mFb->createColorBuffer(kSecondaryWidth, kSecondaryHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, secondaryHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(secondaryHandle));
    std::vector<uint8_t> secondaryPixels(
        static_cast<size_t>(kSecondaryWidth) * kSecondaryHeight * 4, 0);
    for (size_t i = 0; i < secondaryPixels.size(); i += 4) {
        secondaryPixels[i + 0] = 0;
        secondaryPixels[i + 1] = 0;
        secondaryPixels[i + 2] = 255;
        secondaryPixels[i + 3] = 255;
    }
    EXPECT_TRUE(mFb->updateColorBuffer(secondaryHandle, 0, 0, kSecondaryWidth, kSecondaryHeight,
                                       GfxstreamFormat::R8G8B8A8_UNORM, secondaryPixels.data()));

    uint32_t createdSecondaryId = kSecondaryDisplayId;
    ASSERT_EQ(0, mFb->createDisplay(&createdSecondaryId));
    ASSERT_EQ(kSecondaryDisplayId, createdSecondaryId);
    ASSERT_EQ(
        0, mFb->setDisplayPose(kSecondaryDisplayId, 0, 0, kSecondaryWidth, kSecondaryHeight, 160));

    struct PostContext {
        int count = 0;
        uint32_t displayId = 99;
    } primaryPostCtx, secondaryPostCtx;

    auto onPostCb = +[](void* context, uint32_t displayId, int /*width*/, int /*height*/,
                        int /*ydir*/, int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        auto* ctx = static_cast<PostContext*>(context);
        ++ctx->count;
        ctx->displayId = displayId;
    };

    mFb->setPostCallback(onPostCb, &primaryPostCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    mFb->setPostCallback(onPostCb, &secondaryPostCtx, kSecondaryDisplayId,
                         /*useBgraReadback=*/false);

    // Invalid handles fail closed and still fire postWithCallback's completion callback.
    mFb->resetGuestPostedAFrame();
    constexpr HandleType kInvalidHandle = 0xDEADu;
    EXPECT_FALSE(mFb->post(kInvalidHandle));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    bool invalidCallbackFired = false;
    mFb->postWithCallback(kInvalidHandle, [&](std::shared_future<void> waitForGpu) {
        waitForGpu.wait();
        invalidCallbackFired = true;
    });
    EXPECT_TRUE(invalidCallbackFired);
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());

    // Bind secondary display first so MultiDisplay has an active secondary display when testing
    // untracked primary ColorBuffers and Case 2 multi-display readbacks.
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(kSecondaryDisplayId, secondaryHandle));

    // Untracked primary ColorBuffer defaults to display 0 even when secondary displays exist.
    EXPECT_TRUE(mFb->post(untrackedPrimaryHandle));
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(untrackedPrimaryHandle, mFb->getLastPostedColorBuffer());

    // Tracked primary ColorBuffer (rcSetDisplayColorBuffer(0, ...) + rcFBPost) posts to display 0.
    mFb->resetGuestPostedAFrame();
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(0, primaryHandle));
    EXPECT_TRUE(mFb->post(primaryHandle));
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());
    if (!mUseSubWindow && mFb->asyncReadbackSupported()) {
        mFb->flushReadPipeline(0);
        mFb->flushReadPipeline(kSecondaryDisplayId);
    }

    const int primaryCountBeforeSecondaryPost = primaryPostCtx.count;
    const int secondaryCountBeforeSecondaryPost = secondaryPostCtx.count;

    // Simulate HWC3 CLIENT composition on passenger display 7: rcSetDisplayColorBuffer + rcFBPost.
    mFb->resetGuestPostedAFrame();
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(kSecondaryDisplayId, secondaryHandle));
    EXPECT_TRUE(mFb->post(secondaryHandle));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    // postWithCallback on a secondary display also completes its callback without clobbering 0.
    bool secondaryCallbackFired = false;
    mFb->postWithCallback(secondaryHandle, [&](std::shared_future<void> waitForGpu) {
        waitForGpu.wait();
        secondaryCallbackFired = true;
    });
    EXPECT_TRUE(secondaryCallbackFired);
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(primaryHandle, mFb->getLastPostedColorBuffer());

    if (!mUseSubWindow) {
        if (mFb->asyncReadbackSupported()) {
            mFb->flushReadPipeline(0);
            mFb->flushReadPipeline(kSecondaryDisplayId);
        }
        EXPECT_EQ(primaryCountBeforeSecondaryPost, primaryPostCtx.count);
        EXPECT_EQ(secondaryCountBeforeSecondaryPost, secondaryPostCtx.count);
    }

    uint32_t boundSecondaryCb = 0;
    ASSERT_EQ(0, mFb->getDisplayColorBuffer(kSecondaryDisplayId, &boundSecondaryCb));
    EXPECT_EQ(secondaryHandle, boundSecondaryCb);

    std::vector<uint8_t> readPrimary(static_cast<size_t>(mWidth) * mHeight * 4, 0);
    mFb->readColorBuffer(mFb->getLastPostedColorBuffer(), 0, 0, mWidth, mHeight,
                         GfxstreamFormat::R8G8B8A8_UNORM, readPrimary.data(), readPrimary.size());
    EXPECT_EQ(255u, readPrimary[0]);
    EXPECT_EQ(0u, readPrimary[2]);

    std::vector<uint8_t> readSecondary(static_cast<size_t>(kSecondaryWidth) * kSecondaryHeight * 4,
                                       0);
    mFb->readColorBuffer(boundSecondaryCb, 0, 0, kSecondaryWidth, kSecondaryHeight,
                         GfxstreamFormat::R8G8B8A8_UNORM, readSecondary.data(),
                         readSecondary.size());
    EXPECT_EQ(0u, readSecondary[0]);
    EXPECT_EQ(255u, readSecondary[2]);

#ifdef CONFIG_AEMU
    unsigned int scrW = 0, scrH = 0;
    std::vector<uint8_t> scrPrimary(static_cast<size_t>(mWidth) * mHeight * 4, 0);
    size_t scrPrimaryBytes = scrPrimary.size();
    ASSERT_EQ(0, mFb->getScreenshot(4, &scrW, &scrH, scrPrimary.data(), &scrPrimaryBytes,
                                    /*displayId=*/0, mWidth, mHeight, 0, {{0, 0}, {0, 0}}));
    EXPECT_EQ(255u, scrPrimary[0]);
    EXPECT_EQ(0u, scrPrimary[2]);
#endif

    mFb->setPostCallback(nullptr, nullptr, kSecondaryDisplayId);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->setDisplayColorBuffer(0, 0);
    mFb->destroyDisplay(kSecondaryDisplayId);
    mFb->closeColorBuffer(secondaryHandle);
    mFb->closeColorBuffer(primaryHandle);
    mFb->closeColorBuffer(untrackedPrimaryHandle);
}

TEST_F(FrameBufferTest, PostPixelFoldOuterDisplay6AndIgnoresVirtualDisplay) {
    const int kOuterDistinctWidth = 128;
    const int kOuterDistinctHeight = 320;

    HandleType innerHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, innerHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(innerHandle));

    // Same-dimension outer handle verifies explicit display 6 ownership routing without heuristics.
    HandleType outerSameSizeHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, outerSameSizeHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(outerSameSizeHandle));

    HandleType outerDistinctHandle1 = mFb->createColorBuffer(
        kOuterDistinctWidth, kOuterDistinctHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, outerDistinctHandle1);
    EXPECT_EQ(0, mFb->openColorBuffer(outerDistinctHandle1));

    HandleType outerDistinctHandle2 = mFb->createColorBuffer(
        kOuterDistinctWidth, kOuterDistinctHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, outerDistinctHandle2);
    EXPECT_EQ(0, mFb->openColorBuffer(outerDistinctHandle2));

    HandleType virtualHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, virtualHandle);
    EXPECT_EQ(0, mFb->openColorBuffer(virtualHandle));

    uint32_t virtualDisplayId = 1;
    ASSERT_EQ(0, mFb->createDisplay(&virtualDisplayId));
    ASSERT_EQ(1u, virtualDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(1, 0, 0, mWidth, mHeight, 240));

    uint32_t outerDisplayId = 6;
    ASSERT_EQ(0, mFb->createDisplay(&outerDisplayId));
    ASSERT_EQ(6u, outerDisplayId);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, mWidth, mHeight, 420));

    struct ScopedDisplayOps {
        gfxstream_multi_display_ops saved = get_gfxstream_multi_display_operations();
        ~ScopedDisplayOps() { set_gfxstream_multi_display_operations(saved); }
    } scopedOps;
    gfxstream_multi_display_ops pixelFoldOps = scopedOps.saved;
    pixelFoldOps.is_pixel_fold = []() { return true; };
    set_gfxstream_multi_display_operations(pixelFoldOps);

    struct PostContext {
        int count = 0;
        uint32_t displayId = 99;
    } innerCtx, outerCtx;

    auto onPostCb = +[](void* context, uint32_t displayId, int /*width*/, int /*height*/,
                        int /*ydir*/, int /*format*/, int /*type*/, unsigned char* /*pixels*/) {
        auto* ctx = static_cast<PostContext*>(context);
        ++ctx->count;
        ctx->displayId = displayId;
    };

    mFb->setPostCallback(onPostCb, &innerCtx, /*displayId=*/0, /*useBgraReadback=*/false);
    mFb->setPostCallback(onPostCb, &outerCtx, /*displayId=*/6, /*useBgraReadback=*/false);

    ASSERT_EQ(0, mFb->setDisplayColorBuffer(0, innerHandle));
    EXPECT_TRUE(mFb->post(innerHandle));
    EXPECT_EQ(innerHandle, mFb->getLastPostedColorBuffer());
    if (!mUseSubWindow && mFb->asyncReadbackSupported()) {
        mFb->flushReadPipeline(0);
    }
    const int innerCountBeforeVirtual = innerCtx.count;

    // Virtual display 1 CLIENT composition must not overwrite the foldable console window.
    mFb->resetGuestPostedAFrame();
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(1, virtualHandle));
    EXPECT_TRUE(mFb->post(virtualHandle));
    EXPECT_FALSE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(innerHandle, mFb->getLastPostedColorBuffer());
    if (!mUseSubWindow) {
        EXPECT_EQ(innerCountBeforeVirtual, innerCtx.count);
        EXPECT_EQ(0, outerCtx.count);
    }

    // Outer display 6 CLIENT composition posts to display 6 even when matching display 0 size.
    mFb->resetGuestPostedAFrame();
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(6, outerSameSizeHandle));
    EXPECT_TRUE(mFb->post(outerSameSizeHandle));
    EXPECT_TRUE(mFb->hasGuestPostedAFrame());
    EXPECT_EQ(outerSameSizeHandle, mFb->getLastPostedColorBuffer());
    if (!mUseSubWindow) {
        if (mFb->asyncReadbackSupported()) {
            mFb->flushReadPipeline(6);
        }
        EXPECT_EQ(innerCountBeforeVirtual, innerCtx.count);
        EXPECT_GE(outerCtx.count, 1);
        EXPECT_EQ(6u, outerCtx.displayId);
    }

    // Reconfigure outer display 6 to distinct dimensions and verify folded repost() still routes
    // to m_onPost[6] even after MultiDisplay[6] rotates to the next swapchain buffer.
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    ASSERT_EQ(0, mFb->setDisplayPose(6, 0, 0, kOuterDistinctWidth, kOuterDistinctHeight, 420));
    outerCtx = {};
    mFb->setPostCallback(onPostCb, &outerCtx, /*displayId=*/6, /*useBgraReadback=*/false);

    ASSERT_EQ(0, mFb->setDisplayColorBuffer(6, outerDistinctHandle1));
    EXPECT_TRUE(mFb->post(outerDistinctHandle1));
    ASSERT_EQ(0, mFb->setDisplayColorBuffer(6, outerDistinctHandle2));
    const int outerCountBeforeRepost = outerCtx.count;
    EXPECT_TRUE(mFb->repost());
    if (!mUseSubWindow) {
        EXPECT_EQ(innerCountBeforeVirtual, innerCtx.count);
        EXPECT_GT(outerCtx.count, outerCountBeforeRepost);
        EXPECT_EQ(6u, outerCtx.displayId);
    }

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/6);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->setDisplayColorBuffer(0, 0);
    mFb->destroyDisplay(6);
    mFb->destroyDisplay(1);
    mFb->closeColorBuffer(virtualHandle);
    mFb->closeColorBuffer(outerDistinctHandle2);
    mFb->closeColorBuffer(outerDistinctHandle1);
    mFb->closeColorBuffer(outerSameSizeHandle);
    mFb->closeColorBuffer(innerHandle);
}

class FrameBufferGuestVulkanOnlyTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue())
            << "Failed to configure graphics test environment!";
    }

    void SetUp() override {
        if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
            GTEST_SKIP() << "Skipping Vulkan test without a graphics test Vulkan driver.";
        }
        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    }

    void TearDown() override {
        if (mFb) {
            FrameBuffer::finalize();
            mFb = nullptr;
        }
    }

    bool initFrameBuffer(int width, int height, bool vulkanNativeSwapchain = false,
                         bool refCountPipe = false) {
        return initFrameBuffer(width, height, vulkanNativeSwapchain, refCountPipe,
                               /*noDelayCloseColorBuffer=*/false);
    }

    bool initFrameBuffer(int width, int height, bool vulkanNativeSwapchain, bool refCountPipe,
                         bool noDelayCloseColorBuffer) {
        FeatureSet features = {};
        features.Vulkan.setEnabled(true);
        features.GuestVulkanOnly.setEnabled(true);
        features.VulkanNativeSwapchain.setEnabled(vulkanNativeSwapchain);
        features.RefCountPipe.setEnabled(refCountPipe);
        features.NoDelayCloseColorBuffer.setEnabled(noDelayCloseColorBuffer);
        features.HostComposition.setEnabled(true);
        features.HwcMultiConfigs.setEnabled(true);
        features.Surfaceless.setEnabled(true);
        if (!FrameBuffer::initialize(width, height, features, /*useSubWindow=*/false)) {
            return false;
        }
        mFb = FrameBuffer::getFB();
        return mFb != nullptr;
    }

    struct PostCapture {
        int count = 0;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> pixels;
    };

    static void onPostCb(void* context, uint32_t /*displayId*/, int width, int height, int /*ydir*/,
                         int /*format*/, int /*type*/, unsigned char* pixels) {
        auto* cap = static_cast<PostCapture*>(context);
        ++cap->count;
        cap->width = width;
        cap->height = height;
        if (pixels != nullptr && width > 0 && height > 0) {
            const size_t bytes = static_cast<size_t>(width) * height * 4;
            cap->pixels.assign(pixels, pixels + bytes);
        }
    }

    FrameBuffer* mFb = nullptr;
};

TEST_F(FrameBufferGuestVulkanOnlyTest, PostCallbackDeliversRgbaAndBgraFromColorBufferVk) {
    constexpr int kWidth = 4;
    constexpr int kHeight = 2;
    ASSERT_TRUE(initFrameBuffer(kWidth, kHeight));
    EXPECT_FALSE(mFb->hasEmulationGl());
    EXPECT_TRUE(mFb->hasEmulationVk());
    EXPECT_FALSE(mFb->asyncReadbackSupported());

    HandleType rgbaCb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE(HandleType{0}, rgbaCb);
    ASSERT_EQ(0, mFb->openColorBuffer(rgbaCb));

    // Row 0 = (R=0x11, G=0x22, B=0x33, A=0x44), Row 1 = (R=0xaa, G=0xbb, B=0xcc, A=0xdd)
    std::vector<uint8_t> srcRgba(kWidth * kHeight * 4);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            srcRgba[i + 0] = (y == 0) ? 0x11 : 0xaa;
            srcRgba[i + 1] = (y == 0) ? 0x22 : 0xbb;
            srcRgba[i + 2] = (y == 0) ? 0x33 : 0xcc;
            srcRgba[i + 3] = (y == 0) ? 0x44 : 0xdd;
        }
    }
    ASSERT_TRUE(mFb->updateColorBuffer(rgbaCb, 0, 0, kWidth, kHeight,
                                       GfxstreamFormat::R8G8B8A8_UNORM, srcRgba.data()));

    // BGRA readback (used by goldfish_gpu): R8G8B8A8 -> B8G8R8A8.
    PostCapture bgraCapture;
    mFb->setPostCallback(&onPostCb, &bgraCapture, /*displayId=*/0, /*useBgraReadback=*/true);
    EXPECT_TRUE(mFb->post(rgbaCb));
    ASSERT_EQ(1, bgraCapture.count);
    EXPECT_EQ(kWidth, bgraCapture.width);
    EXPECT_EQ(kHeight, bgraCapture.height);
    ASSERT_EQ(srcRgba.size(), bgraCapture.pixels.size());
    EXPECT_EQ(0x33u, bgraCapture.pixels[0]);
    EXPECT_EQ(0x22u, bgraCapture.pixels[1]);
    EXPECT_EQ(0x11u, bgraCapture.pixels[2]);
    EXPECT_EQ(0x44u, bgraCapture.pixels[3]);
    const size_t row1 = static_cast<size_t>(kWidth) * 4;
    EXPECT_EQ(0xccu, bgraCapture.pixels[row1 + 0]);
    EXPECT_EQ(0xbbu, bgraCapture.pixels[row1 + 1]);
    EXPECT_EQ(0xaau, bgraCapture.pixels[row1 + 2]);
    EXPECT_EQ(0xddu, bgraCapture.pixels[row1 + 3]);

    // flushReadPipeline and getPixels are safe no-ops in headless Vulkan-only mode.
    mFb->flushReadPipeline(0);
    EXPECT_EQ(1, bgraCapture.count);
    std::vector<uint8_t> getPixelsBuf(srcRgba.size(), 0x5a);
    mFb->getPixels(getPixelsBuf.data(), static_cast<uint32_t>(getPixelsBuf.size()),
                   /*displayId=*/0);
    EXPECT_THAT(getPixelsBuf, ::testing::Each(0x5au));

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);

    // RGBA readback: R8G8B8A8 stays in RGBA order.
    PostCapture rgbaCapture;
    mFb->setPostCallback(&onPostCb, &rgbaCapture, /*displayId=*/0, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->post(rgbaCb));
    ASSERT_EQ(1, rgbaCapture.count);
    EXPECT_EQ(srcRgba, rgbaCapture.pixels);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);

    // B8G8R8A8 source buffer: BGRA stays BGRA, RGBA swaps to RGBA.
    HandleType bgraCb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::B8G8R8A8_UNORM);
    ASSERT_NE(HandleType{0}, bgraCb);
    ASSERT_EQ(0, mFb->openColorBuffer(bgraCb));
    std::vector<uint8_t> srcBgra(kWidth * kHeight * 4);
    for (size_t i = 0; i < srcBgra.size(); i += 4) {
        srcBgra[i + 0] = 0x33;  // B
        srcBgra[i + 1] = 0x22;  // G
        srcBgra[i + 2] = 0x11;  // R
        srcBgra[i + 3] = 0xff;  // A
    }
    ASSERT_TRUE(mFb->updateColorBuffer(bgraCb, 0, 0, kWidth, kHeight,
                                       GfxstreamFormat::B8G8R8A8_UNORM, srcBgra.data()));

    PostCapture directBgra;
    mFb->setPostCallback(&onPostCb, &directBgra, /*displayId=*/0, /*useBgraReadback=*/true);
    EXPECT_TRUE(mFb->post(bgraCb));
    ASSERT_EQ(1, directBgra.count);
    EXPECT_EQ(srcBgra, directBgra.pixels);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);

    PostCapture swappedRgba;
    mFb->setPostCallback(&onPostCb, &swappedRgba, /*displayId=*/0, /*useBgraReadback=*/false);
    EXPECT_TRUE(mFb->post(bgraCb));
    ASSERT_EQ(1, swappedRgba.count);
    ASSERT_EQ(srcBgra.size(), swappedRgba.pixels.size());
    EXPECT_EQ(0x11u, swappedRgba.pixels[0]);
    EXPECT_EQ(0x22u, swappedRgba.pixels[1]);
    EXPECT_EQ(0x33u, swappedRgba.pixels[2]);
    EXPECT_EQ(0xffu, swappedRgba.pixels[3]);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);

    mFb->closeColorBuffer(bgraCb);

    // R8G8B8_UNORM source buffer is promoted internally to 4-bpp R8G8B8A8_UNORM by VkEmulation.
    HandleType rgbCb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM);
    ASSERT_NE(HandleType{0}, rgbCb);
    ASSERT_EQ(0, mFb->openColorBuffer(rgbCb));
    std::vector<uint8_t> srcRgb(kWidth * kHeight * 3);
    for (size_t i = 0; i < srcRgb.size(); i += 3) {
        srcRgb[i + 0] = 0x12;  // R
        srcRgb[i + 1] = 0x34;  // G
        srcRgb[i + 2] = 0x56;  // B
    }
    ASSERT_TRUE(mFb->updateColorBuffer(rgbCb, 0, 0, kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM,
                                       srcRgb.data()));

    PostCapture rgbAsBgra;
    mFb->setPostCallback(&onPostCb, &rgbAsBgra, /*displayId=*/0, /*useBgraReadback=*/true);
    EXPECT_TRUE(mFb->post(rgbCb));
    ASSERT_EQ(1, rgbAsBgra.count);
    ASSERT_EQ(static_cast<size_t>(kWidth) * kHeight * 4, rgbAsBgra.pixels.size());
    EXPECT_EQ(0x56u, rgbAsBgra.pixels[0]);
    EXPECT_EQ(0x34u, rgbAsBgra.pixels[1]);
    EXPECT_EQ(0x12u, rgbAsBgra.pixels[2]);
    EXPECT_EQ(0xffu, rgbAsBgra.pixels[3]);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(rgbCb);

    // Unsupported Vulkan ColorBuffer format (R5G6B5_UNORM) is skipped without invoking onPost.
    HandleType rgb565Cb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::R5G6B5_UNORM);
    ASSERT_NE(HandleType{0}, rgb565Cb);
    ASSERT_EQ(0, mFb->openColorBuffer(rgb565Cb));
    PostCapture unsupportedCapture;
    mFb->setPostCallback(&onPostCb, &unsupportedCapture, /*displayId=*/0,
                         /*useBgraReadback=*/true);
    EXPECT_TRUE(mFb->post(rgb565Cb));
    EXPECT_EQ(0, unsupportedCapture.count);
    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(rgb565Cb);

    mFb->closeColorBuffer(rgbaCb);
}

TEST_F(FrameBufferGuestVulkanOnlyTest, Rgb8AcceptsRgbaUpdateAndOddNv21RepacksLayouts) {
    constexpr uint32_t kWidth = 15;
    constexpr uint32_t kHeight = 16;
    ASSERT_TRUE(initFrameBuffer(kWidth, kHeight));
    EXPECT_FALSE(mFb->hasEmulationGl());
    EXPECT_TRUE(mFb->hasEmulationVk());

    // Vulkan-only R8G8B8_UNORM ColorBuffer updated with R8G8B8A8_UNORM (API 33-35 ranchu
    // gralloc RGBX path) must pack 4-bpp RGBA -> 3-bpp RGB before VkEmulation converts RGB -> RGBA.
    HandleType rgbCb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM);
    ASSERT_NE(HandleType{0}, rgbCb);
    ASSERT_EQ(0, mFb->openColorBuffer(rgbCb));
    std::vector<uint8_t> rgbaInput(static_cast<size_t>(kWidth) * kHeight * 4);
    for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
        rgbaInput[i * 4 + 0] = 0x19;
        rgbaInput[i * 4 + 1] = 0x2A;
        rgbaInput[i * 4 + 2] = 0x3B;
        rgbaInput[i * 4 + 3] = 0xFF;
    }
    EXPECT_FALSE(mFb->updateColorBuffer(rgbCb, 0, 0, kWidth + 1, kHeight,
                                        GfxstreamFormat::R8G8B8A8_UNORM, rgbaInput.data()));
    EXPECT_FALSE(mFb->updateColorBuffer(rgbCb, 0, 0, kWidth, kHeight,
                                        GfxstreamFormat::R8G8B8A8_UNORM, rgbaInput.data(),
                                        rgbaInput.size() - 1));
    ASSERT_TRUE(mFb->updateColorBuffer(rgbCb, 0, 0, kWidth, kHeight,
                                       GfxstreamFormat::R8G8B8A8_UNORM, rgbaInput.data(),
                                       rgbaInput.size()));
    std::vector<uint8_t> rgbReadback(static_cast<size_t>(kWidth) * kHeight * 3, 0x00);
    ASSERT_TRUE(mFb->readColorBuffer(rgbCb, 0, 0, kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM,
                                     rgbReadback.data(), rgbReadback.size()));
    for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
        EXPECT_EQ(rgbReadback[i * 3 + 0], 0x19u);
        EXPECT_EQ(rgbReadback[i * 3 + 1], 0x2Au);
        EXPECT_EQ(rgbReadback[i * 3 + 2], 0x3Bu);
    }
    mFb->closeColorBuffer(rgbCb);

    // Vulkan-only odd-width NV21 ColorBuffer must repack strides between caller packed layout
    // (15-byte Y stride, 14-byte UV stride) and Vulkan's 2-pixel aligned layout (16-byte strides).
    if (mFb->isFormatSupported(GfxstreamFormat::NV21)) {
        HandleType oddNv21Cb = mFb->createColorBuffer(kWidth, kHeight, GfxstreamFormat::NV21);
        ASSERT_NE(HandleType{0}, oddNv21Cb);
        ASSERT_EQ(0, mFb->openColorBuffer(oddNv21Cb));

        constexpr size_t glYStride = kWidth;
        constexpr size_t glCStride = (kWidth / 2) * 2;
        constexpr size_t glYSize = glYStride * kHeight;
        constexpr size_t glCSize = glCStride * (kHeight / 2);
        std::vector<uint8_t> glWrite(glYSize + glCSize, 0x00);
        std::memset(glWrite.data(), 0x41, glYSize);
        for (size_t row = 0; row < kHeight / 2; ++row) {
            for (size_t col = 0; col < kWidth / 2; ++col) {
                glWrite[glYSize + row * glCStride + col * 2 + 0] = 0x52;
                glWrite[glYSize + row * glCStride + col * 2 + 1] = 0x63;
            }
        }
        EXPECT_FALSE(mFb->updateColorBuffer(oddNv21Cb, 0, 0, kWidth, kHeight, GfxstreamFormat::NV21,
                                            glWrite.data(), glWrite.size() - 1));
        ASSERT_TRUE(mFb->updateColorBuffer(oddNv21Cb, 0, 0, kWidth, kHeight, GfxstreamFormat::NV21,
                                           glWrite.data(), glWrite.size()));

        std::vector<uint8_t> glRead(glWrite.size(), 0x00);
        EXPECT_FALSE(mFb->readColorBufferYUV(oddNv21Cb, 0, 0, kWidth, kHeight, glRead.data(),
                                             static_cast<uint32_t>(glRead.size() - 1)));
        ASSERT_TRUE(mFb->readColorBufferYUV(oddNv21Cb, 0, 0, kWidth, kHeight, glRead.data(),
                                            static_cast<uint32_t>(glRead.size())));
        EXPECT_EQ(glRead, glWrite);

        mFb->closeColorBuffer(oddNv21Cb);
    }
}

TEST_F(FrameBufferGuestVulkanOnlyTest, ComposeWithNeedPostAndDisplayConfigResize) {
    constexpr int kWidth = 16;
    constexpr int kHeight = 16;
    constexpr int kLargeWidth = 32;
    constexpr int kLargeHeight = 24;
    ASSERT_TRUE(initFrameBuffer(kWidth, kHeight, /*vulkanNativeSwapchain=*/false));
    ASSERT_FALSE(mFb->hasEmulationGl());

    PostCapture cap;
    mFb->setPostCallback(&onPostCb, &cap, /*displayId=*/0, /*useBgraReadback=*/true);

    // Growing display 0 config after setPostCallback must resize m_onPost[0] without touching
    // a null GL ReadbackWorker.
    mFb->setDisplayConfigs(1, kLargeWidth, kLargeHeight, 160, 160);

    HandleType target =
        mFb->createColorBuffer(kLargeWidth, kLargeHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE(HandleType{0}, target);
    ASSERT_EQ(0, mFb->openColorBuffer(target));

    std::vector<uint8_t> composeBuf(sizeof(ComposeDevice_v2) + sizeof(ComposeLayer), 0);
    auto* composeDev = reinterpret_cast<ComposeDevice_v2*>(composeBuf.data());
    composeDev->version = 2;
    composeDev->displayId = 0;
    composeDev->targetHandle = target;
    composeDev->numLayers = 1;
    composeDev->layer[0].cbHandle = 0;
    composeDev->layer[0].composeMode = HWC2_COMPOSITION_SOLID_COLOR;
    composeDev->layer[0].displayFrame = {0, 0, kLargeWidth, kLargeHeight};
    composeDev->layer[0].crop = {0.0f, 0.0f, static_cast<float>(kLargeWidth),
                                 static_cast<float>(kLargeHeight)};
    composeDev->layer[0].blendMode = HWC2_BLEND_MODE_NONE;
    composeDev->layer[0].alpha = 1.0f;
    composeDev->layer[0].color = {0xfe, 0x80, 0x10, 0xff};
    composeDev->layer[0].transform = HWC_TRANSFORM_NONE;

    ASSERT_TRUE(
        mFb->compose(static_cast<uint32_t>(composeBuf.size()), composeBuf.data(), /*post=*/true));
    ASSERT_EQ(1, cap.count);
    EXPECT_EQ(kLargeWidth, cap.width);
    EXPECT_EQ(kLargeHeight, cap.height);
    ASSERT_EQ(static_cast<size_t>(kLargeWidth) * kLargeHeight * 4, cap.pixels.size());
    // Solid color RGBA {0xfe, 0x80, 0x10, 0xff} read back as BGRA -> {0x10, 0x80, 0xfe, 0xff}.
    EXPECT_NEAR(0x10, cap.pixels[0], 1);
    EXPECT_NEAR(0x80, cap.pixels[1], 1);
    EXPECT_NEAR(0xfe, cap.pixels[2], 1);
    EXPECT_EQ(0xffu, cap.pixels[3]);

    mFb->setPostCallback(nullptr, nullptr, /*displayId=*/0);
    mFb->closeColorBuffer(target);
}

TEST_F(FrameBufferGuestVulkanOnlyTest, DestroyColorBufferHandlesRefCountPipeEnabledAndDisabled) {
    const int savedApiLevel = get_gfxstream_guest_android_api_level();
    struct ApiLevelGuard {
        int level;
        ~ApiLevelGuard() { set_gfxstream_guest_android_api_level(level); }
    } apiLevelGuard{savedApiLevel};

    // RefCountPipe enabled: destroyColorBuffer() immediately removes the ColorBuffer.
    ASSERT_TRUE(initFrameBuffer(16, 16, /*vulkanNativeSwapchain=*/false, /*refCountPipe=*/true));
    constexpr HandleType kRefCountPipeHandle = 41001;
    ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(4, 4, GfxstreamFormat::R8G8B8A8_UNORM,
                                                         kRefCountPipeHandle));
    ASSERT_EQ(0, mFb->openColorBuffer(kRefCountPipeHandle));
    ASSERT_NE(nullptr, mFb->findColorBuffer(kRefCountPipeHandle));
    mFb->destroyColorBuffer(kRefCountPipeHandle);
    EXPECT_EQ(nullptr, mFb->findColorBuffer(kRefCountPipeHandle));
    FrameBuffer::finalize();
    mFb = nullptr;

    // RefCountPipe disabled: covers post-O unopened (refcount=0, no underflow), post-O opened
    // (refcount=1, immediate erase), and pre-O opened (refcount=2 + m_procOwnedColorBuffers).
    ASSERT_TRUE(initFrameBuffer(16, 16, /*vulkanNativeSwapchain=*/false, /*refCountPipe=*/false,
                                /*noDelayCloseColorBuffer=*/true));
    set_gfxstream_guest_android_api_level(34);
    constexpr HandleType kUnopenedHandle = 41002;
    ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(4, 4, GfxstreamFormat::R8G8B8A8_UNORM,
                                                         kUnopenedHandle));
    ASSERT_NE(nullptr, mFb->findColorBuffer(kUnopenedHandle));
    mFb->destroyColorBuffer(kUnopenedHandle);
    EXPECT_EQ(nullptr, mFb->findColorBuffer(kUnopenedHandle));

    constexpr HandleType kOpenedHandle = 41003;
    ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(4, 4, GfxstreamFormat::R8G8B8A8_UNORM,
                                                         kOpenedHandle));
    ASSERT_EQ(0, mFb->openColorBuffer(kOpenedHandle));
    mFb->destroyColorBuffer(kOpenedHandle);
    EXPECT_EQ(nullptr, mFb->findColorBuffer(kOpenedHandle));

    // Pre-O (API 25): registerColorBufferLocked initializes refcount=1 and records puid ownership,
    // and openColorBuffer increments refcount=2. destroyColorBuffer must erase both the map entry
    // and stale m_procOwnedColorBuffers entries so subsequent process cleanup does not affect a
    // reused handle.
    set_gfxstream_guest_android_api_level(25);
    constexpr HandleType kPreOHandle = 41004;
    constexpr uint64_t kTestPuid = 777;
    {
        RenderThreadInfo rti;
        rti.setPuid(kTestPuid);
        ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(4, 4, GfxstreamFormat::R8G8B8A8_UNORM,
                                                             kPreOHandle));
        ASSERT_EQ(0, mFb->openColorBuffer(kPreOHandle));
        mFb->destroyColorBuffer(kPreOHandle);
        EXPECT_EQ(nullptr, mFb->findColorBuffer(kPreOHandle));
        rti.setPuid(0);
    }
    // Re-create the same handle under puid=0 and signal kTestPuid dead: must remain alive.
    ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(4, 4, GfxstreamFormat::R8G8B8A8_UNORM,
                                                         kPreOHandle));
    ASSERT_EQ(0, mFb->openColorBuffer(kPreOHandle));
    mFb->signalGuestProcessDead(kTestPuid);
    mFb->waitForAllPendingCleanups();
    EXPECT_NE(nullptr, mFb->findColorBuffer(kPreOHandle));
    mFb->destroyColorBuffer(kPreOHandle);
    EXPECT_EQ(nullptr, mFb->findColorBuffer(kPreOHandle));
}

TEST_F(FrameBufferGuestVulkanOnlyTest, TransferErrorsPropagateFromBackend) {
    ASSERT_TRUE(initFrameBuffer(16, 16, /*vulkanNativeSwapchain=*/false, /*refCountPipe=*/true));

    constexpr uint32_t kCbId = 43001;
    struct stream_renderer_resource_create_args cbArgs = {};
    cbArgs.handle = kCbId;
    cbArgs.target = 2;  // PIPE_TEXTURE_2D
    cbArgs.format = VIRGL_FORMAT_R8G8B8A8_UNORM;
    cbArgs.bind = VIRGL_BIND_SAMPLER_VIEW;
    cbArgs.width = 4;
    cbArgs.height = 4;
    cbArgs.depth = 1;
    cbArgs.array_size = 1;
    auto cbRes = VirtioGpuResource::Create(&cbArgs, nullptr, 0);
    ASSERT_TRUE(cbRes.has_value());

    std::vector<uint8_t> cbPixels(4 * 4 * 4, 0x5A);
    struct iovec cbIov = {.iov_base = cbPixels.data(), .iov_len = cbPixels.size()};
    cbRes->AttachIov(&cbIov, 1);
    struct stream_renderer_box cbBox = {.x = 0, .y = 0, .z = 0, .w = 4, .h = 4, .d = 1};
    mFb->destroyColorBuffer(kCbId);
    EXPECT_EQ(-EINVAL, cbRes->TransferRead(0, &cbBox, std::nullopt));
    EXPECT_EQ(-EINVAL, cbRes->TransferWrite(0, &cbBox, std::nullopt));

    constexpr uint32_t kBufId = 43002;
    struct stream_renderer_resource_create_args bufArgs = {};
    bufArgs.handle = kBufId;
    bufArgs.target = 0;  // PIPE_BUFFER
    bufArgs.format = VIRGL_FORMAT_R8_UNORM;
    bufArgs.bind = VIRGL_BIND_LINEAR;
    bufArgs.width = 64;
    bufArgs.height = 1;
    bufArgs.depth = 1;
    bufArgs.array_size = 1;
    auto bufRes = VirtioGpuResource::Create(&bufArgs, nullptr, 0);
    ASSERT_TRUE(bufRes.has_value());

    std::vector<uint8_t> bufBytes(64, 0xA5);
    struct iovec bufIov = {.iov_base = bufBytes.data(), .iov_len = bufBytes.size()};
    bufRes->AttachIov(&bufIov, 1);
    struct stream_renderer_box bufBox = {.x = 0, .y = 0, .z = 0, .w = 64, .h = 1, .d = 1};
    mFb->closeBuffer(kBufId);
    EXPECT_EQ(-EINVAL, bufRes->TransferRead(0, &bufBox, std::nullopt));
    EXPECT_EQ(-EINVAL, bufRes->TransferWrite(0, &bufBox, std::nullopt));
}

TEST_F(FrameBufferGuestVulkanOnlyTest, VirtioGpuResourceCreateBlobRollsBackBackendResources) {
    const int savedApiLevel = get_gfxstream_guest_android_api_level();
    struct ApiLevelGuard {
        int level;
        ~ApiLevelGuard() { set_gfxstream_guest_android_api_level(level); }
    } apiLevelGuard{savedApiLevel};

    for (bool refCountPipe : {true, false}) {
        if (mFb) {
            FrameBuffer::finalize();
            mFb = nullptr;
        }
        set_gfxstream_guest_android_api_level(refCountPipe ? 34 : 25);
        ASSERT_TRUE(initFrameBuffer(16, 16, /*vulkanNativeSwapchain=*/false, refCountPipe));

        FeatureSet features = {};
        features.ExternalBlob.setEnabled(true);

        // Passing size=0 with blob_id=0 and ExternalBlob enabled forces
        // RingBlob::CreateWithShmem() to fail after Create() allocates the backend
        // ColorBuffer/Buffer, exercising BackendResourceGuard.
        constexpr uint32_t kCbResId = 42001;
        struct stream_renderer_resource_create_args cbArgs = {};
        cbArgs.handle = kCbResId;
        cbArgs.target = 2;  // PIPE_TEXTURE_2D
        cbArgs.format = VIRGL_FORMAT_R8G8B8A8_UNORM;
        cbArgs.bind = VIRGL_BIND_SAMPLER_VIEW;
        cbArgs.width = 4;
        cbArgs.height = 4;
        cbArgs.depth = 1;
        cbArgs.array_size = 1;
        struct stream_renderer_create_blob failingBlobArgs = {};
        failingBlobArgs.blob_mem = STREAM_BLOB_MEM_HOST3D;
        failingBlobArgs.blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE;
        failingBlobArgs.blob_id = 0;
        failingBlobArgs.size = 0;

        EXPECT_FALSE(VirtioGpuResource::Create(features, 4096, /*contextId=*/1, kCbResId, &cbArgs,
                                               &failingBlobArgs, nullptr)
                         .has_value());
        EXPECT_EQ(nullptr, mFb->findColorBuffer(kCbResId));

        // Verify the same rollback path for a 3D BUFFER resource.
        constexpr uint32_t kBufResId = 42002;
        struct stream_renderer_resource_create_args bufArgs = {};
        bufArgs.handle = kBufResId;
        bufArgs.target = 0;  // PIPE_BUFFER
        bufArgs.format = VIRGL_FORMAT_R8_UNORM;
        bufArgs.bind = VIRGL_BIND_LINEAR;
        bufArgs.width = 256;
        bufArgs.height = 1;
        bufArgs.depth = 1;
        bufArgs.array_size = 1;

        EXPECT_FALSE(VirtioGpuResource::Create(features, 4096, /*contextId=*/1, kBufResId, &bufArgs,
                                               &failingBlobArgs, nullptr)
                         .has_value());
        // If rollback failed, re-creating the same handle would fail with duplicate handle.
        EXPECT_TRUE(mFb->createBufferWithResourceHandle(256, kBufResId));
        mFb->closeBuffer(kBufResId);
    }
}

TEST_F(FrameBufferGuestVulkanOnlyTest, GetVulkanInfoMatchesExportedResources) {
    ASSERT_TRUE(initFrameBuffer(16, 16, /*vulkanNativeSwapchain=*/false, /*refCountPipe=*/true));

    EXPECT_FALSE(mFb->getColorBufferVulkanInfo(43999).has_value());
    EXPECT_FALSE(mFb->getBufferVulkanInfo(43999).has_value());

    constexpr uint32_t kCbId = 43003;
    struct stream_renderer_resource_create_args cbArgs = {};
    cbArgs.handle = kCbId;
    cbArgs.target = 2;  // PIPE_TEXTURE_2D
    cbArgs.format = VIRGL_FORMAT_R8G8B8A8_UNORM;
    cbArgs.bind = VIRGL_BIND_SAMPLER_VIEW;
    cbArgs.width = 4;
    cbArgs.height = 4;
    cbArgs.depth = 1;
    cbArgs.array_size = 1;
    auto cbRes = VirtioGpuResource::Create(&cbArgs, nullptr, 0);
    ASSERT_TRUE(cbRes.has_value());

    const auto cbExport = mFb->exportColorBuffer(kCbId);
    struct stream_renderer_vulkan_info vkInfo = {};
    if (!cbExport.has_value()) {
        EXPECT_EQ(-EINVAL, cbRes->GetVulkanInfo(&vkInfo));
    } else if (cbExport->vulkanInfoOpt.has_value()) {
        ASSERT_EQ(0, cbRes->GetVulkanInfo(&vkInfo));
        EXPECT_EQ(cbExport->vulkanInfoOpt->memoryIndex, vkInfo.memory_index);
        EXPECT_EQ(0, std::memcmp(cbExport->vulkanInfoOpt->deviceUUID, vkInfo.device_id.device_uuid,
                                 sizeof(vkInfo.device_id.device_uuid)));
        EXPECT_EQ(0, std::memcmp(cbExport->vulkanInfoOpt->driverUUID, vkInfo.device_id.driver_uuid,
                                 sizeof(vkInfo.device_id.driver_uuid)));
    }
    mFb->destroyColorBuffer(kCbId);

    constexpr uint32_t kBufId = 43004;
    struct stream_renderer_resource_create_args bufArgs = {};
    bufArgs.handle = kBufId;
    bufArgs.target = 0;  // PIPE_BUFFER
    bufArgs.format = VIRGL_FORMAT_R8_UNORM;
    bufArgs.bind = VIRGL_BIND_LINEAR;
    bufArgs.width = 64;
    bufArgs.height = 1;
    bufArgs.depth = 1;
    bufArgs.array_size = 1;
    auto bufRes = VirtioGpuResource::Create(&bufArgs, nullptr, 0);
    ASSERT_TRUE(bufRes.has_value());

    const auto bufExport = mFb->exportBuffer(kBufId);
    if (!bufExport.has_value()) {
        EXPECT_EQ(-EINVAL, bufRes->GetVulkanInfo(&vkInfo));
    } else if (bufExport->vulkanInfoOpt.has_value()) {
        ASSERT_EQ(0, bufRes->GetVulkanInfo(&vkInfo));
        EXPECT_EQ(bufExport->vulkanInfoOpt->memoryIndex, vkInfo.memory_index);
        EXPECT_EQ(0, std::memcmp(bufExport->vulkanInfoOpt->deviceUUID, vkInfo.device_id.device_uuid,
                                 sizeof(vkInfo.device_id.device_uuid)));
        EXPECT_EQ(0, std::memcmp(bufExport->vulkanInfoOpt->driverUUID, vkInfo.device_id.driver_uuid,
                                 sizeof(vkInfo.device_id.driver_uuid)));
    }
    mFb->closeBuffer(kBufId);
}

class CapturingPoisonedIOStream : public IOStream {
  public:
    CapturingPoisonedIOStream() : IOStream(4096) {}

    void* allocBuffer(size_t minSize) override {
        size_t allocSize = std::max(m_bufsize, minSize);
        mWriteBuffer.assign(allocSize, 0xA5);
        return mWriteBuffer.data();
    }

    int commitBuffer(size_t size) override {
        mLastReply.assign(mWriteBuffer.begin(), mWriteBuffer.begin() + size);
        return static_cast<int>(size);
    }

    int writeFully(const void* buf, size_t len) override {
        const auto* p = static_cast<const unsigned char*>(buf);
        mLastReply.assign(p, p + len);
        return 0;
    }

    const unsigned char* readFully(void*, size_t) override { return nullptr; }
    void* getDmaForReading(uint64_t) override { return nullptr; }
    void unlockDma(uint64_t) override {}

    const std::vector<unsigned char>& lastReply() const { return mLastReply; }
    void clearLastReply() { mLastReply.clear(); }

  protected:
    const unsigned char* readRaw(void*, size_t*) override { return nullptr; }
    void onSave(gfxstream::Stream*) override {}
    unsigned char* onLoad(gfxstream::Stream*) override { return nullptr; }

  private:
    std::vector<unsigned char> mWriteBuffer;
    std::vector<unsigned char> mLastReply;
};

TEST_F(FrameBufferTest, Gles2GetInfoLogZeroInitializedAndBufsizeValidated) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;

    // Compile a deliberately invalid shader so glGetShaderInfoLog produces a non-empty log.
    GLuint shader = gl2.glCreateShader_dec(&gl2, GL_VERTEX_SHADER);
    ASSERT_NE(0u, shader);
    const char kBadShader[] = "not valid glsl syntax !!!";
    gl2.glShaderString(&gl2, shader, kBadShader, static_cast<GLsizei>(sizeof(kBadShader)));
    gl2.glCompileShader_dec(&gl2, shader);

    GLuint prog = gl2.glCreateProgram_dec(&gl2);
    ASSERT_NE(0u, prog);
    gl2.glAttachShader_dec(&gl2, prog, shader);
    gl2.glLinkProgram_dec(&gl2, prog);
    (void)gl2.getGLerror();

    // Exact info-leak scenario from b/581433550: size_length=4 puts &tmpBuf[4] at a 4-byte
    // (non-8-byte) alignment with size_infolog=1024 (hitting GenericOutputBuffer's stack array),
    // while var_bufsize=4 writes at most 4 bytes. All trailing bytes must be 0x00.
    {
        ioStream.clearLastReply();
        uint32_t packet[6] = {
            OP_glGetShaderInfoLog,
            24,
            shader,
            4,     // var_bufsize
            4,     // size_length (unaligns infolog offset to +4)
            1024,  // size_infolog
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
        ASSERT_EQ(1028u, ioStream.lastReply().size());
        GLsizei writtenLen = 0;
        std::memcpy(&writtenLen, ioStream.lastReply().data(), sizeof(writtenLen));
        EXPECT_GE(writtenLen, 0);
        EXPECT_LE(writtenLen, 3);
        for (size_t i = 4u + static_cast<size_t>(writtenLen); i < ioStream.lastReply().size();
             ++i) {
            EXPECT_EQ(0u, ioStream.lastReply()[i]) << "Leaked non-zero reply byte at offset " << i;
        }
    }

    // Overflow (bufsize > size_infolog), negative bufsize, and undersized length buffer must be
    // rejected with GL_INVALID_VALUE without calling host GL or overflowing the output buffer.
    {
        ioStream.clearLastReply();
        uint32_t overflowPacket[6] = {
            OP_glGetShaderInfoLog, 24, shader, 4096, 4, 4,
        };
        EXPECT_EQ(sizeof(overflowPacket),
                  gl2.decode(overflowPacket, sizeof(overflowPacket), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        ASSERT_EQ(8u, ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }

        uint32_t negativePacket[6] = {
            OP_glGetShaderInfoLog, 24, shader, static_cast<uint32_t>(-1), 4, 16,
        };
        EXPECT_EQ(sizeof(negativePacket),
                  gl2.decode(negativePacket, sizeof(negativePacket), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t tinyLenPacket[6] = {
            OP_glGetShaderInfoLog, 24, shader, 4, 2, 16,
        };
        EXPECT_EQ(sizeof(tinyLenPacket),
                  gl2.decode(tinyLenPacket, sizeof(tinyLenPacket), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    // Sibling GLES2 query opcodes with var_bufsize > wire output buffer size.
    {
        uint32_t progLogPkt[6] = {OP_glGetProgramInfoLog, 24, prog, 4096, 4, 4};
        EXPECT_EQ(sizeof(progLogPkt),
                  gl2.decode(progLogPkt, sizeof(progLogPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t shaderSrcPkt[6] = {OP_glGetShaderSource, 24, shader, 4096, 4, 4};
        EXPECT_EQ(sizeof(shaderSrcPkt),
                  gl2.decode(shaderSrcPkt, sizeof(shaderSrcPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t activeAttribOverflow[9] = {OP_glGetActiveAttrib, 36, prog, 0, 4096, 4, 4, 4, 4};
        EXPECT_EQ(sizeof(activeAttribOverflow),
                  gl2.decode(activeAttribOverflow, sizeof(activeAttribOverflow), &ioStream,
                             &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        // Legitimate nullAllowed call (size_name == 0) must NOT be rejected by decoder_check.
        uint32_t activeAttribNullName[9] = {OP_glGetActiveAttrib, 36, prog, 0, 64, 0, 0, 0, 0};
        EXPECT_EQ(sizeof(activeAttribNullName),
                  gl2.decode(activeAttribNullName, sizeof(activeAttribNullName), &ioStream,
                             &checksumCalc));
        // Program failed link so GL itself may report GL_INVALID_VALUE for index 0; drain error.
        (void)gl2.getGLerror();

        uint32_t activeUniformOverflow[9] = {OP_glGetActiveUniform, 36, prog, 0, 4096, 4, 4, 4, 4};
        EXPECT_EQ(sizeof(activeUniformOverflow),
                  gl2.decode(activeUniformOverflow, sizeof(activeUniformOverflow), &ioStream,
                             &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t ubNameOverflow[7] = {
            OP_glGetActiveUniformBlockName, 28, prog, 0, 4096, 4, 4,
        };
        EXPECT_EQ(sizeof(ubNameOverflow),
                  gl2.decode(ubNameOverflow, sizeof(ubNameOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t tfVaryingOverflow[9] = {
            OP_glGetTransformFeedbackVarying, 36, prog, 0, 4096, 4, 4, 4, 4,
        };
        EXPECT_EQ(
            sizeof(tfVaryingOverflow),
            gl2.decode(tfVaryingOverflow, sizeof(tfVaryingOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t progBinOverflow[7] = {OP_glGetProgramBinary, 28, prog, 4096, 4, 4, 4};
        EXPECT_EQ(sizeof(progBinOverflow),
                  gl2.decode(progBinOverflow, sizeof(progBinOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t pipeLogOverflow[6] = {OP_glGetProgramPipelineInfoLog, 24, 1, 4096, 4, 4};
        EXPECT_EQ(sizeof(pipeLogOverflow),
                  gl2.decode(pipeLogOverflow, sizeof(pipeLogOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t resNameOverflow[8] = {
            OP_glGetProgramResourceName, 32, prog, GL_UNIFORM, 0, 4096, 4, 4,
        };
        EXPECT_EQ(sizeof(resNameOverflow),
                  gl2.decode(resNameOverflow, sizeof(resNameOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t resIvOverflow[11] = {
            OP_glGetProgramResourceiv, 44, prog, GL_UNIFORM, 0, 1, 4, GL_TYPE, 1024, 4, 4,
        };
        EXPECT_EQ(sizeof(resIvOverflow),
                  gl2.decode(resIvOverflow, sizeof(resIvOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t syncIvOverflow[8] = {
            OP_glGetSyncivAEMU, 32, 0, 0, GL_SYNC_STATUS, 1024, 4, 4,
        };
        EXPECT_EQ(sizeof(syncIvOverflow),
                  gl2.decode(syncIvOverflow, sizeof(syncIvOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t internalFmtOverflow[7] = {
            OP_glGetInternalformativ, 28, GL_RENDERBUFFER, GL_RGBA8, GL_SAMPLES, 1024, 4,
        };
        EXPECT_EQ(
            sizeof(internalFmtOverflow),
            gl2.decode(internalFmtOverflow, sizeof(internalFmtOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t attachedOverflow[6] = {OP_glGetAttachedShaders, 24, prog, 1024, 4, 4};
        EXPECT_EQ(sizeof(attachedOverflow),
                  gl2.decode(attachedOverflow, sizeof(attachedOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t readnOverflow[10] = {
            OP_glReadnPixelsEXT, 40, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 4096, 4,
        };
        EXPECT_EQ(sizeof(readnOverflow),
                  gl2.decode(readnOverflow, sizeof(readnOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t getnFvOverflow[6] = {OP_glGetnUniformfvEXT, 24, prog, 0, 4096, 4};
        EXPECT_EQ(sizeof(getnFvOverflow),
                  gl2.decode(getnFvOverflow, sizeof(getnFvOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t getnIvOverflow[6] = {OP_glGetnUniformivEXT, 24, prog, 0, 4096, 4};
        EXPECT_EQ(sizeof(getnIvOverflow),
                  gl2.decode(getnIvOverflow, sizeof(getnIvOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t compFmtOverflow[4] = {OP_glGetCompressedTextureFormats, 16, 1024, 4};
        EXPECT_EQ(sizeof(compFmtOverflow),
                  gl2.decode(compFmtOverflow, sizeof(compFmtOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t mapBufOverflow[7] = {
            OP_glMapBufferRangeAEMU, 28, GL_ARRAY_BUFFER, 0, 4096, GL_MAP_READ_BIT, 4,
        };
        EXPECT_EQ(sizeof(mapBufOverflow),
                  gl2.decode(mapBufOverflow, sizeof(mapBufOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    gl2.glDeleteProgram_dec(&gl2, prog);
    gl2.glDeleteShader_dec(&gl2, shader);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, Gles1AndGles2UnsupportedRawPointerOpcodesRejectedWithInvalidOperation) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;

    // Part 1: GLES2 unsupported opcodes (including double-pointer and pointer-return opcodes).
    {
        HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
        ASSERT_NE((HandleType)0, ctx);
        HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
        ASSERT_NE((HandleType)0, surface);
        EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

        auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
        (void)gl2.getGLerror();

        // OP_glMultiDrawElementsEXT with bogus 64-bit guest pointer in indices array.
        uint32_t multiDrawPkt[10] = {
            OP_glMultiDrawElementsEXT, 40, GL_TRIANGLES, 4, 3, GL_UNSIGNED_SHORT, 8,
            0xdeadbeefu, 0xdeadbeefu, 1,
        };
        EXPECT_EQ(sizeof(multiDrawPkt),
                  gl2.decode(multiDrawPkt, sizeof(multiDrawPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());

        // OP_glGetVertexAttribPointerv, OP_glGetBufferPointerv, OP_glGetProgramBinaryOES,
        // OP_glGetBufferParameteri64v, OP_glExtGetBufferPointervQCOM, OP_glDrawElements.
        const uint32_t kUnsupportedGles2[][5] = {
            {OP_glGetVertexAttribPointerv, 20, 0, GL_VERTEX_ATTRIB_ARRAY_POINTER, 0},
            {OP_glGetBufferPointerv, 20, GL_ARRAY_BUFFER, GL_BUFFER_MAP_POINTER, 0},
            {OP_glGetBufferParameteri64v, 20, GL_ARRAY_BUFFER, GL_BUFFER_SIZE, 0},
            {OP_glExtGetBufferPointervQCOM, 16, GL_ARRAY_BUFFER, 0, 0},
            {OP_glDrawElements, 20, GL_TRIANGLES, 3, GL_UNSIGNED_SHORT},
        };
        for (const auto& pkt : kUnsupportedGles2) {
            size_t pktLen = pkt[1];
            EXPECT_EQ(pktLen, gl2.decode(const_cast<uint32_t*>(pkt), pktLen, &ioStream,
                                         &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());
            EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
        }

        uint32_t progBinOesPkt[7] = {OP_glGetProgramBinaryOES, 28, 1, 4096, 0, 0, 0};
        EXPECT_EQ(sizeof(progBinOesPkt),
                  gl2.decode(progBinOesPkt, sizeof(progBinOesPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_OPERATION, gl2.getGLerror());

        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx);
        mFb->destroyEmulatedEglWindowSurface(surface);
    }

    // Part 2: GLES1 unsupported opcodes and s_glGetCompressedTextureFormats bounds check.
    {
        // Opcode values from host/gl/gles1_dec/gles1_opcodes.h (avoiding macro collision with
        // gles2_opcodes.h in this translation unit).
        constexpr uint32_t kGles1OpGetError = 1105;
        constexpr uint32_t kGles1OpGetPointerv = 1110;
        constexpr uint32_t kGles1OpGetCompressedTextureFormats = 1184;
        constexpr uint32_t kGles1OpGetBufferPointervOES = 1257;
        constexpr uint32_t kGles1OpMultiDrawElementsEXT = 1285;
        constexpr uint32_t kGles1OpMultiDrawElementsSUN = 1287;
        constexpr uint32_t kGles1OpExtGetBufferPointervQCOM = 1308;

        HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_CM);
        ASSERT_NE((HandleType)0, ctx);
        HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
        ASSERT_NE((HandleType)0, surface);
        EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

        auto& gl1 = mRenderThreadInfo->m_glInfo->m_glDec;
        auto readWireGl1Error = [&]() -> GLenum {
            ioStream.clearLastReply();
            uint32_t getErrPkt[2] = {kGles1OpGetError, 8};
            EXPECT_EQ(sizeof(getErrPkt),
                      gl1.decode(getErrPkt, sizeof(getErrPkt), &ioStream, &checksumCalc));
            EXPECT_EQ(sizeof(GLenum), ioStream.lastReply().size());
            GLenum err = GL_NO_ERROR;
            if (ioStream.lastReply().size() >= sizeof(GLenum)) {
                std::memcpy(&err, ioStream.lastReply().data(), sizeof(GLenum));
            }
            return err;
        };
        (void)readWireGl1Error();

        const uint32_t kUnsupportedGles1[][10] = {
            {kGles1OpMultiDrawElementsEXT, 40, GL_TRIANGLES, 4, 3, GL_UNSIGNED_SHORT, 8,
             0xdeadbeefu, 0xdeadbeefu, 1},
            {kGles1OpMultiDrawElementsSUN, 40, GL_TRIANGLES, 4, 3, GL_UNSIGNED_SHORT, 8,
             0xdeadbeefu, 0xdeadbeefu, 1},
            {kGles1OpGetPointerv, 16, 0x808E, 0, 0, 0, 0, 0, 0, 0},
            {kGles1OpGetBufferPointervOES, 20, GL_ARRAY_BUFFER, 0x88BD, 0, 0, 0, 0, 0, 0},
            {kGles1OpExtGetBufferPointervQCOM, 16, GL_ARRAY_BUFFER, 0, 0, 0, 0, 0, 0, 0},
        };
        for (const auto& pkt : kUnsupportedGles1) {
            size_t pktLen = pkt[1];
            EXPECT_EQ(pktLen, gl1.decode(const_cast<uint32_t*>(pkt), pktLen, &ioStream,
                                         &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_OPERATION, readWireGl1Error());
            EXPECT_EQ((GLenum)GL_NO_ERROR, readWireGl1Error());
        }

        // GLES1 glGetCompressedTextureFormats: count > wire buffer size AND count < nFormats.
        uint32_t gl1CompOverflow[4] = {kGles1OpGetCompressedTextureFormats, 16, 1024, 4};
        EXPECT_EQ(sizeof(gl1CompOverflow),
                  gl1.decode(gl1CompOverflow, sizeof(gl1CompOverflow), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, readWireGl1Error());

        GLint nFormats = 0;
        gl1.glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &nFormats);
        if (nFormats > 1) {
            uint32_t gl1CompTooSmall[4] = {kGles1OpGetCompressedTextureFormats, 16, 1, 4};
            EXPECT_EQ(sizeof(gl1CompTooSmall),
                      gl1.decode(gl1CompTooSmall, sizeof(gl1CompTooSmall), &ioStream,
                                 &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_VALUE, readWireGl1Error());
        }

        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx);
        mFb->destroyEmulatedEglWindowSurface(surface);
    }
}

TEST_F(FrameBufferTest, Gles2PackedVarNamesAndShaderStringBoundsValidated) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;

    GLuint shader = gl2.glCreateShader_dec(&gl2, GL_VERTEX_SHADER);
    GLuint prog = gl2.glCreateProgram_dec(&gl2);
    ASSERT_NE(0u, shader);
    ASSERT_NE(0u, prog);
    (void)gl2.getGLerror();

    // OP_glTransformFeedbackVaryingsAEMU with missing ';' delimiter and no NUL terminator.
    {
        uint32_t noDelimPkt[8] = {
            OP_glTransformFeedbackVaryingsAEMU,
            32,
            prog,
            1,          // count
            4,          // size_packedVaryings
            0x61616161, // "aaaa" (no ';' and no '\0')
            4,          // packedVaryingsLen
            GL_INTERLEAVED_ATTRIBS,
        };
        EXPECT_EQ(sizeof(noDelimPkt),
                  gl2.decode(noDelimPkt, sizeof(noDelimPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        // Insufficient delimiters (count=2, only 1 ';').
        uint32_t shortDelimPkt[8] = {
            OP_glTransformFeedbackVaryingsAEMU,
            32,
            prog,
            2,          // count
            4,          // size_packedVaryings
            0x00613b61, // "a;a\0"
            4,          // packedVaryingsLen
            GL_INTERLEAVED_ATTRIBS,
        };
        EXPECT_EQ(sizeof(shortDelimPkt),
                  gl2.decode(shortDelimPkt, sizeof(shortDelimPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        // packedVaryingsLen > size_packedVaryings.
        uint32_t lenOverflowPkt[8] = {
            OP_glTransformFeedbackVaryingsAEMU,
            32,
            prog,
            1,
            4,
            0x00003b61, // "a;\0\0"
            1024,       // packedVaryingsLen > 4
            GL_INTERLEAVED_ATTRIBS,
        };
        EXPECT_EQ(sizeof(lenOverflowPkt),
                  gl2.decode(lenOverflowPkt, sizeof(lenOverflowPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        // Valid packed varyings "a;b;" must succeed.
        uint32_t validPkt[8] = {
            OP_glTransformFeedbackVaryingsAEMU,
            32,
            prog,
            2,
            4,
            0x3b623b61, // "a;b;"
            4,
            GL_INTERLEAVED_ATTRIBS,
        };
        EXPECT_EQ(sizeof(validPkt),
                  gl2.decode(validPkt, sizeof(validPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // OP_glGetUniformIndicesAEMU with missing ';' delimiter and overflowed uniformCount.
    {
        uint32_t noDelimPkt[8] = {
            OP_glGetUniformIndicesAEMU,
            32,
            prog,
            1,
            4,
            0x62626262, // "bbbb" (no ';')
            4,          // packedLen
            4,          // size_uniformIndices
        };
        EXPECT_EQ(sizeof(noDelimPkt),
                  gl2.decode(noDelimPkt, sizeof(noDelimPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t outOverflowPkt[8] = {
            OP_glGetUniformIndicesAEMU,
            32,
            prog,
            100,        // uniformCount * 4 > size_uniformIndices
            4,
            0x00003b61,
            4,
            4,
        };
        EXPECT_EQ(sizeof(outOverflowPkt),
                  gl2.decode(outOverflowPkt, sizeof(outOverflowPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    // OP_glShaderString with non-NUL-terminated string (must not OOB-read) and len > size_string.
    {
        uint32_t nonNulShaderPkt[6] = {
            OP_glShaderString,
            24,
            shader,
            4,
            0x20202020, // "    " (no NUL terminator)
            4,          // var_len
        };
        EXPECT_EQ(sizeof(nonNulShaderPkt),
                  gl2.decode(nonNulShaderPkt, sizeof(nonNulShaderPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        uint32_t lenOverflowShaderPkt[6] = {
            OP_glShaderString, 24, shader, 4, 0x00202020, 4096,
        };
        EXPECT_EQ(sizeof(lenOverflowShaderPkt),
                  gl2.decode(lenOverflowShaderPkt, sizeof(lenOverflowShaderPkt), &ioStream,
                             &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    // OP_glCreateShaderProgramvAEMU with non-NUL-terminated string and len > size_packedStrings.
    {
        uint32_t nonNulCreatePkt[7] = {
            OP_glCreateShaderProgramvAEMU,
            28,
            GL_VERTEX_SHADER,
            1,
            4,
            0x20202020, // "    " (no NUL)
            4,
        };
        EXPECT_EQ(sizeof(nonNulCreatePkt),
                  gl2.decode(nonNulCreatePkt, sizeof(nonNulCreatePkt), &ioStream, &checksumCalc));
        (void)gl2.getGLerror();

        uint32_t lenOverflowCreatePkt[7] = {
            OP_glCreateShaderProgramvAEMU, 28, GL_VERTEX_SHADER, 1, 4, 0x00202020, 4096,
        };
        EXPECT_EQ(sizeof(lenOverflowCreatePkt),
                  gl2.decode(lenOverflowCreatePkt, sizeof(lenOverflowCreatePkt), &ioStream,
                             &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    // OP_glGetUniformLocation with non-NUL-terminated name must be rejected without OOB strlen.
    {
        uint32_t nonNulNamePkt[5] = {
            OP_glGetUniformLocation, 20, prog, 4, 0x78787878, // "xxxx" (no NUL)
        };
        EXPECT_EQ(sizeof(nonNulNamePkt),
                  gl2.decode(nonNulNamePkt, sizeof(nonNulNamePkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    }

    // OP_glMapBufferRangeDMA / OP_glUnmapBufferDMA with unmapped paddr must not NULL-deref.
    {
        GLuint vbo = 0;
        gl2.glGenBuffers_dec(&gl2, 1, &vbo);
        ASSERT_NE(0u, vbo);
        gl2.glBindBuffer(GL_ARRAY_BUFFER, vbo);
        uint8_t initData[16] = {};
        gl2.glBufferData(GL_ARRAY_BUFFER, sizeof(initData), initData, GL_DYNAMIC_DRAW);
        (void)gl2.getGLerror();

        uint32_t mapDmaPkt[8] = {
            OP_glMapBufferRangeDMA, 32, GL_ARRAY_BUFFER, 0, 16, GL_MAP_READ_BIT, 0x1000, 0,
        };
        EXPECT_EQ(sizeof(mapDmaPkt),
                  gl2.decode(mapDmaPkt, sizeof(mapDmaPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        uint32_t unmapDmaPkt[9] = {
            OP_glUnmapBufferDMA, 36, GL_ARRAY_BUFFER, 0, 16, GL_MAP_WRITE_BIT, 0x1000, 0, 1,
        };
        EXPECT_EQ(sizeof(unmapDmaPkt),
                  gl2.decode(unmapDmaPkt, sizeof(unmapDmaPkt), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        gl2.glBindBuffer(GL_ARRAY_BUFFER, 0);
        gl2.glDeleteBuffers_dec(&gl2, 1, &vbo);
    }

    gl2.glDeleteProgram_dec(&gl2, prog);
    gl2.glDeleteShader_dec(&gl2, shader);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, DecodersRejectTruncatedPacketsAndInvalidRenderControlBufsize) {
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rc = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rc);

    // packetLen < 8 must return 0 immediately (no infinite loop on packetLen == 0).
    {
        uint32_t zeroLenRc[2] = {OP_rcGetRendererVersion, 0};
        EXPECT_EQ(0u, rc.decode(zeroLenRc, sizeof(zeroLenRc), &ioStream, &checksumCalc));

        uint32_t shortLenRc[2] = {OP_rcGetRendererVersion, 4};
        EXPECT_EQ(0u, rc.decode(shortLenRc, sizeof(shortLenRc), &ioStream, &checksumCalc));
    }

    if (mFb->hasEmulationGl()) {
        HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
        ASSERT_NE((HandleType)0, ctx);
        HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
        ASSERT_NE((HandleType)0, surface);
        EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

        auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
        (void)gl2.getGLerror();

        uint32_t zeroLenGl2[2] = {OP_glGetError, 0};
        EXPECT_EQ(0u, gl2.decode(zeroLenGl2, sizeof(zeroLenGl2), &ioStream, &checksumCalc));

        // Truncated packet: declares size_data=1024 inside a 24-byte packet.
        uint32_t truncatedBufData[6] = {OP_glBufferData, 24, GL_ARRAY_BUFFER, 1024, 1024, 0};
        EXPECT_EQ(sizeof(truncatedBufData),
                  gl2.decode(truncatedBufData, sizeof(truncatedBufData), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx);
        mFb->destroyEmulatedEglWindowSurface(surface);
    }

    // OP_rcQueryEGLString: valid length query (bufferSize=0, size_buffer=0) returns negative size.
    {
        ioStream.clearLastReply();
        uint32_t validQuery[5] = {OP_rcQueryEGLString, 20, EGL_EXTENSIONS, 0, 0};
        EXPECT_EQ(sizeof(validQuery),
                  rc.decode(validQuery, sizeof(validQuery), &ioStream, &checksumCalc));
        ASSERT_EQ(sizeof(EGLint), ioStream.lastReply().size());
        EGLint ret = 0;
        std::memcpy(&ret, ioStream.lastReply().data(), sizeof(ret));
        EXPECT_LT(ret, 0);
    }

    // OP_rcQueryEGLString: var_bufferSize > size_buffer and negative bufferSize must be rejected
    // without overflowing the small output buffer, returning 0 and zeroed buffer.
    {
        ioStream.clearLastReply();
        uint32_t overflowQuery[5] = {OP_rcQueryEGLString, 20, EGL_EXTENSIONS, 4, 4096};
        EXPECT_EQ(sizeof(overflowQuery),
                  rc.decode(overflowQuery, sizeof(overflowQuery), &ioStream, &checksumCalc));
        ASSERT_EQ(4u + sizeof(EGLint), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }

        ioStream.clearLastReply();
        uint32_t negativeQuery[5] = {
            OP_rcQueryEGLString, 20, EGL_EXTENSIONS, 16, static_cast<uint32_t>(-1),
        };
        EXPECT_EQ(sizeof(negativeQuery),
                  rc.decode(negativeQuery, sizeof(negativeQuery), &ioStream, &checksumCalc));
        ASSERT_EQ(16u + sizeof(EGLint), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }
    }

    // OP_rcGetGLString, OP_rcGetHostExtensionsString, OP_rcGetConfigs, OP_rcChooseConfig overflows.
    {
        ioStream.clearLastReply();
        uint32_t glStrOverflow[5] = {OP_rcGetGLString, 20, GL_EXTENSIONS, 4, 4096};
        EXPECT_EQ(sizeof(glStrOverflow),
                  rc.decode(glStrOverflow, sizeof(glStrOverflow), &ioStream, &checksumCalc));
        ASSERT_EQ(4u + sizeof(EGLint), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }

        ioStream.clearLastReply();
        uint32_t hostExtOverflow[4] = {OP_rcGetHostExtensionsString, 16, 4096, 4};
        EXPECT_EQ(sizeof(hostExtOverflow),
                  rc.decode(hostExtOverflow, sizeof(hostExtOverflow), &ioStream, &checksumCalc));
        ASSERT_EQ(4u + sizeof(int), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }

        ioStream.clearLastReply();
        uint32_t configsOverflow[4] = {OP_rcGetConfigs, 16, 4096, 4};
        EXPECT_EQ(sizeof(configsOverflow),
                  rc.decode(configsOverflow, sizeof(configsOverflow), &ioStream, &checksumCalc));
        ASSERT_EQ(4u + sizeof(EGLint), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }

        ioStream.clearLastReply();
        uint32_t chooseOverflow[7] = {
            OP_rcChooseConfig, 28, 4, EGL_NONE, 4, 4, 1024,
        };
        EXPECT_EQ(sizeof(chooseOverflow),
                  rc.decode(chooseOverflow, sizeof(chooseOverflow), &ioStream, &checksumCalc));
        ASSERT_EQ(4u + sizeof(EGLint), ioStream.lastReply().size());
        for (unsigned char b : ioStream.lastReply()) {
            EXPECT_EQ(0u, b);
        }
    }
}


// A GLESv2Decoder with no host GL library behind it; tests stub the entry points they need.
class StubGles2Decoder : public gl::GLESv2Decoder {
  public:
    StubGles2Decoder() {
        initGL([](const char*, void*) -> void* { return nullptr; }, nullptr);
        glGetError = []() -> GLenum { return GL_NO_ERROR; };
    }
};

TEST(DecoderHardeningReproTest, BufferSubDataNullWithPositiveSizeRejected) {
    StubGles2Decoder gl2;
    static bool s_called = false;
    s_called = false;
    gl2.glBufferSubData = [](GLenum, GLintptr, GLsizeiptr, const GLvoid*) { s_called = true; };
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;

    uint32_t nullSubDataPkt[6] = {
        OP_glBufferSubData, 24, GL_ARRAY_BUFFER, 0, 16, 0,
    };
    EXPECT_EQ(sizeof(nullSubDataPkt),
              gl2.decode(nullSubDataPkt, sizeof(nullSubDataPkt), &ioStream, &checksumCalc));
    EXPECT_FALSE(s_called);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

    // Compressed sub-image uploads with no data but a positive imageSize are rejected too.
    static bool s_compressedCalled = false;
    s_compressedCalled = false;
    gl2.glCompressedTexSubImage2D = [](GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum,
                                       GLsizei, const GLvoid*) { s_compressedCalled = true; };
    // var_imageSize=8 followed by an empty data buffer (size_data=0).
    WirePacket compressedSub(OP_glCompressedTexSubImage2D);
    compressedSub.Put32(GL_TEXTURE_2D).Put32(0).Put32(0).Put32(0).Put32(4).Put32(4)
            .Put32(GL_ETC1_RGB8_OES).Put32(8).PutBuffer(nullptr, 0);
    EXPECT_EQ(compressedSub.size(),
              gl2.decode(compressedSub.data(), compressedSub.size(), &ioStream, &checksumCalc));
    EXPECT_FALSE(s_compressedCalled);
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());

    // A matching data buffer is still forwarded.
    uint32_t validSubDataPkt[10] = {
        OP_glBufferSubData, 40, GL_ARRAY_BUFFER, 0, 16, 16, 1, 2, 3, 4,
    };
    EXPECT_EQ(sizeof(validSubDataPkt),
              gl2.decode(validSubDataPkt, sizeof(validSubDataPkt), &ioStream, &checksumCalc));
    EXPECT_TRUE(s_called);
    EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
}

TEST(DecoderHardeningReproTest, TransformFeedbackVaryingsHugeCountRejectsWithoutOom) {
    StubGles2Decoder gl2;
    static bool s_called = false;
    s_called = false;
    gl2.glTransformFeedbackVaryings = [](GLuint, GLsizei, const char**, GLenum) {
        s_called = true;
    };
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;

    uint32_t hugeCountPkt[8] = {
        OP_glTransformFeedbackVaryingsAEMU,
        32,
        1,
        static_cast<uint32_t>(INT32_MAX),
        4,
        0x3b623b61,  // "a;b;"
        4,
        GL_INTERLEAVED_ATTRIBS,
    };
    EXPECT_EQ(sizeof(hugeCountPkt),
              gl2.decode(hugeCountPkt, sizeof(hugeCountPkt), &ioStream, &checksumCalc));
    EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
    EXPECT_FALSE(s_called);
}

TEST(DecoderHardeningReproTest, DrawIndirectDataRejectsShortCommandStructs) {
    StubGles2Decoder gl2;
    static int s_arraysCalls = 0;
    static int s_elementsCalls = 0;
    s_arraysCalls = 0;
    s_elementsCalls = 0;
    gl2.glDrawArraysIndirect = [](GLenum, const void*) { ++s_arraysCalls; };
    gl2.glDrawElementsIndirect = [](GLenum, GLenum, const void*) { ++s_elementsCalls; };
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    const uint32_t cmd[5] = {3, 1, 0, 0, 0};

    // DrawArraysIndirectCommand is 16 bytes and DrawElementsIndirectCommand is 20 bytes.
    for (uint32_t len : {0u, 4u, 12u}) {
        WirePacket arrays(OP_glDrawArraysIndirectDataAEMU);
        arrays.Put32(GL_TRIANGLES).PutBuffer(cmd, len).Put32(len);
        EXPECT_EQ(arrays.size(),
                  gl2.decode(arrays.data(), arrays.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror()) << "datalen " << len;
    }
    for (uint32_t len : {0u, 16u}) {
        WirePacket elements(OP_glDrawElementsIndirectDataAEMU);
        elements.Put32(GL_TRIANGLES).Put32(GL_UNSIGNED_SHORT).PutBuffer(cmd, len).Put32(len);
        EXPECT_EQ(elements.size(),
                  gl2.decode(elements.data(), elements.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror()) << "datalen " << len;
    }
    EXPECT_EQ(0, s_arraysCalls);
    EXPECT_EQ(0, s_elementsCalls);
}

// When the guest enables protocol checksums, rejecting an unsupported opcode must still consume
// its checksum; otherwise the next packet fails validation and aborts the host.
TEST(DecoderHardeningReproTest, UnsupportedOpcodeKeepsChecksumCountersInSync) {
    StubGles2Decoder gl2;
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator hostCalc;
    ASSERT_TRUE(hostCalc.setVersion(1));
    ChecksumCalculator guestCalc;
    ASSERT_TRUE(guestCalc.setVersion(1));
    const size_t checksumSize = hostCalc.checksumByteSize();
    ASSERT_EQ(8u, checksumSize);

    auto seal = [&](WirePacket& pkt) {
        const uint32_t zero[2] = {0, 0};
        pkt.PutBytes(zero, checksumSize);
        guestCalc.addBuffer(pkt.data(), pkt.size() - checksumSize);
        ASSERT_TRUE(guestCalc.writeChecksum(pkt.data() + pkt.size() - checksumSize,
                                            checksumSize));
    };
    WirePacket unsupported(OP_glGetBufferPointerv);
    unsupported.Put32(GL_ARRAY_BUFFER).Put32(GL_BUFFER_MAP_POINTER).Put32(0);
    seal(unsupported);
    WirePacket getError(OP_glGetError);
    seal(getError);

    std::vector<uint8_t> stream(unsupported.data(), unsupported.data() + unsupported.size());
    stream.insert(stream.end(), getError.data(), getError.data() + getError.size());
    EXPECT_EQ(stream.size(), gl2.decode(stream.data(), stream.size(), &ioStream, &hostCalc));

    ASSERT_EQ(sizeof(GLenum) + checksumSize, ioStream.lastReply().size());
    GLenum err = GL_NO_ERROR;
    std::memcpy(&err, ioStream.lastReply().data(), sizeof(err));
    EXPECT_EQ((GLenum)GL_INVALID_OPERATION, err);
}

TEST(DecoderHardeningReproTest, UnmapAndFlushMappedBufferAemuValidateLengths) {
    StubGles2Decoder gl2;
    static std::vector<uint8_t> s_gpuBuffer;
    static int s_mapCalls = 0;
    static int s_flushCalls = 0;
    s_gpuBuffer.assign(16, 0);
    s_mapCalls = 0;
    s_flushCalls = 0;
    gl2.glMapBufferRange = [](GLenum, GLintptr, GLsizeiptr length, GLbitfield) -> void* {
        ++s_mapCalls;
        return length <= static_cast<GLsizeiptr>(s_gpuBuffer.size()) ? s_gpuBuffer.data()
                                                                      : nullptr;
    };
    gl2.glUnmapBuffer = [](GLenum) -> GLboolean { return GL_TRUE; };
    gl2.glFlushMappedBufferRange = [](GLenum, GLintptr, GLsizeiptr) { ++s_flushCalls; };
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    const uint8_t guestData[4] = {0x11, 0x22, 0x33, 0x44};

    auto unmapPacket = [&](uint32_t opcode, uint32_t length, size_t guestBytes,
                           uint32_t sizeOutRes) {
        WirePacket pkt(opcode);
        pkt.Put32(GL_ARRAY_BUFFER).Put32(0).Put32(length).Put32(GL_MAP_WRITE_BIT)
                .PutBuffer(guestData, guestBytes);
        if (opcode == OP_glUnmapBufferAsyncAEMU) {
            // The async variant carries out_res as an input buffer and sends no reply.
            const uint8_t outRes[1] = {0};
            pkt.PutBuffer(outRes, sizeOutRes);
        } else {
            pkt.Put32(sizeOutRes);
        }
        return pkt;
    };
    auto flushPacket = [&](uint32_t opcode, uint32_t length, size_t guestBytes) {
        WirePacket pkt(opcode);
        pkt.Put32(GL_ARRAY_BUFFER).Put32(0).Put32(length).Put32(GL_MAP_WRITE_BIT)
                .PutBuffer(guestData, guestBytes);
        return pkt;
    };

    for (uint32_t opcode : {OP_glUnmapBufferAEMU, OP_glUnmapBufferAsyncAEMU}) {
        SCOPED_TRACE(opcode);
        // length larger than the guest buffer, negative length, and a missing out_res.
        for (auto pkt : {unmapPacket(opcode, 16, 4, 1),
                         unmapPacket(opcode, static_cast<uint32_t>(-1), 4, 1),
                         unmapPacket(opcode, 4, 4, 0)}) {
            ioStream.clearLastReply();
            EXPECT_EQ(pkt.size(), gl2.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
            for (unsigned char b : ioStream.lastReply()) {
                EXPECT_EQ(0u, b) << "rejected unmap must reply GL_FALSE";
            }
        }
        EXPECT_EQ(0, s_mapCalls);

        // A well-formed unmap copies the guest bytes and reports GL_TRUE.
        s_gpuBuffer.assign(16, 0);
        ioStream.clearLastReply();
        auto ok = unmapPacket(opcode, 4, 4, 1);
        EXPECT_EQ(ok.size(), gl2.decode(ok.data(), ok.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
        EXPECT_EQ(1, s_mapCalls);
        EXPECT_EQ(0, std::memcmp(s_gpuBuffer.data(), guestData, sizeof(guestData)));
        if (opcode == OP_glUnmapBufferAEMU) {
            ASSERT_EQ(1u, ioStream.lastReply().size());
            EXPECT_EQ(GL_TRUE, ioStream.lastReply()[0]);
        }
        s_mapCalls = 0;
    }

    for (uint32_t opcode : {OP_glFlushMappedBufferRangeAEMU, OP_glFlushMappedBufferRangeAEMU2}) {
        SCOPED_TRACE(opcode);
        for (auto pkt : {flushPacket(opcode, 16, 4),
                         flushPacket(opcode, static_cast<uint32_t>(-1), 4)}) {
            EXPECT_EQ(pkt.size(), gl2.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        }
        EXPECT_EQ(0, s_mapCalls);
        EXPECT_EQ(0, s_flushCalls);

        s_gpuBuffer.assign(16, 0);
        auto ok = flushPacket(opcode, 4, 4);
        EXPECT_EQ(ok.size(), gl2.decode(ok.data(), ok.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
        EXPECT_EQ(1, s_mapCalls);
        EXPECT_EQ(1, s_flushCalls);
        EXPECT_EQ(0, std::memcmp(s_gpuBuffer.data(), guestData, sizeof(guestData)));
        s_mapCalls = 0;
        s_flushCalls = 0;
    }
}

TEST(DecoderHardeningReproTest, LocationAndIndexQueriesReturnErrorSentinelsOnInvalidName) {
    StubGles2Decoder gl2;
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    const char kNoNul[4] = {'x', 'x', 'x', 'x'};

    struct LocationQuery {
        uint32_t opcode;
        bool hasInterface;
    };
    for (const LocationQuery& q : {LocationQuery{OP_glGetAttribLocation, false},
                                   LocationQuery{OP_glGetUniformLocation, false},
                                   LocationQuery{OP_glGetFragDataLocation, false},
                                   LocationQuery{OP_glGetProgramResourceLocation, true}}) {
        SCOPED_TRACE(q.opcode);
        WirePacket pkt(q.opcode);
        pkt.Put32(1);
        if (q.hasInterface) pkt.Put32(GL_UNIFORM);
        pkt.PutBuffer(kNoNul, sizeof(kNoNul));
        ioStream.clearLastReply();
        EXPECT_EQ(pkt.size(), gl2.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        ASSERT_EQ(sizeof(GLint), ioStream.lastReply().size());
        GLint location = 0;
        std::memcpy(&location, ioStream.lastReply().data(), sizeof(location));
        EXPECT_EQ(-1, location);
    }

    for (const LocationQuery& q : {LocationQuery{OP_glGetUniformBlockIndex, false},
                                   LocationQuery{OP_glGetProgramResourceIndex, true}}) {
        SCOPED_TRACE(q.opcode);
        WirePacket pkt(q.opcode);
        pkt.Put32(1);
        if (q.hasInterface) pkt.Put32(GL_UNIFORM);
        pkt.PutBuffer(kNoNul, sizeof(kNoNul));
        ioStream.clearLastReply();
        EXPECT_EQ(pkt.size(), gl2.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        ASSERT_EQ(sizeof(GLuint), ioStream.lastReply().size());
        GLuint index = 0;
        std::memcpy(&index, ioStream.lastReply().data(), sizeof(index));
        EXPECT_EQ(0xFFFFFFFFu, index);  // GL_INVALID_INDEX
    }
}

TEST_F(FrameBufferTest, RcChooseConfigRejectsMalformedAttribLists) {
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rc = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rc);

    auto choose = [&](const std::vector<EGLint>& attribs, uint32_t sizeAttribsBytes,
                      uint32_t attribsSizeBytes, uint32_t configsSize) {
        WirePacket pkt(OP_rcChooseConfig);
        pkt.PutBuffer(attribs.data(), sizeAttribsBytes)
                .Put32(attribsSizeBytes)
                .Put32(configsSize * sizeof(uint32_t))
                .Put32(configsSize);
        ioStream.clearLastReply();
        EXPECT_EQ(pkt.size(), rc.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
        EGLint ret = -1;
        EXPECT_EQ(configsSize * sizeof(uint32_t) + sizeof(EGLint), ioStream.lastReply().size());
        if (ioStream.lastReply().size() >= sizeof(EGLint)) {
            std::memcpy(&ret, ioStream.lastReply().data() + configsSize * sizeof(uint32_t),
                        sizeof(ret));
        }
        return ret;
    };

    // Not EGL_NONE-terminated within attribs_size.
    EXPECT_EQ(0, choose({EGL_RED_SIZE, 8}, 8, 8, 1));
    // EGL_NONE only in a value position.
    EXPECT_EQ(0, choose({EGL_RED_SIZE, EGL_NONE}, 8, 8, 1));
    // Trailing key without a value.
    EXPECT_EQ(0, choose({EGL_RED_SIZE, 8, EGL_GREEN_SIZE}, 12, 12, 1));
    // attribs_size not a multiple of sizeof(EGLint).
    EXPECT_EQ(0, choose({EGL_NONE, 0}, 8, 6, 1));
    // EGL_NONE is past attribs_size even though it is in the wire buffer.
    EXPECT_EQ(0, choose({EGL_RED_SIZE, 8, EGL_NONE}, 12, 8, 1));

    // A terminated list and an empty list are both accepted.
    EXPECT_GT(choose({EGL_RED_SIZE, 8, EGL_NONE}, 12, 12, 1), 0);
    EXPECT_GT(choose({}, 0, 0, 1), 0);
}

TEST_F(FrameBufferTest, RcSetProcessMetadataBoundsKeyAndValue) {
    CapturingPoisonedIOStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rc = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rc);
    static const char kKey[] = "process_name";

    auto setMetadata = [&](const void* key, size_t keyBytes, const void* value,
                           size_t valueBytes, uint32_t valueSize) {
        WirePacket pkt(OP_rcSetProcessMetadata);
        pkt.PutBuffer(key, keyBytes).PutBuffer(value, valueBytes).Put32(valueSize);
        EXPECT_EQ(pkt.size(), rc.decode(pkt.data(), pkt.size(), &ioStream, &checksumCalc));
    };

    // A value without a NUL terminator is bounded by valueSize.
    const char kNoNul[4] = {'a', 'b', 'c', 'd'};
    setMetadata(kKey, sizeof(kKey), kNoNul, sizeof(kNoNul), sizeof(kNoNul));
    ASSERT_TRUE(mRenderThreadInfo->m_processName.has_value());
    EXPECT_EQ("abcd", *mRenderThreadInfo->m_processName);

    // An embedded NUL ends the name.
    const char kEmbeddedNul[4] = {'x', 'y', '\0', 'z'};
    setMetadata(kKey, sizeof(kKey), kEmbeddedNul, sizeof(kEmbeddedNul), sizeof(kEmbeddedNul));
    EXPECT_EQ("xy", *mRenderThreadInfo->m_processName);

    // Rejected by the decoder: key without NUL terminator, empty key, valueSize larger than the
    // value buffer. None of them may change the name.
    setMetadata(kKey, sizeof(kKey) - 1, kNoNul, sizeof(kNoNul), sizeof(kNoNul));
    EXPECT_EQ("xy", *mRenderThreadInfo->m_processName);
    setMetadata(kKey, 0, kNoNul, sizeof(kNoNul), sizeof(kNoNul));
    EXPECT_EQ("xy", *mRenderThreadInfo->m_processName);
    setMetadata(kKey, sizeof(kKey), kNoNul, sizeof(kNoNul), 4096);
    EXPECT_EQ("xy", *mRenderThreadInfo->m_processName);
}

// Reproduces b/593774949 (Media3 DefaultShaderProgramPixelTest / PresentationPixelTest):
// A texture allocated with glTexImage2D(..., nullptr) in a new EGL context and partially rendered
// via an FBO without glClear() must not expose stale pixel data left behind in recycled backing
// memory from a previously destroyed EGL context.
TEST_F(FrameBufferTest, UninitializedTextureZeroInitializedAcrossContexts) {
    auto gl = LazyLoadedGLESv2Dispatch::get();
    constexpr GLsizei kWidth = 256;
    constexpr GLsizei kHeight = 256;

    static constexpr char kVertShader[] = R"(
        attribute vec2 aPos;
        void main() {
            gl_Position = vec4(aPos, 0.0, 1.0);
        }
    )";
    static constexpr char kRedFragShader[] = R"(
        precision mediump float;
        void main() {
            gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0);
        }
    )";
    static constexpr char kFragShader[] = R"(
        precision mediump float;
        void main() {
            gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0);
        }
    )";
    static constexpr GLfloat kFullQuad[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f,
    };
    // Quad covering only the right half of the FBO (NDC x in [0, 1], y in [-1, 1]).
    static constexpr GLfloat kRightHalfQuad[] = {
        0.0f, -1.0f,
        1.0f, -1.0f,
        0.0f,  1.0f,
        1.0f,  1.0f,
    };

    // Keep a normal GL_TEXTURE_2D alive in another context (as Android apps/SystemUI always do)
    // so ANGLE's Vulkan VMA pool retains its VkDeviceMemory block rather than unmapping it back
    // to the OS kernel when Context 1's texture is freed.
    HandleType pinnedCtx = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    HandleType pinnedSurf = mFb->createEmulatedEglWindowSurface(0, kWidth, kHeight);
    ASSERT_NE(0u, pinnedCtx);
    ASSERT_NE(0u, pinnedSurf);
    ASSERT_TRUE(mFb->bindContext(pinnedCtx, pinnedSurf, pinnedSurf));
    GLuint pinnedTex = 0;
    gl->glGenTextures(1, &pinnedTex);
    gl->glBindTexture(GL_TEXTURE_2D, pinnedTex);
    gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kWidth, kHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
    GLuint pinnedFbo = 0;
    gl->glGenFramebuffers(1, &pinnedFbo);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, pinnedFbo);
    gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pinnedTex, 0);
    gl->glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    gl->glClear(GL_COLOR_BUFFER_BIT);
    uint8_t pinnedPixel[4] = {};
    gl->glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pinnedPixel);
    ASSERT_EQ(255, pinnedPixel[2]);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));

    // Context 1: allocate textures, attach to an FBO, render solid red into them and read back
    // (forcing ANGLE to materialize and write the VkImage memory), then destroy the context so
    // their underlying allocations return to ANGLE's VMA suballocator pool.
    {
        HandleType ctx1 = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
        HandleType surf1 = mFb->createEmulatedEglWindowSurface(0, kWidth, kHeight);
        ASSERT_NE(0u, ctx1);
        ASSERT_NE(0u, surf1);
        ASSERT_TRUE(mFb->bindContext(ctx1, surf1, surf1));

        GLint redProg = compileAndLinkShaderProgram(kVertShader, kRedFragShader);
        ASSERT_GT(redProg, 0);
        GLint redPosLoc = gl->glGetAttribLocation(redProg, "aPos");
        ASSERT_GE(redPosLoc, 0);
        GLuint vbo1 = 0;
        gl->glGenBuffers(1, &vbo1);
        gl->glBindBuffer(GL_ARRAY_BUFFER, vbo1);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(kFullQuad), kFullQuad, GL_STATIC_DRAW);

        for (int i = 0; i < 4; ++i) {
            GLuint tex1 = 0;
            gl->glGenTextures(1, &tex1);
            gl->glBindTexture(GL_TEXTURE_2D, tex1);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kWidth, kHeight, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, nullptr);

            GLuint fbo1 = 0;
            gl->glGenFramebuffers(1, &fbo1);
            gl->glBindFramebuffer(GL_FRAMEBUFFER, fbo1);
            gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex1,
                                       0);
            ASSERT_EQ(GL_FRAMEBUFFER_COMPLETE, gl->glCheckFramebufferStatus(GL_FRAMEBUFFER));

            gl->glUseProgram(redProg);
            gl->glViewport(0, 0, kWidth, kHeight);
            gl->glEnableVertexAttribArray(redPosLoc);
            gl->glVertexAttribPointer(redPosLoc, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            gl->glFinish();

            uint8_t checkRed[4] = {};
            gl->glReadPixels(kWidth / 4, kHeight / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, checkRed);
            ASSERT_EQ(255, checkRed[0]);

            gl->glDisableVertexAttribArray(redPosLoc);
            gl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
            gl->glDeleteFramebuffers(1, &fbo1);
            gl->glDeleteTextures(1, &tex1);
            gl->glFinish();
        }
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        gl->glDeleteBuffers(1, &vbo1);
        gl->glUseProgram(0);
        gl->glDeleteProgram(redProg);
        ASSERT_EQ(GL_NO_ERROR, gl->glGetError());

        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx1);
        mFb->destroyEmulatedEglWindowSurface(surf1);
    }

    // Context 2: create a fresh uninitialized texture of the same size, attach it to an FBO, and
    // draw only into the right half WITHOUT calling glClear(). The undrawn left half must be
    // zero-initialized rather than containing stale red pixels from Context 1.
    {
        HandleType ctx2 = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
        HandleType surf2 = mFb->createEmulatedEglWindowSurface(0, kWidth, kHeight);
        ASSERT_NE(0u, ctx2);
        ASSERT_NE(0u, surf2);
        ASSERT_TRUE(mFb->bindContext(ctx2, surf2, surf2));

        GLint prog = compileAndLinkShaderProgram(kVertShader, kFragShader);
        ASSERT_GT(prog, 0);
        GLint posLoc = gl->glGetAttribLocation(prog, "aPos");
        ASSERT_GE(posLoc, 0);

        GLuint vbo = 0;
        gl->glGenBuffers(1, &vbo);
        gl->glBindBuffer(GL_ARRAY_BUFFER, vbo);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(kRightHalfQuad), kRightHalfQuad, GL_STATIC_DRAW);

        for (int iter = 0; iter < 4; ++iter) {
            GLuint tex2 = 0;
            gl->glGenTextures(1, &tex2);
            gl->glBindTexture(GL_TEXTURE_2D, tex2);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kWidth, kHeight, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, nullptr);

            GLuint fbo2 = 0;
            gl->glGenFramebuffers(1, &fbo2);
            gl->glBindFramebuffer(GL_FRAMEBUFFER, fbo2);
            gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex2,
                                       0);
            ASSERT_EQ(GL_FRAMEBUFFER_COMPLETE, gl->glCheckFramebufferStatus(GL_FRAMEBUFFER));

            gl->glUseProgram(prog);
            gl->glViewport(0, 0, kWidth, kHeight);
            gl->glEnableVertexAttribArray(posLoc);
            gl->glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            gl->glFinish();
            ASSERT_EQ(GL_NO_ERROR, gl->glGetError());

            uint8_t leftPixel[4] = {0xAA, 0xAA, 0xAA, 0xAA};
            gl->glReadPixels(kWidth / 4, kHeight / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, leftPixel);
            EXPECT_EQ(0, leftPixel[0])
                << "iter " << iter << ": Undrawn left half leaked stale pixel from Context 1";
            EXPECT_EQ(0, leftPixel[1]) << "iter " << iter;
            EXPECT_EQ(0, leftPixel[2]) << "iter " << iter;
            EXPECT_EQ(0, leftPixel[3]) << "iter " << iter;

            uint8_t rightPixel[4] = {0, 0, 0, 0};
            gl->glReadPixels(3 * kWidth / 4, kHeight / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                             rightPixel);
            EXPECT_EQ(0, rightPixel[0]) << "iter " << iter;
            EXPECT_EQ(255, rightPixel[1]) << "iter " << iter;
            EXPECT_EQ(0, rightPixel[2]) << "iter " << iter;
            EXPECT_EQ(255, rightPixel[3]) << "iter " << iter;

            gl->glDisableVertexAttribArray(posLoc);
            gl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
            gl->glDeleteFramebuffers(1, &fbo2);
            gl->glDeleteTextures(1, &tex2);
            gl->glFinish();
        }

        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        gl->glDeleteBuffers(1, &vbo);
        gl->glUseProgram(0);
        gl->glDeleteProgram(prog);

        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx2);
        mFb->destroyEmulatedEglWindowSurface(surf2);
    }

    ASSERT_TRUE(mFb->bindContext(pinnedCtx, pinnedSurf, pinnedSurf));
    gl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gl->glDeleteFramebuffers(1, &pinnedFbo);
    gl->glDeleteTextures(1, &pinnedTex);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(pinnedCtx);
    mFb->destroyEmulatedEglWindowSurface(pinnedSurf);
}

TEST(FrameBufferInitWaitTest, WaitUntilInitializedTimesOutWhenPending) {
    ASSERT_EQ(nullptr, FrameBuffer::getFB());
    FrameBuffer::finalize();

    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(FrameBuffer::waitUntilInitialized(std::chrono::milliseconds(50)));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(2));
}

TEST(FrameBufferInitWaitTest, WaitUntilInitializedUnblocksWhenInitializationFails) {
    ASSERT_EQ(nullptr, FrameBuffer::getFB());
    FrameBuffer::finalize();

    std::atomic<bool> waiterFinished{false};
    std::atomic<bool> waitResult{true};
    std::thread waiter([&]() {
        waitResult.store(FrameBuffer::waitUntilInitialized(std::chrono::seconds(5)));
        waiterFinished.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(waiterFinished.load());

    const auto start = std::chrono::steady_clock::now();
    FrameBuffer::signalInitializationFailed();
    waiter.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(waiterFinished.load());
    EXPECT_FALSE(waitResult.load());
    EXPECT_LT(elapsed, std::chrono::seconds(2));
    // Subsequent wait sees failed state immediately without blocking.
    EXPECT_FALSE(FrameBuffer::waitUntilInitialized(std::chrono::seconds(5)));

    FrameBuffer::finalize();
}

TEST(FrameBufferInitWaitTest, RenderWindowDestructionAfterFailedInitPreservesFailedState) {
    ASSERT_EQ(nullptr, FrameBuffer::getFB());
    FrameBuffer::finalize();

    FeatureSet features = {};
    features.Vulkan.setEnabled(false);
    features.GuestVulkanOnly.setEnabled(true);

    for (bool useThread : {false, true}) {
        {
            RenderWindow rw(/*width=*/64, /*height=*/64, features, useThread,
                            /*use_sub_window=*/false);
            EXPECT_FALSE(rw.isValid());
        }
        // ~RenderWindow() issued CMD_FINALIZE; because FrameBuffer was never created,
        // sInitState must stay kFailed so waitUntilInitialized() fails immediately instead
        // of stalling for the full timeout.
        const auto start = std::chrono::steady_clock::now();
        EXPECT_FALSE(FrameBuffer::waitUntilInitialized(std::chrono::seconds(5)));
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    }

    FrameBuffer::finalize();
}

TEST(FrameBufferInitWaitTest, SetShuttingDownUnblocksWaitUntilInitializedAfterRemoveSubWindow) {
    ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue());
    ASSERT_EQ(nullptr, FrameBuffer::getFB());
    FrameBuffer::finalize();

    FeatureSet features = {};
    if (gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
        features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    } else if (gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
        features.Vulkan.setEnabled(true);
        features.GuestVulkanOnly.setEnabled(true);
    } else {
        GTEST_SKIP() << "Skipping test: no GLES or Vulkan test driver available.";
    }

    ASSERT_TRUE(FrameBuffer::initialize(/*width=*/64, /*height=*/64, features,
                                        /*useSubWindow=*/true));
    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    EXPECT_TRUE(FrameBuffer::waitUntilInitialized(std::chrono::milliseconds(50)));

    // Simulate VirtioGpuFrontend::teardown(): destroyOpenGLSubwindow() calls
    // removeSubWindow() (resetting sInitState to kPending) before RendererImpl::stop()
    // calls fb->setShuttingDown().
    fb->removeSubWindow();

    std::atomic<bool> waiterFinished{false};
    std::atomic<bool> waitResult{true};
    std::thread waiter([&]() {
        waitResult.store(FrameBuffer::waitUntilInitialized(std::chrono::seconds(2)));
        waiterFinished.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(waiterFinished.load());

    const auto start = std::chrono::steady_clock::now();
    fb->setShuttingDown();
    waiter.join();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(waiterFinished.load());
    EXPECT_FALSE(waitResult.load());
    EXPECT_LT(elapsed, std::chrono::milliseconds(500));

    // Calling removeSubWindow() after setShuttingDown() must keep sInitState at kFailed
    // so subsequent waiters fail immediately instead of blocking for the full timeout.
    fb->removeSubWindow();
    const auto postRemoveStart = std::chrono::steady_clock::now();
    EXPECT_FALSE(FrameBuffer::waitUntilInitialized(std::chrono::seconds(2)));
    EXPECT_LT(std::chrono::steady_clock::now() - postRemoveStart, std::chrono::milliseconds(500));

    FrameBuffer::finalize();
}

TEST_F(FrameBufferTest, WaitUntilInitializedReturnsTrueWhenInitialized) {
    EXPECT_TRUE(FrameBuffer::waitUntilInitialized(std::chrono::milliseconds(50)));
}

TEST_F(FrameBufferTest, OnSaveSweepsPendingLastColorBufferRefAndDelayedCloses) {
    // Re-initialize FrameBuffer with RefCountPipe enabled so ColorBuffers start with refcount=1
    // and are released asynchronously through onLastColorBufferRef() ->
    // mOutstandingColorBufferDestroys.
    delete mRenderThreadInfo;
    mRenderThreadInfo = nullptr;
    FrameBuffer::finalize();
    mFb = nullptr;

    FeatureSet features = {};
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());
    features.RefCountPipe.setEnabled(true);
    ASSERT_TRUE(FrameBuffer::initialize(mWidth, mHeight, features, mUseSubWindow));
    mFb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, mFb);
    if (mUseSubWindow) {
        mFb->setupSubWindow(
            (FBNativeWindowType)(uintptr_t)mWindow->getFramebufferNativeWindow(),
            0, 0, mWidth, mHeight, mWidth, mHeight,
            mWindow->getDevicePixelRatio(), 0, false, false);
        mWindow->messageLoop();
    }
    mRenderThreadInfo = new RenderThreadInfo();
    mRenderThreadInfo->initGl(mFb->getEmulationGl());

    HandleType closedHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, closedHandle);
    HandleType postDelayedHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, postDelayedHandle);
    HandleType expiredHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, expiredHandle);
    HandleType onSaveExpiredHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, onSaveExpiredHandle);
    HandleType liveHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, liveHandle);

    // Simulate the post thread dropping the final refcount (1 -> 0) past the 1s closing delay and
    // verify sweepColorBuffersLocked() (triggered via createColorBuffer) drains it without onSave.
    constexpr uint64_t kExpiredCloseAgeUs = 1500000ULL;
    mFb->decColorBufferRefCountNoDestroyForTesting(expiredHandle, kExpiredCloseAgeUs);
    EXPECT_NE(nullptr, mFb->findColorBuffer(expiredHandle));
    HandleType sweepTrigger =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, sweepTrigger);
    EXPECT_EQ(nullptr, mFb->findColorBuffer(expiredHandle));

    // Enqueue a RefCountPipe close, an expired post-thread delayed close, and a fresh (unexpired)
    // post-thread delayed close.
    mFb->onLastColorBufferRef(closedHandle);
    mFb->onLastColorBufferRef(sweepTrigger);
    mFb->decColorBufferRefCountNoDestroyForTesting(onSaveExpiredHandle, kExpiredCloseAgeUs);
    mFb->decColorBufferRefCountNoDestroyForTesting(postDelayedHandle);
    EXPECT_NE(nullptr, mFb->findColorBuffer(closedHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(onSaveExpiredHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(postDelayedHandle));

    // onSave() must sweep mOutstandingColorBufferDestroys and expired delayed closes on all
    // platforms, and force-flush unexpired delayed closes under RefCountPipe except when
    // postOnlyOnMainThread() is active (macOS QEMU2).
    saveSnapshot();
    EXPECT_EQ(nullptr, mFb->findColorBuffer(closedHandle));
    EXPECT_EQ(nullptr, mFb->findColorBuffer(sweepTrigger));
    EXPECT_EQ(nullptr, mFb->findColorBuffer(onSaveExpiredHandle));
    if (mFb->postOnlyOnMainThreadForTesting()) {
        EXPECT_NE(nullptr, mFb->findColorBuffer(postDelayedHandle));
    } else {
        EXPECT_EQ(nullptr, mFb->findColorBuffer(postDelayedHandle));
    }
    EXPECT_NE(nullptr, mFb->findColorBuffer(liveHandle));

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    EXPECT_EQ(nullptr, mFb->findColorBuffer(closedHandle));
    EXPECT_EQ(nullptr, mFb->findColorBuffer(onSaveExpiredHandle));
    if (mFb->postOnlyOnMainThreadForTesting()) {
        EXPECT_NE(nullptr, mFb->findColorBuffer(postDelayedHandle));
    } else {
        EXPECT_EQ(nullptr, mFb->findColorBuffer(postDelayedHandle));
    }
    EXPECT_NE(nullptr, mFb->findColorBuffer(liveHandle));

    mFb->onLastColorBufferRef(liveHandle);
    saveSnapshot();
    EXPECT_EQ(nullptr, mFb->findColorBuffer(liveHandle));
}

TEST_F(FrameBufferTest, OnSavePreservesGracePeriodWhenRefCountPipeDisabled) {
    // Default fixture has RefCountPipe and NoDelayCloseColorBuffer disabled; closeColorBuffer()
    // queues refcount-0 buffers onto m_colorBufferDelayedCloseList for a 1s re-open grace period.
    HandleType graceHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, graceHandle);
    HandleType expiredHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, expiredHandle);
    HandleType liveHandle =
        mFb->createColorBuffer(mWidth, mHeight, GfxstreamFormat::R8G8B8A8_UNORM);
    ASSERT_NE((HandleType)0, liveHandle);

    ASSERT_EQ(0, mFb->openColorBuffer(graceHandle));
    ASSERT_EQ(0, mFb->openColorBuffer(expiredHandle));
    ASSERT_EQ(0, mFb->openColorBuffer(liveHandle));
    mFb->closeColorBuffer(graceHandle);
    constexpr uint64_t kExpiredCloseAgeUs = 1500000ULL;
    mFb->decColorBufferRefCountNoDestroyForTesting(expiredHandle, kExpiredCloseAgeUs);
    EXPECT_NE(nullptr, mFb->findColorBuffer(graceHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(expiredHandle));

    // onSave() must drain expired entries via sweepColorBuffersLocked() while keeping the freshly
    // closed buffer re-openable for a live guest running past the save.
    saveSnapshot();
    EXPECT_EQ(nullptr, mFb->findColorBuffer(expiredHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(graceHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(graceHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(liveHandle));

    loadSnapshot();
    mSnapshotTextureSaverLoader->join();
    EXPECT_EQ(nullptr, mFb->findColorBuffer(expiredHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(graceHandle));
    EXPECT_EQ(0, mFb->openColorBuffer(graceHandle));
    EXPECT_NE(nullptr, mFb->findColorBuffer(liveHandle));

    mFb->closeColorBuffer(graceHandle);
    mFb->closeColorBuffer(liveHandle);
}

TEST_F(FrameBufferTest, SetVkShuttingDownDoesNotSetFrameBufferShuttingDown) {
    FrameBuffer* fb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, fb);
    EXPECT_FALSE(fb->isShuttingDown());
    fb->setVkShuttingDown();
    EXPECT_FALSE(fb->isShuttingDown());
    fb->setShuttingDown();
    EXPECT_TRUE(fb->isShuttingDown());
}

class GuardedReplyStream : public IOStream {
   public:
    static constexpr size_t kGuardSize = 64;
    static constexpr uint8_t kPoisonByte = 0xAA;
    static constexpr uint8_t kGuardByte = 0x5A;

    GuardedReplyStream() : IOStream(0) {}

    void reset() {
        m_buf = nullptr;
        m_bufsize = 0;
        m_free = 0;
        mLastRequestedSize = 0;
        mBuffer.clear();
        mLastCommitted.clear();
    }

    void* allocBuffer(size_t minSize) override {
        mLastRequestedSize = minSize;
        mBuffer.assign(minSize + kGuardSize, kPoisonByte);
        std::fill(mBuffer.begin() + minSize, mBuffer.end(), kGuardByte);
        return mBuffer.data();
    }

    int commitBuffer(size_t size) override {
        mLastCommitted.assign(mBuffer.begin(), mBuffer.begin() + size);
        m_bufsize = 0;
        return 0;
    }

    int writeFully(const void*, size_t) override { return 0; }
    const unsigned char* readFully(void*, size_t) override { return nullptr; }
    void* getDmaForReading(uint64_t) override { return nullptr; }
    void unlockDma(uint64_t) override {}

    bool guardIntact() const {
        if (mBuffer.size() < mLastRequestedSize + kGuardSize) {
            return true;
        }
        for (size_t i = mLastRequestedSize; i < mLastRequestedSize + kGuardSize; ++i) {
            if (mBuffer[i] != kGuardByte) {
                return false;
            }
        }
        return true;
    }

    const std::vector<uint8_t>& lastCommitted() const { return mLastCommitted; }

   protected:
    const unsigned char* readRaw(void*, size_t*) override { return nullptr; }
    void onSave(gfxstream::Stream*) override {}
    unsigned char* onLoad(gfxstream::Stream*) override { return nullptr; }

   private:
    size_t mLastRequestedSize = 0;
    std::vector<uint8_t> mBuffer;
    std::vector<uint8_t> mLastCommitted;
};

TEST_F(FrameBufferTest, Gles2AemuBufferMappingBoundsAndZeroInit) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto& gl2 = mRenderThreadInfo->m_glInfo->m_gl2Dec;
    GuardedReplyStream ioStream;
    ChecksumCalculator checksumCalc;

    GLuint vbo = 0;
    gl2.glGenBuffers_dec(&gl2, 1, &vbo);
    ASSERT_NE(0u, vbo);
    gl2.glBindBuffer(GL_ARRAY_BUFFER, vbo);

    std::vector<uint8_t> initData(64);
    for (size_t i = 0; i < initData.size(); ++i) {
        initData[i] = static_cast<uint8_t>(0x10 + i);
    }
    gl2.glBufferData(GL_ARRAY_BUFFER, initData.size(), initData.data(), GL_DYNAMIC_DRAW);
    (void)gl2.getGLerror();

    // 1. OP_glMapBufferRangeAEMU: length > size_mapped must not overflow reply allocation and must
    // zero-initialize the reply buffer.
    {
        ioStream.reset();
        uint32_t packet[7] = {
            OP_glMapBufferRangeAEMU,
            28,               // packetLen
            GL_ARRAY_BUFFER,  // target
            0,                // offset
            64,               // length (> size_mapped)
            GL_MAP_READ_BIT,  // access
            32,               // size_mapped
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(32u, ioStream.lastCommitted().size());
        EXPECT_EQ(std::vector<uint8_t>(32, 0u), ioStream.lastCommitted());
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // 2. OP_glMapBufferRangeAEMU: size_mapped == 0 with length > 0 must not dereference nullptr.
    {
        ioStream.reset();
        uint32_t packet[7] = {
            OP_glMapBufferRangeAEMU,
            28,
            GL_ARRAY_BUFFER,
            0,
            16,
            GL_MAP_READ_BIT,
            0,  // size_mapped == 0
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // 3. OP_glMapBufferRangeAEMU: size_mapped > length must copy length bytes and zero-fill tail
    // instead of leaking stale host heap bytes.
    {
        ioStream.reset();
        uint32_t packet[7] = {
            OP_glMapBufferRangeAEMU,
            28,
            GL_ARRAY_BUFFER,
            0,
            16,  // length
            GL_MAP_READ_BIT,
            48,  // size_mapped (> length)
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(48u, ioStream.lastCommitted().size());
        EXPECT_TRUE(std::equal(initData.begin(), initData.begin() + 16,
                               ioStream.lastCommitted().begin()));
        EXPECT_TRUE(std::all_of(ioStream.lastCommitted().begin() + 16,
                                ioStream.lastCommitted().end(),
                                [](uint8_t b) { return b == 0u; }));
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // 4. OP_glMapBufferRangeAEMU: write-invalidate or failed glMapBufferRange must zero-fill reply.
    {
        ioStream.reset();
        uint32_t packet[7] = {
            OP_glMapBufferRangeAEMU,
            28,
            GL_ARRAY_BUFFER,
            0,
            16,
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT,
            16,
        };
        EXPECT_EQ(sizeof(packet), gl2.decode(packet, sizeof(packet), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        EXPECT_EQ(std::vector<uint8_t>(16, 0u), ioStream.lastCommitted());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // 5. OP_glUnmapBufferAEMU: length > size_guest_buffer must not read adjacent host memory, and
    // size_out_res == 0 must not perform a 1-byte OOB write.
    {
        ioStream.reset();
        std::vector<uint8_t> packet(32 + 16, 0xCC);
        auto writeU32 = [&](size_t off, uint32_t val) {
            std::memcpy(packet.data() + off, &val, sizeof(val));
        };
        writeU32(0, OP_glUnmapBufferAEMU);
        writeU32(4, 32 + 8);  // packetLen: 8-byte guest_buffer, followed by 8 trailing 0xCC bytes
        writeU32(8, GL_ARRAY_BUFFER);
        writeU32(12, 0);                 // offset
        writeU32(16, 16);                // length (> size_guest_buffer)
        writeU32(20, GL_MAP_WRITE_BIT);  // access
        writeU32(24, 8);                 // size_guest_buffer
        writeU32(28 + 8, 1);             // size_out_res
        EXPECT_EQ(32u + 8u, gl2.decode(packet.data(), 32u + 8u, &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(1u, ioStream.lastCommitted().size());
        EXPECT_EQ((uint8_t)GL_FALSE, ioStream.lastCommitted()[0]);
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        // Zero-byte out_res must not write past 0-byte allocation.
        ioStream.reset();
        writeU32(4, 32);
        writeU32(16, 0);
        writeU32(24, 0);
        writeU32(28, 0);  // size_out_res == 0
        EXPECT_EQ(32u, gl2.decode(packet.data(), 32u, &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        // An empty write unmap carries no guest buffer and is valid.
        ioStream.reset();
        writeU32(16, 0);                 // length
        writeU32(20, GL_MAP_WRITE_BIT);  // access
        writeU32(24, 0);                 // size_guest_buffer == 0
        writeU32(28, 1);                 // size_out_res == 1
        EXPECT_EQ(32u, gl2.decode(packet.data(), 32u, &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(1u, ioStream.lastCommitted().size());
        EXPECT_EQ((uint8_t)GL_TRUE, ioStream.lastCommitted()[0]);
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        // A write unmap that claims data (length > 0) but carries no guest buffer is
        // rejected rather than reported as a successful unmap.
        ioStream.reset();
        writeU32(16, 16);  // length
        EXPECT_EQ(32u, gl2.decode(packet.data(), 32u, &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(1u, ioStream.lastCommitted().size());
        EXPECT_EQ((uint8_t)GL_FALSE, ioStream.lastCommitted()[0]);
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        // Valid GL_MAP_FLUSH_EXPLICIT_BIT null-buffer unmap (size_guest_buffer == 0, length > 0)
        // must still succeed.
        ioStream.reset();
        writeU32(4, 32);
        writeU32(16, 16);
        writeU32(20, GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
        writeU32(24, 0);  // size_guest_buffer == 0
        writeU32(28, 1);  // size_out_res == 1
        EXPECT_EQ(32u, gl2.decode(packet.data(), 32u, &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
        ASSERT_EQ(1u, ioStream.lastCommitted().size());
        EXPECT_EQ((uint8_t)GL_TRUE, ioStream.lastCommitted()[0]);
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
    }

    // 6. OP_glUnmapBufferAsyncAEMU, OP_glFlushMappedBufferRangeAEMU, and
    // OP_glFlushMappedBufferRangeAEMU2: reject length > size_guest_buffer and malformed framing.
    {
        std::vector<uint8_t> packet(32 + 16, 0xDD);
        auto writeU32 = [&](size_t off, uint32_t val) {
            std::memcpy(packet.data() + off, &val, sizeof(val));
        };
        writeU32(0, OP_glUnmapBufferAsyncAEMU);
        writeU32(4, 32 + 8 + 1);
        writeU32(8, GL_ARRAY_BUFFER);
        writeU32(12, 0);
        writeU32(16, 16);  // length > size_guest_buffer (8)
        writeU32(20, GL_MAP_WRITE_BIT);
        writeU32(24, 8);      // size_guest_buffer
        writeU32(28 + 8, 1);  // size_out_res
        EXPECT_EQ(32u + 8u + 1u,
                  gl2.decode(packet.data(), 32u + 8u + 1u, &ioStream, &checksumCalc));
        EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
        EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

        for (uint32_t flushOp :
             {static_cast<uint32_t>(OP_glFlushMappedBufferRangeAEMU),
              static_cast<uint32_t>(OP_glFlushMappedBufferRangeAEMU2)}) {
            writeU32(0, flushOp);
            writeU32(4, 28 + 8);
            writeU32(8, GL_ARRAY_BUFFER);
            writeU32(12, 0);
            writeU32(16, 16);  // length > size_guest_buffer (8)
            writeU32(20, GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
            writeU32(24, 8);
            EXPECT_EQ(28u + 8u, gl2.decode(packet.data(), 28u + 8u, &ioStream, &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
            EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());

            // Malformed wire packet: size_guest_buffer exceeds packetLen.
            writeU32(4, 28);
            writeU32(24, 1024);
            EXPECT_EQ(28u, gl2.decode(packet.data(), 28u, &ioStream, &checksumCalc));
            EXPECT_EQ((GLenum)GL_INVALID_VALUE, gl2.getGLerror());
            EXPECT_EQ((GLenum)GL_NO_ERROR, gl2.getGLerror());
        }

        // Verify original buffer contents were never overwritten by any rejected unmap/flush.
        ioStream.reset();
        uint32_t readPacket[7] = {
            OP_glMapBufferRangeAEMU, 28, GL_ARRAY_BUFFER, 0, 64, GL_MAP_READ_BIT, 64,
        };
        EXPECT_EQ(sizeof(readPacket),
                  gl2.decode(readPacket, sizeof(readPacket), &ioStream, &checksumCalc));
        EXPECT_EQ(initData, ioStream.lastCommitted());
    }

    gl2.glBindBuffer(GL_ARRAY_BUFFER, 0);
    gl2.glDeleteBuffers_dec(&gl2, 1, &vbo);
    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, RcCreateSyncKhrDoesNotLeakHostPointers) {
    HandleType ctx = 0;
    HandleType surface = 0;
    if (mFb->hasEmulationGl()) {
        ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
        ASSERT_NE((HandleType)0, ctx);
        surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
        ASSERT_NE((HandleType)0, surface);
        EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));
    }

    GuardedReplyStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rcDec = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rcDec);

    const uint64_t hostSyncThreadAddr = reinterpret_cast<uint64_t>(SyncThread::get());
    ASSERT_NE(0u, hostSyncThreadAddr);

    // Direct API check.
    uint64_t directSync = 0xdeadbeefULL;
    uint64_t directSyncThread = 0xdeadbeefULL;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false, &directSync,
                                    &directSyncThread);
    EXPECT_NE(hostSyncThreadAddr, directSyncThread);
    EXPECT_EQ(0x1000ULL, directSyncThread);
    if (mFb->hasEmulationGl()) {
        ASSERT_NE(0u, directSync);
        auto fenceObj = gl::EmulatedEglFenceSync::acquireFromHandle(directSync);
        ASSERT_TRUE(fenceObj != nullptr);
        EXPECT_NE(reinterpret_cast<uint64_t>(fenceObj.get()), directSync);
        // Drop the creation reference; |fenceObj| releases the lookup reference.
        fenceObj->releaseGuestRef();
    }

    // Wire OP_rcCreateSyncKHR check.
    ioStream.reset();
    uint32_t createPacket[8] = {
        OP_rcCreateSyncKHR,
        32,                  // packetLen
        EGL_SYNC_FENCE_KHR,  // type
        0,                   // size_attribs
        0,                   // num_attribs
        0,                   // destroy_when_signaled
        8,                   // size_glsync_out
        8,                   // size_syncthread_out
    };
    EXPECT_EQ(sizeof(createPacket),
              rcDec.decode(createPacket, sizeof(createPacket), &ioStream, &checksumCalc));
    EXPECT_TRUE(ioStream.guardIntact());
    ASSERT_EQ(16u, ioStream.lastCommitted().size());

    uint64_t wireSync = 0;
    uint64_t wireSyncThread = 0;
    std::memcpy(&wireSync, ioStream.lastCommitted().data(), sizeof(uint64_t));
    std::memcpy(&wireSyncThread, ioStream.lastCommitted().data() + sizeof(uint64_t),
                sizeof(uint64_t));

    EXPECT_NE(hostSyncThreadAddr, wireSyncThread);
    EXPECT_EQ(0x1000ULL, wireSyncThread);

    if (mFb->hasEmulationGl()) {
        ASSERT_NE(0u, wireSync);
        {
            auto fenceObj = gl::EmulatedEglFenceSync::acquireFromHandle(wireSync);
            ASSERT_TRUE(fenceObj != nullptr);
            EXPECT_NE(reinterpret_cast<uint64_t>(fenceObj.get()), wireSync);
        }

        // Destroy via wire OP_rcDestroySyncKHR to verify opaque handle round-trip.
        ioStream.reset();
        uint32_t destroyPacket[4] = {
            OP_rcDestroySyncKHR,
            16,
            static_cast<uint32_t>(wireSync & 0xffffffffu),
            static_cast<uint32_t>(wireSync >> 32),
        };
        EXPECT_EQ(sizeof(destroyPacket),
                  rcDec.decode(destroyPacket, sizeof(destroyPacket), &ioStream, &checksumCalc));
        EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(wireSync) == nullptr);
    }

    // Undersized output buffers (0 bytes) must not cause OOB writes.
    ioStream.reset();
    createPacket[6] = 0;  // size_glsync_out
    createPacket[7] = 0;  // size_syncthread_out
    EXPECT_EQ(sizeof(createPacket),
              rcDec.decode(createPacket, sizeof(createPacket), &ioStream, &checksumCalc));
    EXPECT_TRUE(ioStream.guardIntact());

    if (mFb->hasEmulationGl()) {
        EXPECT_TRUE(mFb->bindContext(0, 0, 0));
        mFb->destroyEmulatedEglContext(ctx);
        mFb->destroyEmulatedEglWindowSurface(surface);
    }
}

// Fence handles are small integers handed out in order, so the handles stored in a
// snapshot routinely collide with fences created before the load. After a load they must
// read as stale instead of resolving to those fences.
TEST_F(FrameBufferTest, FenceSyncHandlesAreStaleAfterSnapshotLoad) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    uint64_t savedHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false,
                                    &savedHandle);
    ASSERT_NE(0u, savedHandle);

    saveSnapshot();

    uint64_t unsavedHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false,
                                    &unsavedHandle);
    ASSERT_NE(0u, unsavedHandle);
    EXPECT_NE(savedHandle, unsavedHandle);

    // Keep both fences alive across the load, as an in-flight wait would.
    auto savedFence = gl::EmulatedEglFenceSync::acquireFromHandle(savedHandle);
    auto unsavedFence = gl::EmulatedEglFenceSync::acquireFromHandle(unsavedHandle);
    ASSERT_TRUE(savedFence != nullptr);
    ASSERT_TRUE(unsavedFence != nullptr);

    loadSnapshot();
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    // Neither the handle restored from the snapshot nor the one that only existed before
    // the load resolves to a fence any more, even though both fences are still alive.
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(savedHandle) == nullptr);
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(unsavedHandle) == nullptr);

    // New fences do not reuse a handle the restored guest may still hold.
    uint64_t newHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false, &newHandle);
    ASSERT_NE(0u, newHandle);
    EXPECT_GT(newHandle, savedHandle);
    EXPECT_GT(newHandle, unsavedHandle);

    // Destroying the fences that predate the load (creation reference, then the one held
    // above) must not unregister anything else.
    savedFence->releaseGuestRef();
    savedFence.reset();
    unsavedFence->releaseGuestRef();
    unsavedFence.reset();
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(savedHandle) == nullptr);
    {
        auto newFence = gl::EmulatedEglFenceSync::acquireFromHandle(newHandle);
        ASSERT_TRUE(newFence != nullptr);
        newFence->releaseGuestRef();
    }
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(newHandle) == nullptr);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// SyncThread is handed guest fence handles, and has to cope with handles that do not (or
// no longer) refer to a fence, including fences destroyed while their wait is queued.
TEST_F(FrameBufferTest, SyncThreadWaitsOnFenceHandles) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    auto waitCompletes = [](uint64_t fenceHandle) {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> completed = done->get_future();
        SyncThread::get()->triggerWaitWithCompletionCallback(fenceHandle,
                                                             [done] { done->set_value(); });
        return completed.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
    };
    auto destroyFence = [](uint64_t fenceHandle) {
        // Like rcDestroySyncKHR: drop the creation reference.
        if (auto fence = gl::EmulatedEglFenceSync::acquireFromHandle(fenceHandle)) {
            fence->releaseGuestRef();
        }
    };

    // Handles that never referred to a fence complete without being dereferenced.
    EXPECT_TRUE(waitCompletes(0));
    EXPECT_TRUE(waitCompletes(0xdeadbeefdeadbeefULL));

    // A live fence is waited on, and is still there afterwards.
    uint64_t handle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false, &handle);
    ASSERT_NE(0u, handle);
    EXPECT_TRUE(waitCompletes(handle));
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(handle) != nullptr);

    // A wait on a destroyed fence completes as well.
    destroyFence(handle);
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(handle) == nullptr);
    EXPECT_TRUE(waitCompletes(handle));

    // Destroy fences while their waits are queued or running.
    constexpr int kRacingFences = 64;
    auto completions = std::make_shared<std::atomic<int>>(0);
    for (int i = 0; i < kRacingFences; i++) {
        uint64_t racingHandle = 0;
        mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false,
                                        &racingHandle);
        ASSERT_NE(0u, racingHandle);
        SyncThread::get()->triggerWaitWithCompletionCallback(racingHandle,
                                                             [completions] { ++*completions; });
        destroyFence(racingHandle);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (completions->load() < kRacingFences && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(kRacingFences, completions->load());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Repeated rcDestroySyncKHR / rcDestroySyncKHRAsync calls for the same handle while
// another holder (waiter or Timeline) holds a reference must drop the guest creation
// reference at most once and never steal another holder's reference.
TEST_F(FrameBufferTest, DuplicateRcDestroySyncKhrDoesNotOverRelease) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    GuardedReplyStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rcDec = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rcDec);

    auto sendDestroy = [&](uint32_t opcode, uint64_t handle) {
        ioStream.reset();
        uint32_t destroyPacket[4] = {
            opcode,
            16,
            static_cast<uint32_t>(handle & 0xffffffffu),
            static_cast<uint32_t>(handle >> 32),
        };
        EXPECT_EQ(sizeof(destroyPacket),
                  rcDec.decode(destroyPacket, sizeof(destroyPacket), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
    };

    uint64_t handle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false, &handle);
    ASSERT_NE(0u, handle);

    {
        // Hold an extra reference simulating an active SyncThread / rcClientWaitSyncKHR wait.
        auto waiterRef = gl::EmulatedEglFenceSync::acquireFromHandle(handle);
        ASSERT_TRUE(waiterRef != nullptr);

        // Multiple guest destroy calls (sync and async) must drop only the single guest ref.
        sendDestroy(OP_rcDestroySyncKHR, handle);
        sendDestroy(OP_rcDestroySyncKHR, handle);
        sendDestroy(OP_rcDestroySyncKHRAsync, handle);
        sendDestroy(OP_rcDestroySyncKHRAsync, handle);

        // The fence must still be alive because |waiterRef| holds its reference.
        EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(handle) != nullptr);
        EXPECT_EQ(EGL_CONDITION_SATISFIED_KHR, waiterRef->wait(5000000000ULL));
    }

    // Once the waiter drops its reference, the fence is destroyed and unregistered.
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(handle) == nullptr);

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Native fences owned by Timeline must not be over-released when guest destroys race
// with sweep(), must not steal an active waiter's reference on sweep(), and must still
// be released by Timeline::sweep() after FenceRegistry::onLoad() clears pre-load handles.
TEST_F(FrameBufferTest, NativeFenceTimelineSweepAcrossSnapshotAndDuplicateDestroy) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    GuardedReplyStream ioStream;
    ChecksumCalculator checksumCalc;
    auto& rcDec = mRenderThreadInfo->m_rcDec;
    initRenderControlContext(&rcDec);

    auto sendDestroy = [&](uint32_t opcode, uint64_t handle) {
        ioStream.reset();
        uint32_t destroyPacket[4] = {
            opcode,
            16,
            static_cast<uint32_t>(handle & 0xffffffffu),
            static_cast<uint32_t>(handle >> 32),
        };
        EXPECT_EQ(sizeof(destroyPacket),
                  rcDec.decode(destroyPacket, sizeof(destroyPacket), &ioStream, &checksumCalc));
        EXPECT_TRUE(ioStream.guardIntact());
    };
    constexpr int kTimelineTicks = 16;

    // 1. Duplicate guest destroys on a native fence with destroyWhenSignaled=true must
    // leave Timeline's ref intact; sweeping then destroys the fence cleanly.
    uint64_t nativeHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_NATIVE_FENCE_ANDROID, /*destroyWhenSignaled=*/true,
                                    &nativeHandle);
    ASSERT_NE(0u, nativeHandle);
    sendDestroy(OP_rcDestroySyncKHR, nativeHandle);
    sendDestroy(OP_rcDestroySyncKHR, nativeHandle);
    sendDestroy(OP_rcDestroySyncKHRAsync, nativeHandle);
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(nativeHandle) != nullptr);
    for (int i = 0; i < kTimelineTicks; ++i) {
        gl::EmulatedEglFenceSync::incrementTimelineAndDeleteOldFences();
    }
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(nativeHandle) == nullptr);

    // 2. Sweeping a destroyWhenSignaled=true native fence while a waiter holds a ref
    // must drop both guest and Timeline refs without stealing the waiter's ref.
    uint64_t waitedHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_NATIVE_FENCE_ANDROID, /*destroyWhenSignaled=*/true,
                                    &waitedHandle);
    ASSERT_NE(0u, waitedHandle);
    auto waiterRef = gl::EmulatedEglFenceSync::acquireFromHandle(waitedHandle);
    ASSERT_TRUE(waiterRef != nullptr);
    for (int i = 0; i < kTimelineTicks; ++i) {
        gl::EmulatedEglFenceSync::incrementTimelineAndDeleteOldFences();
    }
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(waitedHandle) != nullptr);
    EXPECT_TRUE(waiterRef.release()->decRef());
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(waitedHandle) == nullptr);

    // 3. After snapshot load clears FenceRegistry::mFences, Timeline::sweep() must still
    // release both the guest and Timeline refs of a pre-load destroyWhenSignaled fence.
    saveSnapshot();
    uint64_t preLoadHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_NATIVE_FENCE_ANDROID, /*destroyWhenSignaled=*/true,
                                    &preLoadHandle);
    ASSERT_NE(0u, preLoadHandle);
    auto preLoadRef = gl::EmulatedEglFenceSync::acquireFromHandle(preLoadHandle);
    ASSERT_TRUE(preLoadRef != nullptr);

    loadSnapshot();
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));
    EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(preLoadHandle) == nullptr);

    for (int i = 0; i < kTimelineTicks; ++i) {
        gl::EmulatedEglFenceSync::incrementTimelineAndDeleteOldFences();
    }
    // Only |preLoadRef| should remain, so dropping it must destroy the fence.
    EXPECT_TRUE(preLoadRef.release()->decRef());

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

// Concurrent speculative rcDestroySyncKHR calls guessing sequential handles while
// fences are being created must not race with constructor/registry publication.
TEST_F(FrameBufferTest, ConcurrentCreateAndSpeculativeDestroyDoesNotRace) {
    if (!mFb->hasEmulationGl()) {
        GTEST_SKIP() << "GL emulation not enabled.";
    }

    HandleType ctx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
    ASSERT_NE((HandleType)0, ctx);
    HandleType surface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
    ASSERT_NE((HandleType)0, surface);
    EXPECT_TRUE(mFb->bindContext(ctx, surface, surface));

    renderControl_decoder_context_t destroyDec = {};
    initRenderControlContext(&destroyDec);

    uint64_t sentinelHandle = 0;
    mFb->createEmulatedEglFenceSync(EGL_SYNC_FENCE_KHR, /*destroyWhenSignaled=*/false,
                                    &sentinelHandle);
    ASSERT_NE(0u, sentinelHandle);
    destroyDec.rcDestroySyncKHR(sentinelHandle);

    constexpr int kIterations = 256;
    std::atomic<uint64_t> lastCreatedHandle{sentinelHandle};
    std::atomic<bool> ready{false};
    std::atomic<bool> start{false};
    std::atomic<bool> done{false};

    std::thread destroyer([&] {
        RenderThreadInfo destroyerThreadInfo;
        destroyerThreadInfo.initGl(mFb->getEmulationGl());
        HandleType destroyerCtx = mFb->createEmulatedEglContext(0, 0, gl::GLESApi_3_0);
        HandleType destroyerSurface = mFb->createEmulatedEglWindowSurface(0, mWidth, mHeight);
        mFb->bindContext(destroyerCtx, destroyerSurface, destroyerSurface);

        ready.store(true, std::memory_order_release);
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!done.load(std::memory_order_acquire)) {
            const uint64_t base = lastCreatedHandle.load(std::memory_order_relaxed);
            for (uint64_t h = base + 1; h <= base + 4; ++h) {
                destroyDec.rcDestroySyncKHR(h);
            }
        }

        mFb->bindContext(0, 0, 0);
        mFb->destroyEmulatedEglContext(destroyerCtx);
        mFb->destroyEmulatedEglWindowSurface(destroyerSurface);
    });

    while (!ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::vector<uint64_t> createdHandles;
    createdHandles.reserve(kIterations);
    start.store(true, std::memory_order_release);
    for (int i = 0; i < kIterations; ++i) {
        const EGLenum type = (i % 2 == 0) ? EGL_SYNC_FENCE_KHR : EGL_SYNC_NATIVE_FENCE_ANDROID;
        const bool destroyWhenSignaled = (i % 4 == 3);
        uint64_t handle = 0;
        mFb->createEmulatedEglFenceSync(type, destroyWhenSignaled, &handle);
        ASSERT_NE(0u, handle);
        createdHandles.push_back(handle);
        lastCreatedHandle.store(handle, std::memory_order_relaxed);
    }
    done.store(true, std::memory_order_release);
    destroyer.join();

    // Clean up any surviving fences (both guest refs and Timeline refs).
    for (uint64_t handle : createdHandles) {
        destroyDec.rcDestroySyncKHR(handle);
    }
    for (int i = 0; i < 16; ++i) {
        gl::EmulatedEglFenceSync::incrementTimelineAndDeleteOldFences();
    }
    for (uint64_t handle : createdHandles) {
        EXPECT_TRUE(gl::EmulatedEglFenceSync::acquireFromHandle(handle) == nullptr);
    }

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surface);
}

TEST_F(FrameBufferTest, OnSaveAbortsBeforeGlPreSaveWhenNonSnapshottableVulkanAppActiveAndRetries) {
    // Create an active GL context (and ShareGroup) so that calling m_emulationGl->preSave()
    // without postSave() would leave ShareGroup::m_saveStage == Saved and abort on retry.
    const HandleType ctx = mFb->createEmulatedEglContext(0, 0, GLESApi_3_0);
    const HandleType surf = mFb->createEmulatedEglWindowSurface(0, 16, 16);
    ASSERT_NE(0u, ctx);
    ASSERT_NE(0u, surf);
    ASSERT_TRUE(mFb->bindContext(ctx, surf, surf));

    vk::VulkanDispatch* vk =
        vk::vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(nullptr, vk);

    FeatureSet vkFeatures;
    vkFeatures.GlDirectMem.setEnabled(true);
    vkFeatures.VulkanSnapshots.setEnabled(false);
    auto vkEmu = vk::VkEmulation::create(vk, {}, vkFeatures);
    ASSERT_NE(nullptr, vkEmu);
    vk::VkDecoderGlobalState::initialize(vkEmu.get());
    struct VkStateGuard {
        ~VkStateGuard() { vk::VkDecoderGlobalState::reset(); }
    } vkStateGuard;
    vk::VkDecoderGlobalState* vkState = vk::VkDecoderGlobalState::get();
    ASSERT_NE(nullptr, vkState);

    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "com.example.blocking",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "test",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    gfxstream::base::BumpPool pool;
    VkInstance boxedInst = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, vkState->on_vkCreateInstance(&pool, vk::kInvalidSnapshotApiCallHandle,
                                                       &ci, nullptr, &boxedInst));
    ASSERT_NE(VK_NULL_HANDLE, boxedInst);

    // First onSave() must fail BEFORE mutating GL preSave state or writing stream bytes.
    {
        MemStream failedStream;
        auto saver = std::make_shared<InMemoryTextureSaverLoader>();
        EXPECT_FALSE(mFb->onSave(&failedStream, saver));
        EXPECT_EQ(0u, failedStream.writtenSize());
    }

    // Close the blocking Vulkan instance and retry onSave(); ShareGroup::preSave() must
    // still observe m_saveStage == Empty and succeed cleanly.
    vkState->on_vkDestroyInstance(&pool, vk::kInvalidSnapshotApiCallHandle, boxedInst, nullptr);
    {
        MemStream retryStream;
        auto saver = std::make_shared<InMemoryTextureSaverLoader>();
        EXPECT_TRUE(mFb->onSave(&retryStream, saver));
        EXPECT_GT(retryStream.writtenSize(), 0u);
    }

    EXPECT_TRUE(mFb->bindContext(0, 0, 0));
    mFb->destroyEmulatedEglContext(ctx);
    mFb->destroyEmulatedEglWindowSurface(surf);
}

TEST_F(FrameBufferTest, SetProcessResourcesRoutesPendingNameThroughVkDecoderGlobalState) {
    vk::VulkanDispatch* vk =
        vk::vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    ASSERT_NE(nullptr, vk);

    FeatureSet vkFeatures;
    vkFeatures.GlDirectMem.setEnabled(true);
    vkFeatures.VulkanSnapshots.setEnabled(true);
    auto vkEmu = vk::VkEmulation::create(vk, {}, vkFeatures);
    ASSERT_NE(nullptr, vkEmu);
    vk::VkDecoderGlobalState::initialize(vkEmu.get());
    struct VkStateGuard {
        ~VkStateGuard() { vk::VkDecoderGlobalState::reset(); }
    } vkStateGuard;
    vk::VkDecoderGlobalState* vkState = vk::VkDecoderGlobalState::get();
    ASSERT_NE(nullptr, vkState);

    RenderThreadInfo* tInfo = RenderThreadInfo::get();
    ASSERT_NE(nullptr, tInfo);
    tInfo->m_vkInfo.emplace();
    struct ResetThreadInfoGuard {
        RenderThreadInfo* info;
        ~ResetThreadInfoGuard() {
            info->setProcessResources(nullptr);
            info->m_processName.reset();
            info->setPuid(0);
            info->m_vkInfo.reset();
        }
    } resetThreadInfoGuard{tInfo};

    gfxstream::base::BumpPool pool;

    // 1. Pending protected name ("surfaceflinger") must NOT overwrite a non-snapshottable
    //    pApplicationName fallback when attaching ProcessResources.
    std::shared_ptr<ProcessResources> procFallback = ProcessResources::create();
    tInfo->setPuid(101);
    tInfo->m_processName.reset();
    tInfo->setProcessResources(procFallback);
    VkApplicationInfo deqpAppInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "com.drawelements.deqp",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "test",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo deqpCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &deqpAppInfo,
    };
    VkInstance instFallback = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, vkState->on_vkCreateInstance(&pool, vk::kInvalidSnapshotApiCallHandle,
                                                       &deqpCi, nullptr, &instFallback));
    ASSERT_FALSE(procFallback->isSnapshottable());
    ASSERT_EQ(std::optional<std::string>("com.drawelements.deqp"), procFallback->getProcessName());

    // Simulate another thread (with pending protected m_processName) attaching procFallback.
    tInfo->setProcessResources(nullptr);
    tInfo->m_processName = "surfaceflinger";
    tInfo->setProcessResources(procFallback);
    EXPECT_EQ(std::optional<std::string>("com.drawelements.deqp"), procFallback->getProcessName());
    {
        auto unsupported = vkState->getNonSnapshottableVulkanApps();
        ASSERT_EQ(1u, unsupported.size());
        EXPECT_EQ("com.drawelements.deqp", unsupported[0].packageName);
    }
    vkState->on_vkDestroyInstance(&pool, vk::kInvalidSnapshotApiCallHandle, instFallback, nullptr);

    // 2. Pending deny-listed name attaching to a ProcessResources that already has a
    //    snapshottable VkInstance must retroactively mark it non-snapshottable.
    std::shared_ptr<ProcessResources> procLateDeny = ProcessResources::create();
    tInfo->setPuid(102);
    tInfo->m_processName.reset();
    tInfo->setProcessResources(procLateDeny);
    VkApplicationInfo benignAppInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "BenignApp",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "test",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo benignCi = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &benignAppInfo,
    };
    VkInstance instLateDeny = VK_NULL_HANDLE;
    ASSERT_EQ(VK_SUCCESS, vkState->on_vkCreateInstance(&pool, vk::kInvalidSnapshotApiCallHandle,
                                                       &benignCi, nullptr, &instLateDeny));
    ASSERT_TRUE(procLateDeny->isSnapshottable());
    ASSERT_TRUE(vkState->getNonSnapshottableVulkanApps().empty());

    tInfo->setProcessResources(nullptr);
    tInfo->m_processName = "com.drawelements.deqp";
    tInfo->setProcessResources(procLateDeny);
    EXPECT_FALSE(procLateDeny->isSnapshottable());
    {
        auto unsupported = vkState->getNonSnapshottableVulkanApps();
        ASSERT_EQ(1u, unsupported.size());
        EXPECT_EQ(102u, unsupported[0].contextId);
        EXPECT_EQ("com.drawelements.deqp", unsupported[0].packageName);
    }
    vkState->on_vkDestroyInstance(&pool, vk::kInvalidSnapshotApiCallHandle, instLateDeny, nullptr);
}

class FrameBufferEmulationGlImportTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue())
            << "Failed to configure graphics test environment!";
    }

    void SetUp() override {
        if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver() ||
            !gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
            GTEST_SKIP() << "Skipping GL+Vulkan interop import test without GLES+Vulkan drivers.";
        }
        gfxstream::base::setEnvironmentVariable("ANDROID_EMU_HEADLESS", "1");
    }

    void TearDown() override {
        if (mFb) {
            FrameBuffer::finalize();
            mFb = nullptr;
        }
    }

    FrameBuffer* mFb = nullptr;
};

TEST_F(FrameBufferEmulationGlImportTest, ImportsBufferAndColorBufferWithEmulationGlActive) {
    constexpr int kWidth = 16;
    constexpr int kHeight = 16;
    FeatureSet features = {};
    features.Vulkan.setEnabled(true);
    features.GuestVulkanOnly.setEnabled(false);
    features.HostComposition.setEnabled(true);
    features.Surfaceless.setEnabled(true);
    features.EglOnEgl.setEnabled(!shouldUseHostGpu());

    ASSERT_TRUE(FrameBuffer::initialize(kWidth, kHeight, features, /*useSubWindow=*/false));
    mFb = FrameBuffer::getFB();
    ASSERT_NE(nullptr, mFb);
    ASSERT_TRUE(mFb->hasEmulationGl());
    ASSERT_TRUE(mFb->hasEmulationVk());

    // Create a peer VkEmulation representing an isolated Vulkan worker process.
    vk::VulkanDispatch* vkDispatch = vk::vkDispatch(/*forTesting=*/false);
    ASSERT_NE(nullptr, vkDispatch);
    FeatureSet workerFeatures = {};
    workerFeatures.Vulkan.setEnabled(true);
    workerFeatures.GuestVulkanOnly.setEnabled(true);
    auto peerVk = vk::VkEmulation::create(vkDispatch, /*globalState=*/nullptr, workerFeatures);
    ASSERT_NE(nullptr, peerVk);
    vk::VkEmulation::Features peerVkFeatures = {};
    peerVkFeatures.guestVulkanOnly = true;
    peerVk->initFeatures(std::move(peerVkFeatures));

    // Export a Buffer from the peer VkEmulation and import it into FrameBuffer with EmulationGl.
    constexpr uint64_t kBufSize = 4096;
    constexpr HandleType kPeerBuf = 700;
    constexpr HandleType kImportedBuf = 701;
    ASSERT_TRUE(peerVk->setupVkBuffer(kBufSize, kPeerBuf, /*vulkanOnly=*/true,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
    auto bufHandleOpt = peerVk->dupBufferExtMemoryHandle(kPeerBuf);
    if (!bufHandleOpt) {
        peerVk->teardownVkBuffer(kPeerBuf);
        GTEST_SKIP() << "Host Vulkan driver does not export external memory handles.";
    }
    VkDeviceSize bufAllocSize = 0;
    uint32_t bufMemType = 0;
    ASSERT_TRUE(peerVk->getBufferAllocationInfo(kPeerBuf, &bufAllocSize, &bufMemType, nullptr));
    const VulkanInfo bufVkInfo = peerVk->getVulkanInfo(bufMemType);

    std::vector<uint8_t> bufWritten(kBufSize, 0x5A);
    ASSERT_TRUE(peerVk->updateBufferFromBytes(kPeerBuf, 0, kBufSize, bufWritten.data()));

    struct stream_renderer_handle bufImportHandle = {
        .os_handle = bufHandleOpt->handle,
        .handle_type = bufHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data bufImportData = {};
    bufImportData.flags = STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    bufImportData.size = static_cast<uint32_t>(bufAllocSize);
    bufImportData.info_vulkan.memory_index = bufVkInfo.memoryIndex;
    std::memcpy(bufImportData.info_vulkan.device_id.device_uuid, bufVkInfo.deviceUUID,
                VK_UUID_SIZE);
    std::memcpy(bufImportData.info_vulkan.device_id.driver_uuid, bufVkInfo.driverUUID,
                VK_UUID_SIZE);

    ASSERT_TRUE(mFb->importBuffer(kImportedBuf, &bufImportHandle, &bufImportData));
    std::vector<uint8_t> bufReadBack(kBufSize, 0x00);
    EXPECT_TRUE(mFb->readBuffer(kImportedBuf, 0, kBufSize, bufReadBack.data()));
    EXPECT_EQ(bufWritten, bufReadBack);

    // Parent writes via updateBuffer() must reach the peer's backing.
    std::vector<uint8_t> bufUpdated(kBufSize, 0xA5);
    EXPECT_TRUE(mFb->updateBuffer(kImportedBuf, 0, kBufSize, bufUpdated.data()));
    std::vector<uint8_t> peerBufReadBack(kBufSize, 0x00);
    EXPECT_TRUE(peerVk->readBufferToBytes(kPeerBuf, 0, kBufSize, peerBufReadBack.data()));
    EXPECT_EQ(bufUpdated, peerBufReadBack);

    mFb->closeBuffer(kImportedBuf);
    peerVk->teardownVkBuffer(kPeerBuf);

    // Export a ColorBuffer from the peer VkEmulation and import it into FrameBuffer with
    // EmulationGl active.
    constexpr HandleType kPeerCb = 702;
    constexpr HandleType kImportedCb = 703;
    ASSERT_TRUE(peerVk->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8A8_UNORM,
                                            kPeerCb, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    auto cbHandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerCb);
    ASSERT_TRUE(cbHandleOpt.has_value());
    VkDeviceSize cbAllocSize = 0;
    uint32_t cbMemType = 0;
    ASSERT_TRUE(
        peerVk->getColorBufferAllocationInfo(kPeerCb, &cbAllocSize, &cbMemType, nullptr, nullptr));
    const VulkanInfo cbVkInfo = peerVk->getVulkanInfo(cbMemType);

    std::vector<uint8_t> cbWritten(static_cast<size_t>(kWidth) * kHeight * 4);
    for (size_t i = 0; i < cbWritten.size(); ++i) {
        cbWritten[i] = static_cast<uint8_t>((i * 29u + 5u) & 0xFFu);
    }
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerCb, cbWritten));

    struct stream_renderer_handle cbImportHandle = {
        .os_handle = cbHandleOpt->handle,
        .handle_type = cbHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data cbImportData = {};
    cbImportData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    cbImportData.size = static_cast<uint32_t>(cbAllocSize);
    cbImportData.info_3d.width = kWidth;
    cbImportData.info_3d.height = kHeight;
    cbImportData.info_3d.drm_fourcc = DRM_FORMAT_ABGR8888;
    cbImportData.info_vulkan.memory_index = cbVkInfo.memoryIndex;
    std::memcpy(cbImportData.info_vulkan.device_id.device_uuid, cbVkInfo.deviceUUID, VK_UUID_SIZE);
    std::memcpy(cbImportData.info_vulkan.device_id.driver_uuid, cbVkInfo.driverUUID, VK_UUID_SIZE);

    ASSERT_TRUE(mFb->importColorBuffer(kImportedCb, &cbImportHandle, &cbImportData));
    ASSERT_EQ(0, mFb->openColorBuffer(kImportedCb));

    std::vector<uint8_t> cbReadBack(cbWritten.size(), 0x00);
    ASSERT_TRUE(mFb->readColorBuffer(kImportedCb, 0, 0, kWidth, kHeight,
                                     GfxstreamFormat::R8G8B8A8_UNORM, cbReadBack.data(),
                                     cbReadBack.size()));
    EXPECT_EQ(cbWritten, cbReadBack);

    // Parent updateColorBuffer() must propagate back into the shared Vulkan backing.
    std::vector<uint8_t> cbUpdated(cbWritten.size());
    for (size_t i = 0; i < cbUpdated.size(); ++i) {
        cbUpdated[i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
    }
    ASSERT_TRUE(mFb->updateColorBuffer(kImportedCb, 0, 0, kWidth, kHeight,
                                       GfxstreamFormat::R8G8B8A8_UNORM, cbUpdated.data()));
    std::vector<uint8_t> peerCbReadBack;
    ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerCb, &peerCbReadBack));
    EXPECT_EQ(cbUpdated, peerCbReadBack);

    // Exercise unshared imported ColorBuffer synchronization paths using R8G8B8_UNORM (which
    // VkEmulation promotes to 4-bpp RGBA8 while ColorBufferGl uses 3-bpp RGB8, forcing the
    // unshared flushFromVk/invalidateForVk path and exercising RGBA<->RGB conversion).
    constexpr HandleType kPeerRgbCb = 704;
    constexpr HandleType kImportedRgbCb = 705;
    ASSERT_TRUE(peerVk->createVkColorBuffer(kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM,
                                            kPeerRgbCb, /*vulkanOnly=*/true,
                                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
    auto rgbHandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerRgbCb);
    ASSERT_TRUE(rgbHandleOpt.has_value());
    VkDeviceSize rgbAllocSize = 0;
    uint32_t rgbMemType = 0;
    ASSERT_TRUE(peerVk->getColorBufferAllocationInfo(kPeerRgbCb, &rgbAllocSize, &rgbMemType,
                                                     nullptr, nullptr));
    const VulkanInfo rgbVkInfo = peerVk->getVulkanInfo(rgbMemType);

    std::vector<uint8_t> rgbInitial(static_cast<size_t>(kWidth) * kHeight * 3);
    for (size_t i = 0; i < rgbInitial.size(); ++i) {
        rgbInitial[i] = static_cast<uint8_t>((i * 7u + 13u) & 0xFFu);
    }
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerRgbCb, rgbInitial));

    struct stream_renderer_handle rgbImportHandle = {
        .os_handle = rgbHandleOpt->handle,
        .handle_type = rgbHandleOpt->streamHandleType,
    };
    struct stream_renderer_import_data rgbImportData = {};
    rgbImportData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
    rgbImportData.size = static_cast<uint32_t>(rgbAllocSize);
    rgbImportData.info_3d.width = kWidth;
    rgbImportData.info_3d.height = kHeight;
    rgbImportData.info_3d.drm_fourcc = DRM_FORMAT_BGR888;
    rgbImportData.info_vulkan.memory_index = rgbVkInfo.memoryIndex;
    std::memcpy(rgbImportData.info_vulkan.device_id.device_uuid, rgbVkInfo.deviceUUID,
                VK_UUID_SIZE);
    std::memcpy(rgbImportData.info_vulkan.device_id.driver_uuid, rgbVkInfo.driverUUID,
                VK_UUID_SIZE);

    ASSERT_TRUE(mFb->importColorBuffer(kImportedRgbCb, &rgbImportHandle, &rgbImportData));
    ASSERT_EQ(0, mFb->openColorBuffer(kImportedRgbCb));

    // Initial read after import must preserve 3-bpp RGB pixels cleanly without 4-bpp corruption.
    std::vector<uint8_t> rgbReadBack(rgbInitial.size(), 0x00);
    ASSERT_TRUE(mFb->readColorBuffer(kImportedRgbCb, 0, 0, kWidth, kHeight,
                                     GfxstreamFormat::R8G8B8_UNORM, rgbReadBack.data(),
                                     rgbReadBack.size()));
    EXPECT_EQ(rgbInitial, rgbReadBack);

    // Post-import peer mutation must be observed by readToBytes(), readToBytesScaled(),
    // invalidateForGl(), and partial-region updateFromBytes().
    std::vector<uint8_t> rgbPeerMutated(rgbInitial.size(), 0x42);
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerRgbCb, rgbPeerMutated));
    std::fill(rgbReadBack.begin(), rgbReadBack.end(), 0x00);
    ASSERT_TRUE(mFb->readColorBuffer(kImportedRgbCb, 0, 0, kWidth, kHeight,
                                     GfxstreamFormat::R8G8B8_UNORM, rgbReadBack.data(),
                                     rgbReadBack.size()));
    EXPECT_EQ(rgbPeerMutated, rgbReadBack);

    std::vector<uint8_t> rgbPeerMutated2(rgbInitial.size(), 0x6C);
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerRgbCb, rgbPeerMutated2));
    auto rgbCbRef = mFb->findColorBuffer(kImportedRgbCb);
    ASSERT_NE(rgbCbRef, nullptr);
    std::vector<uint8_t> scaledReadBack(static_cast<size_t>(kWidth) * kHeight * 4, 0x00);
    rgbCbRef->readToBytesScaled(kWidth, kHeight, 0, Rect{{0, 0}, {kWidth, kHeight}},
                                GfxstreamFormat::R8G8B8A8_UNORM, scaledReadBack.data(),
                                std::nullopt);
    for (int i = 0; i < kWidth * kHeight; ++i) {
        EXPECT_EQ(scaledReadBack[i * 4 + 0], 0x6C);
        EXPECT_EQ(scaledReadBack[i * 4 + 1], 0x6C);
        EXPECT_EQ(scaledReadBack[i * 4 + 2], 0x6C);
    }

    // invalidateForGl() must pull post-import peer mutations into the unshared GL texture.
    std::vector<uint8_t> rgbPeerMutated3(rgbInitial.size(), 0x91);
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerRgbCb, rgbPeerMutated3));
    EXPECT_TRUE(mFb->invalidateColorBufferForGl(kImportedRgbCb));
    ASSERT_NE(rgbCbRef->getColorBufferGl(), nullptr);
    std::vector<uint8_t> glContents;
    ASSERT_TRUE(rgbCbRef->getColorBufferGl()->readContents(&glContents));
    EXPECT_EQ(rgbPeerMutated3, glContents);

    // Partial-region updateColorBuffer() after a peer mutation must pull the peer's bytes into
    // the uncovered bottom half before applying the top-half write and flushing back to Vulkan.
    std::vector<uint8_t> rgbPeerMutated4(rgbInitial.size(), 0x33);
    ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerRgbCb, rgbPeerMutated4));
    std::vector<uint8_t> rgbTopPatch(static_cast<size_t>(kWidth) * (kHeight / 2) * 3, 0xCC);
    ASSERT_TRUE(mFb->updateColorBuffer(kImportedRgbCb, 0, 0, kWidth, kHeight / 2,
                                       GfxstreamFormat::R8G8B8_UNORM, rgbTopPatch.data()));
    std::vector<uint8_t> peerRgbAfterPartial;
    ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerRgbCb, &peerRgbAfterPartial));
    const size_t kRgbPixels = static_cast<size_t>(kWidth) * kHeight;
    ASSERT_TRUE(peerRgbAfterPartial.size() == kRgbPixels * 3 ||
                peerRgbAfterPartial.size() == kRgbPixels * 4)
        << "Unexpected R8G8B8 readback size: " << peerRgbAfterPartial.size();
    const size_t peerRgbBpp = peerRgbAfterPartial.size() / kRgbPixels;
    for (int y = 0; y < kHeight; ++y) {
        const uint8_t expected = (y < kHeight / 2) ? 0xCC : 0x33;
        for (int x = 0; x < kWidth; ++x) {
            const size_t off = (static_cast<size_t>(y) * kWidth + x) * peerRgbBpp;
            EXPECT_EQ(peerRgbAfterPartial[off + 0], expected);
            EXPECT_EQ(peerRgbAfterPartial[off + 1], expected);
            EXPECT_EQ(peerRgbAfterPartial[off + 2], expected);
        }
    }

    // Exercise readYuvToBytes() post-import peer mutation visibility on an unshared NV12
    // imported ColorBuffer when the Vulkan device supports NV12.
    if (peerVk->isFormatSupported(GfxstreamFormat::NV12)) {
        constexpr HandleType kPeerYuvCb = 706;
        constexpr HandleType kImportedYuvCb = 707;
        ASSERT_TRUE(peerVk->createVkColorBuffer(
            kWidth, kHeight, GfxstreamFormat::NV12, kPeerYuvCb, /*vulkanOnly=*/true,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
        auto yuvHandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerYuvCb);
        ASSERT_TRUE(yuvHandleOpt.has_value());
        VkDeviceSize yuvAllocSize = 0;
        uint32_t yuvMemType = 0;
        ASSERT_TRUE(peerVk->getColorBufferAllocationInfo(kPeerYuvCb, &yuvAllocSize, &yuvMemType,
                                                         nullptr, nullptr));
        const VulkanInfo yuvVkInfo = peerVk->getVulkanInfo(yuvMemType);

        const size_t nv12Bytes = static_cast<size_t>(kWidth) * kHeight * 3 / 2;
        std::vector<uint8_t> yuvInitial(nv12Bytes, 0x20);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerYuvCb, yuvInitial));

        struct stream_renderer_handle yuvImportHandle = {
            .os_handle = yuvHandleOpt->handle,
            .handle_type = yuvHandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data yuvImportData = {};
        yuvImportData.flags =
            STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
        yuvImportData.size = static_cast<uint32_t>(yuvAllocSize);
        yuvImportData.info_3d.width = kWidth;
        yuvImportData.info_3d.height = kHeight;
        yuvImportData.info_3d.drm_fourcc = DRM_FORMAT_NV12;
        yuvImportData.info_vulkan.memory_index = yuvVkInfo.memoryIndex;
        std::memcpy(yuvImportData.info_vulkan.device_id.device_uuid, yuvVkInfo.deviceUUID,
                    VK_UUID_SIZE);
        std::memcpy(yuvImportData.info_vulkan.device_id.driver_uuid, yuvVkInfo.driverUUID,
                    VK_UUID_SIZE);

        ASSERT_TRUE(mFb->importColorBuffer(kImportedYuvCb, &yuvImportHandle, &yuvImportData));
        ASSERT_EQ(0, mFb->openColorBuffer(kImportedYuvCb));

        std::vector<uint8_t> yuvPeerMutated(nv12Bytes, 0x78);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerYuvCb, yuvPeerMutated));
        std::vector<uint8_t> yuvReadBack(nv12Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBufferYUV(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                            yuvReadBack.data(),
                                            static_cast<uint32_t>(yuvReadBack.size())));
        EXPECT_EQ(yuvPeerMutated, yuvReadBack);

        // Full-frame updateColorBuffer() on an unshared imported NV12 ColorBuffer updates the
        // shared Vulkan backing directly so peer processes see the new bytes, even when
        // glGetTexImage is unavailable.
        auto yuvCbRef = mFb->findColorBuffer(kImportedYuvCb);
        ASSERT_NE(yuvCbRef, nullptr);
        ASSERT_NE(yuvCbRef->getColorBufferGl(), nullptr);
        {
            struct ScopedNullGetTexImage {
                decltype(gl::s_gles2.glGetTexImage) saved;
                ScopedNullGetTexImage() : saved(gl::s_gles2.glGetTexImage) {
                    gl::s_gles2.glGetTexImage = nullptr;
                }
                ~ScopedNullGetTexImage() { gl::s_gles2.glGetTexImage = saved; }
            } nullGetTexImage;

            ASSERT_FALSE(yuvCbRef->getColorBufferGl()->canReadYuvContents());

            std::vector<uint8_t> yuvHostUpdated(nv12Bytes, 0x5A);
            ASSERT_TRUE(mFb->updateColorBuffer(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                               GfxstreamFormat::NV12, yuvHostUpdated.data()));
            std::vector<uint8_t> peerYuvReadBack;
            ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerYuvCb, &peerYuvReadBack));
            ASSERT_GE(peerYuvReadBack.size(), nv12Bytes);
            EXPECT_EQ(0, std::memcmp(peerYuvReadBack.data(), yuvHostUpdated.data(), nv12Bytes));

            // Legacy goldfish gralloc callers pass R8G8B8A8_UNORM with full-frame YUV payloads
            // (matching ColorBufferGl::subUpdate()); verify this succeeds and syncs to Vulkan even
            // when glGetTexImage is unavailable.
            std::vector<uint8_t> yuvLegacyUpdated(nv12Bytes, 0x88);
            ASSERT_TRUE(mFb->updateColorBuffer(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                               GfxstreamFormat::R8G8B8A8_UNORM,
                                               yuvLegacyUpdated.data()));
            std::vector<uint8_t> peerYuvAfterLegacy;
            ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerYuvCb, &peerYuvAfterLegacy));
            ASSERT_GE(peerYuvAfterLegacy.size(), nv12Bytes);
            EXPECT_EQ(0,
                      std::memcmp(peerYuvAfterLegacy.data(), yuvLegacyUpdated.data(), nv12Bytes));

            // Partial-rect and non-alias mismatched-format YUV updates when glGetTexImage is
            // unavailable must be rejected cleanly without poisoning mGlTexDirty for subsequent
            // VK-to-GL reads.
            std::vector<uint8_t> partialYuv(nv12Bytes, 0x99);
            EXPECT_FALSE(mFb->updateColorBuffer(kImportedYuvCb, 0, 0, kWidth / 2, kHeight / 2,
                                                GfxstreamFormat::NV12, partialYuv.data()));
            std::vector<uint8_t> mismatchedRgb565(static_cast<size_t>(kWidth) * kHeight * 2, 0x77);
            EXPECT_FALSE(mFb->updateColorBuffer(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                                GfxstreamFormat::R5G6B5_UNORM,
                                                mismatchedRgb565.data()));

            std::vector<uint8_t> yuvPeerAfterReject(nv12Bytes, 0x6C);
            ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerYuvCb, yuvPeerAfterReject));
            std::vector<uint8_t> yuvReadAfterReject(nv12Bytes, 0x00);
            ASSERT_TRUE(mFb->readColorBufferYUV(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                                yuvReadAfterReject.data(),
                                                static_cast<uint32_t>(yuvReadAfterReject.size())));
            EXPECT_EQ(yuvPeerAfterReject, yuvReadAfterReject);

            // flushColorBufferFromGl() when glGetTexImage is unavailable must also avoid
            // poisoning mGlTexDirty so subsequent reads still succeed.
            EXPECT_FALSE(mFb->flushColorBufferFromGl(kImportedYuvCb));
            std::vector<uint8_t> yuvReadAfterFlush(nv12Bytes, 0x00);
            ASSERT_TRUE(mFb->readColorBufferYUV(kImportedYuvCb, 0, 0, kWidth, kHeight,
                                                yuvReadAfterFlush.data(),
                                                static_cast<uint32_t>(yuvReadAfterFlush.size())));
            EXPECT_EQ(yuvPeerAfterReject, yuvReadAfterFlush);

            // Pre-export full-frame YUV updateColorBuffer() when glGetTexImage is unavailable must
            // sync directly to Vulkan without poisoning mGlTexDirty, so subsequent
            // exportColorBuffer() and readColorBufferYUV() both succeed.
            constexpr HandleType kPreExportYuvCb = 710;
            ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(
                kWidth, kHeight, GfxstreamFormat::NV12, kPreExportYuvCb));
            ASSERT_EQ(0, mFb->openColorBuffer(kPreExportYuvCb));
            std::vector<uint8_t> preExportYuv(nv12Bytes, 0x44);
            ASSERT_TRUE(mFb->updateColorBuffer(kPreExportYuvCb, 0, 0, kWidth, kHeight,
                                               GfxstreamFormat::NV12, preExportYuv.data()));
            EXPECT_TRUE(mFb->exportColorBuffer(kPreExportYuvCb).has_value());
            std::vector<uint8_t> preExportRead(nv12Bytes, 0x00);
            ASSERT_TRUE(mFb->readColorBufferYUV(kPreExportYuvCb, 0, 0, kWidth, kHeight,
                                                preExportRead.data(),
                                                static_cast<uint32_t>(preExportRead.size())));
            EXPECT_EQ(preExportYuv, preExportRead);
            mFb->closeColorBuffer(kPreExportYuvCb);
        }

        mFb->closeColorBuffer(kImportedYuvCb);
        peerVk->teardownVkColorBuffer(kPeerYuvCb);
    }

    // Exercise YV12 cross-process stride repacking between GL (16-byte chroma stride under
    // goldfish gralloc) and Vulkan (packed chroma stride) for non-32-aligned widths.
    if (peerVk->isFormatSupported(GfxstreamFormat::YV12)) {
        struct ScopedGralloc {
            GrallocImplementation saved;
            explicit ScopedGralloc(GrallocImplementation impl)
                : saved(get_gfxstream_guest_android_gralloc()) {
                set_gfxstream_guest_android_gralloc(impl);
            }
            ~ScopedGralloc() { set_gfxstream_guest_android_gralloc(saved); }
        } useGoldfishGralloc(GOLDFISH_GRALLOC);

        constexpr HandleType kPeerYv12Cb = 711;
        constexpr HandleType kImportedYv12Cb = 712;
        constexpr uint32_t kYv12W = 16;
        constexpr uint32_t kYv12H = 16;
        constexpr size_t glYStride = 16;
        constexpr size_t glCStride = 16;
        constexpr size_t glYv12Bytes = glYStride * kYv12H + 2 * glCStride * (kYv12H / 2);
        constexpr size_t vkYStride = kYv12W;
        constexpr size_t vkCStride = vkYStride / 2;
        constexpr size_t vkYv12Bytes = vkYStride * kYv12H + 2 * vkCStride * (kYv12H / 2);

        ASSERT_TRUE(peerVk->createVkColorBuffer(
            kYv12W, kYv12H, GfxstreamFormat::YV12, kPeerYv12Cb, /*vulkanOnly=*/true,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
        auto yv12HandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerYv12Cb);
        ASSERT_TRUE(yv12HandleOpt.has_value());
        VkDeviceSize yv12AllocSize = 0;
        uint32_t yv12MemType = 0;
        ASSERT_TRUE(peerVk->getColorBufferAllocationInfo(kPeerYv12Cb, &yv12AllocSize, &yv12MemType,
                                                         nullptr, nullptr));
        const VulkanInfo yv12VkInfo = peerVk->getVulkanInfo(yv12MemType);

        auto fillPlanar = [](uint32_t w, uint32_t h, size_t yStride, size_t cStride, uint8_t yVal,
                             uint8_t vVal, uint8_t uVal) {
            const size_t cH = h / 2;
            const size_t ySize = yStride * h;
            const size_t cSize = cStride * cH;
            std::vector<uint8_t> buf(ySize + 2 * cSize, 0x00);
            for (uint32_t row = 0; row < h; ++row) {
                std::memset(buf.data() + row * yStride, yVal, w);
            }
            for (size_t row = 0; row < cH; ++row) {
                std::memset(buf.data() + ySize + row * cStride, vVal, w / 2);
                std::memset(buf.data() + ySize + cSize + row * cStride, uVal, w / 2);
            }
            return buf;
        };

        const std::vector<uint8_t> vkYv12Initial =
            fillPlanar(kYv12W, kYv12H, vkYStride, vkCStride, 0x11, 0x22, 0x33);
        ASSERT_EQ(vkYv12Initial.size(), vkYv12Bytes);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerYv12Cb, vkYv12Initial));

        struct stream_renderer_handle yv12ImportHandle = {
            .os_handle = yv12HandleOpt->handle,
            .handle_type = yv12HandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data yv12ImportData = {};
        yv12ImportData.flags =
            STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
        yv12ImportData.size = static_cast<uint32_t>(yv12AllocSize);
        yv12ImportData.info_3d.width = kYv12W;
        yv12ImportData.info_3d.height = kYv12H;
        yv12ImportData.info_3d.drm_fourcc = DRM_FORMAT_YVU420;
        yv12ImportData.info_vulkan.memory_index = yv12VkInfo.memoryIndex;
        std::memcpy(yv12ImportData.info_vulkan.device_id.device_uuid, yv12VkInfo.deviceUUID,
                    VK_UUID_SIZE);
        std::memcpy(yv12ImportData.info_vulkan.device_id.driver_uuid, yv12VkInfo.driverUUID,
                    VK_UUID_SIZE);

        ASSERT_TRUE(mFb->importColorBuffer(kImportedYv12Cb, &yv12ImportHandle, &yv12ImportData));
        ASSERT_EQ(0, mFb->openColorBuffer(kImportedYv12Cb));

        // Compare active pixels across Y, V, and U planes without depending on undefined row
        // stride padding bytes.
        auto expectPlanar = [&](const std::vector<uint8_t>& buf, size_t yStride, size_t cStride,
                                uint8_t yVal, uint8_t vVal, uint8_t uVal) {
            const size_t ySize = yStride * kYv12H;
            const size_t cSize = cStride * (kYv12H / 2);
            ASSERT_EQ(buf.size(), ySize + 2 * cSize);
            for (uint32_t row = 0; row < kYv12H; ++row) {
                for (uint32_t col = 0; col < kYv12W; ++col) {
                    EXPECT_EQ(buf[row * yStride + col], yVal);
                }
            }
            for (uint32_t row = 0; row < kYv12H / 2; ++row) {
                for (uint32_t col = 0; col < kYv12W / 2; ++col) {
                    EXPECT_EQ(buf[ySize + row * cStride + col], vVal);
                    EXPECT_EQ(buf[ySize + cSize + row * cStride + col], uVal);
                }
            }
        };

        std::vector<uint8_t> glReadWithGetTexImage(glYv12Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBufferYUV(kImportedYv12Cb, 0, 0, kYv12W, kYv12H,
                                            glReadWithGetTexImage.data(),
                                            static_cast<uint32_t>(glReadWithGetTexImage.size())));
        expectPlanar(glReadWithGetTexImage, glYStride, glCStride, 0x11, 0x22, 0x33);

        // Exercise both VK -> GL fallback readback and GL -> VK direct update when glGetTexImage is
        // unavailable.
        {
            struct ScopedNullGetTexImage {
                decltype(gl::s_gles2.glGetTexImage) saved;
                ScopedNullGetTexImage() : saved(gl::s_gles2.glGetTexImage) {
                    gl::s_gles2.glGetTexImage = nullptr;
                }
                ~ScopedNullGetTexImage() { gl::s_gles2.glGetTexImage = saved; }
            } nullGetTexImage;

            std::vector<uint8_t> glReadNoGetTexImage(glYv12Bytes, 0x00);
            ASSERT_TRUE(mFb->readColorBufferYUV(kImportedYv12Cb, 0, 0, kYv12W, kYv12H,
                                                glReadNoGetTexImage.data(),
                                                static_cast<uint32_t>(glReadNoGetTexImage.size())));
            expectPlanar(glReadNoGetTexImage, glYStride, glCStride, 0x11, 0x22, 0x33);

            std::vector<uint8_t> glYv12Update =
                fillPlanar(kYv12W, kYv12H, glYStride, glCStride, 0x44, 0x55, 0x66);
            // Null pixels pointer and undersized caller buffer must be rejected cleanly.
            EXPECT_FALSE(mFb->updateColorBuffer(kImportedYv12Cb, 0, 0, kYv12W, kYv12H,
                                                GfxstreamFormat::YV12, nullptr, glYv12Bytes));
            EXPECT_FALSE(mFb->updateColorBuffer(kImportedYv12Cb, 0, 0, kYv12W, kYv12H,
                                                GfxstreamFormat::YV12, glYv12Update.data(),
                                                glYv12Bytes - 1));
            ASSERT_TRUE(mFb->updateColorBuffer(kImportedYv12Cb, 0, 0, kYv12W, kYv12H,
                                               GfxstreamFormat::YV12, glYv12Update.data(),
                                               glYv12Update.size()));
            std::vector<uint8_t> peerYv12Read;
            ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerYv12Cb, &peerYv12Read));
            expectPlanar(peerYv12Read, vkYStride, vkCStride, 0x44, 0x55, 0x66);
        }

        mFb->closeColorBuffer(kImportedYv12Cb);
        peerVk->teardownVkColorBuffer(kPeerYv12Cb);

        // Exporter-side pre-export YV12 ColorBuffer with glGetTexImage available must repack GL
        // stride layout to Vulkan layout inside invalidateForVkLocked() when exportColorBuffer()
        // flushes dirty GL state.
        constexpr HandleType kExporterYv12Cb = 713;
        ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(kYv12W, kYv12H, GfxstreamFormat::YV12,
                                                             kExporterYv12Cb));
        ASSERT_EQ(0, mFb->openColorBuffer(kExporterYv12Cb));
        std::vector<uint8_t> exporterGlYv12 =
            fillPlanar(kYv12W, kYv12H, glYStride, glCStride, 0x77, 0x88, 0x99);
        ASSERT_TRUE(mFb->updateColorBuffer(kExporterYv12Cb, 0, 0, kYv12W, kYv12H,
                                           GfxstreamFormat::R8G8B8A8_UNORM, exporterGlYv12.data()));
        EXPECT_TRUE(mFb->exportColorBuffer(kExporterYv12Cb).has_value());
        auto exporterYv12Ref = mFb->findColorBuffer(kExporterYv12Cb);
        ASSERT_NE(exporterYv12Ref, nullptr);
        ASSERT_NE(exporterYv12Ref->getColorBufferVk(), nullptr);
        std::vector<uint8_t> exporterVkYv12;
        ASSERT_TRUE(exporterYv12Ref->getColorBufferVk()->readToBytes(&exporterVkYv12));
        expectPlanar(exporterVkYv12, vkYStride, vkCStride, 0x77, 0x88, 0x99);
        mFb->closeColorBuffer(kExporterYv12Cb);
    }

    // Exporter-side unshared ColorBuffer (R8G8B8_UNORM) must flush dirty GL state on
    // exportBlob() and stay bidirectionally synced with peer-process Vulkan mutations.
    {
        constexpr HandleType kExporterRgbCb = 708;
        constexpr HandleType kPeerImportedRgbCb = 709;
        ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(
            kWidth, kHeight, GfxstreamFormat::R8G8B8_UNORM, kExporterRgbCb));
        ASSERT_EQ(0, mFb->openColorBuffer(kExporterRgbCb));
        // Updating a newly created R8G8B8_UNORM ColorBuffer with R8G8B8A8_UNORM (API 33-35 ranchu
        // gralloc RGBX path) must pack RGBA -> RGB instead of reformatting ColorBufferGl or
        // uploading GL_RGBA to a GL_RGB8 texture.
        std::vector<uint8_t> exporterRgbaProbe(static_cast<size_t>(kWidth) * kHeight * 4);
        for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            exporterRgbaProbe[i * 4 + 0] = 0x18;
            exporterRgbaProbe[i * 4 + 1] = 0x29;
            exporterRgbaProbe[i * 4 + 2] = 0x3A;
            exporterRgbaProbe[i * 4 + 3] = 0xFF;
        }
        ASSERT_TRUE(mFb->updateColorBuffer(kExporterRgbCb, 0, 0, kWidth, kHeight,
                                           GfxstreamFormat::R8G8B8A8_UNORM,
                                           exporterRgbaProbe.data(), exporterRgbaProbe.size()));
        auto exporterRgbCheck = mFb->findColorBuffer(kExporterRgbCb);
        ASSERT_NE(exporterRgbCheck, nullptr);
        ASSERT_NE(exporterRgbCheck->getColorBufferGl(), nullptr);
        EXPECT_EQ(exporterRgbCheck->getColorBufferGl()->getRequiredDataSize(),
                  static_cast<size_t>(kWidth) * kHeight * 3);
        std::vector<uint8_t> exporterRgbProbeRead(static_cast<size_t>(kWidth) * kHeight * 3, 0x00);
        ASSERT_TRUE(mFb->readColorBuffer(kExporterRgbCb, 0, 0, kWidth, kHeight,
                                         GfxstreamFormat::R8G8B8_UNORM, exporterRgbProbeRead.data(),
                                         exporterRgbProbeRead.size()));
        for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
            EXPECT_EQ(exporterRgbProbeRead[i * 3 + 0], 0x18);
            EXPECT_EQ(exporterRgbProbeRead[i * 3 + 1], 0x29);
            EXPECT_EQ(exporterRgbProbeRead[i * 3 + 2], 0x3A);
        }

        std::vector<uint8_t> exporterInitialRgb(static_cast<size_t>(kWidth) * kHeight * 3, 0x24);
        ASSERT_TRUE(mFb->updateColorBuffer(kExporterRgbCb, 0, 0, kWidth, kHeight,
                                           GfxstreamFormat::R8G8B8_UNORM,
                                           exporterInitialRgb.data()));
        auto exportedCbOpt = mFb->exportColorBuffer(kExporterRgbCb);
        ASSERT_TRUE(exportedCbOpt.has_value());
        ASSERT_TRUE(exportedCbOpt->vulkanInfoOpt.has_value());
        auto* cbDesc = std::get_if<gfxstream::base::ManagedDescriptor>(
            &exportedCbOpt->descriptorInfo.descriptor);
        ASSERT_NE(cbDesc, nullptr);
        const auto cbRawHandle = cbDesc->release();
        ASSERT_TRUE(cbRawHandle.has_value());
        const auto cbAllocSizeOpt =
            mFb->getVulkanAllocationSize(kExporterRgbCb, /*isColorBuffer=*/true);
        ASSERT_TRUE(cbAllocSizeOpt.has_value());
        struct stream_renderer_handle peerCbHandle = {
#ifdef _WIN32
            .os_handle = static_cast<int64_t>(reinterpret_cast<intptr_t>(*cbRawHandle)),
#else
            .os_handle = static_cast<int64_t>(*cbRawHandle),
#endif
            .handle_type = exportedCbOpt->descriptorInfo.streamHandleType,
        };
        struct stream_renderer_import_data peerCbData = {};
        peerCbData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO |
                           STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO |
                           STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
        peerCbData.size = *cbAllocSizeOpt;
        peerCbData.info_3d.width = kWidth;
        peerCbData.info_3d.height = kHeight;
        peerCbData.virgl_format = 66u;  // VIRGL_FORMAT_R8G8B8_UNORM
        peerCbData.info_vulkan.memory_index = exportedCbOpt->vulkanInfoOpt->memoryIndex;
        std::memcpy(peerCbData.info_vulkan.device_id.device_uuid,
                    exportedCbOpt->vulkanInfoOpt->deviceUUID, VK_UUID_SIZE);
        std::memcpy(peerCbData.info_vulkan.device_id.driver_uuid,
                    exportedCbOpt->vulkanInfoOpt->driverUUID, VK_UUID_SIZE);
        ASSERT_TRUE(peerVk->importColorBuffer(kPeerImportedRgbCb, &peerCbHandle, &peerCbData));

        // Peer must see the initial GL contents flushed to Vulkan on exportColorBuffer().
        std::vector<uint8_t> peerRgbInitial;
        ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerImportedRgbCb, &peerRgbInitial));
        const size_t kExportedRgbPixels = static_cast<size_t>(kWidth) * kHeight;
        ASSERT_TRUE(peerRgbInitial.size() == kExportedRgbPixels * 3 ||
                    peerRgbInitial.size() == kExportedRgbPixels * 4)
            << "Unexpected R8G8B8 readback size: " << peerRgbInitial.size();
        EXPECT_EQ(peerRgbInitial[0], 0x24);
        EXPECT_EQ(peerRgbInitial[1], 0x24);
        EXPECT_EQ(peerRgbInitial[2], 0x24);

        // Mutating in the peer must be visible through mFb->readColorBuffer() and
        // mFb->invalidateColorBufferForGl() on the exporter.
        std::vector<uint8_t> peerRgbMutated(exporterInitialRgb.size(), 0x9E);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerImportedRgbCb, peerRgbMutated));
        std::vector<uint8_t> exporterRgbRead(exporterInitialRgb.size(), 0x00);
        ASSERT_TRUE(mFb->readColorBuffer(kExporterRgbCb, 0, 0, kWidth, kHeight,
                                         GfxstreamFormat::R8G8B8_UNORM, exporterRgbRead.data(),
                                         exporterRgbRead.size()));
        EXPECT_EQ(exporterRgbRead, peerRgbMutated);

        std::vector<uint8_t> peerRgbMutated2(exporterInitialRgb.size(), 0x4B);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerImportedRgbCb, peerRgbMutated2));
        EXPECT_TRUE(mFb->invalidateColorBufferForGl(kExporterRgbCb));
        auto exporterCbRef = mFb->findColorBuffer(kExporterRgbCb);
        ASSERT_NE(exporterCbRef, nullptr);
        ASSERT_NE(exporterCbRef->getColorBufferGl(), nullptr);
        std::vector<uint8_t> exporterGlContents;
        ASSERT_TRUE(exporterCbRef->getColorBufferGl()->readContents(&exporterGlContents));
        EXPECT_EQ(exporterGlContents, peerRgbMutated2);

        // Post-export GL writes in the exporter must flush back to Vulkan so the peer sees them.
        std::vector<uint8_t> exporterUpdatedRgb(exporterInitialRgb.size(), 0xD7);
        ASSERT_TRUE(mFb->updateColorBuffer(kExporterRgbCb, 0, 0, kWidth, kHeight,
                                           GfxstreamFormat::R8G8B8_UNORM,
                                           exporterUpdatedRgb.data()));
        std::vector<uint8_t> peerRgbAfterExporterUpdate;
        ASSERT_TRUE(
            peerVk->readColorBufferToBytes(kPeerImportedRgbCb, &peerRgbAfterExporterUpdate));
        ASSERT_TRUE(peerRgbAfterExporterUpdate.size() == kExportedRgbPixels * 3 ||
                    peerRgbAfterExporterUpdate.size() == kExportedRgbPixels * 4)
            << "Unexpected R8G8B8 readback size: " << peerRgbAfterExporterUpdate.size();
        EXPECT_EQ(peerRgbAfterExporterUpdate[0], 0xD7);
        EXPECT_EQ(peerRgbAfterExporterUpdate[1], 0xD7);
        EXPECT_EQ(peerRgbAfterExporterUpdate[2], 0xD7);

        peerVk->teardownVkColorBuffer(kPeerImportedRgbCb);
        mFb->closeColorBuffer(kExporterRgbCb);
    }

    // Odd-width NV12 ColorBuffer must repack row strides between GL (unaligned width) and
    // Vulkan (2-pixel aligned width) without reading past the caller's GL-sized buffer.
    if (peerVk->isFormatSupported(GfxstreamFormat::NV12)) {
        constexpr HandleType kPeerOddNv12Cb = 714;
        constexpr HandleType kImportedOddNv12Cb = 715;
        constexpr uint32_t kOddW = 15;
        constexpr uint32_t kOddH = 16;
        constexpr size_t glYStride = kOddW;
        constexpr size_t glCStride = (kOddW / 2) * 2;
        constexpr size_t glOddNv12Bytes = glYStride * kOddH + glCStride * (kOddH / 2);
        constexpr size_t vkYStride = 16;
        constexpr size_t vkCStride = 16;

        ASSERT_TRUE(peerVk->createVkColorBuffer(
            kOddW, kOddH, GfxstreamFormat::NV12, kPeerOddNv12Cb, /*vulkanOnly=*/true,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
        auto oddHandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerOddNv12Cb);
        ASSERT_TRUE(oddHandleOpt.has_value());
        VkDeviceSize oddAllocSize = 0;
        uint32_t oddMemType = 0;
        ASSERT_TRUE(peerVk->getColorBufferAllocationInfo(kPeerOddNv12Cb, &oddAllocSize, &oddMemType,
                                                         nullptr, nullptr));
        const VulkanInfo oddVkInfo = peerVk->getVulkanInfo(oddMemType);

        auto fillSemiPlanar = [](uint32_t w, uint32_t h, size_t yStride, size_t cStride,
                                 uint8_t yVal, uint8_t uVal, uint8_t vVal) {
            const size_t ySize = yStride * h;
            const size_t cSize = cStride * (h / 2);
            std::vector<uint8_t> buf(ySize + cSize, 0x00);
            for (uint32_t row = 0; row < h; ++row) {
                std::memset(buf.data() + row * yStride, yVal, w);
            }
            for (uint32_t row = 0; row < h / 2; ++row) {
                for (uint32_t col = 0; col < w / 2; ++col) {
                    buf[ySize + row * cStride + col * 2 + 0] = uVal;
                    buf[ySize + row * cStride + col * 2 + 1] = vVal;
                }
            }
            return buf;
        };
        auto expectSemiPlanar = [&](const std::vector<uint8_t>& buf, size_t yStride, size_t cStride,
                                    uint8_t yVal, uint8_t uVal, uint8_t vVal) {
            const size_t ySize = yStride * kOddH;
            const size_t cSize = cStride * (kOddH / 2);
            ASSERT_EQ(buf.size(), ySize + cSize);
            for (uint32_t row = 0; row < kOddH; ++row) {
                for (uint32_t col = 0; col < kOddW; ++col) {
                    EXPECT_EQ(buf[row * yStride + col], yVal);
                }
            }
            for (uint32_t row = 0; row < kOddH / 2; ++row) {
                for (uint32_t col = 0; col < kOddW / 2; ++col) {
                    EXPECT_EQ(buf[ySize + row * cStride + col * 2 + 0], uVal);
                    EXPECT_EQ(buf[ySize + row * cStride + col * 2 + 1], vVal);
                }
            }
        };

        const std::vector<uint8_t> vkOddInit =
            fillSemiPlanar(kOddW, kOddH, vkYStride, vkCStride, 0x21, 0x32, 0x43);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerOddNv12Cb, vkOddInit));

        struct stream_renderer_handle oddImportHandle = {
            .os_handle = oddHandleOpt->handle,
            .handle_type = oddHandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data oddImportData = {};
        oddImportData.flags =
            STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
        oddImportData.size = static_cast<uint32_t>(oddAllocSize);
        oddImportData.info_3d.width = kOddW;
        oddImportData.info_3d.height = kOddH;
        oddImportData.info_3d.drm_fourcc = DRM_FORMAT_NV12;
        oddImportData.info_vulkan.memory_index = oddVkInfo.memoryIndex;
        std::memcpy(oddImportData.info_vulkan.device_id.device_uuid, oddVkInfo.deviceUUID,
                    VK_UUID_SIZE);
        std::memcpy(oddImportData.info_vulkan.device_id.driver_uuid, oddVkInfo.driverUUID,
                    VK_UUID_SIZE);

        ASSERT_TRUE(mFb->importColorBuffer(kImportedOddNv12Cb, &oddImportHandle, &oddImportData));
        ASSERT_EQ(0, mFb->openColorBuffer(kImportedOddNv12Cb));

        std::vector<uint8_t> glOddRead(glOddNv12Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBufferYUV(kImportedOddNv12Cb, 0, 0, kOddW, kOddH,
                                            glOddRead.data(),
                                            static_cast<uint32_t>(glOddRead.size())));
        expectSemiPlanar(glOddRead, glYStride, glCStride, 0x21, 0x32, 0x43);

        std::vector<uint8_t> glOddUpdate =
            fillSemiPlanar(kOddW, kOddH, glYStride, glCStride, 0x54, 0x65, 0x76);
        EXPECT_FALSE(mFb->updateColorBuffer(kImportedOddNv12Cb, 0, 0, kOddW, kOddH,
                                            GfxstreamFormat::NV12, glOddUpdate.data(),
                                            glOddNv12Bytes - 1));
        ASSERT_TRUE(mFb->updateColorBuffer(kImportedOddNv12Cb, 0, 0, kOddW, kOddH,
                                           GfxstreamFormat::NV12, glOddUpdate.data(),
                                           glOddUpdate.size()));
        std::vector<uint8_t> peerOddRead;
        ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerOddNv12Cb, &peerOddRead));
        expectSemiPlanar(peerOddRead, vkYStride, vkCStride, 0x54, 0x65, 0x76);

        mFb->closeColorBuffer(kImportedOddNv12Cb);
        peerVk->teardownVkColorBuffer(kPeerOddNv12Cb);
    }

    // NV21/P210 ColorBuffer imports with EmulationGl active must fall back to Vulkan-only
    // backing (avoiding GFXSTREAM_FATAL in YUVConverter::getYUVOffsets()) while keeping
    // FrameBuffer::isFormatSupported(P210) unchanged for VirtioGpuFrontend::fillCaps().
    EXPECT_EQ(mFb->isFormatSupported(GfxstreamFormat::P210),
              peerVk->isFormatSupported(GfxstreamFormat::P210));
    if (peerVk->isFormatSupported(GfxstreamFormat::NV21)) {
        constexpr HandleType kPeerNv21Cb = 716;
        constexpr HandleType kImportedNv21Cb = 717;
        ASSERT_TRUE(peerVk->createVkColorBuffer(
            kWidth, kHeight, GfxstreamFormat::NV21, kPeerNv21Cb, /*vulkanOnly=*/true,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, /*mipLevels=*/1));
        auto nv21HandleOpt = peerVk->dupColorBufferExtMemoryHandle(kPeerNv21Cb);
        ASSERT_TRUE(nv21HandleOpt.has_value());
        VkDeviceSize nv21AllocSize = 0;
        uint32_t nv21MemType = 0;
        ASSERT_TRUE(peerVk->getColorBufferAllocationInfo(kPeerNv21Cb, &nv21AllocSize, &nv21MemType,
                                                         nullptr, nullptr));
        const VulkanInfo nv21VkInfo = peerVk->getVulkanInfo(nv21MemType);

        const size_t nv21Bytes = static_cast<size_t>(kWidth) * kHeight * 3 / 2;
        std::vector<uint8_t> nv21Init(nv21Bytes, 0x33);
        ASSERT_TRUE(peerVk->updateColorBufferFromBytes(kPeerNv21Cb, nv21Init));

        struct stream_renderer_handle nv21ImportHandle = {
            .os_handle = nv21HandleOpt->handle,
            .handle_type = nv21HandleOpt->streamHandleType,
        };
        struct stream_renderer_import_data nv21ImportData = {};
        nv21ImportData.flags =
            STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_VULKAN_INFO;
        nv21ImportData.size = static_cast<uint32_t>(nv21AllocSize);
        nv21ImportData.info_3d.width = kWidth;
        nv21ImportData.info_3d.height = kHeight;
        nv21ImportData.info_3d.drm_fourcc = DRM_FORMAT_NV21;
        nv21ImportData.info_vulkan.memory_index = nv21VkInfo.memoryIndex;
        std::memcpy(nv21ImportData.info_vulkan.device_id.device_uuid, nv21VkInfo.deviceUUID,
                    VK_UUID_SIZE);
        std::memcpy(nv21ImportData.info_vulkan.device_id.driver_uuid, nv21VkInfo.driverUUID,
                    VK_UUID_SIZE);

        ASSERT_TRUE(mFb->importColorBuffer(kImportedNv21Cb, &nv21ImportHandle, &nv21ImportData));
        ASSERT_EQ(0, mFb->openColorBuffer(kImportedNv21Cb));
        auto importedNv21 = mFb->findColorBuffer(kImportedNv21Cb);
        ASSERT_NE(importedNv21, nullptr);
        EXPECT_EQ(importedNv21->getColorBufferGl(), nullptr);

        std::vector<uint8_t> nv21Read(nv21Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBufferYUV(kImportedNv21Cb, 0, 0, kWidth, kHeight, nv21Read.data(),
                                            static_cast<uint32_t>(nv21Read.size())));
        EXPECT_EQ(nv21Read[0], 0x33);
        EXPECT_EQ(nv21Read.back(), 0x33);

        std::vector<uint8_t> nv21Update(nv21Bytes, 0x66);
        ASSERT_TRUE(mFb->updateColorBuffer(kImportedNv21Cb, 0, 0, kWidth, kHeight,
                                           GfxstreamFormat::NV21, nv21Update.data(),
                                           nv21Update.size()));
        std::vector<uint8_t> peerNv21Read;
        ASSERT_TRUE(peerVk->readColorBufferToBytes(kPeerNv21Cb, &peerNv21Read));
        ASSERT_EQ(peerNv21Read.size(), nv21Bytes);
        EXPECT_EQ(peerNv21Read[0], 0x66);
        EXPECT_EQ(peerNv21Read.back(), 0x66);

        mFb->closeColorBuffer(kImportedNv21Cb);
        peerVk->teardownVkColorBuffer(kPeerNv21Cb);

        // Locally-created NV21 ColorBuffers with EmulationGl active must also route updates and
        // readbacks (both readColorBuffer and readColorBufferYUV) through mColorBufferVk instead
        // of reading an uninitialized GL texture or aborting in YUVConverter::getYUVOffsets().
        constexpr HandleType kLocalNv21Cb = 718;
        ASSERT_TRUE(mFb->createColorBufferWithResourceHandle(kWidth, kHeight, GfxstreamFormat::NV21,
                                                             kLocalNv21Cb));
        ASSERT_EQ(0, mFb->openColorBuffer(kLocalNv21Cb));
        std::vector<uint8_t> localNv21Write(nv21Bytes, 0x55);
        ASSERT_TRUE(mFb->updateColorBuffer(kLocalNv21Cb, 0, 0, kWidth, kHeight,
                                           GfxstreamFormat::NV21, localNv21Write.data(),
                                           localNv21Write.size()));
        std::vector<uint8_t> localNv21Read(nv21Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBuffer(kLocalNv21Cb, 0, 0, kWidth, kHeight, GfxstreamFormat::NV21,
                                         localNv21Read.data(), localNv21Read.size()));
        EXPECT_EQ(localNv21Read[0], 0x55);
        EXPECT_EQ(localNv21Read.back(), 0x55);
        std::vector<uint8_t> localNv21YuvRead(nv21Bytes, 0x00);
        ASSERT_TRUE(mFb->readColorBufferYUV(kLocalNv21Cb, 0, 0, kWidth, kHeight,
                                            localNv21YuvRead.data(),
                                            static_cast<uint32_t>(localNv21YuvRead.size())));
        EXPECT_EQ(localNv21YuvRead[0], 0x55);
        EXPECT_EQ(localNv21YuvRead.back(), 0x55);
        mFb->closeColorBuffer(kLocalNv21Cb);
    }

    mFb->closeColorBuffer(kImportedRgbCb);
    peerVk->teardownVkColorBuffer(kPeerRgbCb);
    mFb->closeColorBuffer(kImportedCb);
    peerVk->teardownVkColorBuffer(kPeerCb);
}

}  // namespace
}  // namespace host
}  // namespace gfxstream
