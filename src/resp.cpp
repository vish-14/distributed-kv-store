#include "resp.h"

#include <algorithm>
#include <charconv>

bool parseInt(std::string_view s, int64_t& out) {
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  if (ec != std::errc() || end != s.data() + s.size()) return false;
  // from_chars accepts "007" and "-0"; Redis does not treat those as integers.
  std::string_view digits = s[0] == '-' ? s.substr(1) : s;
  return digits[0] != '0' || s == "0";
}

void RespParser::feed(const char* data, size_t len) {
  // Drop consumed bytes, but only once they are the bigger half, so the total
  // memmove cost stays proportional to the bytes received.
  if (pos_ == buf_.size()) {
    buf_.clear();
    pos_ = 0;
  } else if (pos_ > buf_.size() / 2) {
    buf_.erase(0, pos_);
    pos_ = 0;
  }
  buf_.append(data, len);
}

// Takes one CRLF-terminated line. Returns false if the line is incomplete.
bool RespParser::takeLine(std::string_view& line) {
  size_t end = buf_.find("\r\n", pos_);
  if (end == std::string::npos) return false;
  line = std::string_view(buf_).substr(pos_, end - pos_);
  command_bytes_ += end + 2 - pos_;
  pos_ = end + 2;
  return true;
}

RespParser::Result RespParser::fail(const std::string& why) {
  error_ = "ERR Protocol error: " + why;
  return Result::Error;
}

RespParser::Result RespParser::finish(Args& out) {
  out = std::move(args_);
  args_.clear();
  consumed_ += command_bytes_;
  command_bytes_ = 0;
  return Result::Command;
}

RespParser::Result RespParser::next(Args& out) {
  if (!error_.empty()) return Result::Error;  // the stream position is lost for good

  while (true) {
    // Step 1: between commands, read "*<count>" or an inline command.
    if (args_left_ == 0) {
      if (pos_ == buf_.size()) return Result::NeedMore;
      const bool inline_command = buf_[pos_] != '*';
      if (inline_command) {
        // People typing into nc or telnet send a bare \n.
        size_t end = buf_.find('\n', pos_);
        if (end == std::string::npos) {
          return buffered() > kMaxLine ? fail("too big inline request") : Result::NeedMore;
        }
        size_t i = pos_;
        while (i < end) {
          while (i < end && (buf_[i] == ' ' || buf_[i] == '\r')) ++i;
          size_t start = i;
          while (i < end && buf_[i] != ' ' && buf_[i] != '\r') ++i;
          if (i > start) args_.emplace_back(buf_, start, i - start);
        }
        command_bytes_ += end + 1 - pos_;
        pos_ = end + 1;
        if (args_.empty()) continue;  // blank line
        return finish(out);
      }

      std::string_view line;
      if (!takeLine(line)) {
        return buffered() > kMaxLine ? fail("too big mbulk count string") : Result::NeedMore;
      }
      int64_t count;
      if (!parseInt(line.substr(1), count) || count > kMaxArgs) {
        return fail("invalid multibulk length");
      }
      if (count <= 0) continue;  // "*0" and "*-1" are legal and mean nothing
      args_left_ = count;
    }

    // Step 2: read "$<len>" for the next argument.
    if (bulk_len_ < 0) {
      if (pos_ == buf_.size()) return Result::NeedMore;
      if (buf_[pos_] != '$') {
        return fail(std::string("expected '$', got '") + buf_[pos_] + "'");
      }
      std::string_view line;
      if (!takeLine(line)) {
        return buffered() > kMaxLine ? fail("too big bulk count string") : Result::NeedMore;
      }
      int64_t len;
      if (!parseInt(line.substr(1), len) || len < 0 || len > kMaxBulk) {
        return fail("invalid bulk length");
      }
      if (command_bytes_ + len > static_cast<size_t>(kMaxBulk) + kMaxLine) {
        return fail("command too large");
      }
      bulk_len_ = len;
    }

    // Step 3: read the argument itself. The length is known, so the payload may
    // contain any bytes, including \r\n.
    size_t need = static_cast<size_t>(bulk_len_) + 2;
    if (buffered() < need) return Result::NeedMore;
    if (buf_.compare(pos_ + bulk_len_, 2, "\r\n") != 0) {
      return fail("bulk string not terminated by CRLF");
    }
    args_.emplace_back(buf_, pos_, bulk_len_);
    pos_ += need;
    command_bytes_ += need;
    bulk_len_ = -1;
    if (--args_left_ == 0) return finish(out);
  }
}

void replySimple(std::string& out, std::string_view s) {
  out += '+';
  out += s;
  out += "\r\n";
}

void replyError(std::string& out, std::string_view s) {
  out += '-';
  out += s;
  out += "\r\n";
}

void replyInt(std::string& out, int64_t n) {
  out += ':';
  out += std::to_string(n);
  out += "\r\n";
}

void replyBulk(std::string& out, std::string_view s) {
  out += '$';
  out += std::to_string(s.size());
  out += "\r\n";
  out += s;
  out += "\r\n";
}

void replyNil(std::string& out) {
  out += "$-1\r\n";
}

void appendCommand(std::string& out, const Args& args) {
  out += '*';
  out += std::to_string(args.size());
  out += "\r\n";
  for (const auto& a : args) replyBulk(out, a);
}

size_t replyLength(std::string_view buf) {
  constexpr size_t npos = std::string_view::npos;
  if (buf.empty()) return 0;
  size_t eol = buf.find("\r\n");
  if (eol == npos) return 0;
  size_t header = eol + 2;
  char type = buf[0];
  if (type == '+' || type == '-' || type == ':') return header;

  int64_t n;
  if (!parseInt(buf.substr(1, eol - 1), n) || n < -1) return npos;
  if (type == '$') {
    if (n == -1) return header;
    size_t total = header + static_cast<size_t>(n) + 2;
    return buf.size() >= total ? total : 0;
  }
  if (type == '*') {
    size_t total = header;
    for (int64_t i = 0; i < n; ++i) {
      size_t len = replyLength(buf.substr(total));
      if (len == 0 || len == npos) return len;
      total += len;
    }
    return total;
  }
  return npos;
}
