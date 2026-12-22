#include "aof.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "commands.h"
#include "store.h"

namespace fs = std::filesystem;

namespace {

struct AofTest : ::testing::Test {
  fs::path dir = fs::temp_directory_path() / ("aof_test_" + std::to_string(::getpid()));
  std::string path = (dir / "log").string();

  void SetUp() override {
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  void TearDown() override { fs::remove_all(dir); }

  std::string read() {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
  }
  void write(const std::string& s) { std::ofstream(path, std::ios::binary) << s; }

  std::vector<Args> load() {
    std::vector<Args> all;
    Aof::load(path, [&](Args& a) { all.push_back(a); });
    return all;
  }
  static std::string record(const Args& a) {
    std::string cmd;
    appendCommand(cmd, a);
    return encodeRecord(cmd);
  }
};

const Args kA{"SET", "a", "1"}, kB{"SET", "b", std::string("x\r\n\0y", 5)}, kC{"DEL", "a"};

}  // namespace

TEST(Crc32, KnownValue) {
  EXPECT_EQ(crc32("123456789"), 0xCBF43926u);
}

TEST_F(AofTest, WriteThenLoad) {
  for (auto policy : {FsyncPolicy::Always, FsyncPolicy::EverySec, FsyncPolicy::No}) {
    fs::remove(path);
    {
      Aof aof(path, policy);
      for (const Args& a : {kA, kB, kC}) {
        std::string cmd;
        appendCommand(cmd, a);
        aof.append(cmd);
      }
      EXPECT_EQ(read(), "");  // append() alone must not touch the file
      aof.flush();
      EXPECT_EQ(read().size(), aof.size());
    }
    EXPECT_EQ(load(), (std::vector<Args>{kA, kB, kC}));
  }
}

TEST_F(AofTest, MissingFileIsAnEmptyLog) {
  EXPECT_TRUE(load().empty());
}

// Cut the file at every possible byte. The complete records must survive, and
// the file must be usable afterwards.
TEST_F(AofTest, RecoversFromACutAtEveryByte) {
  std::string first = record(kA) + record(kB);
  std::string full = first + record(kC);
  for (size_t cut = first.size(); cut < full.size(); ++cut) {
    write(full.substr(0, cut));
    ASSERT_EQ(load(), (std::vector<Args>{kA, kB})) << "cut at " << cut;
    ASSERT_EQ(read(), first);
    std::ofstream(path, std::ios::binary | std::ios::app) << record(kC);
    ASSERT_EQ(load(), (std::vector<Args>{kA, kB, kC}));
  }
}

TEST_F(AofTest, ZeroFilledTailIsACutOff) {
  std::string good = record(kA);
  write(good + std::string(100, '\0'));
  EXPECT_EQ(load(), std::vector<Args>{kA});
  EXPECT_EQ(read(), good);
}

// Flip each byte of the first record. Good records follow it, so this is
// damage, not a cut-off, and must never be dropped silently.
TEST_F(AofTest, DamageInTheMiddleIsAnError) {
  std::string full = record(kA) + record(kB);
  for (size_t i = 0; i < record(kA).size(); ++i) {
    std::string bad = full;
    bad[i] ^= 0x40;
    write(bad);
    EXPECT_THROW(load(), std::runtime_error) << "byte " << i;
    EXPECT_EQ(read(), bad) << "a refused log must not be changed";
  }
}

TEST_F(AofTest, RewriteKeepsWritesMadeMeanwhile) {
  Store store;
  auto apply = [&](Aof& aof, Args a) {
    std::string cmd;
    appendCommand(cmd, a);
    applyEffect(store, a);
    aof.append(cmd);
  };
  {
    Aof aof(path, FsyncPolicy::EverySec);
    for (int i = 0; i < 1000; ++i) apply(aof, {"INCR", "n"});
    apply(aof, {"SET", "t", "v", "PXAT", "99999999999999"});
    aof.flush();
    uint64_t before = aof.size();

    std::string temp = path + ".tmp";
    ASSERT_TRUE(writeSnapshot(store, temp, true));  // done by the child in the server
    aof.beginRewrite();
    apply(aof, {"INCR", "n"});
    aof.flush();
    apply(aof, {"INCR", "n"});  // still in memory when the rewrite ends
    aof.finishRewrite(temp);
    EXPECT_LT(aof.size(), before / 10);
    apply(aof, {"INCR", "n"});
  }
  Store loaded;
  Aof::load(path, [&](Args& a) { applyEffect(loaded, a); });
  EXPECT_EQ(loaded.lookup("n", 0)->value, "1003");
  EXPECT_EQ(loaded.lookup("t", 0)->expire_at, 99999999999999);
  EXPECT_FALSE(fs::exists(path + ".tmp"));
}
