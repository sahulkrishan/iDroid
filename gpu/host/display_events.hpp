// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <map>

namespace idroid {

// A shared event's port, by its name: what the kext keeps of one (RgfxPortName),
// and the display's event made of it.
struct EventPort {
  bool exporting = false;
  bool exported = false;
  bool display_ready = false;  // the import reply succeeded, not just linked for early values
  uint64_t display_obj = 0;
  uint64_t value = 0;

  void imported(uint64_t initial) {
    if (value < initial) value = initial;
    display_ready = true;
  }
};

// The listen queue reports display object IDs, not port names. The host's
// lock_ protects both maps. Ports live in stable std::map nodes; unlink an
// import before erasing its port or retrying it with a fresh object ID.
class DisplayEvents {
 public:
  void link(EventPort& port, uint64_t object) {
    port.display_obj = object;
    by_object_.emplace(object, &port);
  }

  void unlink(EventPort& port) {
    if (port.display_obj) by_object_.erase(port.display_obj);
    port.display_obj = 0;
    port.display_ready = false;
  }

  bool advance(uint64_t object, uint64_t value) {
    auto it = by_object_.find(object);
    if (it == by_object_.end() || it->second->value >= value) return false;
    it->second->value = value;
    return true;
  }

 private:
  std::map<uint64_t, EventPort*> by_object_;
};

}  // namespace idroid
