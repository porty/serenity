/*
 * Copyright (c) 2021, Andreas Kling <kling@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Fences.h>
#include <AK/Platform.h>
#include <AK/Types.h>

#ifdef KERNEL
#    include <Kernel/UnixTypes.h>
#else
#    include <time.h>
#endif

namespace Kernel {

inline bool time_page_supports(clockid_t clock_id)
{
    return clock_id == CLOCK_REALTIME_COARSE || clock_id == CLOCK_MONOTONIC_COARSE;
}

// A hardware counter that userspace can read without a system call.
enum class TimePageCounter : u32 {
    None = 0,
    X86TSC = 1,
    ARMv8VirtualCounter = 2,
};

// Everything between update1 and update2, and the precise clock behind them, changes on every timer interrupt.
// Readers have to retry if update1 before and update2 after reading differ.
struct TimePage {
    u32 volatile update1;
    struct timespec clocks[CLOCK_ID_COUNT];
    u32 volatile update2;

    // The state of the precise monotonic clock at the last timer interrupt. Unlike the clocks above, reading it involves reading the
    // counter. This comes after update2, so that programs that are linked statically see TimePageCounter::None on older kernels.
    TimePageCounter counter;
    u64 counter_last_read;
    u64 seconds_since_boot;
    u64 ticks_this_second;
    u64 counter_frequency;
};

// Other runtimes, such as Go's, hardcode this layout.
static_assert(__builtin_offsetof(TimePage, clocks) == 8);
static_assert(__builtin_offsetof(TimePage, update2) == 88);
static_assert(__builtin_offsetof(TimePage, counter) == 92);
static_assert(__builtin_offsetof(TimePage, counter_last_read) == 96);
static_assert(__builtin_offsetof(TimePage, counter_frequency) == 120);

#ifndef KERNEL
inline bool time_page_read_counter(TimePageCounter counter, u64& value)
{
#    if ARCH(X86_64)
    if (counter == TimePageCounter::X86TSC) {
        u32 low;
        u32 high;
        // The fence keeps the CPU from reading the counter before earlier instructions finish.
        asm volatile("lfence\nrdtsc"
            : "=a"(low), "=d"(high)
            :
            : "memory");
        value = (static_cast<u64>(high) << 32) | low;
        return true;
    }
#    elif ARCH(AARCH64)
    if (counter == TimePageCounter::ARMv8VirtualCounter) {
        asm volatile("isb\nmrs %0, cntvct_el0"
            : "=r"(value)
            :
            : "memory");
        return true;
    }
#    endif
    (void)counter;
    (void)value;
    return false;
}

// Returns false if the clock can only be read with a system call.
// NOTE: This has to match TimeSource::update_time() and TimeManagement::monotonic_time(), since programs may compare the results.
inline bool time_page_read_monotonic(TimePage const& page, struct timespec& ts)
{
    u32 update_iteration;
    u64 seconds;
    u64 ticks;
    u64 frequency;
    do {
        update_iteration = page.update1;
        atomic_thread_fence(AK::MemoryOrder::memory_order_acquire);

        u64 now;
        if (!time_page_read_counter(page.counter, now))
            return false;

        // Another CPU's counter can be slightly ahead of ours.
        auto delta = static_cast<i64>(now - page.counter_last_read);
        seconds = page.seconds_since_boot;
        ticks = page.ticks_this_second + (delta > 0 ? delta : 0);
        frequency = page.counter_frequency;

        atomic_thread_fence(AK::MemoryOrder::memory_order_acquire);
    } while (update_iteration != page.update2);

    ts.tv_sec = seconds + ticks / frequency;
    ts.tv_nsec = (ticks % frequency) * 1'000'000'000ull / frequency;
    return true;
}
#endif

}
