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

#include "render_thread_info_gl.h"

#include <unordered_set>

#include "OpenGLESDispatch/DispatchTables.h"
#include "OpenGLESDispatch/EGLDispatch.h"
#include "OpenGLESDispatch/GLESv1Dispatch.h"
#include "OpenGLESDispatch/GLESv2Dispatch.h"
#include "emulation_gl.h"
#include "gfxstream/containers/Lookup.h"
#include "gfxstream/host/stream_utils.h"
#include "gfxstream/synchronization/Lock.h"

namespace gfxstream {
namespace host {
namespace gl {

using gfxstream::base::AutoLock;
using gfxstream::base::Lock;
using gfxstream::Stream;

static thread_local RenderThreadInfoGl* tlThreadInfo = nullptr;

RenderThreadInfoGl::RenderThreadInfoGl(EmulationGl* emulationGl) : m_emulationGl(emulationGl) {
    m_glDec.initGL(gles1_dispatch_get_proc_func, nullptr);
    m_gl2Dec.initGL(gles2_dispatch_get_proc_func, nullptr);

    if (tlThreadInfo != nullptr) {
      GFXSTREAM_FATAL("Attempted to set thread local GL render thread info twice.");
    }
    tlThreadInfo = this;
}

RenderThreadInfoGl::~RenderThreadInfoGl() {
    tlThreadInfo = nullptr;
}

RenderThreadInfoGl* RenderThreadInfoGl::get() { return tlThreadInfo; }

void RenderThreadInfoGl::finishBeforeSnapshot() {
    if (!currContext || m_needsContextBindFromLoad) {
        return;
    }
    // The snapshot is taken from a different context (and thread). Pending
    // commands in this context - texture uploads, draws into EGLImage
    // backed textures - are not guaranteed to be visible there until they
    // have completed, which would otherwise be read back as stale data.
    if (currContext->clientVersion() > GLESApi_CM) {
        s_gles2.glFinish();
    } else {
        s_gles1.glFinish();
    }
}

void RenderThreadInfoGl::onSave(Stream* stream) {
    const auto writeHandle = [stream](const auto& obj, HandleType fallbackFromLoad) {
        stream->putBe32(obj ? obj->getHndl() : fallbackFromLoad);
    };
    writeHandle(currContext, currContextHandleFromLoad);
    writeHandle(currDrawSurf, currDrawSurfHandleFromLoad);
    writeHandle(currReadSurf, currReadSurfHandleFromLoad);

    saveCollection(stream, m_contextSet, [](Stream* stream, HandleType val) {
        stream->putBe32(val);
    });
    saveCollection(stream, m_windowSet, [](Stream* stream, HandleType val) {
        stream->putBe32(val);
    });

    stream->putBe64(m_puid);

    // No need to associate render threads with sync threads
    // if there is a global sync thread. This is only needed
    // to maintain backward compatibility with snapshot file format.
    // (Used to be: stream->putBe64(syncThreadAlias))
    stream->putBe64(0);
}

bool RenderThreadInfoGl::onLoad(Stream* stream) NO_THREAD_SAFETY_ANALYSIS {
    assert(m_emulationGl);

    HandleType ctxHndl = stream->getBe32();
    HandleType drawSurf = stream->getBe32();
    HandleType readSurf = stream->getBe32();

    currContextHandleFromLoad = ctxHndl;
    currDrawSurfHandleFromLoad = drawSurf;
    currReadSurfHandleFromLoad = readSurf;
    m_needsContextBindFromLoad = true;

    currContext = m_emulationGl->getContext(ctxHndl);
    currDrawSurf = m_emulationGl->getWindowSurface(drawSurf);
    currReadSurf = m_emulationGl->getWindowSurface(readSurf);

    loadCollection(stream, &m_contextSet, [](Stream* stream) {
        return stream->getBe32();
    });
    loadCollection(stream, &m_windowSet, [](Stream* stream) {
        return stream->getBe32();
    });

    m_puid = stream->getBe64();

    // (Used to be: syncThreadAlias = stream->getBe64())
    stream->getBe64();

    return true;
}

void RenderThreadInfoGl::postLoadRefreshCurrentContextSurfacePtrs() NO_THREAD_SAFETY_ANALYSIS {
    assert(m_emulationGl);

    const HandleType loadedCtx = currContextHandleFromLoad;
    const HandleType loadedDraw = currDrawSurfHandleFromLoad;
    const HandleType loadedRead = currReadSurfHandleFromLoad;

    currContext = m_emulationGl->getContext(loadedCtx);
    currDrawSurf = m_emulationGl->getWindowSurface(loadedDraw);
    currReadSurf = m_emulationGl->getWindowSurface(loadedRead);

    const HandleType ctx = currContext ? currContext->getHndl() : 0;
    const HandleType draw = currDrawSurf ? currDrawSurf->getHndl() : 0;
    const HandleType read = currReadSurf ? currReadSurf->getHndl() : 0;
    if (!m_emulationGl->bindContext(ctx, draw, read)) {
        const bool hasMissingHandle = (loadedCtx != 0 && ctx == 0) ||
                                      (loadedDraw != 0 && draw == 0) ||
                                      (loadedRead != 0 && read == 0) ||
                                      ((ctx || draw || read) && (!ctx || !draw || !read));
        const char* action =
            (ctx == 0) ? "clearing pending load bind because no restored context is resolved"
                       : "deferring glFinish() until a subsequent bindContext() succeeds";
        if (hasMissingHandle) {
            GFXSTREAM_ERROR(
                "Failed to bind restored GL context after snapshot load: unresolved handle "
                "(loaded ctx=%u, draw=%u, read=%u; resolved ctx=%u, draw=%u, read=%u); %s. "
                "Verify snapshot context and surface handles were restored before binding.",
                static_cast<unsigned>(loadedCtx), static_cast<unsigned>(loadedDraw),
                static_cast<unsigned>(loadedRead), static_cast<unsigned>(ctx),
                static_cast<unsigned>(draw), static_cast<unsigned>(read), action);
        } else {
            const EGLint eglError = s_egl.eglGetError ? s_egl.eglGetError() : EGL_SUCCESS;
            GFXSTREAM_ERROR(
                "Failed to bind restored GL context after snapshot load: eglMakeCurrent failed "
                "(loaded ctx=%u, draw=%u, read=%u; resolved ctx=%u, draw=%u, read=%u; "
                "eglError=0x%x); %s. Verify host EGL state and restored handles.",
                static_cast<unsigned>(loadedCtx), static_cast<unsigned>(loadedDraw),
                static_cast<unsigned>(loadedRead), static_cast<unsigned>(ctx),
                static_cast<unsigned>(draw), static_cast<unsigned>(read), eglError, action);
        }
        if (ctx == 0) {
            clearPendingLoadBind();
        } else {
            m_needsContextBindFromLoad = true;
        }
    }
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream