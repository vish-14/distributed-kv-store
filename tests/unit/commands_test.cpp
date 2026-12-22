#include "commands.h"

#include <gtest/gtest.h>

namespace {

struct Commands : ::testing::Test {
  Store store;
  int64_t now = 1000000;
  Args effect;

  std::string run(Args args) {
    std::string out;
    const Command* cmd = findCommand(args[0]);
    if (!cmd || !arityOk(*cmd, args.size())) return "<rejected>";
    CommandContext ctx{store, args, now, out, {}};
    cmd->run(ctx);
    effect = ctx.effect;
    return out;
  }
};

}  // namespace

TEST_F(Commands, Basics) {
  EXPECT_EQ(run({"PING"}), "+PONG\r\n");
  EXPECT_EQ(run({"ping", "hey"}), "$3\r\nhey\r\n");
  EXPECT_EQ(run({"SET", "a", "1"}), "+OK\r\n");
  EXPECT_EQ(run({"GET", "a"}), "$1\r\n1\r\n");
  EXPECT_EQ(run({"GET", "nope"}), "$-1\r\n");
  EXPECT_EQ(run({"EXISTS", "a", "a", "nope"}), ":2\r\n");
  EXPECT_EQ(run({"DEL", "a", "nope"}), ":1\r\n");
  EXPECT_EQ(effect, (Args{"DEL", "a"}));
  EXPECT_EQ(run({"DEL", "a"}), ":0\r\n");
  EXPECT_TRUE(effect.empty());
  EXPECT_EQ(run({"GET"}), "<rejected>");
}

TEST_F(Commands, Incr) {
  EXPECT_EQ(run({"INCR", "n"}), ":1\r\n");
  EXPECT_EQ(run({"INCR", "n"}), ":2\r\n");
  run({"SET", "n", "9223372036854775807"});
  EXPECT_EQ(run({"INCR", "n"})[0], '-');
  EXPECT_TRUE(effect.empty());
  run({"SET", "n", "abc"});
  EXPECT_EQ(run({"INCR", "n"})[0], '-');
}

TEST_F(Commands, IncrKeepsExpiry) {
  run({"SET", "n", "1", "EX", "10"});
  run({"INCR", "n"});
  EXPECT_EQ(run({"TTL", "n"}), ":10\r\n");
}

TEST_F(Commands, ExpireAndTtl) {
  EXPECT_EQ(run({"TTL", "k"}), ":-2\r\n");
  EXPECT_EQ(run({"EXPIRE", "k", "10"}), ":0\r\n");
  run({"SET", "k", "v"});
  EXPECT_EQ(run({"TTL", "k"}), ":-1\r\n");
  EXPECT_EQ(run({"EXPIRE", "k", "10"}), ":1\r\n");
  EXPECT_EQ(effect, (Args{"PEXPIREAT", "k", "1010000"}));  // absolute, not "10 seconds"
  EXPECT_EQ(run({"TTL", "k"}), ":10\r\n");
  now += 10000;
  EXPECT_EQ(run({"GET", "k"}), "$-1\r\n");
}

TEST_F(Commands, ExpireInThePastDeletes) {
  run({"SET", "k", "v"});
  EXPECT_EQ(run({"EXPIRE", "k", "-1"}), ":1\r\n");
  EXPECT_EQ(effect, (Args{"DEL", "k"}));
  EXPECT_EQ(run({"EXISTS", "k"}), ":0\r\n");
}

TEST_F(Commands, SetOptions) {
  EXPECT_EQ(run({"SET", "k", "v", "XX"}), "$-1\r\n");
  EXPECT_EQ(run({"SET", "k", "v", "NX", "PX", "500"}), "+OK\r\n");
  EXPECT_EQ(effect, (Args{"SET", "k", "v", "PXAT", "1000500"}));
  EXPECT_EQ(run({"SET", "k", "w", "NX"}), "$-1\r\n");
  EXPECT_TRUE(effect.empty());
  for (Args bad : {Args{"SET", "k", "v", "NX", "XX"}, Args{"SET", "k", "v", "EX"},
                   Args{"SET", "k", "v", "EX", "0"}, Args{"SET", "k", "v", "EX", "a"},
                   Args{"SET", "k", "v", "EX", "9223372036854775807"},
                   Args{"SET", "k", "v", "BOGUS"}, Args{"SET", "k", "v", "EX", "1", "PX", "1"}}) {
    EXPECT_EQ(run(bad)[0], '-') << bad.back();
  }
}

// The bug this guards against: SET k 5 with a TTL, INCR before it expires, and a
// restart after it expired. If replay expired the key on its own, INCR would
// create a new key "1" that never expires.
TEST_F(Commands, ReplayAfterExpiryDoesNotResurrectAKey) {
  std::vector<Args> log;
  run({"SET", "k", "5", "PX", "1000"});
  log.push_back(effect);
  run({"INCR", "k"});
  log.push_back(effect);

  Store replayed;
  replayed.setOwnsExpiry(false);
  for (Args& a : log) applyEffect(replayed, a);
  replayed.setOwnsExpiry(true);
  ASSERT_NE(replayed.lookup("k", now), nullptr);
  EXPECT_EQ(replayed.lookup("k", now)->value, "6");
  EXPECT_EQ(replayed.lookup("k", now + 1000), nullptr);
}

TEST_F(Commands, ApplyEffectRejectsReads) {
  Args a{"GET", "k"};
  EXPECT_THROW(applyEffect(store, a), std::runtime_error);
}
