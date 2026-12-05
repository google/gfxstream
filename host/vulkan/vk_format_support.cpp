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

#include "vk_format_support.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

#include "gfxstream/Macros.h"
#include "gfxstream/common/logging.h"
#include "vk_format_utils.h"
#include "vulkan_dispatch.h"

namespace gfxstream {
namespace host {
namespace vk {

namespace {

PFN_vkGetPhysicalDeviceImageFormatProperties2KHR resolveGetImageFormatProperties2(
    const VulkanDispatch& ivk,
    PFN_vkGetPhysicalDeviceImageFormatProperties2KHR overrideFunc) {
    if (overrideFunc) {
        return overrideFunc;
    }
    return ivk.vkGetPhysicalDeviceImageFormatProperties2
               ? ivk.vkGetPhysicalDeviceImageFormatProperties2
               : ivk.vkGetPhysicalDeviceImageFormatProperties2KHR;
}

uint32_t getSinglePlaneDmaBufFallbackBpp(VkFormat format) {
    if (formatRequiresSamplerYcbcrConversion(format)) {
        return 0;
    }
    const auto blockInfo = getCopyTexelBlockInfo(format, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!blockInfo || blockInfo->width != 1 || blockInfo->height != 1 || blockInfo->depth != 1 ||
        blockInfo->sizeBytes == 0 || blockInfo->sizeBytes == 3) {
        return 0;
    }
    return blockInfo->sizeBytes;
}

bool isSinglePlaneDmaBufFallbackCandidate(VkFormat format) {
    return getSinglePlaneDmaBufFallbackBpp(format) != 0;
}

bool populateImageSupportEntry(const VulkanDispatch& ivk, VkPhysicalDevice physdev,
                               const ImageSupportProbeConfig& config,
                               PFN_vkGetPhysicalDeviceImageFormatProperties2KHR getImageFormatProps2,
                               ImageSupportInfo* info) {
    info->supported = false;
    info->externalHandleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    info->externalMemoryFeatures = 0;
    info->drmFormatModifier = std::nullopt;
    info->combinedImageSamplerDescriptorCount = 0;

    // Currently there is nothing special we need to do about
    // VkFormatProperties2, so just use the normal version
    // and put it in the format2 struct.
    VkFormatProperties outFormatProps = {};
    ivk.vkGetPhysicalDeviceFormatProperties(physdev, info->format, &outFormatProps);

    info->formatProps2 = {
        VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        nullptr,
        outFormatProps,
    };

    info->usageFlags = GetSupportedImageUsageFlags(outFormatProps, info->tiling);
    if (info->usageFlags == 0) {
        info->supported = false;
        return true;
    }

    if (!config.supportsExternalMemoryCapabilities || !getImageFormatProps2) {
        VkImageFormatProperties outImageFormatProps = {};
        VkResult res = ivk.vkGetPhysicalDeviceImageFormatProperties(
            physdev, info->format, info->type, info->tiling, info->usageFlags, info->createFlags,
            &outImageFormatProps);

        if (res != VK_SUCCESS) {
            if (res == VK_ERROR_FORMAT_NOT_SUPPORTED) {
                info->supported = false;
                return true;
            }
            GFXSTREAM_ERROR(
                "vkGetPhysicalDeviceImageFormatProperties query "
                "failed with %s "
                "for format 0x%x type 0x%x usage 0x%x flags 0x%x",
                string_VkResult(res), info->format, info->type, info->usageFlags,
                info->createFlags);
            return false;
        }

        info->supported = true;
        info->externalHandleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
        info->externalMemoryFeatures = 0;

        GFXSTREAM_DEBUG("Supported (not externally): %s %s %s %s %s", string_VkFormat(info->format),
                        string_VkImageType(info->type), string_VkImageTiling(info->tiling),
                        string_VkImageUsageFlags(info->usageFlags).c_str(),
                        string_VkImageCreateFlags(info->createFlags).c_str());

        return true;
    }

    VkPhysicalDeviceImageFormatInfo2 formatInfo2 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        nullptr,
        info->format,
        info->type,
        info->tiling,
        info->usageFlags,
        info->createFlags,
    };

