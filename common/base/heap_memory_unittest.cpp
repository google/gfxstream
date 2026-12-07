// Copyright 2026 The Android Open Source Project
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

#include <gtest/gtest.h>

#include "gfxstream/memory/heap_memory.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gfxstream {
namespace base {
namespace {

constexpr uint8_t kStaleByte = 0xA5;
constexpr int kRounds = 3;

struct BlockParams {
    size_t alignment;
    size_t size;
};

// Below the page size, the 4K and 16K guest page sizes, a size that is not a multiple of the
// alignment, and a block large enough for an allocator to map it on its own.
constexpr BlockParams kBlocks[] = {
    {16, 64}, {4096, 100}, {4096, 4096}, {4096, 65536}, {16384, 16384}, {4096, 4 * 1024 * 1024},
};

bool isZeroFilled(const void* addr, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(addr);
    return std::all_of(bytes, bytes + size, [](uint8_t byte) { return byte == 0; });
}

TEST(HeapMemoryTest, NewBlockIsZeroFilled) {
    for (const BlockParams& block : kBlocks) {
        // HeapMemory rounds the size up to a multiple of the alignment.
        const size_t allocatedSize = (block.size + block.alignment - 1) & ~(block.alignment - 1);
        // An allocator hands a freed block out again without clearing it, so every round leaves
        // a block of this size with stale bytes behind for the next one.
        for (int round = 0; round < kRounds; round++) {
            SCOPED_TRACE(testing::Message() << "alignment " << block.alignment << ", size "
                                            << block.size << ", round " << round);
            HeapMemory memory(block.alignment, block.size);
            ASSERT_NE(memory.getAddr(), nullptr);
            EXPECT_TRUE(isZeroFilled(memory.getAddr(), allocatedSize));
            std::memset(memory.getAddr(), kStaleByte, allocatedSize);
        }
    }
}

}  // namespace
}  // namespace base
}  // namespace gfxstream
