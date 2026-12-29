// Copyright (C) 2026 The Android Open Source Project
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

#include <cerrno>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "gfxstream/host/address_space_graphics.h"
#include "gfxstream/host/address_space_operations.h"
#include "gfxstream/host/external_object_manager.h"
#include "render-utils/address_space_operations.h"
#include "virtgpu_gfxstream_protocol.h"
#include "virtio_gpu_format_utils.h"
#include "virtio_gpu_frontend.h"
#include "virtio_gpu_pipe.h"
#include "virtio_gpu_ring_blob.h"

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
#include <atomic>
#include <filesystem>
#endif

namespace gfxstream {
namespace host {
namespace {

TEST(VirtioGpuFormatUtilsSecurityTest, GetTransferOffsetAndSize64BitNoOverflow) {
    // 65536 * 65536 * 4 = 16 GiB (wraps 32-bit uint32_t to 0 without size_t widening)
    const size_t offset = GetTransferOffset(VIRGL_FORMAT_R8G8B8A8_UNORM,
                                            /*totalWidth=*/65536,
                                            /*totalHeight=*/65536,
                                            /*x=*/0,
                                            /*y=*/65535,
                                            /*w=*/65536,
                                            /*h=*/1);
    EXPECT_EQ(offset, static_cast<size_t>(65535ULL) * 65536ULL * 4ULL);

    const size_t rgbSize = GetTransferSize(VIRGL_FORMAT_R8G8B8A8_UNORM,
                                           /*totalWidth=*/65536,
                                           /*totalHeight=*/65536,
                                           /*x=*/0,
                                           /*y=*/0,
                                           /*w=*/65536,
                                           /*h=*/65536);
    EXPECT_EQ(rgbSize, 65536ULL * 65536ULL * 4ULL);

    const size_t yuvSize = GetTransferSize(VIRGL_FORMAT_YV12,
                                           /*totalWidth=*/65536,
                                           /*totalHeight=*/65536,
                                           /*x=*/0,
                                           /*y=*/0,
                                           /*w=*/65536,
                                           /*h=*/65536);
    EXPECT_GT(yuvSize, 0x100000000ULL);

    // Zero width/height must never underflow (h - 1U)
    EXPECT_EQ(GetTransferSize(VIRGL_FORMAT_R8G8B8A8_UNORM, 16, 16, 0, 0, 16, 0), 0U);
    EXPECT_EQ(GetTransferSize(VIRGL_FORMAT_R8G8B8A8_UNORM, 0, 16, 0, 0, 16, 16), 0U);
}

TEST(VirtioGpuFormatUtilsTest, GetGfxstreamFormatFromDrmFormat) {
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_ABGR8888),
              GfxstreamFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_XBGR8888),
              GfxstreamFormat::R8G8B8X8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_ARGB8888),
              GfxstreamFormat::B8G8R8A8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_XRGB8888),
              GfxstreamFormat::B8G8R8A8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_BGR888), GfxstreamFormat::R8G8B8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_RGB888), GfxstreamFormat::R8G8B8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_RGB565), GfxstreamFormat::R5G6B5_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_RG88), GfxstreamFormat::R8G8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_GR88), GfxstreamFormat::R8G8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_R8), GfxstreamFormat::R8_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_R16), GfxstreamFormat::R16_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_ABGR16161616F),
              GfxstreamFormat::R16G16B16A16_FLOAT);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_ABGR2101010),
              GfxstreamFormat::R10G10B10A2_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_XBGR2101010),
              GfxstreamFormat::R10G10B10A2_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_ARGB2101010),
              GfxstreamFormat::B10G10R10A2_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_XRGB2101010),
              GfxstreamFormat::B10G10R10A2_UNORM);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_NV12), GfxstreamFormat::NV12);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_NV21), GfxstreamFormat::NV21);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_P010), GfxstreamFormat::P010);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_P210), GfxstreamFormat::P210);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_YUV420), GfxstreamFormat::YV21);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(DRM_FORMAT_YVU420), GfxstreamFormat::YV12);
    EXPECT_EQ(GetGfxstreamFormatFromDrmFormat(0), std::nullopt);

    const std::pair<uint32_t, GfxstreamFormat> kVirglCases[] = {
        {VIRGL_FORMAT_B8G8R8A8_UNORM, GfxstreamFormat::B8G8R8A8_UNORM},
        {VIRGL_FORMAT_B8G8R8X8_UNORM, GfxstreamFormat::B8G8R8A8_UNORM},
        {VIRGL_FORMAT_B5G6R5_UNORM, GfxstreamFormat::R5G6B5_UNORM},
        {VIRGL_FORMAT_R10G10B10A2_UNORM, GfxstreamFormat::R10G10B10A2_UNORM},
        {VIRGL_FORMAT_Z16_UNORM, GfxstreamFormat::D16_UNORM},
        {VIRGL_FORMAT_Z32_FLOAT, GfxstreamFormat::D32_FLOAT},
        {VIRGL_FORMAT_Z24_UNORM_S8_UINT, GfxstreamFormat::D24_UNORM_S8_UINT},
        {VIRGL_FORMAT_Z24X8_UNORM, GfxstreamFormat::D24_UNORM},
        {VIRGL_FORMAT_R16_UNORM, GfxstreamFormat::R16_UNORM},
        {VIRGL_FORMAT_R8_UNORM, GfxstreamFormat::R8_UNORM},
        {VIRGL_FORMAT_R8G8_UNORM, GfxstreamFormat::R8G8_UNORM},
        {VIRGL_FORMAT_R8G8B8_UNORM, GfxstreamFormat::R8G8B8_UNORM},
        {VIRGL_FORMAT_R8G8B8A8_UNORM, GfxstreamFormat::R8G8B8A8_UNORM},
        {VIRGL_FORMAT_R16G16B16A16_FLOAT, GfxstreamFormat::R16G16B16A16_FLOAT},
        {VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT, GfxstreamFormat::D32_FLOAT_S8_UINT},
        {VIRGL_FORMAT_R8G8B8X8_UNORM, GfxstreamFormat::R8G8B8X8_UNORM},
        {VIRGL_FORMAT_YV12, GfxstreamFormat::YV12},
        {VIRGL_FORMAT_NV12, GfxstreamFormat::NV12},
        {VIRGL_FORMAT_P010, GfxstreamFormat::P010},
        {VIRGL_FORMAT_P210, GfxstreamFormat::P210},
    };
    for (const auto& [virglFormat, expected] : kVirglCases) {
        EXPECT_EQ(GetGfxstreamFormatFromVirglFormat(virglFormat), expected)
            << "virglFormat=" << virglFormat;
        EXPECT_EQ(ToGfxstreamFormat(virglFormat), expected) << "virglFormat=" << virglFormat;
    }
    EXPECT_EQ(GetGfxstreamFormatFromVirglFormat(0), std::nullopt);
    EXPECT_EQ(ToGfxstreamFormat(0), std::nullopt);
}

