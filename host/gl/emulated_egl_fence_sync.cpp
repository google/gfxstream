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
#include "emulated_egl_fence_sync.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "OpenGLESDispatch/DispatchTables.h"
#include "OpenGLESDispatch/EGLDispatch.h"
#include "render_thread_info_gl.h"
#include "gfxstream/containers/StaticMap.h"
#include "gfxstream/host/stream_utils.h"
#include "gfxstream/synchronization/Lock.h"

namespace gfxstream {
namespace host {
namespace gl {
namespace {

using gfxstream::base::StaticMap;

// Maps the opaque handles handed to the guest to fences, so that host pointers
// never cross the guest boundary. Fences register during create() and unregister
// from their destructor.
class FenceRegistry {
  public:
    uint64_t registerFence(EmulatedEglFenceSync* ptr, uint64_t* outHandle) {
        gfxstream::base::AutoWriteLock lock(mLock);
        uint64_t handle = mNextHandle++;
        while (handle == 0 || mFences.find(handle) != mFences.end()) {
            handle = mNextHandle++;
        }
        // Write *outHandle while holding mLock and before publishing |handle| in
        // mFences so a concurrent destroy on |handle| observes the final mHandle
        // in ~EmulatedEglFenceSync() and the creator never touches |ptr| after
        // publication.
        *outHandle = handle;
        mFences[handle] = ptr;
        return handle;
    }

    void unregisterFence(uint64_t handle, EmulatedEglFenceSync* ptr) {
        gfxstream::base::AutoWriteLock lock(mLock);
        // onLoad() may have dropped |handle|, or replaced it with a snapshot entry,
        // while |ptr| was still alive: only remove the entry if it is still ours.
        auto it = mFences.find(handle);
        if (it != mFences.end() && it->second == ptr) {
            mFences.erase(it);
        }
    }

    // Returns the fence for |handle| with a reference taken on behalf of the
    // caller, or null. The reference is taken while the lock is held: a fence only
    // unregisters from its destructor, so a registered fence has not been freed
    // yet, and tryIncRef() fails if its last reference is already gone.
    EmulatedEglFenceSync* acquire(uint64_t handle) {
        gfxstream::base::AutoReadLock lock(mLock);
        auto it = mFences.find(handle);
        if (it == mFences.end() || !it->second || !it->second->tryIncRef()) {
            return nullptr;
        }
        return it->second;
    }

    void onSave(gfxstream::Stream* stream) {
        gfxstream::base::AutoReadLock lock(mLock);
        saveCollection(
            stream, mFences,
            [](gfxstream::Stream* stream,
               const std::pair<uint64_t, EmulatedEglFenceSync*>& entry) {
                stream->putBe64(entry.first);
            });
    }

    void onLoad(gfxstream::Stream* stream) {
        gfxstream::base::AutoWriteLock lock(mLock);
        // The snapshot replaces the guest, and its handles come from the same
        // numbering as the fences created before the load, so those must not stay
        // reachable: a restored handle would otherwise resolve to an unrelated
        // fence. Fences that are still alive are left to whoever holds references
        // on them, but can no longer be found (or released) through their handle.
        mFences.clear();
        uint64_t maxHandle = 0;
        loadCollection(
            stream, &mFences,
            [&maxHandle](gfxstream::Stream* stream) {
                uint64_t handle = stream->getBe64();
                if (handle > maxHandle) {
                    maxHandle = handle;
                }
                return std::make_pair(handle, static_cast<EmulatedEglFenceSync*>(nullptr));
            });
        if (maxHandle >= mNextHandle && maxHandle < UINT64_MAX) {
            mNextHandle = maxHandle + 1;
        }
    }

  private:
    mutable gfxstream::base::ReadWriteLock mLock;
    uint64_t mNextHandle = 1;
    std::unordered_map<uint64_t, EmulatedEglFenceSync*> mFences;
};

FenceRegistry* sFenceRegistry() {
    static FenceRegistry* s = new FenceRegistry;
    return s;
}

// Timeline class is meant to delete native fences after the
// sync device has incremented the timeline.  We assume a
// maximum number of outstanding timelines in the guest (16) in
// order to derive when a native fence is definitely safe to
// delete. After at least that many timeline increments have
// happened, we sweep away the remaining native fences.
// The function that performs the deleting,
// incrementTimelineAndDeleteOldFences(), happens on the SyncThread.

class Timeline {
  public:
    Timeline() = default;

    static constexpr int kMaxGuestTimelines = 16;
    void addFence(EmulatedEglFenceSync* fence) {
        mFences.set(fence, mTime.load() + kMaxGuestTimelines);
    }

    void incrementTimelineAndDeleteOldFences() {
        ++mTime;
        sweep();
    }