    VkImageFormatProperties2 outProps2 = {
        VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        nullptr,
        {},
    };

    VkPhysicalDeviceExternalImageFormatInfo extInfo = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        nullptr,
        static_cast<VkExternalMemoryHandleTypeFlagBits>(0),
    };

    VkExternalImageFormatProperties outExternalProps = {
        VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
        nullptr,
        {},
    };

    const bool queryYcbcrConversionProps =
        config.supportsSamplerYcbcrConversion &&
        formatRequiresSamplerYcbcrConversion(info->format);
    VkSamplerYcbcrConversionImageFormatProperties outYcbcrProps = {
        VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES,
        nullptr,
        0,
    };

    if (queryYcbcrConversionProps) {
        outProps2.pNext = &outYcbcrProps;
    }
    const bool hasDefaultExtHandle =
        config.defaultExternalHandleType != static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    if (hasDefaultExtHandle) {
        extInfo.handleType = config.defaultExternalHandleType;
        formatInfo2.pNext = &extInfo;
        outExternalProps.pNext = outProps2.pNext;
        outProps2.pNext = &outExternalProps;
    }

    VkResult res = getImageFormatProps2(physdev, &formatInfo2, &outProps2);

    if (res != VK_SUCCESS) {
        if (res == VK_ERROR_FORMAT_NOT_SUPPORTED) {
            GFXSTREAM_DEBUG("Not Supported: %s %s %s %s %s", string_VkFormat(info->format),
                            string_VkImageType(info->type), string_VkImageTiling(info->tiling),
                            string_VkImageUsageFlags(info->usageFlags).c_str(),
                            string_VkImageCreateFlags(info->createFlags).c_str());

            info->supported = false;
            return true;
        }
        GFXSTREAM_ERROR(
            "vkGetPhysicalDeviceImageFormatProperties2KHR query "
            "failed with %s "
            "for format 0x%x type 0x%x usage 0x%x flags 0x%x",
            string_VkResult(res), info->format, info->type, info->usageFlags, info->createFlags);
        return false;
    }

    info->supported = true;
    if (queryYcbcrConversionProps) {
        info->combinedImageSamplerDescriptorCount =
            outYcbcrProps.combinedImageSamplerDescriptorCount;
    }

    const VkExternalMemoryFeatureFlags featureFlags =
        outExternalProps.externalMemoryProperties.externalMemoryFeatures;
    const VkExternalMemoryHandleTypeFlags compatibleHandleTypes =
        outExternalProps.externalMemoryProperties.compatibleHandleTypes;

    info->externalHandleType = config.defaultExternalHandleType;
    info->externalMemoryFeatures = hasDefaultExtHandle ? featureFlags : 0;

    const bool externalMemorySupported =
        hasDefaultExtHandle && (config.defaultExternalHandleType & compatibleHandleTypes) &&
        (VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT & featureFlags) &&
        (VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT & featureFlags);

    const bool requiresDedicatedAllocation =
        (VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT & featureFlags);

    GFXSTREAM_DEBUG("Supported: %s %s %s %s %s, supportsExternalMemory? %d, requiresDedicated? %d",
                    string_VkFormat(info->format), string_VkImageType(info->type),
                    string_VkImageTiling(info->tiling),
                    string_VkImageUsageFlags(info->usageFlags).c_str(),
                    string_VkImageCreateFlags(info->createFlags).c_str(), externalMemorySupported,
                    requiresDedicatedAllocation);

