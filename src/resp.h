#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using Args = std::vector<std::string>;

// Incremental RESP2 request parser. Bytes go in through feed() in pieces of any
// size; next() hands back one complete command at a time. Progress inside a
// half-received command is remembered, so nothing is parsed twice.
class RespParser {
 public:
  enum class Result { Command, NeedMore, Error };

  void feed(const char* data, size_t len);
  Result next(Args& out);

  const std::string& error() const { return error_; }
  // Bytes received but not yet consumed by the parser.
  size_t buffered() const { return buf_.size() - pos_; }
  // Total bytes of complete commands returned so far. Replication uses this to
  // advance its offset only over commands that were fully received.
  uint64_t consumed() const { return consumed_; }

  static constexpr int64_t kMaxArgs = 1024 * 1024;
  static constexpr int64_t kMaxBulk = 512ll * 1024 * 1024;
  static constexpr size_t kMaxLine = 64 * 1024;

 private:
  bool takeLine(std::string_view& line);
  Result fail(const std::string& why);
  Result finish(Args& out);

  std::string buf_;
  size_t pos_ = 0;            // first unread byte in buf_
  int64_t args_left_ = 0;     // arguments still missing from the current command
  int64_t bulk_len_ = -1;     // length of the argument being read, -1 = no header yet
  size_t command_bytes_ = 0;  // bytes used by the current command so far
  Args args_;
  uint64_t consumed_ = 0;
  std::string error_;
};

// Strict decimal parser: rejects "+1", "01", " 1", "" and anything out of range.
bool parseInt(std::string_view s, int64_t& out);

// Reply encoders. They append, so several replies can share one buffer.
void replySimple(std::string& out, std::string_view s);
void replyError(std::string& out, std::string_view s);
void replyInt(std::string& out, int64_t n);
void replyBulk(std::string& out, std::string_view s);
void replyNil(std::string& out);
void appendCommand(std::string& out, const Args& args);

// Length of the complete reply at the front of buf. 0 = incomplete,
// npos = not valid RESP. The router uses it to cut a node's stream into replies.
size_t replyLength(std::string_view buf);
