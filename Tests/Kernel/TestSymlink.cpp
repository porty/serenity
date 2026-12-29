/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibTest/TestCase.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_symlink(StringView target, StringView link_path, StringView resolved_path)
{
    if (FileSystem::exists(link_path))
        TRY_OR_FAIL(Core::System::unlink(link_path));

    TRY_OR_FAIL(Core::System::symlink(target, link_path));
    auto real_path = TRY_OR_FAIL(FileSystem::real_path(link_path));
    EXPECT(real_path == resolved_path);
}

TEST_CASE(absolute_to_absolute_symlink)
{
    test_symlink("/"sv, "/tmp/test_absolute_to_absolute_symlink"sv, "/"sv);
}

TEST_CASE(absolute_to_relative_symlink)
{
    TRY_OR_FAIL(Core::System::chdir("/tmp"sv));
    test_symlink("/"sv, "test_absolute_to_relative_symlink"sv, "/"sv);
}

TEST_CASE(relative_to_absolute_symlink)
{
    TRY_OR_FAIL(Core::System::chdir("/tmp"sv));
    test_symlink("../"sv, "/tmp/test_relative_to_absolute_symlink"sv, "/"sv);
}

TEST_CASE(relative_to_relative_symlink)
{
    TRY_OR_FAIL(Core::System::chdir("/tmp"sv));
    test_symlink("../"sv, "test_relative_to_relative_symlink"sv, "/"sv);
}

static void enter_temporary_directory()
{
    char directory[] = "/tmp/test_symlink.XXXXXX";
    VERIFY(mkdtemp(directory));
    VERIFY(chdir(directory) == 0);
}

TEST_CASE(chained_symlink_as_intermediate_component)
{
    enter_temporary_directory();
    EXPECT_EQ(mkdir("dir", 0755), 0);
    EXPECT_EQ(close(creat("dir/file", 0644)), 0);
    EXPECT_EQ(symlink("dir", "link"), 0);
    EXPECT_EQ(symlink("link", "linklink"), 0);

    struct stat st = {};

    // Only the last component must not be followed.
    EXPECT_EQ(lstat("linklink", &st), 0);
    EXPECT(S_ISLNK(st.st_mode));
    EXPECT_EQ(lstat("linklink/", &st), 0);
    EXPECT(S_ISDIR(st.st_mode));
    EXPECT_EQ(lstat("linklink/file", &st), 0);
    EXPECT(S_ISREG(st.st_mode));

    int fd = open("linklink/file", O_RDONLY | O_NOFOLLOW);
    EXPECT(fd >= 0);
    if (fd >= 0)
        close(fd);
    EXPECT_EQ(open("linklink", O_RDONLY | O_NOFOLLOW), -1);
    EXPECT_EQ(errno, ELOOP);
}

TEST_CASE(create_file_below_dangling_symlink)
{
    enter_temporary_directory();
    EXPECT_EQ(symlink("missing", "dangling"), 0);

    EXPECT_EQ(open("dangling/file", O_CREAT | O_WRONLY, 0644), -1);
    EXPECT_EQ(errno, ENOENT);
    EXPECT_EQ(access("file", F_OK), -1);
}
