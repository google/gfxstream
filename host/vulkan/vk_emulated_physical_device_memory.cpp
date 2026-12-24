// Copyright (C) 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "vk_emulated_physical_device_memory.h"

#include <algorithm>
#include <limits>
#include <mutex>

#include "gfxstream/common/logging.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace {

// The first device local type, if every type is host visible.
std::optional<uint32_t> FindDeviceLocalMemoryTypeIfAllAreHostVisible(
    const VkPhysicalDeviceMemoryProperties& memoryProperties) {
    std::optional<uint32_t> deviceLocalIndex;
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags flags = memoryProperties.memoryTypes[i].propertyFlags;
        if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            return std::nullopt;
        }
        if (!deviceLocalIndex && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            deviceLocalIndex = i;
        }
    }
    return deviceLocalIndex;
}

// The host memory type to allocate from instead of the given one with the
// VulkanAllocateUncachedHostVisibleAsCached feature.
//
// Host visible memory that is neither cached nor device local is typically write-combined system
// memory, e.g. on NVIDIA. The guest writes into it through its mapping, which we measured to be
// much slower than cached memory under WHPX, so use a cached coherent type on the same heap
// instead, if there is one.
uint32_t FindReplacementCachedHostMemoryTypeIndex(
    const VkPhysicalDeviceMemoryProperties& hostMemoryProperties, uint32_t hostMemoryTypeIndex) {
    const VkMemoryType& memoryType = hostMemoryProperties.memoryTypes[hostMemoryTypeIndex];
    if (!(memoryType.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ||
        (memoryType.propertyFlags &
         (VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) {
        return hostMemoryTypeIndex;
    }

    constexpr VkMemoryPropertyFlags kCachedCoherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < hostMemoryProperties.memoryTypeCount; i++) {
        const VkMemoryType& candidate = hostMemoryProperties.memoryTypes[i];
        if (candidate.heapIndex == memoryType.heapIndex &&
            (candidate.propertyFlags & kCachedCoherent) == kCachedCoherent &&
            !(candidate.propertyFlags &
              (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD |
               VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD))) {
            return i;
        }
    }
    return hostMemoryTypeIndex;
}

}  // namespace

EmulatedPhysicalDeviceMemoryProperties::EmulatedPhysicalDeviceMemoryProperties(
    const VkPhysicalDeviceMemoryProperties& hostMemoryProperties,
    const uint32_t hostColorBufferMemoryTypeIndex, const gfxstream::host::FeatureSet& features) {
    // Start with the original host memory properties:
    mHostMemoryProperties = hostMemoryProperties;
    mGuestMemoryProperties = hostMemoryProperties;
    mGuestColorBufferMemoryTypeIndex = hostColorBufferMemoryTypeIndex;

    // Limit max safe memory heap size if the VulkanMaxSafeHeapSize feature is set to a non-zero
    // value.
    const uint64_t maxSafeHeapSizeLimit = features.VulkanMaxSafeHeapSize.getValue().value_or(0);
    if (maxSafeHeapSizeLimit > 0) {
        for (uint32_t i = 0; i < mHostMemoryProperties.memoryHeapCount; i++) {
            if (mGuestMemoryProperties.memoryHeaps[i].size > maxSafeHeapSizeLimit) {
                mGuestMemoryProperties.memoryHeaps[i].size = maxSafeHeapSizeLimit;
            }
        }
    }

    // Strip VK_AMD_device_coherent_memory flags that gfxstream does not translate.
    for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
        mGuestMemoryProperties.memoryTypes[i].propertyFlags &=
            ~(VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD |
              VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD);
    }

    // If enabled, hide non device memory types from the guest.
    // (useful to work around a bug where KVM can't map TTM memory).
    if (features.VulkanAllocateDeviceMemoryOnly.enabled()) {
        for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
            auto guestMemoryProperties = mGuestMemoryProperties.memoryTypes[i].propertyFlags;
            if (!(guestMemoryProperties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                mGuestMemoryProperties.memoryTypes[i].propertyFlags = 0;
            }
        }
    }

    // Coherent memory in the guest requires one of these features:
    if (!features.GlDirectMem.enabled() && !features.VirtioGpuNext.enabled()) {
        for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
            mGuestMemoryProperties.memoryTypes[i].propertyFlags =
                mGuestMemoryProperties.memoryTypes[i].propertyFlags &
                ~(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
    }

    // Let cached memory pretend as coherent on the guest side.
    if (features.VulkanDisableCoherentMemoryAndEmulate.enabled()) {
        for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
            if (mGuestMemoryProperties.memoryTypes[i].propertyFlags &
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
                mGuestMemoryProperties.memoryTypes[i].propertyFlags |=
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            } else {
                mGuestMemoryProperties.memoryTypes[i].propertyFlags &=
                    ~(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            }
        }
    }

    if (features.VulkanEnsureCachedCoherentMemoryAvailable.enabled()) {
        /* Some app layers (i.e. Angle) require *some* coherent-cached memory to be
         *  available. To ensure compatiblity these guest layers, when coherent-cached
         *  memory type is unavailable, append the cached bit to the first coherent
         *  memory type available. Note that in this scenario, there is no potential
         *  functional downside to marking one of the host-coherent as cached, aside
         *  from the guest layer believing there will be some performance benefit to
         *  using this particular memory.
         */
        bool hasCoherentCached = false;
        uint32_t firstCoherent = VK_MAX_MEMORY_TYPES;
        for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags flags = mGuestMemoryProperties.memoryTypes[i].propertyFlags;
            const bool coherent = flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            const bool cached = flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            if (coherent) {
                if (firstCoherent == VK_MAX_MEMORY_TYPES) {
                    firstCoherent = i;
                }
                if (cached) {
                    hasCoherentCached = true;
                }
            }
        }

        if (!hasCoherentCached) {
            if (firstCoherent == VK_MAX_MEMORY_TYPES) {
                GFXSTREAM_FATAL(
                    "Unexpected memoryTypes error -- no available host-coherent memory.");
            }
            mGuestMemoryProperties.memoryTypes[firstCoherent].propertyFlags |=
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        }
    }

    // Only replace the memory type when gfxstream allocates host visible memory itself and maps
    // it with vkMapMemory(). With these features, host visible memory is exported or is host
    // memory that gfxstream imports, and it keeps its memory type.
    const bool hostVisibleMemoryIsExportedOrImported =
        features.ExternalBlob.enabled() || features.SystemBlob.enabled() ||
        features.VulkanAllocateHostVisibleAsUdmabuf.enabled() ||
        features.VulkanAllocateHostMemory.enabled();
    bool allocateUncachedHostVisibleAsCached = false;
    if (features.VulkanAllocateUncachedHostVisibleAsCached.enabled()) {
        if (hostVisibleMemoryIsExportedOrImported) {
            // This is built again for every vkEnumeratePhysicalDevices(), so warn only once.
            static std::once_flag sWarnOnce;
            std::call_once(sWarnOnce, [] {
                GFXSTREAM_WARNING(
                    "VulkanAllocateUncachedHostVisibleAsCached has no effect with ExternalBlob, "
                    "SystemBlob, VulkanAllocateHostVisibleAsUdmabuf or VulkanAllocateHostMemory.");
            });
        } else {
            allocateUncachedHostVisibleAsCached = true;
        }
    }

    for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
        // A replaced guest memory type keeps the flags of the original host memory type, and
        // transformToGuestMemoryRequirements() only offers it for resources that allow the
        // replacement.
        const uint32_t hostMemoryTypeIndex =
            allocateUncachedHostVisibleAsCached
                ? FindReplacementCachedHostMemoryTypeIndex(mHostMemoryProperties, i)
                : i;
        mGuestMemoryTypes.push_back(EmulatedGuestMemoryType{
            .hostMemoryTypeIndex = hostMemoryTypeIndex,
            .memoryType = mGuestMemoryProperties.memoryTypes[i],
        });
    }

    // With GlDirectMem / VirtioGpuNext, the guest suballocates HOST_VISIBLE memory out of
    // CoherentMemory pools aligned to 4 KiB, which violates larger host optimal-image alignment
    // requirements (e.g., 16 KiB on Apple Silicon / KosmicKrisp, VUID-vkBindImageMemory-None-10735).
    // With SystemBlob, optimal images also must not import shared memory as blobs. Expose a
    // synthetic DEVICE_LOCAL-only memory type for optimal-tiled images whenever every host memory
    // type is host-visible so the guest allocates them directly on the host without suballocation.
    const bool needsSyntheticDeviceLocalImageType =
        features.SystemBlob.enabled() || features.GlDirectMem.enabled() ||
        features.VirtioGpuNext.enabled();
    const std::optional<uint32_t> hostDeviceLocalIndex =
        needsSyntheticDeviceLocalImageType
            ? FindDeviceLocalMemoryTypeIfAllAreHostVisible(hostMemoryProperties)
            : std::nullopt;
    if (hostDeviceLocalIndex && mGuestMemoryTypes.size() < VK_MAX_MEMORY_TYPES) {
        const VkMemoryType memoryType = {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            .heapIndex = hostMemoryProperties.memoryTypes[*hostDeviceLocalIndex].heapIndex,
        };
        const uint32_t index = findIndexForNewMemoryType(memoryType.propertyFlags);
        mGuestMemoryTypes.insert(mGuestMemoryTypes.begin() + index,
                                 EmulatedGuestMemoryType{
                                     .hostMemoryTypeIndex = *hostDeviceLocalIndex,
                                     .memoryType = memoryType,
                                 });
        mGuestSystemBlobImageMemoryTypeIndex = index;
        if (index <= mGuestColorBufferMemoryTypeIndex) {
            mGuestColorBufferMemoryTypeIndex++;
        }
    }

    // If enabled, reserve an additional memory type for AHB backed buffers and images
    // so that the host can control its memory properties. This ensures that the guest
    // only sees `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` and will not try to map the
    // memory.
    if (features.VulkanUseDedicatedAhbMemoryType.enabled()) {
        if (mGuestMemoryTypes.size() == VK_MAX_MEMORY_TYPES) {
            GFXSTREAM_FATAL(
                "Unable to create emulated AHB memory type because VK_MAX_MEMORY_TYPES "
                "already in use.");
        }

        const VkMemoryType memoryType = {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            .heapIndex =
                mHostMemoryProperties.memoryTypes[hostColorBufferMemoryTypeIndex].heapIndex,
        };
        const uint32_t index = findIndexForNewMemoryType(memoryType.propertyFlags);
        mGuestMemoryTypes.insert(mGuestMemoryTypes.begin() + index,
                                 EmulatedGuestMemoryType{
                                     .hostMemoryTypeIndex = hostColorBufferMemoryTypeIndex,
                                     .isReservedForAhbAllocations = true,
                                     .memoryType = memoryType,
                                 });
        mGuestColorBufferMemoryTypeIndex = index;
        if (mGuestSystemBlobImageMemoryTypeIndex &&
            index <= *mGuestSystemBlobImageMemoryTypeIndex) {
            ++*mGuestSystemBlobImageMemoryTypeIndex;
        }
    }

    mGuestMemoryProperties.memoryTypeCount = static_cast<uint32_t>(mGuestMemoryTypes.size());
    for (uint32_t i = 0; i < mGuestMemoryProperties.memoryTypeCount; i++) {
        mGuestMemoryProperties.memoryTypes[i] = mGuestMemoryTypes[i].memoryType;
    }
}

