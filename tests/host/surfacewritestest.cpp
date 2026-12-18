// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../gpu/host/surface_writes.hpp"

#include <cassert>
#include <map>
#include <random>

namespace {
using idroid::SurfaceWrites;

// Replay the old first-unfinished-write predicate and the queue targets against
// one completed sequence per step. Every completion is separately observable.
void test_backlog() {
  for (unsigned depth : {1u, 2u, 8u, 64u}) {
    SurfaceWrites::List writes;
    SurfaceWrites::Targets targets;
    assert(targets.empty());
    for (unsigned seq = 1; seq <= depth; ++seq) {
      writes.emplace_back(7, seq);
      targets.add(writes.back());
    }
    unsigned old_probes = 0, probes = 0, old_wakes = 0, wakes = 0;
    uint64_t completed = 0;
    for (;;) {
      auto first = std::find_if(writes.begin(), writes.end(), [&](auto w) {
        ++old_probes;
        return w.second > completed;
      });
      if (first == writes.end()) break;
      ++old_wakes;
      completed = first->second;
    }
    completed = 0;
    auto runs = [&](uint64_t queue, uint64_t through) {
      ++probes;
      assert(queue == 7);
      return through > completed;
    };
    while (auto pending = targets.pending(runs)) {
      ++wakes;
      assert(pending->second > completed);
      completed = pending->second;
    }
    assert(completed == depth);
    assert(old_wakes == depth && old_probes == depth * (depth + 3) / 2);
    assert(probes == 2 && wakes == 1);
  }
}

// No ordering assumption about reports. A queue can disappear while a reader
// sleeps. A missing queue never blocks; every other queue is still checked.
void test_targets() {
  std::mt19937_64 random(9377);
  for (unsigned run = 0; run < 5000; ++run) {
    SurfaceWrites::List writes;
    SurfaceWrites::Targets targets;
    std::map<uint64_t, uint64_t> completed, maximum;
    const unsigned queues = 1 + random() % 6;
    for (unsigned n = random() % 32; n; --n) {
      uint64_t queue = ((random() % queues) << 40) | 7;
      uint64_t through = run % 2 ? random() % 16 : random();
      writes.emplace_back(queue, through);
      targets.add(writes.back());
      maximum[queue] = std::max(maximum[queue], through);
      if (random() % 4) completed[queue] = random() % 16;
    }
    assert(targets.empty() == writes.empty());
    for (;;) {
      auto runs = [&](uint64_t queue, uint64_t through) {
        auto it = completed.find(queue);
        return it != completed.end() && it->second < through;
      };
      auto pending = targets.pending(runs);
      assert(bool(pending) == std::any_of(writes.begin(), writes.end(), [&](auto w) {
        return runs(w.first, w.second);
      }));
      if (!pending) break;
      const auto [queue, through] = *pending;
      assert(runs(queue, through) && through == maximum.at(queue));
      if (random() % 2) completed.erase(queue);
      else completed[queue] = through;
    }
  }
}
}  // namespace

int main() {
  test_backlog();
  test_targets();
  using List = idroid::SurfaceWrites::List;
  idroid::SurfaceWrites index;
  std::map<unsigned, List> actual, expected, snapshots;
  // Two queues, duplicate reports, later work during a CPU download.
  auto& a = actual[0];
  index.add(a, 1, 9);
  index.add(a, 1, 9);
  index.add(a, 2, 7);
  auto old = a;
  index.add(a, 1, 10);
  index.retire(1, 9);
  assert((a == List{{2, 7}, {1, 10}}));
  index.downloaded(a, old);
  assert((a == List{{1, 10}}));
  index.retire(1, 10);
  assert(a.empty());
  // Compare each operation with the unindexed scan, including reused IDs.
  expected[0] = {};
  std::mt19937 random(402);
  for (unsigned step = 0; step < 20000; ++step) {
    unsigned id = random() % 32, queue = random() % 137;
    uint64_t seq = random() % 50;
    auto& list = actual[id];
    auto& reference = expected[id];
    switch (random() % 7) {
      case 0:
        index.forget(list);
        actual.erase(id);
        expected.erase(id);
        snapshots.erase(id);
        break;
      case 1:
        snapshots[id] = list;
        break;
      case 2: {
        const auto& copy = snapshots[id];
        index.downloaded(list, copy);
        reference.erase(std::remove_if(reference.begin(), reference.end(), [&](auto w) {
          return std::find(copy.begin(), copy.end(), w) != copy.end();
        }), reference.end());
        break;
      }
      case 3:
        index.retire(queue, seq);
        for (auto& item : expected) {
          auto& v = item.second;
          v.erase(std::remove_if(v.begin(), v.end(), [&](auto w) {
            return w.first == queue && w.second <= seq;
          }), v.end());
        }
        break;
      default:
        index.add(list, queue, seq);
        reference.emplace_back(queue, seq);
    }
    assert(actual == expected);
  }
  for (auto& item : actual) index.forget(item.second);
  actual.clear();
  for (unsigned q = 0; q < 137; ++q) index.retire(q, UINT64_MAX);
}
