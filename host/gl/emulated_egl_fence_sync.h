/*
* Copyright (C) 2016 The Android Open Source Project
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

#pragma once

#include <atomic>
#include <memory>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "gfxstream/Compiler.h"
#include "render-utils/stream.h"
#include "gfxstream/synchronization/Lock.h"

namespace gfxstream {
namespace host {
namespace gl {

// The EmulatedEglFenceSync class wraps actual EGLSyncKHR objects
// and issues calls to eglCreateSyncKHR, eglClientWaitSyncKHR,
// and eglDestroySyncKHR.
//
// The purpose of this class:
// - We need to track EGL sync objects created by the guest and
//   realized in the host OpenGL driver. They are passed between
//   guest and host all the time.
// - In particular, we also need to destroy EGL sync objects at
//   the proper time. There are at least 3 issues (referenced below
//   in spec comments):
//   1 According to spec, we would need to allow concurrent
//     eglClientWaitSyncKHR and eglDestroySyncKHR to all finish
//     properly.
//   2 If the EGL sync object is of EGL_SYNC_NATIVE_FENCE_ANDROID
//     nature, we cannot mirror the guest's call to eglDestroySyncKHR
//     by calling the same function on the host, because Goldfish
//     sync device can only know when native fence FD's are signaled
//     when a host-side EGL sync object is signaled. Thus, we would
//     need to delete such sync objects after both the guest and
//     the Goldfish sync device are done with them.
//   3 We sometimes create sync objects that are only seen by
//     the Goldfish OpenGL driver in the guest, such as for
//     implementing eglSwapBuffers() in a way that avoids
//     out of order frames. It is cumbersome to eglDestroySyncKHR
//     those on the guest, as that would require starting up another guest
//     thread and OpenGL context (complete with host connection)
//     to destroy it.
class EmulatedEglFenceSync {
  public:
    // Creates a fence wrapping eglCreateSyncKHR on the host OpenGL driver and
    // returns its opaque guest-visible handle, or 0 on failure.
    // |hasNativeFence| specifies whether this sync object
    // is of EGL_SYNC_NATIVE_FENCE_ANDROID nature (2), and
    // |destroyWhenSignaled| specifies whether or not to destroy
    // the sync object when the native fence FD becomes signaled (3).
    static uint64_t create(
        EGLDisplay display,
        bool hasNativeFence,
        bool destroyWhenSignaled);

    ~EmulatedEglFenceSync();

    // wait() wraps eglClientWaitSyncKHR. During such a wait, we need
    // to increment the reference count while the wait is active,
    // in case there is a concurrent call to eglDestroySyncKHR (1).
    EGLint wait(uint64_t timeout);

    // waitAsync wraps eglWaitSyncKHR.
    void waitAsync();

    // isSignaled wraps eglGetSyncAttribKHR.
    bool isSignaled();

    bool shouldDestroyWhenSignaled() const {
        return mDestroyWhenSignaled;
    }

    // When a native fence gets signaled, this function is called to update the
    // timeline counter in the EmulatedEglFenceSync internal timeline and delete old
    // fences.
    static void incrementTimelineAndDeleteOldFences();

    // incRef() / decRef() increment/decrement refence counts in order
    // to deal with sync object destruction. This is a simple reference
    // counting implementation that is almost literally the kref() in
    // the Linux kernel.
    //
    // We do not use shared_ptr or anything like that here because
    // we need to explicitly manipulate the reference count in order to
    // satisfy (1,2,3) above.
    void incRef() { assert(mCount > 0); ++mCount; }
    // Like incRef(), but for callers that do not hold a reference yet: fails once
    // the last reference has been dropped, i.e. while the fence is being destroyed.
    bool tryIncRef() {
        int count = mCount.load();
        while (count > 0) {
            if (mCount.compare_exchange_weak(count, count + 1)) {
                return true;
            }
        }
        return false;
    }
    bool decRef() {
        // The count has to reach 0 before destruction starts, so that tryIncRef()
        // cannot revive a fence that is being destroyed.
        const int prev = mCount.fetch_sub(1);
        assert(prev > 0);
        if (prev == 1) {
            // destroy() here would delay calls to eglDestroySyncKHR
            // in the host driver until all waits have completed,
            // which is a bit different from simply allowing concurrent calls.
            // But, from the guest's perspective, the contract of allowing
            // everything to finish is still fulfilled, and there is
            // no reason to think (theoretically or practically) that
            // is undesirable to destroy the underlying EGL sync object
            // a tiny bit later. We could have put in extra logic to allow
            // concurrent destruction, but this would have made the code
            // undesirably less simple.
            destroy();
            // This delete-then-return seems OK.
            delete this;
            return true;
        }
        return false;
    }

    // Drops the single guest creation reference at most once so that duplicate
    // rcDestroySyncKHR / rcDestroySyncKHRAsync calls (or a Timeline sweep racing
    // with guest destruction) cannot steal another holder's reference.
    bool releaseGuestRef() {
        if (!mGuestRefReleased.exchange(true, std::memory_order_acq_rel)) {
            return decRef();
        }
        return false;
    }

    void setIsCompositionFence(bool isComposition) {
        mIsCompositionFence.store(isComposition, std::memory_order_relaxed);
    }

    bool isCompositionFence() const {
        return mIsCompositionFence.load(std::memory_order_relaxed);
    }

    uint64_t handle() const { return mHandle; }

    // A held reference to a fence, dropped with decRef() when it goes out of scope.
    struct RefReleaser {
        void operator()(EmulatedEglFenceSync* fence) const { fence->decRef(); }
    };
    using Ref = std::unique_ptr<EmulatedEglFenceSync, RefReleaser>;

    // Looks up the fence for a guest-visible |handle| and takes a reference on it
    // while the registry is locked, so that it cannot be destroyed between the
    // lookup and its use. Returns null for handles that are unknown, already
    // destroyed, or restored from a snapshot.
    static Ref acquireFromHandle(uint64_t handle);

    // Functions for snapshotting all fence state at once
    static void onSave(gfxstream::Stream* stream);
    static void onLoad(gfxstream::Stream* stream);

  private:
    EmulatedEglFenceSync(EGLDisplay display,
                         EGLSyncKHR sync,
                         bool hasNativeFence,
                         bool destroyWhenSignaled);

    uint64_t mHandle = 0;
    bool mDestroyWhenSignaled;
    std::atomic<int> mCount;
    std::atomic<bool> mGuestRefReleased {false};

    // EGL state needed for calling OpenGL sync operations.
    EGLDisplay mDisplay;
    EGLSyncKHR mSync;

    // Whether this fence was against composition, in which case
    // we should make this wait till next vsync.
    std::atomic<bool> mIsCompositionFence {false};

    // destroy() wraps eglDestroySyncKHR. This is private, because we need
    // careful control of when eglDestroySyncKHR is actually called.
    void destroy();

    DISALLOW_COPY_AND_ASSIGN(EmulatedEglFenceSync);
};

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