uint32_t EmulatedPhysicalDeviceMemoryProperties::findIndexForNewMemoryType(
    VkMemoryPropertyFlags propertyFlags) const {
    // A memory type whose flags are a strict subset of another's must come before it, see
    // https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceMemoryProperties.html
    for (uint32_t i = 0; i < mGuestMemoryTypes.size(); i++) {
        const VkMemoryPropertyFlags existingFlags = mGuestMemoryTypes[i].memoryType.propertyFlags;
        if (existingFlags != propertyFlags && (existingFlags & propertyFlags) == propertyFlags) {
            return i;
        }
    }
    return static_cast<uint32_t>(mGuestMemoryTypes.size());
}

std::optional<EmulatedPhysicalDeviceMemoryProperties::HostMemoryInfo>
EmulatedPhysicalDeviceMemoryProperties::getHostMemoryInfoFromHostMemoryTypeIndex(
    uint32_t hostMemoryTypeIndex) const {
    if (hostMemoryTypeIndex >= mHostMemoryProperties.memoryTypeCount) {
        return std::nullopt;
    }

    return HostMemoryInfo{
        .index = hostMemoryTypeIndex,
        .memoryType = mHostMemoryProperties.memoryTypes[hostMemoryTypeIndex],
    };
}

std::optional<EmulatedPhysicalDeviceMemoryProperties::HostMemoryInfo>
EmulatedPhysicalDeviceMemoryProperties::getHostMemoryInfoFromGuestMemoryTypeIndex(
    uint32_t guestMemoryTypeIndex) const {
    if (guestMemoryTypeIndex >= mGuestMemoryProperties.memoryTypeCount) {
        return std::nullopt;
    }

    uint32_t hostMemoryTypeIndex = mGuestMemoryTypes[guestMemoryTypeIndex].hostMemoryTypeIndex;

    // The host type with its host visibility withheld, so no host visible emulation.
    if (guestMemoryTypeIndex == mGuestSystemBlobImageMemoryTypeIndex) {
        return HostMemoryInfo{
            .index = hostMemoryTypeIndex,
            .memoryType = mGuestMemoryProperties.memoryTypes[guestMemoryTypeIndex],
        };
    }

    return getHostMemoryInfoFromHostMemoryTypeIndex(hostMemoryTypeIndex);
}

