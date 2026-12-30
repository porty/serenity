/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/NonnullRefPtr.h>
#include <Kernel/Time/TimeSource.h>
#include <LibTest/TestCase.h>

class TestTimeSource final : public Kernel::TimeSource {
public:
    explicit TestTimeSource(CounterSize size)
        : TimeSource(size)
    {
    }

    virtual StringView model() const override { return "TestTimeSource"sv; }
    virtual Kernel::HardwareTimerType timer_type() const override { return Kernel::HardwareTimerType::HighPrecisionEventTimer; }
    virtual size_t frequency() const override { return counter_frequency; }
    virtual u64 read_counter_raw() const override { return counter; }

    u64 counter { 0 };
    size_t counter_frequency { 1000 };
};

TEST_CASE(repeated_reads_across_32_bit_wrap)
{
    auto source = adopt_ref(*new TestTimeSource(Kernel::TimeSource::CounterSize::Bits32));
    u64 seconds = 0;
    u64 ticks = 0;

    source->counter = 0xffff'fffe;
    source->update_time(seconds, ticks, false);

    source->counter = 1;
    EXPECT_EQ(source->read_counter(), 0x1'0000'0001ull);
    EXPECT_EQ(source->read_counter(), 0x1'0000'0001ull);

    auto query_seconds = seconds;
    auto query_ticks = ticks;
    EXPECT_EQ(source->update_time(query_seconds, query_ticks, true), 3'000'000ull);
    query_seconds = seconds;
    query_ticks = ticks;
    EXPECT_EQ(source->update_time(query_seconds, query_ticks, true), 3'000'000ull);
    EXPECT_EQ(source->update_time(seconds, ticks, false), 3'000'000ull);

    source->counter = 4;
    EXPECT_EQ(source->read_counter(), 0x1'0000'0004ull);
    EXPECT_EQ(source->update_time(seconds, ticks, false), 3'000'000ull);

    source->counter = 0xffff'ffff;
    source->update_time(seconds, ticks, false);
    source->counter = 0;
    EXPECT_EQ(source->read_counter(), 0x2'0000'0000ull);
    EXPECT_EQ(source->read_counter(), 0x2'0000'0000ull);
    EXPECT_EQ(source->update_time(seconds, ticks, false), 1'000'000ull);
}

TEST_CASE(repeated_reads_across_64_bit_wrap)
{
    auto source = adopt_ref(*new TestTimeSource(Kernel::TimeSource::CounterSize::Bits64));
    u64 seconds = 0;
    u64 ticks = 0;

    source->counter = 0xffff'ffff'ffff'fffeull;
    source->update_time(seconds, ticks, false);
    seconds = 10;
    ticks = 998;

    source->counter = 1;
    EXPECT_EQ(source->read_counter(), 1ull);
    EXPECT_EQ(source->read_counter(), 1ull);

    auto query_seconds = seconds;
    auto query_ticks = ticks;
    EXPECT_EQ(source->update_time(query_seconds, query_ticks, true), 3'000'000ull);
    EXPECT_EQ(query_seconds, 11ull);
    EXPECT_EQ(query_ticks, 1ull);
    query_seconds = seconds;
    query_ticks = ticks;
    EXPECT_EQ(source->update_time(query_seconds, query_ticks, true), 3'000'000ull);
    EXPECT_EQ(query_seconds, 11ull);
    EXPECT_EQ(query_ticks, 1ull);
    EXPECT_EQ(source->update_time(seconds, ticks, false), 3'000'000ull);
    EXPECT_EQ(seconds, 11ull);
    EXPECT_EQ(ticks, 1ull);

    source->counter = 4;
    EXPECT_EQ(source->update_time(seconds, ticks, false), 3'000'000ull);
    EXPECT_EQ(seconds, 11ull);
    EXPECT_EQ(ticks, 4ull);
}

TEST_CASE(counter_faster_than_32_bits)
{
    auto source = adopt_ref(*new TestTimeSource(Kernel::TimeSource::CounterSize::Bits64));
    source->counter_frequency = 5'000'000'000;
    u64 seconds = 0;
    u64 ticks = 0;

    source->counter = 4'999'999'999;
    EXPECT_EQ(source->update_time(seconds, ticks, false), 999'999'999ull);
    EXPECT_EQ(seconds, 0ull);
    EXPECT_EQ(ticks, 4'999'999'999ull);

    source->counter = 5'000'000'001;
    source->update_time(seconds, ticks, false);
    EXPECT_EQ(seconds, 1ull);
    EXPECT_EQ(ticks, 1ull);

    // A long time without an update
    source->counter += 100 * source->counter_frequency;
    EXPECT_EQ(source->update_time(seconds, ticks, false), 100'000'000'000ull);
    EXPECT_EQ(seconds, 101ull);
    EXPECT_EQ(ticks, 1ull);
}

TEST_CASE(counter_slightly_behind)
{
    auto source = adopt_ref(*new TestTimeSource(Kernel::TimeSource::CounterSize::Bits64));
    u64 seconds = 0;
    u64 ticks = 0;

    source->counter = 5'010;
    source->update_time(seconds, ticks, false);

    source->counter = 5'007;
    auto query_seconds = seconds;
    auto query_ticks = ticks;
    EXPECT_EQ(source->update_time(query_seconds, query_ticks, true), 0ull);
    EXPECT_EQ(query_seconds, 5ull);
    EXPECT_EQ(query_ticks, 10ull);

    // An update must not count the same ticks twice either.
    EXPECT_EQ(source->update_time(seconds, ticks, false), 0ull);
    source->counter = 5'012;
    EXPECT_EQ(source->update_time(seconds, ticks, false), 2'000'000ull);
    EXPECT_EQ(seconds, 5ull);
    EXPECT_EQ(ticks, 12ull);
}
