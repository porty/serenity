/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <LibTest/TestCase.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void* use_address_space(void*)
{
    // Constantly use the page tables, take page faults and change the address space.
    for (;;) {
        constexpr size_t size = 16 * PAGE_SIZE;
        auto* memory = static_cast<u8*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        VERIFY(memory != MAP_FAILED);
        for (size_t i = 0; i < size; i += PAGE_SIZE)
            memory[i] = 1;
        for (size_t round = 0; round < 100; ++round) {
            for (size_t i = 0; i < size; i += PAGE_SIZE)
                VERIFY(const_cast<u8 volatile*>(memory)[i] == 1);
        }
        munmap(memory, size);
    }
}

TEST_CASE(exec_while_other_threads_are_running)
{
    for (int i = 0; i < 200; ++i) {
        pid_t pid = fork();
        EXPECT(pid >= 0);
        if (pid == 0) {
            for (int j = 0; j < 3; ++j) {
                pthread_t thread;
                pthread_create(&thread, nullptr, use_address_space, nullptr);
            }
            usleep(1000 + (i % 5) * 500);
            execl("/bin/true", "true", nullptr);
            _exit(1);
        }
        int status = 0;
        EXPECT_EQ(waitpid(pid, &status, 0), pid);
        EXPECT(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
    }
}

TEST_CASE(failed_exec_while_other_threads_are_running)
{
    // A failed exec must neither harm the other threads nor leave us with a different address space.
    pid_t pid = fork();
    EXPECT(pid >= 0);
    if (pid == 0) {
        for (int j = 0; j < 3; ++j) {
            pthread_t thread;
            pthread_create(&thread, nullptr, use_address_space, nullptr);
        }
        for (int i = 0; i < 200; ++i) {
            if (execl("/etc/passwd", "passwd", nullptr) != -1)
                _exit(1);
        }
        _exit(0);
    }
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST_CASE(exec_in_multiple_threads)
{
    // Only one of them can win.
    for (int i = 0; i < 100; ++i) {
        pid_t pid = fork();
        EXPECT(pid >= 0);
        if (pid == 0) {
            auto exec = [](void*) -> void* {
                execl("/bin/true", "true", nullptr);
                _exit(1);
            };
            pthread_t thread;
            pthread_create(&thread, nullptr, exec, nullptr);
            exec(nullptr);
        }
        int status = 0;
        EXPECT_EQ(waitpid(pid, &status, 0), pid);
        EXPECT(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
    }
}
