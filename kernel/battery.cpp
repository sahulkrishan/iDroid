// SPDX-License-Identifier: GPL-3.0-or-later

#include "battery.h"

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "ipc.h"
#include "log.h"
#include "shm.h"
#include "signals.h"

namespace idroid::battery {
namespace {

// The reading, in the shared arena. `generation` counts readings: a process with clients
// waits on it.
struct Shared {
  shm::Lock lock;
  std::atomic<bool> enabled{false};
  std::atomic<uint32_t> generation{0};
  Report report{};
  int64_t full_charge = 0;  // mAh, or 0 until a report can estimate it
};
Shared* g_shared = nullptr;

// IOKit's interest notification (IOKit/OSMessageNotification.h), as XNU's
// IOServiceMessageUserNotification sends it: the service as a port descriptor, an
// OSNotificationHeader64 (the content's size, its type, the client's references) and an
// IOServiceInterestContent64 (the message and its pointer-sized argument; an argument of
// that size adds nothing to the type's top bits).
constexpr uint32_t kOSNotificationMessageID = 53;
constexpr uint32_t kIOServiceMessageNotificationType = 160;
constexpr uint32_t kIOPMMessageBatteryStatusHasChanged = 0xe0024100;  // iokit_family_msg(sub_iokit_pmu, 0x100)

struct __attribute__((packed)) InterestBody {
  uint32_t content_size, notification_type;
  uint64_t refs[8];
  uint32_t message;
  uint64_t argument;
};
static_assert(sizeof(InterestBody) == 84);

struct Client {
  uint64_t notifier;
  uint32_t generation;
  uint64_t refs[8];
};
std::mutex g_clients_lock;
std::vector<Client> g_clients;
bool g_watching = false;

// Tells this process's clients of every reading after the one they registered at.
void* watch_main(void* arg) {
  uint32_t seen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  while (true) {
    shm::wait(&g_shared->generation, seen, -1);
    std::lock_guard<std::mutex> hold(g_clients_lock);
    const uint32_t now = g_shared->generation.load(std::memory_order_acquire);
    if (now == seen) continue;
    seen = now;
    std::erase_if(g_clients, [&](Client& c) {
      if (c.generation == now) return false;
      c.generation = now;
      InterestBody body{};
      body.content_size = sizeof body.message + sizeof body.argument;
      body.notification_type = kIOServiceMessageNotificationType;
      memcpy(body.refs, c.refs, sizeof body.refs);
      body.message = kIOPMMessageBatteryStatusHasChanged;
      return !ipc::io_interest_notify(c.notifier, kOSNotificationMessageID, &body, sizeof body);
    });
  }
}

}  // namespace

void init() {
  g_shared = new (shm::alloc(sizeof(Shared))) Shared();
}

void enable() {
  g_shared->enabled.store(true, std::memory_order_release);
}

bool enabled() {
  return g_shared && g_shared->enabled.load(std::memory_order_acquire);
}

bool wait_for_report_until(std::chrono::steady_clock::time_point deadline) {
  using Clock = std::chrono::steady_clock;
  while (g_shared->generation.load(std::memory_order_acquire) == 0) {
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (left <= 0) return false;
    shm::wait(&g_shared->generation, 0, left);
  }
  return true;
}

bool wait_for_report() {
  return wait_for_report_until(std::chrono::steady_clock::now() + std::chrono::seconds(2));
}

void report(const Report& r) {
  bool first;
  {
    shm::Hold hold(g_shared->lock);
    first = g_shared->generation.load(std::memory_order_relaxed) == 0;
    g_shared->report = r;
    if (r.charge > 0 && r.percent > 0)
      g_shared->full_charge = static_cast<int64_t>(r.charge) * 100 / r.percent;
    g_shared->generation.fetch_add(1, std::memory_order_release);
  }
  shm::futex_wake_all(&g_shared->generation);
  if (first)
    logf("ikernel: battery: %d%%, %s, status %d, %d mV, %d mA, %d mAh, %d cycles", r.percent,
         r.plugged ? "external power" : "on battery", r.status, r.voltage, r.current, r.charge, r.cycles);
}

bool current(Report* out, int64_t* full_charge) {
  shm::Hold hold(g_shared->lock);
  if (g_shared->generation.load(std::memory_order_relaxed) == 0) return false;
  *out = g_shared->report;
  *full_charge = g_shared->full_charge;
  return true;
}

uint64_t add_interest(uint32_t port, const uint64_t refs[8], uint64_t service_node) {
  std::lock_guard<std::mutex> hold(g_clients_lock);
  Client c{};
  c.generation = g_shared->generation.load(std::memory_order_acquire);
  c.notifier = ipc::io_interest_create(port, service_node);
  if (!c.notifier) return 0;
  if (!g_watching) {
    pthread_t thread;
    void* baseline = reinterpret_cast<void*>(static_cast<uintptr_t>(c.generation));
    if (int err = create_host_thread(&thread, nullptr, watch_main, baseline)) {
      logf("ikernel: no thread for the battery (errno %d)", err);
      ipc::io_interest_cancel(c.notifier);
      return 0;
    }
    pthread_detach(thread);
    g_watching = true;
  }
  memcpy(c.refs, refs, sizeof c.refs);
  g_clients.push_back(c);
  return c.notifier;
}

void before_fork() { g_clients_lock.lock(); }

void after_fork(bool child) {
  if (child) {
    g_clients.clear();
    g_watching = false;
  }
  g_clients_lock.unlock();
}

}  // namespace idroid::battery
