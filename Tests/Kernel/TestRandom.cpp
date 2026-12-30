/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/BuiltinWrappers.h>
#include <AK/ByteBuffer.h>
#include <AK/HashTable.h>
#include <LibTest/TestCase.h>
#include <fcntl.h>
#include <pthread.h>
#include <syscall.h>
#include <unistd.h>

using ReadRandom = void (*)(Bytes);

static void read_with_getrandom(Bytes bytes)
{
    VERIFY(syscall(SC_getrandom, bytes.data(), bytes.size(), 0) == bytes.size());
}

static void read_from_device(Bytes bytes)
{
    int fd = open("/dev/random", O_RDONLY);
    VERIFY(fd >= 0);
    VERIFY(read(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    close(fd);
}

TEST_CASE(fills_exactly_the_buffer)
{
    for (auto read_random : { ReadRandom(read_with_getrandom), ReadRandom(read_from_device) }) {
        for (size_t size : { 0, 1, 31, 32, 33, 64, 65, 1023, 1024, 1025, 5000 }) {
            // Every byte should differ from zero at some point.
            auto seen = MUST(ByteBuffer::create_zeroed(size + 16));
            for (size_t i = 0; i < 16; ++i) {
                auto buffer = MUST(ByteBuffer::create_zeroed(size + 16));
                read_random(buffer.bytes().trim(size));
                for (size_t j = 0; j < buffer.size(); ++j)
                    seen[j] |= buffer[j];
            }
            for (size_t i = 0; i < seen.size(); ++i)
                EXPECT_EQ(seen[i] != 0, i < size);
        }
    }
}

TEST_CASE(looks_random)
{
    constexpr size_t size = 1 * MiB;
    for (auto read_random : { ReadRandom(read_with_getrandom), ReadRandom(read_from_device) }) {
        auto buffer = MUST(ByteBuffer::create_zeroed(size));
        read_random(buffer);

        // Both limits are about ten standard deviations away from the expected value.
        size_t bits = 0;
        Array<size_t, 256> counts {};
        for (auto byte : buffer.bytes()) {
            bits += popcount(byte);
            counts[byte]++;
        }
        EXPECT(bits > size * 4 - 14'500);
        EXPECT(bits < size * 4 + 14'500);
        for (auto count : counts) {
            EXPECT(count > 4096 - 640);
            EXPECT(count < 4096 + 640);
        }

        HashTable<u64> values;
        for (size_t i = 0; i < size; i += sizeof(u64)) {
            u64 value;
            memcpy(&value, buffer.data() + i, sizeof(value));
            values.set(value);
        }
        EXPECT_EQ(values.size(), size / sizeof(u64));
    }
}

TEST_CASE(threads_get_different_values)
{
    constexpr size_t values_per_thread = 20'000;
    Array<Vector<u64>, 4> results;
    Array<pthread_t, 4> threads;
    for (size_t i = 0; i < threads.size(); ++i) {
        VERIFY(pthread_create(&threads[i], nullptr, [](void* argument) -> void* {
            auto& values = *static_cast<Vector<u64>*>(argument);
            for (size_t i = 0; i < values_per_thread; ++i) {
                u64 value = 0;
                read_with_getrandom({ &value, sizeof(value) });
                values.append(value);
            }
            return nullptr;
        }, &results[i]) == 0);
    }
    for (auto thread : threads)
        VERIFY(pthread_join(thread, nullptr) == 0);

    HashTable<u64> all_values;
    for (auto const& values : results) {
        for (auto value : values)
            all_values.set(value);
    }
    EXPECT_EQ(all_values.size(), values_per_thread * threads.size());
}
