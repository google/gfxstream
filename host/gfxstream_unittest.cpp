// Copyright (C) 2020 The Android Open Source Project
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

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "frame_buffer.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/iostream.h"
#include "gfxstream/host/testing/OSWindow.h"
#include "gfxstream/system/System.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "virtgpu_gfxstream_protocol.h"
#include "virtio_gpu_format_utils.h"

using gfxstream::base::sleepMs;

class GfxStreamBackendTest : public ::testing::Test {
   private:
    static void sWriteFence(void* cookie, struct stream_renderer_fence* fence) {
        uint32_t current = *(uint32_t*)cookie;
        if (current < fence->fence_id) *(uint64_t*)(cookie) = fence->fence_id;
    }

   protected:
    uint32_t cookie;
    static const bool useWindow;
    std::vector<stream_renderer_param> streamRendererParams;
    std::vector<stream_renderer_param> minimumRequiredParams;
    static constexpr uint32_t width = 256;
    static constexpr uint32_t height = 256;
    static std::unique_ptr<OSWindow> window;
    static constexpr int rendererFlags = STREAM_RENDERER_FLAGS_USE_GLES_BIT;
    static constexpr int surfacelessFlags = STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT;

    GfxStreamBackendTest()
        : cookie(0),
          streamRendererParams{{STREAM_RENDERER_PARAM_USER_DATA,
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&cookie))},
                               {STREAM_RENDERER_PARAM_FENCE_CALLBACK,
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sWriteFence))},
                               {STREAM_RENDERER_PARAM_RENDERER_FLAGS, surfacelessFlags},
                               {STREAM_RENDERER_PARAM_WIN0_WIDTH, width},
                               {STREAM_RENDERER_PARAM_WIN0_HEIGHT, height}},
          minimumRequiredParams{{STREAM_RENDERER_PARAM_USER_DATA,
                                 static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&cookie))},
                                {STREAM_RENDERER_PARAM_FENCE_CALLBACK,
                                 static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sWriteFence))},
                                {STREAM_RENDERER_PARAM_RENDERER_FLAGS, surfacelessFlags}} {}

    static void SetUpTestSuite() {
        ASSERT_TRUE(gfxstream::testing::SetupGraphicsTestEnvironment());
        if (useWindow) {
            window.reset(CreateOSWindow());
        }
    }

    static void TearDownTestSuite() { window.reset(nullptr); }

    void SetUp() override {
        if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingGlesDriver()) {
            GTEST_SKIP() << "Skipping GLES test in gles_none test environment.";
        }
        gfxstream::base::setEnvironmentVariable("ANDROID_GFXSTREAM_EGL", "1");
        if (useWindow) {
            window->initialize("GfxStreamBackendTestWindow", width, height);
            window->setVisible(true);
            window->messageLoop();
        }
    }

    void TearDown() override {
        if (IsSkipped()) {
            return;
        }
        // Ensure background threads aren't mid-initialization.
        sleepMs(100);
        if (useWindow) {
            window->destroy();
        }
        stream_renderer_teardown();
    }
};

std::unique_ptr<OSWindow> GfxStreamBackendTest::window = nullptr;

const bool GfxStreamBackendTest::useWindow =
    gfxstream::base::getEnvironmentVariable("ANDROID_EMU_TEST_WITH_WINDOW") == "1";

TEST_F(GfxStreamBackendTest, Init) {
    stream_renderer_init(streamRendererParams.data(), streamRendererParams.size());
}

TEST_F(GfxStreamBackendTest, InitOpenGLWindow) {
    if (!useWindow) {
        return;
    }

    std::vector<stream_renderer_param> glParams = streamRendererParams;
    for (auto& param : glParams) {
        if (param.key == STREAM_RENDERER_PARAM_RENDERER_FLAGS) {
            param.value = rendererFlags;
        }
    }
    stream_renderer_init(glParams.data(), glParams.size());
    gfxstream_backend_setup_window(window->getFramebufferNativeWindow(), 0, 0, width, height, width,
                                   height);
}

