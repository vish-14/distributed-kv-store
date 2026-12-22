#include <gtest/gtest.h>

#include "hash_ring.h"

TEST(HashRing, OrderOfNodesDoesNotMatter) {
  HashRing a(100), b(100);
  for (auto n : {"n1", "n2", "n3"}) a.addNode(n);
  for (auto n : {"n3", "n1", "n2"}) b.addNode(n);
  for (int i = 0; i < 10000; ++i) {
    std::string k = std::to_string(i);
    ASSERT_EQ(a.nodes()[a.nodeFor(k)], b.nodes()[b.nodeFor(k)]);
  }
}

TEST(HashRing, NewNodeOnlyTakesKeys) {
  HashRing before(160), after(160);
  for (auto n : {"n1", "n2", "n3"}) {
    before.addNode(n);
    after.addNode(n);
  }
  after.addNode("n4");
  int moved = 0;
  const int keys = 100000;
  for (int i = 0; i < keys; ++i) {
    std::string k = "key:" + std::to_string(i);
    size_t a = before.nodeFor(k), b = after.nodeFor(k);
    if (a != b) {
      ++moved;
      ASSERT_EQ(b, 3u) << "a key moved between two old nodes";
    }
  }
  EXPECT_GT(moved, keys * 0.18);
  EXPECT_LT(moved, keys * 0.32);
}
