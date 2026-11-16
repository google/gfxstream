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
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <unistd.h>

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

    std::optional<DescriptorType> descriptorOpt = std::make_optional(udmabuf);
    return descriptorOpt;
}

}  // namespace base
}  // namespace gfxstream
