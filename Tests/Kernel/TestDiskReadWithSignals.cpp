/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <LibTest/TestCase.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

static Atomic<bool> s_done { false };
static Atomic<unsigned> s_signal_count { 0 };

TEST_CASE(signals_do_not_interrupt_disk_reads)
{
    // Reading a regular file must not fail because of a signal. The kernel may not stop waiting for the disk either,
    // as the disk still writes to the buffer. Most of the files here have not been read since boot.
    struct sigaction action {};
    action.sa_handler = [](int) { s_signal_count++; };
    EXPECT_EQ(sigaction(SIGUSR1, &action, nullptr), 0);

    static pthread_t s_reader = pthread_self();
    pthread_t sender;
    EXPECT_EQ(pthread_create(&sender, nullptr, [](void*) -> void* {
        while (!s_done) {
            pthread_kill(s_reader, SIGUSR1);
            usleep(200);
        }
        return nullptr; }, nullptr),
        0);

    static u8 s_buffer[64 * KiB];
    size_t total_size = 0;
    unsigned failed_calls = 0;
    for (auto const* directory_path : { "/bin", "/usr/lib" }) {
        auto* directory = opendir(directory_path);
        EXPECT(directory);
        while (auto* entry = readdir(directory)) {
            if (total_size > 100 * MiB)
                break;
            auto path = ByteString::formatted("{}/{}", directory_path, entry->d_name);
            struct stat st;
            if (stat(path.characters(), &st) < 0) {
                if (errno == EINTR || errno == EIO)
                    ++failed_calls;
                continue;
            }
            if (!S_ISREG(st.st_mode) || (st.st_mode & S_IROTH) == 0)
                continue;
            int fd = open(path.characters(), O_RDONLY);
            if (fd < 0) {
                ++failed_calls;
                continue;
            }
            ssize_t nread;
            while ((nread = read(fd, s_buffer, sizeof(s_buffer))) != 0) {
                if (nread < 0) {
                    ++failed_calls;
                    break;
                }
                total_size += nread;
            }
            close(fd);
        }
        closedir(directory);
    }

    s_done = true;
    EXPECT_EQ(pthread_join(sender, nullptr), 0);
    outln("Read {} MiB with {} signals, {} calls failed", total_size / MiB, s_signal_count.load(), failed_calls);
    EXPECT(total_size > 0);
    EXPECT(s_signal_count > 0u);
    EXPECT_EQ(failed_calls, 0u);
}
