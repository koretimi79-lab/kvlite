#pragma once
#include <cstddef>
#include <list>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

// Fixed-capacity cache that evicts the least recently used key.
//
// items_ is a doubly linked list, most recently used at the front.
// map_ finds a key's list node in O(1), and splice() relinks that node to the
// front in O(1) without copying it or invalidating any iterator. Together they
// make every operation O(1) on average.
//
// Not thread-safe: Store does the locking.
class LRUCache {
public:
    explicit LRUCache(std::size_t capacity) : cap_(capacity) {
        if (capacity == 0) throw std::invalid_argument("capacity must be at least 1");
    }

    // Not const: reading a key makes it the most recently used.
    std::optional<std::string> get(const std::string& key) {
        auto it = map_.find(key);
        if (it == map_.end()) return std::nullopt;
        items_.splice(items_.begin(), items_, it->second);
        return it->second->second;
    }

    void put(const std::string& key, std::string value) {
        if (auto it = map_.find(key); it != map_.end()) {
            it->second->second = std::move(value);
            items_.splice(items_.begin(), items_, it->second);
            return;
        }
        if (items_.size() == cap_) {
            map_.erase(items_.back().first);
            items_.pop_back();
        }
        items_.emplace_front(key, std::move(value));
        map_[key] = items_.begin();
    }

    bool erase(const std::string& key) {
        auto it = map_.find(key);
        if (it == map_.end()) return false;
        items_.erase(it->second);
        map_.erase(it);
        return true;
    }

    // The key that put(key, ...) would evict, if any. The store logs it first.
    std::optional<std::string> victim_for(const std::string& key) const {
        if (items_.size() < cap_ || map_.count(key)) return std::nullopt;
        return items_.back().first;
    }

    bool contains(const std::string& key) const { return map_.count(key) != 0; }
    std::size_t size() const { return items_.size(); }

    // Oldest first, so replaying the visits in order rebuilds the same LRU order.
    template <typename Fn>
    void for_each_oldest_first(Fn fn) const {
        for (auto it = items_.rbegin(); it != items_.rend(); ++it) fn(it->first, it->second);
    }

private:
    std::size_t cap_;
    std::list<std::pair<std::string, std::string>> items_;
    std::unordered_map<std::string, std::list<std::pair<std::string, std::string>>::iterator> map_;
};
