/*
 * Copyright (c) 2026, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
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

TEST_CASE(descriptor_status_flags)
{
    int fds[2];
    VERIFY(pipe2(fds, O_NONBLOCK) == 0);
    EXPECT_EQ(fcntl(fds[0], F_GETFL), O_RDONLY | O_NONBLOCK);
    EXPECT_EQ(fcntl(fds[1], F_GETFL), O_WRONLY | O_NONBLOCK);
    EXPECT_EQ(fcntl(fds[1], F_SETFL, 0), 0);
    EXPECT_EQ(fcntl(fds[1], F_GETFL), O_WRONLY);
    close(fds[0]);
    close(fds[1]);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    VERIFY(fd >= 0);
    EXPECT_EQ(fcntl(fd, F_GETFL), O_RDWR | O_NONBLOCK);
    close(fd);
}

TEST_CASE(shutdown_preserves_reverse_direction)
{
    int fds[2];
    VERIFY(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    VERIFY(write(fds[0], "a", 1) == 1);
    VERIFY(shutdown(fds[0], SHUT_WR) == 0);
    char byte = 0;
    EXPECT_EQ(read(fds[1], &byte, 1), 1);
    EXPECT_EQ(byte, 'a');
    EXPECT_EQ(read(fds[1], &byte, 1), 0);
    EXPECT_EQ(write(fds[1], "b", 1), 1);
    EXPECT_EQ(read(fds[0], &byte, 1), 1);
    EXPECT_EQ(byte, 'b');
    EXPECT_EQ(shutdown(fds[0], SHUT_RD), 0);
    EXPECT_EQ(read(fds[0], &byte, 1), 0);
    close(fds[0]);
    close(fds[1]);
}

TEST_CASE(bound_client_and_server_names)
{
    sockaddr_un server_path { .sun_family = AF_UNIX, .sun_path = "/tmp/TestLocalSocketServer" };
    sockaddr_un client_path { .sun_family = AF_UNIX, .sun_path = "/tmp/TestLocalSocketClient" };
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    int client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&server_path), sizeof(server_path)) == 0);
    VERIFY(listen(listener, 1) == 0);
    VERIFY(bind(client, reinterpret_cast<sockaddr*>(&client_path), sizeof(client_path)) == 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&server_path), sizeof(server_path)) == 0);
    sockaddr_un address {};
    socklen_t size = sizeof(address);
    int server = accept(listener, reinterpret_cast<sockaddr*>(&address), &size);
    VERIFY(server >= 0);
    EXPECT_EQ(strcmp(address.sun_path, client_path.sun_path), 0);
    size = sizeof(address);
    VERIFY(getsockname(client, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    EXPECT_EQ(strcmp(address.sun_path, client_path.sun_path), 0);
    size = sizeof(address);
    VERIFY(getpeername(client, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    EXPECT_EQ(strcmp(address.sun_path, server_path.sun_path), 0);
    close(server);
    close(client);
    close(listener);
    unlink(client_path.sun_path);
    unlink(server_path.sun_path);
}
