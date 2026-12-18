// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace idroid {

// The waiter belongs to the caller. The service thread sets done and detach
// sets closed under the same mutex. Other replies can signal progress for a
// block release, so a wake without an answer must still run gone().
template <typename Gone>
bool wait_for_control_reply(std::unique_lock<std::mutex>& hold, std::condition_variable& changed,
                            const bool& done, const std::atomic<bool>* closed, Gone& gone) {
  while (!done) {
    // Detach may have notified before the first wait or while gone() ran.
    if (closed && closed->load()) return false;
    changed.wait_for(hold, std::chrono::milliseconds(200));
    if (done) break;
    hold.unlock();  // gone() may itself post.
    const bool is_gone = gone();
    hold.lock();
    if (is_gone) break;
  }
  return done;
}

}  // namespace idroid
