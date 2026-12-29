/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <LibTest/TestCase.h>
#include <errno.h>
#include <pthread.h>
#include <serenity.h>
#include <unistd.h>

static constexpr int waiter_count = 6;

static u32 s_source;
static u32 s_target;
static Atomic<int> s_woken;

static int requeue(int wake_count, int requeue_count)
{
    // The maximum number of waiters to move is passed instead of a timeout.
    return futex(&s_source, FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG, wake_count, bit_cast<timespec const*>(FlatPtr(requeue_count)), &s_target, 0);
}

static int wake(u32& address, int count)
{
    return futex_wake(&address, count, false);
}

static void expect_woken(int count)
{
    for (int i = 0; i < 2000 && s_woken.load() < count; ++i)
        usleep(1000);
    // Notice it if there are too many.
    usleep(20'000);
    EXPECT_EQ(s_woken.load(), count);
}

static void start_waiters(pthread_t (&threads)[waiter_count])
{
    s_woken = 0;
    for (auto& thread : threads) {
        auto wait = [](void*) -> void* {
            futex_wait(&s_source, 0, nullptr, CLOCK_MONOTONIC, false);
            s_woken.fetch_add(1);
            return nullptr;
        };
        EXPECT_EQ(pthread_create(&thread, nullptr, wait, nullptr), 0);
    }
    usleep(100'000);
    EXPECT_EQ(s_woken.load(), 0);
}

TEST_CASE(requeue_some_waiters)
{
    alarm(20);
    pthread_t threads[waiter_count];
    start_waiters(threads);

    // Wake one waiter, move three and leave two behind.
    EXPECT_EQ(requeue(1, 3), 4);
    expect_woken(1);
    EXPECT_EQ(wake(s_target, waiter_count), 3);
    expect_woken(4);
    EXPECT_EQ(wake(s_source, waiter_count), 2);
    expect_woken(6);

    for (auto thread : threads)
        EXPECT_EQ(pthread_join(thread, nullptr), 0);
}

TEST_CASE(requeue_without_waking)
{
    alarm(20);
    pthread_t threads[waiter_count];
    start_waiters(threads);

    // The second call appends to a queue that has waiters already.
    EXPECT_EQ(requeue(0, 2), 2);
    EXPECT_EQ(requeue(0, waiter_count), 4);
    expect_woken(0);
    EXPECT_EQ(wake(s_source, waiter_count), 0);
    EXPECT_EQ(wake(s_target, waiter_count), 6);
    expect_woken(6);

    for (auto thread : threads)
        EXPECT_EQ(pthread_join(thread, nullptr), 0);
}

TEST_CASE(requeue_in_both_directions)
{
    // Moving waiters back and forth on multiple processors must neither lose any nor deadlock.
    alarm(20);
    pthread_t threads[waiter_count];
    start_waiters(threads);

    static Atomic<bool> s_stop;
    s_stop = false;
    pthread_t movers[2];
    auto forward = [](void*) -> void* {
        while (!s_stop)
            requeue(0, 2);
        return nullptr;
    };
    auto backward = [](void*) -> void* {
        while (!s_stop)
            futex(&s_target, FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG, 0, bit_cast<timespec const*>(FlatPtr(3)), &s_source, 0);
        return nullptr;
    };
    EXPECT_EQ(pthread_create(&movers[0], nullptr, forward, nullptr), 0);
    EXPECT_EQ(pthread_create(&movers[1], nullptr, backward, nullptr), 0);
    sleep(2);
    s_stop = true;
    for (auto thread : movers)
        EXPECT_EQ(pthread_join(thread, nullptr), 0);

    EXPECT_EQ(wake(s_source, waiter_count) + wake(s_target, waiter_count), waiter_count);
    expect_woken(waiter_count);
    for (auto thread : threads)
        EXPECT_EQ(pthread_join(thread, nullptr), 0);
}

TEST_CASE(requeue_waiters_that_time_out)
{
    alarm(20);
    static Atomic<bool> s_stop;
    s_stop = false;
    pthread_t threads[waiter_count];
    auto wait_repeatedly = [](void*) -> void* {
        while (!s_stop) {
            timespec deadline;
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_nsec += 1'000'000;
            if (deadline.tv_nsec >= 1'000'000'000) {
                deadline.tv_nsec -= 1'000'000'000;
                ++deadline.tv_sec;
            }
            futex_wait(&s_source, 0, &deadline, CLOCK_MONOTONIC, false);
        }
        return nullptr;
    };
    for (auto& thread : threads)
        EXPECT_EQ(pthread_create(&thread, nullptr, wait_repeatedly, nullptr), 0);

    time_t end = time(nullptr) + 3;
    while (time(nullptr) < end)
        requeue(0, 2);
    s_stop = true;
    for (auto thread : threads)
        EXPECT_EQ(pthread_join(thread, nullptr), 0);
    EXPECT_EQ(wake(s_source, waiter_count), 0);
    EXPECT_EQ(wake(s_target, waiter_count), 0);
}