    return true;
}

}  // namespace

VkImageUsageFlags GetSupportedImageUsageFlags(const VkFormatProperties& formatProperties,
                                              VkImageTiling tiling) {
    constexpr std::pair<VkFormatFeatureFlags, VkImageUsageFlags> kFormatUsagePairs[] = {
        {VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT},
        {VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT,
         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT},
        {VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, VK_IMAGE_USAGE_SAMPLED_BIT},
        {VK_FORMAT_FEATURE_TRANSFER_SRC_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT},
        {VK_FORMAT_FEATURE_TRANSFER_DST_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT},
        {VK_FORMAT_FEATURE_BLIT_SRC_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT},
    };
    const VkFormatFeatureFlags tilingFeatures = (tiling == VK_IMAGE_TILING_OPTIMAL)
                                                    ? formatProperties.optimalTilingFeatures
                                                    : formatProperties.linearTilingFeatures;

    VkImageUsageFlags usage = 0;
    for (const auto& [featureFlags, usageFlags] : kFormatUsagePairs) {
        if (tilingFeatures & featureFlags) {
            usage |= usageFlags;
        }
    }
    return usage;
}

DmaBufFormatProbeResult ProbeDmaBufFormat(
    const VulkanDispatch& ivk, VkPhysicalDevice physdev, VkFormat format,
    bool supportsDrmFormatModifier,
    PFN_vkGetPhysicalDeviceImageFormatProperties2KHR getImageFormatProperties2) {
    DmaBufFormatProbeResult result;
    auto getImgFmtProps2 = resolveGetImageFormatProperties2(ivk, getImageFormatProperties2);
    if (!getImgFmtProps2 || !isSinglePlaneDmaBufFallbackCandidate(format)) {
        return result;
    }

    auto probe = [&](VkImageTiling tiling, VkImageUsageFlags usage, const void* extInfoNext,
                     VkExternalMemoryFeatureFlags* outFeatures) {
        if (usage == 0) {
            return false;
        }
        VkPhysicalDeviceExternalImageFormatInfo extInfo = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .pNext = extInfoNext,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkPhysicalDeviceImageFormatInfo2 fmtInfo2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &extInfo,
            .format = format,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = tiling,
            .usage = usage,
            .flags = 0,
        };
        VkExternalImageFormatProperties outExtProps = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
        };
        VkImageFormatProperties2 outProps2 = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext = &outExtProps,
        };
        if (getImgFmtProps2(physdev, &fmtInfo2, &outProps2) != VK_SUCCESS) {
            return false;
        }
        const auto& extMemProps = outExtProps.externalMemoryProperties;
        const VkExternalMemoryFeatureFlags feats = extMemProps.externalMemoryFeatures;
        if ((extMemProps.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) ==
                0 ||
            (feats & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0) {
            return false;
        }
        *outFeatures = feats;
        return true;
    };

    VkFormatProperties fmtProps = {};
    ivk.vkGetPhysicalDeviceFormatProperties(physdev, format, &fmtProps);
    const VkImageUsageFlags linearUsage =
        GetSupportedImageUsageFlags(fmtProps, VK_IMAGE_TILING_LINEAR);
    VkExternalMemoryFeatureFlags feats = 0;
    if (probe(VK_IMAGE_TILING_LINEAR, linearUsage, nullptr, &feats)) {
        result.supported = true;
        result.tiling = VK_IMAGE_TILING_LINEAR;
        result.usageFlags = linearUsage;
        result.formatProps2 = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, nullptr, fmtProps};
        result.externalMemoryFeatures = feats;
        return result;
    }

    if (!supportsDrmFormatModifier) {
        return result;
    }

    auto getFmtProps2 = ivk.vkGetPhysicalDeviceFormatProperties2
                            ? ivk.vkGetPhysicalDeviceFormatProperties2
                            : ivk.vkGetPhysicalDeviceFormatProperties2KHR;
    if (!getFmtProps2) {
        return result;
    }

    VkDrmFormatModifierPropertiesListEXT modList = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 fmtProps2 = {
        .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
        .pNext = &modList,
    };
    getFmtProps2(physdev, format, &fmtProps2);
    std::vector<VkDrmFormatModifierPropertiesEXT> mods(modList.drmFormatModifierCount);
    if (!mods.empty()) {
        modList.pDrmFormatModifierProperties = mods.data();
        getFmtProps2(physdev, format, &fmtProps2);
    }

    for (const auto& mod : mods) {
        if (mod.drmFormatModifier != LinearDrmFormatModifierImageCreatePlan::kDrmFormatModLinear ||
            mod.drmFormatModifierPlaneCount != 1) {
            continue;
        }
        const VkFormatProperties modFmtProps = {
            .linearTilingFeatures = mod.drmFormatModifierTilingFeatures,
        };
        const VkImageUsageFlags modUsage =
            GetSupportedImageUsageFlags(modFmtProps, VK_IMAGE_TILING_LINEAR);
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .pNext = nullptr,
            .drmFormatModifier = LinearDrmFormatModifierImageCreatePlan::kDrmFormatModLinear,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (probe(VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, modUsage, &drmModInfo, &feats)) {
            result.supported = true;
            result.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            result.usageFlags = modUsage;
            result.formatProps2 = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, nullptr, modFmtProps};
            result.externalMemoryFeatures = feats;
            result.drmFormatModifier = LinearDrmFormatModifierImageCreatePlan::kDrmFormatModLinear;
            return result;
        }
    }

    return result;
}

