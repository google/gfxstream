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

#include "device_op_tracker.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstring>
#include <thread>

#include "gfxstream/testing/TestUtils.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace {

using ::testing::_;
using ::MatchesStdRegex;
using ::testing::Return;
using ::testing::Test;

class DeviceOpTrackerTest : public Test {
protected:
    class MockDispatch {
    public:
        MOCK_METHOD(VkResult, vkCreateFence,
                    (VkDevice device, const VkFenceCreateInfo* pCreateInfo,
                     const VkAllocationCallbacks* pAllocator, VkFence* pFence));
        MOCK_METHOD(void, vkDestroyFence,
                    (VkDevice device, VkFence fence,
                     const VkAllocationCallbacks* pAllocator));
        MOCK_METHOD(void, vkDestroySemaphore,
                    (VkDevice device, VkSemaphore semaphore,
                     const VkAllocationCallbacks* pAllocator));
        MOCK_METHOD(void, vkDestroyImage,
                    (VkDevice device, VkImage image,
                     const VkAllocationCallbacks* pAllocator));
        MOCK_METHOD(void, vkFreeMemory,
                    (VkDevice device, VkDeviceMemory memory,
                     const VkAllocationCallbacks* pAllocator));
        MOCK_METHOD(VkResult, vkGetFenceStatus,
                    (VkDevice device, VkFence fence));
        MOCK_METHOD(VkResult, vkDeviceWaitIdle, (VkDevice device));
    };

    inline static MockDispatch* sMockDispatch = nullptr;

    DeviceOpTrackerTest() : mDevice(reinterpret_cast<VkDevice>(0x2222'0000)) {
        sMockDispatch = &mMockDispatch;
        std::memset(&mDispatch, 0, sizeof(mDispatch));
        mDispatch.vkCreateFence = [](VkDevice device, const VkFenceCreateInfo* pCreateInfo,
                                     const VkAllocationCallbacks* pAllocator,
                                     VkFence* pFence) -> VkResult {
            return sMockDispatch ? sMockDispatch->vkCreateFence(device, pCreateInfo, pAllocator, pFence)
                                 : VK_ERROR_INITIALIZATION_FAILED;
        };
        mDispatch.vkDestroyFence = [](VkDevice device, VkFence fence,
                                      const VkAllocationCallbacks* pAllocator) {
            if (sMockDispatch) {
                sMockDispatch->vkDestroyFence(device, fence, pAllocator);
            }
        };
        mDispatch.vkDestroySemaphore = [](VkDevice device, VkSemaphore semaphore,
                                          const VkAllocationCallbacks* pAllocator) {
            if (sMockDispatch) {
                sMockDispatch->vkDestroySemaphore(device, semaphore, pAllocator);
            }
        };
        mDispatch.vkDestroyImage = [](VkDevice device, VkImage image,
                                      const VkAllocationCallbacks* pAllocator) {
            if (sMockDispatch) {
                sMockDispatch->vkDestroyImage(device, image, pAllocator);
            }
        };
        mDispatch.vkFreeMemory = [](VkDevice device, VkDeviceMemory memory,
                                    const VkAllocationCallbacks* pAllocator) {
            if (sMockDispatch) {
                sMockDispatch->vkFreeMemory(device, memory, pAllocator);
            }
        };
        mDispatch.vkGetFenceStatus = [](VkDevice device, VkFence fence) -> VkResult {
            return sMockDispatch ? sMockDispatch->vkGetFenceStatus(device, fence)
                                 : VK_ERROR_INITIALIZATION_FAILED;
        };
        mDispatch.vkDeviceWaitIdle = [](VkDevice device) -> VkResult {
            return sMockDispatch ? sMockDispatch->vkDeviceWaitIdle(device) : VK_SUCCESS;
        };

        ON_CALL(mMockDispatch, vkCreateFence(mDevice, _, _, _))
            .WillByDefault([](VkDevice, const VkFenceCreateInfo*,
                             const VkAllocationCallbacks*, VkFence* pFence) {
                if (pFence) {
                    *pFence = reinterpret_cast<VkFence>(0x1234'0000);
                }
                return VK_SUCCESS;
            });
    }

    ~DeviceOpTrackerTest() {
        sMockDispatch = nullptr;
    }

    ::testing::NiceMock<MockDispatch> mMockDispatch;
    VulkanDispatch mDispatch;
    VkDevice mDevice;
};

using DeviceOpTrackerDeathTest = DeviceOpTrackerTest;

TEST_F(DeviceOpTrackerTest, OnQueueSubmissionAbortedDestroysCreatedFence) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    EXPECT_CALL(mMockDispatch, vkCreateFence(mDevice, _, _, _)).Times(1);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        ASSERT_EQ(usedFence, createdFence);

        // Simulate submission failure (e.g. dispatchVkQueueSubmit or queuePendingSubmission failed)
        builder.OnQueueSubmissionAborted(usedFence);
    }

