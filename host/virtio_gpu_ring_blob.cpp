// Copyright (C) 2024 The Android Open Source Project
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

#include "virtio_gpu_ring_blob.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "gfxstream/common/logging.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"

namespace gfxstream {
namespace host {

using gfxstream::base::SharedMemory;

RingBlob::RingBlob(uint32_t id,
                   uint64_t size,
                   uint64_t alignment,
                   std::variant<std::unique_ptr<AlignedMemory>, std::unique_ptr<SharedMemory>> memory) :
    mId(id), mSize(size), mAlignment(alignment), mMemory(std::move(memory)) {}

bool RingBlob::isExportable() const {
    return std::holds_alternative<std::unique_ptr<SharedMemory>>(mMemory);
}

gfxstream::base::SharedMemory::handle_type RingBlob::releaseHandle() {
    if (!isExportable()) {
        return SharedMemory::invalidHandle();
    }
    return std::get<std::unique_ptr<SharedMemory>>(mMemory)->releaseHandle();
}

void* RingBlob::map() {
    if (std::holds_alternative<std::unique_ptr<AlignedMemory>>(mMemory)) {
        return std::get<std::unique_ptr<AlignedMemory>>(mMemory)->addr;
    } else {
        return std::get<std::unique_ptr<SharedMemory>>(mMemory)->get();
    }
}

/*static*/
std::unique_ptr<RingBlob> RingBlob::CreateWithShmem(uint32_t id, uint64_t size) {
    static std::atomic<uint32_t> sUniqueRingBlobId{0};
#if defined(_WIN32)
    const uint32_t pid = static_cast<uint32_t>(_getpid());
#else
    const uint32_t pid = static_cast<uint32_t>(getpid());
#endif
    const uint32_t seq = sUniqueRingBlobId.fetch_add(1, std::memory_order_relaxed);
    // Keep the name within macOS XNU's PSHMNAMLEN (31 bytes including the
    // leading '/' prepended by SharedMemory_posix). Hex-formatting 32-bit
    // pid/id/seq ("rb-ffffffff-ffffffff-ffffffff") is at most 29 bytes
    // (30 bytes with leading '/').
    char nameBuf[32] = {};
    std::snprintf(nameBuf, sizeof(nameBuf), "rb-%x-%x-%x", pid, id, seq);
    const std::string name(nameBuf);

    auto shmem = std::make_unique<SharedMemory>(name, size);
    int ret = shmem->create(0600);
    if (ret) {
        GFXSTREAM_ERROR("Failed to allocate ring blob shared memory '%s': err=%d.", name.c_str(),
                        ret);
        return nullptr;
    }

    return std::unique_ptr<RingBlob>(new RingBlob(id, size, 1, std::move(shmem)));
}

/*static*/
std::unique_ptr<RingBlob> RingBlob::CreateWithHostMemory(uint32_t id, uint64_t size, uint64_t alignment) {
    auto memory = std::make_unique<AlignedMemory>(alignment, size);
    if (memory->addr == nullptr) {
        GFXSTREAM_ERROR("Failed to allocate ring blob host memory.");
        return nullptr;
    }

    return std::unique_ptr<RingBlob>(new RingBlob(id, size, alignment, std::move(memory)));
}

#ifdef GFXSTREAM_BUILD_WITH_SNAPSHOT_FRONTEND_SUPPORT

using gfxstream::host::snapshot::VirtioGpuRingBlobSnapshot;

std::optional<VirtioGpuRingBlobSnapshot> RingBlob::Snapshot() {
    VirtioGpuRingBlobSnapshot snapshot;

    snapshot.set_id(mId);
    snapshot.set_size(mSize);
    snapshot.set_alignment(mAlignment);
    if (std::holds_alternative<std::unique_ptr<SharedMemory>>(mMemory)) {
        snapshot.set_type(VirtioGpuRingBlobSnapshot::TYPE_SHARED_MEMORY);
    } else {
        snapshot.set_type(VirtioGpuRingBlobSnapshot::TYPE_HOST_MEMORY);
    }

    void* mapped = map();
    if (!mapped) {
        GFXSTREAM_ERROR("Failed to map ring blob memory for snapshot.");
        return std::nullopt;
    }
    snapshot.set_memory(mapped, mSize);

    return snapshot;
}

/*static*/ std::optional<std::unique_ptr<RingBlob>> RingBlob::Restore(
        const VirtioGpuRingBlobSnapshot& snapshot) {

    std::unique_ptr<RingBlob> resource;
    if (snapshot.type() == VirtioGpuRingBlobSnapshot::TYPE_SHARED_MEMORY) {
        resource = RingBlob::CreateWithShmem(snapshot.id(), snapshot.size());
    } else {
        resource = RingBlob::CreateWithHostMemory(snapshot.id(), snapshot.size(), snapshot.alignment());
    }
    if (!resource) {
        return std::nullopt;
    }

    void* mapped = resource->map();
    if (!mapped) {
        GFXSTREAM_ERROR("Failed to map ring blob memory for restore.");
        return std::nullopt;
    }

    std::memcpy(mapped, snapshot.memory().c_str(), snapshot.memory().size());

    return resource;
}

#endif

}  // namespace host
}  // namespace gfxstream
