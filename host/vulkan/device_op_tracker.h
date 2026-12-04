// Copyright 2024 The Android Open Source Project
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

#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>
#include <vector>

#include "vulkan_dispatch.h"
#include "gfxstream/ThreadAnnotations.h"

namespace gfxstream {
namespace host {
namespace vk {

class DeviceOpTracker;
using DeviceOpTrackerPtr = std::shared_ptr<DeviceOpTracker>;

using DeviceOpWaitable = std::shared_future<void>;

inline bool IsDone(const DeviceOpWaitable& waitable) {
    return waitable.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
}

enum class DeviceOpStatus { kPending, kDone, kFailure };

// Helper class to track the completion of host operations for a specific VkDevice.
class DeviceOpTracker {
   public:
    DeviceOpTracker(VkDevice device, VulkanDispatch* deviceDispatch,
                    std::chrono::milliseconds autoDeleteTimeThreshold = std::chrono::seconds(5));

    DeviceOpTracker(const DeviceOpTracker& rhs) = delete;
    DeviceOpTracker& operator=(const DeviceOpTracker& rhs) = delete;

    DeviceOpTracker(DeviceOpTracker&& rhs) = delete;
    DeviceOpTracker& operator=(DeviceOpTracker&& rhs) = delete;

    // Transfers ownership of the fence to this helper and marks that the given fence
    // can be destroyed once the waitable has finished.
    void AddPendingGarbage(DeviceOpWaitable waitable, VkFence fence);

    // Transfers ownership of the semaphore to this helper and marks that the given
    // semaphore can be destroyed once the waitable has finished.
    void AddPendingGarbage(DeviceOpWaitable waitable, VkSemaphore semaphore);

    // Transfers ownership of the image to this helper and marks that the given
    // image can be destroyed once the waitable(s) have finished.
    void AddPendingGarbage(DeviceOpWaitable waitable, VkImage image);
    void AddPendingGarbage(std::vector<DeviceOpWaitable> waitables, VkImage image);

    // Transfers ownership of the device memory to this helper and marks that the given
    // memory can be freed once the waitable(s) have finished.
    void AddPendingGarbage(DeviceOpWaitable waitable, VkDeviceMemory memory);
    void AddPendingGarbage(std::vector<DeviceOpWaitable> waitables, VkDeviceMemory memory);

    // Checks for completion of previously submitted waitables and destroys dependent
    // objects.
    void PollAndProcessGarbage();

    // Completes any pending ops that poll `fence` and stops polling it. Used when the caller
    // knows `fence` is signaled or idle and is about to reset or rebind it, after which `fence`
    // no longer describes those ops.
    void CompletePendingOpsForFence(VkFence fence);

    // Returns a waitable for a pending op still polling `fence`, if any.
    std::optional<DeviceOpWaitable> GetPendingOpWaitableForFence(VkFence fence);

    void OnDestroyDevice();

   private:
    using GarbageObject = std::variant<VkFence, VkSemaphore, VkImage, VkDeviceMemory>;

    void AddPendingGarbageImpl(std::vector<DeviceOpWaitable> waitables, GarbageObject obj);

    VkDevice mDevice = VK_NULL_HANDLE;
    VulkanDispatch* mDeviceDispatch = nullptr;
    std::chrono::milliseconds mAutoDeleteTimeThreshold;

    friend class DeviceOpBuilder;

    using OpPollingFunction = std::function<DeviceOpStatus()>;

    // `fence`, `onComplete`, and `waitable` are set for an op that polls a caller-owned fence,
    // allowing CompletePendingOpsForFence() and GetPendingOpWaitableForFence() to track it.
    void AddPendingDeviceOp(OpPollingFunction pollFunction, VkFence fence = VK_NULL_HANDLE,
                            std::function<void()> onComplete = nullptr,
                            std::optional<DeviceOpWaitable> waitable = std::nullopt);
    struct PollFunction {
        OpPollingFunction func;
        std::chrono::time_point<std::chrono::system_clock> timepoint;
        VkFence fence = VK_NULL_HANDLE;
        std::function<void()> onComplete;
        std::optional<DeviceOpWaitable> waitable;
    };
    std::mutex mPollFunctionsMutex;
    std::deque<PollFunction> mPollFunctions GUARDED_BY(mPollFunctionsMutex);

    struct PendingGarbage {
        std::vector<DeviceOpWaitable> waitables;
        GarbageObject obj;
        std::chrono::time_point<std::chrono::system_clock> timepoint;
    };
    bool hasPendingOpForFenceLocked(VkFence fence) const REQUIRES(mPollFunctionsMutex);
    bool isPendingGarbageLocked(const PendingGarbage& pendingGarbage) const
        REQUIRES(mPollFunctionsMutex);

    std::mutex mPendingGarbageMutex;
    std::deque<PendingGarbage> mPendingGarbage GUARDED_BY(mPendingGarbageMutex);
};

class DeviceOpBuilder {
   public:
    DeviceOpBuilder(DeviceOpTracker& tracker);

    DeviceOpBuilder(const DeviceOpBuilder& rhs) = delete;
    DeviceOpBuilder& operator=(const DeviceOpBuilder& rhs) = delete;

    DeviceOpBuilder(DeviceOpBuilder&& rhs) = delete;
    DeviceOpBuilder& operator=(DeviceOpBuilder&& rhs) = delete;

    ~DeviceOpBuilder();

    // Returns a VkFence that can be used to track resource usage for
    // host ops if a VkFence is not already readily available. This
    // DeviceOpBuilder and its underlying DeviceOpTracker maintain
    // ownership of the VkFence and will destroy it when then host op
    // has completed.
    VkFence CreateFenceForOp();

    // Returns a waitable that can be used to check whether a host op
    // has completed.
    DeviceOpWaitable OnQueueSubmittedWithFence(VkFence fence);

    // Registers a deferred queue submission (e.g. virtual-queue wait-before-signal) and returns
    // a waitable plus an optional abort callback (`outAbortFn`) that retires the waitable and
    // destroys any tracker-owned fence if deferred dispatch later fails before reaching the host.
    DeviceOpWaitable OnQueueDeferredWithFence(VkFence fence, std::function<void()>* outAbortFn);

    // Cleans up the internal state when OnQueueSubmittedWithFence won't be called
    // due to errors.
    void OnQueueSubmissionAborted(VkFence fence);

    std::weak_ptr<void> GetCreatedFenceLifetime() const { return mCreatedFenceLifetime; }

   private:
    DeviceOpTracker& mTracker;

    std::optional<VkFence> mCreatedFence;
    std::shared_ptr<void> mCreatedFenceLifetime;
    std::optional<VkFence> mSubmittedFence;
};

}  // namespace vk
}  // namespace host
}  // namespace gfxstream