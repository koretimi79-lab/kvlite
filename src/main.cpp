#include <charconv>
#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "server.hpp"
#include "store.hpp"

namespace {

constexpr const char* kUsage =
    "usage: kvlite [options]\n"
    "  --port N          port on 127.0.0.1            (default 6380)\n"
    "  --threads N       clients served at once       (default 8)\n"
    "  --capacity N      keys kept before LRU evicts  (default 1000000)\n"
    "  --wal PATH        write-ahead log file         (default kvlite.wal)\n"
    "  --sync MODE       off, flush or fsync          (default flush)\n"
    "                    off:   memory only, no log\n"
    "                    flush: survives a crash of kvlite\n"
    "                    fsync: also survives a power cut, much slower\n";

Server* g_server = nullptr;
void on_signal(int) { g_server->stop(); }

std::size_t parse_number(std::string_view text, std::size_t min, std::size_t max) {
    std::size_t value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < min || value > max)
        throw std::invalid_argument("bad number: " + std::string(text));
    return value;
}

}  // namespace

int main(int argc, char** argv) {
    StoreOptions options;
    options.wal_path = "kvlite.wal";
    std::size_t port = 6380;
    std::size_t threads = 8;

    try {
        bool use_wal = true;
        for (int i = 1; i < argc; ++i) {
            const std::string flag = argv[i];
            if (flag == "--help" || flag == "-h") {
                std::cout << kUsage;
                return 0;
            }
            if (i + 1 >= argc) throw std::invalid_argument("missing value or bad option: " + flag);
            const std::string value = argv[++i];
            if (flag == "--port") port = parse_number(value, 0, 65535);
            else if (flag == "--threads") threads = parse_number(value, 1, 4096);
            else if (flag == "--capacity") options.capacity = parse_number(value, 1, SIZE_MAX / 4);
            else if (flag == "--wal") options.wal_path = value;
            else if (flag == "--sync" && value == "off") use_wal = false;
            else if (flag == "--sync" && value == "flush") options.sync = SyncMode::Flush;
            else if (flag == "--sync" && value == "fsync") options.sync = SyncMode::Fsync;
            else throw std::invalid_argument("bad option: " + flag + " " + value);
        }
        if (options.wal_path.empty()) throw std::invalid_argument("--wal needs a path");
        if (!use_wal) options.wal_path.clear();
    } catch (const std::exception& e) {
        std::cerr << "kvlite: " << e.what() << "\n" << kUsage;
        return 2;
    }

    try {
        Store store(options);
        if (store.recovered_dropped_bytes() > 0) {
            std::cerr << "kvlite: dropped an unfinished write at the end of the log ("
                      << store.recovered_dropped_bytes() << " bytes)\n";
        }
        Server server(store, static_cast<std::uint16_t>(port), threads);
        g_server = &server;
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::cout << "KVLite on 127.0.0.1:" << server.port() << ", " << store.size()
                  << " keys recovered, " << threads << " threads. Ctrl-C stops it." << std::endl;
        server.run();
        std::signal(SIGINT, SIG_DFL);
        std::signal(SIGTERM, SIG_DFL);
        std::cout << "KVLite stopped." << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "kvlite: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
