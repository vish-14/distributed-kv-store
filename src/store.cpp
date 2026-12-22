#include "store.h"

#include <algorithm>
#include <chrono>

namespace {

// Size of the block glibc malloc uses for a request of n bytes.
size_t mallocSize(size_t n) {
  return std::max<size_t>(32, (n + 8 + 15) & ~size_t{15});
}

size_t stringHeap(size_t capacity) {
  return capacity <= 15 ? 0 : mallocSize(capacity + 1);  // up to 15 bytes live inside the string
}

size_t cost(const Entry& e) {
  return mallocSize(sizeof(Entry)) + stringHeap(e.key.capacity()) + stringHeap(e.value.capacity());
}

}  // namespace

Store::Store(size_t max_memory, uint64_t hash_seed) : dict_(hash_seed), max_memory_(max_memory) {}

Entry* Store::lookup(std::string_view key, int64_t now_ms) {
  Entry* e = dict_.find(key);
  if (!e || e->expire_at == 0 || e->expire_at > now_ms) return e;
  if (owns_expiry_) {
    ++expired_;
    removeByStore(e);
  }
  return nullptr;
}

Entry* Store::set(const std::string& key, std::string value) {
  Entry* e = dict_.find(key);
  if (!e) {
    e = dict_.insert(key);
    lru_.pushFront(e);
    entry_bytes_ += cost(*e);
  } else {
    lru_.touch(e);
    setExpiry(e, 0);
  }
  setValue(e, std::move(value));
  return e;
}

void Store::setValue(Entry* e, std::string value) {
  entry_bytes_ -= cost(*e);
  e->value = std::move(value);
  entry_bytes_ += cost(*e);
}

void Store::setExpiry(Entry* e, int64_t at_ms) {
  if (e->expire_at == 0 && at_ms != 0) {
    e->ttl_slot = ttl_entries_.size();
    ttl_entries_.push_back(e);
  } else if (e->expire_at != 0 && at_ms == 0) {
    // Fill the hole with the last element instead of shifting everything.
    ttl_entries_[e->ttl_slot] = ttl_entries_.back();
    ttl_entries_[e->ttl_slot]->ttl_slot = e->ttl_slot;
    ttl_entries_.pop_back();
  }
  e->expire_at = at_ms;
}

void Store::remove(Entry* e) {
  setExpiry(e, 0);
  lru_.remove(e);
  entry_bytes_ -= cost(*e);
  dict_.erase(e);
}

void Store::removeByStore(Entry* e) {
  std::string key = e->key;
  remove(e);
  if (on_removed_) on_removed_(key);
}

void Store::clear() {
  lru_.clear();
  ttl_entries_.clear();
  entry_bytes_ = 0;
  dict_.clear();
}

size_t Store::expireCycle(int64_t now_ms, int64_t budget_us) {
  constexpr int kSample = 20;
  if (!owns_expiry_) return 0;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(budget_us);
  size_t removed = 0;
  while (!ttl_entries_.empty()) {
    int hits = 0;
    for (int i = 0; i < kSample && !ttl_entries_.empty(); ++i) {
      Entry* e = ttl_entries_[rng_() % ttl_entries_.size()];
      if (e->expire_at <= now_ms) {
        ++expired_;
        ++hits;
        removeByStore(e);
      }
    }
    removed += hits;
    // Few hits means few expired keys are left: stop. Many hits: go again until
    // the time budget runs out, so clients are never blocked for long.
    if (hits <= kSample / 4 || std::chrono::steady_clock::now() >= deadline) break;
  }
  return removed;
}

bool Store::canFit(std::string_view key, std::string_view value) const {
  if (max_memory_ == 0) return true;
  size_t need = mallocSize(sizeof(Entry)) + stringHeap(key.size()) + stringHeap(value.size());
  return need + Dict::kMinBuckets * sizeof(Entry*) <= max_memory_;
}

size_t Store::evictToLimit() {
  if (max_memory_ == 0) return 0;
  size_t n = 0;
  // The newest key is at the front, so stopping at one key never evicts the
  // write that triggered this.
  while (usedMemory() > max_memory_ && dict_.size() > 1) {
    ++evicted_;
    ++n;
    removeByStore(static_cast<Entry*>(lru_.back()));
  }
  return n;
}
