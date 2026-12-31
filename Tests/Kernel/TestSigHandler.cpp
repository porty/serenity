/*
 * Copyright (c) 2022, Tim Schumacher <timschumi@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <AK/ByteString.h>
#include <AK/Platform.h>
#include <AK/Time.h>
#include <LibTest/TestCase.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static void signal_handler(int)
{
    VERIFY_NOT_REACHED();
}

TEST_CASE(default_handlers)
{
    struct sigaction current_action {};

    int rc = sigaction(SIGUSR2, nullptr, &current_action);

    EXPECT_EQ(rc, 0);
    EXPECT_EQ(current_action.sa_handler, SIG_DFL);
}

TEST_CASE(handlers_after_fork)
{
    struct sigaction new_action {
        { signal_handler }, 0, 0
    };
    int rc = sigaction(SIGUSR2, &new_action, nullptr);
    EXPECT_EQ(rc, 0);

    pid_t pid = fork();

    if (pid == 0) {
        struct sigaction current_action {};
        rc = sigaction(SIGUSR2, nullptr, &current_action);
        EXPECT_EQ(rc, 0);
        EXPECT_EQ(current_action.sa_handler, signal_handler);
        exit(rc == 0 && current_action.sa_handler == signal_handler ? EXIT_SUCCESS : EXIT_FAILURE);
    } else {
        int exit_status = 0;
        rc = waitpid(pid, &exit_status, 0);
        EXPECT_EQ(rc, pid);
        EXPECT(WIFEXITED(exit_status));
        EXPECT_EQ(WEXITSTATUS(exit_status), 0);
    }
}

TEST_CASE(handlers_after_exec)
{
    struct sigaction new_action {
        { signal_handler }, 0, 0
    };
    int rc = sigaction(SIGUSR2, &new_action, nullptr);
    EXPECT_EQ(rc, 0);

    pid_t pid = fork();

    if (pid == 0) {
        // Hide the confusing "Running 1 cases out of 3" output.
        freopen("/dev/null", "w", stdout);

        // This runs the 'default_handlers' test in this binary again, but after exec.
        execl("/proc/self/exe", "TestSigHandler", "default_handlers", nullptr);
        FAIL("Failed to exec.");
    } else {
        int exit_status = 0;
        rc = waitpid(pid, &exit_status, 0);
        EXPECT_EQ(rc, pid);
        EXPECT(WIFEXITED(exit_status));
        EXPECT_EQ(WEXITSTATUS(exit_status), 0);
    }
}

static bool volatile s_stop_sending_signals = false;
static u32 volatile* s_other_signals_handled = nullptr;

TEST_CASE(signals_are_not_lost_when_returning_from_a_handler)
{
    s_other_signals_handled = static_cast<u32*>(mmap(nullptr, sizeof(u32), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    VERIFY(s_other_signals_handled != MAP_FAILED);

    // The handler always leaves another SIGUSR1 pending, so we spend all of our time entering and leaving it.
    // The first kill() below only returns after the time is up, unless one of these signals gets lost.
    signal(SIGUSR1, [](int) {
        if (!s_stop_sending_signals)
            kill(getpid(), SIGUSR1);
    });
    // Block SIGUSR1 in the SIGUSR2 handler, as it would never get to run otherwise.
    struct sigaction other_action = {};
    other_action.sa_handler = [](int) { *s_other_signals_handled = *s_other_signals_handled + 1; };
    sigaddset(&other_action.sa_mask, SIGUSR1);
    sigaction(SIGUSR2, &other_action, nullptr);
    signal(SIGALRM, [](int) { s_stop_sending_signals = true; });

    // SIGUSR2 is not blocked by the SIGUSR1 handler, so it can arrive at any point while returning from it.
    pid_t parent = getpid();
    pid_t child = fork();
    VERIFY(child != -1);
    if (child == 0) {
        for (;;) {
            u32 handled_before = *s_other_signals_handled;
            if (kill(parent, SIGUSR2) != 0)
                _exit(0);
            for (size_t i = 0; *s_other_signals_handled == handled_before; ++i) {
                if (i == 2000)
                    _exit(1);
                usleep(1000);
            }
        }
    }
    pid_t busy_child = fork();
    VERIFY(busy_child != -1);
    if (busy_child == 0) {
        // Cause context switches at arbitrary points.
        for (;;)
            AK::taint_for_optimizer(parent);
    }

    alarm(10);
    kill(parent, SIGUSR1);
    EXPECT(s_stop_sending_signals);

    sigset_t mask;
    EXPECT_EQ(sigprocmask(SIG_SETMASK, nullptr, &mask), 0);
    EXPECT(!sigismember(&mask, SIGUSR1));
    EXPECT(!sigismember(&mask, SIGUSR2));

    // If the child already exited by itself, it noticed a lost SIGUSR2.
    int status = 0;
    EXPECT_EQ(waitpid(child, &status, WNOHANG), 0);
    EXPECT(*s_other_signals_handled > 0);

    alarm(0);
    EXPECT_EQ(kill(child, SIGKILL), 0);
    EXPECT_EQ(kill(busy_child, SIGKILL), 0);
    while (waitpid(-1, nullptr, 0) > 0) { }
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

static int s_wakeup_pipe[2];

TEST_CASE(signal_that_arrives_just_before_blocking_is_handled)
{
    // The handler provides the data that the reader waits for. If the reader goes to sleep without running the handler first, it only
    // wakes up once we give up.
    signal(SIGUSR1, [](int) {
        char from_handler = 'h';
        (void)write(s_wakeup_pipe[1], &from_handler, 1);
    });
    VERIFY(pipe(s_wakeup_pipe) == 0);

    constexpr size_t rounds = 300;
    static Atomic<size_t> s_rounds_started;
    static Atomic<size_t> s_rounds_finished;
    static Atomic<bool> s_done;

    pthread_t reader;
    EXPECT_EQ(pthread_create(&reader, nullptr, [](void*) -> void* {
        for (size_t i = 0; i < rounds; ++i) {
            s_rounds_started = i + 1;
            char byte = 0;
            while (read(s_wakeup_pipe[0], &byte, 1) < 0 && errno == EINTR) { }
            if (s_done)
                break;
            s_rounds_finished = i + 1;
        }
        return nullptr;
    }, nullptr), 0);

    // This holds the process lock most of the time, so the reader often has to wait for that before it gets to block. If the signal
    // arrives by then, it is dispatched as soon as the reader runs again, which is still in the middle of read().
    pthread_t busy_thread;
    EXPECT_EQ(pthread_create(&busy_thread, nullptr, [](void*) -> void* {
        static u8 s_buffer[256 * KiB];
        int fd = open("/dev/zero", O_RDONLY);
        while (!s_done)
            (void)read(fd, s_buffer, sizeof(s_buffer));
        close(fd);
        return nullptr;
    }, nullptr), 0);

    // Not every round hits the right moment, but many do.
    bool timed_out = false;
    for (size_t i = 0; i < rounds && !timed_out; ++i) {
        // Don't sleep here, as the signal has to arrive right after the reader says that it is about to block.
        while (s_rounds_started != i + 1) { }
        EXPECT_EQ(pthread_kill(reader, SIGUSR1), 0);

        auto start = MonotonicTime::now();
        while (s_rounds_finished != i + 1 && !timed_out)
            timed_out = MonotonicTime::now() - start > Duration::from_seconds(5);
    }
    EXPECT(!timed_out);

    s_done = true;
    if (timed_out) {
        // The reader is still waiting.
        EXPECT_EQ(write(s_wakeup_pipe[1], "x", 1), 1);
    }
    EXPECT_EQ(pthread_join(busy_thread, nullptr), 0);
    EXPECT_EQ(pthread_join(reader, nullptr), 0);
    EXPECT_EQ(close(s_wakeup_pipe[0]), 0);
    EXPECT_EQ(close(s_wakeup_pipe[1]), 0);
    signal(SIGUSR1, SIG_DFL);
}

static bool volatile s_alarm_handled = false;

TEST_CASE(partial_transfers_are_reported_after_a_signal)
{
    signal(SIGALRM, [](int) { s_alarm_handled = true; });
    int fds[2];
    VERIFY(pipe(fds) == 0);

    // There is only enough data for the first buffer.
    EXPECT_EQ(write(fds[1], "abcd", 4), 4);
    char first[4];
    char second[4];
    iovec vectors[2] = { { first, sizeof(first) }, { second, sizeof(second) } };
    alarm(1);
    EXPECT_EQ(readv(fds[0], vectors, 2), 4);
    EXPECT_EQ(memcmp(first, "abcd", 4), 0);
    EXPECT(s_alarm_handled);

    // Nobody reads from the pipe, so only a part of this fits.
    s_alarm_handled = false;
    static u8 s_buffer[4 * MiB];
    alarm(1);
    auto nwritten = write(fds[1], s_buffer, sizeof(s_buffer));
    EXPECT(nwritten > 0);
    EXPECT(nwritten < static_cast<ssize_t>(sizeof(s_buffer)));
    EXPECT(s_alarm_handled);

    EXPECT_EQ(close(fds[0]), 0);
    EXPECT_EQ(close(fds[1]), 0);
    signal(SIGALRM, SIG_DFL);
}

TEST_CASE(opening_a_fifo_without_a_peer_is_interrupted)
{
    signal(SIGALRM, [](int) { s_alarm_handled = true; });
    char path[] = "/tmp/fifo.XXXXXX";
    VERIFY(mkdtemp(path));
    auto fifo = ByteString::formatted("{}/fifo", path);
    VERIFY(mkfifo(fifo.characters(), 0600) == 0);

    for (int flags : { O_RDONLY, O_WRONLY }) {
        s_alarm_handled = false;
        alarm(1);
        int fd = open(fifo.characters(), flags);
        EXPECT_EQ(fd, -1);
        EXPECT_EQ(errno, EINTR);
        EXPECT(s_alarm_handled);
    }
    // The interrupted attempts don't count as readers.
    EXPECT_EQ(open(fifo.characters(), O_WRONLY | O_NONBLOCK), -1);
    EXPECT_EQ(errno, ENXIO);

    EXPECT_EQ(unlink(fifo.characters()), 0);
    EXPECT_EQ(rmdir(path), 0);
    signal(SIGALRM, SIG_DFL);
}

#if ARCH(X86_64) || ARCH(AARCH64)
static u32 volatile s_signals_handled = 0;

#    if ARCH(X86_64)
static void clobber_fpu_registers(int)
{
    asm volatile(
        "pcmpeqd %%xmm0, %%xmm0\n"
        "pcmpeqd %%xmm15, %%xmm15\n" ::: "xmm0", "xmm15");
    s_signals_handled = s_signals_handled + 1;
}

// Keeps known values in the XMM registers until a signal arrives, and returns whether they are intact afterwards.
static bool fpu_registers_survive_signal()
{
    u64 const expected[2] = { 0x0123456789abcdef, 0xfedcba9876543210 };
    u64 xmm0 = 0;
    u64 xmm15 = 0;
    u32 signals_handled_before = s_signals_handled;

    asm volatile(
        "movq %[expected0], %%xmm0\n"
        "movq %[expected1], %%xmm15\n"
        "1:\n"
        "pause\n"
        "cmpl %[before], %[handled]\n"
        "je 1b\n"
        "movq %%xmm0, %[xmm0]\n"
        "movq %%xmm15, %[xmm15]\n"
        : [xmm0] "=m"(xmm0), [xmm15] "=m"(xmm15)
        : [expected0] "m"(expected[0]), [expected1] "m"(expected[1]), [before] "r"(signals_handled_before), [handled] "m"(s_signals_handled)
        : "cc", "memory", "xmm0", "xmm15");

    return xmm0 == expected[0] && xmm15 == expected[1];
}
#    elif ARCH(AARCH64)
static void clobber_fpu_registers(int)
{
    asm volatile(
        "movi v0.16b, #0xff\n"
        "movi v31.16b, #0xff\n"
        "msr fpcr, xzr\n"
        "msr fpsr, xzr\n" ::: "v0", "v31");
    s_signals_handled = s_signals_handled + 1;
}

// Keeps known values in the vector and floating-point control registers until a signal arrives, and returns whether they are intact afterwards.
static bool fpu_registers_survive_signal()
{
    u64 const expected[4] = { 0x0123456789abcdef, 0xfedcba9876543210, 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0 };
    u64 vector_registers[4] = {};
    u64 const expected_fpcr = 0b11 << 22; // Round towards zero
    u64 const expected_fpsr = 0b10001;    // Inexact and invalid operation
    u64 fpcr = 0;
    u64 fpsr = 0;
    u32 signals_handled_before = s_signals_handled;

    asm volatile(
        "ldr q0, [%[expected]]\n"
        "ldr q31, [%[expected], #16]\n"
        "msr fpcr, %[expected_fpcr]\n"
        "msr fpsr, %[expected_fpsr]\n"
        "1:\n"
        "yield\n"
        "ldr w9, [%[handled]]\n"
        "cmp w9, %w[before]\n"
        "b.eq 1b\n"
        "mrs %[fpcr], fpcr\n"
        "mrs %[fpsr], fpsr\n"
        "msr fpcr, xzr\n"
        "str q0, [%[vector_registers]]\n"
        "str q31, [%[vector_registers], #16]\n"
        : [fpcr] "=&r"(fpcr), [fpsr] "=&r"(fpsr)
        : [expected] "r"(expected), [vector_registers] "r"(vector_registers), [expected_fpcr] "r"(expected_fpcr), [expected_fpsr] "r"(expected_fpsr), [before] "r"(signals_handled_before), [handled] "r"(&s_signals_handled)
        : "cc", "memory", "x9", "v0", "v31");

    return memcmp(vector_registers, expected, sizeof(expected)) == 0 && fpcr == expected_fpcr && fpsr == expected_fpsr;
}
#    endif

TEST_CASE(fpu_state_is_preserved)
{
    struct sigaction new_action {
        { clobber_fpu_registers }, 0, 0
    };
    EXPECT_EQ(sigaction(SIGUSR2, &new_action, nullptr), 0);

    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        // Keep sending signals until the parent kills us.
        while (kill(parent, SIGUSR2) == 0)
            usleep(1000);
        _exit(0);
    }

    for (size_t i = 0; i < 100; ++i) {
        if (!fpu_registers_survive_signal()) {
            FAIL("FPU registers were clobbered by a signal handler");
            break;
        }
    }

    EXPECT_EQ(kill(child, SIGKILL), 0);
    EXPECT_EQ(waitpid(child, nullptr, 0), child);
}

static void corrupt_saved_fpu_state(int, siginfo_t* info, void*)
{
    // The kernel places the FPU state directly below the signal info.
    // This also covers reserved bits in MXCSR and the XSAVE header, or in FPCR and FPSR.
#    if ARCH(X86_64)
    static constexpr size_t FPU_STATE_SIZE = 832;
#    elif ARCH(AARCH64)
    static constexpr size_t FPU_STATE_SIZE = 528;
#    endif
    memset(reinterpret_cast<u8*>(info) - FPU_STATE_SIZE, 0xff, FPU_STATE_SIZE);
}

TEST_CASE(invalid_fpu_state_does_not_crash_the_kernel)
{
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction new_action = {};
        new_action.sa_sigaction = corrupt_saved_fpu_state;
        new_action.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR2, &new_action, nullptr);
        kill(getpid(), SIGUSR2);
        // The unmasked FPU exceptions from the corrupted state may kill us, which is fine.
        _exit(0);
    }
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
}

static NEVER_INLINE void return_with_truncated_stack(int)
{
    // Return to the signal trampoline with a stack that ends before the state that sigreturn wants to restore.
    auto* stack = static_cast<u8*>(mmap(nullptr, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0));
    VERIFY(stack != MAP_FAILED);
#    if ARCH(X86_64)
    asm volatile(
        "movq %0, %%rsp\n"
        "jmp *%1\n" ::"r"(stack + PAGE_SIZE - 16), "r"(__builtin_return_address(0)));
#    elif ARCH(AARCH64)
    asm volatile(
        "mov sp, %0\n"
        "br %1\n" ::"r"(stack + PAGE_SIZE - 16), "r"(__builtin_return_address(0)));
#    endif
    __builtin_unreachable();
}

TEST_CASE(sigreturn_with_invalid_stack_crashes)
{
    pid_t pid = fork();
    VERIFY(pid != -1);
    if (pid == 0) {
        signal(SIGUSR2, return_with_truncated_stack);
        alarm(5);
        kill(getpid(), SIGUSR2);
        _exit(0);
    }
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGSEGV);
}
#endif
