#pragma once
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

#include "lru.h"

struct Entry : LruLink {
  std::string key;
  std::string value;
  int64_t expire_at = 0;  // Unix time in ms, 0 = never
  size_t ttl_slot = 0;    // position in Store::ttl_entries_ when expire_at != 0
  uint64_t hash = 0;
  Entry* next = nullptr;  // hash chain
};

// Hash table with separate chaining. Growing or shrinking allocates a second
// table and moves a few buckets on each later operation, so no single request
// pays for moving every key.
class Dict {
 public:
  explicit Dict(uint64_t seed = 0);
  ~Dict() { clear(); }
  Dict(const Dict&) = delete;
  Dict& operator=(const Dict&) = delete;

  Entry* find(std::string_view key);
  // The key must not be present.
  Entry* insert(std::string key);
  void erase(Entry* e);
  void clear();

  // Moves up to n non-empty buckets from the old table to the new one.
  void rehashStep(int n);

  size_t size() const { return tables_[0].used + tables_[1].used; }
  bool rehashing() const { return tables_[1].size != 0; }
  size_t bucketCount() const { return tables_[0].size + tables_[1].size; }
  size_t bucketBytes() const { return bucketCount() * sizeof(Entry*); }

  // Read-only walk. Must not be combined with changes to the table.
  template <class Fn>
  void forEach(Fn fn) const {
    for (const Table& t : tables_) {
      for (size_t i = 0; i < t.size; ++i) {
        for (const Entry* e = t.buckets[i]; e; e = e->next) fn(*e);
      }
    }
  }

  static constexpr size_t kMinBuckets = 16;

 private:
  struct Free {
    void operator()(Entry** p) const { std::free(p); }
  };
  struct Table {
    std::unique_ptr<Entry*[], Free> buckets;
    size_t size = 0;  // always a power of two, or 0 when unused
    size_t used = 0;
  };

  static Table makeTable(size_t size);
  void startResize(size_t new_size);

  uint64_t seed_;
  Table tables_[2];        // [1] is only in use during a resize
  size_t rehash_pos_ = 0;  // buckets of tables_[0] below this are already empty
};