TEST_F(GfxStreamBackendTest, SimpleFlush) {
    stream_renderer_init(streamRendererParams.data(), streamRendererParams.size());

    const uint32_t res_id = 8;
    struct stream_renderer_resource_create_args create_resource_args = {
        .handle = res_id,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED,
        .width = width,
        .height = height,
        .depth = 1,
        .array_size = 1,
        .last_level = 0,
        .nr_samples = 0,
        .flags = 0,
    };
    EXPECT_EQ(stream_renderer_resource_create(&create_resource_args, NULL, 0), 0);
    // R8G8B8A8 is used, so 4 bytes per pixel
    auto fb = std::make_unique<uint32_t[]>(width * height);
    EXPECT_NE(fb, nullptr);
    stream_renderer_flush(res_id);
}

TEST_F(GfxStreamBackendTest, ResourceSharingQueriesValidateArguments) {
    ASSERT_EQ(stream_renderer_init(streamRendererParams.data(), streamRendererParams.size()), 0);

    constexpr uint32_t kResId = 9;
    constexpr uint32_t kUnknownResId = 12345;
    struct stream_renderer_resource_create_args args = {
        .handle = kResId,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = 16,
        .height = 16,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&args, nullptr, 0), 0);

    uint64_t modifier = 0;
    EXPECT_EQ(stream_renderer_resource_get_modifier(kResId, nullptr), -EINVAL);
    EXPECT_EQ(stream_renderer_resource_get_modifier(kUnknownResId, &modifier), -EINVAL);
    uint64_t size = 0;
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kResId, nullptr), -EINVAL);
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kUnknownResId, &size), -EINVAL);

    // Syncing needs attached backing to copy into.
    EXPECT_EQ(stream_renderer_resource_sync_linear(kUnknownResId), -EINVAL);
    EXPECT_EQ(stream_renderer_resource_sync_linear(kResId), -EINVAL);

    std::vector<uint8_t> backing(16 * 16 * 4, 0);
    struct iovec iov = {.iov_base = backing.data(), .iov_len = backing.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kResId, &iov, 1), 0);
    EXPECT_EQ(stream_renderer_resource_sync_linear(kResId), 0);
    stream_renderer_resource_detach_iov(kResId, nullptr, nullptr);
    stream_renderer_resource_unref(kResId);
}

TEST_F(GfxStreamBackendTest, ResourceSyncLinearPreservesUncoveredPixelsAcrossPartialWrite) {
    ASSERT_EQ(stream_renderer_init(streamRendererParams.data(), streamRendererParams.size()), 0);

    constexpr uint32_t kWidth = 4;
    constexpr uint32_t kHeight = 4;
    constexpr uint32_t kResId = 10;
    struct stream_renderer_resource_create_args args = {
        .handle = kResId,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = kWidth,
        .height = kHeight,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&args, nullptr, 0), 0);

    // Populate the host ColorBuffer with 0xAA across all 4x4 pixels.
    std::vector<uint8_t> initialBacking(kWidth * kHeight * 4, 0xAA);
    struct iovec initialIov = {.iov_base = initialBacking.data(), .iov_len = initialBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kResId, &initialIov, 1), 0);
    struct stream_renderer_box fullBox = {0, 0, 0, kWidth, kHeight, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kResId, 0, 0, 0, 0, &fullBox, 0, &initialIov, 1),
              0);

    // Re-attach a zeroed backing so the frontend's mLinear cache is stale (all zeros)
    // relative to the 0xAA host ColorBuffer contents.
    stream_renderer_resource_detach_iov(kResId, nullptr, nullptr);
    std::vector<uint8_t> staleBacking(kWidth * kHeight * 4, 0x00);
    struct iovec staleIov = {.iov_base = staleBacking.data(), .iov_len = staleBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kResId, &staleIov, 1), 0);

    // Sync host contents into mLinear before a partial top-half (4x2) transfer_write_iov.
    ASSERT_EQ(stream_renderer_resource_sync_linear(kResId), 0);

    std::vector<uint8_t> patchBacking(kWidth * kHeight * 4, 0x55);
    struct iovec patchIov = {.iov_base = patchBacking.data(), .iov_len = patchBacking.size()};
    struct stream_renderer_box subBox = {0, 0, 0, kWidth, 2, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kResId, 0, 0, 0, 0, &subBox, 0, &patchIov, 1), 0);

    // Read back all 4x4 pixels: the top 2 rows must be 0x55 and the uncovered bottom 2 rows
    // must still be 0xAA (without sync_linear they would have been clobbered with 0x00 from
    // stale mLinear).
    std::vector<uint8_t> readback(kWidth * kHeight * 4, 0x00);
    struct iovec readIov = {.iov_base = readback.data(), .iov_len = readback.size()};
    ASSERT_EQ(stream_renderer_transfer_read_iov(kResId, 0, 0, 0, 0, &fullBox, 0, &readIov, 1), 0);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const uint8_t expected = (y < 2) ? 0x55 : 0xAA;
            const size_t offset = (y * kWidth + x) * 4;
            for (size_t c = 0; c < 4; ++c) {
                EXPECT_EQ(readback[offset + c], expected)
                    << "pixel (" << x << ", " << y << ") channel " << c;
            }
        }
    }

    stream_renderer_resource_detach_iov(kResId, nullptr, nullptr);
    stream_renderer_resource_unref(kResId);
}

