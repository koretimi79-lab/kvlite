#pragma once
#include <cstddef>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>

#include "lru_cache.hpp"
#include "wal.hpp"

struct StoreOptions {
    std::size_t capacity = 1'000'000;          // maximum number of keys
    std::string wal_path;                      // empty means memory only
    SyncMode sync = SyncMode::Flush;
    std::size_t compact_min_records = 100'000; // never compact a log shorter than this
};

// Thread-safe key-value store: an LRU cache plus an optional write-ahead log.
class Store {
public:
    explicit Store(StoreOptions options);  // replays the log if there is one

    // Keys: not empty, no spaces or control characters. Values: no line breaks.
    // Throws std::invalid_argument otherwise, and std::exception if the log
    // cannot be written, in which case memory is left unchanged.
    void set(const std::string& key, std::string value);
    std::optional<std::string> get(const std::string& key);
    bool del(const std::string& key);  // false if the key was not there

    std::size_t size() const;
    std::size_t log_records() const;
    std::size_t recovered_dropped_bytes() const;
    void compact();  // rewrite the log with only the current keys

private:
    void compact_locked();
    void maybe_compact_locked();

    const StoreOptions options_;
    // size() takes this shared. get() must take it exclusively, because an LRU
    // read also reorders the list.
    mutable std::shared_mutex mutex_;
    LRUCache cache_;
    std::unique_ptr<Wal> wal_;
    std::size_t compact_at_;
};
