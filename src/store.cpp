#include "store.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

void check_key(const std::string& key) {
    bool bad = key.empty() || std::any_of(key.begin(), key.end(), [](unsigned char c) {
        return c <= ' ' || c == 127;
    });
    if (bad) throw std::invalid_argument("key must not be empty or contain spaces");
}

// A line break inside a value would split its log record in two.
void check_value(const std::string& value) {
    if (value.find_first_of("\r\n") != std::string::npos)
        throw std::invalid_argument("value must not contain line breaks");
}

}  // namespace

Store::Store(StoreOptions options)
    : options_(std::move(options)),
      cache_(options_.capacity),
      compact_at_(options_.compact_min_records) {
    if (options_.wal_path.empty()) return;

    wal_ = std::make_unique<Wal>(options_.wal_path, options_.sync);
    bool evicted = false;
    wal_->replay([&](Record r) {
        if (r.op == Record::Op::Del) {
            cache_.erase(r.key);
            return;
        }
        evicted = evicted || cache_.victim_for(r.key).has_value();
        cache_.put(r.key, std::move(r.value));
    });
    // Replay only evicts if the capacity was lowered since the log was written.
    // Rewrite the log so it agrees with memory again.
    if (evicted) compact_locked();
    else maybe_compact_locked();
}

void Store::set(const std::string& key, std::string value) {
    check_key(key);
    check_value(value);
    std::unique_lock lock(mutex_);
    if (wal_) {
        std::vector<Record> records;
        // Log the eviction too. GETs reorder the cache but are not logged, so
        // replay alone could pick a different key to evict than we do now.
        if (auto victim = cache_.victim_for(key))
            records.push_back({Record::Op::Del, *victim, ""});
        records.push_back({Record::Op::Set, key, value});
        wal_->append(records);  // log first; if this throws, memory is untouched
    }
    cache_.put(key, std::move(value));
    maybe_compact_locked();
}

std::optional<std::string> Store::get(const std::string& key) {
    std::unique_lock lock(mutex_);  // exclusive on purpose, see store.hpp
    return cache_.get(key);
}

bool Store::del(const std::string& key) {
    std::unique_lock lock(mutex_);
    if (!cache_.contains(key)) return false;
    if (wal_) wal_->append({{Record::Op::Del, key, ""}});
    cache_.erase(key);
    maybe_compact_locked();
    return true;
}

std::size_t Store::size() const {
    std::shared_lock lock(mutex_);
    return cache_.size();
}

std::size_t Store::log_records() const {
    std::shared_lock lock(mutex_);
    return wal_ ? wal_->record_count() : 0;
}

std::size_t Store::recovered_dropped_bytes() const {
    std::shared_lock lock(mutex_);
    return wal_ ? wal_->dropped_bytes() : 0;
}

void Store::compact() {
    std::unique_lock lock(mutex_);
    compact_locked();
}

void Store::compact_locked() {
    if (!wal_) return;
    // Copies the data once, which is simple but briefly doubles memory use.
    std::vector<Record> records;
    records.reserve(cache_.size());
    cache_.for_each_oldest_first([&](const std::string& k, const std::string& v) {
        records.push_back({Record::Op::Set, k, v});
    });
    wal_->rewrite(records);
    // Wait until the log doubles, so the cost is spread over many writes.
    compact_at_ = std::max(options_.compact_min_records, 2 * cache_.size());
}

void Store::maybe_compact_locked() {
    if (!wal_ || wal_->record_count() < compact_at_) return;
    if (wal_->record_count() < 2 * cache_.size()) return;  // little to gain yet
    try {
        compact_locked();
    } catch (const std::exception& e) {
        // The caller's write is already safe in the old log, so do not fail it.
        std::cerr << "kvlite: compaction failed: " << e.what() << "\n";
        compact_at_ = wal_->record_count() + options_.compact_min_records;
    }
}
