#include "lru.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <list>
#include <random>
#include <vector>

TEST(LruList, EmptyListHasNoBack) {
  LruList l;
  EXPECT_EQ(l.back(), nullptr);
}

TEST(LruList, BackIsTheOldest) {
  LruList l;
  LruLink a, b, c;
  l.pushFront(&a);
  l.pushFront(&b);
  l.pushFront(&c);
  EXPECT_EQ(l.back(), &a);
}

TEST(LruList, TouchMovesToFront) {
  LruList l;
  LruLink a, b;
  l.pushFront(&a);
  l.pushFront(&b);
  l.touch(&a);
  EXPECT_EQ(l.back(), &b);
  l.touch(&a);  // already at the front
  EXPECT_EQ(l.back(), &b);
}

TEST(LruList, RemoveFromAnyPosition) {
  LruList l;
  LruLink a, b, c;
  for (LruLink* n : {&a, &b, &c}) l.pushFront(n);
  l.remove(&b);
  EXPECT_EQ(l.back(), &a);
  l.remove(&a);
  EXPECT_EQ(l.back(), &c);
  l.remove(&c);
  EXPECT_EQ(l.back(), nullptr);
}

TEST(LruList, MatchesASimpleModel) {
  std::mt19937 rng(3);
  std::vector<LruLink> nodes(50);
  std::list<LruLink*> model;
  LruList l;
  for (int i = 0; i < 20000; ++i) {
    LruLink* n = &nodes[rng() % nodes.size()];
    auto it = std::find(model.begin(), model.end(), n);
    if (it == model.end()) {
      l.pushFront(n);
      model.push_front(n);
    } else if (rng() % 3 == 0) {
      l.remove(n);
      model.erase(it);
    } else {
      l.touch(n);
      model.erase(it);
      model.push_front(n);
    }
    ASSERT_EQ(l.back(), model.empty() ? nullptr : model.back());
  }
}