std::optional<LinearDrmFormatModifierImageCreatePlan> BuildLinearDrmFormatModifierImageCreatePlan(
    const VkImageCreateInfo& baseCreateInfo, VkExternalMemoryHandleTypeFlags externalHandleTypes,
    VkDeviceSize explicitRowPitch) {
    const uint32_t bpp = getSinglePlaneDmaBufFallbackBpp(baseCreateInfo.format);
    if (externalHandleTypes == 0 || baseCreateInfo.imageType != VK_IMAGE_TYPE_2D ||
        baseCreateInfo.mipLevels != 1 || baseCreateInfo.arrayLayers != 1 ||
        baseCreateInfo.samples != VK_SAMPLE_COUNT_1_BIT || baseCreateInfo.extent.width == 0 ||
        baseCreateInfo.extent.height == 0 || baseCreateInfo.extent.depth != 1 || bpp == 0) {
        return std::nullopt;
    }
    const VkDeviceSize minRowPitch = static_cast<VkDeviceSize>(baseCreateInfo.extent.width) * bpp;
    if (explicitRowPitch != 0 && explicitRowPitch < minRowPitch) {
        return std::nullopt;
    }
    const VkDeviceSize rowPitch = explicitRowPitch != 0 ? explicitRowPitch : minRowPitch;

    LinearDrmFormatModifierImageCreatePlan plan;
    plan.createInfo = baseCreateInfo;
    plan.createInfo.pNext = nullptr;
    plan.createInfo.flags &= ~static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
    plan.createInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    plan.createInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    plan.createInfo.queueFamilyIndexCount = 0;
    plan.createInfo.pQueueFamilyIndices = nullptr;
    plan.createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    plan.extImageCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = externalHandleTypes,
    };
    plan.planeLayout = {
        .offset = 0,
        .size = 0,
        .rowPitch = rowPitch,
        .arrayPitch = 0,
        .depthPitch = 0,
    };
    plan.drmModExplicitCi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .pNext = nullptr,
        .drmFormatModifier = LinearDrmFormatModifierImageCreatePlan::kDrmFormatModLinear,
        .drmFormatModifierPlaneCount = 1,
        .pPlaneLayouts = nullptr,
    };
    return plan;
}

