// Sharded LRU chunk cache (E1). Each shard has its own mutex, so threads working on different
// chunks rarely block each other. A read moves the item to the front of the recency list, so a
// read needs the exclusive lock (do not use a shared/reader lock for plain LRU).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using Bytes = std::vector<char>;
using BytesPtr = std::shared_ptr<const Bytes>;

enum class CachePolicy { Lru, Lfu, Arc };  // Lru = least recently used, Lfu = least frequently used, Arc = adaptive replacement (recency + frequency, self-tuning)

class LruCache {
 public:
  explicit LruCache(size_t capacity_bytes, size_t nshards = 8, CachePolicy policy = CachePolicy::Lru)
      : cap_(capacity_bytes), per_shard_(nshards ? capacity_bytes / nshards : 0), policy_(policy) {
    for (size_t i = 0; i < (nshards ? nshards : 1); ++i) shards_.push_back(std::make_unique<Shard>());
  }

  BytesPtr get(const std::string& key) {
    Shard& s = shard(key);
    std::lock_guard<std::mutex> lk(s.m);
    if (policy_ == CachePolicy::Arc) return arc_get(s, key);
    auto it = s.idx.find(key);
    if (it == s.idx.end()) { ++misses_; return nullptr; }
    s.lru.splice(s.lru.begin(), s.lru, it->second);  // move to front
    ++it->second->freq;                               // LFU: count the use
    ++hits_;
    return it->second->data;
  }

  void put(const std::string& key, BytesPtr data) {
    if (!data || data->size() > per_shard_) return;  // too big (or cache disabled): do not cache
    Shard& s = shard(key);
    std::lock_guard<std::mutex> lk(s.m);
    if (policy_ == CachePolicy::Arc) { arc_put(s, key, std::move(data)); return; }
    auto it = s.idx.find(key);
    if (it != s.idx.end()) {
      s.bytes -= it->second->data->size();
      s.lru.erase(it->second);
      s.idx.erase(it);
    }
    s.lru.push_front(Entry{key, std::move(data), 1});
    s.idx[key] = s.lru.begin();
    s.bytes += s.lru.front().data->size();
    while (s.bytes > per_shard_ && !s.lru.empty()) {
      // LRU victim = the back of the list. LFU victim = the entry with the lowest use count; on a tie
      // the older one (nearer the back). The entry just inserted (front) is protected, otherwise a new
      // chunk (count 1) would be thrown out at once - the classic weakness of plain LFU.
      auto victim = std::prev(s.lru.end());
      if (policy_ == CachePolicy::Lfu && s.lru.size() > 1) {
        for (auto i = victim; i != s.lru.begin(); --i)
          if (i->freq < victim->freq) victim = i;
      }
      s.bytes -= victim->data->size();
      s.idx.erase(victim->key);
      s.lru.erase(victim);
      ++evictions_;
    }
  }

  size_t bytes() {
    size_t b = 0;
    for (auto& s : shards_) { std::lock_guard<std::mutex> lk(s->m); b += s->bytes + s->t1b + s->t2b; }
    return b;
  }
  size_t items() {
    size_t n = 0;
    for (auto& s : shards_) { std::lock_guard<std::mutex> lk(s->m); n += s->lru.size() + s->t1.size() + s->t2.size(); }
    return n;
  }
  size_t capacity() const { return cap_; }
  CachePolicy policy() const { return policy_; }
  // Remove every entry whose key starts with `prefix` (used when a video is deleted or replaced).
  size_t erase_prefix(const std::string& prefix) {
    size_t n = 0;
    for (auto& sp : shards_) {
      std::lock_guard<std::mutex> lk(sp->m);
      for (auto it = sp->lru.begin(); it != sp->lru.end();) {
        if (it->key.compare(0, prefix.size(), prefix) == 0) {
          sp->bytes -= it->data->size(); sp->idx.erase(it->key); it = sp->lru.erase(it); ++n;
        } else ++it;
      }
      n += arc_erase_prefix(*sp, prefix);
    }
    return n;
  }
  uint64_t hits() const { return hits_; }
  uint64_t misses() const { return misses_; }
  uint64_t evictions() const { return evictions_; }
  // ARC only: hits on the ghost lists (an evicted chunk was asked for again) and the average target size
  // of T1 (the "recent" part) as a share of the capacity: 0 = all frequency, 1 = all recency.
  uint64_t ghost_hits() const { return ghost_hits_; }
  double arc_p_share() {
    double sum = 0; size_t n = 0;
    for (auto& s : shards_) { std::lock_guard<std::mutex> lk(s->m); sum += s->p; n += per_shard_; }
    return n ? sum / (double)n : 0.0;
  }

