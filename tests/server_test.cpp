#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "client.hpp"
#include "server.hpp"
#include "thread_pool.hpp"

namespace {

// Runs a server on a free port in the background for one test.
struct RunningServer {
    explicit RunningServer(std::size_t threads = 4)
        : server(store, 0, threads), thread([this] { server.run(); }) {}
    ~RunningServer() { shut_down(); }
    void shut_down() {
        if (!thread.joinable()) return;
        server.stop();
        thread.join();
    }
    std::uint16_t port() const { return server.port(); }

    Store store{StoreOptions{}};
    Server server;
    std::thread thread;
};

}  // namespace

TEST(ThreadPool, RunsEveryTaskBeforeItIsDestroyed) {
    std::atomic<int> count{0};
    {
        ThreadPool pool(4);
        for (int i = 0; i < 1000; ++i) pool.submit([&] { ++count; });
    }
    EXPECT_EQ(count, 1000);
}

TEST(Server, AnswersOverTcp) {
    RunningServer s;
    Client client(s.port());
    EXPECT_EQ(client.ask("SET name koretimi"), "OK");
    EXPECT_EQ(client.ask("GET name"), "koretimi");
    EXPECT_EQ(client.ask("GET other"), "NIL");
    EXPECT_EQ(client.ask("bogus"), "ERR unknown command");
    EXPECT_EQ(client.ask(""), "ERR empty command");
    EXPECT_EQ(client.ask("GET name"), "koretimi");  // errors do not end the session
}

TEST(Server, HandlesSplitAndBatchedCommands) {
    RunningServer s;
    Client client(s.port());
    client.send_raw("SET ke");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    client.send_raw("y val\nGET key\nPI");
    EXPECT_EQ(client.read_line(), "OK");
    EXPECT_EQ(client.read_line(), "val");
    client.send_raw("NG\n");
    EXPECT_EQ(client.read_line(), "PONG");
}

TEST(Server, SurvivesClientsThatDisconnectSuddenly) {
    RunningServer s(2);
    for (int i = 0; i < 50; ++i) {
        Client client(s.port());
        // Leaves with replies unread and a command half sent.
        client.send_raw("SET a 1\nGET a\nGET a\nSET half-writ");
    }
    Client client(s.port());
    EXPECT_EQ(client.ask("GET a"), "1");
    EXPECT_EQ(client.ask("SIZE"), "1");  // the half command was not run
}

TEST(Server, QuitClosesTheConnection) {
    RunningServer s;
    Client client(s.port());
    EXPECT_EQ(client.ask("QUIT"), "BYE");
    EXPECT_THROW(client.read_line(), std::runtime_error);
}

TEST(Server, RejectsAnEndlessLine) {
    RunningServer s;
    Client client(s.port());
    client.send_raw(std::string((1 << 20) + 1, 'x'));
    EXPECT_EQ(client.read_line(), "ERR line too long");
    EXPECT_THROW(client.read_line(), std::runtime_error);
}

TEST(Server, ServesManyConnectedClientsAtOnce) {
    constexpr int kClients = 64;
    RunningServer s(kClients);
    // Everyone stays connected, so this only passes if 64 are served together.
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < kClients; ++i) {
        clients.push_back(std::make_unique<Client>(s.port()));
        ASSERT_EQ(clients.back()->ask("PING"), "PONG");
    }
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kClients; ++i) {
        threads.emplace_back([&, i] {
            for (int n = 0; n < 50; ++n) {
                std::string key = "c" + std::to_string(i);
                if (clients[i]->ask("SET " + key + " " + std::to_string(n)) != "OK") ++wrong;
                if (clients[i]->ask("GET " + key) != std::to_string(n)) ++wrong;
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(s.store.size(), static_cast<std::size_t>(kClients));
}

TEST(Server, ExtraClientsWaitForAFreeThread) {
    RunningServer s(1);
    auto first = std::make_unique<Client>(s.port());
    EXPECT_EQ(first->ask("PING"), "PONG");
    Client second(s.port());
    second.send_raw("PING\n");
    first.reset();
    EXPECT_EQ(second.read_line(), "PONG");
}

TEST(Server, StopsPromptlyWithIdleClientsConnected) {
    RunningServer s(2);
    Client served(s.port());
    EXPECT_EQ(served.ask("PING"), "PONG");
    Client queued_a(s.port()), queued_b(s.port());
    s.shut_down();  // hangs here, and times out, if a worker is never woken
    EXPECT_THROW(served.read_line(), std::runtime_error);
}

TEST(Server, PortInUseIsReported) {
    RunningServer s;
    Store other{StoreOptions{}};
    EXPECT_THROW(Server(other, s.port(), 1), std::system_error);
}
