/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonObject.h>
#include <AK/JsonParser.h>
#include <AK/Vector.h>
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

    // The mapping of the child needs page tables at first, and still has them when the address space is released.
    auto make_inaccessible = [&] {
        auto* memory = allocate(size, PROT_READ | PROT_WRITE);
        return mprotect(memory, size, PROT_NONE) == 0;
    };

    // Exiting and executing another program release the address space in different ways.
    auto fork_repeatedly = [&] {
        for (size_t i = 0; i < 10; ++i) {
            fork_and_wait(make_inaccessible);
            fork_and_wait([&] {
                if (make_inaccessible())
                    execl("/bin/true", "true", nullptr);
                return false;
            });
            fork_and_wait(expect_accessible_after_mprotect);
            fork_and_wait([&] {
                if (expect_accessible_after_mprotect())
                    execl("/bin/true", "true", nullptr);
                return false;
            });
        }
    };

    // Ignore memory that is only allocated once. The kernel heap grows by 2 MiB at a time, for example.
    fork_repeatedly();
    auto pages_before = memory_statistic("physical_allocated"sv);
    fork_repeatedly();
    // One set of page tables needs 512 pages for each of the two mappings. Allow for a process that isn't completely gone yet.
    EXPECT(memory_statistic("physical_allocated"sv) < pages_before + 2048);

    munmap(inaccessible, size);
    munmap(no_longer_accessible, size);
}

TEST_CASE(not_enough_memory_for_page_tables)
{
    fork_and_wait([] {
        constexpr size_t size = 4 * GiB;
        auto* memory = allocate(size, PROT_NONE);

        // Take almost all of the memory, including what the kernel uses for caches. These mappings include the promise that there is
        // memory for them. But leave some of it for everyone else. The page tables need 8 MiB.
        auto* spare = mmap(nullptr, 1 * MiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (spare == MAP_FAILED)
            return false;
        Vector<Bytes> ballast;
        for (size_t chunk = 1 * GiB; chunk >= 256 * KiB;) {
            auto* address = mmap(nullptr, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (address == MAP_FAILED)
                chunk /= 2;
            else
                ballast.append({ static_cast<u8*>(address), chunk });
        }
        munmap(spare, 1 * MiB);

        bool did_fail = true;
        for (int protection : { PROT_READ, PROT_WRITE, PROT_READ | PROT_WRITE })
            did_fail &= mprotect(memory, size, protection) == -1 && errno == ENOMEM;
        for (auto bytes : ballast)
            munmap(bytes.data(), bytes.size());
        if (!did_fail) {
            warnln("mprotect() worked without enough memory");
            return false;
        }

        // The failure must not have any other effect.
        if (mprotect(memory, size, PROT_READ | PROT_WRITE) != 0)
            return false;
        memory[0] = 1;
        memory[size - 1] = 2;
        return memory[0] == 1 && memory[size / 2] == 0 && memory[size - 1] == 2;
    });
}

TEST_CASE(split_shared_mapping)
{
    // The regions refer to different parts of the same VMObject. Writing to a page for the first time updates all of them.
    constexpr size_t size = 4 * PAGE_SIZE;
    auto* memory = static_cast<u8*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    VERIFY(memory != MAP_FAILED);
    EXPECT_EQ(mprotect(memory + PAGE_SIZE, PAGE_SIZE, PROT_READ), 0);

    fork_and_wait([&] {
        memory[0] = 1;
        memory[2 * PAGE_SIZE] = 2;
        memory[3 * PAGE_SIZE] = 3;
        return true;
    });
    EXPECT_EQ(memory[0], 1);
    EXPECT_EQ(memory[PAGE_SIZE], 0);
    EXPECT_EQ(memory[2 * PAGE_SIZE], 2);
    EXPECT_EQ(memory[3 * PAGE_SIZE], 3);
    munmap(memory, size);
}

TEST_CASE(many_regions_with_the_same_vmobject)
{
    // Changing the protection of every other page splits this into many regions. If every one of them
    // needed its own copy of the whole mapping, we would need 16 GiB.
    constexpr size_t page_count = 2048;
    constexpr size_t size = page_count * PAGE_SIZE;
    auto* memory = allocate(size, PROT_READ | PROT_WRITE);
    for (size_t i = 0; i < page_count; ++i)
        memory[i * PAGE_SIZE] = i;
    for (size_t i = 0; i < page_count; i += 2)
        EXPECT_EQ(mprotect(memory + i * PAGE_SIZE, PAGE_SIZE, PROT_READ), 0);

    auto contents_are = [&](u8 offset) {
        for (size_t i = 0; i < page_count; ++i) {
            if (memory[i * PAGE_SIZE] != static_cast<u8>(i + (i % 2 ? offset : 0)))
                return false;
        }
        return true;
    };
    auto add_to_writable_pages = [&](u8 offset) {
        for (size_t i = 1; i < page_count; i += 2)
            memory[i * PAGE_SIZE] += offset;
    };

    fork_and_wait([&] {
        add_to_writable_pages(1);
        pid_t pid = fork();
        if (pid == 0) {
            add_to_writable_pages(1);
            _exit(contents_are(2) ? 0 : 1);
        }
        int status = 0;
        bool grandchild_succeeded = pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        return grandchild_succeeded && contents_are(1);
    });
    EXPECT(contents_are(0));
    add_to_writable_pages(3);
    EXPECT(contents_are(3));
    munmap(memory, size);
}