TEST_F(GfxStreamBackendTest, ResourceSyncLinearForBufferPreservesUncoveredBytesAndPropagatesError) {
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
        GTEST_SKIP() << "Vulkan driver not provided in test environment.";
    }
    std::vector<stream_renderer_param> vkParams = streamRendererParams;
    for (auto& param : vkParams) {
        if (param.key == STREAM_RENDERER_PARAM_RENDERER_FLAGS) {
            param.value = STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT |
                          STREAM_RENDERER_FLAGS_USE_VK_BIT |
                          STREAM_RENDERER_FLAGS_VULKAN_NATIVE_SWAPCHAIN_BIT;
        }
    }
    ASSERT_EQ(stream_renderer_init(vkParams.data(), vkParams.size()), 0);

    constexpr uint32_t kSize = 64;
    constexpr uint32_t kBufId = 15;
    struct stream_renderer_resource_create_args args = {
        .handle = kBufId,
        .target = 0,  // PIPE_BUFFER
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_LINEAR,
        .width = kSize,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&args, nullptr, 0), 0);

    // Populate the host Vulkan Buffer with 0xAA across all 64 bytes.
    std::vector<uint8_t> initialBacking(kSize, 0xAA);
    struct iovec initialIov = {.iov_base = initialBacking.data(), .iov_len = initialBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kBufId, &initialIov, 1), 0);
    struct stream_renderer_box fullBox = {0, 0, 0, kSize, 1, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kBufId, 0, 0, 0, 0, &fullBox, 0, &initialIov, 1),
              0);

    // Re-attach a zeroed backing so the frontend's mLinear cache is stale (all zeros).
    stream_renderer_resource_detach_iov(kBufId, nullptr, nullptr);
    std::vector<uint8_t> staleBacking(kSize, 0x00);
    struct iovec staleIov = {.iov_base = staleBacking.data(), .iov_len = staleBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kBufId, &staleIov, 1), 0);

    // Sync host Buffer contents into mLinear before a partial [0, 32) write of 0x55.
    ASSERT_EQ(stream_renderer_resource_sync_linear(kBufId), 0);
    std::vector<uint8_t> patchBacking(kSize, 0x55);
    struct iovec patchIov = {.iov_base = patchBacking.data(), .iov_len = patchBacking.size()};
    struct stream_renderer_box subBox = {0, 0, 0, kSize / 2, 1, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kBufId, 0, 0, 0, 0, &subBox, 0, &patchIov, 1), 0);

    // Verify [0, 32) is 0x55 and uncovered [32, 64) preserved 0xAA from host memory.
    std::vector<uint8_t> readback(kSize, 0x00);
    struct iovec readIov = {.iov_base = readback.data(), .iov_len = readback.size()};
    ASSERT_EQ(stream_renderer_transfer_read_iov(kBufId, 0, 0, 0, 0, &fullBox, 0, &readIov, 1), 0);
    for (uint32_t i = 0; i < kSize; ++i) {
        EXPECT_EQ(readback[i], i < kSize / 2 ? 0x55 : 0xAA) << "byte " << i;
    }

    // Undersized attached backing and backend FrameBuffer::readBuffer() failure must return
    //    -EINVAL.
    stream_renderer_resource_detach_iov(kBufId, nullptr, nullptr);
    std::vector<uint8_t> shortBacking(kSize / 2, 0x00);
    struct iovec shortIov = {.iov_base = shortBacking.data(), .iov_len = shortBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kBufId, &shortIov, 1), 0);
    EXPECT_EQ(stream_renderer_resource_sync_linear(kBufId), -EINVAL);

    stream_renderer_resource_detach_iov(kBufId, nullptr, nullptr);
    ASSERT_EQ(stream_renderer_resource_attach_iov(kBufId, &staleIov, 1), 0);
    ASSERT_NE(gfxstream::host::FrameBuffer::getFB(), nullptr);
    gfxstream::host::FrameBuffer::getFB()->closeBuffer(kBufId);
    EXPECT_EQ(stream_renderer_resource_sync_linear(kBufId), -EINVAL);

    stream_renderer_resource_detach_iov(kBufId, nullptr, nullptr);
    stream_renderer_resource_unref(kBufId);
}

