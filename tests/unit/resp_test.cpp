#include "resp.h"

#include <gtest/gtest.h>

#include <random>

using Result = RespParser::Result;

namespace {

// Feeds the whole input at once and collects every command.
std::vector<Args> parseAll(const std::string& in) {
  RespParser p;
  p.feed(in.data(), in.size());
  std::vector<Args> all;
  Args a;
  while (p.next(a) == Result::Command) all.push_back(a);
  return all;
}

Result parseOne(const std::string& in) {
  RespParser p;
  p.feed(in.data(), in.size());
  Args a;
  return p.next(a);
}

}  // namespace

TEST(RespParser, OneCommand) {
  EXPECT_EQ(parseAll("*2\r\n$4\r\nECHO\r\n$2\r\nhi\r\n"), (std::vector<Args>{{"ECHO", "hi"}}));
}

TEST(RespParser, PipelinedCommands) {
  auto all = parseAll("*1\r\n$4\r\nPING\r\n*2\r\n$3\r\nGET\r\n$1\r\nk\r\n");
  EXPECT_EQ(all, (std::vector<Args>{{"PING"}, {"GET", "k"}}));
}

TEST(RespParser, OneByteAtATime) {
  std::string in = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\nhello\r\n";
  RespParser p;
  Args a;
  for (size_t i = 0; i < in.size(); ++i) {
    p.feed(&in[i], 1);
    EXPECT_EQ(p.next(a), i + 1 == in.size() ? Result::Command : Result::NeedMore) << i;
  }
  EXPECT_EQ(a, (Args{"SET", "k", "hello"}));
  EXPECT_EQ(p.consumed(), in.size());
}

TEST(RespParser, PayloadMayContainAnyBytes) {
  std::string value("a\r\n$3\r\n\0b", 10);
  std::string in;
  appendCommand(in, {"SET", "k", value});
  EXPECT_EQ(parseAll(in), (std::vector<Args>{{"SET", "k", value}}));
}

TEST(RespParser, EmptyBulkAndEmptyArray) {
  EXPECT_EQ(parseAll("*0\r\n*-1\r\n*2\r\n$4\r\nECHO\r\n$0\r\n\r\n"),
            (std::vector<Args>{{"ECHO", ""}}));
}

TEST(RespParser, InlineCommands) {
  EXPECT_EQ(parseAll("PING\r\n\r\n  SET  k v \n"),
            (std::vector<Args>{{"PING"}, {"SET", "k", "v"}}));
}

TEST(RespParser, RejectsBrokenInput) {
  EXPECT_EQ(parseOne("*x\r\n"), Result::Error);
  EXPECT_EQ(parseOne("*1\r\n:1\r\n"), Result::Error);
  EXPECT_EQ(parseOne("*1\r\n$-5\r\n"), Result::Error);
  EXPECT_EQ(parseOne("*1\r\n$99999999999\r\n"), Result::Error);
  EXPECT_EQ(parseOne("*1\r\n$2\r\nhixx"), Result::Error);
  EXPECT_EQ(parseOne("*99999999\r\n"), Result::Error);
  EXPECT_EQ(parseOne(std::string(70000, 'a')), Result::Error);
}

TEST(RespParser, ErrorIsPermanent) {
  RespParser p;
  Args a;
  p.feed("*x\r\n", 4);
  EXPECT_EQ(p.next(a), Result::Error);
  p.feed("*1\r\n$4\r\nPING\r\n", 14);
  EXPECT_EQ(p.next(a), Result::Error);
}

TEST(RespParser, ConsumedCountsOnlyCompleteCommands) {
  RespParser p;
  Args a;
  p.feed("*1\r\n$4\r\nPING\r\n*1\r\n$4\r\nPI", 24);
  ASSERT_EQ(p.next(a), Result::Command);
  ASSERT_EQ(p.next(a), Result::NeedMore);
  EXPECT_EQ(p.consumed(), 14u);
}

// The core property: where the network cuts the stream must not matter.
TEST(RespParser, RandomSplitsGiveTheSameCommands) {
  std::mt19937 rng(12345);
  for (int round = 0; round < 500; ++round) {
    std::vector<Args> sent;
    std::string in;
    for (int i = rng() % 20 + 1; i > 0; --i) {
      Args cmd;
      for (int j = rng() % 5 + 1; j > 0; --j) {
        std::string arg(rng() % 50, '\0');
        for (char& ch : arg) ch = "\r\n$*:ab\0"[rng() % 8];
        cmd.push_back(arg);
      }
      appendCommand(in, cmd);
      sent.push_back(cmd);
    }
    RespParser p;
    std::vector<Args> got;
    Args a;
    for (size_t pos = 0; pos < in.size();) {
      size_t n = std::min<size_t>(rng() % 40 + 1, in.size() - pos);
      p.feed(&in[pos], n);
      pos += n;
      while (p.next(a) == Result::Command) got.push_back(a);
    }
    ASSERT_EQ(got, sent) << "round " << round;
    ASSERT_EQ(p.consumed(), in.size());
    ASSERT_EQ(p.buffered(), 0u);
  }
}

TEST(RespParser, RandomBytesNeverCrash) {
  std::mt19937 rng(99);
  for (int round = 0; round < 5000; ++round) {
    std::string in(rng() % 100, '\0');
    for (char& ch : in) ch = "*$\r\n0123-:+a"[rng() % 12];
    parseAll(in);
    replyLength(in);
  }
}

TEST(ParseInt, IsStrict) {
  int64_t n;
  EXPECT_TRUE(parseInt("0", n));
  EXPECT_TRUE(parseInt("-9223372036854775808", n));
  EXPECT_EQ(n, INT64_MIN);
  for (const char* bad : {"", "-", "+1", "01", "-0", " 1", "1 ", "1a", "9223372036854775808"}) {
    EXPECT_FALSE(parseInt(bad, n)) << bad;
  }
}

TEST(ReplyLength, FindsReplyBoundaries) {
  EXPECT_EQ(replyLength("+OK\r\n:1\r\n"), 5u);
  EXPECT_EQ(replyLength("$-1\r\n"), 5u);
  EXPECT_EQ(replyLength("$3\r\nabc\r\n"), 9u);
  EXPECT_EQ(replyLength("$3\r\nab"), 0u);
  EXPECT_EQ(replyLength("*2\r\n:1\r\n$1\r\na\r\n"), 15u);
  EXPECT_EQ(replyLength("*2\r\n:1\r\n"), 0u);
  EXPECT_EQ(replyLength("?\r\n"), std::string_view::npos);
}
