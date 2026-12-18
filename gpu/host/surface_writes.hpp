// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace idroid {

// All operations run under surface_lock_. Lists live in stable std::map nodes.
// Remove a list before erasing its block, including a failed creation.
class SurfaceWrites {
 public:
  using List = std::vector<std::pair<uint64_t, uint64_t>>;

  // A reader needs all writes in its snapshot. Queue::completed only advances,
  // so each queue's highest sequence covers its earlier writes. Keep this view
  // separate from the exact pairs downloaded() needs for concurrent submissions.
  class Targets {
    using Write = List::value_type;
    std::optional<Write> first_;  // no allocation for a single writer queue
    std::map<uint64_t, uint64_t> rest_;

   public:
    bool empty() const { return !first_; }

    void add(Write write) {
      if (!first_) {
        first_ = write;
        return;
      }
      auto& through = first_->first == write.first ? first_->second : rest_[write.first];
      through = std::max(through, write.second);
    }

    // Recheck every queue on wake. No client or queue address escapes lock_.
    template <class Runs>
    std::optional<Write> pending(Runs runs) const {
      if (first_ && runs(first_->first, first_->second)) return first_;
      for (const auto& [queue, through] : rest_)
        if (runs(queue, through)) return Write{queue, through};
      return std::nullopt;
    }
  };

  void add(List& list, uint64_t queue, uint64_t seqno) {
    if (std::none_of(list.begin(), list.end(), [=](auto w) { return w.first == queue; }))
      bucket(queue).push_back({queue, &list});
    list.emplace_back(queue, seqno);
  }

  void retire(uint64_t queue, uint64_t through) {
    auto& entries = bucket(queue);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry& e) {
      if (e.queue != queue) return false;
      auto& list = *e.list;
      if (list.size() == 1 && list.front().second <= through) {
        list.clear();
        return true;
      }
      bool remains = false;
      list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& w) {
        if (w.first != queue) return false;
        if (w.second <= through) return true;
        remains = true;
        return false;
      }), list.end());
      return !remains;
    }), entries.end());
  }

  void forget(List& list) {
    for (auto w : list) remove(list, w.first);
    list.clear();
  }

  // A CPU lock releases the mutex during its download. Preserve newer submissions
  // and never restore a write that retired while the lock was asleep.
  void downloaded(List& list, const List& snapshot) {
    if (snapshot.empty() || list.empty()) return;
    if (list == snapshot) return forget(list);
    list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& w) {
      return std::find(snapshot.begin(), snapshot.end(), w) != snapshot.end();
    }), list.end());
    for (auto w : snapshot) {
      if (std::none_of(list.begin(), list.end(), [=](auto now) { return now.first == w.first; }))
        remove(list, w.first);
    }
  }

 private:
  // One entry per distinct (queue, list). Retain capacity across frames, including
  // the common case where the only two writes retire before the next submission.
  struct Entry { uint64_t queue; List* list; };
  std::array<std::vector<Entry>, 64> buckets_;

  std::vector<Entry>& bucket(uint64_t queue) {
    return buckets_[(queue ^ (queue >> 40)) % buckets_.size()];
  }

  void remove(List& list, uint64_t queue) {
    auto& entries = bucket(queue);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry& e) {
      return e.queue == queue && e.list == &list;
    }), entries.end());
  }
};

}  // namespace idroid
