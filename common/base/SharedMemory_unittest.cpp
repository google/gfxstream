// Copyright (C) 2016 The Android Open Source Project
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

#include "gfxstream/memory/SharedMemory.h"

#include <gtest/gtest.h>

#include <cstring>
#include <type_traits>
#include <utility>

#if defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#endif

namespace gfxstream {
namespace base {

// TODO: Provide support for TestSystem.
// TEST(SharedMemory, ShareFileBackedVisibileWithinSameProc) {
//     gfxstream::base::TestSystem ts("/home", 64);
//     // Note the unicode character in the filename below!!
//     std::string unique_name = gfxstream::base::PathUtils::join(
//             ts.getTempRoot()->path(), "shāred.mem");
//     const mode_t user_read_only = 0600;
//     std::string message = "Hello World!";
//     base::SharedMemory mWriter("file:///" + unique_name, message.size());
//     base::SharedMemory mReader("file:///" + unique_name, message.size());
// 
//     ASSERT_FALSE(mWriter.isOpen());
//     ASSERT_FALSE(mReader.isOpen());
// 
//     int err = mWriter.create(user_read_only);
//     ASSERT_EQ(0, err);
//     err = mReader.open(SharedMemory::AccessMode::READ_ONLY);
//     ASSERT_EQ(0, err);
// 
//     ASSERT_TRUE(mWriter.isOpen());
//     ASSERT_TRUE(mReader.isOpen());
// 
//     memcpy(*mWriter, message.c_str(), message.size());
//     std::string read(static_cast<const char*>(*mReader));
// 
//     EXPECT_EQ(message, read);
// 
//     mWriter.close();
//     mReader.close();
//     ASSERT_FALSE(mWriter.isOpen());
//     ASSERT_FALSE(mReader.isOpen());
// }

// TEST(SharedMemory, ShareFileCanReadAfterDelete) {
//     // Make sure you can still read the memory, even if the server has marked
//     // the file for deletion.
//     gfxstream::base::TestSystem ts("/home", 64);
//     // Note the unicode character in the filename below!!
//     std::string unique_name = gfxstream::base::PathUtils::join(
//             ts.getTempRoot()->path(), "shāred.mem");
//     const mode_t user_read_only = 0600;
//     std::string message = "Hello World!";
//     base::SharedMemory mWriter("file://" + unique_name, message.size());
//     base::SharedMemory mReader("file://" + unique_name, message.size());
// 
//     ASSERT_FALSE(mWriter.isOpen());
//     ASSERT_FALSE(mReader.isOpen());
// 
//     mWriter.create(user_read_only);
//     memcpy(*mWriter, message.c_str(), message.size());
// 
//     mReader.open(SharedMemory::AccessMode::READ_ONLY);
//     mWriter.close();
// 
//     std::string read(static_cast<const char*>(*mReader));
//     ASSERT_TRUE(message == read);
// 
//     mReader.close();
// }

// TEST(SharedMemory, ShareFileDoesCleanedUp) {
//     // Make sure that the file gets removed after the server closes down.
//     gfxstream::base::TestSystem ts("/home", 64);
//     std::string unique_name = gfxstream::base::PathUtils::join(
//             ts.getTempRoot()->path(), "shared.mem");
//     const mode_t user_read_only = 0600;
//     std::string message = "Hello World!";
//     base::SharedMemory mWriter("file://" + unique_name, message.size());
// 
//     ASSERT_FALSE(mWriter.isOpen());
//     mWriter.create(user_read_only);
//     memcpy(*mWriter, message.c_str(), message.size());
//     ASSERT_TRUE(ts.host()->pathExists(unique_name));
//     mWriter.close();
//     ASSERT_FALSE(ts.host()->pathExists(unique_name));
// }

// TEST(SharedMemory, CanShare4KVideo) {
//     // Make sure we can use this for sharing video, for now 4K ought to be
//     // enough for anybody.
//     // This test will likely segfault/fail on a default MacOS config when using
//     // shared memory.
//     //
//     // See:  sysctl -A | grep shm
//     // which should produce something like:
//     // kern.sysv.shmmax: 4194304
//     // kern.sysv.shmmin: 1
//     // kern.sysv.shmmni: 32
//     // kern.sysv.shmseg: 8
//     // kern.sysv.shmall: 1024
// 
//     const int FourK = 3840 * 2160 * 4; // 4k resolution with 4 bytes per pixel.
//     gfxstream::base::TestSystem ts("/home", FourK);
//     std::string unique_name = gfxstream::base::PathUtils::join(
//             ts.getTempRoot()->path(), "shared.mem");
//     const mode_t user_read_only = 0600;
//     std::string message = "Hello World!";
//     base::SharedMemory mWriter("file://" + unique_name, message.size());
// 
//     ASSERT_FALSE(mWriter.isOpen());
//     mWriter.create(user_read_only);
//     memcpy(*mWriter, message.c_str(), message.size());
//     ASSERT_TRUE(ts.host()->pathExists(unique_name));
//     mWriter.close();
//     ASSERT_FALSE(ts.host()->pathExists(unique_name));
// }

TEST(SharedMemory, CannotOpenTwice) {
    const mode_t user_read_only = 0600;
    std::string unique_name = "tst_21654869810548";
    std::string message = "Hello World!";
    base::SharedMemory mWriter(unique_name, message.size());
    base::SharedMemory mReader(unique_name, message.size());
    int err = mWriter.create(user_read_only);
    ASSERT_EQ(0, err);
    err = mReader.open(SharedMemory::AccessMode::READ_ONLY);
    ASSERT_EQ(0, err);

    // Second create should fail..
    err = mWriter.create(user_read_only);
    ASSERT_NE(0, err);

    // Second open should fail..
    err = mReader.open(SharedMemory::AccessMode::READ_ONLY);
    ASSERT_NE(0, err);
}

TEST(SharedMemory, CreateNoMapping) {
    const mode_t user_read_write = 0755;
    std::string name = "tst_21654869810548";
    base::SharedMemory mem(name, 256);

    ASSERT_FALSE(mem.isOpen());

    int err = mem.createNoMapping(user_read_write);
    ASSERT_EQ(0, err);

    ASSERT_FALSE(mem.isMapped());

    mem.close();
    ASSERT_FALSE(mem.isOpen());
}

#if defined(__linux__)
TEST(SharedMemory, MemfdHasSeals) {
    base::SharedMemory mem("tst_memfd_seals", 4096);
    ASSERT_EQ(0, mem.create(0600));
    ASSERT_TRUE(mem.isOpen());

    const int seals = fcntl(mem.getFd(), F_GET_SEALS);
    ASSERT_NE(-1, seals);
    constexpr int kExpectedSeals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW;
    EXPECT_EQ(kExpectedSeals, seals & kExpectedSeals);

    errno = 0;
    EXPECT_EQ(-1, ftruncate(mem.getFd(), 0));
    EXPECT_EQ(EPERM, errno);
}
#endif

#if !defined(_WIN32)
TEST(SharedMemory, FileBackedCreateSucceeds) {
    std::string dir = testing::TempDir();
    if (!dir.empty() && dir.back() != '/') {
        dir += '/';
    }
    const std::string path = dir + "gfxstream_shm_file_backed_test.mem";
    const std::string payload = "Hello FileBacked!";
    base::SharedMemory mem("file://" + path, payload.size());
    ASSERT_EQ(0, mem.create(0600));
    ASSERT_TRUE(mem.isOpen());
    ASSERT_TRUE(mem.isMapped());
    std::memcpy(*mem, payload.data(), payload.size());
    EXPECT_EQ(0, std::memcmp(*mem, payload.data(), payload.size()));
    mem.close(true);
    ASSERT_FALSE(mem.isOpen());
}
#endif

}  // namespace base
}  // namespace android
