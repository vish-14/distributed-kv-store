#include "store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <random>

TEST(Store, LazyExpiryRemovesTheKeyAndReportsIt) {
  Store s;
  std::vector<std::string> removed;
  s.setRemovalHook([&](const std::string& k) { removed.push_back(k); });
  s.setExpiry(s.set("k", "v"), 1000);
  EXPECT_NE(s.lookup("k", 999), nullptr);
  EXPECT_EQ(s.lookup("k", 1000), nullptr);
  EXPECT_EQ(s.size(), 0u);
  EXPECT_EQ(removed, std::vector<std::string>{"k"});
}

TEST(Store, FollowerHidesExpiredKeysButKeepsThem) {
  Store s;
  s.setOwnsExpiry(false);
  s.setExpiry(s.set("k", "v"), 1000);
  EXPECT_EQ(s.lookup("k", 5000), nullptr);
  EXPECT_EQ(s.expireCycle(5000), 0u);
  EXPECT_EQ(s.size(), 1u);
  EXPECT_NE(s.lookup("k", 0), nullptr);  // the replication stream still sees it
}

TEST(Store, SampledExpiryRemovesKeysNobodyReads) {
  Store s;
  for (int i = 0; i < 2000; ++i) s.setExpiry(s.set("t" + std::to_string(i), "v"), 1000);
  for (int i = 0; i < 100; ++i) s.set("p" + std::to_string(i), "v");
  int cycles = 0;
  while (s.size() > 100 && cycles < 1000) {
    s.expireCycle(2000);
    ++cycles;
  }
  EXPECT_EQ(s.size(), 100u);
}

TEST(Store, SetClearsExpiry) {
  Store s;
  s.setExpiry(s.set("k", "v"), 1000);
  s.set("k", "w");
  EXPECT_NE(s.lookup("k", 5000), nullptr);
}

TEST(Store, EvictsInExactLruOrder) {
  Store s(1 << 20);
  std::vector<std::string> evicted;
  s.setRemovalHook([&](const std::string& k) { evicted.push_back(k); });
  std::list<std::string> model;  // front = most recent
  std::mt19937 rng(5);
  size_t checked = 0;
  for (int i = 0; i < 20000; ++i) {
    std::string key = "k" + std::to_string(rng() % 4000);
    auto it = std::find(model.begin(), model.end(), key);
    if (rng() % 2 == 0) {
      if (it != model.end()) model.erase(it);
      model.push_front(key);
      s.set(key, std::string(500, 'x'));
      s.evictToLimit();
      ASSERT_LE(s.usedMemory(), s.maxMemory());
    } else if (Entry* e = s.lookup(key, 0)) {
      s.touch(e);
      model.erase(it);
      model.push_front(key);
    }
    for (; checked < evicted.size(); ++checked) {
      ASSERT_EQ(evicted[checked], model.back());
      model.pop_back();
    }
    ASSERT_EQ(s.size(), model.size());
  }
  EXPECT_GT(evicted.size(), 1000u);
}

TEST(Store, MemoryAccountingReturnsToTheStart) {
  Store s;
  size_t empty = s.usedMemory();
  std::mt19937 rng(1);
  for (int i = 0; i < 5000; ++i) {
    Entry* e = s.set("key" + std::to_string(rng() % 500), std::string(rng() % 300, 'x'));
    if (rng() % 4 == 0) s.setValue(e, std::string(rng() % 300, 'y'));
    if (rng() % 4 == 0) s.setExpiry(e, 1000);
  }
  for (int i = 0; i < 500; ++i) {
    if (Entry* e = s.lookup("key" + std::to_string(i), 0)) s.remove(e);
  }
  for (int i = 0; i < 1000; ++i) s.rehashSome();
  EXPECT_EQ(s.size(), 0u);
  EXPECT_LE(s.usedMemory(), empty * 2);  // the bucket array may not be at its minimum yet
}
