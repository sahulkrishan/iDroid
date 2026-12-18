// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../gpu/host/display_events.hpp"

#include <cassert>
#include <random>

int main() {
  std::map<uint64_t, idroid::EventPort> ports;
  idroid::DisplayEvents display;
  auto& first = ports[1];
  display.link(first, 11);
  assert(display.advance(11, 4));  // before the import reply
  assert(!first.display_ready);
  display.unlink(first);           // import failed
  display.link(first, 12);
  assert(!first.display_ready);
  assert(!display.advance(11, 9));
  assert(!display.advance(12, 4) && !display.advance(12, 3));
  assert(first.value == 4 && display.advance(12, 5));
  first.imported(3);  // the queue already delivered a higher value
  assert(first.display_ready && first.value == 5);
  display.unlink(first);
  assert(!first.display_ready);
  display.link(first, 13);
  first.imported(8);
  assert(first.display_ready && first.value == 8);
  display.unlink(first);
  ports.erase(1);
  assert(!display.advance(12, 6) && !display.advance(13, 9));

  // Compare wake decisions and values with the previous full scan. Track
  // import replies independently of signals, including retries on a live port.
  std::mt19937 rng(47);
  auto reference = ports;
  uint64_t last = 13;
  for (unsigned step = 0; step < 20000; ++step) {
    const auto name = rng() % 128;
    auto& port = ports[name];
    auto& old = reference[name];
    if (rng() % 5 == 0) {
      display.unlink(port);
      ports.erase(name);
      reference.erase(name);
      continue;
    }
    if (!old.display_obj && rng() % 3 == 0) {
      old.display_obj = ++last;
      display.link(port, last);
    } else if (old.display_obj && rng() % 3 == 0) {
      if (old.display_ready || rng() % 2 == 0) {
        old.display_obj = 0;
        old.display_ready = false;
        display.unlink(port);
      } else {
        const uint64_t reply = rng() % 256;
        old.display_ready = true;
        if (old.value < reply) old.value = reply;
        port.imported(reply);
      }
    }
    const auto object = rng() % 2 ? old.display_obj : 1 + rng() % last;
    const auto value = rng() % 256;
    bool advanced = false;
    for (auto& [key, e] : reference) {
      if (object && e.display_obj == object && e.value < value) {
        e.value = value;
        advanced = true;
      }
    }
    assert(display.advance(object, value) == advanced);
    for (const auto& [key, e] : reference) {
      const auto& actual = ports.at(key);
      assert(actual.value == e.value && actual.display_obj == e.display_obj);
      assert(actual.display_ready == e.display_ready);
    }
  }
}
