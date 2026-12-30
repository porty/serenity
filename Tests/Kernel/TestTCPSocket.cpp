/*
 * Copyright (c) 2023, Idan Horowitz <idan.horowitz@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <LibCore/File.h>
#include <LibTest/TestCase.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/socket.h>

static constexpr u16 port = 1337;

static void* server_handler(void* accept_semaphore)
{
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT(server_fd >= 0);

    sockaddr_in sin {};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = bind(server_fd, (sockaddr*)(&sin), sizeof(sin));
    EXPECT_EQ(rc, 0);

    rc = listen(server_fd, 1);
    EXPECT_EQ(rc, 0);

    rc = sem_post(reinterpret_cast<sem_t*>(accept_semaphore));
    VERIFY(rc == 0);

    int client_fd = accept(server_fd, nullptr, nullptr);
    EXPECT(client_fd >= 0);

    u8 data;
    int nread = recv(client_fd, &data, sizeof(data), 0);
    EXPECT_EQ(nread, 1);
    EXPECT_EQ(data, 'A');

    rc = close(client_fd);
    EXPECT_EQ(rc, 0);

    rc = close(server_fd);
    EXPECT_EQ(rc, 0);

    pthread_exit(nullptr);
    VERIFY_NOT_REACHED();
}

static pthread_t start_tcp_server()
{
    pthread_t thread;
    sem_t accept_semaphore;

    int rc = sem_init(&accept_semaphore, 0, 0);
    VERIFY(rc == 0);
    rc = pthread_create(&thread, nullptr, server_handler, &accept_semaphore);
    VERIFY(rc == 0);
    rc = sem_wait(&accept_semaphore);
    VERIFY(rc == 0);
    rc = sem_destroy(&accept_semaphore);
    VERIFY(rc == 0);
    return thread;
}

TEST_CASE(tcp_sendto)
{
    pthread_t server = start_tcp_server();

    int client_fd = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT(client_fd >= 0);

    sockaddr_in sin {};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(client_fd, (sockaddr*)(&sin), sizeof(sin));
    EXPECT_EQ(rc, 0);

    u8 data = 'A';
    sockaddr_in dst {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port + 1); // Different port, should be ignored
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int nwritten = sendto(client_fd, &data, sizeof(data), 0, (sockaddr*)(&dst), sizeof(dst));
    EXPECT_EQ(nwritten, 1);

    rc = close(client_fd);
    EXPECT_EQ(rc, 0);

    rc = pthread_join(server, nullptr);
    EXPECT_EQ(rc, 0);
}

TEST_CASE(tcp_bind_connect)
{
    pthread_t server = start_tcp_server();

    int client_fd = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT(client_fd >= 0);

    sockaddr_in sin {};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port - 1);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = bind(client_fd, (sockaddr*)(&sin), sizeof(sin));
    EXPECT_EQ(rc, 0);

    sockaddr_in dst {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rc = connect(client_fd, (sockaddr*)(&dst), sizeof(dst));
    EXPECT_EQ(rc, 0);

    u8 data = 'A';
    int nwritten = send(client_fd, &data, sizeof(data), 0);
    EXPECT_EQ(nwritten, 1);

    rc = close(client_fd);
    EXPECT_EQ(rc, 0);

    rc = pthread_join(server, nullptr);
    EXPECT_EQ(rc, 0);

    // Hacky check to make sure there are no registered TCP sockets, if the sockets were closed properly, there should
    // be none left, but if the early-bind caused a desync in sockets_by_tuple a UAF'd socket will be left in there.
    // NOTE: We have to give it multiple tries since the closing handshake may still be running after our close(2) call.
    static constexpr u32 max_tries = 2000;
    for (u32 i = 0; i < max_tries; ++i) {
        auto file = MUST(Core::File::open("/sys/kernel/net/tcp"sv, Core::File::OpenMode::Read));
        auto file_contents = MUST(file->read_until_eof());
        auto json = MUST(JsonValue::from_string(file_contents));
        EXPECT(json.is_array());
        u32 leaked_sockets = 0;
        for (auto const& entry : json.as_array().values()) {
            auto const& object = entry.as_object();
            // The side that closes first legitimately stays in TimeWait for two minutes.
            if (object.get_i64("origin_pid"sv) == getpid() && object.get_byte_string("state"sv) != "TimeWait"sv)
                leaked_sockets++;
        }

        if (leaked_sockets == 0)
            break;

        if (i == max_tries - 1)
            EXPECT_EQ(leaked_sockets, 0u);
        else
            sched_yield();
    }
}

TEST_CASE(socket_connect_after_bind)
{
    unlink("/tmp/tmp-client.test");
    unlink("/tmp/tmp.test");

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    EXPECT(fd >= 0);

    struct sockaddr_un addr {
        .sun_family = AF_UNIX,
        .sun_path = "/tmp/tmp-client.test",
    };

    int bound = bind(fd, (struct sockaddr*)&addr, sizeof(addr));
    EXPECT_NE(bound, -1);

    struct sockaddr_un server_sockaddr {
        .sun_family = AF_UNIX,
        .sun_path = "/tmp/tmp.test",
    };
    int connected = connect(fd, (struct sockaddr*)&server_sockaddr, sizeof(server_sockaddr));
    EXPECT_EQ(connected, -1);

    int closed = close(fd);
    EXPECT_EQ(closed, 0);

    unlink("/tmp/tmp-client.test");
    unlink("/tmp/tmp.test");
}

TEST_CASE(nonblocking_tcp_backpressure)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);
    socklen_t size = sizeof(address);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
    int server = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
    VERIFY(server >= 0);

    // Do not read until the sender exhausts the receive window.
    static char buffer[32768];
    size_t sent = 0;
    while (sent < 2 * MiB) {
        auto n = write(server, buffer, sizeof(buffer));
        if (n < 0) {
            EXPECT_EQ(errno, EAGAIN);
            break;
        }
        VERIFY(n > 0);
        sent += n;
    }
    EXPECT(sent < 2 * MiB);
    while (sent > 0) {
        auto n = read(client, buffer, sizeof(buffer));
        VERIFY(n > 0);
        sent -= n;
    }
    pollfd pfd { server, POLLOUT, 0 };
    EXPECT_EQ(poll(&pfd, 1, 2000), 1);
    EXPECT(pfd.revents & POLLOUT);
    close(server);
    close(client);
    close(listener);
}

TEST_CASE(reply_after_peer_shutdown)
{
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);
    socklen_t size = sizeof(address);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
    int server = accept(listener, nullptr, nullptr);
    VERIFY(server >= 0);
    VERIFY(shutdown(client, SHUT_WR) == 0);
    char byte = 0;
    EXPECT_EQ(read(server, &byte, 1), 0);
    EXPECT_EQ(write(server, "x", 1), 1);
    EXPECT_EQ(shutdown(server, SHUT_WR), 0);
    EXPECT_EQ(read(client, &byte, 1), 1);
    EXPECT_EQ(byte, 'x');
    EXPECT_EQ(read(client, &byte, 1), 0);
    close(server);
    close(client);
    close(listener);
}

TEST_CASE(close_after_shutdown_with_unread_data_releases_peer)
{
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);
    socklen_t size = sizeof(address);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
    int server = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
    VERIFY(server >= 0);

    // Fill the window and wait for everything in flight to be acknowledged,
    // so that only a reset can wake the server's writer.
    static char buffer[32768];
    pollfd pfd { server, POLLOUT, 0 };
    while (poll(&pfd, 1, 500) == 1)
        VERIFY(write(server, buffer, sizeof(buffer)) > 0 || errno == EAGAIN);
    EXPECT_EQ(shutdown(client, SHUT_WR), 0);
    EXPECT_EQ(close(client), 0);

    EXPECT_EQ(poll(&pfd, 1, 2000), 1);
    signal(SIGPIPE, SIG_IGN);
    EXPECT_EQ(write(server, buffer, 1), -1);
    EXPECT(errno != EAGAIN);
    close(server);
    close(listener);
}

static u64 dropped_loopback_packets()
{
    auto file = MUST(Core::File::open("/sys/kernel/net/adapters"sv, Core::File::OpenMode::Read));
    auto json = MUST(JsonValue::from_string(MUST(file->read_until_eof())));
    u64 dropped = 0;
    json.as_array().for_each([&](auto& value) {
        if (value.as_object().get_byte_string("class_name"sv) == "LoopbackAdapter"sv)
            dropped = value.as_object().get_u64("packets_dropped"sv).value();
    });
    return dropped;
}

static void send_burst_and_expect_end_of_stream(bool client_closes_first)
{
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);
    socklen_t size = sizeof(address);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
    int server = accept(listener, nullptr, nullptr);
    VERIFY(server >= 0);

    char buffer[4096];
    if (client_closes_first) {
        VERIFY(shutdown(client, SHUT_WR) == 0);
        EXPECT_EQ(read(server, buffer, sizeof(buffer)), 0);
    }

    // The loopback adapter drops packets while more than 1024 of them are waiting for the network task.
    // Start with a new time slice, so that the network task is less likely to run before the FIN is sent.
    constexpr size_t packet_count = 1100;
    sched_yield();
    for (size_t i = 0; i < packet_count; ++i)
        VERIFY(write(server, "x", 1) == 1);
    VERIFY(close(server) == 0);

    size_t received = 0;
    for (;;) {
        // The first retransmission can take more than a second.
        pollfd pfd { client, POLLIN, 0 };
        int rc = poll(&pfd, 1, 10'000);
        EXPECT_EQ(rc, 1);
        if (rc != 1)
            break;
        auto nread = read(client, buffer, sizeof(buffer));
        EXPECT(nread >= 0);
        if (nread <= 0)
            break;
        received += nread;
    }
    EXPECT_EQ(received, packet_count);
    close(client);
    close(listener);
}

static void expect_end_of_stream_after_packet_loss(bool client_closes_first)
{
    auto dropped_before = dropped_loopback_packets();
    size_t bursts_with_packet_loss = 0;
    for (size_t i = 0; i < 50 && bursts_with_packet_loss < 3; ++i) {
        send_burst_and_expect_end_of_stream(client_closes_first);
        auto dropped = dropped_loopback_packets();
        if (dropped != dropped_before)
            ++bursts_with_packet_loss;
        dropped_before = dropped;
    }
    if (bursts_with_packet_loss == 0)
        warnln("No packets were dropped, so this didn't test anything");
}

TEST_CASE(end_of_stream_after_packet_loss)
{
    expect_end_of_stream_after_packet_loss(false);
}

TEST_CASE(end_of_stream_after_packet_loss_with_other_direction_closed)
{
    expect_end_of_stream_after_packet_loss(true);
}
