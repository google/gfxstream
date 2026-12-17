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

#include "gfxstream/threads/Thread.h"

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>

namespace gfxstream {
namespace base {
namespace {

// A thread that records which signals it blocks.
class SignalMaskThread : public Thread {
   public:
    SignalMaskThread() : Thread(ThreadFlags::MaskSignals) {}

    intptr_t main() override { return pthread_sigmask(SIG_SETMASK, nullptr, &mMask); }

    sigset_t mMask;
};

// A fault on a thread that blocks the fault's signal ends the process without
// running the signal handler, so a crash reporter would never see it.
TEST(Thread, MaskSignalsLeavesFaultSignalsOpen) {
    // The creating thread may block them; MaskSignals must open them anyway.
    sigset_t faults;
    sigset_t old;
    sigemptyset(&faults);
    sigaddset(&faults, SIGSEGV);
    sigaddset(&faults, SIGFPE);
    sigaddset(&faults, SIGILL);
    ASSERT_EQ(0, pthread_sigmask(SIG_BLOCK, &faults, &old));
    SignalMaskThread thread;
    intptr_t status = -1;
    const bool started = thread.start();
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    ASSERT_TRUE(started);
    ASSERT_TRUE(thread.wait(&status));
    ASSERT_EQ(0, status);

    EXPECT_EQ(0, sigismember(&thread.mMask, SIGSEGV));
    EXPECT_EQ(0, sigismember(&thread.mMask, SIGFPE));
    EXPECT_EQ(0, sigismember(&thread.mMask, SIGILL));

    // Every other signal is still blocked.
    EXPECT_EQ(1, sigismember(&thread.mMask, SIGBUS));
    EXPECT_EQ(1, sigismember(&thread.mMask, SIGINT));
    EXPECT_EQ(1, sigismember(&thread.mMask, SIGTERM));
    EXPECT_EQ(1, sigismember(&thread.mMask, SIGALRM));
}

}  // namespace
}  // namespace base
}  // namespace gfxstream

#endif  // !_WIN32
