/*
* Copyright (C) 2011 The Android Open Source Project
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
#ifndef _LIB_OPENGL_RENDER_THREAD_INFO_H
#define _LIB_OPENGL_RENDER_THREAD_INFO_H

#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "render-utils/stream.h"

#if GFXSTREAM_ENABLE_HOST_GLES
#include "renderControl_dec/renderControl_dec.h"
#include "host/gl/render_thread_info_gl.h"
#endif

#include "render_thread_info_vk.h"

namespace gfxstream {
namespace host {
class GlobalState;
class ProcessResources;

// A class used to model the state of each RenderThread related
struct RenderThreadInfo {
    // Create new instance. Only call this once per thread.
    // Future callls to get() will return this instance until
    // it is destroyed.
    RenderThreadInfo();

    // Destructor.
    ~RenderThreadInfo();

    // Return the current thread's instance, if any, or NULL.
    static RenderThreadInfo* get();

    // Loop over all active render thread infos
    static void forAllRenderThreadInfos(std::function<void(RenderThreadInfo*)>);

    // Refresh attached ProcessResources for threads that ran onLoad() before
    // FrameBuffer::onLoad() cleared and repopulated its process map. Entries in
    // |staleResources| are replaced with the restored object for the thread's
    // puid (or cleared to nullptr if absent); threads with null resources and a
    // matching restored puid are attached; unrelated pre-attached resources are
    // preserved.
    static void refreshProcessResourcesAfterLoad(
        const std::unordered_set<const ProcessResources*>& staleResources,
        const std::unordered_map<uint64_t, std::shared_ptr<const ProcessResources>>&
            restoredResources);

#if GFXSTREAM_ENABLE_HOST_GLES
    void initGl(gl::EmulationGl* emulationGl);
#endif

    void setPuid(uint64_t puid);
    uint64_t getPuid() const { return m_puid; };
    void setProcessResources(std::shared_ptr<const ProcessResources> processResources);
    std::shared_ptr<const ProcessResources> getProcessResources() const {
        return m_processResources;
    }

    // The unique id of owner guest process of this render thread
    uint64_t m_puid = 0;
    std::shared_ptr<const ProcessResources> m_processResources;
    std::optional<std::string> m_processName;

#if GFXSTREAM_ENABLE_HOST_GLES
    renderControl_decoder_context_t m_rcDec;
    std::optional<gl::RenderThreadInfoGl> m_glInfo;
#endif

    std::optional<vk::RenderThreadInfoVk> m_vkInfo;

    // Whether this thread was used to perform composition.
    bool m_isCompositionThread = false;

    // Functions to save / load a snapshot
    // They must be called after Framebuffer snapshot
    void onSave(gfxstream::Stream* stream);
    bool onLoad(gfxstream::Stream* stream);

    // Sometimes we can load render thread info before
    // FrameBuffer repopulates the contexts.
    void postLoadRefreshCurrentContextSurfacePtrs();
};

}  // namespace host
}  // namespace gfxstream

#endif
