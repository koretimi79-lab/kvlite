#pragma once
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_set>

#include "store.hpp"

// TCP server. One thread accepts connections and a fixed pool serves them, each
// worker staying with one client until it disconnects. So `threads` is also the
// number of clients served at once; any others wait in the queue.
//
// Listens on 127.0.0.1 only, because there is no password or encryption.
class Server {
public:
    Server(Store& store, std::uint16_t port, std::size_t threads);  // port 0: any free port
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    void run();            // serves until stop(), then disconnects everyone
    void stop() noexcept;  // safe from another thread or a signal handler

    std::uint16_t port() const { return port_; }

private:
    void serve_client(int fd);
    void disconnect(int fd);

    Store& store_;
    const std::size_t threads_;
    int listen_fd_ = -1;
    int stop_pipe_[2] = {-1, -1};
    std::uint16_t port_ = 0;

    std::mutex clients_mutex_;
    std::unordered_set<int> clients_;  // open connections, so run() can end them
};