TEST(VirtioGpuFormatUtilsTest, DrmFourccToVirglFormat) {
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_ARGB8888), VIRGL_FORMAT_B8G8R8A8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_XRGB8888), VIRGL_FORMAT_B8G8R8X8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_RGB565), VIRGL_FORMAT_B5G6R5_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_ABGR8888), VIRGL_FORMAT_R8G8B8A8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_XBGR8888), VIRGL_FORMAT_R8G8B8X8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_BGR888), VIRGL_FORMAT_R8G8B8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_GR88), VIRGL_FORMAT_R8G8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_R8), VIRGL_FORMAT_R8_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_R16), VIRGL_FORMAT_R16_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_ABGR16161616F), VIRGL_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_ABGR2101010), VIRGL_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_NV12), VIRGL_FORMAT_NV12);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_P010), VIRGL_FORMAT_P010);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_P210), VIRGL_FORMAT_P210);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_YVU420), VIRGL_FORMAT_YV12);
    // Formats accepted by GetGfxstreamFormatFromDrmFormat() without a
    // corresponding VIRGL_FORMAT_* constant must return std::nullopt.
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_NV21), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_YUV420), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_ARGB2101010), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_XRGB2101010), std::nullopt);
    // Byte-order or alpha variants of a mapped Virgl format must not alias it.
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_RGB888), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_RG88), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(DRM_FORMAT_XBGR2101010), std::nullopt);
    EXPECT_EQ(DrmFourccToVirglFormat(0), std::nullopt);
}

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
TEST(VirtioGpuFormatUtilsTest, ResourceGetInfoCoversColorYuvAndDepthFormats) {
    struct FormatCase {
        uint32_t virglFormat;
        uint32_t expectedFourcc;
        uint32_t expectedBpp;
    };
    const FormatCase kCases[] = {
        {VIRGL_FORMAT_B8G8R8A8_UNORM, DRM_FORMAT_ARGB8888, 4},
        {VIRGL_FORMAT_B8G8R8X8_UNORM, DRM_FORMAT_XRGB8888, 4},
        {VIRGL_FORMAT_B5G6R5_UNORM, DRM_FORMAT_RGB565, 2},
        {VIRGL_FORMAT_R8G8B8A8_UNORM, DRM_FORMAT_ABGR8888, 4},
        {VIRGL_FORMAT_R8G8B8X8_UNORM, DRM_FORMAT_XBGR8888, 4},
        {VIRGL_FORMAT_R8G8B8_UNORM, DRM_FORMAT_BGR888, 3},
        {VIRGL_FORMAT_R8G8_UNORM, DRM_FORMAT_GR88, 2},
        {VIRGL_FORMAT_R8_UNORM, DRM_FORMAT_R8, 1},
        {VIRGL_FORMAT_R16_UNORM, DRM_FORMAT_R16, 2},
        {VIRGL_FORMAT_R16G16B16A16_FLOAT, DRM_FORMAT_ABGR16161616F, 8},
        {VIRGL_FORMAT_R10G10B10A2_UNORM, DRM_FORMAT_ABGR2101010, 4},
        {VIRGL_FORMAT_NV12, DRM_FORMAT_NV12, 1},
        {VIRGL_FORMAT_P010, DRM_FORMAT_P010, 2},
        {VIRGL_FORMAT_P210, DRM_FORMAT_P210, 2},
        {VIRGL_FORMAT_YV12, DRM_FORMAT_YVU420, 1},
        {VIRGL_FORMAT_Z16_UNORM, DRM_FORMAT_INVALID, 2},
        {VIRGL_FORMAT_Z24X8_UNORM, DRM_FORMAT_INVALID, 4},
        {VIRGL_FORMAT_Z24_UNORM_S8_UINT, DRM_FORMAT_INVALID, 4},
        {VIRGL_FORMAT_Z32_FLOAT, DRM_FORMAT_INVALID, 4},
        {VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT, DRM_FORMAT_INVALID, 8},
    };
    for (const auto& c : kCases) {
        snapshot::VirtioGpuResourceSnapshot snap;
        snap.set_id(100);
        snap.set_type(
            static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::COLOR_BUFFER));
        auto* args = snap.mutable_create_args();
        args->set_id(100);
        args->set_target(2);  // PIPE_TEXTURE_2D
        args->set_format(c.virglFormat);
        args->set_bind(VIRGL_BIND_SAMPLER_VIEW);
        args->set_width(16);
        args->set_height(16);
        args->set_depth(1);
        args->set_array_size(1);

        auto resOpt = VirtioGpuResource::Restore(snap);
        ASSERT_TRUE(resOpt.has_value()) << "virglFormat=" << c.virglFormat;
        struct stream_renderer_resource_info info = {};
        ASSERT_EQ(resOpt->GetInfo(&info), 0) << "virglFormat=" << c.virglFormat;
        EXPECT_EQ(static_cast<uint32_t>(info.drm_fourcc), c.expectedFourcc)
            << "virglFormat=" << c.virglFormat;
        EXPECT_EQ(info.virgl_format, c.virglFormat);
        // 16-pixel-wide rows: 16-byte aligned, except YV12 which aligns to 32.
        const uint32_t expectedStride =
            c.virglFormat == VIRGL_FORMAT_YV12 ? 32u : 16u * c.expectedBpp;
        EXPECT_EQ(info.stride, expectedStride) << "virglFormat=" << c.virglFormat;
        if (c.expectedFourcc != DRM_FORMAT_INVALID) {
            EXPECT_EQ(DrmFourccToVirglFormat(static_cast<uint32_t>(info.drm_fourcc)),
                      c.virglFormat);
        }
    }

    // Non-multiple-of-16 width exercises stride round-up (16-byte generic, 32-byte YV12).
    for (const auto& [fmt, expectedStride] : std::vector<std::pair<uint32_t, uint32_t>>{
             {VIRGL_FORMAT_R8G8B8A8_UNORM, 80u}, {VIRGL_FORMAT_YV12, 32u}}) {
        snapshot::VirtioGpuResourceSnapshot snap;
        snap.set_id(101);
        snap.set_type(
            static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::COLOR_BUFFER));
        auto* args = snap.mutable_create_args();
        args->set_id(101);
        args->set_target(2);
        args->set_format(fmt);
        args->set_bind(VIRGL_BIND_SAMPLER_VIEW);
        args->set_width(17);
        args->set_height(16);
        args->set_depth(1);
        args->set_array_size(1);
        auto resOpt = VirtioGpuResource::Restore(snap);
        ASSERT_TRUE(resOpt.has_value());
        struct stream_renderer_resource_info info = {};
        ASSERT_EQ(resOpt->GetInfo(&info), 0);
        EXPECT_EQ(info.stride, expectedStride) << "virglFormat=" << fmt;
    }

    // Stride exceeding uint32_t max must return EINVAL.
    {
        snapshot::VirtioGpuResourceSnapshot snap;
        snap.set_id(102);
        snap.set_type(
            static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::COLOR_BUFFER));
        auto* args = snap.mutable_create_args();
        args->set_id(102);
        args->set_target(2);
        args->set_format(VIRGL_FORMAT_R8G8B8A8_UNORM);
        args->set_bind(VIRGL_BIND_SAMPLER_VIEW);
        args->set_width(0x80000000u);
        args->set_height(1);
        args->set_depth(1);
        args->set_array_size(1);
        auto resOpt = VirtioGpuResource::Restore(snap);
        ASSERT_TRUE(resOpt.has_value());
        struct stream_renderer_resource_info info = {};
        EXPECT_EQ(resOpt->GetInfo(&info), EINVAL);
    }
}
#endif  // GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

