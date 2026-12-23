// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <gtest/gtest.h>

#include <windows.h>

#include "gfxstream/threads/Thread.h"

namespace gfxstream {
namespace base {
namespace {

struct StackInfo {
    size_t reserved = 0;
    size_t committed = 0;
    bool hasGuardPage = false;
};

// Looks at all memory regions of the calling thread's stack.
StackInfo getCurrentStackInfo() {
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);

    StackInfo stack;
    stack.reserved = high - low;
    MEMORY_BASIC_INFORMATION region = {};
    for (ULONG_PTR address = low; address < high; address += region.RegionSize) {
        if (!VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region))) {
            ADD_FAILURE() << "VirtualQuery failed: " << GetLastError();
            break;
        }
        if (region.State == MEM_COMMIT) {
            stack.committed += region.RegionSize;
        }
        if (region.Protect & PAGE_GUARD) {
            stack.hasGuardPage = true;
        }
    }
    return stack;
}

class StackInfoThread : public Thread {
   public:
    explicit StackInfoThread(int stackSize) : Thread(ThreadFlags::MaskSignals, stackSize) {}

    intptr_t main() override {
        mStackInfo = getCurrentStackInfo();
        return 0;
    }

    const StackInfo& getStackInfo() const { return mStackInfo; }

   private:
    StackInfo mStackInfo;
};

TEST(ThreadWin32Test, StackSizeIsReservedButNotCommitted) {
    constexpr size_t kKiB = 1024;
    constexpr size_t kMiB = 1024 * kKiB;

    struct TestCase {
        const char* name;
        size_t stackSize;
    };
    const TestCase testCases[] = {
        {"SyncThread", 512 * kKiB},
        {"RenderThread", 2 * kMiB},
        {"Larger than any current user", 4 * kMiB},
    };
    for (const TestCase& testCase : testCases) {
        SCOPED_TRACE(testCase.name);

        StackInfoThread thread(static_cast<int>(testCase.stackSize));
        ASSERT_TRUE(thread.start());
        ASSERT_TRUE(thread.wait());

        const StackInfo& stack = thread.getStackInfo();
        EXPECT_EQ(stack.reserved, testCase.stackSize);
        EXPECT_LE(stack.committed, testCase.stackSize / 2);
        EXPECT_TRUE(stack.hasGuardPage);
    }
}

}  // namespace
}  // namespace base
}  // namespace gfxstream
