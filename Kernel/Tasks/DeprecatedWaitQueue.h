/*
 * Copyright (c) 2020, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Atomic.h>
#include <Kernel/Locking/Spinlock.h>
#include <Kernel/Tasks/Thread.h>

namespace Kernel {

class DeprecatedWaitQueue final : public Thread::BlockerSet {
public:
    u32 wake_one();
    u32 wake_n(u32 wake_count);
    u32 wake_all();

    template<class... Args>
    Thread::BlockResult wait_on(Thread::BlockTimeout const& timeout, Args&&... args)
    {
        return Thread::current()->block<Thread::DeprecatedWaitQueueBlocker>(timeout, *this, forward<Args>(args)...);
    }

    template<class... Args>
    void wait_forever(Args&&... args)
    {
        (void)Thread::current()->block<Thread::DeprecatedWaitQueueBlocker>({}, *this, forward<Args>(args)...);
    }

    // Neither signals nor timeouts end this wait. The thread being killed does, so callers have to check their condition in a loop.
    void wait_uninterruptibly(StringView block_reason)
    {
        (void)Thread::current()->block<Thread::DeprecatedWaitQueueBlocker>({}, *this, block_reason, Thread::DeprecatedWaitQueueBlocker::Interruptible::No);
    }

protected:
    virtual bool should_add_blocker(Thread::Blocker& b, void*) override;

private:
    bool m_wake_requested { false };
};

}