void EmulatedPhysicalDeviceMemoryProperties::transformToGuestMemoryRequirements(
    VkMemoryRequirements* memoryRequirements) const {
    uint32_t guestMemoryTypeBits = 0;

    const uint32_t hostMemoryTypeBits = memoryRequirements->memoryTypeBits;
    for (uint32_t guestMemoryTypeIndex = 0; guestMemoryTypeIndex < mGuestMemoryTypes.size();
         guestMemoryTypeIndex++) {
        uint32_t hostMemoryTypeIndex = mGuestMemoryTypes[guestMemoryTypeIndex].hostMemoryTypeIndex;
        if (!(hostMemoryTypeBits & (1u << hostMemoryTypeIndex))) {
            continue;
        }

        if (mGuestMemoryTypes[guestMemoryTypeIndex].isReservedForAhbAllocations) {
            continue;
        }

        guestMemoryTypeBits |= (1u << guestMemoryTypeIndex);
    }

    memoryRequirements->memoryTypeBits = guestMemoryTypeBits;
}

void EmulatedPhysicalDeviceMemoryProperties::transformToGuestImageMemoryRequirements(
    VkImageTiling tiling, VkMemoryRequirements* memoryRequirements) const {
    transformToGuestMemoryRequirements(memoryRequirements);
    if (tiling == VK_IMAGE_TILING_LINEAR || tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT ||
        !mGuestSystemBlobImageMemoryTypeIndex) {
        return;
    }

    // The type is set only when the host allows the host type behind it, so a tiled image
    // is left that alone; without it, what the host allows is better than nothing.
    const uint32_t tiledMemoryTypeBit = 1u << *mGuestSystemBlobImageMemoryTypeIndex;
    if (memoryRequirements->memoryTypeBits & tiledMemoryTypeBit) {
        memoryRequirements->memoryTypeBits = tiledMemoryTypeBit;
    }
}