 private:
  struct Entry { std::string key; BytesPtr data; uint64_t freq = 1; };
  struct Ghost { std::string key; size_t size; };   // an evicted chunk: only its name and size are remembered
  struct Shard {
    std::mutex m;
    std::list<Entry> lru;
    std::unordered_map<std::string, std::list<Entry>::iterator> idx;
    size_t bytes = 0;
    // ---- ARC state (used only when the policy is Arc). Front of every list = most recent. ----
    std::list<Entry> t1, t2;                 // cached chunks: T1 seen once, T2 seen at least twice
    std::list<Ghost> b1, b2;                 // ghosts of chunks evicted from T1 / T2 (no data, tiny)
    size_t t1b = 0, t2b = 0, b1b = 0, b2b = 0;   // bytes in each list (ghosts count the size they had)
    double p = 0;                            // target size of T1 in bytes, adapted by ghost hits
    struct Loc { bool in_t2; std::list<Entry>::iterator it; };
    struct GLoc { bool in_b2; std::list<Ghost>::iterator it; };
    std::unordered_map<std::string, Loc> aidx;   // key -> where it sits in T1/T2
    std::unordered_map<std::string, GLoc> gidx;  // key -> where its ghost sits in B1/B2
  };

  // ================= ARC (Adaptive Replacement Cache), byte-weighted =================
  // Hit in T1 or T2 -> the chunk moves to the front of T2 (it has now been used twice).
  BytesPtr arc_get(Shard& s, const std::string& key) {
    auto f = s.aidx.find(key);
    if (f == s.aidx.end()) { ++misses_; return nullptr; }
    Shard::Loc& l = f->second;
    if (!l.in_t2) {                          // T1 -> front of T2
      size_t sz = l.it->data->size();
      s.t2.splice(s.t2.begin(), s.t1, l.it);
      s.t1b -= sz; s.t2b += sz; l.in_t2 = true;
    } else {
      s.t2.splice(s.t2.begin(), s.t2, l.it);
    }
    ++hits_;
    return l.it->data;
  }

  // Evict one chunk from the cache into a ghost list. Take from T1 when it is bigger than its target p,
  // otherwise from T2.  `hit_b2` = the new chunk was found in B2 (ties then favour evicting from T1).
  void arc_evict_one(Shard& s, bool hit_b2) {
    bool from_t1 = !s.t1.empty() && (s.t2.empty() || (double)s.t1b > s.p || (hit_b2 && (double)s.t1b == s.p));
    auto& src = from_t1 ? s.t1 : s.t2;
    auto victim = std::prev(src.end());
    size_t sz = victim->data->size();
    s.aidx.erase(victim->key);
    auto& ghosts = from_t1 ? s.b1 : s.b2;
    ghosts.push_front(Ghost{victim->key, sz});
    s.gidx[victim->key] = Shard::GLoc{!from_t1, ghosts.begin()};
    if (from_t1) { s.t1b -= sz; s.b1b += sz; } else { s.t2b -= sz; s.b2b += sz; }
    src.erase(victim);
    ++evictions_;
  }

  void arc_drop_ghost(Shard& s, std::list<Ghost>& g, size_t& gbytes) {   // forget the oldest ghost
    auto last = std::prev(g.end());
    gbytes -= last->size;
    s.gidx.erase(last->key);
    g.erase(last);
  }

