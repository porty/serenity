/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonObject.h>
#include <AK/JsonParser.h>
#include <LibCore/File.h>
#include <LibTest/TestCase.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static u64 memory_statistic(StringView name)
{
    auto file = MUST(Core::File::open("/sys/kernel/memstat"sv, Core::File::OpenMode::Read));
    auto contents = MUST(file->read_until_eof());
    return MUST(JsonValue::from_string(contents)).as_object().get_u64(name).value();
}

static u8* allocate(size_t size, int prot)
{
    auto* memory = mmap(nullptr, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    VERIFY(memory != MAP_FAILED);
    return static_cast<u8*>(memory);
}

static void fill(u8* memory, size_t size, u8 value)
{
    for (size_t i = 0; i < size; i += PAGE_SIZE)
        memory[i] = value;
}

TEST_CASE(not_enough_memory_to_fork)
{
    // The child gets a copy of all private memory, so it can't have more than half of it.
    size_t size = memory_statistic("physical_uncommitted"sv) / 5 * 3 * PAGE_SIZE;
    auto* memory = allocate(size, PROT_READ | PROT_WRITE);
    fill(memory, size, 1);

    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    EXPECT_EQ(pid, -1);
    EXPECT_EQ(errno, ENOMEM);
    munmap(memory, size);
}

static void fork_and_wait(auto const& check_in_child)
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(check_in_child() ? 0 : 1);
    EXPECT(pid > 0);
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST_CASE(page_tables_of_inaccessible_memory)
{
    constexpr size_t size = 1 * GiB;
    auto* inaccessible = allocate(size, PROT_NONE);
    // This leaves behind empty page tables.
    auto* no_longer_accessible = allocate(size, PROT_READ | PROT_WRITE);
    EXPECT_EQ(mprotect(no_longer_accessible, size, PROT_NONE), 0);

    auto expect_accessible_after_mprotect = [&] {
        for (auto* memory : { inaccessible, no_longer_accessible }) {
            if (mprotect(memory + PAGE_SIZE, PAGE_SIZE, PROT_READ | PROT_WRITE) != 0)
                return false;
            memory[PAGE_SIZE] = 1;
            if (memory[PAGE_SIZE] != 1)
                return false;
        }
        return true;
    };

    // Ignore memory that is only allocated once, like caches.
    fork_and_wait(expect_accessible_after_mprotect);
    auto pages_before = memory_statistic("physical_allocated"sv);
    for (size_t i = 0; i < 10; ++i)
        fork_and_wait(expect_accessible_after_mprotect);
    munmap(inaccessible, size);
    munmap(no_longer_accessible, size);
    // One set of page tables needs 512 pages for each of the two mappings.
    EXPECT(memory_statistic("physical_allocated"sv) < pages_before + 256);
}
