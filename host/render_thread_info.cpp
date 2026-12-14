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

#include "render_thread_info.h"

#include "gfxstream/synchronization/Lock.h"
#include "frame_buffer.h"
#include "render_thread.h"
#include "vulkan/vk_decoder_global_state.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gfxstream {
namespace host {

using gfxstream::base::AutoLock;
using gfxstream::Stream;
using gfxstream::base::Lock;

static thread_local RenderThreadInfo* s_threadInfoPtr;

struct RenderThreadRegistry {
    Lock lock;
    std::unordered_set<RenderThreadInfo*> threadInfos;
};

static RenderThreadRegistry sRegistry;

RenderThreadInfo::RenderThreadInfo() {
    s_threadInfoPtr = this;
    AutoLock lock(sRegistry.lock);
    sRegistry.threadInfos.insert(this);
}

RenderThreadInfo::~RenderThreadInfo() {
    s_threadInfoPtr = nullptr;
    AutoLock lock(sRegistry.lock);
    sRegistry.threadInfos.erase(this);
}

RenderThreadInfo* RenderThreadInfo::get() {
    return s_threadInfoPtr;
}

// Loop over all active render thread infos. Takes the global render thread info lock.
void RenderThreadInfo::forAllRenderThreadInfos(std::function<void(RenderThreadInfo*)> f) {
    AutoLock lock(sRegistry.lock);
    for (auto info: sRegistry.threadInfos) {
        f(info);
    }
}

#if GFXSTREAM_ENABLE_HOST_GLES
void RenderThreadInfo::initGl(gl::EmulationGl* emulationGl) {
    m_glInfo.emplace(emulationGl);
    m_glInfo->m_puid = m_puid;
}
#endif

void RenderThreadInfo::setPuid(uint64_t puid) {
    AutoLock lock(sRegistry.lock);
    m_puid = puid;
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_glInfo) {
        m_glInfo->m_puid = puid;
    }
#endif
    if (m_vkInfo) {
        m_vkInfo->ctx_id = puid;
    }
}

namespace {

struct PendingMetadataUpdate {
    uint32_t contextId = 0;
    std::shared_ptr<const ProcessResources> attached;
    std::string processName;
};

uint32_t puidToContextId(uint64_t puid) {
    return (puid != 0 && puid != RenderThread::INVALID_CONTEXT_ID)
               ? static_cast<uint32_t>(puid)
               : 0;
}

void propagateProcessNameMetadata(const PendingMetadataUpdate& update) {
    if (auto* vkState = vk::VkDecoderGlobalState::tryGet()) {
        vkState->updateGuestProcessMetadata(update.contextId, update.attached, update.processName,
                                            /*guestPid=*/0);
    } else {
        update.attached->setProcessName(update.processName);
    }
}

}  // namespace

void RenderThreadInfo::setProcessResources(
    std::shared_ptr<const ProcessResources> processResources) {
    std::shared_ptr<const ProcessResources> dropped;
    std::shared_ptr<const ProcessResources> droppedVk;
    std::optional<PendingMetadataUpdate> pendingMetadata;
    {
        AutoLock lock(sRegistry.lock);
        dropped = std::move(m_processResources);
        m_processResources = std::move(processResources);
        if (m_vkInfo) {
            droppedVk = std::move(m_vkInfo->m_processResources);
            m_vkInfo->m_processResources = m_processResources;
        }
        if (m_processResources && m_processName && !m_processName->empty()) {
            pendingMetadata = PendingMetadataUpdate{
                puidToContextId(m_puid), m_processResources, *m_processName};
        }
    }
    if (pendingMetadata) {
        propagateProcessNameMetadata(*pendingMetadata);
    }
}

