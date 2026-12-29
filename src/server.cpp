#include "server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "protocol.hpp"
#include "thread_pool.hpp"

namespace {

constexpr std::size_t kMaxLine = 1 << 20;  // 1 MiB, so one client cannot use up all memory

[[noreturn]] void throw_errno(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

bool send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        ssize_t n = ::send(fd, data.data(), data.size(), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

void close_if_open(int& fd) {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

}  // namespace

Server::Server(Store& store, std::uint16_t port, std::size_t threads)
    : store_(store), threads_(threads) {
    // Writing to a client that vanished raises SIGPIPE, which kills the process
    // by default. Ignored, send() just returns an error.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        if (::pipe(stop_pipe_) != 0) throw_errno("pipe");
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) throw_errno("socket");
        // accept() must never block: a client can leave between poll() and accept().
        if (::fcntl(listen_fd_, F_SETFL, O_NONBLOCK) != 0) throw_errno("fcntl");

        int yes = 1;  // allow a restart right after a crash, without "address in use"
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
            throw_errno("bind");
        if (::listen(listen_fd_, SOMAXCONN) != 0) throw_errno("listen");

        socklen_t len = sizeof addr;
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
            throw_errno("getsockname");
        port_ = ntohs(addr.sin_port);
    } catch (...) {
        close_if_open(listen_fd_);
        close_if_open(stop_pipe_[0]);
        close_if_open(stop_pipe_[1]);
        throw;
    }
}

Server::~Server() {
    close_if_open(listen_fd_);
    close_if_open(stop_pipe_[0]);
    close_if_open(stop_pipe_[1]);
}

void Server::stop() noexcept {
    // A signal handler may not lock a mutex, but it may write to a pipe.
    char byte = 0;
    [[maybe_unused]] ssize_t n = ::write(stop_pipe_[1], &byte, 1);
}

void Server::run() {
    ThreadPool pool(threads_);

    while (true) {
        pollfd fds[2] = {{listen_fd_, POLLIN, 0}, {stop_pipe_[0], POLLIN, 0}};
        if (::poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            throw_errno("poll");
        }
        if (fds[1].revents) break;
        if (!fds[0].revents) continue;

        int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            // Out of file descriptors: wait for a client to leave, do not spin.
            if (errno == EMFILE || errno == ENFILE)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        // macOS hands the listener's non-blocking flag to the new socket; Linux does not.
        ::fcntl(fd, F_SETFL, 0);
        int yes = 1;  // send small replies now instead of waiting to fill a packet
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
        {
            std::lock_guard lock(clients_mutex_);
            clients_.insert(fd);
        }
        pool.submit([this, fd] {
            try {
                serve_client(fd);
            } catch (const std::exception& e) {
                std::cerr << "kvlite: dropping client: " << e.what() << "\n";
            }
            disconnect(fd);
        });
    }

    // Workers may be blocked reading from idle clients. Shutting the sockets down
    // wakes them, and then the pool's destructor can join its threads.
    std::lock_guard lock(clients_mutex_);
    for (int fd : clients_) ::shutdown(fd, SHUT_RDWR);
}

void Server::disconnect(int fd) {
    // Erase and close together. Otherwise the OS could reuse the number for a new
    // client in between, and we would erase that one.
    std::lock_guard lock(clients_mutex_);
    clients_.erase(fd);
    ::close(fd);
}

void Server::serve_client(int fd) {
    std::string buffer;  // received but not yet processed
    char chunk[16 * 1024];

    while (true) {
        ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;  // disconnected; an unfinished line is discarded

        // TCP is a byte stream: one recv() can hold half a command or fifty.
        std::size_t scan_from = buffer.size();
        buffer.append(chunk, static_cast<std::size_t>(n));

        std::string replies;
        bool closing = false;
        std::size_t start = 0;
        std::size_t newline;
        while (!closing && (newline = buffer.find('\n', scan_from)) != std::string::npos) {
            Reply reply = execute(store_, std::string_view(buffer).substr(start, newline - start));
            replies += reply.text;
            replies += '\n';
            closing = reply.close;
            start = scan_from = newline + 1;
        }
        buffer.erase(0, start);

        if (!closing && buffer.size() > kMaxLine) {
            replies += "ERR line too long\n";
            closing = true;
        }
        if (!replies.empty() && !send_all(fd, replies)) return;
        if (closing) return;
    }
}
