/*
 * Copyright (c) 2018-2020, Andreas Kling <kling@serenityos.org>
 * Copyright (c) 2020, Peter Elliott <pelliott@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Array.h>
#include <AK/Assertions.h>
#include <AK/Memory.h>
#include <AK/ScopeGuard.h>
#include <AK/Span.h>
#include <AK/Types.h>
#include <Kernel/Arch/Processor.h>
#include <Kernel/Library/StdLib.h>
#include <Kernel/Locking/Mutex.h>
#include <Kernel/Tasks/DeprecatedWaitQueue.h>
#include <LibCrypto/Cipher/ChaCha20.h>
#include <LibCrypto/Hash/SHA2.h>

namespace Kernel {

// This is Fortuna with ChaCha20 as the generator, since that is a lot faster than AES without special instructions, and doesn't have
// lookup tables that leak information through the cache.
template<typename HashT>
class FortunaPRNG {
public:
    constexpr static size_t pool_count = 32;
    constexpr static size_t reseed_threshold = 16;
    constexpr static size_t key_size = 32;

    using CipherType = Crypto::Cipher::ChaCha20;
    using HashType = HashT;
    using DigestType = typename HashT::DigestType;
    static_assert(HashT::digest_size() == key_size);

    bool get_random_bytes(Bytes buffer)
    {
        // The generator never uses a key twice, so it doesn't need a nonce. For every request, the first block of the key stream
        // provides the next key, so that nobody can find out about previous results from the current state.
        struct {
            Array<u8, key_size> next_key;
            Array<u8, key_size> output;
        } block;
        static_assert(sizeof(block) == 64);
        ScopeGuard erase_block = [&] { secure_zero(&block, sizeof(block)); };

        {
            SpinlockLocker lock(m_lock);
            if (!is_ready())
                return false;
            if (m_p0_len >= reseed_threshold)
                reseed();
            VERIFY(is_seeded());

            generate(m_key, { &block, sizeof(block) });
            m_key = block.next_key;
        }

        // The rest of that block is ours alone. It's either enough already, or becomes the key for the actual output.
        // This way nobody has to wait for us if there is a lot to do.
        if (buffer.size() <= block.output.size())
            block.output.span().trim(buffer.size()).copy_to(buffer);
        else
            generate(block.output, buffer);
        return true;
    }

    template<typename T>
    void add_random_event(T const& event_data, size_t pool)
    {
        pool %= pool_count;
        if (pool == 0) {
            m_p0_len++;
        }
        m_pools[pool].update(reinterpret_cast<u8 const*>(&event_data), sizeof(T));
    }

    // For data that is known to be random already. The first reseed uses all of the pools.
    void add_seed(ReadonlyBytes seed) { m_pools[0].update(seed); }

    [[nodiscard]] bool is_seeded() const
    {
        return m_reseed_number > 0;
    }

    [[nodiscard]] bool is_ready() const
    {
        VERIFY(m_lock.is_locked());
        return is_seeded() || m_p0_len >= reseed_threshold;
    }

    Spinlock<LockRank::None>& get_lock() { return m_lock; }

private:
    static void generate(ReadonlyBytes key, Bytes output)
    {
        // The block counter has 32 bits.
        VERIFY(output.size() / 64 < NumericLimits<u32>::max());
        static constexpr Array<u8, 12> nonce {};
        CipherType cipher(key, nonce);
        cipher.key_stream(output);
        secure_zero(&cipher, sizeof(cipher));
    }

    void reseed()
    {
        HashType new_key;
        new_key.update(m_key.span());
        for (size_t i = 0; i < pool_count; ++i) {
            if (m_reseed_number % (1u << i) == 0) {
                DigestType digest = m_pools[i].digest();
                new_key.update(digest.immutable_data(), digest.data_length());
                secure_zero(&digest, sizeof(digest));
            }
        }
        DigestType digest = new_key.digest();
        digest.bytes().copy_to(m_key);
        secure_zero(&digest, sizeof(digest));
        // This still has the previous key in its buffer.
        secure_zero(&new_key, sizeof(new_key));

        m_reseed_number++;
        m_p0_len = 0;
    }

    size_t m_reseed_number { 0 };
    size_t m_p0_len { 0 };
    Array<u8, key_size> m_key {};
    HashType m_pools[pool_count];
    Spinlock<LockRank::None> m_lock {};
};

class KernelRng : public FortunaPRNG<Crypto::Hash::SHA256> {

public:
    KernelRng();
    static KernelRng& the();

    void wait_for_entropy();

    void wake_if_ready();

private:
    DeprecatedWaitQueue m_seed_queue;
};

class EntropySource {
    template<typename T>
    struct Event {
        u64 timestamp;
        size_t source;
        T event_data;
    };

public:
    enum class Static : size_t {
        Interrupts,
        MaxHardcodedSourceIndex,
    };

    EntropySource()
        : m_source(next_source++)
    {
    }

    EntropySource(Static hardcoded_source)
        : m_source(static_cast<size_t>(hardcoded_source))
    {
    }

    template<typename T>
    void add_random_event(T const& event_data)
    {
        auto& kernel_rng = KernelRng::the();
        SpinlockLocker lock(kernel_rng.get_lock());

        u64 timestamp = 0;
        auto maybe_cycle_count = Processor::read_cycle_count();
        if (maybe_cycle_count.has_value())
            timestamp = maybe_cycle_count.release_value();
        else
            timestamp = static_cast<u64>(TimeManagement::now().milliseconds_since_epoch());

        // We don't lock this because on the off chance a pool is corrupted, entropy isn't lost.
        Event<T> event = { timestamp, m_source, event_data };
        kernel_rng.add_random_event(event, m_pool);
        m_pool++;
        kernel_rng.wake_if_ready();
    }

private:
    static size_t next_source;
    size_t m_pool { 0 };
    size_t m_source;
};

// NOTE: These API's are primarily about expressing intent/needs in the calling code.
//       The only difference is that get_fast_random is guaranteed not to block.

void get_fast_random_bytes(Bytes);
bool get_good_random_bytes(Bytes bytes, bool allow_wait = true, bool fallback_to_fast = true);

template<typename T>
inline T get_fast_random()
{
    T value;
    Bytes bytes { reinterpret_cast<u8*>(&value), sizeof(T) };
    get_fast_random_bytes(bytes);
    return value;
}

template<typename T>
inline T get_good_random()
{
    T value;
    Bytes bytes { reinterpret_cast<u8*>(&value), sizeof(T) };
    get_good_random_bytes(bytes);
    return value;
}

}
