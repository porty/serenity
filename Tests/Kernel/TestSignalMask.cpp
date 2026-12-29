/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <LibTest/TestCase.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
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

TEST_CASE(sigstop_can_not_be_blocked_and_blocked_sigcont_resumes)
{
    pid_t pid = fork_child_blocking_all_signals();

    int status = 0;
    EXPECT_EQ(kill(pid, SIGSTOP), 0);
    EXPECT_EQ(waitpid(pid, &status, WUNTRACED), pid);
    EXPECT(WIFSTOPPED(status));

    // The child exits normally if it gets resumed, and we would hang here otherwise.
    alarm(10);
    EXPECT_EQ(kill(pid, SIGCONT), 0);
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFEXITED(status));
    alarm(0);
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

static pthread_t volatile s_handler_thread;
static bool volatile s_signal_handled;

static void prepare_process_signal_test()
{
    s_signal_handled = false;
    signal(SIGUSR1, [](int) {
        s_handler_thread = pthread_self();
        s_signal_handled = true;
    });
}

static void change_sigusr1_mask(int how)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    EXPECT_EQ(pthread_sigmask(how, &set, nullptr), 0);
}

static void send_sigusr1_from_other_process()
{
    pid_t pid = fork();
    if (pid == 0) {
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    EXPECT_EQ(waitpid(pid, nullptr, 0), pid);
}

static bool wait_until(bool volatile& flag)
{
    for (size_t i = 0; i < 2000 && !flag; ++i)
        usleep(1000);
    return flag;
}

TEST_CASE(process_signal_goes_to_a_thread_that_has_not_blocked_it)
{
    prepare_process_signal_test();
    change_sigusr1_mask(SIG_BLOCK);

    static bool volatile s_thread_ready;
    s_thread_ready = false;
    pthread_t thread;
    auto wait_for_signal = [](void*) -> void* {
        change_sigusr1_mask(SIG_UNBLOCK);
        s_thread_ready = true;
        wait_until(s_signal_handled);
        return nullptr;
    };
    EXPECT_EQ(pthread_create(&thread, nullptr, wait_for_signal, nullptr), 0);
    EXPECT(wait_until(s_thread_ready));

    send_sigusr1_from_other_process();
    EXPECT_EQ(pthread_join(thread, nullptr), 0);
    EXPECT(s_signal_handled);
    EXPECT(pthread_equal(s_handler_thread, thread));

    change_sigusr1_mask(SIG_UNBLOCK);
}

TEST_CASE(first_thread_to_unblock_a_process_signal_receives_it)
{
    prepare_process_signal_test();
    change_sigusr1_mask(SIG_BLOCK);
    send_sigusr1_from_other_process();
    EXPECT(!s_signal_handled);

    sigset_t pending;
    EXPECT_EQ(sigpending(&pending), 0);
    EXPECT(sigismember(&pending, SIGUSR1));

    pthread_t thread;
    auto unblock = [](void*) -> void* {
        change_sigusr1_mask(SIG_UNBLOCK);
        wait_until(s_signal_handled);
        return nullptr;
    };
    EXPECT_EQ(pthread_create(&thread, nullptr, unblock, nullptr), 0);
    EXPECT_EQ(pthread_join(thread, nullptr), 0);
    EXPECT(s_signal_handled);
    EXPECT(pthread_equal(s_handler_thread, thread));

    // It must have been delivered only once.
    s_signal_handled = false;
    change_sigusr1_mask(SIG_UNBLOCK);
    usleep(10'000);
    EXPECT(!s_signal_handled);
}

TEST_CASE(process_signals_are_not_lost_when_threads_block_them_or_exit)
{
    // Threads constantly block the signal and exit while it is being sent, but there's always one that can receive it eventually.
    prepare_process_signal_test();
    pid_t parent = getpid();
    change_sigusr1_mask(SIG_BLOCK);

    for (size_t i = 0; i < 300; ++i) {
        s_signal_handled = false;
        pthread_t threads[2];
        auto toggle_and_exit = [](void*) -> void* {
            for (size_t j = 0; j < 20; ++j) {
                change_sigusr1_mask(SIG_UNBLOCK);
                change_sigusr1_mask(SIG_BLOCK);
            }
            change_sigusr1_mask(SIG_UNBLOCK);
            return nullptr;
        };
        for (auto& thread : threads)
            EXPECT_EQ(pthread_create(&thread, nullptr, toggle_and_exit, nullptr), 0);
        EXPECT_EQ(kill(parent, SIGUSR1), 0);
        for (auto& thread : threads)
            EXPECT_EQ(pthread_join(thread, nullptr), 0);

        change_sigusr1_mask(SIG_UNBLOCK);
        if (!wait_until(s_signal_handled)) {
            FAIL("Lost a signal");
            break;
        }
        change_sigusr1_mask(SIG_BLOCK);
    }
    change_sigusr1_mask(SIG_UNBLOCK);
}

TEST_CASE(signal_reaches_a_thread_spinning_in_userspace)
{
    pid_t child = fork();
    VERIFY(child != -1);
    if (child == 0) {
        static Atomic<bool> delivered { false };
        signal(SIGUSR1, [](int) { delivered.store(true); });
        pthread_t spinner;
        VERIFY(pthread_create(&spinner, nullptr, [](void*) -> void* {
            while (!delivered.load()) {
            }
            for (;;)
                pause();
        }, nullptr) == 0);

        // Let the receiver enter its loop, then keep both CPUs busy. Sleeping
        // after the send could cause the context switch that hides this bug.
        usleep(300'000);
        VERIFY(pthread_kill(spinner, SIGUSR1) == 0);
        auto now = [] {
            timespec ts {};
            VERIFY(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
            return ts.tv_sec * 1000 + ts.tv_nsec / 1'000'000;
        };
        auto deadline = now() + 200;
        while (!delivered.load() && now() < deadline) {
        }
        _exit(delivered.load() ? 0 : 1);
    }
    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    EXPECT(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST_CASE(signal_stays_blocked_if_it_arrives_while_blocking_it)
{
    static Atomic<unsigned> s_count;
    signal(SIGUSR1, [](int) { s_count.fetch_add(1); });

    pid_t receiver = getpid();
    pid_t sender = fork();
    VERIFY(sender != -1);
    if (sender == 0) {
        while (kill(receiver, SIGUSR1) == 0) {
        }
        _exit(0);
    }

    unsigned unblocked = 0;
    unsigned handled_while_blocked = 0;
    time_t end = time(nullptr) + 5;
    while (time(nullptr) < end) {
        change_sigusr1_mask(SIG_BLOCK);
        auto count = s_count.load();
        sigset_t set;
        pthread_sigmask(SIG_SETMASK, nullptr, &set);
        if (!sigismember(&set, SIGUSR1))
            ++unblocked;
        if (s_count.load() != count)
            ++handled_while_blocked;
        change_sigusr1_mask(SIG_UNBLOCK);
    }
    change_sigusr1_mask(SIG_BLOCK);
    EXPECT_EQ(kill(sender, SIGKILL), 0);
    EXPECT_EQ(waitpid(sender, nullptr, 0), sender);
    change_sigusr1_mask(SIG_UNBLOCK);

    EXPECT(s_count.load() > 0);
    EXPECT_EQ(unblocked, 0u);
    EXPECT_EQ(handled_while_blocked, 0u);
}
