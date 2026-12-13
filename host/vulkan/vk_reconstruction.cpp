// Copyright (C) 2019 The Android Open Source Project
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

#include "vk_reconstruction.h"

#include <string.h>

#include <unordered_map>

#include "render_thread_info_vk.h"
#include "vk_decoder.h"
#include "vk_decoder_global_state.h"
#include "vulkan_boxed_handles.h"
#include "gfxstream/containers/EntityManager.h"

#define DEBUG_RECONSTRUCTION 0

#if DEBUG_RECONSTRUCTION

#define DEBUG_RECON(fmt, ...) GFXSTREAM_INFO(fmt, ##__VA_ARGS__);

#else

#define DEBUG_RECON(fmt, ...)

#endif

namespace gfxstream {
namespace host {
namespace vk {
namespace {

#if DEBUG_RECONSTRUCTION
uint32_t GetOpcode(const VkSnapshotApiCallInfo& info) {
    if (info.packet.size() <= 4) return -1;

    return *(reinterpret_cast<const uint32_t*>(info.packet.data()));
}
#endif

// Wire format of OP_vkBindImageMemory (see VkEncoder::vkBindImageMemory / VkDecoder::decode):
//   [opcode: u32][packetLen: u32][optional seqno: u32]
//   [device: u64][image: u64][memory: u64][memoryOffset: u64]
// Minimum packet size is 40 bytes without seqno or 44 bytes with seqno (when
// VulkanQueueSubmitWithCommands is enabled); VkDecoder::decode advances by
// packetLen and permits trailing bytes.
constexpr size_t kBindImageMemoryPayloadBytes = 4 * sizeof(uint64_t);
constexpr size_t kBindImageMemoryHeaderBytesNoSeqno = 2 * sizeof(uint32_t);
constexpr size_t kBindImageMemoryHeaderBytesWithSeqno = 3 * sizeof(uint32_t);
constexpr size_t kBindImageMemoryPacketSizeNoSeqno =
    kBindImageMemoryHeaderBytesNoSeqno + kBindImageMemoryPayloadBytes;

bool extractBindImageMemoryBoxedImage(const uint8_t* packet, size_t packetLenBytes,
                                      DependencyGraph& graph, uint64_t* outBoxedImage) {
    if (packetLenBytes < kBindImageMemoryPacketSizeNoSeqno) {
        return false;
    }
    uint32_t opcode = 0;
    uint32_t declaredPacketLen = 0;
    memcpy(&opcode, packet, sizeof(uint32_t));
    memcpy(&declaredPacketLen, packet + sizeof(uint32_t), sizeof(uint32_t));
    if (opcode != OP_vkBindImageMemory || declaredPacketLen != packetLenBytes) {
        return false;
    }

    auto isLiveImageNode = [&graph](uint64_t handle) {
        return handle != 0 && graph.getNodeIdType(handle) == Tag_VkImage &&
               graph.getDepNode(handle) != nullptr;
    };

    if (const VkDecoderGlobalState* globalState = VkDecoderGlobalState::tryGet()) {
        const size_t headerBytes =
            globalState->getFeatures().VulkanQueueSubmitWithCommands.enabled()
                ? kBindImageMemoryHeaderBytesWithSeqno
                : kBindImageMemoryHeaderBytesNoSeqno;
        if (packetLenBytes < headerBytes + kBindImageMemoryPayloadBytes) {
            return false;
        }
        uint64_t candidateImage = 0;
        memcpy(&candidateImage, packet + headerBytes + sizeof(uint64_t), sizeof(uint64_t));
        if (!isLiveImageNode(candidateImage)) {
            return false;
        }
        *outBoxedImage = candidateImage;
        return true;
    }

    // Standalone unit-test fallback when VkDecoderGlobalState is not initialized:
    // validate handle tags across the payload at the candidate header offset.
    auto tryReadAtHeaderOffset = [&](size_t headerBytes) {
        if (packetLenBytes < headerBytes + kBindImageMemoryPayloadBytes) {
            return false;
        }
        uint64_t candidateDevice = 0;
        uint64_t candidateImage = 0;
        uint64_t candidateMemory = 0;
        memcpy(&candidateDevice, packet + headerBytes, sizeof(uint64_t));
        memcpy(&candidateImage, packet + headerBytes + sizeof(uint64_t), sizeof(uint64_t));
        memcpy(&candidateMemory, packet + headerBytes + 2 * sizeof(uint64_t), sizeof(uint64_t));
        if (graph.getNodeIdType(candidateDevice) != Tag_VkDevice ||
            graph.getNodeIdType(candidateMemory) != Tag_VkDeviceMemory ||
            !isLiveImageNode(candidateImage)) {
            return false;
        }
        *outBoxedImage = candidateImage;
        return true;
    };

    return tryReadAtHeaderOffset(kBindImageMemoryHeaderBytesWithSeqno) ||
           tryReadAtHeaderOffset(kBindImageMemoryHeaderBytesNoSeqno);
}

}  // namespace

VkReconstruction::VkReconstruction() = default;

void VkReconstruction::clear() {
    mGraph.clear();
    mApiCallManager.clear();
    mNonSnapshottableProcesses.clear();
    mNonSnapshottableContexts.clear();
    mAuthoritativeBindImageHandle = 0;
}

void VkReconstruction::pruneExpiredNonSnapshottableProcesses() {
    for (auto it = mNonSnapshottableProcesses.begin(); it != mNonSnapshottableProcesses.end();) {
        if (it->expired()) {
            it = mNonSnapshottableProcesses.erase(it);
        } else {
            ++it;
        }
    }
}

void VkReconstruction::purgeNonSnapshottableContext(
    uint32_t contextId, const std::shared_ptr<const ProcessResources>& processResources,
    const uint64_t* boxedHandles, size_t count) {
    pruneExpiredNonSnapshottableProcesses();
    if (processResources) {
        mNonSnapshottableProcesses.insert(processResources);
    } else if (contextId != 0) {
        mNonSnapshottableContexts.insert(contextId);
    }
    if (boxedHandles && count > 0) {
        removeHandles(boxedHandles, static_cast<uint32_t>(count), /*recursive=*/true);
    }
}

void VkReconstruction::clearNonSnapshottableContext(uint32_t contextId) {
    pruneExpiredNonSnapshottableProcesses();
    if (contextId != 0) {
        mNonSnapshottableContexts.erase(contextId);
    }
}

bool VkReconstruction::isCurrentContextNonSnapshottable() const {
    if (mNonSnapshottableProcesses.empty() && mNonSnapshottableContexts.empty()) {
        return false;
    }
    const auto* threadInfo = RenderThreadInfoVk::get();
    if (!threadInfo) {
        return false;
    }
    if (threadInfo->m_processResources &&
        mNonSnapshottableProcesses.count(threadInfo->m_processResources) > 0) {
        return true;
    }
    return threadInfo->ctx_id != 0 && mNonSnapshottableContexts.count(threadInfo->ctx_id) > 0;
}

void VkReconstruction::saveReplayBuffers(gfxstream::Stream* stream) {
    DEBUG_RECON("start")

#if DEBUG_RECONSTRUCTION
    dump();
#endif

    std::vector<uint64_t> uniqApiRefsByTopoOrder;

    mGraph.getIdsByTimestamp(uniqApiRefsByTopoOrder);

    size_t totalApiTraceSize = 0;

    for (auto apiHandle : uniqApiRefsByTopoOrder) {
        const VkSnapshotApiCallInfo* info = mApiCallManager.get(apiHandle);
        totalApiTraceSize += info->packet.size();
    }

    DEBUG_RECON("total api trace size: %zu", totalApiTraceSize);

    std::vector<uint64_t> createdHandleBuffer;

    for (auto apiHandle : uniqApiRefsByTopoOrder) {
        auto item = mApiCallManager.get(apiHandle);
        for (auto createdHandle : item->createdHandles) {
            DEBUG_RECON("save handle: 0x%lx", createdHandle);
            createdHandleBuffer.push_back(createdHandle);
        }
    }

    std::vector<uint8_t> apiTraceBuffer;
    apiTraceBuffer.resize(totalApiTraceSize);

    uint8_t* apiTracePtr = apiTraceBuffer.data();

    for (auto apiHandle : uniqApiRefsByTopoOrder) {
        auto item = mApiCallManager.get(apiHandle);
        // 4 bytes for opcode, and 4 bytes for saveBufferRaw's size field
        DEBUG_RECON("saving api handle 0x%lx op code %d name %s", apiHandle, GetOpcode(*item),
                api_opcode_to_string(GetOpcode(*item)));
        memcpy(apiTracePtr, item->packet.data(), item->packet.size());
        apiTracePtr += item->packet.size();
    }

    DEBUG_RECON("created handle buffer size: %zu trace: %zu", createdHandleBuffer.size(),
                apiTraceBuffer.size());

    gfxstream::host::saveBuffer(stream, createdHandleBuffer);
    gfxstream::host::saveBuffer(stream, apiTraceBuffer);
}

/*static*/
void VkReconstruction::loadReplayBuffers(gfxstream::Stream* stream,
                                         std::vector<uint64_t>* outHandleBuffer,
                                         std::vector<uint8_t>* outDecoderBuffer) {
    DEBUG_RECON("starting to unpack decoder replay buffer");

    gfxstream::host::loadBuffer(stream, outHandleBuffer);
    gfxstream::host::loadBuffer(stream, outDecoderBuffer);

    DEBUG_RECON("finished unpacking decoder replay buffer");
}

VkSnapshotApiCallHandle VkReconstruction::createApiCallInfo() {
    VkSnapshotApiCallHandle handle = mApiCallManager.add(VkSnapshotApiCallInfo(), 1);

    auto* info = mApiCallManager.get(handle);
    info->handle = handle;

    return handle;
}

void VkReconstruction::removeHandleFromApiInfo(VkSnapshotApiCallHandle h, uint64_t toRemove) {}

void VkReconstruction::destroyApiCallInfoIfUnused(VkSnapshotApiCallHandle handle) {
    mAuthoritativeBindImageHandle = 0;
    VkSnapshotApiCallInfo* info = mApiCallManager.get(handle);
    if (!info) return;

    if (info->packet.empty() || !mGraph.getApiNode(handle)) {
        mApiCallManager.remove(handle);
        mGraph.removeApiNode(handle);
        return;
    }

    if (!info->extraCreatedHandles.empty()) {
        info->createdHandles.insert(info->createdHandles.end(),
                                    info->extraCreatedHandles.begin(),
                                    info->extraCreatedHandles.end());
        info->extraCreatedHandles.clear();
    }
}

bool VkReconstruction::hasApiCall(VkSnapshotApiCallHandle apiCallHandle) const {
    return mApiCallManager.get_const(apiCallHandle) != nullptr;
}

void VkReconstruction::removeUnusedApiCalls(const std::vector<uint64_t>& unusedApiHandles) {
    for (uint64_t apiHandle : unusedApiHandles) {
        mApiCallManager.remove(apiHandle);
    }
}

void VkReconstruction::setApiTrace(VkSnapshotApiCallHandle apiCallHandle, const uint8_t* packet,
                                   size_t packetLenBytes) {
    mAuthoritativeBindImageHandle = 0;
    if (isCurrentContextNonSnapshottable()) return;
    VkSnapshotApiCallInfo* info = mApiCallManager.get(apiCallHandle);
    if (info && packet && packetLenBytes > 0) {
        info->packet.assign(packet, packet + packetLenBytes);
        uint64_t boxedImage = 0;
        if (info->createdHandles.size() == 1 &&
            mGraph.getNodeIdType(info->createdHandles[0]) == Tag_VkBindMemory &&
            extractBindImageMemoryBoxedImage(packet, packetLenBytes, mGraph, &boxedImage)) {
            addHandleDependency(info->createdHandles.data(), info->createdHandles.size(),
                                boxedImage);
            mAuthoritativeBindImageHandle = info->createdHandles[0];
        }
    }
}

void VkReconstruction::dump() { DEBUG_RECON("%s: dep graph dump", __func__); }

void VkReconstruction::addHandles(const uint64_t* toAdd, uint32_t count) {
    if (!toAdd || isCurrentContextNonSnapshottable()) return;
    mGraph.addNodes(toAdd, count);
}

void VkReconstruction::removeHandles(const uint64_t* toRemove, uint32_t count, bool recursive) {
    if (!toRemove) return;

    std::vector<uint64_t>& unusedApiHandles = mUnusedApiHandlesScratch;
    unusedApiHandles.clear();
    mGraph.removeNodesAndDescendants(toRemove, count, &unusedApiHandles);
    removeUnusedApiCalls(unusedApiHandles);
}

void VkReconstruction::forEachHandleAddApi(const uint64_t* toProcess, uint32_t count,
                                           uint64_t apiHandle, HandleState state) {
    if (!toProcess || isCurrentContextNonSnapshottable()) return;

    if (state == VkReconstruction::CREATED) {
        std::vector<uint64_t>& unusedApiHandles = mUnusedApiHandlesScratch;
        unusedApiHandles.clear();
        mGraph.associateWithApiCall(toProcess, count, apiHandle, &unusedApiHandles);
        removeUnusedApiCalls(unusedApiHandles);
    }
}

void VkReconstruction::removeDescendantsOfHandle(const uint64_t handle) {
    std::vector<uint64_t>& unusedApiHandles = mUnusedApiHandlesScratch;
    unusedApiHandles.clear();
    mGraph.removeDescendantsOfHandle(handle, &unusedApiHandles);
    removeUnusedApiCalls(unusedApiHandles);
}

void VkReconstruction::removeGrandChildren(const uint64_t handle) {
    std::vector<uint64_t>& unusedApiHandles = mUnusedApiHandlesScratch;
    unusedApiHandles.clear();
    mGraph.removeGrandChildren(handle, &unusedApiHandles);
    removeUnusedApiCalls(unusedApiHandles);
}

void VkReconstruction::addApiCallDependencyOnVkObject(VkSnapshotApiCallHandle handle,
                                                      VkObjectHandle object) {
    if (isCurrentContextNonSnapshottable()) return;
    VkSnapshotApiCallInfo* info = mApiCallManager.get(handle);
    if (!info) return;

    info->depends.push_back(object);
}

void VkReconstruction::addHandleDependenciesForApiCallDependencies(VkSnapshotApiCallHandle apiCallHandle,
                                                                   VkObjectHandle child) {
    if (isCurrentContextNonSnapshottable()) return;
    VkSnapshotApiCallInfo* apiCallInfo = mApiCallManager.get(apiCallHandle);
    if (!apiCallInfo) return;

    for (const VkObjectHandle parent : apiCallInfo->depends) {
        addHandleDependency(&child, 1, parent);
    }
}

void VkReconstruction::addHandleDependency(const uint64_t* handles, uint32_t count,
                                           uint64_t parentHandle, HandleState childState,
                                           HandleState parentState) {
    if (!handles || isCurrentContextNonSnapshottable()) return;

    if (!parentHandle) return;

    if (mAuthoritativeBindImageHandle != 0 && count == 1 &&
        handles[0] == mAuthoritativeBindImageHandle &&
        mGraph.getNodeIdType(parentHandle) == Tag_VkImage) {
        mAuthoritativeBindImageHandle = 0;
        return;
    }

    mGraph.addNodeIdDependencies(handles, count, parentHandle);
}

void VkReconstruction::addHandleDependency(const uint64_t* handles, uint32_t count,
                                           uint32_t imageInfoCount,
                                           const VkDescriptorImageInfo* pImageInfos) {
    if (!handles || !pImageInfos) return;

    for (uint32_t i = 0; i < imageInfoCount; ++i) {
        if (pImageInfos[i].imageView) {
            addHandleDependency(
                handles, count,
                (uint64_t)(uintptr_t)unboxed_to_boxed_non_dispatchable_VkImageView(
                    pImageInfos[i].imageView)
                    .value());
        }
        if (pImageInfos[i].sampler) {
            addHandleDependency(
                handles, count,
                (uint64_t)(uintptr_t)unboxed_to_boxed_non_dispatchable_VkSampler(
                    pImageInfos[i].sampler)
                    .value());
        }
    }
}

void VkReconstruction::addHandleDependency(const uint64_t* handles, uint32_t count,
                                           uint32_t bufferInfoCount,
                                           const VkDescriptorBufferInfo* pBufferInfos) {
    if (!handles || !pBufferInfos) return;

    for (uint32_t i = 0; i < bufferInfoCount; ++i) {
        if (pBufferInfos[i].buffer) {
            addHandleDependency(
                handles, count,
                (uint64_t)(uintptr_t)unboxed_to_boxed_non_dispatchable_VkBuffer(
                    pBufferInfos[i].buffer)
                    .value());
        }
    }
}

void VkReconstruction::addHandleDependency(const uint64_t* handles, uint32_t count,
                                           uint32_t bufferViewCount,
                                           const VkBufferView* pBufferViews) {
    if (!handles || !pBufferViews) return;

    for (uint32_t i = 0; i < bufferViewCount; ++i) {
        if (pBufferViews[i]) {
            addHandleDependency(
                handles, count,
                (uint64_t)(uintptr_t)unboxed_to_boxed_non_dispatchable_VkBufferView(
                    pBufferViews[i])
                    .value());
        }
    }
}

void VkReconstruction::setCreatedHandlesForApi(uint64_t apiHandle, const uint64_t* created,
                                               uint32_t count) {
    if (!created || isCurrentContextNonSnapshottable()) return;

    std::vector<uint64_t>& unusedApiHandles = mUnusedApiHandlesScratch;
    unusedApiHandles.clear();
    mGraph.setCreatedNodeIdsForApi(apiHandle, created, count, &unusedApiHandles);
    removeUnusedApiCalls(unusedApiHandles);
    auto item = mApiCallManager.get(apiHandle);

    if (!item) return;

    item->createdHandles.insert(item->createdHandles.end(), created, created + count);
}


void VkReconstruction::addOrderedBoxedHandlesCreatedByCall(VkSnapshotApiCallHandle handle,
                                            const VkObjectHandle* boxedHandles,
                                            uint32_t boxedHandlesCount) {
    if (isCurrentContextNonSnapshottable()) return;
    VkSnapshotApiCallInfo* info = mApiCallManager.get(handle);
    if (!info) return;

    info->extraCreatedHandles.insert(info->extraCreatedHandles.end(),
                                     boxedHandles,
                                     boxedHandles + boxedHandlesCount);
}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
