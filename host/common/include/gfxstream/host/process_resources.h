/*
 * Copyright (C) 2024 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#ifndef _PROCESS_RESOURCES_H
#define _PROCESS_RESOURCES_H

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "gfxstream/Compiler.h"
#include "gfxstream/ThreadAnnotations.h"

namespace gfxstream {
namespace host {

class ProcessResources {
   public:
    // We only allow ProcessResources to be created on the heap, because the pointer to
    // mSequenceNumber shouldn't change until ProcessResources is destroyed.
    static std::unique_ptr<ProcessResources> create() {
        return std::unique_ptr<ProcessResources>(new ProcessResources());
    }
    DISALLOW_COPY_ASSIGN_AND_MOVE(ProcessResources);

    ~ProcessResources() = default;
    std::atomic<uint32_t>* getSequenceNumberPtr() const { return &mSequenceNumber; }

    void setGuestProcessDead(bool dead = true) const {
        mGuestProcessDead.store(dead, std::memory_order_relaxed);
    }
    bool isGuestProcessDead() const {
        return mGuestProcessDead.load(std::memory_order_relaxed);
    }

    // Whether Vulkan snapshot state should be recorded for this guest process.
    // Defaults to true and may be transitioned to false once an unsupported
    // Vulkan version (e.g. >= 1.4) or deny-listed package is observed.
    bool isSnapshottable() const { return mSnapshottable.load(std::memory_order_acquire); }
    void setSnapshottable(bool snapshottable) const {
        mSnapshottable.store(snapshottable, std::memory_order_release);
    }

    bool addCleanupCallback(void* key, std::function<void()> callback) const {
        std::lock_guard<std::mutex> lock(mCleanupCallbacksMutex);
        return mCleanupCallbacks.try_emplace(key, std::move(callback)).second;
    }

    bool removeCleanupCallback(void* key) const {
        std::lock_guard<std::mutex> lock(mCleanupCallbacksMutex);
        return mCleanupCallbacks.erase(key) > 0;
    }

    bool hasCleanupCallbacks() const {
        std::lock_guard<std::mutex> lock(mCleanupCallbacksMutex);
        return !mCleanupCallbacks.empty();
    }

    std::vector<std::function<void()>> takeCleanupCallbacks() const {
        std::lock_guard<std::mutex> lock(mCleanupCallbacksMutex);
        std::vector<std::function<void()>> callbacks;
        callbacks.reserve(mCleanupCallbacks.size());
        for (auto& [_, callback] : mCleanupCallbacks) {
            callbacks.push_back(std::move(callback));
        }
        mCleanupCallbacks.clear();
        return callbacks;
    }

   private:
    ProcessResources() : mSequenceNumber(0) {}
    mutable std::atomic<uint32_t> mSequenceNumber;
    mutable std::atomic<bool> mGuestProcessDead{false};
    mutable std::atomic<bool> mSnapshottable{true};
    mutable std::mutex mCleanupCallbacksMutex;
    mutable std::unordered_map<void*, std::function<void()>> mCleanupCallbacks
        GUARDED_BY(mCleanupCallbacksMutex);
};

// Alias to help make it clear this is the representative place for
// resources associated with a guest process.
using GuestProcessResources = ProcessResources;

}  // namespace host
}  // namespace gfxstream
#endif