VkResult CreateImageWithLinearDrmModifierFallback(
    VulkanDispatch* vk, VkDevice device, const VkImageCreateInfo& baseCreateInfo,
    VkExternalMemoryHandleTypeFlags externalHandleTypes, VkImage* outImage,
    VkImageCreateInfo* outEffectiveCreateInfo) {
    if (!vk || !outImage) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint32_t bpp = getSinglePlaneDmaBufFallbackBpp(baseCreateInfo.format);
    if (bpp == 0) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    const VkDeviceSize minRowPitch = static_cast<VkDeviceSize>(baseCreateInfo.extent.width) * bpp;
    const VkDeviceSize alignedPitch = ALIGN(minRowPitch, 64u);
    const VkDeviceSize pitches[2] = {alignedPitch, VkDeviceSize(0)};
    const size_t pitchCount = alignedPitch != minRowPitch ? 2u : 1u;
    VkResult res = VK_ERROR_FORMAT_NOT_SUPPORTED;
    for (size_t i = 0; i < pitchCount; ++i) {
        auto modPlan = BuildLinearDrmFormatModifierImageCreatePlan(
            baseCreateInfo, externalHandleTypes, pitches[i]);
        if (!modPlan) {
            continue;
        }
        res = modPlan->withChainedCreateInfo([&](const VkImageCreateInfo& ci) {
            return vk->vkCreateImage(device, &ci, nullptr, outImage);
        });
        if (res == VK_SUCCESS) {
            if (outEffectiveCreateInfo) {
                *outEffectiveCreateInfo = modPlan->createInfo;
            }
            return VK_SUCCESS;
        }
    }
    return res;
}

/*static*/ ImageSupport ImageSupport::GetDefaultUnpopulatedImageSupport() {
    struct ImageFeatureCombo {
        VkFormat format;
        VkImageCreateFlags createFlags = 0;
    };
    // Set the mutable flag for RGB UNORM formats so that the created image can also be sampled in
    // the sRGB Colorspace. See
    // https://chromium-review.googlesource.com/c/chromiumos/platform/minigbm/+/3827672/comments/77db9cb3_60663a6a
    // for details. Keep each unflagged fallback entry after its flagged entry because
    // GetSupportedInfo() returns the first supported match.
    std::vector<ImageFeatureCombo> combos = {
        // Cover all the gralloc formats
        {VK_FORMAT_R8G8B8A8_UNORM,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_R8G8B8A8_UNORM},
        {VK_FORMAT_R8G8B8_UNORM,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_R8G8B8_UNORM},

        {VK_FORMAT_R5G6B5_UNORM_PACK16},
        {VK_FORMAT_A1R5G5B5_UNORM_PACK16},

        {VK_FORMAT_R16G16B16A16_SFLOAT},
        {VK_FORMAT_R16G16B16_SFLOAT},

        {VK_FORMAT_B8G8R8A8_UNORM,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_B8G8R8A8_UNORM},

        {VK_FORMAT_B4G4R4A4_UNORM_PACK16,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_B4G4R4A4_UNORM_PACK16},
        {VK_FORMAT_R4G4B4A4_UNORM_PACK16,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_R4G4B4A4_UNORM_PACK16},

        {VK_FORMAT_R8_UNORM,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_R8_UNORM},
        {VK_FORMAT_R16_UNORM,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT},
        {VK_FORMAT_R16_UNORM},

        {VK_FORMAT_A2R10G10B10_UINT_PACK32},
        {VK_FORMAT_A2R10G10B10_UNORM_PACK32},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32},

        // Compressed texture formats
        {VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK},
        {VK_FORMAT_ASTC_4x4_UNORM_BLOCK},

        // YUV formats used in Android
        {VK_FORMAT_G8_B8R8_2PLANE_420_UNORM},
        {VK_FORMAT_G8_B8R8_2PLANE_422_UNORM},
        {VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM},
        {VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM},
        {VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16},
        {VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16},
    };

    std::vector<VkImageType> types = {
        VK_IMAGE_TYPE_2D,
    };

    std::vector<VkImageTiling> tilings = {
        VK_IMAGE_TILING_LINEAR,
        VK_IMAGE_TILING_OPTIMAL,
    };

    ImageSupport imageSupport = {};

    for (auto combo : combos) {
        for (auto t : types) {
            for (auto ti : tilings) {
                imageSupport.mSupportInfos.emplace_back(ImageSupportInfo{
                    .format = combo.format,
                    .type = t,
                    .tiling = ti,
                    .createFlags = combo.createFlags,
                });
            }
        }
    }

    // Add depth attachment cases
    std::vector<ImageFeatureCombo> depthCombos = {
        // Depth formats
        {VK_FORMAT_D16_UNORM},
        {VK_FORMAT_X8_D24_UNORM_PACK32},
        {VK_FORMAT_D24_UNORM_S8_UINT},
        {VK_FORMAT_D32_SFLOAT},
        {VK_FORMAT_D32_SFLOAT_S8_UINT},
    };

    for (auto combo : depthCombos) {
        for (auto t : types) {
            imageSupport.mSupportInfos.emplace_back(ImageSupportInfo{
                .format = combo.format,
                .type = t,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .createFlags = combo.createFlags,
            });
        }
    }

    return imageSupport;
}

