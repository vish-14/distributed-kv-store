#include "backlog.h"

#include <gtest/gtest.h>

#include <random>

TEST(Backlog, ReadsFromAnOffset) {
  Backlog b(10);
  b.append("hello");
  std::string out;
  EXPECT_TRUE(b.readFrom(2, out));
  EXPECT_EQ(out, "llo");
  out.clear();
  EXPECT_TRUE(b.readFrom(5, out));  // fully caught up
  EXPECT_EQ(out, "");
  EXPECT_FALSE(b.readFrom(6, out));  // the future
}

TEST(Backlog, OldBytesAreGone) {
  Backlog b(4);
  b.append("abcdef");
  std::string out;
  EXPECT_FALSE(b.readFrom(1, out));
  EXPECT_TRUE(b.readFrom(2, out));
  EXPECT_EQ(out, "cdef");
}

TEST(Backlog, MatchesAPlainString) {
  std::mt19937 rng(2);
  Backlog b(64);
  std::string all;
  for (int i = 0; i < 5000; ++i) {
    std::string piece(rng() % 100, static_cast<char>('a' + i % 26));
    b.append(piece);
    all += piece;
    size_t offset = all.size() - std::min<size_t>(rng() % 80, all.size());
    std::string out;
    bool available = all.size() - offset <= 64;
    ASSERT_EQ(b.readFrom(offset, out), available);
    if (available) {
      ASSERT_EQ(out, all.substr(offset));
    }
  }
}
