/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

enum class ReleaseBy {
    Unlocking,
    Closing,
};

static void wake_up_waiter(ReleaseBy release_by)
{
    char path[] = "/tmp/file-lock.XXXXXX";
    int fd = mkstemp(path);
    EXPECT(fd >= 0);
    EXPECT_EQ(flock(fd, LOCK_EX), 0);

    pid_t pid = fork();
    EXPECT(pid >= 0);
    if (pid == 0) {
        // The inherited file descriptor would keep the lock of our parent.
        close(fd);
        int own_fd = open(path, O_RDWR);
        if (own_fd < 0 || flock(own_fd, LOCK_EX | LOCK_NB) == 0)
            _exit(1);
        // This kills us if nobody wakes us up.
        alarm(10);
        _exit(flock(own_fd, LOCK_EX) == 0 ? 0 : 2);
    }

    // Give the child enough time to start waiting.
    usleep(200'000);
    if (release_by == ReleaseBy::Unlocking)
        EXPECT_EQ(flock(fd, LOCK_UN), 0);
    else
        EXPECT_EQ(close(fd), 0);

    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);

    if (release_by == ReleaseBy::Unlocking)
        close(fd);
    unlink(path);
}

TEST_CASE(unlocking_wakes_up_waiter)
{
    wake_up_waiter(ReleaseBy::Unlocking);
}

TEST_CASE(closing_wakes_up_waiter)
{
    wake_up_waiter(ReleaseBy::Closing);
}
