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