    // Since submission was aborted, the created fence must be destroyed when garbage is polled,
    // and vkGetFenceStatus should NOT be polled.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);

    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, OnQueueSubmissionAbortedGuestFenceDoesNotDestroy) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    {
        DeviceOpBuilder builder(tracker);
        // Guest provided a fence, so CreateFenceForOp() is not called.
        // Simulate submission failure
        builder.OnQueueSubmissionAborted(guestFence);
    }

    // The guest fence is not owned by the tracker, so vkDestroyFence must not be called.
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);

    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, OnQueueSubmissionAbortedNullFence) {
    DeviceOpTracker tracker(mDevice, &mDispatch);
    {
        DeviceOpBuilder builder(tracker);
        // Simulate submission failure with null fence
        builder.OnQueueSubmissionAborted(VK_NULL_HANDLE);
    }

    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);

    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, OnQueueSubmittedWithFencePollsAndDestroysCreatedFence) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    EXPECT_CALL(mMockDispatch, vkCreateFence(mDevice, _, _, _)).Times(1);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        waitable = builder.OnQueueSubmittedWithFence(usedFence);
    }

    // 1st poll: fence not ready yet
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce(Return(VK_NOT_READY));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(IsDone(waitable));

    // 2nd poll: fence ready -> should destroy created fence and mark waitable done
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
    EXPECT_TRUE(IsDone(waitable));
}

TEST_F(DeviceOpTrackerTest, PollAndProcessGarbageDestroysCompletedObjectPastTimeout) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    VkSemaphore sem = reinterpret_cast<VkSemaphore>(0x7777'0001);

    DeviceOpTracker tracker(mDevice, &mDispatch, std::chrono::milliseconds(10));
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        DeviceOpWaitable waitable = builder.OnQueueSubmittedWithFence(usedFence);
        tracker.AddPendingGarbage(std::move(waitable), sem);
    }

    // Idle past the auto-delete timeout before polling; the fence is already signaled so
    // PollAndProcessGarbage must destroy the semaphore instead of leaking it.
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);
    EXPECT_CALL(mMockDispatch, vkDestroySemaphore(mDevice, sem, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, PollAndProcessGarbageLeaksUnfinishedObjectPastTimeout) {
    VkSemaphore sem = reinterpret_cast<VkSemaphore>(0x7777'0002);
    std::promise<void> promise;
    DeviceOpWaitable pendingWaitable = promise.get_future().share();

    DeviceOpTracker tracker(mDevice, &mDispatch, std::chrono::milliseconds(10));
    tracker.AddPendingGarbage(pendingWaitable, sem);

    // Waitable is still pending past the timeout: drop without destroying an in-use handle.
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_CALL(mMockDispatch, vkDestroySemaphore(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();

    promise.set_value();
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, CompletePendingOpsForFenceCompletesWaitableAndStopsPolling) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    {
        DeviceOpBuilder builder(tracker);
        waitable = builder.OnQueueSubmittedWithFence(guestFence);
    }

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence))
        .WillOnce(Return(VK_NOT_READY));
    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(IsDone(waitable));

    auto pendingWaitable = tracker.GetPendingOpWaitableForFence(guestFence);
    ASSERT_TRUE(pendingWaitable.has_value());
    EXPECT_FALSE(IsDone(*pendingWaitable));

    tracker.CompletePendingOpsForFence(guestFence);
    EXPECT_TRUE(IsDone(waitable));
    EXPECT_TRUE(IsDone(*pendingWaitable));
    EXPECT_FALSE(tracker.GetPendingOpWaitableForFence(guestFence).has_value());

    // The fence may be reset, rebound, or destroyed from here on, so it must not be polled.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    tracker.OnDestroyDevice();
}

TEST_F(DeviceOpTrackerTest, CompletePendingOpsForFenceKeepsOpsOfOtherFences) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0000);
    VkFence otherGuestFence = reinterpret_cast<VkFence>(0x5679'0000);
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable otherWaitable;
    DeviceOpWaitable createdWaitable;
    {
        DeviceOpBuilder builder(tracker);
        otherWaitable = builder.OnQueueSubmittedWithFence(otherGuestFence);
    }
    {
        DeviceOpBuilder builder(tracker);
        createdWaitable = builder.OnQueueSubmittedWithFence(builder.CreateFenceForOp());
    }

    tracker.CompletePendingOpsForFence(guestFence);
    // A fence created for an op is owned by the tracker and completes only by signaling.
    tracker.CompletePendingOpsForFence(createdFence);
    EXPECT_FALSE(tracker.GetPendingOpWaitableForFence(createdFence).has_value());
    EXPECT_TRUE(tracker.GetPendingOpWaitableForFence(otherGuestFence).has_value());
    EXPECT_FALSE(IsDone(otherWaitable));
    EXPECT_FALSE(IsDone(createdWaitable));

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, otherGuestFence))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
    EXPECT_TRUE(IsDone(otherWaitable));
    EXPECT_TRUE(IsDone(createdWaitable));
    EXPECT_FALSE(tracker.GetPendingOpWaitableForFence(otherGuestFence).has_value());
}

