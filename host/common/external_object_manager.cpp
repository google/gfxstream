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
#include "gfxstream/host/external_object_manager.h"

#include <cinttypes>
#include <utility>
#include <vector>

#include "gfxstream/common/logging.h"

namespace gfxstream {
namespace host {

static ExternalObjectManager* sMapping() {
    static ExternalObjectManager* s = new ExternalObjectManager;
    return s;
}

// static
ExternalObjectManager* ExternalObjectManager::get() { return sMapping(); }

bool ExternalObjectManager::addMapping(uint32_t ctxId, uint64_t blobId, void* addr,
                                       uint32_t caching, uint64_t size,
                                       std::shared_ptr<void> backing) {
    struct HostMemInfo info = {
        .addr = addr,
        .caching = caching,
        .size = size,
        .backing = std::move(backing),
    };

    bool conflict = false;
    auto key = std::make_pair(ctxId, blobId);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (auto it = mHostMemInfos.find(key); it != mHostMemInfos.end()) {
            if (!info.backing || it->second.backing != info.backing) {
                conflict = true;
            } else {
                it->second.addr = info.addr;
                it->second.caching = info.caching;
                it->second.size = info.size;
                return true;
            }
        } else {
            mHostMemInfos.emplace(key, std::move(info));
            return true;
        }
    }
    if (conflict) {
        GFXSTREAM_ERROR("Refusing to overwrite existing host mapping for ctx %u blob %" PRIu64
                        " with a different backing.",
                        ctxId, blobId);
        return false;
    }
    return true;
}

void ExternalObjectManager::removeMappingsForContext(uint32_t ctxId) {
    std::vector<HostMemInfo> removed;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (auto it = mHostMemInfos.begin(); it != mHostMemInfos.end();) {
            if (it->first.first == ctxId) {
                removed.push_back(std::move(it->second));
                it = mHostMemInfos.erase(it);
            } else {
                ++it;
            }
        }
    }
}

std::optional<HostMemInfo> ExternalObjectManager::removeMapping(uint32_t ctxId, uint64_t blobId) {
    auto key = std::make_pair(ctxId, blobId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mHostMemInfos.find(key);
    if (found != mHostMemInfos.end()) {
        auto ret = std::move(found->second);
        mHostMemInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

void ExternalObjectManager::addBlobDescriptorInfo(uint32_t ctxId, uint64_t blobId,
                                                  BlobDescriptorValueType descriptor,
                                                  uint32_t streamHandleType, uint32_t caching,
                                                  std::optional<VulkanInfo> vulkanInfoOpt) {
    struct BlobDescriptorInfo info = {
        .descriptorInfo =
            {
                .descriptor = std::move(descriptor),
                .streamHandleType = streamHandleType,
            },
        .caching = caching,
        .vulkanInfoOpt = vulkanInfoOpt,
    };

    auto key = std::make_pair(ctxId, blobId);
    std::lock_guard<std::mutex> lock(mMutex);
    mBlobDescriptorInfos.insert(std::make_pair(key, std::move(info)));
}

std::optional<BlobDescriptorInfo> ExternalObjectManager::removeBlobDescriptorInfo(uint32_t ctxId,
                                                                                  uint64_t blobId) {
    auto key = std::make_pair(ctxId, blobId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mBlobDescriptorInfos.find(key);
    if (found != mBlobDescriptorInfos.end()) {
        std::optional<BlobDescriptorInfo> ret = std::move(found->second);
        mBlobDescriptorInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

void ExternalObjectManager::addSyncDescriptorInfo(uint32_t ctxId, uint64_t syncId,
                                                  ManagedDescriptor descriptor,
                                                  uint32_t streamHandleType) {
    SyncDescriptorInfo info = {
        .descriptor = std::move(descriptor),
        .streamHandleType = streamHandleType,
    };

    auto key = std::make_pair(ctxId, syncId);
    std::lock_guard<std::mutex> lock(mMutex);
    mSyncDescriptorInfos.insert(std::make_pair(key, std::move(info)));
}

std::optional<SyncDescriptorInfo> ExternalObjectManager::removeSyncDescriptorInfo(uint32_t ctxId,
                                                                                  uint64_t syncId) {
    auto key = std::make_pair(ctxId, syncId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mSyncDescriptorInfos.find(key);
    if (found != mSyncDescriptorInfos.end()) {
        std::optional<SyncDescriptorInfo> ret = std::move(found->second);
        mSyncDescriptorInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

}  // namespace host
}  // namespace gfxstream
