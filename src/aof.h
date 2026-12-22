#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "resp.h"

class Store;

uint32_t crc32(std::string_view data);

// One log record: 12-byte header + payload (a RESP command).
//   u32 payload length | u32 CRC of payload | u32 CRC of the first 8 bytes
// The header has its own CRC so that a damaged length is detected, instead of
// being read as "the last record is cut off", which would drop good data.
std::string encodeRecord(std::string_view payload);

enum class FsyncPolicy { Always, EverySec, No };

// Append-only log. append() only fills a memory buffer. The server calls flush()
// once per event loop round, before it sends any reply of that round, so all
// commands of the round share one write and, under Always, one fsync.
class Aof {
 public:
  Aof(std::string path, FsyncPolicy policy);
  ~Aof();
  Aof(const Aof&) = delete;
  Aof& operator=(const Aof&) = delete;

  // Replays the log. A cut-off last record is removed from the file. Damage
  // anywhere else throws, because skipping it would silently lose writes.
  // Returns the number of records applied.
  static size_t load(const std::string& path, const std::function<void(Args&)>& apply);

  void append(std::string_view command);
  void flush();
  void reset();  // empties the log; a follower does this before a full sync

  // Compaction. A forked child writes the dataset to a temp file while the
  // parent keeps serving and also collects new records in memory. When the
  // child is done the parent adds those, fsyncs, and renames over the old log.
  void beginRewrite() { rewriting_ = true; }
  void finishRewrite(const std::string& temp_path);
  void cancelRewrite();
  bool rewriting() const { return rewriting_; }

  const std::string& path() const { return path_; }
  uint64_t size() const { return size_; }
  uint64_t sizeAfterRewrite() const { return base_size_; }

 private:
  void syncLoop();

  std::string path_;
  FsyncPolicy policy_;
  int fd_ = -1;
  std::string buf_;
  uint64_t size_ = 0;
  uint64_t base_size_ = 0;
  bool rewriting_ = false;
  std::string rewrite_buf_;

  // everysec only. The mutex protects fd_ against being swapped during an fsync.
  std::thread syncer_;
  std::mutex mu_;
  std::condition_variable wake_;
  bool stop_ = false;
  std::atomic<bool> dirty_{false};
};

// Writes every key as a SET command: as log records, or as plain RESP for a
// follower. Runs in a forked child. Returns false on any I/O error.
bool writeSnapshot(const Store& store, const std::string& path, bool as_log_records);