TEST(VirtioGpuFrontendImportResourceTest, ValidatesImportArgumentsAndHandlesExistingResource) {
    VirtioGpuFrontend frontend;

    struct stream_renderer_handle dummyHandle = {
        .os_handle = -1,
        .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
    };
    struct stream_renderer_import_data dummyData = {
        .flags = 0,
        .size = 4096,
    };

    // Null import_handle or import_data must return -EINVAL.
    EXPECT_EQ(frontend.importResource(1, nullptr, &dummyData), -EINVAL);
    EXPECT_EQ(frontend.importResource(1, &dummyHandle, nullptr), -EINVAL);

    // Null arguments to VirtioGpuResource::Create must return std::nullopt.
    EXPECT_FALSE(VirtioGpuResource::Create(1, nullptr, &dummyData).has_value());
    EXPECT_FALSE(VirtioGpuResource::Create(1, &dummyHandle, nullptr).has_value());

    // STREAM_RENDERER_IMPORT_FLAG_RESOURCE_EXISTS on non-existent resource must return -EINVAL.
    struct stream_renderer_import_data existsData = {
        .flags = STREAM_RENDERER_IMPORT_FLAG_RESOURCE_EXISTS,
        .size = 4096,
    };
    EXPECT_EQ(frontend.importResource(999, &dummyHandle, &existsData), -EINVAL);

    // Create a PIPE resource with handle 1.
    struct stream_renderer_resource_create_args createArgs = {
        .handle = 1,
        .target = 0,
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_CUSTOM,
        .width = 64,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(frontend.createResource(&createArgs, nullptr, 0), 0);

#if defined(_WIN32)
    // Importing an already-existing resource without STREAM_RENDERER_IMPORT_FLAG_RESOURCE_EXISTS
    // succeeds (returns 0) and closes the transferred Win32 HANDLE.
    HANDLE eventHandle = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(eventHandle, nullptr);

    struct stream_renderer_handle transferredHandle = {
        .os_handle = static_cast<int64_t>(reinterpret_cast<intptr_t>(eventHandle)),
        .handle_type = STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32,
    };
    EXPECT_EQ(frontend.importResource(1, &transferredHandle, &dummyData), 0);
    DWORD handleFlags = 0;
    EXPECT_EQ(GetHandleInformation(eventHandle, &handleFlags), 0);

    HANDLE shmHandle =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, nullptr);
    ASSERT_NE(shmHandle, nullptr);
    struct stream_renderer_handle transferredShmHandle = {
        .os_handle = static_cast<int64_t>(reinterpret_cast<intptr_t>(shmHandle)),
        .handle_type = STREAM_HANDLE_TYPE_MEM_SHM,
    };
    EXPECT_EQ(frontend.importResource(1, &transferredShmHandle, &dummyData), 0);
    EXPECT_EQ(GetHandleInformation(shmHandle, &handleFlags), 0);
#else
    // Importing an already-existing resource without STREAM_RENDERER_IMPORT_FLAG_RESOURCE_EXISTS
    // succeeds (returns 0) and closes the transferred file descriptor.
    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(pipeFds), 0);
    close(pipeFds[1]);

    struct stream_renderer_handle transferredHandle = {
        .os_handle = pipeFds[0],
        .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
    };
    EXPECT_EQ(frontend.importResource(1, &transferredHandle, &dummyData), 0);
    EXPECT_EQ(fcntl(pipeFds[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    int shmPipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(shmPipeFds), 0);
    close(shmPipeFds[1]);

    struct stream_renderer_handle transferredShmHandle = {
        .os_handle = shmPipeFds[0],
        .handle_type = STREAM_HANDLE_TYPE_MEM_SHM,
    };
    EXPECT_EQ(frontend.importResource(1, &transferredShmHandle, &dummyData), 0);
    EXPECT_EQ(fcntl(shmPipeFds[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
#endif
}

TEST(VirtioGpuRingBlobTest, CreateWithShmemUsesUniqueNamesForSameId) {
    auto blobA = RingBlob::CreateWithShmem(/*id=*/42, /*size=*/4096);
    ASSERT_NE(blobA, nullptr);
    auto blobB = RingBlob::CreateWithShmem(/*id=*/42, /*size=*/4096);
    ASSERT_NE(blobB, nullptr);
    // Max 32-bit resource ID must still fit macOS shm_open PSHMNAMLEN (31 bytes).
    auto blobMaxId = RingBlob::CreateWithShmem(/*id=*/0xffffffffu, /*size=*/4096);
    ASSERT_NE(blobMaxId, nullptr);

    void* ptrA = blobA->map();
    void* ptrB = blobB->map();
    ASSERT_NE(ptrA, nullptr);
    ASSERT_NE(ptrB, nullptr);
    static_cast<uint8_t*>(ptrA)[0] = 0xAA;
    static_cast<uint8_t*>(ptrB)[0] = 0x55;
    EXPECT_EQ(static_cast<uint8_t*>(ptrA)[0], 0xAA);
    EXPECT_EQ(static_cast<uint8_t*>(ptrB)[0], 0x55);
}

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
TEST(VirtioGpuResourceExportTest, RejectsGetVulkanInfoAndExportBlobWithoutFrameBuffer) {
    for (VirtioGpuResourceType type :
         {VirtioGpuResourceType::COLOR_BUFFER, VirtioGpuResourceType::BUFFER}) {
        snapshot::VirtioGpuResourceSnapshot snap;
        snap.set_id(77);
        snap.set_type(static_cast<snapshot::VirtioGpuResourceType>(type));
        auto resOpt = VirtioGpuResource::Restore(snap);
        ASSERT_TRUE(resOpt.has_value());

        EXPECT_EQ(resOpt->GetVulkanInfo(nullptr), -EINVAL);
        EXPECT_EQ(resOpt->ExportBlob(nullptr), -EINVAL);

        struct stream_renderer_vulkan_info vkInfo = {};
        EXPECT_EQ(resOpt->GetVulkanInfo(&vkInfo), -EINVAL);

        struct stream_renderer_handle outHandle = {};
        EXPECT_EQ(resOpt->ExportBlob(&outHandle), -EINVAL);
    }
}
#endif  // GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

TEST(VirtioGpuResourceImportTest, HandlesVirglFormatFlag) {
    // STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT classifies R8 height=1 as BUFFER
    // and depth/stencil with drm_fourcc=0 as COLOR_BUFFER, populating create args.
    struct stream_renderer_import_data depthData = {};
    depthData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
    depthData.info_3d.width = 0;
    depthData.info_3d.height = 1;
    depthData.info_3d.drm_fourcc = 0;  // DRM_FORMAT_INVALID
    depthData.virgl_format = VIRGL_FORMAT_Z24_UNORM_S8_UINT;
    EXPECT_EQ(VirtioGpuResource::ClassifyImportResourceType(depthData),
              VirtioGpuResourceType::COLOR_BUFFER);
    auto depthArgs = VirtioGpuResource::BuildImportedCreateArgs(
        10, VirtioGpuResourceType::COLOR_BUFFER, depthData);
    ASSERT_TRUE(depthArgs.has_value());
    EXPECT_EQ(depthArgs->format, static_cast<uint32_t>(VIRGL_FORMAT_Z24_UNORM_S8_UINT));
    EXPECT_EQ(depthArgs->width, 1u);
    EXPECT_EQ(depthArgs->height, 1u);

    struct stream_renderer_import_data r8BufData = {};
    r8BufData.flags =
        STREAM_RENDERER_IMPORT_FLAG_3D_INFO | STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT;
    r8BufData.info_3d.height = 1;
    r8BufData.virgl_format = VIRGL_FORMAT_R8_UNORM;
    r8BufData.size = 4096;
    EXPECT_EQ(VirtioGpuResource::ClassifyImportResourceType(r8BufData),
              VirtioGpuResourceType::BUFFER);
    auto bufArgs =
        VirtioGpuResource::BuildImportedCreateArgs(11, VirtioGpuResourceType::BUFFER, r8BufData);
    ASSERT_TRUE(bufArgs.has_value());
    EXPECT_EQ(bufArgs->format, static_cast<uint32_t>(VIRGL_FORMAT_R8_UNORM));
    EXPECT_EQ(bufArgs->width, 4096u);

    // Invalid virgl_format with 3D_VIRGL_FORMAT set must not fall back to drm_fourcc.
    struct stream_renderer_import_data badVirglData = depthData;
    badVirglData.info_3d.drm_fourcc = 0x34324241u;  // DRM_FORMAT_ABGR8888
    badVirglData.virgl_format = 999999u;
    EXPECT_FALSE(VirtioGpuResource::BuildImportedCreateArgs(12, VirtioGpuResourceType::COLOR_BUFFER,
                                                            badVirglData)
                     .has_value());

    // Without STREAM_RENDERER_IMPORT_FLAG_3D_VIRGL_FORMAT, classification and create-args
    // derivation fall back to info_3d.drm_fourcc.
    struct stream_renderer_import_data fourccCbData = {};
    fourccCbData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO;
    fourccCbData.info_3d.width = 32;
    fourccCbData.info_3d.height = 16;
    fourccCbData.info_3d.drm_fourcc = 0x34324241u;  // DRM_FORMAT_ABGR8888
    EXPECT_EQ(VirtioGpuResource::ClassifyImportResourceType(fourccCbData),
              VirtioGpuResourceType::COLOR_BUFFER);
    auto fourccCbArgs = VirtioGpuResource::BuildImportedCreateArgs(
        13, VirtioGpuResourceType::COLOR_BUFFER, fourccCbData);
    ASSERT_TRUE(fourccCbArgs.has_value());
    EXPECT_EQ(fourccCbArgs->format, static_cast<uint32_t>(VIRGL_FORMAT_R8G8B8A8_UNORM));
    EXPECT_EQ(fourccCbArgs->width, 32u);
    EXPECT_EQ(fourccCbArgs->height, 16u);

    struct stream_renderer_import_data fourccBufData = {};
    fourccBufData.flags = STREAM_RENDERER_IMPORT_FLAG_3D_INFO;
    fourccBufData.info_3d.height = 1;
    fourccBufData.info_3d.drm_fourcc = 0x20203852u;  // DRM_FORMAT_R8
    fourccBufData.size = 2048;
    EXPECT_EQ(VirtioGpuResource::ClassifyImportResourceType(fourccBufData),
              VirtioGpuResourceType::BUFFER);
    auto fourccBufArgs = VirtioGpuResource::BuildImportedCreateArgs(
        14, VirtioGpuResourceType::BUFFER, fourccBufData);
    ASSERT_TRUE(fourccBufArgs.has_value());
    EXPECT_EQ(fourccBufArgs->format, static_cast<uint32_t>(VIRGL_FORMAT_R8_UNORM));
    EXPECT_EQ(fourccBufArgs->width, 2048u);
}

TEST(VirtioGpuResourceSecurityTest, RejectsPipeTransferReadAndWriteOutOfBoundsAndOverflow) {
    struct stream_renderer_resource_create_args args = {
        .handle = 1,
        .target = 0,                      // PIPE_BUFFER
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_CUSTOM,        // VirtioGpuResourceType::PIPE
        .width = 0x2000,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };

    // Attach only 4 KiB linear backing buffer.
    std::vector<uint8_t> backing(4096, 0x41);
    struct iovec iov = {.iov_base = backing.data(), .iov_len = backing.size()};

    auto resOpt = VirtioGpuResource::Create(&args, &iov, 1);
    ASSERT_TRUE(resOpt.has_value());
    VirtioGpuResource& res = *resOpt;

    res.SetHostPipe(std::make_shared<VirtioGpuPipe>(/*renderer=*/nullptr, /*id=*/1));

    // Null box must reject cleanly with -EINVAL.
    EXPECT_EQ(res.TransferRead(0, nullptr, std::nullopt), -EINVAL);
    EXPECT_EQ(res.TransferWrite(0, nullptr, std::nullopt), -EINVAL);

    // 1. Direct OOB offset (box.x = 0x10000000, box.w = 0x1000 > mLinear.size() = 0x1000)
    stream_renderer_box oobBox = {.x = 0x10000000, .y = 0, .z = 0, .w = 0x1000, .h = 1, .d = 1};
    EXPECT_EQ(res.TransferRead(0, &oobBox, std::nullopt), -EINVAL);
    EXPECT_EQ(res.TransferWrite(0, &oobBox, std::nullopt), -EINVAL);

    // 2. 32-bit uint32_t overflow (box.x = 0xFFFFF800, box.w = 0x1000 -> x + w wraps u32 to 0x800!)
    stream_renderer_box overflowBox = {
        .x = 0xFFFFF800U, .y = 0, .z = 0, .w = 0x1000U, .h = 1, .d = 1};
    EXPECT_EQ(res.TransferRead(0, &overflowBox, std::nullopt), -EINVAL);
    EXPECT_EQ(res.TransferWrite(0, &overflowBox, std::nullopt), -EINVAL);

    // 3. Exact boundary OOB (box.x = 2048, box.w = 2049 -> 4097 > 4096)
    stream_renderer_box offByOneBox = {.x = 2048, .y = 0, .z = 0, .w = 2049, .h = 1, .d = 1};
    EXPECT_EQ(res.TransferRead(0, &offByOneBox, std::nullopt), -EINVAL);
    EXPECT_EQ(res.TransferWrite(0, &offByOneBox, std::nullopt), -EINVAL);

    // 4. AttachIov size_t overflow must reject cleanly and clear mLinear/mIovs
    struct iovec overflowIovs[2] = {
        {.iov_base = backing.data(), .iov_len = 4096},
        {.iov_base = backing.data(), .iov_len = std::numeric_limits<size_t>::max()},
    };
    res.AttachIov(overflowIovs, 2);
    stream_renderer_box smallBox = {.x = 0, .y = 0, .z = 0, .w = 16, .h = 1, .d = 1};
    EXPECT_EQ(res.TransferRead(0, &smallBox, std::nullopt), -EINVAL);
    EXPECT_EQ(res.TransferWrite(0, &smallBox, std::nullopt), -EINVAL);
}

class StubFrontendRenderer final : public gfxstream::Renderer {
  public:
    bool allowPauseAll = true;
    bool allowSave = true;
    int pauseAllCalls = 0;
    int resumeAllCalls = 0;
    int saveCalls = 0;
    std::function<void()> onSave;

    RenderChannelPtr createRenderChannel(Stream*, uint32_t) override { return nullptr; }
    void* addressSpaceGraphicsConsumerCreate(const AsgConsumerCreateInfo&, Stream*) override {
        return nullptr;
    }
    void addressSpaceGraphicsConsumerDestroy(void*) override {}
    void addressSpaceGraphicsConsumerPreSave(void*) override {}
    void addressSpaceGraphicsConsumerSave(void*, Stream*) override {}
    void addressSpaceGraphicsConsumerPostSave(void*) override {}
    void addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(void*) override {}
    void addressSpaceGraphicsConsumerReloadRingConfig(void*) override {}
    HardwareStrings getHardwareStrings() override { return {}; }
    bool getVulkanEmulationDeviceInfo(char**, char**, uint32_t*, uint32_t*, uint32_t*, uint32_t*,
                                      uint32_t*, uint64_t*) override {
        return false;
    }
    void setPostCallback(OnPostCallback, void*, bool, uint32_t) override {}
    void addListener(FrameBufferChangeEventListener*) override {}
    void removeListener(FrameBufferChangeEventListener*) override {}
    bool asyncReadbackSupported() override { return false; }
    ReadPixelsCallback getReadPixelsCallback() override { return nullptr; }
    FlushReadPixelPipeline getFlushReadPixelPipeline() override { return nullptr; }
    bool showOpenGLSubwindow(FBNativeWindowType, int, int, int, int, int, int, float, float, bool,
                             bool) override {
        return false;
    }
    bool destroyOpenGLSubwindow() override { return true; }
    void setOpenGLDisplayRotation(float) override {}
    void setOpenGLDisplayTranslation(float, float) override {}
    void repaintOpenGLDisplay() override {}
    bool hasGuestPostedAFrame() override { return false; }
    void resetGuestPostedAFrame() override {}
    void setScreenMask(int, int, const uint8_t*) override {}
    void setScreenBackground(int, int, const uint8_t*) override {}
    void setDisplayLayout(int, int, const Rect&) override {}
    void setMultiDisplay(uint32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t, bool) override {
    }
    void setMultiDisplayColorBuffer(uint32_t, uint32_t) override {}
    void onGuestGraphicsProcessCreate(uint64_t) override {}
    void cleanupProcGLObjects(uint64_t) override {}
    bool waitForProcessCleanup() override { return true; }
    AndroidVirtioGpuOps* getVirtioGpuOps() override { return nullptr; }
    void stop(bool) override {}
    void finish() override {}
    bool pauseAllPreSave() override {
        ++pauseAllCalls;
        return allowPauseAll;
    }
    void resumeAll() override { ++resumeAllCalls; }
    bool save(Stream* stream, const ITextureSaverPtr&) override {
        ++saveCalls;
        if (onSave) {
            onSave();
        }
        if (!allowSave) {
            return false;
        }
        stream->putByte(1);
        return !stream->hasErrors();
    }
    bool load(Stream*, const ITextureLoaderPtr&) override { return true; }
    void fillGLESUsages(android_studio::EmulatorGLESUsages*) override {}
    int getScreenshot(unsigned int, unsigned int*, unsigned int*, uint8_t*, size_t*, int, int, int,
                      int, Rect) override {
        return 0;
    }
    void preLoad() override {}
    void postLoad() override {}
    void setVsyncHz(int) override {}
    void setDisplayConfigs(int, int, int, int, int) override {}
    void setDisplayActiveConfig(int) override {}
    const void* getEglDispatch() override { return nullptr; }
    const void* getGles2Dispatch() override { return nullptr; }
    void setShouldSkipDraw(bool) override {}
    bool getShouldSkipDraw() const override { return false; }
};

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
TEST(VirtioGpuResourceSecurityTest, RejectsUndersizedLinearBackingOnBufferAndColorBufferTransfers) {
    std::vector<uint8_t> smallBacking(4096, 0x42);
    struct iovec iov = {.iov_base = smallBacking.data(), .iov_len = smallBacking.size()};
    stream_renderer_box tinyBox = {.x = 0, .y = 0, .z = 0, .w = 16, .h = 1, .d = 1};

    // 1. BUFFER resource with width=65536, height=65536 (4 GiB -> u32 wraps width*height to 0!)
    // Without 64-bit bounds check in BOTH ReadFromBufferToLinear and WriteToBufferFromLinear,
    // step-2 would pass requiredSize=0 / skip check and dereference FrameBuffer::getFB() OOB!
    snapshot::VirtioGpuResourceSnapshot bufSnap;
    bufSnap.set_id(10);
    bufSnap.set_type(static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::BUFFER));
    auto* bufCreate = bufSnap.mutable_create_args();
    bufCreate->set_id(10);
    bufCreate->set_target(0);
    bufCreate->set_format(VIRGL_FORMAT_R8_UNORM);
    bufCreate->set_bind(1U << 4);
    bufCreate->set_width(65536);
    bufCreate->set_height(65536);
    bufCreate->set_depth(1);
    bufCreate->set_array_size(1);

    auto bufResOpt = VirtioGpuResource::Restore(bufSnap);
    ASSERT_TRUE(bufResOpt.has_value());
    bufResOpt->AttachIov(&iov, 1);
    EXPECT_EQ(bufResOpt->TransferRead(0, &tinyBox, std::nullopt), -EINVAL);
    EXPECT_EQ(bufResOpt->TransferWrite(0, &tinyBox, std::nullopt), -EINVAL);

    // 2. COLOR_BUFFER resource with width=65536, height=65536 RGBA8 (16 GiB -> u32 wraps to 0!)
    // Without 64-bit GetTransferSize + bounds check in BOTH ReadFromColorBufferToLinear and
    // WriteToColorBufferFromLinear, step-2 would read/write 16 GiB past mLinear!
    snapshot::VirtioGpuResourceSnapshot cbSnap;
    cbSnap.set_id(11);
    cbSnap.set_type(
        static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::COLOR_BUFFER));
    auto* cbCreate = cbSnap.mutable_create_args();
    cbCreate->set_id(11);
    cbCreate->set_target(2);
    cbCreate->set_format(VIRGL_FORMAT_R8G8B8A8_UNORM);
    cbCreate->set_bind(VIRGL_BIND_SAMPLER_VIEW);
    cbCreate->set_width(65536);
    cbCreate->set_height(65536);
    cbCreate->set_depth(1);
    cbCreate->set_array_size(1);

    auto cbResOpt = VirtioGpuResource::Restore(cbSnap);
    ASSERT_TRUE(cbResOpt.has_value());
    cbResOpt->AttachIov(&iov, 1);
    EXPECT_EQ(cbResOpt->TransferRead(0, &tinyBox, std::nullopt), -EINVAL);
    EXPECT_EQ(cbResOpt->TransferWrite(0, &tinyBox, std::nullopt), -EINVAL);
}

TEST(VirtioGpuFrontendSnapshotTest, SnapshotCoordinatesAsgPrePostSaveAndHandlesErrors) {
    struct AsgState {
        int dummyConsumer = 0;
        bool failWaitForPause = false;
        bool clearDuringAsgSave = false;
        bool asgPaused = false;
        bool asgPausedDuringRendererSave = false;
        int preSaveCalls = 0;
        int postSaveCalls = 0;
        int cancelCalls = 0;
    };
    auto asgState = std::make_shared<AsgState>();

    struct CleanupGuard {
        ~CleanupGuard() {
            GetAsgOperations().clear();
            AddressSpaceGraphicsContext::clear();
            AddressSpaceGraphicsContext::setConsumer({});
        }
    } cleanupGuard;

    AddressSpaceGraphicsContext::setConsumer(ConsumerInterface{
        .create = [asgState](const AsgConsumerCreateInfo&, Stream*) -> ConsumerHandle {
            return &asgState->dummyConsumer;
        },
        .destroy = [](ConsumerHandle) {},
        .preSave = [asgState](ConsumerHandle) {
            ++asgState->preSaveCalls;
            asgState->asgPaused = true;
        },
        .globalPreSave = []() {},
        .save = [asgState](ConsumerHandle, Stream* stream) {
            stream->putByte(0x5A);
        },
        .globalPostSave = []() {},
        .postSave = [asgState](ConsumerHandle) {
            ++asgState->postSaveCalls;
            asgState->asgPaused = false;
        },
        .postLoad = [](ConsumerHandle) {},
        .globalPreLoad = []() {},
        .reloadRingConfig = [](ConsumerHandle) {},
        .waitForPause = [asgState](ConsumerHandle) -> bool {
            return !asgState->failWaitForPause;
        },
        .cancelPreSave = [asgState](ConsumerHandle) {
            ++asgState->cancelCalls;
            asgState->asgPaused = false;
        },
    });

    auto ops = GetAsgOperations();
    std::vector<char> backing(kAsgConsumerRingStorageSize + kAsgWriteBufferSize, 0);
    AddressSpaceCreateInfo createInfo = {};
    createInfo.handle = ops.gen_handle();
    createInfo.type = ADDRESS_SPACE_CONTEXT_TYPE_VIRTIO_GPU_GRAPHICS;
    createInfo.createRenderThread = true;
    createInfo.externalAddr = backing.data();
    createInfo.externalAddrSize = backing.size();
    ops.create_instance(createInfo);

    auto renderer = std::make_shared<StubFrontendRenderer>();
    renderer->onSave = [asgState] {
        asgState->asgPausedDuringRendererSave = asgState->asgPaused;
    };

    VirtioGpuFrontend frontend;
    ASSERT_EQ(frontend.init(renderer, nullptr, FeatureSet{}, [](void*, stream_renderer_fence*) {}),
              0);

    const std::filesystem::path baseTemp =
        std::filesystem::temp_directory_path() /
        ("gfxstream_vgpu_snap_test_" +
         std::to_string(reinterpret_cast<uintptr_t>(&frontend)));
    std::filesystem::remove_all(baseTemp);
    ASSERT_TRUE(std::filesystem::create_directories(baseTemp));
    struct DirCleanup {
        std::filesystem::path dir;
        ~DirCleanup() { std::filesystem::remove_all(dir); }
    } dirCleanup{baseTemp};

    // 1. Happy path: ASG is pre-saved before snapshotRenderer() and post-saved via ScopedResume.
    EXPECT_EQ(frontend.snapshot(baseTemp.string().c_str()), 0);
    EXPECT_TRUE(asgState->asgPausedDuringRendererSave);
    EXPECT_FALSE(asgState->asgPaused);
    EXPECT_EQ(asgState->preSaveCalls, 1);
    EXPECT_EQ(asgState->postSaveCalls, 1);
    EXPECT_EQ(renderer->pauseAllCalls, 1);
    EXPECT_EQ(renderer->resumeAllCalls, 1);

    // 2. Renderer pauseAllPreSave() failure returns -ETIMEDOUT without touching ASG preSave.
    renderer->allowPauseAll = false;
    EXPECT_EQ(frontend.snapshot(baseTemp.string().c_str()), -ETIMEDOUT);
    EXPECT_EQ(asgState->preSaveCalls, 1);
    renderer->allowPauseAll = true;

    // 3. ASG pre_save failure calls renderer->resumeAll() and aborts before snapshotRenderer().
    asgState->failWaitForPause = true;
    const int resumeBeforePreSaveFail = renderer->resumeAllCalls;
    const int saveBeforePreSaveFail = renderer->saveCalls;
    EXPECT_NE(frontend.snapshot(baseTemp.string().c_str()), 0);
    EXPECT_EQ(renderer->resumeAllCalls, resumeBeforePreSaveFail + 1);
    EXPECT_EQ(renderer->saveCalls, saveBeforePreSaveFail);
    EXPECT_EQ(asgState->cancelCalls, 1);
    asgState->failWaitForPause = false;

    // 4. Null-stream error in snapshotRenderer() (missing directory) returns -EIO and ScopedResume
    //    still runs ASG post_save + renderer->resumeAll().
    const std::filesystem::path missingDir = baseTemp / "nonexistent_subdir" / "nested";
    const int postSavesBeforeMissing = asgState->postSaveCalls;
    EXPECT_EQ(frontend.snapshot(missingDir.string().c_str()), -EIO);
    EXPECT_EQ(asgState->postSaveCalls, postSavesBeforeMissing + 1);
    EXPECT_FALSE(asgState->asgPaused);

    // 5. Null-stream error in snapshotAsg() (gfxstream_asg.bin occupied by a directory) returns
    //    -EIO after snapshotRenderer + snapshotFrontend succeed, and ScopedResume still unparks ASG.
    const std::filesystem::path asgFailDir = baseTemp / "asg_open_fail";
    ASSERT_TRUE(std::filesystem::create_directories(asgFailDir / "gfxstream_asg.bin"));
    const int postSavesBeforeAsgOpenFail = asgState->postSaveCalls;
    EXPECT_EQ(frontend.snapshot(asgFailDir.string().c_str()), -EIO);
    EXPECT_EQ(asgState->postSaveCalls, postSavesBeforeAsgOpenFail + 1);
    EXPECT_FALSE(asgState->asgPaused);

    // 6. Error in scopedResume.finish() (clearing ASG state mid-snapshot resets SaveState so
    //    scopedResume.finish()'s post_save() fails) propagates from snapshot() while still invoking
    //    renderer->resumeAll().
    const std::filesystem::path okDir2 = baseTemp / "post_save_fail";
    ASSERT_TRUE(std::filesystem::create_directories(okDir2));
    renderer->onSave = [ops] {
        ops.clear();
    };
    const int resumeBeforeFinishFail = renderer->resumeAllCalls;
    EXPECT_NE(frontend.snapshot(okDir2.string().c_str()), 0);
    EXPECT_EQ(renderer->resumeAllCalls, resumeBeforeFinishFail + 1);
}

TEST(VirtioGpuResourceSecurityTest, ValidatesUnattachedColorBufferTransferReadCallerIovs) {
    snapshot::VirtioGpuResourceSnapshot cbSnap;
    cbSnap.set_id(12);
    cbSnap.set_type(
        static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::COLOR_BUFFER));
    auto* cbCreate = cbSnap.mutable_create_args();
    cbCreate->set_id(12);
    cbCreate->set_target(2);
    cbCreate->set_format(VIRGL_FORMAT_R8G8B8A8_UNORM);
    cbCreate->set_bind(VIRGL_BIND_SAMPLER_VIEW);
    cbCreate->set_width(4);
    cbCreate->set_height(4);
    cbCreate->set_depth(1);
    cbCreate->set_array_size(1);

    auto cbResOpt = VirtioGpuResource::Restore(cbSnap);
    ASSERT_TRUE(cbResOpt.has_value());

    std::vector<uint8_t> fullBuf(4 * 4 * 4, 0);
    std::vector<struct iovec> fullIovs = {{.iov_base = fullBuf.data(), .iov_len = fullBuf.size()}};
    stream_renderer_box validBox = {.x = 0, .y = 0, .z = 0, .w = 4, .h = 4, .d = 1};

    // Invalid box bounds
    stream_renderer_box emptyBox = {.x = 0, .y = 0, .z = 0, .w = 0, .h = 4, .d = 1};
    stream_renderer_box oobBox = {.x = 2, .y = 0, .z = 0, .w = 3, .h = 4, .d = 1};
    EXPECT_EQ(cbResOpt->TransferRead(0, &emptyBox, fullIovs), -EINVAL);
    EXPECT_EQ(cbResOpt->TransferRead(0, &oobBox, fullIovs), -EINVAL);

    // Null iov_base with non-zero length
    std::vector<struct iovec> nullIovs = {{.iov_base = nullptr, .iov_len = fullBuf.size()}};
    EXPECT_EQ(cbResOpt->TransferRead(0, &validBox, nullIovs), -EINVAL);

    // size_t overflow across caller iovs
    std::vector<struct iovec> overflowIovs = {
        {.iov_base = fullBuf.data(), .iov_len = 16},
        {.iov_base = fullBuf.data(), .iov_len = std::numeric_limits<size_t>::max()},
    };
    EXPECT_EQ(cbResOpt->TransferRead(0, &validBox, overflowIovs), -EINVAL);

    // Undersized caller iovs
    std::vector<struct iovec> smallIovs = {{.iov_base = fullBuf.data(), .iov_len = 16}};
    EXPECT_EQ(cbResOpt->TransferRead(0, &validBox, smallIovs), -EINVAL);

    // Valid caller iovs without an initialized FrameBuffer must return -EINVAL rather than crash
    EXPECT_EQ(cbResOpt->TransferRead(0, &validBox, fullIovs), -EINVAL);
}
#endif  // GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

TEST(VirtioGpuFrontendCapsTest, VulkanCapsetAdvertisesAsyncResetsByDefault) {
    VirtioGpuFrontend frontend;
    uint32_t capsetSize = 0;
    frontend.getCapset(VIRTGPU_CAPSET_GFXSTREAM_VULKAN, &capsetSize);
    ASSERT_EQ(capsetSize, sizeof(struct gfxstream::vulkanCapset));

    struct gfxstream::vulkanCapset capset = {};
    frontend.fillCaps(VIRTGPU_CAPSET_GFXSTREAM_VULKAN, &capset);
    EXPECT_EQ(capset.hasAsyncResets, 1u);
}

TEST(VirtioGpuResourceBlobOwnershipTest, UnifiedBlobDescriptorHandlesOwnedFdsAndNonOwningAhb) {
    gfxstream::host::FeatureSet features;
    features.ExternalBlob.setEnabled(true);
    constexpr uint32_t kCtxId = 41u;

#if defined(__ANDROID__)
    // Null ManagedAhb is rejected on ExportBlob without releasing.
    ExternalObjectManager::get()->addBlobDescriptorInfo(
        kCtxId, 1001u, ManagedAhb(nullptr), STREAM_HANDLE_TYPE_PLATFORM_AHB, 0, std::nullopt);
    struct stream_renderer_create_blob ahbBlobArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = 1001u,
        .size = 4096,
    };
    auto ahbResOpt =
        VirtioGpuResource::Create(features, 4096, kCtxId, 2001u, nullptr, &ahbBlobArgs, nullptr);
    ASSERT_TRUE(ahbResOpt.has_value());
    struct stream_renderer_handle outAhb = {};
    EXPECT_EQ(ahbResOpt->ExportBlob(&outAhb), -EINVAL);
#else
    // Non-owning AHB handle passes through ExportBlob on non-Android hosts without closing.
    constexpr ExternalHandleType kDummyAhb = 0x12345678LL;
    ExternalObjectManager::get()->addBlobDescriptorInfo(
        kCtxId, 1001u, kDummyAhb, STREAM_HANDLE_TYPE_PLATFORM_AHB, 0, std::nullopt);
    struct stream_renderer_create_blob ahbBlobArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = 1001u,
        .size = 4096,
    };
    auto ahbResOpt =
        VirtioGpuResource::Create(features, 4096, kCtxId, 2001u, nullptr, &ahbBlobArgs, nullptr);
    ASSERT_TRUE(ahbResOpt.has_value());
    struct stream_renderer_handle outAhb = {};
    EXPECT_EQ(ahbResOpt->ExportBlob(&outAhb), 0);
    EXPECT_EQ(outAhb.os_handle, kDummyAhb);
    EXPECT_EQ(outAhb.handle_type, static_cast<uint32_t>(STREAM_HANDLE_TYPE_PLATFORM_AHB));
