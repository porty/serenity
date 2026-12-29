/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

TEST_CASE(nonblocking_connect_before_accept)
{
    sockaddr_un address { .sun_family = AF_UNIX, .sun_path = "/tmp/TestLocalSocket" };
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    VERIFY(listener >= 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);

    int client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    VERIFY(client >= 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    char byte = 0;
    EXPECT_EQ(read(client, &byte, 1), -1);
    EXPECT_EQ(errno, EAGAIN);
    EXPECT_EQ(write(client, "x", 1), 1);

    int server = accept(listener, nullptr, nullptr);
    VERIFY(server >= 0);
    EXPECT_EQ(read(server, &byte, 1), 1);
    EXPECT_EQ(byte, 'x');
    EXPECT_EQ(close(server), 0);
    EXPECT_EQ(read(client, &byte, 1), 0);
    EXPECT_EQ(close(client), 0);
    EXPECT_EQ(close(listener), 0);
    EXPECT_EQ(unlink(address.sun_path), 0);
}