TEST_F(GfxStreamBackendTest, MissingResourceCallbackViaStreamRendererAbi) {
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
        GTEST_SKIP() << "Vulkan driver not provided in test environment.";
    }
    std::vector<stream_renderer_param> vkParams = streamRendererParams;
    for (auto& param : vkParams) {
        if (param.key == STREAM_RENDERER_PARAM_RENDERER_FLAGS) {
            param.value = STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT |
                          STREAM_RENDERER_FLAGS_USE_VK_BIT |
                          STREAM_RENDERER_FLAGS_VULKAN_NATIVE_SWAPCHAIN_BIT;
        }
    }
    ASSERT_EQ(stream_renderer_init(vkParams.data(), vkParams.size()), 0);

    constexpr uint32_t kCbId = 41;
    struct CallbackCtx {
        std::mutex mu;
        std::condition_variable cv;
        bool requested = false;
        bool done = false;
        int result = -ENOENT;
        int calls = 0;
        uint32_t lastHandle = 0;
    } ctx;

    // Follow the public threading contract: the callback runs on a renderer thread and marshals
    // stream_renderer_* work onto the VMM (test main) thread rather than racing with it.
    auto cb = [](void* userData, uint32_t resHandle) -> int {
        auto* c = static_cast<CallbackCtx*>(userData);
        std::unique_lock<std::mutex> lock(c->mu);
        ++c->calls;
        c->lastHandle = resHandle;
        c->requested = true;
        c->done = false;
        c->cv.notify_all();
        c->cv.wait(lock, [c]() { return c->done; });
        return c->result;
    };

    stream_renderer_set_missing_resource_callback(cb, &ctx);

    auto* fb = gfxstream::host::FrameBuffer::getFB();
    ASSERT_NE(fb, nullptr);

    // VMM-thread metadata queries must NOT invoke the missing-resource callback (preventing
    // self-deadlock when the callback marshals onto the VMM thread).
    uint64_t allocSizeOut = 0;
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kCbId, &allocSizeOut), -EINVAL);
    EXPECT_FALSE(fb->getVulkanAllocationSize(kCbId, /*isColorBuffer=*/true).has_value());
    EXPECT_EQ(ctx.calls, 0);

    // Simulate a renderer thread triggering an on-demand import while the VMM thread services it.
    bool imported = false;
    std::thread renderThread([&]() { imported = fb->tryImportMissingResource(kCbId); });
    struct RenderThreadCleanup {
        CallbackCtx& c;
        std::thread& t;
        ~RenderThreadCleanup() {
            {
                std::lock_guard<std::mutex> lock(c.mu);
                c.done = true;
                c.cv.notify_all();
            }
            if (t.joinable()) {
                t.join();
            }
            stream_renderer_set_missing_resource_callback(nullptr, nullptr);
        }
    } renderThreadCleanup{ctx, renderThread};
    {
        std::unique_lock<std::mutex> lock(ctx.mu);
        ASSERT_TRUE(
            ctx.cv.wait_for(lock, std::chrono::seconds(5), [&]() { return ctx.requested; }));
        EXPECT_EQ(ctx.lastHandle, kCbId);
    }
    struct stream_renderer_resource_create_args args = {
        .handle = kCbId,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = 8,
        .height = 8,
        .depth = 1,
        .array_size = 1,
    };
    const int createRes = stream_renderer_resource_create(&args, nullptr, 0);
    {
        std::lock_guard<std::mutex> lock(ctx.mu);
        ctx.result = createRes;
        ctx.done = true;
        ctx.cv.notify_all();
    }
    renderThread.join();
    ASSERT_EQ(createRes, 0);
    EXPECT_TRUE(imported);
    EXPECT_EQ(ctx.calls, 1);

    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kCbId, &allocSizeOut), 0);
    EXPECT_GT(allocSizeOut, 0u);

    // Second tryImportMissingResource() hits the registered ColorBuffer without firing again.
    EXPECT_TRUE(fb->tryImportMissingResource(kCbId));
    EXPECT_EQ(ctx.calls, 1);

    // Clearing the callback prevents further invocations while still returning true for handles
    // that are already registered.
    stream_renderer_set_missing_resource_callback(nullptr, nullptr);
    EXPECT_TRUE(fb->tryImportMissingResource(kCbId));
    EXPECT_FALSE(fb->tryImportMissingResource(999));
    EXPECT_EQ(ctx.calls, 1);

    stream_renderer_resource_unref(kCbId);
}