#endif

#if !defined(_WIN32)
    // Owned POSIX fd transfers ownership on first ExportBlob; second ExportBlob fails with -EINVAL.
    int pipeFds[2] = {-1, -1};
    ASSERT_EQ(pipe(pipeFds), 0);
    close(pipeFds[1]);
    ExternalObjectManager::get()->addBlobDescriptorInfo(
        kCtxId, 1002u, ManagedDescriptor(pipeFds[0]), STREAM_HANDLE_TYPE_MEM_DMABUF, 0,
        std::nullopt);
    struct stream_renderer_create_blob fdBlobArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = 1002u,
        .size = 4096,
    };
    auto fdResOpt =
        VirtioGpuResource::Create(features, 4096, kCtxId, 2002u, nullptr, &fdBlobArgs, nullptr);
    ASSERT_TRUE(fdResOpt.has_value());
    struct stream_renderer_handle outFd = {};
    EXPECT_EQ(fdResOpt->ExportBlob(&outFd), 0);
    EXPECT_EQ(outFd.os_handle, pipeFds[0]);
    EXPECT_EQ(outFd.handle_type, static_cast<uint32_t>(STREAM_HANDLE_TYPE_MEM_DMABUF));
    EXPECT_EQ(fdResOpt->ExportBlob(&outFd), -EINVAL);
    close(pipeFds[0]);

    // Unexported owned POSIX fd is closed automatically when VirtioGpuResource is destroyed.
    int leakFds[2] = {-1, -1};
    ASSERT_EQ(pipe(leakFds), 0);
    close(leakFds[1]);
    {
        ExternalObjectManager::get()->addBlobDescriptorInfo(
            kCtxId, 1003u, ManagedDescriptor(leakFds[0]), STREAM_HANDLE_TYPE_MEM_SHM, 0,
            std::nullopt);
        struct stream_renderer_create_blob unexportedBlobArgs = {
            .blob_mem = STREAM_BLOB_MEM_HOST3D,
            .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
            .blob_id = 1003u,
            .size = 4096,
        };
        auto unexportedResOpt = VirtioGpuResource::Create(features, 4096, kCtxId, 2003u, nullptr,
                                                          &unexportedBlobArgs, nullptr);
        ASSERT_TRUE(unexportedResOpt.has_value());
    }
    EXPECT_EQ(fcntl(leakFds[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
#endif
}

TEST(VirtioGpuResourceCreateTest, RejectsInvalidGuestHandleBlob) {
    FeatureSet features;
    features.ExternalBlob.setEnabled(true);
    struct stream_renderer_create_blob blobArgs = {};
    blobArgs.blob_mem = STREAM_BLOB_MEM_GUEST;
    blobArgs.blob_flags = STREAM_BLOB_FLAG_CREATE_GUEST_HANDLE;
    blobArgs.blob_id = 1;
    blobArgs.size = 4096;
    EXPECT_FALSE(
        VirtioGpuResource::Create(features, 4096, 1, 13, nullptr, &blobArgs, nullptr).has_value());
    struct stream_renderer_handle badHandle = {.os_handle = -1, .handle_type = 0};
    EXPECT_FALSE(VirtioGpuResource::Create(features, 4096, 1, 13, nullptr, &blobArgs, &badHandle)
                     .has_value());
}

#if defined(_WIN32)
TEST(VirtioGpuResourceCreateTest, AcceptsValidWin32GuestHandleBlob) {
    FeatureSet features;
    features.ExternalBlob.setEnabled(true);
    HANDLE event = CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr);
    ASSERT_NE(event, nullptr);
    constexpr uint32_t kCtxId = 91;
    constexpr uint64_t kBlobId = 9001;
    struct stream_renderer_create_blob blobArgs = {};
    blobArgs.blob_mem = STREAM_BLOB_MEM_GUEST;
    blobArgs.blob_flags = STREAM_BLOB_FLAG_CREATE_GUEST_HANDLE;
    blobArgs.blob_id = kBlobId;
    blobArgs.size = 4096;
    struct stream_renderer_handle handle = {
        .os_handle = static_cast<int64_t>(reinterpret_cast<intptr_t>(event)),
        .handle_type = STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32,
    };
    auto resOpt =
        VirtioGpuResource::Create(features, 4096, kCtxId, 9002u, nullptr, &blobArgs, &handle);
    if (!resOpt.has_value()) {
        CloseHandle(event);
    }
    ASSERT_TRUE(resOpt.has_value());
    auto descOpt = ExternalObjectManager::get()->removeBlobDescriptorInfo(kCtxId, kBlobId);
    ASSERT_TRUE(descOpt.has_value());
    EXPECT_TRUE(std::holds_alternative<ManagedDescriptor>(descOpt->descriptorInfo.descriptor));
}
#endif

TEST(VirtioGpuResourceCreateTest, RejectsGuestHandleBlobCombinedWith3DCreateArgs) {
    gfxstream::host::FeatureSet features;
    features.ExternalBlob.setEnabled(true);

    struct stream_renderer_resource_create_args createArgs = {
        .handle = 3001,
        .target = 2,
        .format = VIRGL_FORMAT_R8G8B8A8_UNORM,
        .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = 16,
        .height = 16,
        .depth = 1,
        .array_size = 1,
    };
    struct stream_renderer_create_blob createBlobArgs = {
        .blob_mem = STREAM_BLOB_MEM_GUEST,
        .blob_flags = STREAM_BLOB_FLAG_CREATE_GUEST_HANDLE,
        .blob_id = 500,
        .size = 4096,
    };
    struct stream_renderer_handle handle = {
        .os_handle = 1,
        .handle_type = STREAM_HANDLE_TYPE_MEM_DMABUF,
    };
    EXPECT_FALSE(
        VirtioGpuResource::Create(features, 4096, 1, 3001, &createArgs, &createBlobArgs, &handle)
            .has_value());
}

TEST(VirtioGpuResourceSyncLinearTest, RejectsPipeAndMissingFrameBuffer) {
    struct stream_renderer_resource_create_args pipeArgs = {
        .handle = 50,
        .target = 0,  // PIPE_BUFFER
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_CUSTOM,
        .width = 64,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    std::vector<uint8_t> backing(64, 0x11);
    struct iovec iov = {.iov_base = backing.data(), .iov_len = backing.size()};
    auto pipeResOpt = VirtioGpuResource::Create(&pipeArgs, &iov, 1);
    ASSERT_TRUE(pipeResOpt.has_value());
    EXPECT_EQ(pipeResOpt->ReadToLinear(), -EINVAL);

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
    snapshot::VirtioGpuResourceSnapshot bufSnap;
    bufSnap.set_id(51);
    bufSnap.set_type(static_cast<snapshot::VirtioGpuResourceType>(VirtioGpuResourceType::BUFFER));
    auto* bufArgs = bufSnap.mutable_create_args();
    bufArgs->set_id(51);
    bufArgs->set_target(0);
    bufArgs->set_format(VIRGL_FORMAT_R8_UNORM);
    bufArgs->set_bind(VIRGL_BIND_LINEAR);
    bufArgs->set_width(64);
    bufArgs->set_height(1);
    bufArgs->set_depth(1);
    bufArgs->set_array_size(1);
    auto bufResOpt = VirtioGpuResource::Restore(bufSnap);
    ASSERT_TRUE(bufResOpt.has_value());
    bufResOpt->AttachIov(&iov, 1);
    EXPECT_EQ(bufResOpt->ReadToLinear(), -EINVAL);
#endif  // GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT
}

TEST(VirtioGpuFrontendDuplicateIdTest, CreateResourceAndCreateBlobRejectDuplicateIds) {
    constexpr uint32_t kCtxId = 101;
    struct ContextCleanupGuard {
        uint32_t ctxId;
        ~ContextCleanupGuard() { ExternalObjectManager::get()->removeMappingsForContext(ctxId); }
    } cleanupGuard{kCtxId};
    auto renderer = std::make_shared<StubFrontendRenderer>();
    VirtioGpuFrontend frontend;
    ASSERT_EQ(frontend.init(renderer, nullptr, FeatureSet{}, [](void*, stream_renderer_fence*) {}),
              0);
    ASSERT_EQ(frontend.createContext(kCtxId, 4, "test", 0), 0);

    // createResource() rejects null args and duplicate resource IDs.
    EXPECT_EQ(frontend.createResource(nullptr, nullptr, 0), -EINVAL);
    struct stream_renderer_resource_create_args pipeArgs = {
        .handle = 77,
        .target = 0,
        .format = VIRGL_FORMAT_R8_UNORM,
        .bind = VIRGL_BIND_CUSTOM,
        .width = 64,
        .height = 1,
        .depth = 1,
        .array_size = 1,
    };
    ASSERT_EQ(frontend.createResource(&pipeArgs, nullptr, 0), 0);
    EXPECT_EQ(frontend.createResource(&pipeArgs, nullptr, 0), -EINVAL);

    // createBlob() rejects null args and cross-collisions with existing createResource() IDs
    // without consuming the ExternalObjectManager mapping.
    EXPECT_EQ(frontend.createBlob(kCtxId, 77, nullptr, nullptr), -EINVAL);

    alignas(4096) uint8_t page1[4096] = {};
    alignas(4096) uint8_t page2[4096] = {};
    constexpr uint64_t kBlobId1 = 701;
    constexpr uint64_t kBlobId2 = 702;
    auto owner1 = std::shared_ptr<void>(page1, [](void*) {});
    auto owner2 = std::shared_ptr<void>(page2, [](void*) {});
    ASSERT_TRUE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId1, page1, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page1), owner1));
    struct stream_renderer_create_blob blobArgs1 = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = kBlobId1,
        .size = sizeof(page1),
    };
    EXPECT_EQ(frontend.createBlob(kCtxId, 77, &blobArgs1, nullptr), -EINVAL);

    // Original mapping was not consumed by the rejected collision; a fresh ID succeeds.
    ASSERT_EQ(frontend.createBlob(kCtxId, 78, &blobArgs1, nullptr), 0);
    void* mappedAddr = nullptr;
    uint64_t mappedSize = 0;
    ASSERT_EQ(frontend.resourceMap(78, &mappedAddr, &mappedSize), 0);
    EXPECT_EQ(mappedAddr, page1);
    EXPECT_EQ(mappedSize, sizeof(page1));

    // Duplicate createBlob() ID fails without overwriting resource 78 or consuming blob 702.
    ASSERT_TRUE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId2, page2, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page2), owner2));
    struct stream_renderer_create_blob blobArgs2 = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = kBlobId2,
        .size = sizeof(page2),
    };
    EXPECT_EQ(frontend.createBlob(kCtxId, 78, &blobArgs2, nullptr), -EINVAL);

    mappedAddr = nullptr;
    mappedSize = 0;
    ASSERT_EQ(frontend.resourceMap(78, &mappedAddr, &mappedSize), 0);
    EXPECT_EQ(mappedAddr, page1);

    // After unref, the ID can be reused and consumes the untouched mapping for blob 702.
    frontend.unrefResource(78);
    ASSERT_EQ(frontend.createBlob(kCtxId, 78, &blobArgs2, nullptr), 0);
    mappedAddr = nullptr;
    mappedSize = 0;
    ASSERT_EQ(frontend.resourceMap(78, &mappedAddr, &mappedSize), 0);
    EXPECT_EQ(mappedAddr, page2);
    EXPECT_EQ(mappedSize, sizeof(page2));

    frontend.unrefResource(78);
    frontend.unrefResource(77);
    ASSERT_EQ(frontend.destroyContext(kCtxId), 0);
}

