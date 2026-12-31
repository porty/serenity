/*
 * Copyright (c) 2023, Idan Horowitz <idan.horowitz@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/ScopeGuard.h>
#include <LibCore/File.h>
#include <LibTest/TestCase.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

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

struct Connection {
    int client { -1 };
    int server { -1 };
};

static Connection connect_over_loopback()
{
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    VERIFY(listen(listener, 1) == 0);
    VERIFY(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);

    Connection connection;
    connection.client = socket(AF_INET, SOCK_STREAM, 0);
    VERIFY(connect(connection.client, reinterpret_cast<sockaddr*>(&address), size) == 0);
    connection.server = accept(listener, nullptr, nullptr);
    VERIFY(connection.server >= 0);
    close(listener);
    return connection;
}

static u8 byte_of_stream(size_t position)
{
    // Not a multiple of any power of two, so that misplaced blocks don't go unnoticed.
    return (position * 7 + position / 251) & 0xff;
}

struct Transfer {
    int fd;
    size_t size;
    size_t maximum_chunk;
};

static void* send_stream(void* argument)
{
    auto& transfer = *static_cast<Transfer*>(argument);
    auto chunk = MUST(ByteBuffer::create_uninitialized(transfer.maximum_chunk));
    size_t sent = 0;
    size_t chunk_size = 1;
    while (sent < transfer.size) {
        chunk_size = min((chunk_size * 5 + 3) % transfer.maximum_chunk + 1, transfer.size - sent);
        for (size_t i = 0; i < chunk_size; ++i)
            chunk[i] = byte_of_stream(sent + i);
        auto nwritten = write(transfer.fd, chunk.data(), chunk_size);
        VERIFY(nwritten > 0);
        sent += nwritten;
    }
    VERIFY(shutdown(transfer.fd, SHUT_WR) == 0);
    return nullptr;
}

static void transfer_and_compare(size_t size, size_t maximum_write, size_t maximum_read)
{
    auto [client, server] = connect_over_loopback();
    Transfer transfer { client, size, maximum_write };
    pthread_t thread;
    VERIFY(pthread_create(&thread, nullptr, send_stream, &transfer) == 0);

    auto chunk = MUST(ByteBuffer::create_uninitialized(maximum_read));
    size_t received = 0;
    size_t chunk_size = 1;
    size_t wrong_bytes = 0;
    for (size_t iteration = 0;; ++iteration) {
        chunk_size = (chunk_size * 11 + 7) % maximum_read + 1;
        pollfd pfd { server, POLLIN, 0 };
        int rc = poll(&pfd, 1, 10'000);
        EXPECT_EQ(rc, 1);
        if (rc != 1)
            break;

        // Peeking must not have an effect on what comes next.
        if (iteration % 3 == 0) {
            auto npeeked = recv(server, chunk.data(), chunk_size, MSG_PEEK);
            VERIFY(npeeked >= 0);
            for (ssize_t i = 0; i < npeeked; ++i)
                wrong_bytes += chunk[i] != byte_of_stream(received + i);
        }

        auto nread = read(server, chunk.data(), chunk_size);
        VERIFY(nread >= 0);
        if (nread == 0)
            break;
        for (ssize_t i = 0; i < nread; ++i)
            wrong_bytes += chunk[i] != byte_of_stream(received + i);
        received += nread;
    }
    EXPECT_EQ(received, size);
    EXPECT_EQ(wrong_bytes, 0u);

    // Don't leave the thread waiting for space if the above failed.
    close(server);
    if (received == size)
        VERIFY(pthread_join(thread, nullptr) == 0);
    close(client);
}

TEST_CASE(stream_contents)
{
    transfer_and_compare(8 * MiB, 100'000, 100'000);
    // The receive buffer is always (almost) full.
    transfer_and_compare(4 * MiB, 200'000, 3'000);
    // The receive buffer is always (almost) empty.
    transfer_and_compare(1 * MiB, 700, 300'000);
}

TEST_CASE(full_receive_buffer)
{
    auto [client, server] = connect_over_loopback();
    auto fill = [&] {
        static u8 buffer[10'000];
        size_t sent = 0;
        pollfd pfd { client, POLLOUT, 0 };
        while (poll(&pfd, 1, 300) == 1) {
            auto nwritten = send(client, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (nwritten < 0) {
                EXPECT_EQ(errno, EAGAIN);
                break;
            }
            sent += nwritten;
        }
        return sent;
    };
    auto readable = [&] {
        int value = -1;
        EXPECT_EQ(ioctl(server, FIONREAD, &value), 0);
        return static_cast<size_t>(value);
    };

    EXPECT_EQ(readable(), 0u);
    auto sent = fill();
    EXPECT(sent >= 64 * KiB);
    EXPECT_EQ(readable(), sent);

    // The peer has to find out that there is space again, even though we don't send anything.
    for (size_t round = 0; round < 3; ++round) {
        auto buffer = MUST(ByteBuffer::create_uninitialized(sent));
        size_t received = 0;
        while (received < sent) {
            auto nread = read(server, buffer.data(), min<size_t>(sent - received, 1'000));
            VERIFY(nread > 0);
            received += nread;
        }
        EXPECT_EQ(readable(), 0u);
        sent = fill();
        EXPECT(sent >= 64 * KiB);
        EXPECT_EQ(readable(), sent);
    }
    close(client);
    close(server);
}

TEST_CASE(lost_window_update)
{
    int raw = socket(AF_INET, SOCK_RAW, IPPROTO_TCP);
    if (raw < 0) {
        warnln("Skipping this test, since only root can create raw sockets");
        return;
    }

    auto [client, server] = connect_over_loopback();
    auto port_of = [](int fd) {
        sockaddr_in address {};
        socklen_t size = sizeof(address);
        VERIFY(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        return ntohs(address.sin_port);
    };
    auto client_port = port_of(client);
    auto server_port = port_of(server);

    // The peer has to respond every time, so repeat this more often than it sends duplicate ACKs.
    for (size_t round = 0; round < 7; ++round) {
        // Tell the client that the server has no space left. The server doesn't know about that, so it's the same as if the client
        // didn't get the packet which says that there is space again.
        struct [[gnu::packed]] {
            u16 source_port;
            u16 destination_port;
            u32 sequence_number;
            u32 ack_number;
            u8 data_offset;
            u8 flags;
            u16 window;
            u16 checksum;
            u16 urgent;
        } packet {};
        static_assert(sizeof(packet) == 20);
        packet.source_port = htons(server_port);
        packet.destination_port = htons(client_port);
        packet.data_offset = 5 << 4;
        packet.flags = 0x10;

        bool found = false;
        auto file = MUST(Core::File::open("/sys/kernel/net/tcp"sv, Core::File::OpenMode::Read));
        auto json = MUST(JsonValue::from_string(MUST(file->read_until_eof())));
        json.as_array().for_each([&](JsonValue const& value) {
            auto const& object = value.as_object();
            if (object.get_u32("local_port"sv) != client_port || object.get_u32("peer_port"sv) != server_port)
                return;
            packet.sequence_number = htonl(object.get_u32("ack_number"sv).value());
            packet.ack_number = htonl(object.get_u32("sequence_number"sv).value());
            found = true;
        });
        VERIFY(found);

        sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
        EXPECT_EQ(sendto(raw, &packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&address), sizeof(address)), static_cast<ssize_t>(sizeof(packet)));

        pollfd pfd { client, POLLOUT, 0 };
        for (size_t i = 0; i < 50 && poll(&pfd, 1, 0) == 1; ++i)
            usleep(10'000);
        EXPECT_EQ(poll(&pfd, 1, 0), 0);
        EXPECT_EQ(poll(&pfd, 1, 5'000), 1);

        u8 byte = round;
        EXPECT_EQ(send(client, &byte, 1, MSG_DONTWAIT), 1);
        byte = 0xff;
        pfd = { server, POLLIN, 0 };
        EXPECT_EQ(poll(&pfd, 1, 5'000), 1);
        EXPECT_EQ(recv(server, &byte, 1, MSG_DONTWAIT), 1);
        EXPECT_EQ(byte, round);
    }
    close(client);
    close(server);
    close(raw);
}

static void set_drop_loopback_packets(bool value)
{
    int fd = open("/sys/kernel/conf/drop_loopback_packets", O_WRONLY);
    EXPECT(fd >= 0);
    EXPECT_EQ(write(fd, value ? "1" : "0", 1), 1);
    close(fd);
}

TEST_CASE(lost_end_of_stream)
{
    if (geteuid() != 0) {
        warnln("Skipping this test, since only root can make the kernel drop packets");
        return;
    }

    // Nobody could use the loopback adapter anymore if we left this on.
    ScopeGuard stop_dropping_packets = [] { set_drop_loopback_packets(false); };
    for (bool other_direction_is_closed : { false, true }) {
        for (bool lose_data : { false, true }) {
            auto [client, server] = connect_over_loopback();
            char buffer[16];
            if (other_direction_is_closed) {
                EXPECT_EQ(shutdown(server, SHUT_WR), 0);
                EXPECT_EQ(read(client, buffer, sizeof(buffer)), 0);
            }
            if (!lose_data)
                EXPECT_EQ(write(client, "end", 3), 3);
            usleep(20'000);

            auto dropped_before = dropped_loopback_packets();
            set_drop_loopback_packets(true);
            if (lose_data)
                EXPECT_EQ(write(client, "end", 3), 3);
            EXPECT_EQ(close(client), 0);
            usleep(20'000);
            set_drop_loopback_packets(false);
            EXPECT(dropped_loopback_packets() >= dropped_before + (lose_data ? 2 : 1));

            size_t received = 0;
            ssize_t nread = -1;
            pollfd pfd { server, POLLIN, 0 };
            while (poll(&pfd, 1, 10'000) == 1) {
                nread = read(server, buffer, sizeof(buffer));
                if (nread <= 0)
                    break;
                received += nread;
            }
            EXPECT_EQ(received, 3u);
            EXPECT_EQ(nread, 0);
            close(server);
        }
    }
}

TEST_CASE(connect_to_itself)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    EXPECT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);

    // This may fail, but it must not wait forever.
    struct sigaction action {};
    action.sa_handler = [](int) {};
    sigaction(SIGALRM, &action, nullptr);
    alarm(10);
    int result = connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    EXPECT(result == 0 || errno == ECONNREFUSED);
    alarm(0);
    close(fd);
}

TEST_CASE(connect_again_after_address_in_use)
{
    sockaddr_in address { .sin_family = AF_INET, .sin_port = 0, .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    EXPECT_EQ(listen(listener, 2), 0);
    EXPECT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size), 0);

    sockaddr_in local { .sin_family = AF_INET, .sin_port = htons(1400), .sin_addr = { htonl(INADDR_LOOPBACK) }, .sin_zero = {} };
    int first = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_EQ(bind(first, reinterpret_cast<sockaddr*>(&local), sizeof(local)), 0);
    EXPECT_EQ(connect(first, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);

    int second = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_EQ(bind(second, reinterpret_cast<sockaddr*>(&local), sizeof(local)), 0);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(connect(second, reinterpret_cast<sockaddr*>(&address), sizeof(address)), -1);
        EXPECT_EQ(errno, EADDRINUSE);
    }
    close(second);
    close(first);
    close(listener);
}

TEST_CASE(many_open_sockets)
{
    // A process can't have more than 1024 file descriptors.
    constexpr size_t process_count = 5;
    constexpr size_t connections_per_process = 450;
    int ready[2];
    int done[2];
    VERIFY(pipe(ready) == 0);
    VERIFY(pipe(done) == 0);

    for (size_t i = 0; i < process_count; ++i) {
        pid_t pid = fork();
        VERIFY(pid >= 0);
        if (pid != 0)
            continue;
        close(done[1]);

        Vector<Connection> connections;
        for (size_t j = 0; j < connections_per_process; ++j)
            connections.append(connect_over_loopback());
        VERIFY(write(ready[1], "x", 1) == 1);

        // Wait until all of the sockets exist, and then use them.
        char byte;
        VERIFY(read(done[0], &byte, 1) == 0);
        for (auto [client, server] : connections) {
            VERIFY(write(client, "y", 1) == 1);
            VERIFY(read(server, &byte, 1) == 1);
            VERIFY(byte == 'y');
        }
        _exit(0);
    }

    close(ready[1]);
    size_t ready_count = 0;
    char byte;
    while (read(ready[0], &byte, 1) == 1)
        if (++ready_count == process_count)
            break;
    EXPECT_EQ(ready_count, process_count);
    close(done[1]);
    for (size_t i = 0; i < process_count; ++i) {
        int status = 0;
        VERIFY(wait(&status) > 0);
        EXPECT(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    close(ready[0]);
    close(done[0]);
}