TEST_F(DeviceOpTrackerTest, PendingFenceGarbageWaitsForAllPendingOpsForFence) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable olderWaitable;
    DeviceOpWaitable newerWaitable;
    {
        DeviceOpBuilder builder(tracker);
        olderWaitable = builder.OnQueueSubmittedWithFence(guestFence);
    }
    {
        DeviceOpBuilder builder(tracker);
        newerWaitable = builder.OnQueueSubmittedWithFence(guestFence);
    }
    tracker.AddPendingGarbage(newerWaitable, guestFence);

    // Fence signals between polling the older op (VK_NOT_READY) and the newer op (VK_SUCCESS):
    // newerWaitable completes, but vkDestroyFence must wait until the older op also finishes.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence))
        .WillOnce(Return(VK_NOT_READY))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(IsDone(olderWaitable));
    EXPECT_TRUE(IsDone(newerWaitable));

    // Next poll completes the older op and safely destroys the fence.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence)).WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, guestFence, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
    EXPECT_TRUE(IsDone(olderWaitable));
}

TEST_F(DeviceOpTrackerTest, PendingFenceGarbagePastTimeoutNotDestroyedWhileOpStillPending) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch, std::chrono::milliseconds(10));
    DeviceOpWaitable olderWaitable;
    DeviceOpWaitable newerWaitable;
    {
        DeviceOpBuilder builder(tracker);
        olderWaitable = builder.OnQueueSubmittedWithFence(guestFence);
    }
    {
        DeviceOpBuilder builder(tracker);
        newerWaitable = builder.OnQueueSubmittedWithFence(guestFence);
    }
    tracker.AddPendingGarbage(newerWaitable, guestFence);

    // Complete only newerWaitable, leaving olderWaitable still polling guestFence.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence))
        .WillOnce(Return(VK_NOT_READY))
        .WillOnce(Return(VK_SUCCESS));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    EXPECT_TRUE(IsDone(newerWaitable));

    // Past the auto-delete timeout, guestFence must still not be destroyed while olderWaitable
    // remains in mPollFunctions.
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence))
        .WillOnce(Return(VK_NOT_READY));
    EXPECT_CALL(mMockDispatch, vkDestroyFence(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(IsDone(olderWaitable));

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, guestFence)).WillOnce(Return(VK_SUCCESS));
    tracker.OnDestroyDevice();
}

