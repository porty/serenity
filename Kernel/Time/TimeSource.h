/*
 * Copyright (c) 2026, Undefine <undefine@undefine.pl>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/StringView.h>
#include <AK/Types.h>
#include <Kernel/API/TimePage.h>
#include <Kernel/Time/HardwareTimerType.h>
#include <Kernel/Time/TimeDeviceBase.h>

namespace Kernel {

class TimeSource : public virtual TimeDeviceBase {
public:
    enum class CounterSize {
        Bits32,
        Bits64,
    };

    TimeSource(CounterSize size)
        : m_counter_size(size)
    {
    }

    virtual u64 read_counter_raw() const = 0;
    u64 read_counter();

    // Like read_counter(), but the CPU may read the counter a few instructions early or late, which is faster.
    virtual u64 read_counter_unordered() { return read_counter(); }

    u64 update_time(u64& seconds_since_boot, u64& ticks_this_second, bool query_only);

    u64 counter_last_read() const { return m_counter_last_read; }

    // The counter that programs can read to get the same value as read_counter(), if there is one.
    // NOTE: Such time sources must not use add_drift(), since programs don't know about it.
    virtual TimePageCounter userspace_counter() const { return TimePageCounter::None; }

protected:
    CounterSize counter_size() const { return m_counter_size; }

    void clear_counter_last_read() { m_counter_last_read = 0; }

    void add_drift(u64 drift);

private:
    CounterSize m_counter_size {};

    u64 m_counter_last_read { 0 };
    u64 m_counter_drift { 0 };
};

}
