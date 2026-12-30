/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <AK/Time.h>
#include <LibTest/TestCase.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static thread_local int volatile s_thread_local_signal_count;
static Atomic<unsigned> s_signal_count;

TEST_CASE(signals_while_a_thread_exits)
{
    struct sigaction action {};
    action.sa_handler = [](int) {
        // This needs the thread's TLS region and its stack.
        s_thread_local_signal_count = s_thread_local_signal_count + 1;
        s_signal_count.fetch_add(1);
    };
    EXPECT_EQ(sigaction(SIGUSR1, &action, nullptr), 0);

    auto const end = MonotonicTime::now() + Duration::from_seconds(5);
    unsigned threads = 0;
    while (MonotonicTime::now() < end) {
        pthread_t thread;
        EXPECT_EQ(pthread_create(&thread, nullptr, [](void*) -> void* { return bit_cast<void*>(FlatPtr { 42 }); }, nullptr), 0);

        // Once the thread is gone this fails.
        for (int i = 0; i < 100 && pthread_kill(thread, SIGUSR1) == 0; ++i)
            ;

        void* exit_value = nullptr;
        EXPECT_EQ(pthread_join(thread, &exit_value), 0);
        EXPECT_EQ(bit_cast<FlatPtr>(exit_value), 42u);
        ++threads;
    }
    outln("{} threads, {} signals", threads, s_signal_count.load());
}

TEST_CASE(kill_process_while_joining_a_thread)
{
    // The joining thread is killed as well, but may only get to run after the kernel has cleaned up the thread it's waiting for.
    for (int i = 0; i < 500; ++i) {
        pid_t pid = fork();
        EXPECT(pid >= 0);
        if (pid == 0) {
            pthread_t thread;
            pthread_create(&thread, nullptr, [](void*) -> void* {
                usleep(500);
                pthread_kill(pthread_self(), SIGKILL);
                return nullptr; }, nullptr);
            pthread_join(thread, nullptr);
            _exit(1);
        }

        int status = 0;
        EXPECT_EQ(waitpid(pid, &status, 0), pid);
        EXPECT(WIFSIGNALED(status));
        EXPECT_EQ(WTERMSIG(status), SIGKILL);
    }
}

TEST_CASE(crash_in_multiple_threads)
{
    // Only one of them gets to kill the process, but none of them may continue.
    for (int i = 0; i < 300; ++i) {
        pid_t pid = fork();
        EXPECT(pid >= 0);
        if (pid == 0) {
            static Atomic<bool> s_go { false };
            prctl(PR_SET_DUMPABLE, 0, 0, 0);
            auto crash = [](void*) -> void* {
                while (!s_go)
                    ;
                __builtin_trap();
            };
            for (int j = 0; j < 2; ++j) {
                pthread_t thread;
                pthread_create(&thread, nullptr, crash, nullptr);
            }
            usleep(200);
            s_go = true;
            for (;;)
                pause();
        }
        int status = 0;
        EXPECT_EQ(waitpid(pid, &status, 0), pid);
        EXPECT(WIFSIGNALED(status));
#if ARCH(AARCH64)
        // __builtin_trap() is a breakpoint instruction on this architecture.
        EXPECT_EQ(WTERMSIG(status), SIGTRAP);
#else
        EXPECT_EQ(WTERMSIG(status), SIGILL);
#endif
    }
}

TEST_CASE(exit_process_while_threads_start_to_block)
{
    // A thread that is killed right before it goes to sleep must not sleep forever, as the process would never be gone.
    alarm(30);
    for (int i = 0; i < 1000; ++i) {
        pid_t pid = fork();
        EXPECT(pid >= 0);
        if (pid == 0) {
            static int s_pipe[2];
            static Atomic<bool> s_go { false };
            pipe(s_pipe);
            for (int j = 0; j < 2; ++j) {
                pthread_t thread;
                pthread_create(&thread, nullptr, [](void*) -> void* {
                    while (!s_go)
                        ;
                    char c;
                    read(s_pipe[0], &c, 1);
                    return nullptr; }, nullptr);
            }
            usleep(200);
            s_go = true;
            for (int volatile j = 0; j < i % 200 * 10; j = j + 1)
                ;
            _exit(0);
        }
        int status = 0;
        EXPECT_EQ(waitpid(pid, &status, 0), pid);
        EXPECT(WIFEXITED(status));
    }
    alarm(0);
}
