// Copyright 2025 The Android Open Source Project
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

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

#include "gfxstream/memory/UdmabufCreator.h"

namespace gfxstream {
namespace base {

bool HasUdmabufDevice() {
    int fd = open("/dev/udmabuf", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

UdmabufCreator::UdmabufCreator() {}

UdmabufCreator::~UdmabufCreator() {}

bool UdmabufCreator::init() {
    auto rawDescriptor = open("/dev/udmabuf", O_RDONLY);
    if (rawDescriptor < 0) {
        return false;
    }

    mOsHandleCreator = ManagedDescriptor(rawDescriptor);
    return true;
}

std::optional<DescriptorType> UdmabufCreator::handleFromSharedMemory(SharedMemory& memory) {
    // An udmabuf-created fd and a shared memory fd have separate lifetimes, but alias the same set
    // of kernel pages.
    const struct udmabuf_create create = {
        .memfd = (uint32_t)memory.getFd(),
        .flags = UDMABUF_FLAGS_CLOEXEC,
        .size = (uint64_t)memory.size(),
    };

    DescriptorType udmabuf = ioctl(*mOsHandleCreator.get(), UDMABUF_CREATE, &create);
    if (udmabuf < 0) {
        return std::nullopt;
    }

    // UDMABUF_CREATE faults in zero-initialized memfd pages via the CPU, which
    // can leave dirty zero cache lines in CPU caches on non-IO-coherent hosts.
    // Clean those lines to DRAM before device use so later CPU cache evictions
    // cannot overwrite GPU/DMA writes with stale zero cache lines.
    auto syncDmaBuf = [udmabuf](uint64_t flags) {
        struct dma_buf_sync sync = {
            .flags = flags,
        };
        int ret = 0;
        do {
            ret = ioctl(udmabuf, DMA_BUF_IOCTL_SYNC, &sync);
        } while (ret < 0 && errno == EINTR);
        return ret;
    };
    if (syncDmaBuf(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE) == 0) {
        syncDmaBuf(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    }

    std::optional<DescriptorType> descriptorOpt = std::make_optional(udmabuf);
    return descriptorOpt;
}

}  // namespace base
}  // namespace gfxstream
