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

// This is an integration test that verifies that the GPU decoder returns the error color for ASTC
// blocks that don't have enough bits for their color endpoints, and only for those.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "vulkan/testing/VulkanTestHelper.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace testing {
namespace {

constexpr uint32_t kBlockSize = 4;

using Texels = std::array<uint32_t, kBlockSize * kBlockSize>;  // R is in the lowest byte

constexpr Texels allTexels(uint32_t color) {
    Texels texels = {};
    for (uint32_t& texel : texels) texel = color;
    return texels;
}

constexpr Texels kErrorColor = allTexels(0xffff00ff);

struct TestBlock {
    const char* description;
    std::array<uint8_t, 16> data;
    Texels expected;
};

// A block needs at least ceil(13 * n / 5) bits for n color endpoint values.
constexpr TestBlock kTestBlocks[] = {
    {"valid, constant color",
     {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x12, 0x12, 0x34, 0x34, 0x56, 0x56, 0x78,
      0x78},
     allTexels(0x78563412)},
    {"valid, exactly the 42 bits that 16 values need",  // expected texels are from astcenc
     {0x32, 0x32, 0x1b, 0x7b, 0x6e, 0xe5, 0xf0, 0x38, 0x05, 0xa8, 0xe2, 0x57, 0x5d, 0x2d, 0x3c,
      0x0f},
     {0xfffedbac, 0x4c744ec2, 0x97503585, 0x009966ff, 0xffffe1b0, 0x87583a92, 0x97503585,
      0x089563f9, 0xffffe3b1, 0x8f54388c, 0xb3432c6f, 0xffffe4b2, 0xffffe3b1, 0x686745ac,
      0xf324183c, 0xffffe4b2}},
    {"13 bits for 8 values", {0x53, 0x84, 0xab, 0x2a}, kErrorColor},
    {"1 bit for 4 values", {0x53, 0x0c}, kErrorColor},
    {"-1 bits for 4 values, the dual plane selector overlaps with the header",
     {0x53, 0x0c, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff},
     kErrorColor},
    {"-4 bits for 18 values, the extra CEM overlaps with the header",
     {0x53, 0x14, 0x80, 0x01},
     kErrorColor},
};
constexpr uint32_t kNumBlocks = std::size(kTestBlocks);

class AstcErrorColorTest : public ::testing::Test {
   protected:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };

    void SetUp() override {
        vkTest.failOnValidationErrors(false);
        vkTest.initialize(
            {.deviceFeatures = {.textureCompressionASTC_LDR = true}, .forceAstcEmulation = true});
    }

    Image createImage(VkFormat format, VkExtent3D extent, VkImageUsageFlags usage) {
        VkImageCreateInfo imageInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = extent,
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = usage,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        Image result;
        VK_CHECK(vk.vkCreateImage(vkTest.device(), &imageInfo, nullptr, &result.image));

        VkMemoryRequirements requirements;
        vk.vkGetImageMemoryRequirements(vkTest.device(), result.image, &requirements);
        VkMemoryAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size,
            .memoryTypeIndex = vkTest.findMemoryType(requirements.memoryTypeBits,
                                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
        };
        VK_CHECK(vk.vkAllocateMemory(vkTest.device(), &allocInfo, nullptr, &result.memory));
        VK_CHECK(vk.vkBindImageMemory(vkTest.device(), result.image, result.memory, 0));
        return result;
    }

    void destroyImage(const Image& image) {
        vk.vkDestroyImage(vkTest.device(), image.image, nullptr);
        vk.vkFreeMemory(vkTest.device(), image.memory, nullptr);
    }

    VulkanTestHelper vkTest;
    VkDecoderTestDispatch& vk = vkTest.vk();
};

TEST_F(AstcErrorColorTest, TooFewBitsForColorEndpoints) {
    // One ASTC block after the other in a single row.
    const VkExtent3D extent = {kNumBlocks * kBlockSize, kBlockSize, 1};
    const VkDeviceSize bufferSize = extent.width * extent.height * sizeof(uint32_t);

    VkBuffer buffer = VK_NULL_HANDLE;  // for the ASTC blocks, and then for the decoded texels
    VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
    vkTest.createBuffer(bufferSize,
                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        buffer, bufferMemory);
    void* mapped = nullptr;
    VK_CHECK(vk.vkMapMemory(vkTest.device(), bufferMemory, 0, bufferSize, 0, &mapped));
    for (uint32_t i = 0; i < kNumBlocks; ++i) {
        std::memcpy(static_cast<uint8_t*>(mapped) + i * sizeof(kTestBlocks[i].data),
                    kTestBlocks[i].data.data(), sizeof(kTestBlocks[i].data));
    }

    const Image astc =
        createImage(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, extent,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT);
    const Image rgba =
        createImage(VK_FORMAT_R8G8B8A8_UNORM, extent,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    const VkImageSubresourceLayers layers = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                             .layerCount = 1};
    const VkBufferImageCopy copy = {.imageSubresource = layers, .imageExtent = extent};
    const VkOffset3D end = {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height),
                            1};
    const VkImageBlit blit = {.srcSubresource = layers,
                              .srcOffsets = {{0, 0, 0}, end},
                              .dstSubresource = layers,
                              .dstOffsets = {{0, 0, 0}, end}};

    VkCommandBuffer cmdBuf = vkTest.beginCommandBuffer();
    vkTest.transitionImageLayout(cmdBuf, astc.image, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk.vkCmdCopyBufferToImage(cmdBuf, buffer, astc.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                              &copy);
    // This runs the decoder. The blit reads the decoded image, vkCmdCopyImageToBuffer() wouldn't.
    vkTest.transitionImageLayout(cmdBuf, astc.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkTest.transitionImageLayout(cmdBuf, rgba.image, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk.vkCmdBlitImage(cmdBuf, astc.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rgba.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    vkTest.transitionImageLayout(cmdBuf, rgba.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vk.vkCmdCopyImageToBuffer(cmdBuf, rgba.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                              &copy);
    vkTest.submitCommandBuffer(cmdBuf);

    std::vector<uint32_t> decoded(extent.width * extent.height);
    std::memcpy(decoded.data(), mapped, bufferSize);
    vk.vkUnmapMemory(vkTest.device(), bufferMemory);

    for (uint32_t i = 0; i < kNumBlocks; ++i) {
        Texels actual;
        for (uint32_t t = 0; t < actual.size(); ++t) {
            const uint32_t x = i * kBlockSize + t % kBlockSize, y = t / kBlockSize;
            actual[t] = decoded[y * extent.width + x];
        }
        EXPECT_EQ(actual, kTestBlocks[i].expected) << kTestBlocks[i].description;
    }

    destroyImage(astc);
    destroyImage(rgba);
    vk.vkDestroyBuffer(vkTest.device(), buffer, nullptr);
    vk.vkFreeMemory(vkTest.device(), bufferMemory, nullptr);
}

}  // namespace
}  // namespace testing
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
