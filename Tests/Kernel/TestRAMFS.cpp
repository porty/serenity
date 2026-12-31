/*
 * Copyright (c) 2026, Lucas Chollet <lucas.chollet@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonObject.h>
#include <AK/JsonParser.h>
#include <AK/Time.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibTest/TestCase.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

TEST_SETUP
{
    // This ensures that /tmp is a RAMFS filesystem.
    auto df = TRY_OR_FAIL(Core::File::open("/sys/kernel/df"sv, Core::File::OpenMode::Read));
    auto df_content = TRY_OR_FAIL(df->read_until_eof());

    JsonParser parser(df_content);
    auto root = TRY_OR_FAIL(parser.parse());
    auto& array = root.as_array();
    array.for_each([](JsonValue const& element) {
        auto const& fs = element.as_object();
        auto mount_point = fs.get("mount_point"sv).value();
        if (mount_point.as_string() != "/tmp"sv)
            return;
        auto class_name = fs.get("class_name"sv).value();
        if (class_name.as_string() != "RAMFS"sv)
            FAIL("/tmp is not mounted as a RAMFS filesystem");
    });
}

TEST_CASE(link_count)
{
    static constexpr StringView FILE_PATH = "/tmp/test_link_count"sv;
    static constexpr StringView LINK_PATH = "/tmp/test_link_count.link"sv;

    (void)Core::System::unlink(FILE_PATH);
    (void)Core::System::unlink(LINK_PATH);

    int fd = TRY_OR_FAIL(Core::System::open(FILE_PATH, O_WRONLY | O_CREAT | O_TRUNC));
    close(fd);

    auto file_stat = TRY_OR_FAIL(Core::System::stat(FILE_PATH));
    EXPECT_EQ(file_stat.st_nlink, static_cast<nlink_t>(1));

    TRY_OR_FAIL(Core::System::link(FILE_PATH, LINK_PATH));

    file_stat = TRY_OR_FAIL(Core::System::stat(FILE_PATH));
    EXPECT_EQ(file_stat.st_nlink, static_cast<nlink_t>(2));

    auto link_stat = TRY_OR_FAIL(Core::System::stat(LINK_PATH));
    EXPECT_EQ(link_stat.st_nlink, static_cast<nlink_t>(2));

    // All names must resolve to the same inode.
    EXPECT_EQ(file_stat.st_ino, link_stat.st_ino);

    (void)Core::System::unlink(FILE_PATH);
    link_stat = TRY_OR_FAIL(Core::System::stat(LINK_PATH));
    EXPECT_EQ(link_stat.st_nlink, static_cast<nlink_t>(1));
}

TEST_CASE(child_updates_time)
{
    static constexpr StringView DIRECTORY_PATH = "/tmp/test_directory"sv;
    static constexpr StringView CHILD_PATH = "/tmp/test_directory/child"sv;

    (void)Core::System::unlink(CHILD_PATH);
    (void)Core::System::rmdir(DIRECTORY_PATH);

    TRY_OR_FAIL(Core::System::mkdir(DIRECTORY_PATH, 0755));

    auto before = TRY_OR_FAIL(Core::System::stat(DIRECTORY_PATH));

    usleep(10'000); // Sleep 10ms to ensure that the Kernel's internal time has updated.
    int fd = TRY_OR_FAIL(Core::System::open(CHILD_PATH, O_WRONLY | O_CREAT | O_TRUNC));
    close(fd);

    auto after_open = TRY_OR_FAIL(Core::System::stat(DIRECTORY_PATH));

    EXPECT_EQ(Duration::from_timespec(before.st_atim), Duration::from_timespec(after_open.st_atim));
    EXPECT(Duration::from_timespec(before.st_mtim) < Duration::from_timespec(after_open.st_mtim));
    EXPECT(Duration::from_timespec(before.st_ctim) < Duration::from_timespec(after_open.st_ctim));
    EXPECT_EQ(Duration::from_timespec(after_open.st_mtim), Duration::from_timespec(after_open.st_ctim));

    usleep(10'000); // Sleep 10ms to ensure that the Kernel's internal time has updated.
    TRY_OR_FAIL(Core::System::unlink(CHILD_PATH));

    auto after_unlink = TRY_OR_FAIL(Core::System::stat(DIRECTORY_PATH));

    EXPECT_EQ(Duration::from_timespec(after_open.st_atim), Duration::from_timespec(after_unlink.st_atim));
    EXPECT(Duration::from_timespec(after_open.st_mtim) < Duration::from_timespec(after_unlink.st_mtim));
    EXPECT(Duration::from_timespec(after_open.st_ctim) < Duration::from_timespec(after_unlink.st_ctim));
    EXPECT_EQ(Duration::from_timespec(after_unlink.st_mtim), Duration::from_timespec(after_unlink.st_ctim));
}

TEST_CASE(contents_match_simple_model)
{
    char path[] = "/tmp/test_contents.XXXXXX";
    int fd = mkstemp(path);
    VERIFY(fd >= 0);
    TRY_OR_FAIL(Core::System::unlink({ path, strlen(path) }));

    // The model is a buffer that is always zero behind the end of the file.
    static constexpr size_t maximum_size = 40'000;
    Vector<u8> model;
    model.resize(maximum_size);
    Vector<u8> buffer;
    buffer.resize(maximum_size);
    size_t size = 0;

    u32 state = 1;
    auto random = [&](size_t limit) {
        state = state * 1103515245 + 12345;
        return (state >> 8) % limit;
    };

    for (size_t i = 0; i < 3000; ++i) {
        auto offset = random(maximum_size);
        // Use small and large sizes, and often start or end at the border of a block.
        auto length = 1 + random(random(2) ? 20 : maximum_size - offset);
        if (random(3) == 0)
            offset &= ~4095u;
        length = min(length, maximum_size - offset);

        switch (random(4)) {
        case 0:
            for (size_t j = 0; j < length; ++j)
                buffer[j] = 1 + random(255);
            EXPECT_EQ(pwrite(fd, buffer.data(), length, offset), static_cast<ssize_t>(length));
            memcpy(model.data() + offset, buffer.data(), length);
            size = max(size, offset + length);
            break;
        case 1:
            // This leaves holes if it makes the file larger. Don't do it as often, so that the file isn't empty most of the time.
            if (random(4) != 0)
                break;
            EXPECT_EQ(ftruncate(fd, offset), 0);
            if (offset < size)
                memset(model.data() + offset, 0, size - offset);
            size = offset;
            break;
        default: {
            auto expected = offset < size ? min(length, size - offset) : 0;
            memset(buffer.data(), 0xaa, length);
            EXPECT_EQ(pread(fd, buffer.data(), length, offset), static_cast<ssize_t>(expected));
            EXPECT_EQ(memcmp(buffer.data(), model.data() + offset, expected), 0);
            break;
        }
        }
    }

    struct stat st;
    EXPECT_EQ(fstat(fd, &st), 0);
    EXPECT_EQ(static_cast<size_t>(st.st_size), size);
    close(fd);
}

TEST_CASE(write_from_partially_unmapped_buffer)
{
    char path[] = "/tmp/test_fault.XXXXXX";
    int fd = mkstemp(path);
    VERIFY(fd >= 0);
    TRY_OR_FAIL(Core::System::unlink({ path, strlen(path) }));

    auto* memory = static_cast<u8*>(mmap(nullptr, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(memory != MAP_FAILED);
    memset(memory, 'a', 2 * PAGE_SIZE);
    EXPECT_EQ(write(fd, memory, 2 * PAGE_SIZE), 2 * PAGE_SIZE);

    memset(memory, 'b', PAGE_SIZE);
    EXPECT_EQ(munmap(memory + PAGE_SIZE, PAGE_SIZE), 0);
    EXPECT_EQ(pwrite(fd, memory, 2 * PAGE_SIZE, 0), -1);
    EXPECT_EQ(errno, EFAULT);
    EXPECT_EQ(pread(fd, memory, 2 * PAGE_SIZE, 0), -1);
    EXPECT_EQ(errno, EFAULT);

    EXPECT_EQ(pread(fd, memory, PAGE_SIZE, PAGE_SIZE), PAGE_SIZE);
    for (size_t i = 0; i < PAGE_SIZE; ++i)
        EXPECT_EQ(memory[i], 'a');
    munmap(memory, PAGE_SIZE);
    close(fd);
}
