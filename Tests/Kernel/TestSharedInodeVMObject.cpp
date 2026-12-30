/*
 * Copyright (c) 2022, Liav A. <liavalb@hotmail.co.il>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

TEST_CASE(writeback_while_other_processes_use_the_mapping)
{
    // Unmapping a shared file mapping, exiting with one, and msync() write dirty pages back to the file, which can block.
    // The kernel used to hold spinlocks while doing that. With multiple processors, this either crashed the kernel or
    // deadlocked it as soon as another processor needed the same mapping.
    static constexpr size_t PAGE_COUNT = 64;
    static constexpr size_t PROCESS_COUNT = 4;
    static constexpr size_t ITERATIONS = 60;
    static constexpr size_t FILE_SIZE = PAGE_COUNT * PAGE_SIZE;

    char path[] = "/home/anon/writeback-test.XXXXXX";
    int fd = mkstemp(path);
    VERIFY(fd >= 0);
    VERIFY(unlink(path) == 0);
    VERIFY(ftruncate(fd, FILE_SIZE) == 0);

    auto map_file = [&] {
        auto* mapping = static_cast<u32*>(mmap(nullptr, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        VERIFY(mapping != MAP_FAILED);
        return mapping;
    };
    // Every process owns one slot in each page.
    auto slot = [](size_t page, size_t process) { return page * PAGE_SIZE / sizeof(u32) + process; };

    pid_t children[PROCESS_COUNT];
    for (size_t process = 0; process < PROCESS_COUNT; ++process) {
        children[process] = fork();
        VERIFY(children[process] != -1);
        if (children[process] != 0)
            continue;
        for (u32 iteration = 1; iteration <= ITERATIONS; ++iteration) {
            // Alternate between unmapping, syncing first, and exiting with the file still mapped.
            pid_t grandchild = iteration % 3 == 0 ? fork() : 0;
            if (grandchild == 0) {
                auto* mapping = map_file();
                for (size_t page = 0; page < PAGE_COUNT; ++page)
                    mapping[slot(page, process)] = iteration;
                if (iteration % 3 == 0)
                    _exit(0);
                if (iteration % 3 == 1 && msync(mapping, FILE_SIZE, MS_SYNC) != 0)
                    _exit(1);
                if (munmap(mapping, FILE_SIZE) != 0)
                    _exit(1);
            } else {
                int status = 0;
                if (grandchild == -1 || waitpid(grandchild, &status, 0) != grandchild || status != 0)
                    _exit(1);
            }
        }
        _exit(0);
    }

    for (auto child : children) {
        int status = 0;
        VERIFY(waitpid(child, &status, 0) == child);
        EXPECT_EQ(status, 0);
    }

    auto* mapping = map_file();
    for (size_t page = 0; page < PAGE_COUNT; ++page) {
        for (size_t process = 0; process < PROCESS_COUNT; ++process)
            EXPECT_EQ(mapping[slot(page, process)], ITERATIONS);
    }
    EXPECT_EQ(msync(mapping, FILE_SIZE, MS_SYNC), 0);
    for (size_t page = 0; page < PAGE_COUNT; ++page) {
        u32 values[PROCESS_COUNT] {};
        EXPECT_EQ(pread(fd, values, sizeof(values), page * PAGE_SIZE), static_cast<ssize_t>(sizeof(values)));
        for (auto value : values)
            EXPECT_EQ(value, ITERATIONS);
    }
    EXPECT_EQ(munmap(mapping, FILE_SIZE), 0);
    EXPECT_EQ(close(fd), 0);
}

#if ARCH(AARCH64) || ARCH(X86_64)
TEST_CASE(execute_code_written_through_another_mapping)
{
    // This is what running the output of a linker looks like. The instruction cache can still contain what was in the same physical
    // page before, and nobody but the kernel knows that the page is going to be executed.
    char path[] = "/home/anon/execute-test.XXXXXX";
    int fd = mkstemp(path);
    VERIFY(fd >= 0);
    VERIFY(unlink(path) == 0);
    VERIFY(ftruncate(fd, PAGE_SIZE) == 0);

    auto* writable_mapping = static_cast<u32*>(mmap(nullptr, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    VERIFY(writable_mapping != MAP_FAILED);

    size_t stale_count = 0;
    for (u16 i = 0; i < 1000; ++i) {
#    if ARCH(AARCH64)
        writable_mapping[0] = 0x52800000 | (i << 5); // mov w0, #i
        writable_mapping[1] = 0xd65f03c0;            // ret
#    else
        writable_mapping[0] = 0xb8 | (i << 8); // mov eax, i
        writable_mapping[1] = 0xc300;          // ret
#    endif
        auto* executable_mapping = mmap(nullptr, PAGE_SIZE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        VERIFY(executable_mapping != MAP_FAILED);
        if (reinterpret_cast<int (*)()>(executable_mapping)() != i)
            ++stale_count;
        VERIFY(munmap(executable_mapping, PAGE_SIZE) == 0);
    }
    EXPECT_EQ(stale_count, 0u);

    EXPECT_EQ(munmap(writable_mapping, PAGE_SIZE), 0);
    EXPECT_EQ(close(fd), 0);
}
#endif

static u8* first_mmap = nullptr;
static u8* second_mmap = nullptr;
size_t const buf_len = 0x1000;

static void shared_non_empty_inode_vmobject_sync_signal_handler(int)
{
    auto rc = msync(first_mmap, buf_len, MS_ASYNC);
    EXPECT(rc == 0);
    rc = munmap(first_mmap, buf_len);
    EXPECT(rc == 0);

    rc = msync(second_mmap, buf_len, MS_ASYNC);
    EXPECT(rc == 0);
    rc = munmap(second_mmap, buf_len);
    EXPECT(rc == 0);
    exit(0);
}

TEST_CASE(shared_non_empty_inode_vmobject_sync)
{
    {
        struct sigaction new_action {
            { shared_non_empty_inode_vmobject_sync_signal_handler }, 0, 0
        };
        int rc = sigaction(SIGBUS, &new_action, nullptr);
        VERIFY(rc == 0);
    }
    size_t mmap_len = buf_len * 2;
    u8 buf[buf_len];
    memset(buf, 0, sizeof(buf));
    int fd = open("/tmp/shared_non_empty_msync_test", O_RDWR | O_CREAT, 0644);
    VERIFY(fd >= 0);
    auto rc = write(fd, buf, sizeof(buf));
    VERIFY(rc == sizeof(buf));
    first_mmap = (u8*)mmap(nullptr, mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    EXPECT(first_mmap != MAP_FAILED);

    second_mmap = (u8*)mmap(nullptr, mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    EXPECT(second_mmap != MAP_FAILED);

    // test that changes to one shared mmap are visible in the other shared mmap
    u8 new_val = first_mmap[0] + 1;
    first_mmap[0] = new_val;
    EXPECT(second_mmap[0] == new_val);
    new_val = second_mmap[1] + 1;
    second_mmap[1] = new_val;
    EXPECT(first_mmap[1] == new_val);

    // test that changes in the shared mmap are visible to read()
    new_val = first_mmap[0] + 1;
    first_mmap[0] = new_val;
    rc = msync(first_mmap, mmap_len, MS_SYNC);
    VERIFY(rc == 0);
    rc = lseek(fd, 0, SEEK_SET);
    VERIFY(rc == 0);
    u8 read_byte = 0;
    rc = read(fd, &read_byte, 1);
    VERIFY(rc == 1);
    EXPECT(read_byte == new_val);

    // test that changes made by write() are visible in shared mmaps
    rc = lseek(fd, 0, SEEK_SET);
    VERIFY(rc == 0);
    new_val = first_mmap[0] + 1;
    rc = write(fd, &new_val, 1);
    VERIFY(rc == 1);
    EXPECT(first_mmap[0] == new_val && second_mmap[0] == new_val);

    // test that writes between the file length (buf_len) and mmap_len cause a SIGBUS
    rc = msync(first_mmap, mmap_len, MS_ASYNC);
    EXPECT(rc == 0);
    rc = msync(second_mmap, mmap_len, MS_ASYNC);
    EXPECT(rc == 0);
    first_mmap[buf_len + 1] = 0x1;
    VERIFY_NOT_REACHED();
}