    void sweep() {
        std::vector<EmulatedEglFenceSync*> expired;
        mFences.eraseIf(
            [time = mTime.load(), &expired](EmulatedEglFenceSync* fence, int fenceTime) {
                if (fenceTime > time) {
                    return false;
                }
                expired.push_back(fence);
                return true;
            });

        for (EmulatedEglFenceSync* fence : expired) {
            // Timeline owns a reference on |fence| until decRef() below, keeping
            // |fence| alive while checking shouldDestroyWhenSignaled() and
            // dropping the guest creation reference (at most once).
            if (fence->shouldDestroyWhenSignaled()) {
                fence->releaseGuestRef();
            }
            fence->decRef();
        }
    }

  private:
    std::atomic<int> mTime {0};
    StaticMap<EmulatedEglFenceSync*, int> mFences;
};

static Timeline* sTimeline() {
    static Timeline* t = new Timeline;
    return t;
}

}  // namespace

// static
void EmulatedEglFenceSync::incrementTimelineAndDeleteOldFences() {
    sTimeline()->incrementTimelineAndDeleteOldFences();
}

// static
uint64_t EmulatedEglFenceSync::create(
        EGLDisplay display,
        bool hasNativeFence,
        bool destroyWhenSignaled) {
    // Assumes that there is a valid + current OpenGL context.
    assert(RenderThreadInfoGl::get());

    auto sync = s_egl.eglCreateSyncKHR(display, EGL_SYNC_FENCE_KHR, nullptr);
    if (sync == EGL_NO_SYNC_KHR) {
        GFXSTREAM_ERROR("Failed to create EGL fence sync: %d", s_egl.eglGetError());
        return 0;
    }

    // This MUST be present, or we get a deadlock effect.
    s_gles2.glFlush();

    auto* fence = new EmulatedEglFenceSync(display,
                                           sync,
                                           hasNativeFence,
                                           destroyWhenSignaled);

    // Publish the handle only after |fence| is completely initialized (including
    // its initial refcount). registerFence() stores |fence->mHandle| while
    // holding FenceRegistry::mLock, so once registerFence() returns, |fence|
    // must not be touched unless we still hold Timeline's separate reference.
    const uint64_t handle = sFenceRegistry()->registerFence(fence, &fence->mHandle);
    if (hasNativeFence) {
        // |fence| started with mCount == 2 (guest ref + Timeline ref), and
        // releaseGuestRef() can drop at most the guest ref, so |fence| stays
        // alive until Timeline::sweep() drops its ref.
        sTimeline()->addFence(fence);
    }
    return handle;
}

EmulatedEglFenceSync::EmulatedEglFenceSync(EGLDisplay display,
                                           EGLSyncKHR sync,
                                           bool hasNativeFence,
                                           bool destroyWhenSignaled)
    : mDestroyWhenSignaled(destroyWhenSignaled),
      mCount(hasNativeFence ? 2 : 1),
      mDisplay(display),
      mSync(sync) {}

EmulatedEglFenceSync::~EmulatedEglFenceSync() {
    sFenceRegistry()->unregisterFence(mHandle, this);
}

EGLint EmulatedEglFenceSync::wait(uint64_t timeout) {
    incRef();
    EGLint wait_res =
        s_egl.eglClientWaitSyncKHR(mDisplay, mSync,
                                   EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                                   timeout);
    decRef();
    return wait_res;
}

void EmulatedEglFenceSync::waitAsync() {
    s_egl.eglWaitSyncKHR(mDisplay, mSync, 0);
}

bool EmulatedEglFenceSync::isSignaled() {
    EGLint val;
    if (EGL_TRUE ==
            s_egl.eglGetSyncAttribKHR(
                mDisplay, mSync, EGL_SYNC_STATUS_KHR, &val))
        return val == EGL_SIGNALED_KHR;

    return true; // if invalid, treat as signaled
}

void EmulatedEglFenceSync::destroy() {
    s_egl.eglDestroySyncKHR(mDisplay, mSync);
}

// Snapshots for EmulatedEglFenceSync//////////////////////////////////////////////////////
// It's possible, though it does not happen often, that a fence
// can be created but not yet waited on by the guest, which
// needs careful handling:
//
// 1. Avoid manipulating garbage memory on snapshot restore;
// rcCreateSyncKHR *creates new fence in valid memory*
// --snapshot--
// rcClientWaitSyncKHR *refers to uninitialized memory*
// rcDestroySyncKHR *refers to uninitialized memory*
// 2. Make rcCreateSyncKHR/rcDestroySyncKHR implementations return
// the "signaled" status if referring to previous snapshot fences. It's
// assumed that the GPU is long done with them.
// 3. Avoid name collisions where a new EmulatedEglFenceSync object is created
// that has the same uint64_t handle as an EmulatedEglFenceSync object from a previous
// snapshot, and never expose raw host heap pointers to the guest.

// static
void EmulatedEglFenceSync::onSave(gfxstream::Stream* stream) {
    sFenceRegistry()->onSave(stream);
}

// static
void EmulatedEglFenceSync::onLoad(gfxstream::Stream* stream) {
    sFenceRegistry()->onLoad(stream);
}

// static
EmulatedEglFenceSync::Ref EmulatedEglFenceSync::acquireFromHandle(uint64_t handle) {
    return Ref(sFenceRegistry()->acquire(handle));
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
