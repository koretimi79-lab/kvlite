#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include "store.hpp"
#include "temp_dir.hpp"

namespace {

StoreOptions with_log(const TempDir& dir, std::size_t capacity = 1000) {
    StoreOptions options;
    options.capacity = capacity;
    options.wal_path = dir.file("kvlite.wal");
    return options;
}

}  // namespace

TEST(Store, SetGetDelInMemory) {
    Store store({});
    store.set("a", "1");
    EXPECT_EQ(store.get("a"), "1");
    EXPECT_TRUE(store.del("a"));
    EXPECT_FALSE(store.del("a"));
    EXPECT_EQ(store.get("a"), std::nullopt);
}

TEST(Store, RejectsInputThatWouldCorruptTheLog) {
    Store store({});
    EXPECT_THROW(store.set("", "v"), std::invalid_argument);
    EXPECT_THROW(store.set("two words", "v"), std::invalid_argument);
    EXPECT_THROW(store.set("k", "line\nbreak"), std::invalid_argument);
    EXPECT_EQ(store.size(), 0u);
}

TEST(Store, RecoversEveryKeyAfterRestart) {
    TempDir dir;
    {
        Store store(with_log(dir));
        for (int i = 0; i < 500; ++i) store.set("k" + std::to_string(i), "v" + std::to_string(i));
        store.set("k1", "updated");
        store.del("k2");
    }
    Store store(with_log(dir));
    EXPECT_EQ(store.size(), 499u);
    EXPECT_EQ(store.get("k1"), "updated");
    EXPECT_EQ(store.get("k2"), std::nullopt);
    for (int i = 3; i < 500; ++i) ASSERT_EQ(store.get("k" + std::to_string(i)), "v" + std::to_string(i));
}

// Replaying only the SETs would evict "a" here, because the GET is not logged.
TEST(Store, RecoveryKeepsTheKeysTheLiveStoreKept) {
    TempDir dir;
    {
        Store store(with_log(dir, 2));
        store.set("a", "1");
        store.set("b", "2");
        store.get("a");
        store.set("c", "3");  // evicts b
    }
    Store store(with_log(dir, 2));
    EXPECT_EQ(store.get("a"), "1");
    EXPECT_EQ(store.get("b"), std::nullopt);
    EXPECT_EQ(store.get("c"), "3");
}

TEST(Store, RandomOperationsWithEvictionsAndCompactionsSurviveRestarts) {
    TempDir dir;
    StoreOptions options = with_log(dir, 20);
    options.compact_min_records = 50;
    std::mt19937 rng(7);
    std::map<std::string, std::string> before;
    for (int round = 0; round < 20; ++round) {
        Store store(options);
        ASSERT_EQ(store.size(), before.size());
        for (const auto& [k, v] : before) ASSERT_EQ(store.get(k), v);
        for (int i = 0; i < 300; ++i) {
            std::string key = "k" + std::to_string(rng() % 40);
            int op = rng() % 4;
            if (op < 2) store.set(key, std::to_string(rng()));
            else if (op == 2) store.get(key);
            else store.del(key);
        }
        before.clear();
        for (int k = 0; k < 40; ++k) {
            std::string key = "k" + std::to_string(k);
            if (auto v = store.get(key)) before[key] = *v;
        }
    }
}

TEST(Store, LoweredCapacityStaysConsistentAcrossRestarts) {
    TempDir dir;
    {
        Store store(with_log(dir, 10));
        for (int i = 0; i < 10; ++i) store.set("k" + std::to_string(i), "v");
    }
    { EXPECT_EQ(Store(with_log(dir, 3)).size(), 3u); }
    Store store(with_log(dir, 10));  // evicted keys must not come back
    EXPECT_EQ(store.size(), 3u);
    EXPECT_EQ(store.get("k9"), "v");
}

TEST(Store, CompactionShrinksTheLogAndKeepsLruOrder) {
    TempDir dir;
    {
        Store store(with_log(dir, 3));
        for (int i = 0; i < 50; ++i) store.set("a", std::to_string(i));
        store.set("b", "2");
        store.set("c", "3");
        store.get("a");  // oldest is now b
        store.compact();
        EXPECT_EQ(store.log_records(), 3u);
    }
    Store store(with_log(dir, 3));
    store.set("d", "4");
    EXPECT_EQ(store.get("b"), std::nullopt);
    EXPECT_EQ(store.get("a"), "49");
}

TEST(Store, CompactsByItself) {
    TempDir dir;
    StoreOptions options = with_log(dir);
    options.compact_min_records = 100;
    Store store(options);
    for (int i = 0; i < 1000; ++i) store.set("same", std::to_string(i));
    EXPECT_LE(store.log_records(), 100u);
    EXPECT_EQ(store.get("same"), "999");
}

// A real crash: a child process writes until it is killed with SIGKILL, which it
// cannot catch or clean up after. Every write it had finished must come back.
TEST(Store, SurvivesSigkillInTheMiddleOfWriting) {
    for (int round = 0; round < 5; ++round) {
        TempDir dir;
        StoreOptions options = with_log(dir, 1'000'000);
        options.compact_min_records = 500;  // so the kill can also hit a compaction
        int acks[2];
        ASSERT_EQ(::pipe(acks), 0);

        pid_t child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            ::close(acks[0]);
            try {
                Store store(options);
                for (int i = 0;; ++i) {
                    store.set("k" + std::to_string(i), "v" + std::to_string(i));
                    store.set("counter", std::to_string(i));
                    if (::write(acks[1], &i, sizeof i) != sizeof i) ::_exit(1);
                }
            } catch (...) {
            }
            ::_exit(1);
        }

        ::close(acks[1]);
        int last_ack = -1;
        int value;
        const int target = 2000 + round * 777;
        while (last_ack < target && ::read(acks[0], &value, sizeof value) == sizeof value)
            last_ack = value;
        ::kill(child, SIGKILL);
        while (::read(acks[0], &value, sizeof value) == sizeof value) last_ack = value;
        ::close(acks[0]);
        int status = 0;
        ::waitpid(child, &status, 0);
        ASSERT_TRUE(WIFSIGNALED(status));
        ASSERT_GE(last_ack, target);

        Store store(options);
        for (int i = 0; i <= last_ack; ++i)
            ASSERT_EQ(store.get("k" + std::to_string(i)), "v" + std::to_string(i));
        // One more write may have finished without its acknowledgement being sent.
        EXPECT_GE(std::stoi(store.get("counter").value()), last_ack);
        EXPECT_LE(std::stoi(store.get("counter").value()), last_ack + 1);
    }
}

// Run under ThreadSanitizer to check the locking.
TEST(Store, ConcurrentUseLosesNothing) {
    TempDir dir;
    StoreOptions options = with_log(dir, 100'000);
    options.compact_min_records = 1000;
    constexpr int kThreads = 8;
    constexpr int kPerThread = 1000;
    {
        Store store(options);
        std::atomic<int> wrong{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < kPerThread; ++i) {
                    std::string key = std::to_string(t) + "-" + std::to_string(i);
                    store.set(key, key);
                    store.get("shared");
                    store.set("shared", key);
                    if (store.get(key) != key) ++wrong;
                    if (i % 10 == 0 && !store.del(key)) ++wrong;
                    if (store.size() == 0) ++wrong;
                }
            });
        }
        for (auto& t : threads) t.join();
        EXPECT_EQ(wrong, 0);
    }
    Store store(options);
    EXPECT_EQ(store.size(), kThreads * kPerThread * 9 / 10 + 1u);
}
