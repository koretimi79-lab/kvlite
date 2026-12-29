#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "lru_cache.hpp"

TEST(LRUCache, GetOnMissingKeyIsEmpty) {
    LRUCache cache(2);
    EXPECT_EQ(cache.get("nope"), std::nullopt);
}

TEST(LRUCache, PutThenGet) {
    LRUCache cache(2);
    cache.put("a", "1");
    EXPECT_EQ(cache.get("a"), "1");
}

TEST(LRUCache, UpdateReplacesValueWithoutGrowing) {
    LRUCache cache(2);
    cache.put("a", "1");
    cache.put("a", "2");
    EXPECT_EQ(cache.get("a"), "2");
    EXPECT_EQ(cache.size(), 1u);
}

TEST(LRUCache, EvictsTheOldestKeyWhenFull) {
    LRUCache cache(2);
    cache.put("a", "1");
    cache.put("b", "2");
    cache.put("c", "3");
    EXPECT_EQ(cache.get("a"), std::nullopt);
    EXPECT_EQ(cache.get("b"), "2");
    EXPECT_EQ(cache.get("c"), "3");
}

TEST(LRUCache, GetProtectsAKeyFromEviction) {
    LRUCache cache(2);
    cache.put("a", "1");
    cache.put("b", "2");
    cache.get("a");
    cache.put("c", "3");
    EXPECT_EQ(cache.get("a"), "1");
    EXPECT_EQ(cache.get("b"), std::nullopt);
}

TEST(LRUCache, UpdateMovesAKeyToTheFront) {
    LRUCache cache(2);
    cache.put("a", "1");
    cache.put("b", "2");
    cache.put("a", "9");
    cache.put("c", "3");
    EXPECT_EQ(cache.get("a"), "9");
    EXPECT_EQ(cache.get("b"), std::nullopt);
}

TEST(LRUCache, CapacityOneKeepsOnlyTheNewest) {
    LRUCache cache(1);
    cache.put("a", "1");
    cache.put("b", "2");
    EXPECT_EQ(cache.get("a"), std::nullopt);
    EXPECT_EQ(cache.get("b"), "2");
}

TEST(LRUCache, CapacityZeroIsRejected) {
    EXPECT_THROW(LRUCache cache(0), std::invalid_argument);
}

TEST(LRUCache, EraseRemovesOnceAndFreesSpace) {
    LRUCache cache(2);
    cache.put("a", "1");
    cache.put("b", "2");
    EXPECT_TRUE(cache.erase("a"));
    EXPECT_FALSE(cache.erase("a"));
    cache.put("c", "3");
    EXPECT_EQ(cache.get("b"), "2");  // no eviction was needed
}

TEST(LRUCache, VictimForPredictsTheEviction) {
    LRUCache cache(2);
    cache.put("a", "1");
    EXPECT_EQ(cache.victim_for("z"), std::nullopt);  // not full
    cache.put("b", "2");
    EXPECT_EQ(cache.victim_for("a"), std::nullopt);  // an update evicts nothing
    EXPECT_EQ(cache.victim_for("z"), "a");
}

// Compares thousands of random operations with a slow but obvious version.
TEST(LRUCache, MatchesASimpleModel) {
    constexpr std::size_t kCapacity = 8;
    LRUCache cache(kCapacity);
    std::vector<std::pair<std::string, std::string>> model;  // most recent first
    std::mt19937 rng(42);

    for (int i = 0; i < 20'000; ++i) {
        std::string key = "k" + std::to_string(rng() % 16);
        auto it = std::find_if(model.begin(), model.end(), [&](auto& e) { return e.first == key; });
        switch (rng() % 3) {
            case 0: {
                std::string value = std::to_string(i);
                if (it != model.end()) model.erase(it);
                else if (model.size() == kCapacity) model.pop_back();
                model.insert(model.begin(), {key, value});
                cache.put(key, value);
                break;
            }
            case 1:
                if (it == model.end()) {
                    ASSERT_EQ(cache.get(key), std::nullopt);
                } else {
                    std::rotate(model.begin(), it, it + 1);
                    ASSERT_EQ(cache.get(key), model.front().second);
                }
                break;
            default:
                ASSERT_EQ(cache.erase(key), it != model.end());
                if (it != model.end()) model.erase(it);
        }
        ASSERT_EQ(cache.size(), model.size());
    }
}
