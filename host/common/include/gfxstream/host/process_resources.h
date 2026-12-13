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
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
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

    static constexpr size_t kMaxProcessNameLength = 256;

    // Sanitizes an untrusted guest process name by capping length to
    // kMaxProcessNameLength, replacing ASCII control characters (< 0x20 or
    // 0x7f) with spaces, and trimming leading/trailing ASCII whitespace.
    static std::string sanitizeProcessName(std::string_view raw) {
        if (raw.size() > kMaxProcessNameLength) {
            raw = raw.substr(0, kMaxProcessNameLength);
        }
        std::string out;
        out.reserve(raw.size());
        for (char c : raw) {
            const unsigned char uc = static_cast<unsigned char>(c);
            out.push_back((uc < 0x20 || uc == 0x7f) ? ' ' : c);
        }
        const size_t first = out.find_first_not_of(' ');
        if (first == std::string::npos) {
            return "";
        }
        const size_t last = out.find_last_not_of(' ');
        return out.substr(first, last - first + 1);
    }

    // Whether Vulkan snapshot state should be recorded for this guest process.
    // Defaults to true and may be transitioned to false once an unsupported
    // Vulkan version (e.g. >= 1.4) or deny-listed package is observed.
    bool isSnapshottable() const { return mSnapshottable.load(std::memory_order_acquire); }
    void setSnapshottable(bool snapshottable) const {
        mSnapshottable.store(snapshottable, std::memory_order_release);
    }

    // Sanitizes and stores an authoritative guest process name (from
    // rcSetProcessMetadata or vkSetDebugMetadataAsyncGOOGLE). Once the process
    // is marked non-snapshottable and already has an authoritative non-empty
    // name, further updates are rejected so untrusted guests cannot rename
    // themselves to evade snapshot closure. Returns true if the stored name
    // was updated.
    bool setProcessName(std::string_view name) const {
        std::string sanitized = sanitizeProcessName(name);
        if (sanitized.empty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        if (!isSnapshottable() && mProcessNameAuthoritative && mProcessName &&
            !mProcessName->empty()) {
            return false;
        }
        mProcessName = std::move(sanitized);
        mProcessNameAuthoritative = true;
        return true;
    }

    // Sanitizes and unconditionally replaces the authoritative guest process
    // name. Intended for callers (such as
    // VkDecoderGlobalState::updateGuestProcessMetadata) that have already
    // enforced snapshot name-freeze policy (for example, allowing a
    // non-snapshottable protected zygote/app_process process to upgrade to its
    // forked package name). Returns true if the stored name was updated.
    bool replaceProcessName(std::string_view name) const {
        std::string sanitized = sanitizeProcessName(name);
        if (sanitized.empty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        mProcessName = std::move(sanitized);
        mProcessNameAuthoritative = true;
        return true;
    }

    // Stores a heuristic fallback process name (e.g. a package-like
    // VkApplicationInfo::pApplicationName on older guest ICDs) only if no name
    // has been recorded yet. Does not block a subsequent authoritative
    // setProcessName() call.
    bool setFallbackProcessName(std::string_view name) const {
        std::string sanitized = sanitizeProcessName(name);
        if (sanitized.empty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        if (mProcessName && !mProcessName->empty()) {
            return false;
        }
        mProcessName = std::move(sanitized);
        mProcessNameAuthoritative = false;
        return true;
    }

    std::optional<std::string> getProcessName() const {
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        return mProcessName;
    }

    bool hasAuthoritativeProcessName() const {
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        return mProcessNameAuthoritative && mProcessName && !mProcessName->empty();
    }

    // Atomically records the guest PID if unset (or 0) and returns the
    // effective stored PID (or 0 if none is set).
    uint64_t setGuestPidIfUnset(uint64_t pid) const {
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        if (pid != 0 && (!mGuestPid || *mGuestPid == 0)) {
            mGuestPid = pid;
        }
        return mGuestPid.value_or(0);
    }
    std::optional<uint64_t> getGuestPid() const {
        std::lock_guard<std::mutex> lock(mMetadataMutex);
        return mGuestPid;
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
    mutable std::mutex mMetadataMutex;
    mutable std::optional<std::string> mProcessName GUARDED_BY(mMetadataMutex);
    mutable bool mProcessNameAuthoritative GUARDED_BY(mMetadataMutex) = false;
    mutable std::optional<uint64_t> mGuestPid GUARDED_BY(mMetadataMutex);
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
