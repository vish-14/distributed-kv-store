#pragma once
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "dict.h"
#include "lru.h"

// The keyspace: hash table + expiry + memory limit. Knows nothing about
// sockets, files or replication.
class Store {
 public:
  // Called when the store itself removes a key (expired or evicted), so the
  // caller can write a DEL to the log and to the followers.
  using RemovalHook = std::function<void(const std::string& key)>;

  explicit Store(size_t max_memory = 0, uint64_t hash_seed = 0);

  void setRemovalHook(RemovalHook hook) { on_removed_ = std::move(hook); }
  // A follower hides expired keys but must not delete them: only the leader
  // decides when a key is gone.
  void setOwnsExpiry(bool owns) { owns_expiry_ = owns; }

  // Finds a live key. now_ms = 0 means "ignore expiry", which log replay and
  // followers use so that a command has the same effect as it had originally.
  Entry* lookup(std::string_view key, int64_t now_ms);
  void touch(Entry* e) { lru_.touch(e); }

  // Creates or overwrites a key and clears its expiry.
  Entry* set(const std::string& key, std::string value);
  void setValue(Entry* e, std::string value);
  void setExpiry(Entry* e, int64_t at_ms);
  void remove(Entry* e);
  void clear();

  // One round of sampled expiry. Returns how many keys were removed.
  size_t expireCycle(int64_t now_ms, int64_t budget_us = 1000);
  void rehashSome() { dict_.rehashStep(100); }

  // False if this pair could never fit under the limit, even alone.
  bool canFit(std::string_view key, std::string_view value) const;
  // Evicts least recently used keys until the limit is met.
  size_t evictToLimit();

  size_t size() const { return dict_.size(); }
  size_t usedMemory() const { return entry_bytes_ + dict_.bucketBytes(); }
  size_t maxMemory() const { return max_memory_; }
  uint64_t expiredCount() const { return expired_; }
  uint64_t evictedCount() const { return evicted_; }

  template <class Fn>
  void forEach(Fn fn) const {
    dict_.forEach(fn);
  }

 private:
  void removeByStore(Entry* e);

  Dict dict_;
  LruList lru_;
  // Every entry that has an expiry, in no particular order. An entry knows its
  // own index, so add, remove and pick-at-random are all O(1).
  std::vector<Entry*> ttl_entries_;
  std::mt19937_64 rng_{std::random_device{}()};
  RemovalHook on_removed_;
  bool owns_expiry_ = true;
  size_t max_memory_;
  size_t entry_bytes_ = 0;
  uint64_t expired_ = 0;
  uint64_t evicted_ = 0;
};
