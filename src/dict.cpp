#include "dict.h"

#include <algorithm>
#include <new>

#include "hash.h"

Dict::Dict(uint64_t seed) : seed_(seed) {
  tables_[0] = makeTable(kMinBuckets);
}

Dict::Table Dict::makeTable(size_t size) {
  // For big tables calloc gets zero pages straight from the kernel, which avoids
  // the pause of writing zeros over the whole array.
  auto** raw = static_cast<Entry**>(std::calloc(size, sizeof(Entry*)));
  if (!raw) throw std::bad_alloc();
  Table t;
  t.buckets.reset(raw);
  t.size = size;
  return t;
}

void Dict::startResize(size_t new_size) {
  tables_[1] = makeTable(new_size);
  rehash_pos_ = 0;
}

void Dict::rehashStep(int n) {
  if (!rehashing()) return;
  Table& from = tables_[0];
  Table& to = tables_[1];
  int empty_budget = n * 10;  // bounds the work when the old table is sparse
  while (n-- > 0 && from.used > 0) {
    while (!from.buckets[rehash_pos_]) {
      ++rehash_pos_;
      if (--empty_budget == 0) return;
    }
    Entry* e = from.buckets[rehash_pos_];
    from.buckets[rehash_pos_++] = nullptr;
    while (e) {
      Entry* next = e->next;
      Entry*& head = to.buckets[e->hash & (to.size - 1)];
      e->next = head;
      head = e;
      --from.used;
      ++to.used;
      e = next;
    }
  }
  if (from.used == 0) {
    tables_[0] = std::move(tables_[1]);
    tables_[1] = Table{};
  }
}

Entry* Dict::find(std::string_view key) {
  rehashStep(1);
  uint64_t h = hash64(key, seed_);
  for (Table& t : tables_) {
    if (t.size == 0) continue;
    for (Entry* e = t.buckets[h & (t.size - 1)]; e; e = e->next) {
      if (e->hash == h && e->key == key) return e;
    }
  }
  return nullptr;
}

Entry* Dict::insert(std::string key) {
  rehashStep(1);
  if (!rehashing() && tables_[0].used >= tables_[0].size) startResize(tables_[0].size * 2);
  // New keys go to the new table, so the old one can only drain.
  Table& t = rehashing() ? tables_[1] : tables_[0];
  auto* e = new Entry;
  e->hash = hash64(key, seed_);
  e->key = std::move(key);
  Entry*& head = t.buckets[e->hash & (t.size - 1)];
  e->next = head;
  head = e;
  ++t.used;
  return e;
}

void Dict::erase(Entry* target) {
  for (Table& t : tables_) {
    if (t.size == 0) continue;
    Entry** link = &t.buckets[target->hash & (t.size - 1)];
    while (*link && *link != target) link = &(*link)->next;
    if (*link) {
      *link = target->next;
      --t.used;
      delete target;
      break;
    }
  }
  // Shrink well below the growth threshold, so a table near the boundary does
  // not flip between sizes.
  if (!rehashing() && tables_[0].size > kMinBuckets && tables_[0].used < tables_[0].size / 8) {
    startResize(std::max(kMinBuckets, tables_[0].size / 4));
  }
  rehashStep(1);
}

void Dict::clear() {
  for (Table& t : tables_) {
    for (size_t i = 0; i < t.size; ++i) {
      for (Entry* e = t.buckets[i]; e;) {
        Entry* next = e->next;
        delete e;
        e = next;
      }
    }
    t = Table{};
  }
  tables_[0] = makeTable(kMinBuckets);
}