TEST_F(GfxStreamBackendTest, ResourceSyncLinearForVulkanOnlyRgb8ColorBuffer) {
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
        GTEST_SKIP() << "Vulkan driver not provided in test environment.";
    }
    std::vector<stream_renderer_param> vkParams = streamRendererParams;
    for (auto& param : vkParams) {
        if (param.key == STREAM_RENDERER_PARAM_RENDERER_FLAGS) {
            param.value = STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT |
                          STREAM_RENDERER_FLAGS_USE_VK_BIT |
                          STREAM_RENDERER_FLAGS_VULKAN_NATIVE_SWAPCHAIN_BIT;
        }
    }
    ASSERT_EQ(stream_renderer_init(vkParams.data(), vkParams.size()), 0);

    constexpr uint32_t kResId = 42;
    constexpr uint32_t kWidth = 4;
    constexpr uint32_t kHeight = 4;
    constexpr size_t kRgbBytes = kWidth * kHeight * 3;
    struct stream_renderer_resource_create_args args = {
        .handle = kResId,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = kWidth,
        .height = kHeight,
        .depth = 1,
        .array_size = 1,
    };
    std::vector<uint8_t> backing(kRgbBytes, 0x00);
    for (size_t i = 0; i < kRgbBytes; ++i) {
        backing[i] = static_cast<uint8_t>((i * 19u + 3u) & 0xFFu);
    }
    struct iovec iov = {.iov_base = backing.data(), .iov_len = backing.size()};
    ASSERT_EQ(stream_renderer_resource_create(&args, &iov, 1), 0);

    struct stream_renderer_box fullBox = {0, 0, 0, kWidth, kHeight, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kResId, 0, 0, 0, 0, &fullBox, 0, &iov, 1), 0);

    // Re-attach a zeroed backing so mLinear is stale, sync host RGB8 contents into mLinear,
    // then issue a partial top-half (4x2) write; uncovered bottom rows must preserve the synced
    // 3-bpp RGB bytes instead of being clobbered with 0x00 from stale mLinear.
    const std::vector<uint8_t> expected = backing;
    stream_renderer_resource_detach_iov(kResId, nullptr, nullptr);
    std::vector<uint8_t> staleBacking(kRgbBytes, 0x00);
    struct iovec staleIov = {.iov_base = staleBacking.data(), .iov_len = staleBacking.size()};
    ASSERT_EQ(stream_renderer_resource_attach_iov(kResId, &staleIov, 1), 0);

    ASSERT_EQ(stream_renderer_resource_sync_linear(kResId), 0);

    std::vector<uint8_t> patchBacking(kRgbBytes, 0x55);
    struct iovec patchIov = {.iov_base = patchBacking.data(), .iov_len = patchBacking.size()};
    struct stream_renderer_box subBox = {0, 0, 0, kWidth, 2, 1};
    ASSERT_EQ(stream_renderer_transfer_write_iov(kResId, 0, 0, 0, 0, &subBox, 0, &patchIov, 1), 0);

    std::vector<uint8_t> readback(kRgbBytes, 0x00);
    struct iovec readIov = {.iov_base = readback.data(), .iov_len = readback.size()};
    ASSERT_EQ(stream_renderer_transfer_read_iov(kResId, 0, 0, 0, 0, &fullBox, 0, &readIov, 1), 0);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const size_t offset = (y * kWidth + x) * 3;
            for (size_t c = 0; c < 3; ++c) {
                const uint8_t want = (y < 2) ? 0x55 : expected[offset + c];
                EXPECT_EQ(readback[offset + c], want)
                    << "pixel (" << x << ", " << y << ") channel " << c;
            }
        }
    }

    stream_renderer_resource_detach_iov(kResId, nullptr, nullptr);
    stream_renderer_resource_unref(kResId);
}

