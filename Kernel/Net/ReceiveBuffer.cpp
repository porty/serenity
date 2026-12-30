/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/BuiltinWrappers.h>
#include <Kernel/Net/ReceiveBuffer.h>

namespace Kernel {

Bytes ReceiveBuffer::contiguous_bytes_at(size_t offset) const
{
    auto capacity = m_storage->size();
    auto position = (m_head + offset) & (capacity - 1);
    return { m_storage->data() + position, capacity - position };
}

ErrorOr<void> ReceiveBuffer::ensure_capacity(size_t needed)
{
    VERIFY(needed <= maximum_capacity);
    if (m_storage && m_storage->size() >= needed)
        return {};

    size_t capacity = minimum_capacity;
    while (capacity < needed)
        capacity *= 2;

    // We are about to fill at least half of this.
    auto storage = TRY(KBuffer::try_create_with_size("Socket receive buffer"sv, capacity, Memory::Region::Access::ReadWrite, AllocationStrategy::AllocateNow));
    if (m_used > 0) {
        auto contents = storage->as_kernel_buffer();
        auto copied = TRY(peek(contents, m_used));
        VERIFY(copied == m_used);
    }
    m_storage = move(storage);
    m_head = 0;
    return {};
}

ErrorOr<void> ReceiveBuffer::write(ReadonlyBytes data)
{
    if (data.is_empty())
        return {};
    if (data.size() > space_for_writing())
        return ENOBUFS;
    TRY(ensure_capacity(m_used + data.size()));

    auto first_part = contiguous_bytes_at(m_used);
    auto first_size = min(first_part.size(), data.size());
    memcpy(first_part.data(), data.data(), first_size);
    if (first_size < data.size())
        memcpy(m_storage->data(), data.data() + first_size, data.size() - first_size);

    m_used += data.size();
    m_peak_usage = max(m_peak_usage, m_used);
    return {};
}

ErrorOr<size_t> ReceiveBuffer::peek(UserOrKernelBuffer& destination, size_t size) const
{
    size = min(size, m_used);
    if (size == 0)
        return 0;

    auto first_part = contiguous_bytes_at(0);
    auto first_size = min(first_part.size(), size);
    TRY(destination.write(first_part.data(), first_size));
    if (first_size < size)
        TRY(destination.write(m_storage->data(), first_size, size - first_size));
    return size;
}

ErrorOr<size_t> ReceiveBuffer::read(UserOrKernelBuffer& destination, size_t size)
{
    auto nread = TRY(peek(destination, size));
    if (nread == 0)
        return 0;

    m_head = (m_head + nread) & (m_storage->size() - 1);
    m_used -= nread;
    if (m_used == 0) {
        // Allocating memory over and over again would slow down transferring lots of data. So only give it back if we haven't needed
        // most of it for a while.
        if (m_storage->size() > minimum_capacity && m_peak_usage <= m_storage->size() / 8)
            ++m_times_mostly_unused;
        else
            m_times_mostly_unused = 0;
        if (m_times_mostly_unused >= 16) {
            m_storage = nullptr;
            m_times_mostly_unused = 0;
        }
        m_head = 0;
        m_peak_usage = 0;
    }
    return nread;
}

void ReceiveBuffer::clear()
{
    m_storage = nullptr;
    m_head = 0;
    m_used = 0;
    m_peak_usage = 0;
    m_times_mostly_unused = 0;
}

}
