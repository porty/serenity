/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/OwnPtr.h>
#include <AK/Span.h>
#include <Kernel/Library/KBuffer.h>
#include <Kernel/Library/UserOrKernelBuffer.h>

namespace Kernel {

// The data that a stream socket received, but nobody has read yet.
//
// Most sockets never have to hold on to much of it, and there can be many thousands of them. So this ring buffer only takes up memory
// (and address space of the kernel, which is even more scarce) once there is something to store, and then only as much as needed.
//
// NOTE: The owner has to provide the locking. Only used_space() and space_for_writing() may be used without it.
class ReceiveBuffer {
    AK_MAKE_NONCOPYABLE(ReceiveBuffer);
    AK_MAKE_NONMOVABLE(ReceiveBuffer);

public:
    static constexpr size_t maximum_capacity = 256 * KiB;

    ReceiveBuffer() = default;

    bool is_empty() const { return m_used == 0; }
    size_t used_space() const { return m_used; }
    size_t space_for_writing() const { return maximum_capacity - m_used; }

    // This either writes everything or nothing.
    ErrorOr<void> write(ReadonlyBytes);
    ErrorOr<size_t> read(UserOrKernelBuffer&, size_t);
    ErrorOr<size_t> peek(UserOrKernelBuffer&, size_t) const;

    void clear();

private:
    static constexpr size_t minimum_capacity = PAGE_SIZE;

    ErrorOr<void> ensure_capacity(size_t);
    // Returns the first part of what is stored at the given offset from the beginning, up to the end of the storage.
    Bytes contiguous_bytes_at(size_t offset) const;

    // The size is always a power of two.
    OwnPtr<KBuffer> m_storage;
    size_t m_head { 0 };
    size_t m_used { 0 };
    // The most we had to store since the buffer was empty.
    size_t m_peak_usage { 0 };
    // How often in a row it became empty without having used much of the storage.
    size_t m_times_mostly_unused { 0 };
};

}