TEST_F(GfxStreamBackendTest, ResourceGetModifierAndAllocationSizeBehavior) {
    if (!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver()) {
        GTEST_SKIP() << "Vulkan driver not provided in test environment.";
    }
    std::vector<stream_renderer_param> vkParams = streamRendererParams;
    for (auto& param : vkParams) {
        if (param.key == STREAM_RENDERER_PARAM_RENDERER_FLAGS) {
            param.value = STREAM_RENDERER_FLAGS_USE_SURFACELESS_BIT |
                          STREAM_RENDERER_FLAGS_USE_VK_BIT |
                          STREAM_RENDERER_FLAGS_VULKAN_NATIVE_SWAPCHAIN_BIT;
        }
    }
    ASSERT_EQ(stream_renderer_init(vkParams.data(), vkParams.size()), 0);

    // Valid ColorBuffer returns a valid DRM modifier and positive allocation size.
    constexpr uint32_t kCbId = 11;
    struct stream_renderer_resource_create_args cbArgs = {
        .handle = kCbId,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = 16,
        .height = 16,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&cbArgs, nullptr, 0), 0);

    uint64_t modifier = 0x12345678ULL;
    EXPECT_EQ(stream_renderer_resource_get_modifier(kCbId, &modifier), 0);
    EXPECT_TRUE(modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID)
        << "Unexpected modifier: 0x" << std::hex << modifier;

    uint64_t cbSize = 0;
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kCbId, &cbSize), 0);
    EXPECT_GE(cbSize, 16u * 16u * 4u);

    // BUFFER resource has positive allocation size, but get_modifier rejects non-ColorBuffers.
    constexpr uint32_t kBufId = 12;
    struct stream_renderer_resource_create_args bufArgs = {
        .handle = kBufId,
        .target = 0,  // PIPE_BUFFER
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_LINEAR,
        .width = 4096,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&bufArgs, nullptr, 0), 0);
    EXPECT_EQ(stream_renderer_resource_get_modifier(kBufId, &modifier), -EINVAL);
    uint64_t bufSize = 0;
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kBufId, &bufSize), 0);
    EXPECT_GE(bufSize, 4096u);

    // PIPE resource rejects both get_modifier and get_allocation_size.
    constexpr uint32_t kPipeId = 13;
    struct stream_renderer_resource_create_args pipeArgs = {
        .handle = kPipeId,
        .target = 0,  // PIPE_BUFFER
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_CUSTOM,
        .width = 64,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(stream_renderer_resource_create(&pipeArgs, nullptr, 0), 0);
    EXPECT_EQ(stream_renderer_resource_get_modifier(kPipeId, &modifier), -EINVAL);
    EXPECT_EQ(stream_renderer_resource_get_allocation_size(kPipeId, &bufSize), -EINVAL);

    stream_renderer_resource_unref(kPipeId);
    stream_renderer_resource_unref(kBufId);
    stream_renderer_resource_unref(kCbId);
}

