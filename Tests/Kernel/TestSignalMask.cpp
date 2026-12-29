/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t fork_child_blocking_all_signals()
{
    pid_t pid = fork();
    VERIFY(pid != -1);
    if (pid == 0) {
        sigset_t all;
        sigfillset(&all);
        sigprocmask(SIG_SETMASK, &all, nullptr);
        // Exit eventually in case the signals don't work.
        for (size_t i = 0; i < 2000; ++i)
            usleep(1000);
        _exit(0);
    }
    usleep(100'000);
    return pid;
}

TEST_CASE(sigkill_can_not_be_blocked)
{
    pid_t pid = fork_child_blocking_all_signals();
    EXPECT_EQ(kill(pid, SIGKILL), 0);

    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGKILL);
}

TEST_CASE(unblockable_signals_are_not_reported_as_blocked)
{
    sigset_t all;
    sigset_t old_set;
    sigset_t new_set;
    sigfillset(&all);
    EXPECT_EQ(sigprocmask(SIG_BLOCK, &all, &old_set), 0);
    EXPECT_EQ(sigprocmask(SIG_SETMASK, &old_set, &new_set), 0);
    EXPECT(!sigismember(&new_set, SIGKILL));
    EXPECT(!sigismember(&new_set, SIGSTOP));
    EXPECT(sigismember(&new_set, SIGUSR1));
}

TEST_CASE(new_thread_inherits_signal_mask)
{
    sigset_t set;
    sigset_t old_set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    EXPECT_EQ(pthread_sigmask(SIG_BLOCK, &set, &old_set), 0);

    pthread_t thread;
    sigset_t thread_set {};
    auto store_signal_mask = [](void* argument) -> void* {
        pthread_sigmask(SIG_SETMASK, nullptr, static_cast<sigset_t*>(argument));
        return nullptr;
    };
    EXPECT_EQ(pthread_create(&thread, nullptr, store_signal_mask, &thread_set), 0);
    EXPECT_EQ(pthread_join(thread, nullptr), 0);

    EXPECT(sigismember(&thread_set, SIGUSR1));
    EXPECT(!sigismember(&thread_set, SIGUSR2));
    EXPECT_EQ(pthread_sigmask(SIG_SETMASK, &old_set, nullptr), 0);
}