void ImageSupport::Populate(const VulkanDispatch& ivk, VkPhysicalDevice physdev,
                            const ImageSupportProbeConfig& config) {
    auto getImageFormatProps2 =
        resolveGetImageFormatProperties2(ivk, config.getImageFormatProperties2);
    mDefaultExternalHandleType =
        (config.supportsExternalMemoryCapabilities && getImageFormatProps2)
            ? config.defaultExternalHandleType
            : static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    mSupportInfos.erase(
        std::remove_if(mSupportInfos.begin(), mSupportInfos.end(),
                       [](const ImageSupportInfo& info) {
                           return info.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ||
                                  info.drmFormatModifier.has_value();
                       }),
        mSupportInfos.end());

    for (auto& supportInfo : mSupportInfos) {
        populateImageSupportEntry(ivk, physdev, config, getImageFormatProps2, &supportInfo);
    }

    if (!config.allowDmaBufFallback || !config.supportsExternalMemoryCapabilities ||
        config.defaultExternalHandleType == static_cast<VkExternalMemoryHandleTypeFlagBits>(0) ||
        !getImageFormatProps2) {
        return;
    }

    std::unordered_set<VkFormat> probedFormats;
    std::vector<ImageSupportInfo> fallbackEntries;
    for (const auto& info : mSupportInfos) {
        if (!probedFormats.insert(info.format).second || hasAnySupportedInfo(info.format)) {
            continue;
        }
        DmaBufFormatProbeResult probe = ProbeDmaBufFormat(
            ivk, physdev, info.format, config.supportsDrmFormatModifier, getImageFormatProps2);
        if (!probe.supported) {
            continue;
        }
        fallbackEntries.push_back(ImageSupportInfo{
            .format = info.format,
            .type = VK_IMAGE_TYPE_2D,
            .tiling = probe.tiling,
            .createFlags = 0,
            .supported = true,
            .usageFlags = probe.usageFlags,
            .formatProps2 = probe.formatProps2,
            .externalHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
            .externalMemoryFeatures = probe.externalMemoryFeatures,
            .drmFormatModifier = probe.drmFormatModifier,
        });
        GFXSTREAM_INFO(
            "Using upfront DMA_BUF_BIT_EXT fallback for format %s (tiling=%s, usage=0x%x, "
            "features=0x%x)",
            string_VkFormat(info.format), string_VkImageTiling(probe.tiling), probe.usageFlags,
            probe.externalMemoryFeatures);
    }
    mSupportInfos.insert(mSupportInfos.end(), fallbackEntries.begin(), fallbackEntries.end());
}

bool ImageSupport::IsFormatSupported(VkFormat format) const {
    bool supported = !formatIsDepthOrStencil(format);
    // TODO(b/356603558): add proper Vulkan querying, for now preserve existing assumption
    if (!supported) {
        for (const ImageSupportInfo& supportInfo : mSupportInfos) {
            // Only enable depth/stencil if it is usable as an attachment
            if (supportInfo.format == format &&
                formatIsDepthOrStencil(supportInfo.format) &&
                supportInfo.supported &&
                supportInfo.formatProps2.formatProperties.optimalTilingFeatures &
                    VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                supported = true;
            }
        }
    }
    return supported;
}