TEST_F(DeviceOpTrackerTest, AddPendingGarbageDestroysImagesAndFreesMemoryWhenDone) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    VkImage linearImg = reinterpret_cast<VkImage>(0x3333'0000);
    VkImage optimalImg = reinterpret_cast<VkImage>(0x4444'0000);
    VkDeviceMemory optimalMem = reinterpret_cast<VkDeviceMemory>(0x5555'0000);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        waitable = builder.OnQueueSubmittedWithFence(usedFence);
    }

    tracker.AddPendingGarbage(waitable, linearImg);
    tracker.AddPendingGarbage(waitable, optimalImg);
    tracker.AddPendingGarbage(waitable, optimalMem);

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce(Return(VK_NOT_READY));
    EXPECT_CALL(mMockDispatch, vkDestroyImage(_, _, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkFreeMemory(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();

    {
        ::testing::InSequence seq;
        EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
            .WillOnce(Return(VK_SUCCESS));
        EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);
        EXPECT_CALL(mMockDispatch, vkDestroyImage(mDevice, linearImg, nullptr)).Times(1);
        EXPECT_CALL(mMockDispatch, vkDestroyImage(mDevice, optimalImg, nullptr)).Times(1);
        EXPECT_CALL(mMockDispatch, vkFreeMemory(mDevice, optimalMem, nullptr)).Times(1);
    }
    tracker.PollAndProcessGarbage();
    EXPECT_TRUE(IsDone(waitable));
}

TEST_F(DeviceOpTrackerTest, AddPendingGarbageWaitsForAllWaitablesBeforeDestroyingImageAndMemory) {
    VkImage img = reinterpret_cast<VkImage>(0x3333'0001);
    VkDeviceMemory mem = reinterpret_cast<VkDeviceMemory>(0x5555'0001);

    std::promise<void> slowQueuePromise;
    std::promise<void> fastQueuePromise;
    DeviceOpWaitable slowWaitable = slowQueuePromise.get_future().share();
    DeviceOpWaitable fastWaitable = fastQueuePromise.get_future().share();

    DeviceOpTracker tracker(mDevice, &mDispatch);
    tracker.AddPendingGarbage({slowWaitable, fastWaitable}, img);
    tracker.AddPendingGarbage({slowWaitable, fastWaitable}, mem);

    // Complete the newer/faster queue first: image and memory must remain alive while slowWaitable
    // is still pending.
    fastQueuePromise.set_value();
    EXPECT_CALL(mMockDispatch, vkDestroyImage(_, _, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkFreeMemory(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();

    // Once all waitables complete, both image and memory are destroyed.
    slowQueuePromise.set_value();
    EXPECT_CALL(mMockDispatch, vkDestroyImage(mDevice, img, nullptr)).Times(1);
    EXPECT_CALL(mMockDispatch, vkFreeMemory(mDevice, mem, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, OnQueueDeferredWithFenceAbortCallbackRetiresWaitableAndDestroysFence) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    VkImage img = reinterpret_cast<VkImage>(0x3333'0002);
    EXPECT_CALL(mMockDispatch, vkCreateFence(mDevice, _, _, _)).Times(1);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    std::function<void()> abortFn;
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        ASSERT_EQ(usedFence, createdFence);
        waitable = builder.OnQueueDeferredWithFence(usedFence, &abortFn);
    }
    tracker.AddPendingGarbage(waitable, img);
    EXPECT_FALSE(IsDone(waitable));

    // Abort deferred dispatch before it reaches host vkQueueSubmit: synthetic fence must be
    // destroyed immediately, waitable must become ready, and subsequent PollAndProcessGarbage must
    // destroy dependent garbage without polling vkGetFenceStatus.
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr)).Times(1);
    ASSERT_TRUE(static_cast<bool>(abortFn));
    abortFn();
    EXPECT_TRUE(IsDone(waitable));

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkDestroyImage(mDevice, img, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, OnQueueDeferredWithFencePollHoldsFenceAliveAcrossConcurrentAbort) {
    VkFence createdFence = reinterpret_cast<VkFence>(0x1234'0000);
    EXPECT_CALL(mMockDispatch, vkCreateFence(mDevice, _, _, _)).Times(1);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    std::function<void()> abortFn;
    {
        DeviceOpBuilder builder(tracker);
        VkFence usedFence = builder.CreateFenceForOp();
        ASSERT_EQ(usedFence, createdFence);
        waitable = builder.OnQueueDeferredWithFence(usedFence, &abortFn);
    }

    bool fenceDestroyed = false;
    bool destroyedDuringGetFenceStatus = false;
    EXPECT_CALL(mMockDispatch, vkDestroyFence(mDevice, createdFence, nullptr))
        .WillOnce([&](VkDevice, VkFence, const VkAllocationCallbacks*) { fenceDestroyed = true; });
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(mDevice, createdFence))
        .WillOnce([&](VkDevice, VkFence) {
            abortFn();
            destroyedDuringGetFenceStatus = fenceDestroyed;
            return VK_NOT_READY;
        });

    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(destroyedDuringGetFenceStatus);
    EXPECT_TRUE(fenceDestroyed);
    EXPECT_TRUE(IsDone(waitable));
}

TEST_F(DeviceOpTrackerTest, OnQueueDeferredWithFenceNullFenceRemainsPendingUntilAborted) {
    VkImage img = reinterpret_cast<VkImage>(0x3333'0003);
    VkDeviceMemory mem = reinterpret_cast<VkDeviceMemory>(0x5555'0003);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    std::function<void()> abortFn;
    {
        DeviceOpBuilder builder(tracker);
        waitable = builder.OnQueueDeferredWithFence(VK_NULL_HANDLE, &abortFn);
    }
    tracker.AddPendingGarbage(waitable, img);
    tracker.AddPendingGarbage(waitable, mem);

    // Polling before abort must keep the deferred op pending and must not destroy dependent
    // image/memory handles while the submission is still deferred.
    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkDestroyImage(_, _, _)).Times(0);
    EXPECT_CALL(mMockDispatch, vkFreeMemory(_, _, _)).Times(0);
    tracker.PollAndProcessGarbage();
    EXPECT_FALSE(IsDone(waitable));

    // Once aborted, the waitable completes and dependent garbage is cleaned up.
    ASSERT_TRUE(static_cast<bool>(abortFn));
    abortFn();
    EXPECT_TRUE(IsDone(waitable));

    EXPECT_CALL(mMockDispatch, vkDestroyImage(mDevice, img, nullptr)).Times(1);
    EXPECT_CALL(mMockDispatch, vkFreeMemory(mDevice, mem, nullptr)).Times(1);
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerTest, CompletePendingOpsForFenceSafeWithDeferredAbortCallback) {
    VkFence guestFence = reinterpret_cast<VkFence>(0x5678'0001);

    DeviceOpTracker tracker(mDevice, &mDispatch);
    DeviceOpWaitable waitable;
    std::function<void()> abortFn;
    {
        DeviceOpBuilder builder(tracker);
        waitable = builder.OnQueueDeferredWithFence(guestFence, &abortFn);
    }

    auto pendingWaitable = tracker.GetPendingOpWaitableForFence(guestFence);
    ASSERT_TRUE(pendingWaitable.has_value());
    EXPECT_FALSE(IsDone(waitable));

    // Completing pending ops for a recycled caller fence must satisfy the deferred waitable
    // cleanly, and invoking abortFn() afterward must be a safe no-op (no double promise set).
    tracker.CompletePendingOpsForFence(guestFence);
    EXPECT_TRUE(IsDone(waitable));
    EXPECT_FALSE(tracker.GetPendingOpWaitableForFence(guestFence).has_value());
    ASSERT_TRUE(static_cast<bool>(abortFn));
    abortFn();

    EXPECT_CALL(mMockDispatch, vkGetFenceStatus(_, _)).Times(0);
    tracker.PollAndProcessGarbage();
}

TEST_F(DeviceOpTrackerDeathTest, OnQueueSubmissionAbortedMismatchedFence) {
    VkFence wrongFence = reinterpret_cast<VkFence>(0x9999'0000);

    ASSERT_DEATH(
        {
            DeviceOpTracker tracker(mDevice, &mDispatch);
            DeviceOpBuilder builder(tracker);
            builder.CreateFenceForOp();
            builder.OnQueueSubmissionAborted(wrongFence);
        },
        MatchesStdRegex(".*Invalid usage.*"));
}

TEST_F(DeviceOpTrackerDeathTest, UnfinishedBuilderTriggersFatal) {
    ASSERT_DEATH(
        {
            DeviceOpTracker tracker(mDevice, &mDispatch);
            DeviceOpBuilder builder(tracker);
            builder.CreateFenceForOp();
            // Neither OnQueueSubmittedWithFence nor OnQueueSubmissionAborted is called
        },
        MatchesStdRegex(".*Invalid usage.*"));
}

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
