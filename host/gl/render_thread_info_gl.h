// Copyright 2022 The Android Open Source Project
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

#include <optional>
#include <string>

#include "emulated_egl_context.h"
#include "emulated_egl_window_surface.h"
#include "gfxstream/host/handle.h"
#include "gles1_dec/gles_v1_decoder.h"
#include "gles2_dec/gles_v2_decoder.h"
#include "render-utils/stream.h"
#include "stale_ptr_registry.h"

namespace gfxstream {
namespace host {
class GlobalState;
namespace gl {
class EmulationGl;

struct RenderThreadInfoGl {
    // Create new instance. Only call this once per thread.
    // Future calls to get() will return this instance until
    // it is destroyed.
    RenderThreadInfoGl(EmulationGl* emulationGl);

    // Destructor.
    ~RenderThreadInfoGl();

    // Return the current thread's instance, if any, or NULL.
    static RenderThreadInfoGl* get();

    // Functions to save / load a snapshot
    // They must be called after Framebuffer snapshot
    void onSave(gfxstream::Stream* stream);
    bool onLoad(gfxstream::Stream* stream);

    // Must be called on the owning render thread before the snapshot is
    // saved: waits until all GL commands issued so far on this thread's
    // current context have completed, so that texture contents read back
    // from another context by FrameBuffer::onSave are up to date.
    void finishBeforeSnapshot();

    // Sometimes we can load render thread info before
    // FrameBuffer repopulates the contexts.
    void postLoadRefreshCurrentContextSurfacePtrs();

    void clearPendingLoadBind() {
        currContextHandleFromLoad = 0;
        currDrawSurfHandleFromLoad = 0;
        currReadSurfHandleFromLoad = 0;
        m_needsContextBindFromLoad = false;
    }

    // The unique id of owner guest process of this render thread
    uint64_t m_puid = 0;

    // All the contexts that are created by this render thread.
    // New emulator manages contexts in guest process level,
    // m_contextSet should be deprecated. It is only kept for
    // backward compatibility reason.
    ThreadContextSet                m_contextSet;
    // all the window surfaces that are created by this render thread
    WindowSurfaceSet                m_windowSet;

    // Current EGL context, draw surface and read surface.
    HandleType currContextHandleFromLoad = 0;
    HandleType currDrawSurfHandleFromLoad = 0;
    HandleType currReadSurfHandleFromLoad = 0;
    bool m_needsContextBindFromLoad = false;

    EmulatedEglContextPtr currContext;
    EmulatedEglWindowSurfacePtr currDrawSurf;
    EmulatedEglWindowSurfacePtr currReadSurf;

    // Decoder states.
    GLESv1Decoder                   m_glDec;
    GLESv2Decoder                   m_gl2Dec;

    EmulationGl* m_emulationGl = nullptr;
};

}  // namespace gl
}  // namespace host
}  // namespace gfxstream