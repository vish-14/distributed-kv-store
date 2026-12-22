#include "aof.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>

#include "store.h"

namespace {

constexpr size_t kHeader = 12;

// After a failed write or fsync the state of the file is unknown. Linux may
// drop the dirty pages and report success next time, so retrying is not safe.
// Stopping is the only way to keep the promise made by the fsync policy.
[[noreturn]] void die(const char* what) {
  std::fprintf(stderr, "fatal: append-only log: %s: %s\n", what, std::strerror(errno));
  std::_Exit(1);
}

bool writeAll(int fd, std::string_view data) {
  while (!data.empty()) {
    ssize_t n = ::write(fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

// A new or renamed file survives a power cut only once its directory is synced.
void syncParentDir(const std::string& path) {
  size_t slash = path.rfind('/');
  std::string dir = slash == std::string::npos ? "." : path.substr(0, slash + 1);
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0 || ::fsync(fd) != 0) die("fsync directory");
  ::close(fd);
}

uint64_t fileSize(int fd) {
  struct stat st;
  if (::fstat(fd, &st) != 0) die("fstat");
  return static_cast<uint64_t>(st.st_size);
}

void putU32(std::string& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out += static_cast<char>(v >> (8 * i));
}

uint32_t getU32(const char* p) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= uint32_t{static_cast<unsigned char>(p[i])} << (8 * i);
  return v;
}

}  // namespace

uint32_t crc32(std::string_view data) {
  static const auto table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

std::string encodeRecord(std::string_view payload) {
  std::string out;
  out.reserve(kHeader + payload.size());
  putU32(out, static_cast<uint32_t>(payload.size()));
  putU32(out, crc32(payload));
  putU32(out, crc32(out));
  out += payload;
  return out;
}

Aof::Aof(std::string path, FsyncPolicy policy) : path_(std::move(path)), policy_(policy) {
  fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd_ < 0) throw std::runtime_error("cannot open " + path_ + ": " + std::strerror(errno));
  syncParentDir(path_);
  size_ = base_size_ = fileSize(fd_);
  if (policy_ == FsyncPolicy::EverySec) syncer_ = std::thread([this] { syncLoop(); });
}

Aof::~Aof() {
  flush();
  if (syncer_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stop_ = true;
    }
    wake_.notify_one();
    syncer_.join();
  }
  if (::fdatasync(fd_) != 0) die("fdatasync");
  ::close(fd_);
}

void Aof::append(std::string_view command) {
  std::string record = encodeRecord(command);
  buf_ += record;
  if (rewriting_) rewrite_buf_ += record;
}

void Aof::flush() {
  if (buf_.empty()) return;
  if (!writeAll(fd_, buf_)) die("write");
  size_ += buf_.size();
  buf_.clear();
  if (policy_ == FsyncPolicy::Always) {
    if (::fdatasync(fd_) != 0) die("fdatasync");
  } else {
    dirty_ = true;
  }
}

void Aof::syncLoop() {
  std::unique_lock<std::mutex> lock(mu_);
  while (!stop_) {
    wake_.wait_for(lock, std::chrono::seconds(1), [this] { return stop_; });
    if (dirty_.exchange(false) && ::fdatasync(fd_) != 0) die("fdatasync");
  }
}

void Aof::reset() {
  buf_.clear();
  cancelRewrite();
  if (::ftruncate(fd_, 0) != 0) die("ftruncate");
  size_ = base_size_ = 0;
  dirty_ = true;
}

void Aof::cancelRewrite() {
  rewriting_ = false;
  std::string().swap(rewrite_buf_);  // clear() would keep the memory
}

void Aof::finishRewrite(const std::string& temp_path) {
  int fd = ::open(temp_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
  if (fd < 0) die("open rewritten log");
  if (!writeAll(fd, rewrite_buf_)) die("write rewritten log");
  // The order matters. If the rename reached the disk before the data did, a
  // power cut would leave an incomplete file under the real name.
  if (::fsync(fd) != 0) die("fsync rewritten log");
  if (::rename(temp_path.c_str(), path_.c_str()) != 0) die("rename");
  syncParentDir(path_);
  {
    std::lock_guard<std::mutex> lock(mu_);
    ::close(fd_);
    fd_ = fd;
  }
  // Whatever still sits in buf_ is also in rewrite_buf_, so it is already saved.
  buf_.clear();
  cancelRewrite();
  size_ = base_size_ = fileSize(fd_);
}

size_t Aof::load(const std::string& path, const std::function<void(Args&)>& apply) {
  std::unique_ptr<FILE, int (*)(FILE*)> file(std::fopen(path.c_str(), "rb"), &std::fclose);
  if (!file) {
    if (errno == ENOENT) return 0;
    throw std::runtime_error("cannot read " + path + ": " + std::strerror(errno));
  }
  const uint64_t total = fileSize(::fileno(file.get()));
  uint64_t offset = 0;
  size_t records = 0;
  std::string payload;

  auto damaged = [&](const char* what) {
    throw std::runtime_error(path + ": " + what + " at byte " + std::to_string(offset) + " of " +
                             std::to_string(total) + "; refusing to start");
  };
  auto rest_is_zero = [&] {
    std::fseek(file.get(), static_cast<long>(offset), SEEK_SET);
    int c;
    while ((c = std::fgetc(file.get())) != EOF) {
      if (c != 0) return false;
    }
    return true;
  };

  while (offset < total) {
    char header[kHeader];
    if (total - offset < kHeader) break;  // cut off inside the header
    if (std::fread(header, 1, kHeader, file.get()) != kHeader) damaged("read error");
    if (getU32(header + 8) != crc32({header, 8})) {
      // After a power cut some filesystems leave a run of zeros at the end:
      // the size was extended but the data never arrived. That is a cut-off too.
      if (rest_is_zero()) break;
      damaged("damaged record header");
    }
    uint32_t len = getU32(header);
    if (total - offset - kHeader < len) break;  // cut off inside the payload
    payload.resize(len);
    if (std::fread(payload.data(), 1, len, file.get()) != len) damaged("read error");
    if (getU32(header + 4) != crc32(payload)) {
      if (offset + kHeader + len == total) break;  // last record, only partly on disk
      damaged("damaged record");
    }
    RespParser parser;
    parser.feed(payload.data(), payload.size());
    Args args;
    if (parser.next(args) != RespParser::Result::Command) damaged("unreadable command");
    apply(args);
    ++records;
    offset += kHeader + len;
  }

  if (offset < total) {
    std::fprintf(stderr, "log: dropping %llu bytes of an unfinished last record\n",
                 static_cast<unsigned long long>(total - offset));
    // Must be cut now: new records appended after it would be unreachable.
    if (::truncate(path.c_str(), static_cast<off_t>(offset)) != 0) die("truncate");
  }
  return records;
}

bool writeSnapshot(const Store& store, const std::string& path, bool as_log_records) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  bool ok = true;
  std::string buf, command;
  store.forEach([&](const Entry& e) {
    if (!ok) return;
    command.clear();
    if (e.expire_at == 0) {
      appendCommand(command, {"SET", e.key, e.value});
    } else {
      appendCommand(command, {"SET", e.key, e.value, "PXAT", std::to_string(e.expire_at)});
    }
    buf += as_log_records ? encodeRecord(command) : command;
    if (buf.size() >= 256 * 1024) {
      ok = writeAll(fd, buf);
      buf.clear();
    }
  });
  ok = ok && writeAll(fd, buf);
  // Flushing here leaves little for the parent's own fsync in finishRewrite.
  if (as_log_records) ok = ok && ::fsync(fd) == 0;
  return ::close(fd) == 0 && ok;
}