// Tests compile and link only.
TEST_F(GfxStreamBackendTest, DISABLED_ApiCallLinkTest) {
    stream_renderer_init(streamRendererParams.data(), streamRendererParams.size());

    const uint32_t res_id = 8;
    struct stream_renderer_resource_create_args create_resource_args = {
        .handle = res_id,
        .target = 2,  // PIPE_TEXTURE_2D
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED,
        .width = width,
        .height = height,
        .depth = 1,
        .array_size = 1,
        .last_level = 0,
        .nr_samples = 0,
        .flags = 0,
    };
    EXPECT_EQ(stream_renderer_resource_create(&create_resource_args, NULL, 0), 0);
    struct stream_renderer_command cmd;
    cmd.ctx_id = 0;
    cmd.cmd = nullptr;
    cmd.cmd_size = 0;

    // R8G8B8A8 is used, so 4 bytes per pixel
    auto fb = std::make_unique<uint32_t[]>(width * height);
    EXPECT_NE(fb, nullptr);
    stream_renderer_flush(res_id);
    stream_renderer_resource_unref(0);
    stream_renderer_context_create(0, 0, NULL, 0);
    stream_renderer_context_destroy(0);
    stream_renderer_submit_cmd(&cmd);
    stream_renderer_transfer_read_iov(0, 0, 0, 0, 0, 0, 0, 0, 0);
    stream_renderer_transfer_write_iov(0, 0, 0, 0, 0, 0, 0, 0, 0);

    stream_renderer_get_cap_set(0, 0, 0);
    stream_renderer_fill_caps(0, 0, 0);

    stream_renderer_resource_attach_iov(0, 0, 0);
    stream_renderer_resource_detach_iov(0, 0, 0);
    stream_renderer_create_fence(NULL);
    stream_renderer_ctx_attach_resource(0, 0);
    stream_renderer_ctx_detach_resource(0, 0);
    stream_renderer_resource_get_info(0, 0);
}

TEST_F(GfxStreamBackendTest, MinimumRequiredParameters) {
    // Only the minimum required parameters.
    int initResult =
        stream_renderer_init(minimumRequiredParams.data(), minimumRequiredParams.size());
    EXPECT_EQ(initResult, 0);
}

TEST_F(GfxStreamBackendTest, MissingRequiredParameter) {
    for (size_t i = 0; i < minimumRequiredParams.size(); ++i) {
        // For each parameter, remove it and try to init, expecting failure.
        std::vector<stream_renderer_param> insufficientParams = minimumRequiredParams;
        insufficientParams.erase(insufficientParams.begin() + i);
        int initResult = stream_renderer_init(insufficientParams.data(), insufficientParams.size());
        EXPECT_NE(initResult, 0);

        // Ensure background threads aren't mid-initialization.
        sleepMs(100);
        stream_renderer_teardown();
    }

    // Initialize once more for the teardown function.
    int initResult = stream_renderer_init(streamRendererParams.data(), streamRendererParams.size());
    EXPECT_EQ(initResult, 0);
}

