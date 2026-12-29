// Prints Markdown tables of throughput and latency.
//   kvlite_bench              engine and network, about 1,000,000 operations a row
//   kvlite_bench --quick      1% of the work, to check that it runs
// Run it from the disk you want to measure: the log is written to this directory.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#include "client.hpp"
#include "server.hpp"
#include "store.hpp"

namespace {

using Clock = std::chrono::steady_clock;
constexpr const char* kLogPath = "kvlite-bench.wal";
constexpr std::size_t kKeys = 100'000;  // all of them fit, so GETs always hit
const std::string kValue(100, 'x');

std::string cpu_name() {
#ifdef __APPLE__
    char name[256] = {};
    std::size_t size = sizeof name;
    if (::sysctlbyname("machdep.cpu.brand_string", name, &size, nullptr, 0) == 0) return name;
#else
    std::ifstream in("/proc/cpuinfo");
    for (std::string line; std::getline(in, line);)
        if (line.rfind("model name", 0) == 0) return line.substr(line.find(':') + 2);
#endif
    return "unknown CPU";
}

void remove_log() {
    std::filesystem::remove(kLogPath);
    std::filesystem::remove(std::string(kLogPath) + ".lock");
}

std::string key_name(std::size_t i) { return "key:" + std::to_string(i); }

struct Result {
    double ops_per_sec, p50_us, p99_us;
};

// Splits total operations over the threads and times each one separately.
// op(thread, key, n) performs the n-th operation of that thread.
Result measure(int threads, std::size_t total,
               const std::function<void(int, const std::string&, std::size_t)>& op) {
    const std::size_t per_thread = total / threads;
    std::vector<std::vector<std::uint32_t>> nanos(threads);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            // Prepare the keys first so making strings is not part of the timing.
            std::mt19937 rng(1234 + t);
            std::vector<std::string> keys;
            keys.reserve(per_thread);
            for (std::size_t i = 0; i < per_thread; ++i) keys.push_back(key_name(rng() % kKeys));
            nanos[t].reserve(per_thread);
            ++ready;
            while (!go) std::this_thread::yield();
            for (std::size_t i = 0; i < per_thread; ++i) {
                auto start = Clock::now();
                op(t, keys[i], i);
                auto took = std::chrono::nanoseconds(Clock::now() - start).count();
                nanos[t].push_back(static_cast<std::uint32_t>(std::min<long long>(took, UINT32_MAX)));
            }
        });
    }
    while (ready < threads) std::this_thread::yield();
    auto start = Clock::now();
    go = true;
    for (auto& w : workers) w.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();

    std::vector<std::uint32_t> all;
    for (auto& n : nanos) all.insert(all.end(), n.begin(), n.end());
    std::sort(all.begin(), all.end());
    auto percentile = [&](double p) { return all[static_cast<std::size_t>(p * (all.size() - 1))] / 1000.0; };
    return {all.size() / seconds, percentile(0.50), percentile(0.99)};
}

struct LogMode {
    const char* name;
    bool on;
    SyncMode sync;
    std::size_t write_divisor;  // fsync is so slow that it gets fewer writes
};

StoreOptions options_for(const LogMode& mode) {
    remove_log();
    StoreOptions options;
    options.capacity = 2 * kKeys;
    options.sync = mode.sync;
    if (mode.on) options.wal_path = kLogPath;
    return options;
}

void fill(Store& store) {
    for (std::size_t i = 0; i < kKeys; ++i) store.set(key_name(i), kValue);
}

void engine_bench(std::size_t total) {
    std::printf("### Engine (direct calls, no network)\n\n");
    std::printf("| Log | Threads | Command | Operations | Ops/sec | p50 (us) | p99 (us) |\n");
    std::printf("|---|---:|---|---:|---:|---:|---:|\n");
    for (LogMode mode : {LogMode{"off", false, SyncMode::Flush, 1},
                         LogMode{"flush", true, SyncMode::Flush, 1},
                         LogMode{"fsync", true, SyncMode::Fsync, 50}}) {
        for (int threads : {1, 8}) {
            StoreOptions options = options_for(mode);
            {   // Load the keys without fsync, then reopen in the mode being measured.
                StoreOptions loading = options;
                loading.sync = SyncMode::Flush;
                if (mode.on) { Store store(loading); fill(store); }
            }
            Store store(options);
            if (!mode.on) fill(store);
            const std::size_t writes = total / mode.write_divisor;
            Result set = measure(threads, writes,
                [&](int, const std::string& k, std::size_t) { store.set(k, kValue); });
            Result get = measure(threads, total,
                [&](int, const std::string& k, std::size_t) { store.get(k); });
            std::printf("| %s | %d | SET | %zu | %.0f | %.2f | %.2f |\n", mode.name, threads, writes,
                        set.ops_per_sec, set.p50_us, set.p99_us);
            std::printf("| %s | %d | GET | %zu | %.0f | %.2f | %.2f |\n", mode.name, threads, total,
                        get.ops_per_sec, get.p50_us, get.p99_us);
            std::fflush(stdout);
        }
    }
}

void network_bench(std::size_t total) {
    std::printf("\n### Server (TCP on localhost, log = flush, half SET and half GET)\n\n");
    std::printf("| Clients | Operations | Ops/sec | p50 (us) | p99 (us) |\n");
    std::printf("|---:|---:|---:|---:|---:|\n");
    for (int clients : {1, 8, 64, 256}) {
        Store store(options_for({"flush", true, SyncMode::Flush, 1}));
        fill(store);
        Server server(store, 0, clients);  // one server thread per client
        std::thread server_thread([&] { server.run(); });
        std::vector<std::unique_ptr<Client>> connections;
        for (int i = 0; i < clients; ++i) {
            connections.push_back(std::make_unique<Client>(server.port()));
            connections.back()->ask("PING");
        }
        std::atomic<std::size_t> errors{0};
        Result r = measure(clients, total, [&](int t, const std::string& k, std::size_t n) {
            const bool write = n % 2 == 0;
            std::string reply = connections[t]->ask(write ? "SET " + k + " " + kValue : "GET " + k);
            if (reply != (write ? "OK" : kValue)) ++errors;
        });
        std::printf("| %d | %zu | %.0f | %.1f | %.1f |\n", clients, total / clients * clients,
                    r.ops_per_sec, r.p50_us, r.p99_us);
        if (errors > 0) std::printf("\n%zu WRONG REPLIES\n", errors.load());
        std::fflush(stdout);
        connections.clear();
        server.stop();
        server_thread.join();
    }
}

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
    const std::size_t total = quick ? 10'000 : 1'000'000;
    std::printf("Machine: %s, %u hardware threads. Values are %zu bytes, %zu keys.\n\n",
                cpu_name().c_str(), std::thread::hardware_concurrency(), kValue.size(), kKeys);
    engine_bench(total);
    network_bench(total);
    remove_log();
}
