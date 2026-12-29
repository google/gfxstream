// Copyright 2019 The Android Open Source Project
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

#include <inttypes.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

#include "gfxstream/Compiler.h"
#include "gfxstream/ManagedDescriptor.h"
#include "gfxstream/ThreadAnnotations.h"

#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#endif

// A global mapping from opaque host memory IDs to host virtual
// addresses/sizes.  This is so that the guest doesn't have to know the host
// virtual address to be able to map them. However, we do also provide a
// mechanism for obtaining the offsets into page for such buffers (as the guest
// does need to know those).
//
// This is currently used only in conjunction with virtio-gpu-next and Vulkan /
// address space device, though there are possible other consumers of this, so
// it becomes a global object. It exports methods into VmOperations.

using gfxstream::base::DescriptorType;
using gfxstream::base::ManagedDescriptor;

namespace gfxstream {
namespace host {

// Caching types
#define MAP_CACHE_MASK 0x0f
#define MAP_CACHE_NONE 0x00
#define MAP_CACHE_CACHED 0x01
#define MAP_CACHE_UNCACHED 0x02
#define MAP_CACHE_WC 0x03

#define STREAM_HANDLE_TYPE_MEM_OPAQUE_FD 0x1
#define STREAM_HANDLE_TYPE_MEM_DMABUF 0x2
#define STREAM_HANDLE_TYPE_MEM_OPAQUE_WIN32 0x3
#define STREAM_HANDLE_TYPE_MEM_SHM 0x4
#define STREAM_HANDLE_TYPE_MEM_ZIRCON 0x5

#define STREAM_HANDLE_TYPE_SIGNAL_OPAQUE_FD 0x10
#define STREAM_HANDLE_TYPE_SIGNAL_SYNC_FD 0x20
#define STREAM_HANDLE_TYPE_SIGNAL_OPAQUE_WIN32 0x30
#define STREAM_HANDLE_TYPE_SIGNAL_ZIRCON 0x40
#define STREAM_HANDLE_TYPE_SIGNAL_EVENT_FD 0x50

#define STREAM_HANDLE_TYPE_PLATFORM_SCREEN_BUFFER_QNX 0x01000000
#define STREAM_HANDLE_TYPE_PLATFORM_EGL_NATIVE_PIXMAP 0x02000000
#define STREAM_HANDLE_TYPE_PLATFORM_AHB 0x03000000

typedef int64_t ExternalHandleType;
#if defined(__ANDROID__)
struct PlatformTraitAhb {
    using DescriptorType = AHardwareBuffer*;
    void closeDescriptor(DescriptorType handle) {
        if (handle != nullptr) {
            AHardwareBuffer_release(handle);
        }
    }
    std::optional<DescriptorType> dupDescriptor(DescriptorType handle) {
        if (handle == nullptr) {
            return std::nullopt;
        }
        AHardwareBuffer_acquire(handle);
        return handle;
    }
};

using ManagedAhb = gfxstream::base::ManagedDescriptorBase<PlatformTraitAhb>;
using BlobDescriptorValueType = std::variant<ManagedDescriptor, ManagedAhb, ExternalHandleType>;
#else
using BlobDescriptorValueType = std::variant<ManagedDescriptor, ExternalHandleType>;
#endif

inline bool isPosixFdBlobStreamHandleType(uint32_t streamHandleType) {
    return streamHandleType == STREAM_HANDLE_TYPE_MEM_OPAQUE_FD ||
           streamHandleType == STREAM_HANDLE_TYPE_MEM_DMABUF ||
           streamHandleType == STREAM_HANDLE_TYPE_MEM_SHM;
}

struct ExternalHandleInfo {
    ExternalHandleType handle;
    uint32_t streamHandleType;

#ifdef _WIN32
    ManagedDescriptor toManagedDescriptor() const {
        return ManagedDescriptor(static_cast<DescriptorType>(reinterpret_cast<void*>(handle)));
    }
#else
    ManagedDescriptor toManagedDescriptor() const {
        return ManagedDescriptor(static_cast<DescriptorType>(handle));
    }
    int getFd() const { return static_cast<int>(handle); }
    ExternalHandleType dupFd() const { return static_cast<ExternalHandleType>(dup(getFd())); }
#endif

#if defined(__ANDROID__)
    ManagedAhb toManagedAhb() const {
        return ManagedAhb(
            reinterpret_cast<AHardwareBuffer*>(static_cast<uintptr_t>(handle)));
    }
#endif

    BlobDescriptorValueType toBlobDescriptorValue() const {
        if (streamHandleType == STREAM_HANDLE_TYPE_PLATFORM_AHB) {
#if defined(__ANDROID__)
            return toManagedAhb();
#else
            return handle;
#endif
        }
        return toManagedDescriptor();
    }
};

// A struct describing the information about host memory associated
// with a host memory id. Used with virtio-gpu-next.
struct HostMemInfo {
    void* addr = nullptr;
    uint32_t caching = 0;
    uint64_t size = 0;
    std::shared_ptr<void> backing;