TEST_F(GfxStreamBackendTest, RenderThreadTracking) {
    int initResult = stream_renderer_init(streamRendererParams.data(), streamRendererParams.size());
    EXPECT_EQ(initResult, 0);
    struct GfxstreamMetrics metrics = {};
    EXPECT_EQ(stream_renderer_get_metrics(&metrics), 0);
    const uint32_t initialRenderThreads = metrics.render_thread_count;
    EXPECT_GT(initialRenderThreads, 0);

    {
        const uint32_t context_id = 1;
        EXPECT_EQ(stream_renderer_context_create(context_id, 0, nullptr, 0), 0);

        // When `blob_id` is 0, creating a pipe resource which is just for communication:
        const uint32_t blob_resource_id = 1;
        const struct stream_renderer_create_blob create_blob = {
            .blob_mem = STREAM_BLOB_MEM_HOST3D,
            .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
            .blob_id = 0,
            .size = 2 * 1024 * 1024,
        };
        EXPECT_EQ(stream_renderer_create_blob(context_id, blob_resource_id, &create_blob, nullptr,
                                              0, nullptr),
                  0);

        const struct gfxstream::gfxstreamContextCreate contextCreate = {
            .hdr =
                {
                    .opCode = GFXSTREAM_CONTEXT_CREATE,
                },
            .resourceId = blob_resource_id,
        };
        struct stream_renderer_command cmd = {
            .ctx_id = context_id,
            .cmd_size = sizeof(contextCreate),
            .cmd = reinterpret_cast<uint8_t*>(
                const_cast<struct gfxstream::gfxstreamContextCreate*>(&contextCreate)),
            .num_in_fences = 0,
            .fences = nullptr,
        };
        EXPECT_EQ(stream_renderer_submit_cmd(&cmd), 0);

        EXPECT_EQ(stream_renderer_get_metrics(&metrics), 0);
        EXPECT_EQ(metrics.render_thread_count, initialRenderThreads + 1);

        stream_renderer_context_destroy(context_id);
        stream_renderer_resource_unref(blob_resource_id);
    }

    EXPECT_EQ(stream_renderer_get_metrics(&metrics), 0);
    EXPECT_EQ(metrics.render_thread_count, initialRenderThreads);
}

namespace {
class FakeIOStream : public gfxstream::IOStream {
   public:
    explicit FakeIOStream(size_t bufSize) : IOStream(bufSize) {}

    // Records the requested size and reports allocation failure, so that IOStream::alloc()
    // does not zero-initialize a multi-GiB region through a tiny backing buffer.
    void* allocBuffer(size_t minSize) override {
        lastRequestedMinSize = minSize;
        return nullptr;
    }
    int commitBuffer(size_t size) override { return 0; }
    int writeFully(const void* buf, size_t len) override { return 0; }
    const unsigned char* readFully(void* buf, size_t len) override { return nullptr; }
    void* getDmaForReading(uint64_t guest_paddr) override { return nullptr; }
    void unlockDma(uint64_t guest_paddr) override {}

    size_t lastRequestedMinSize = 0;

   protected:
    const unsigned char* readRaw(void* buf, size_t* inout_len) override { return nullptr; }
    void onSave(gfxstream::Stream* stream) override {}
    unsigned char* onLoad(gfxstream::Stream* stream) override { return nullptr; }
};
}  // namespace

TEST(IOStreamTest, AllocDoesNotTruncateSizeToInt) {
    FakeIOStream stream(16);
    const size_t largeLen = 0x80000004ULL;
    unsigned char* ptr = stream.alloc(largeLen);
    EXPECT_EQ(ptr, nullptr);
    EXPECT_EQ(stream.lastRequestedMinSize, largeLen);
}
