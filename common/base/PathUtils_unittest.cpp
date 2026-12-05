// Copyright (C) 2026 The Android Open Source Project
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

#include "gfxstream/files/PathUtils.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

namespace gfxstream {
namespace base {
namespace {

class ScopedTempDir {
   public:
    explicit ScopedTempDir(const std::string& prefix) {
        static std::atomic<int> counter{0};
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }
        path_ = base /
                (prefix + "_" + std::to_string(tick) + "_" + std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path_, ec);
        if (ec) {
            path_.clear();
        }
    }

    ~ScopedTempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    bool valid() const { return !path_.empty(); }
    const std::filesystem::path& path() const { return path_; }

   private:
    std::filesystem::path path_;
};

void WriteTextFile(const std::filesystem::path& path, const std::string& contents) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    ASSERT_FALSE(ec) << PathUtils::fromFilesystemPath(path.parent_path()) << ": " << ec.message();
    std::ofstream out(path, std::ios::binary);
    out << contents;
    ASSERT_TRUE(out.good()) << PathUtils::fromFilesystemPath(path);
}

std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

TEST(PathUtilsTest, IsAbsolutePosix) {
    EXPECT_FALSE(PathUtils::isAbsolute("", PathUtils::HOST_POSIX));
    EXPECT_FALSE(PathUtils::isAbsolute("foo", PathUtils::HOST_POSIX));
    EXPECT_FALSE(PathUtils::isAbsolute("foo/bar", PathUtils::HOST_POSIX));
    EXPECT_FALSE(PathUtils::isAbsolute("C:/foo", PathUtils::HOST_POSIX));
    EXPECT_TRUE(PathUtils::isAbsolute("/", PathUtils::HOST_POSIX));
    EXPECT_TRUE(PathUtils::isAbsolute("/foo", PathUtils::HOST_POSIX));
    EXPECT_TRUE(PathUtils::isAbsolute("/foo/bar", PathUtils::HOST_POSIX));
}

TEST(PathUtilsTest, IsAbsoluteWin32) {
    EXPECT_FALSE(PathUtils::isAbsolute("", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("foo\\bar", PathUtils::HOST_WIN32));
    // Drive-less root-relative paths and drive-relative paths are not absolute on Win32.
    EXPECT_FALSE(PathUtils::isAbsolute("\\", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("\\foo\\bar", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("/foo/bar", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("\\\\", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("\\\\\\", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("\\\\server", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("C:", PathUtils::HOST_WIN32));
    EXPECT_FALSE(PathUtils::isAbsolute("C:foo\\bar", PathUtils::HOST_WIN32));

    EXPECT_TRUE(PathUtils::isAbsolute("C:\\", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("C:\\foo\\bar", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("c:/foo/bar", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("\\\\server\\", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("\\\\server\\share\\file", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("\\\\.\\pipe\\test", PathUtils::HOST_WIN32));
    EXPECT_TRUE(PathUtils::isAbsolute("\\\\?\\C:\\foo", PathUtils::HOST_WIN32));
}

// UTF-8 bytes for U+6D4B U+8BD5 '_' U+1F680 '_' U+00E9, hex-escaped so MSVC
// builds without /utf-8 preserve the exact UTF-8 byte sequence.
constexpr char kUtf8TestDir[] = "\xE6\xB5\x8B\xE8\xAF\x95_\xF0\x9F\x9A\x80_\xC3\xA9";
constexpr char kUtf8SrcFile[] = "src_\xC3\xA9.txt";
constexpr char kUtf8DstFile[] = "dst_\xF0\x9F\x9A\x80.txt";

TEST(PathUtilsTest, FilesystemPathUtf8RoundTrip) {
    const std::string kUtf8 = std::string(kUtf8TestDir) + "/lib64/lvp_icd.json";
    const std::filesystem::path fsPath = PathUtils::toFilesystemPath(kUtf8);
    EXPECT_EQ(PathUtils::fromFilesystemPath(fsPath), kUtf8);
}

TEST(PathUtilsTest, MakeAbsoluteHandlesEmptyRelativeAndDotDotUtf8Paths) {
    EXPECT_TRUE(PathUtils::makeAbsolute("").empty());

    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    ASSERT_FALSE(ec);

    // Relative path with `..` segments and non-ASCII UTF-8 characters.
    const std::string kRelWithDotDot = std::string("subdir/../") + kUtf8TestDir + "/lvp_icd.json";
    const std::string absRelUtf8 = PathUtils::makeAbsolute(kRelWithDotDot);
    EXPECT_TRUE(PathUtils::isAbsolute(absRelUtf8.c_str())) << absRelUtf8;
    const std::filesystem::path absRelPath = PathUtils::toFilesystemPath(absRelUtf8);
    EXPECT_TRUE(absRelPath.is_absolute()) << absRelUtf8;
    const std::filesystem::path expectedRel =
        (cwd / PathUtils::toFilesystemPath(kRelWithDotDot)).lexically_normal();
#ifdef _WIN32
    EXPECT_EQ(absRelPath, expectedRel);
#else
    EXPECT_EQ(absRelPath.lexically_normal(), expectedRel);
#endif

    // Already-absolute path containing `..` segments (e.g. <emu>/lib/qemu/../../lib64/vulkan).
    const std::filesystem::path absWithDotDotInput = cwd / "lib" / "qemu" / ".." / ".." /
                                                     PathUtils::toFilesystemPath(kUtf8TestDir) /
                                                     "lvp_icd.json";
    const std::string absWithDotDotUtf8 =
        PathUtils::makeAbsolute(PathUtils::fromFilesystemPath(absWithDotDotInput));
    const std::filesystem::path absWithDotDotOut = PathUtils::toFilesystemPath(absWithDotDotUtf8);
    EXPECT_TRUE(absWithDotDotOut.is_absolute()) << absWithDotDotUtf8;
    const std::filesystem::path expectedAbs = absWithDotDotInput.lexically_normal();
#ifdef _WIN32
    EXPECT_EQ(absWithDotDotOut, expectedAbs);
#else
    EXPECT_EQ(absWithDotDotOut.lexically_normal(), expectedAbs);
#endif

#ifdef _WIN32
    const std::string absDriveLess =
        PathUtils::makeAbsolute("\\a\\b\\..\\..\\subdir\\lvp_icd.json");
    EXPECT_TRUE(PathUtils::isAbsolute(absDriveLess.c_str())) << absDriveLess;
    const std::filesystem::path absDriveLessPath = PathUtils::toFilesystemPath(absDriveLess);
    EXPECT_TRUE(absDriveLessPath.is_absolute()) << absDriveLess;
    EXPECT_EQ(absDriveLessPath, cwd.root_path() / "subdir" / "lvp_icd.json");
#endif
}

TEST(PathUtilsTest, MoveHandlesUtf8OverwriteAndMissingSource) {
    ScopedTempDir temp_dir("gfxstream_pathutils_move");
    ASSERT_TRUE(temp_dir.valid());

    const std::filesystem::path utf8_dir =
        temp_dir.path() / PathUtils::toFilesystemPath(kUtf8TestDir);
    const std::filesystem::path src = utf8_dir / PathUtils::toFilesystemPath(kUtf8SrcFile);
    const std::filesystem::path dst = utf8_dir / PathUtils::toFilesystemPath(kUtf8DstFile);
    WriteTextFile(src, "first payload");

    // 1. Move a file with UTF-8 characters in both paths.
    EXPECT_TRUE(
        PathUtils::move(PathUtils::fromFilesystemPath(src), PathUtils::fromFilesystemPath(dst)));
    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(src, ec));
    EXPECT_TRUE(std::filesystem::exists(dst, ec));
    EXPECT_EQ(ReadTextFile(dst), "first payload");

    // 2. Overwrite an existing destination file.
    const std::filesystem::path src2 = utf8_dir / "src2.txt";
    WriteTextFile(src2, "second payload");
    EXPECT_TRUE(
        PathUtils::move(PathUtils::fromFilesystemPath(src2), PathUtils::fromFilesystemPath(dst)));
    EXPECT_FALSE(std::filesystem::exists(src2, ec));
    EXPECT_EQ(ReadTextFile(dst), "second payload");

    // 3. Non-throwing failure when source does not exist; existing destination stays intact.
    const std::filesystem::path missing = utf8_dir / "does_not_exist.txt";
    EXPECT_FALSE(PathUtils::move(PathUtils::fromFilesystemPath(missing),
                                 PathUtils::fromFilesystemPath(dst)));
    EXPECT_EQ(ReadTextFile(dst), "second payload");
}

}  // namespace
}  // namespace base
}  // namespace gfxstream