void RenderThreadInfo::refreshProcessResourcesAfterLoad(
    const std::unordered_set<const ProcessResources*>& staleResources,
    const std::unordered_map<uint64_t, std::shared_ptr<const ProcessResources>>&
        restoredResources) {
    if (staleResources.empty() && restoredResources.empty()) {
        return;
    }
    std::vector<std::shared_ptr<const ProcessResources>> dropped;
    std::vector<PendingMetadataUpdate> pendingMetadata;
    {
        AutoLock lock(sRegistry.lock);
        for (RenderThreadInfo* info : sRegistry.threadInfos) {
            const bool isStale = info->m_processResources &&
                                 staleResources.count(info->m_processResources.get()) > 0;
            if (!isStale && info->m_processResources != nullptr) {
                continue;
            }
            std::shared_ptr<const ProcessResources> next;
            if (info->m_puid != 0 && info->m_puid != RenderThread::INVALID_CONTEXT_ID) {
                auto it = restoredResources.find(info->m_puid);
                if (it != restoredResources.end()) {
                    next = it->second;
                }
            }
            if (!isStale && !next) {
                continue;
            }
            if (info->m_processResources) {
                dropped.push_back(std::move(info->m_processResources));
            }
            info->m_processResources = next;
            if (info->m_vkInfo) {
                if (info->m_vkInfo->m_processResources) {
                    dropped.push_back(std::move(info->m_vkInfo->m_processResources));
                }
                info->m_vkInfo->m_processResources = next;
            }
            if (next && info->m_processName && !info->m_processName->empty()) {
                pendingMetadata.push_back(
                    PendingMetadataUpdate{puidToContextId(info->m_puid), next, *info->m_processName});
            }
        }
    }
    for (const auto& update : pendingMetadata) {
        propagateProcessNameMetadata(update);
    }
}

void RenderThreadInfo::onSave(Stream* stream) {
    // TODO(b/309858017): remove if when ready to bump snapshot version
    if (FrameBuffer::getFB()->getFeatures().VulkanSnapshots.enabled()) {
        stream->putBe64(m_puid);
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_glInfo) {
        stream->putBe32(1);
        m_glInfo->onSave(stream);
    } else {
        stream->putBe32(0);
    }
#endif

    if (m_vkInfo) {
        stream->putBe32(1);
        m_vkInfo->onSave(stream);
    } else {
        stream->putBe32(0);
    }
}

bool RenderThreadInfo::onLoad(Stream* stream) {
    FrameBuffer* const fb = FrameBuffer::getFB();
    const bool vulkanSnapshots = fb && fb->getFeatures().VulkanSnapshots.enabled();
    uint64_t restoredPuid = 0;
    bool hasProcessResources = false;
    {
        AutoLock lock(sRegistry.lock);
        restoredPuid = m_puid;
        hasProcessResources = (m_processResources != nullptr);
    }

    // TODO(b/309858017): remove if when ready to bump snapshot version
    if (vulkanSnapshots) {
        restoredPuid = stream->getBe64();
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    const bool loadGlInfo = stream->getBe32() == 1;
    if (loadGlInfo) {
        if (!m_glInfo) {
            m_glInfo.emplace(fb->getEmulationGl());
        }
        if (!m_glInfo->onLoad(stream)) {
            return false;
        }
    }
#endif

    const bool loadVkInfo = stream->getBe32() == 1;
    if (loadVkInfo) {
        if (!m_vkInfo) {
            m_vkInfo.emplace();
        }
        if (!m_vkInfo->onLoad(stream)) {
            return false;
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (loadGlInfo && m_glInfo && m_glInfo->m_puid && (!vulkanSnapshots || !restoredPuid)) {
        restoredPuid = m_glInfo->m_puid;
    }
#endif
    if (!restoredPuid && m_vkInfo && m_vkInfo->ctx_id &&
        m_vkInfo->ctx_id != RenderThread::INVALID_CONTEXT_ID) {
        restoredPuid = m_vkInfo->ctx_id;
    }
    if (!restoredPuid) {
        return true;
    }

    setPuid(restoredPuid);
    if (fb && !hasProcessResources) {
        setProcessResources(fb->getProcessResources(restoredPuid));
    }

    return true;
}

void RenderThreadInfo::postLoadRefreshCurrentContextSurfacePtrs() {
#if GFXSTREAM_ENABLE_HOST_GLES
    if (m_glInfo) {
        m_glInfo->postLoadRefreshCurrentContextSurfacePtrs();
    }
#endif
}

}  // namespace host
}  // namespace gfxstream
