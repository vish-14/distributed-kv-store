#include "dict.h"

#include <gtest/gtest.h>

#include <random>
#include <unordered_map>

TEST(Dict, InsertFindErase) {
  Dict d;
  Entry* e = d.insert("a");
  e->value = "1";
  EXPECT_EQ(d.find("a"), e);
  EXPECT_EQ(d.find("b"), nullptr);
  d.erase(e);
  EXPECT_EQ(d.find("a"), nullptr);
  EXPECT_EQ(d.size(), 0u);
}

TEST(Dict, KeysStayVisibleDuringResize) {
  Dict d;
  bool saw_resize = false;
  for (int i = 0; i < 5000; ++i) {
    d.insert("k" + std::to_string(i));
    if (d.rehashing()) {
      saw_resize = true;
      ASSERT_NE(d.find("k" + std::to_string(i / 2)), nullptr);
    }
  }
  EXPECT_TRUE(saw_resize);
  for (int i = 0; i < 5000; ++i) ASSERT_NE(d.find("k" + std::to_string(i)), nullptr) << i;
}

TEST(Dict, ResizeIsSpreadOverManyOperations) {
  Dict d;
  for (int i = 0; i < 1024; ++i) d.insert("k" + std::to_string(i));
  while (d.rehashing()) d.rehashStep(1);
  ASSERT_EQ(d.bucketCount(), 1024u);
  d.insert("one more");  // starts the resize
  ASSERT_TRUE(d.rehashing());
  int steps = 0;
  while (d.rehashing()) {
    d.find("k1");
    ++steps;
  }
  EXPECT_GT(steps, 300);
  EXPECT_EQ(d.bucketCount(), 2048u);
}

TEST(Dict, ShrinksAfterMassDelete) {
  Dict d;
  for (int i = 0; i < 10000; ++i) d.insert("k" + std::to_string(i));
  size_t big = d.bucketCount();
  for (int i = 0; i < 9990; ++i) d.erase(d.find("k" + std::to_string(i)));
  while (d.rehashing()) d.rehashStep(100);
  EXPECT_LT(d.bucketCount(), big / 16);
  for (int i = 9990; i < 10000; ++i) EXPECT_NE(d.find("k" + std::to_string(i)), nullptr);
}

TEST(Dict, BehavesLikeUnorderedMap) {
  std::mt19937 rng(7);
  Dict d(rng());
  std::unordered_map<std::string, std::string> model;
  for (int i = 0; i < 200000; ++i) {
    std::string key = std::to_string(rng() % 3000);
    // Phases that mostly insert, then mostly erase, to force growing and shrinking.
    bool insert = rng() % 100 < ((i / 20000) % 2 ? 10u : 80u);
    Entry* e = d.find(key);
    ASSERT_EQ(e != nullptr, model.count(key) == 1);
    if (e) {
      ASSERT_EQ(e->value, model[key]);
    }
    if (insert) {
      if (!e) e = d.insert(key);
      e->value = model[key] = std::to_string(i);
    } else if (e) {
      d.erase(e);
      model.erase(key);
    }
    ASSERT_EQ(d.size(), model.size());
  }
  size_t seen = 0;
  d.forEach([&](const Entry& e) {
    ++seen;
    EXPECT_EQ(model.at(e.key), e.value);
  });
  EXPECT_EQ(seen, model.size());
}
