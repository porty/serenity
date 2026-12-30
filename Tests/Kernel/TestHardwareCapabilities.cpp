/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Platform.h>
#include <AK/Types.h>
#include <LibTest/TestCase.h>
#include <arm_neon.h>
#include <signal.h>
#include <sys/auxv.h>

VALIDATE_IS_AARCH64()

// Every test executes an instruction of an advertised feature. The process dies with SIGILL if it doesn't actually work.

static bool has_capability(u64 capability)
{
    if ((static_cast<u64>(getauxval(AT_HWCAP)) & capability) != 0)
        return true;
    warnln("Skipping, the CPU does not support this");
    return false;
}

TEST_CASE(baseline)
{
    auto capabilities = static_cast<u64>(getauxval(AT_HWCAP));
    outln("AT_HWCAP: {:#x}", capabilities);
    EXPECT((capabilities & HWCAP_FP) != 0);
    EXPECT((capabilities & HWCAP_ASIMD) != 0);

    // These include each other.
    if (capabilities & HWCAP_PMULL)
        EXPECT((capabilities & HWCAP_AES) != 0);
    if (capabilities & HWCAP_SHA512)
        EXPECT((capabilities & HWCAP_SHA2) != 0);
}

TEST_CASE(aes)
{
    if (!has_capability(HWCAP_AES))
        return;
    auto state = vdupq_n_u8(0);
    asm volatile(".arch_extension aes\n"
                 "aese %0.16b, %1.16b"
        : "+w"(state)
        : "w"(vdupq_n_u8(0)));
    EXPECT_EQ(vminvq_u8(state), 0x63);
    EXPECT_EQ(vmaxvq_u8(state), 0x63);
}

TEST_CASE(pmull)
{
    if (!has_capability(HWCAP_PMULL))
        return;
    uint64x2_t result;
    asm volatile(".arch_extension aes\n"
                 "pmull %0.1q, %1.1d, %1.1d"
        : "=w"(result)
        : "w"(vdupq_n_u64(3)));
    EXPECT_EQ(vgetq_lane_u64(result, 0), 5u);
}

TEST_CASE(sha1)
{
    if (!has_capability(HWCAP_SHA1))
        return;
    auto value = vdupq_n_u32(1);
    asm volatile(".arch_extension sha2\n"
                 "sha1h %s0, %s0"
        : "+w"(value));
    EXPECT_EQ(vgetq_lane_u32(value, 0), 1u << 30);
}

TEST_CASE(sha256)
{
    if (!has_capability(HWCAP_SHA2))
        return;
    auto schedule = vsetq_lane_u32(1, vdupq_n_u32(0), 0);
    asm volatile(".arch_extension sha2\n"
                 "sha256su0 %0.4s, %1.4s"
        : "+w"(schedule)
        : "w"(vdupq_n_u32(0)));
    EXPECT_EQ(vgetq_lane_u32(schedule, 0), 1u);
    EXPECT_EQ(vgetq_lane_u32(schedule, 1), 0u);
}

TEST_CASE(sha512)
{
    if (!has_capability(HWCAP_SHA512))
        return;
    auto schedule = vsetq_lane_u64(1, vdupq_n_u64(0), 0);
    asm volatile(".arch armv8.2-a+sha3\n"
                 "sha512su0 %0.2d, %1.2d"
        : "+w"(schedule)
        : "w"(vdupq_n_u64(0)));
    EXPECT_EQ(vgetq_lane_u64(schedule, 0), 1u);
    EXPECT_EQ(vgetq_lane_u64(schedule, 1), 0u);
}

TEST_CASE(sha3)
{
    if (!has_capability(HWCAP_SHA3))
        return;
    uint8x16_t result;
    asm volatile(".arch armv8.2-a+sha3\n"
                 "eor3 %0.16b, %1.16b, %2.16b, %3.16b"
        : "=w"(result)
        : "w"(vdupq_n_u8(1)), "w"(vdupq_n_u8(2)), "w"(vdupq_n_u8(4)));
    EXPECT_EQ(vminvq_u8(result), 7);
}

TEST_CASE(crc32)
{
    if (!has_capability(HWCAP_CRC32))
        return;
    u32 crc = 0;
    asm volatile(".arch_extension crc\n"
                 "crc32b %w0, %w0, %w1"
        : "+r"(crc)
        : "r"(0x80));
    EXPECT_EQ(crc, 0xedb88320u);
}

TEST_CASE(atomics)
{
    if (!has_capability(HWCAP_ATOMICS))
        return;
    u64 value = 40;
    u64 previous = 0;
    asm volatile(".arch_extension lse\n"
                 "ldaddal %2, %0, %1"
        : "=r"(previous), "+Q"(value)
        : "r"(static_cast<u64>(2)));
    EXPECT_EQ(previous, 40u);
    EXPECT_EQ(value, 42u);
}

TEST_CASE(dot_product)
{
    if (!has_capability(HWCAP_ASIMDDP))
        return;
    auto sum = vdupq_n_u32(0);
    asm volatile(".arch armv8.2-a+dotprod\n"
                 "udot %0.4s, %1.16b, %2.16b"
        : "+w"(sum)
        : "w"(vdupq_n_u8(1)), "w"(vdupq_n_u8(2)));
    EXPECT_EQ(vminvq_u32(sum), 8u);
}

TEST_CASE(speculation_barrier)
{
    if (!has_capability(HWCAP_SB))
        return;
    asm volatile(".inst 0xd50330ff"); // sb
}

static constexpr u64 dit_bit = 1ull << 24;

static u64 read_dit()
{
    u64 value;
    asm volatile("mrs %0, s3_3_c4_c2_5" : "=r"(value));
    return value;
}

static void write_dit(u64 value)
{
    asm volatile("msr s3_3_c4_c2_5, %0" ::"r"(value));
}

TEST_CASE(data_independent_timing_survives_signals)
{
    if (!has_capability(HWCAP_DIT))
        return;

    auto old_handler = signal(SIGUSR1, [](int) { write_dit(0); });
    EXPECT_NE(old_handler, SIG_ERR);
    write_dit(dit_bit);
    EXPECT_EQ(read_dit(), dit_bit);
    raise(SIGUSR1);
    EXPECT_EQ(read_dit(), dit_bit);
    write_dit(0);
    signal(SIGUSR1, old_handler);
}
