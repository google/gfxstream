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

#include <gtest/gtest.h>

#include <dlfcn.h>

#include <array>
#include <cstdlib>

namespace {

constexpr std::array<const char*, 42> kExpectedPublicSymbols = {
    "gfxstream_backend_set_screen_background",
    "gfxstream_backend_set_screen_mask",
    "gfxstream_backend_setup_window",
    "initLibrary",
    "stream_renderer_context_create",
    "stream_renderer_context_destroy",
    "stream_renderer_create_blob",
    "stream_renderer_create_fence",
    "stream_renderer_ctx_attach_resource",
    "stream_renderer_ctx_detach_resource",
    "stream_renderer_enumerate_non_snapshottable_vulkan_apps",
    "stream_renderer_export_blob",
    "stream_renderer_export_fence",
    "stream_renderer_fill_caps",
    "stream_renderer_flush",
    "stream_renderer_get_cap_set",
    "stream_renderer_get_metrics",
    "stream_renderer_import_resource",
    "stream_renderer_init",
    "stream_renderer_platform_create_shared_egl_context",
    "stream_renderer_platform_destroy_shared_egl_context",
    "stream_renderer_resource_attach_iov",
    "stream_renderer_resource_create",
    "stream_renderer_resource_detach_iov",
    "stream_renderer_resource_get_allocation_size",
    "stream_renderer_resource_get_info",
    "stream_renderer_resource_get_modifier",
    "stream_renderer_resource_map",
    "stream_renderer_resource_map_info",
    "stream_renderer_resource_sync_linear",
    "stream_renderer_resource_unmap",
    "stream_renderer_resource_unref",
    "stream_renderer_restore",
    "stream_renderer_resume",
    "stream_renderer_set_missing_resource_callback",
    "stream_renderer_snapshot",
    "stream_renderer_submit_cmd",
    "stream_renderer_suspend",
    "stream_renderer_teardown",
    "stream_renderer_transfer_read_iov",
    "stream_renderer_transfer_write_iov",
    "stream_renderer_vulkan_info",
};

// Representative internal symbols defined inside libgfxstream_backend that must
// stay hidden from the dynamic symbol table.
constexpr std::array<const char*, 10> kExpectedHiddenInternalSymbols = {
    "createSubWindow",
    "destroySubWindow",
    "etc1_encode_block",
    "etc2_decode_image",
    "g_eglInfo",
    "glUtilsPixelBitSize",
    "moveSubWindow",
    "rgtc_decode_image",
    "static_translator_glescm_getIfaces",
    "static_translator_glesv2_getIfaces",
};

class GfxstreamBackendExportsTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        const char* libPath = std::getenv("GFXSTREAM_BACKEND_LIB");
        ASSERT_NE(libPath, nullptr)
            << "GFXSTREAM_BACKEND_LIB must be set to the path of libgfxstream_backend";
        ASSERT_NE(libPath[0], '\0') << "GFXSTREAM_BACKEND_LIB must not be empty";

        // Keep the shared library mapped for the lifetime of the test process so
        // static destructors / sanitizer symbolization are not affected by dlclose().
        dlerror();
        sHandle = dlopen(libPath, RTLD_NOW | RTLD_LOCAL);
        const char* err = dlerror();
        ASSERT_NE(sHandle, nullptr)
            << "Failed to dlopen " << libPath << ": " << (err ? err : "unknown error");
    }

    static void* sHandle;
};

void* GfxstreamBackendExportsTest::sHandle = nullptr;

TEST_F(GfxstreamBackendExportsTest, ExportsAllPublicApiSymbols) {
    ASSERT_NE(sHandle, nullptr);
    for (const char* symbol : kExpectedPublicSymbols) {
        dlerror();
        void* addr = dlsym(sHandle, symbol);
        const char* err = dlerror();
        EXPECT_NE(addr, nullptr) << "Expected public symbol '" << symbol
                                 << "' to be exported by libgfxstream_backend ("
                                 << (err ? err : "dlsym returned null") << ")";
    }
}

TEST_F(GfxstreamBackendExportsTest, HidesInternalSymbols) {
    ASSERT_NE(sHandle, nullptr);
    for (const char* symbol : kExpectedHiddenInternalSymbols) {
        dlerror();
        void* addr = dlsym(sHandle, symbol);
        EXPECT_EQ(addr, nullptr) << "Expected internal symbol '" << symbol
                                 << "' to be hidden from libgfxstream_backend dynamic exports";
    }
}

}  // namespace