void EmulatedPhysicalDeviceMemoryProperties::clampMemoryBudgetToGuestHeapSizes(
    VkPhysicalDeviceMemoryBudgetPropertiesEXT* budgetProps) const {
    if (budgetProps == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < mGuestMemoryProperties.memoryHeapCount; i++) {
        const VkDeviceSize heapSize = mGuestMemoryProperties.memoryHeaps[i].size;
        if (budgetProps->heapBudget[i] > heapSize) {
            budgetProps->heapBudget[i] = heapSize;
        }
        if (budgetProps->heapUsage[i] > heapSize) {
            budgetProps->heapUsage[i] = heapSize;
        }
    }
}

void configureAndroidHostMemoryTransport(gfxstream::host::FeatureSet* features,
                                         bool supportsExternalMemoryHost, bool canUseUdmabuf,
                                         bool hostCpuCacheCoherent,
                                         bool supportsNonCoherentHostPointerSync) {
    if (!features || !features->VirtioGpuNext.enabled() || features->GlDirectMem.enabled()) {
        return;
    }

    const auto isOverridden = [](const gfxstream::host::FeatureInfoBase& feature) {
        return feature.getReason() == gfxstream::host::kRendererFeaturesOverrideReason;
    };

    const bool systemBlobOverridden = isOverridden(features->SystemBlob);
    const bool udmabufOverridden = isOverridden(features->VulkanAllocateHostVisibleAsUdmabuf);
    const bool externalBlobOverridden = isOverridden(features->ExternalBlob);
    const bool externalBlobDisabledByOverride =
        externalBlobOverridden && !features->ExternalBlob.enabled();
    const bool canAutoSelectSystemBlob =
        supportsExternalMemoryHost &&
        (hostCpuCacheCoherent || supportsNonCoherentHostPointerSync);

    if (externalBlobDisabledByOverride) {
        if (!systemBlobOverridden) {
            features->SystemBlob.setEnabled(false);
            features->SystemBlob.setReason("Disabled because ExternalBlob is disabled");
        }
        if (!udmabufOverridden) {
            features->VulkanAllocateHostVisibleAsUdmabuf.setEnabled(false);
            features->VulkanAllocateHostVisibleAsUdmabuf.setReason(
                "Disabled because ExternalBlob is disabled");
        }
    } else if (!udmabufOverridden &&
               (features->SystemBlob.enabled() ||
                (!systemBlobOverridden && canAutoSelectSystemBlob))) {
        if (!features->SystemBlob.enabled()) {
            features->SystemBlob.setEnabled(true);
            features->SystemBlob.setReason("Host supports VK_EXT_external_memory_host");
        }
        features->VulkanAllocateHostVisibleAsUdmabuf.setEnabled(false);
        features->VulkanAllocateHostVisibleAsUdmabuf.setReason("Replaced by SystemBlob");
    } else if (!udmabufOverridden) {
        features->VulkanAllocateHostVisibleAsUdmabuf.setEnabled(canUseUdmabuf);
        features->VulkanAllocateHostVisibleAsUdmabuf.setReason(
            canUseUdmabuf ? "Host uses udmabuf for guest-mappable blobs"
                          : "Host does not support VK_EXT_external_memory_host or dmabuf");
    } else if (features->VulkanAllocateHostVisibleAsUdmabuf.enabled() && !systemBlobOverridden) {
        features->SystemBlob.setEnabled(false);
        features->SystemBlob.setReason("Overridden by VulkanAllocateHostVisibleAsUdmabuf");
    } else if (!systemBlobOverridden && canAutoSelectSystemBlob) {
        features->SystemBlob.setEnabled(true);
        features->SystemBlob.setReason("Host supports VK_EXT_external_memory_host");
    }

    if (!externalBlobOverridden &&
        (features->SystemBlob.enabled() ||
         features->VulkanAllocateHostVisibleAsUdmabuf.enabled())) {
        features->ExternalBlob.setEnabled(true);
        features->ExternalBlob.setReason(
            features->SystemBlob.enabled() ? "Required by SystemBlob"
                                           : "Required by VulkanAllocateHostVisibleAsUdmabuf");
    }

    if (!isOverridden(features->VulkanDisableCoherentMemoryAndEmulate)) {
        features->VulkanDisableCoherentMemoryAndEmulate.setEnabled(!hostCpuCacheCoherent);
        features->VulkanDisableCoherentMemoryAndEmulate.setReason(
            hostCpuCacheCoherent ? "Host maintains CPU/GPU cache coherency"
                                 : "Host requires coherent memory emulation");
    }
}

VkMemoryPropertyFlags FilterCompatibleMemoryPropertyFlags(
    const VkPhysicalDeviceMemoryProperties& memProps, uint32_t requiredMemoryTypeBits,
    VkMemoryPropertyFlags desiredPropertyFlags) {
    if (desiredPropertyFlags == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < memProps.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        if ((requiredMemoryTypeBits & (1u << i)) != 0 &&
            (memProps.memoryTypes[i].propertyFlags & desiredPropertyFlags) ==
                desiredPropertyFlags) {
            return desiredPropertyFlags;
        }
    }
    return 0;
}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
