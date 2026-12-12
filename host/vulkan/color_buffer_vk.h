// Copyright 2023 The Android Open Source Project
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

#pragma once

#include <vulkan/vulkan.h>

#include <memory>
#include <vector>

#include "gfxstream/host/external_object_manager.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
#include "render-utils/Renderer.h"
#include "render-utils/stream.h"

namespace gfxstream {
namespace host {
namespace vk {

enum class SaveImageBehavior {
    SaveImageContent,
    SkipImageContent,
};

enum class LoadImageBehavior {
    LoadImageContent,
    SkipImageContent,
};

class VkEmulation;

struct ColorBufferVkImageInfo {
    uint32_t id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    VkImage image = VK_NULL_HANDLE;
    VkImageView imageView = VK_NULL_HANDLE;
    VkImageCreateInfo imageCreateInfoShallow = {};
    GfxstreamFormat imageFormat = GfxstreamFormat::UNKNOWN;
    VkImageLayout preBorrowLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t preBorrowQueueFamilyIndex = 0;
    VkImageLayout postBorrowLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t postBorrowQueueFamilyIndex = 0;
};

class ColorBufferVk {
   public:
    static std::unique_ptr<ColorBufferVk> create(VkEmulation& emulationVk, uint32_t handle,
                                                 uint32_t width, uint32_t height,
                                                 GfxstreamFormat format, bool vulkanOnly,
                                                 uint32_t memoryProperty, uint32_t mipLevels);

    static std::unique_ptr<ColorBufferVk> import(
        VkEmulation& emulationVk, uint32_t handle,
        const struct ::stream_renderer_handle* importHandle,
        const struct ::stream_renderer_import_data* importData);

    ~ColorBufferVk();

    bool readToBytes(std::vector<uint8_t>* outBytes);
    bool readToBytes(uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* outBytes,
                     uint64_t outBytesSize);
    bool readPixelsScaled(int pixelsWidth, int pixelsHeight, int pixelsRotation, const Rect& rect,
                          GfxstreamFormat pixelsFormat, void* outPixels,
                          const std::optional<std::array<float, 16>>& colorTransform);

    bool updateFromBytes(const std::vector<uint8_t>& bytes);
    bool updateFromBytes(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* bytes);
    bool updateFromBytes(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* bytes,
                         size_t bytesSize);

    std::unique_ptr<ColorBufferVkImageInfo> prepareForComposition(bool colorBufferIsTarget);
    std::unique_ptr<ColorBufferVkImageInfo> prepareForDisplay();

    bool onLoad(gfxstream::Stream* stream, LoadImageBehavior behavior);
    bool onSave(gfxstream::Stream* stream, SaveImageBehavior behavior);

    std::optional<BlobDescriptorInfo> exportBlob();

   private:
    ColorBufferVk(VkEmulation& emulationVk, uint32_t handle);

    VkEmulation& mVkEmulation;

    const uint32_t mHandle;
};

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