TEST(VirtioGpuFrontendMappingCleanupTest,
     DestroyContextRemovesUnclaimedMappingsWithoutDisturbingActiveResources) {
    constexpr uint32_t kCtx1 = 111;
    constexpr uint32_t kCtx2 = 112;
    alignas(4096) uint8_t claimedPage[4096] = {};
    alignas(4096) uint8_t unclaimedPage[4096] = {};
    alignas(4096) uint8_t collidingPage[4096] = {};
    alignas(4096) uint8_t otherCtxPage[4096] = {};

    bool claimedDestroyed = false;
    bool unclaimedDestroyed = false;
    bool collidingDestroyed = false;
    bool otherCtxDestroyed = false;

    auto* manager = ExternalObjectManager::get();
    struct ContextCleanupGuard {
        ExternalObjectManager* mgr;
        uint32_t ctx1;
        uint32_t ctx2;
        ~ContextCleanupGuard() {
            mgr->removeMappingsForContext(ctx1);
            mgr->removeMappingsForContext(ctx2);
        }
    } cleanupGuard{manager, kCtx1, kCtx2};

    auto renderer = std::make_shared<StubFrontendRenderer>();
    VirtioGpuFrontend frontend;
    ASSERT_EQ(frontend.init(renderer, nullptr, FeatureSet{}, [](void*, stream_renderer_fence*) {}),
              0);
    ASSERT_EQ(frontend.createContext(kCtx1, 4, "ctx1", 0), 0);
    ASSERT_EQ(frontend.createContext(kCtx2, 4, "ctx2", 0), 0);
    ASSERT_TRUE(manager->addMapping(
        kCtx1, 1, claimedPage, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(claimedPage),
        std::shared_ptr<void>(claimedPage, [&](void*) { claimedDestroyed = true; })));
    auto unclaimedOwner =
        std::shared_ptr<void>(unclaimedPage, [&](void*) { unclaimedDestroyed = true; });
    ASSERT_TRUE(manager->addMapping(kCtx1, 2, unclaimedPage, STREAM_RENDERER_MAP_CACHE_CACHED,
                                    sizeof(unclaimedPage), unclaimedOwner));
    // Re-registering the same backing for the same key is idempotent.
    ASSERT_TRUE(manager->addMapping(kCtx1, 2, unclaimedPage, STREAM_RENDERER_MAP_CACHE_CACHED,
                                    sizeof(unclaimedPage), unclaimedOwner));
    unclaimedOwner.reset();
    // Colliding on an existing pending key with a distinct backing is rejected, preserving the
    // original unclaimed entry.
    EXPECT_FALSE(manager->addMapping(
        kCtx1, 2, collidingPage, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(collidingPage),
        std::shared_ptr<void>(collidingPage, [&](void*) { collidingDestroyed = true; })));
    EXPECT_TRUE(collidingDestroyed);
    EXPECT_FALSE(unclaimedDestroyed);

    ASSERT_TRUE(manager->addMapping(
        kCtx2, 2, otherCtxPage, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(otherCtxPage),
        std::shared_ptr<void>(otherCtxPage, [&](void*) { otherCtxDestroyed = true; })));

    // Claim blob 1 into an active resource on ctx1; leave blob 2 unclaimed.
    struct stream_renderer_create_blob blobArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = 1,
        .size = sizeof(claimedPage),
    };
    ASSERT_EQ(frontend.createBlob(kCtx1, 201, &blobArgs, nullptr), 0);

    // destroyContext(ctx1) drops ctx1's unclaimed mapping, preserves ctx2's mapping,
    // and keeps the already-claimed active resource 201 alive.
    ASSERT_EQ(frontend.destroyContext(kCtx1), 0);
    EXPECT_TRUE(unclaimedDestroyed);
    EXPECT_FALSE(claimedDestroyed);
    EXPECT_FALSE(otherCtxDestroyed);
    EXPECT_FALSE(manager->removeMapping(kCtx1, 2).has_value());

    void* addr = nullptr;
    uint64_t size = 0;
    ASSERT_EQ(frontend.resourceMap(201, &addr, &size), 0);
    EXPECT_EQ(addr, claimedPage);
    EXPECT_EQ(size, sizeof(claimedPage));

    frontend.unrefResource(201);
    EXPECT_TRUE(claimedDestroyed);

    // ctx2's mapping survived ctx1 teardown and is dropped when ctx2 is destroyed.
    ASSERT_EQ(frontend.destroyContext(kCtx2), 0);
    EXPECT_TRUE(otherCtxDestroyed);
}