  void arc_put(Shard& s, const std::string& key, BytesPtr data) {
    const size_t sz = data->size();
    const double cap = (double)per_shard_;
    bool hit_b2 = false, to_t2 = false;

    auto f = s.aidx.find(key);
    if (f != s.aidx.end()) {                 // already cached: replace the data, count it as a use
      Shard::Loc& l = f->second;
      size_t old = l.it->data->size();
      (l.in_t2 ? s.t2b : s.t1b) -= old;
      (l.in_t2 ? s.t2 : s.t1).erase(l.it);
      s.aidx.erase(f);
      to_t2 = true;
    } else {
      auto g = s.gidx.find(key);
      if (g != s.gidx.end()) {               // ghost hit: this chunk was evicted too early -> adapt p
        ++ghost_hits_;
        Shard::GLoc gl = g->second;
        size_t gsz = gl.it->size;
        if (!gl.in_b2) {                     // B1 hit: recency deserves more room -> grow p
          double delta = std::max(1.0, s.b1b ? (double)s.b2b / (double)s.b1b : 1.0) * (double)sz;
          s.p = std::min(cap, s.p + delta);
          s.b1b -= gsz; s.b1.erase(gl.it);
        } else {                             // B2 hit: frequency deserves more room -> shrink p
          double delta = std::max(1.0, s.b2b ? (double)s.b1b / (double)s.b2b : 1.0) * (double)sz;
          s.p = std::max(0.0, s.p - delta);
          s.b2b -= gsz; s.b2.erase(gl.it); hit_b2 = true;
        }
        s.gidx.erase(g);
        to_t2 = true;                        // a chunk that came back is proven useful -> T2
      }
    }
    while (s.t1b + s.t2b + sz > per_shard_ && (!s.t1.empty() || !s.t2.empty())) arc_evict_one(s, hit_b2);

    auto& dst = to_t2 ? s.t2 : s.t1;
    dst.push_front(Entry{key, std::move(data), 1});
    s.aidx[key] = Shard::Loc{to_t2, dst.begin()};
    (to_t2 ? s.t2b : s.t1b) += sz;

    // keep the history small: B1 + T1 <= capacity, and everything together <= 2 x capacity
    while (s.t1b + s.b1b > per_shard_ && !s.b1.empty()) arc_drop_ghost(s, s.b1, s.b1b);
    while (s.t1b + s.t2b + s.b1b + s.b2b > 2 * per_shard_) {
      if (!s.b2.empty()) arc_drop_ghost(s, s.b2, s.b2b);
      else if (!s.b1.empty()) arc_drop_ghost(s, s.b1, s.b1b);
      else break;
    }
  }

  size_t arc_erase_prefix(Shard& s, const std::string& prefix) {
    size_t n = 0;
    auto match = [&](const std::string& k) { return k.compare(0, prefix.size(), prefix) == 0; };
    for (auto* lst : {&s.t1, &s.t2})
      for (auto it = lst->begin(); it != lst->end();) {
        if (match(it->key)) {
          (lst == &s.t1 ? s.t1b : s.t2b) -= it->data->size(); s.aidx.erase(it->key); it = lst->erase(it); ++n;
        } else ++it;
      }
    for (auto* lst : {&s.b1, &s.b2})
      for (auto it = lst->begin(); it != lst->end();) {
        if (match(it->key)) {
          (lst == &s.b1 ? s.b1b : s.b2b) -= it->size; s.gidx.erase(it->key); it = lst->erase(it);
        } else ++it;
      }
    return n;
  }
  Shard& shard(const std::string& k) { return *shards_[std::hash<std::string>{}(k) % shards_.size()]; }

  size_t cap_, per_shard_;
  CachePolicy policy_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::atomic<uint64_t> hits_{0}, misses_{0}, evictions_{0}, ghost_hits_{0};
};