const ImageSupportInfo* ImageSupport::findSupportedInfo(VkFormat format,
                                                        VkImageTiling tiling) const {
    for (const auto& supportInfo : mSupportInfos) {
        if (supportInfo.format == format && supportInfo.tiling == tiling && supportInfo.supported) {
            return &supportInfo;
        }
    }
    return nullptr;
}

bool ImageSupport::hasAnySupportedInfo(VkFormat format) const {
    for (const auto& supportInfo : mSupportInfos) {
        if (supportInfo.format == format && supportInfo.supported) {
            return true;
        }
    }
    return false;
}

const ImageSupportInfo* ImageSupport::GetSupportedInfo(VkFormat format,
                                                       VkImageTiling tiling) const {
    if (const ImageSupportInfo* info = findSupportedInfo(format, tiling)) {
        return info;
    }
    GFXSTREAM_WARNING("Could not find support info for format: %s [%d] and tiling: %d",
                      string_VkFormat(format), (int)format, (int)tiling);
    return nullptr;
}

const ImageSupportInfo* ImageSupport::GetPreferredSupportedInfo(VkFormat format,
                                                                  VkImageTiling preferredTiling,
                                                                  bool allowLinearFallback) const {
    if (const ImageSupportInfo* info = findSupportedInfo(format, preferredTiling)) {
        return info;
    }
    if (allowLinearFallback) {
        if (preferredTiling != VK_IMAGE_TILING_LINEAR) {
            if (const ImageSupportInfo* info = findSupportedInfo(format, VK_IMAGE_TILING_LINEAR)) {
                return info;
            }
        }
        if (preferredTiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
            if (const ImageSupportInfo* info =
                    findSupportedInfo(format, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)) {
                return info;
            }
        }
    }
    GFXSTREAM_WARNING("Could not find support info for format: %s [%d] (preferred tiling: %d)",
                      string_VkFormat(format), (int)format, (int)preferredTiling);
    return nullptr;
}

VkExternalMemoryHandleTypeFlagBits ImageSupport::GetExternalHandleType(VkFormat format) const {
    bool hasDmaBufFallback = false;
    for (const auto& info : mSupportInfos) {
        if (info.format != format || !info.supported) {
            continue;
        }
        if (info.externalHandleType == mDefaultExternalHandleType) {
            return mDefaultExternalHandleType;
        }
        if (info.externalHandleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
            hasDmaBufFallback = true;
        }
    }
    return hasDmaBufFallback ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                             : mDefaultExternalHandleType;
}

bool ImageSupport::HasImportOnlyDmaBufFallback(bool supportsMemoryFdExport) const {
    if (mDefaultExternalHandleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        return false;
    }
    for (const auto& info : mSupportInfos) {
        if (!info.supported ||
            info.externalHandleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
            continue;
        }
        const bool exportable =
            supportsMemoryFdExport &&
            (info.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
        if (!exportable) {
            return true;
        }
    }
    return false;
}

void ImageSupport::DisableImportOnlyDmaBufFallbacks(bool supportsMemoryFdExport) {
    if (mDefaultExternalHandleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        return;
    }
    for (auto& info : mSupportInfos) {
        if (!info.supported ||
            info.externalHandleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
            continue;
        }
        const bool exportable =
            supportsMemoryFdExport &&
            (info.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
        if (!exportable) {
            info.supported = false;
        }
    }
}

std::optional<uint32_t> ImageSupport::GetNumberOfNeededCombinedImageSamplerDescriptors(
    VkFormat format) const {
    if (!formatRequiresSamplerYcbcrConversion(format)) {
        return 1;
    }

    uint32_t needed = 0;
    for (const ImageSupportInfo& info : mSupportInfos) {
        if (info.format == format && info.supported) {
            needed = std::max(needed, info.combinedImageSamplerDescriptorCount);
        }
    }

    return needed > 0 ? std::optional<uint32_t>(needed) : std::nullopt;
}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