TEST(VirtioGpuResourceBlobOwnershipTest, MapValidatesBoundsBackingAndRetainsOwner) {
    gfxstream::host::FeatureSet features;
    constexpr uint32_t kCtxId = 91;
    constexpr uint64_t kBlobId = 92;
    constexpr uint32_t kResId = 93;

    alignas(4096) uint8_t page[4096] = {};
    bool backingDestroyed = false;
    struct MappingCleanupGuard {
        uint32_t ctxId;
        ~MappingCleanupGuard() { ExternalObjectManager::get()->removeMappingsForContext(ctxId); }
    } cleanupGuard{kCtxId};
    std::shared_ptr<void> owner(page, [&](void*) { backingDestroyed = true; });

    // addMapping() rejects invalid arguments (null backing / null addr / zero size).
    EXPECT_FALSE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId, page, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page), nullptr));
    EXPECT_FALSE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId, nullptr, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page), owner));
    EXPECT_FALSE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId, page, STREAM_RENDERER_MAP_CACHE_CACHED, 0, owner));

    ASSERT_TRUE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId, page, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page), owner));
    owner.reset();

    // Oversized blob request must fail Map().
    struct stream_renderer_create_blob oversizedArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = kBlobId,
        .size = sizeof(page) * 2,
    };
    auto oversizedRes = VirtioGpuResource::Create(features, 4096, kCtxId, kResId, nullptr,
                                                  &oversizedArgs, nullptr);
    ASSERT_TRUE(oversizedRes.has_value());
    void* addr = nullptr;
    uint64_t size = 0;
    EXPECT_EQ(-EINVAL, oversizedRes->Map(&addr, &size));
    EXPECT_FALSE(backingDestroyed);
    oversizedRes.reset();
    EXPECT_TRUE(backingDestroyed);

    // Valid owned mapping maps cleanly and retains owner until resource teardown.
    backingDestroyed = false;
    owner = std::shared_ptr<void>(page, [&](void*) { backingDestroyed = true; });
    ASSERT_TRUE(ExternalObjectManager::get()->addMapping(
        kCtxId, kBlobId, page, STREAM_RENDERER_MAP_CACHE_CACHED, sizeof(page), owner));
    owner.reset();
    struct stream_renderer_create_blob validSizeArgs = {
        .blob_mem = STREAM_BLOB_MEM_HOST3D,
        .blob_flags = STREAM_BLOB_FLAG_USE_MAPPABLE,
        .blob_id = kBlobId,
        .size = sizeof(page),
    };
    auto validRes = VirtioGpuResource::Create(features, 4096, kCtxId, kResId, nullptr,
                                              &validSizeArgs, nullptr);
    ASSERT_TRUE(validRes.has_value());
    ASSERT_EQ(0, validRes->Map(&addr, &size));
    EXPECT_EQ(page, addr);
    EXPECT_EQ(sizeof(page), size);
    EXPECT_FALSE(backingDestroyed);
    validRes.reset();
    EXPECT_TRUE(backingDestroyed);
}

}  // namespace
}  // namespace host
}  // namespace gfxstream
