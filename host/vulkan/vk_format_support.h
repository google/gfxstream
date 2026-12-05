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

#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace gfxstream {
namespace host {
namespace vk {

struct VulkanDispatch;

struct ImageSupportInfo {
    // Input parameters
    VkFormat format;
    VkImageType type;
    VkImageTiling tiling;
    VkImageCreateFlags createFlags;

    // Output parameters
    bool supported = false;
    VkImageUsageFlags usageFlags = 0;
    VkFormatProperties2 formatProps2{};
    uint32_t combinedImageSamplerDescriptorCount = 0;

    // External-memory resolution for this (format, tiling)
    VkExternalMemoryHandleTypeFlagBits externalHandleType =
        static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    VkExternalMemoryFeatureFlags externalMemoryFeatures = 0;
    std::optional<uint64_t> drmFormatModifier;
};

struct ImageSupportProbeConfig {
    bool supportsExternalMemoryCapabilities = false;
    bool supportsSamplerYcbcrConversion = false;
    VkExternalMemoryHandleTypeFlagBits defaultExternalHandleType =
        static_cast<VkExternalMemoryHandleTypeFlagBits>(0);

    // Optional per-format DMA-BUF fallback when defaultExternalHandleType fails.
    bool allowDmaBufFallback = false;
    bool supportsDrmFormatModifier = false;

    // Optional pre-resolved proc; falls back to ivk dispatch pointers if null.
    PFN_vkGetPhysicalDeviceImageFormatProperties2KHR getImageFormatProperties2 = nullptr;
};

struct DmaBufFormatProbeResult {
    bool supported = false;
    VkImageTiling tiling = VK_IMAGE_TILING_LINEAR;
    VkImageUsageFlags usageFlags = 0;
    VkFormatProperties2 formatProps2 = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, nullptr, {}};
    VkExternalMemoryFeatureFlags externalMemoryFeatures = 0;
    std::optional<uint64_t> drmFormatModifier;
};

struct LinearDrmFormatModifierImageCreatePlan {
    static constexpr uint64_t kDrmFormatModLinear = 0ULL;

    VkImageCreateInfo createInfo = {};
    VkExternalMemoryImageCreateInfo extImageCi = {};
    VkSubresourceLayout planeLayout = {};
    VkImageDrmFormatModifierExplicitCreateInfoEXT drmModExplicitCi = {};

    template <typename Fn>
    auto withChainedCreateInfo(Fn&& fn) const {
        VkImageDrmFormatModifierExplicitCreateInfoEXT localModCi = drmModExplicitCi;
        localModCi.pNext = nullptr;
        localModCi.pPlaneLayouts = &planeLayout;

        VkExternalMemoryImageCreateInfo localExtCi = extImageCi;
        localExtCi.pNext = &localModCi;

        VkImageCreateInfo localCi = createInfo;
        localCi.pNext = &localExtCi;
        return std::forward<Fn>(fn)(localCi);
    }
};

VkImageUsageFlags GetSupportedImageUsageFlags(const VkFormatProperties& formatProperties,
                                              VkImageTiling tiling);

DmaBufFormatProbeResult ProbeDmaBufFormat(
    const VulkanDispatch& ivk, VkPhysicalDevice physdev, VkFormat format,
    bool supportsDrmFormatModifier,
    PFN_vkGetPhysicalDeviceImageFormatProperties2KHR getImageFormatProperties2 = nullptr);

std::optional<LinearDrmFormatModifierImageCreatePlan> BuildLinearDrmFormatModifierImageCreatePlan(
    const VkImageCreateInfo& baseCreateInfo, VkExternalMemoryHandleTypeFlags externalHandleTypes,
    VkDeviceSize explicitRowPitch = 0);

VkResult CreateImageWithLinearDrmModifierFallback(
    VulkanDispatch* vk, VkDevice device, const VkImageCreateInfo& baseCreateInfo,
    VkExternalMemoryHandleTypeFlags externalHandleTypes, VkImage* outImage,
    VkImageCreateInfo* outEffectiveCreateInfo = nullptr);

class ImageSupport {
  public:
    static ImageSupport GetDefaultUnpopulatedImageSupport();

    void Populate(const VulkanDispatch& ivk, VkPhysicalDevice physdev,
                  const ImageSupportProbeConfig& config);

    bool IsFormatSupported(VkFormat format) const;

    const ImageSupportInfo* GetSupportedInfo(VkFormat format, VkImageTiling tiling) const;

    const ImageSupportInfo* GetPreferredSupportedInfo(VkFormat format,
                                                      VkImageTiling preferredTiling,
                                                      bool allowLinearFallback = false) const;

    VkExternalMemoryHandleTypeFlagBits GetExternalHandleType(VkFormat format) const;

    bool HasImportOnlyDmaBufFallback(bool supportsMemoryFdExport) const;

    void DisableImportOnlyDmaBufFallbacks(bool supportsMemoryFdExport);

    std::optional<uint32_t> GetNumberOfNeededCombinedImageSamplerDescriptors(VkFormat format) const;

  private:
    ImageSupport() = default;

    const ImageSupportInfo* findSupportedInfo(VkFormat format, VkImageTiling tiling) const;
    bool hasAnySupportedInfo(VkFormat format) const;

    VkExternalMemoryHandleTypeFlagBits mDefaultExternalHandleType =
        static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    std::vector<ImageSupportInfo> mSupportInfos;
};

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
