/**
 * @file test_file_create_mode.cpp
 * @brief Files the engine creates for writing are never world-writable.
 *
 * std::fopen creates a file with mode 0666 before the umask, so under a permissive umask a
 * checkpoint or trace file was writable by every user (CodeQL cpp/world-writable-file-creation).
 * io::fopen_write creates it with 0664 before the umask on POSIX and keeps the stdio semantics of
 * the "w" modes the engine uses: truncate, or refuse an existing file with 'x'.
 *
 * Files are written under file_create_mode_out/ beside the test binary's working directory and
 * are left there for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "core/FileIO.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

namespace {

/** A fresh path under the retained output folder; any earlier file of that name is removed. */
std::string freshPath(const char* name) {
    const fs::path dir = "file_create_mode_out";
    fs::create_directories(dir);
    const fs::path p = dir / name;
    fs::remove(p);
    return p.string();
}

std::string contents(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

#ifndef _WIN32
/// Under the most permissive umask the file still denies write access to other users.
TEST(FileCreateMode, NewFileIsNotWorldWritableUnderAnOpenUmask) {
    const std::string path = freshPath("open_umask.txt");
    const mode_t previous = ::umask(0);
    std::FILE* file = openswmm::io::fopen_write(path.c_str(), "w");
    ::umask(previous);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(std::fclose(file), 0);

    struct stat st{};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0664) << "owner and group may write, others may only read";
    EXPECT_EQ(st.st_mode & S_IWOTH, 0u);
}

/// A stricter umask is still honored: the helper only lowers the ceiling.
TEST(FileCreateMode, AStricterUmaskStillApplies) {
    const std::string path = freshPath("strict_umask.bin");
    const mode_t previous = ::umask(077);
    std::FILE* file = openswmm::io::fopen_write(path.c_str(), "wbx");
    ::umask(previous);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(std::fclose(file), 0);

    struct stat st{};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);
}

/// Append and update modes are outside the helper's contract and are refused, not guessed at.
TEST(FileCreateMode, AppendAndUpdateModesAreRefused) {
    const std::string path = freshPath("refused_modes.txt");
    errno = 0;
    EXPECT_EQ(openswmm::io::fopen_write(path.c_str(), "a"), nullptr);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(openswmm::io::fopen_write(path.c_str(), "w+"), nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_FALSE(fs::exists(path)) << "a refused mode must not create the file";
}
#endif

/// "wbx" is how the checkpoint writers claim a publication file: a second claim must fail and
/// leave the first writer's bytes alone.
TEST(FileCreateMode, ExclusiveModeRefusesAnExistingFile) {
    const std::string path = freshPath("exclusive.bin");
    std::FILE* first = openswmm::io::fopen_write(path.c_str(), "wbx");
    ASSERT_NE(first, nullptr);
    ASSERT_GE(std::fputs("first", first), 0);
    ASSERT_EQ(std::fclose(first), 0);

    EXPECT_EQ(openswmm::io::fopen_write(path.c_str(), "wbx"), nullptr);
    EXPECT_EQ(contents(path), "first");
}

/// Plain "w" replaces whatever the file held, as std::fopen does.
TEST(FileCreateMode, WriteModeTruncatesAnExistingFile) {
    const std::string path = freshPath("truncate.txt");
    {
        std::ofstream seed(path, std::ios::binary);
        seed << "a longer earlier payload";
    }
    std::FILE* file = openswmm::io::fopen_write(path.c_str(), "w");
    ASSERT_NE(file, nullptr);
    ASSERT_GE(std::fputs("new", file), 0);
    ASSERT_EQ(std::fclose(file), 0);
    EXPECT_EQ(contents(path), "new");
}
