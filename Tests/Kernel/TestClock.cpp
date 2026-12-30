/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibTest/TestCase.h>
#include <LibThreading/Thread.h>
#include <syscall.h>
#include <time.h>

static i64 nanoseconds(timespec const& ts)
{
    return ts.tv_sec * 1'000'000'000ll + ts.tv_nsec;
}

static i64 libc_time(clockid_t clock)
{
    timespec ts {};
    VERIFY(clock_gettime(clock, &ts) == 0);
    VERIFY(ts.tv_nsec >= 0 && ts.tv_nsec < 1'000'000'000);
    return nanoseconds(ts);
}

static i64 kernel_time(clockid_t clock)
{
    timespec ts {};
    VERIFY(syscall(SC_clock_gettime, clock, &ts) == 0);
    VERIFY(ts.tv_nsec >= 0 && ts.tv_nsec < 1'000'000'000);
    return nanoseconds(ts);
}

// LibC can read these clocks without a system call, but there must not be a difference between both ways.
TEST_CASE(libc_and_kernel_agree)
{
    for (auto clock : { CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW }) {
        // This has to include many timer interrupts.
        auto end = kernel_time(clock) + 500'000'000;
        size_t went_backwards = 0;
        i64 last = 0;
        while (last < end) {
            for (auto now : { kernel_time(clock), libc_time(clock) }) {
                if (now < last)
                    went_backwards++;
                last = now;
            }
        }
        EXPECT_EQ(went_backwards, 0u);
        EXPECT(last < end + 1'000'000'000);
    }
}

TEST_CASE(monotonic_across_threads)
{
    Atomic<i64> latest { 0 };
    Atomic<size_t> went_backwards { 0 };
    auto end = libc_time(CLOCK_MONOTONIC) + 500'000'000;

    Vector<NonnullRefPtr<Threading::Thread>> threads;
    for (size_t i = 0; i < 4; i++) {
        auto thread = Threading::Thread::construct([&, i]() -> intptr_t {
            for (size_t iteration = i;; iteration++) {
                // Everything that another thread published happened before we read the clock.
                auto seen = latest.load();
                auto now = iteration % 2 == 0 ? libc_time(CLOCK_MONOTONIC) : kernel_time(CLOCK_MONOTONIC);
                if (now < seen)
                    went_backwards++;
                while (seen < now && !latest.compare_exchange_strong(seen, now)) { }
                if (now >= end)
                    return 0;
            }
        });
        thread->start();
        threads.append(move(thread));
    }
    for (auto& thread : threads)
        MUST(thread->join());

    EXPECT_EQ(went_backwards.load(), 0u);
}

TEST_CASE(sleep_takes_long_enough)
{
    auto start = libc_time(CLOCK_MONOTONIC);
    timespec duration { 0, 100'000'000 };
    EXPECT_EQ(clock_nanosleep(CLOCK_MONOTONIC, 0, &duration, nullptr), 0);
    // The kernel wakes us up based on the time of the last timer interrupt, so allow for one of those.
    EXPECT(libc_time(CLOCK_MONOTONIC) - start >= 100'000'000 - 10'000'000);
}

TEST_CASE(resolution)
{
    timespec resolution {};
    EXPECT_EQ(clock_getres(CLOCK_MONOTONIC, &resolution), 0);
    EXPECT(nanoseconds(resolution) > 0);
}

TEST_CASE(invalid_arguments)
{
    errno = 0;
    EXPECT_EQ(clock_gettime(CLOCK_MONOTONIC, nullptr), -1);
    EXPECT_EQ(errno, EFAULT);

    timespec ts {};
    errno = 0;
    EXPECT_EQ(clock_gettime(CLOCK_ID_COUNT, &ts), -1);
    EXPECT_EQ(errno, EINVAL);
}
