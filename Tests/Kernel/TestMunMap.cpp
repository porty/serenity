/*
 * Copyright (c) 2021, Brian Gianforcaro <bgianf@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

TEST_CASE(munmap_zero_page)
{
    // munmap of the unmapped zero page should always "succeed".
    auto res = munmap(0x0, 0xF);
    EXPECT_EQ(res, 0);
}

// Creates a 6-page mapping directly followed by a 2-page mapping. The last 4 pages then span both mappings,
// and the part of the first mapping outside of that range is exactly as large as the range itself.
static u8* map_adjacent_regions(size_t page_size)
{
    auto* base = static_cast<u8*>(mmap(nullptr, 8 * page_size, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(base != MAP_FAILED);
    VERIFY(mmap(base, 6 * page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == base);
    VERIFY(mmap(base + 6 * page_size, 2 * page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == base + 6 * page_size);
    return base;
}

TEST_CASE(munmap_range_spanning_adjacent_regions)
{
    auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* base = map_adjacent_regions(page_size);
    auto* range = base + 4 * page_size;

    EXPECT_EQ(munmap(range, 4 * page_size), 0);

    // This only succeeds if the whole range has been unmapped.
    auto* result = mmap(range, 4 * page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
    EXPECT_EQ(result, range);
    EXPECT_EQ(munmap(base, 8 * page_size), 0);
}

TEST_CASE(mmap_fixed_over_range_spanning_adjacent_regions)
{
    auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* base = map_adjacent_regions(page_size);
    auto* range = base + 4 * page_size;

    auto* result = mmap(range, 4 * page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
    EXPECT_EQ(result, range);
    if (result == range) {
        for (size_t i = 0; i < 8; ++i)
            base[i * page_size] = 1;
    }
    EXPECT_EQ(munmap(base, 8 * page_size), 0);
}

TEST_CASE(mprotect_range_spanning_adjacent_regions)
{
    auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* base = map_adjacent_regions(page_size);

    EXPECT_EQ(mprotect(base + 4 * page_size, 4 * page_size, PROT_READ), 0);
    EXPECT_EQ(munmap(base, 8 * page_size), 0);
}

TEST_CASE(munmap_range_starting_below_the_first_region)
{
    auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    // Nothing else is mapped this low, so there is no region at or below the start of the range.
    auto* page = reinterpret_cast<u8*>(0x200000);
    VERIFY(mmap(page, page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0) == page);

    EXPECT_EQ(munmap(page - page_size, 2 * page_size), 0);

    // This only succeeds if the page has been unmapped.
    auto* result = mmap(page, page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
    EXPECT_EQ(result, page);
    EXPECT_EQ(munmap(page, page_size), 0);
}
