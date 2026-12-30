/*
 * Copyright (c) 2022, Tim Schumacher <timschumi@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Platform.h>
#include <LibTest/TestCase.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