    bool canMap(uint64_t bytes) const {
        if (!addr || !backing || !bytes || bytes > size) return false;
#ifdef _WIN32
        // Windows hypervisors (e.g. WHPX) map whole host pages into the guest.
        if (bytes % kPageSize != 0 || reinterpret_cast<uintptr_t>(addr) % kPageSize != 0) {
            return false;
        }
#endif
        return true;
    }

    static constexpr uint64_t kPageSize = 4096;
};

struct GenericDescriptorInfo {
    ManagedDescriptor descriptor;
    uint32_t streamHandleType;
};

struct VulkanInfo {
    uint32_t memoryIndex;
    uint8_t deviceUUID[16];
    uint8_t driverUUID[16];
};

struct BlobDescriptorType {
    BlobDescriptorValueType descriptor;
    uint32_t streamHandleType = 0;
};

struct BlobDescriptorInfo {
    BlobDescriptorType descriptorInfo;
    uint32_t caching;
    std::optional<VulkanInfo> vulkanInfoOpt;
};

using SyncDescriptorInfo = GenericDescriptorInfo;

class ExternalObjectManager {
   public:
    ExternalObjectManager() = default;

    static ExternalObjectManager* get();

    // Registers a raw host mapping for (ctx_id, blobId). Rejects collisions with
    // a distinct backing so an active pending mapping cannot be overwritten;
    // re-registering the same backing updates its metadata idempotently.
    [[nodiscard]] bool addMapping(uint32_t ctx_id, uint64_t blobId, void* addr, uint32_t caching,
                                  uint64_t size, std::shared_ptr<void> backing);
    void cancelMapping(uint32_t ctx_id, uint64_t blobId, const std::shared_ptr<void>& backing);
    void cancelMappingsForBacking(
        const std::shared_ptr<void>& backing,
        std::optional<std::pair<uint32_t, uint64_t>> keepKey = std::nullopt);
    void removeMappingsForContext(uint32_t ctx_id);
    std::optional<HostMemInfo> removeMapping(uint32_t ctx_id, uint64_t blobId);

    void addBlobDescriptorInfo(uint32_t ctx_id, uint64_t blobId, BlobDescriptorValueType descriptor,
                               uint32_t streamHandleType, uint32_t caching,
                               std::optional<VulkanInfo> vulkanInfoOpt);
    std::optional<BlobDescriptorInfo> removeBlobDescriptorInfo(uint32_t ctx_id, uint64_t blobId);

    void addSyncDescriptorInfo(uint32_t ctx_id, uint64_t syncId, ManagedDescriptor descriptor,
                               uint32_t streamHandleType);
    std::optional<SyncDescriptorInfo> removeSyncDescriptorInfo(uint32_t ctx_id, uint64_t syncId);

   private:
    // Only for pairs of std::hash-able types for simplicity.
    // You can of course template this struct to allow other hash functions
    struct pair_hash {
        template <class T1, class T2>
        std::size_t operator()(const std::pair<T1, T2>& p) const {
            auto h1 = std::hash<T1>{}(p.first);
            auto h2 = std::hash<T2>{}(p.second);

            // Mainly for demonstration purposes, i.e. works but is overly simple
            // In the real world, use sth. like boost.hash_combine
            return h1 ^ h2;
        }
    };

    using HostMemKey = std::pair<uint32_t, uint64_t>;
    void untrackHostMemKeyLocked(const void* backingPtr, const HostMemKey& key) REQUIRES(mMutex);

    std::mutex mMutex;
    std::unordered_map<HostMemKey, HostMemInfo, pair_hash> mHostMemInfos GUARDED_BY(mMutex);
    // Reverse index from backing.get() to still-pending keys in mHostMemInfos so cancelling
    // unclaimed mappings for a backing is O(pending) without retaining claimed history.
    std::unordered_map<const void*, std::unordered_set<HostMemKey, pair_hash>>
        mHostMemKeysByBacking GUARDED_BY(mMutex);
    std::unordered_map<std::pair<uint32_t, uint64_t>, BlobDescriptorInfo, pair_hash>
        mBlobDescriptorInfos GUARDED_BY(mMutex);
    std::unordered_map<std::pair<uint32_t, uint64_t>, SyncDescriptorInfo, pair_hash>
        mSyncDescriptorInfos GUARDED_BY(mMutex);

    DISALLOW_COPY_ASSIGN_AND_MOVE(ExternalObjectManager);
};

}  // namespace host
}  // namespace gfxstream
