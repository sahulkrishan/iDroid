// SPDX-License-Identifier: GPL-3.0-or-later

// Mach memory entries (named memory objects) shared between processes: each is a backing
// file in /.ikernel-shm/mem-<id> whose metadata sits in the shared arena.
//
// Mutable entries (MAP_MEM_VM_SHARE / NAMED_CREATE) are mapped MAP_SHARED so writes are
// visible across processes. Immutable CoW snapshot entries (MAP_MEM_VM_COPY / large
// mach_vm_copy) are always mapped MAP_PRIVATE, and write-protected in the local process
// until a write occurs (on_write_fault / prepare_write), allowing repeated mach_vm_copy +
// make_entry(VM_COPY) handoffs (e.g. lsd's 11.5 MiB CSStore) to run zero-copy.
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

namespace idroid::memobj {

// Creates the shared table (first process, before any fork).
void init();

// mach_make_memory_entry_64. *size in/out; returns a kern_return_t and the new entry's
// send right name in *name.
int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name);

// Whose ledger an entry's pages may be given to (mach_memory_entry_ownership): an object of
// its own made with MAP_MEM_NAMED_CREATE and MAP_MEM_LEDGER_TAGGED or MAP_MEM_PURGABLE, not
// a copy or the pages of a region of no such object. An entry of part of such an object (a
// sub-entry, a region over part of its mapping) is the object's own entry here, so it can
// give them as XNU's cannot (tests/abi/deviations.txt).
enum class Ledger : uint8_t { kNone, kTagged, kPurgeable };
Ledger ledger_of(uint64_t index);

// A port naming entry `index` is gone (its last send right was released).
void port_gone(uint64_t index);

// mach_vm_map of a memory entry (by its index, the kobject data). Returns a kern_return_t.
int map_entry(uint64_t index, uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags,
              uint64_t offset, bool copy, int cur_prot);
// Cross-task mach_vm_map / mach_vm_remap into another guest task (mapped lazily on first access).
int map_entry_remote(int target_task, uint64_t index, uint64_t* addr, uint64_t size, uint64_t mask,
                     uint32_t flags, uint64_t offset, bool copy, int cur_prot);
int remap_remote(int target_task, uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags,
                 uint64_t src, bool copy, int* cur, int* max);
// Async-signal-safe SIGSEGV hook for lazily realizing cross-task mappings.
bool on_remote_fault(uint64_t addr);
// Releases any pending cross-task mappings owned by a dying task.
void task_gone(int task);

// mach_vm_remap within this task: maps the pages at src again at *addr (file-backed
// ranges map the same file; others are copied). Returns a kern_return_t.
int remap(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, uint64_t src, bool copy,
          int* cur, int* max);

// mach_vm_copy within this task: large aligned, non-overlapping copies use CoW for one
// private destination mapping and stage the source before copying across writable mappings.
int vm_copy(uint64_t src, uint64_t size, uint64_t dst);

// madvise(MADV_ZERO) within this task: the whole guest pages [addr, addr + size) read as zeroes
// after. Whatever the memory is, ikernel does not fault on it. It ends at a page that XNU does
// not zero, with the reason (a kern_return_t): one that cannot be written (1 if nothing is
// mapped there, else 2), one of a file (2 if shared, 8 if private), or of a copy not written to
// yet (8). The pages before it are zeroed, it and those after it are left as they were.
int zero(uint64_t addr, uint64_t size);

// Async-signal-safe SIGSEGV handler hooks: handle_write_fault() checks signal/code/pc
// eligibility (accepting SEGV_ACCERR as well as SEGV_MAPERR for Linux 4.19 kernels with
// CONFIG_SPECULATIVE_PAGE_FAULT, while rejecting instruction-fetch and user-sent signals)
// and delegates to on_write_fault(). If `addr` lies in a write-protected CoW snapshot range
// whose logical protection includes PROT_WRITE, restores writable protection (letting Linux
// MAP_PRIVATE CoW duplicate only touched pages) and returns true. Another writer already
// faulting on that range can retry once after the first removed the guard.
bool on_write_fault(uint64_t addr);
bool handle_write_fault(int sig, int si_code, uint64_t pc, uint64_t addr);

// Unprotects any write-protected CoW snapshot range overlapping [addr, addr + len) before
// host kernel syscalls (read/pread/recv/madvise) write into it. Returns true if any range
// was unprotected.
bool prepare_write(uint64_t addr, uint64_t len);

// What mach_vm_region answers: the first region of the guest's that ends above `at`, with its
// logical protection. False: nothing above.
struct Region {
  uint64_t lo, hi, offset;
  int prot;
  bool shared;
  uint64_t dev = 0;
  uint64_t inode = 0;
};
bool region(uint64_t at, Region* out);
// Reads the first mapped guest region ending above `at` from an open `/proc/<pid>/maps` fd
// (used for cross-task mach_vm_region / mach_vm_region_recurse), applying the same 16 KiB
// sub-page tail coalescing as self-task region().
bool region_from_maps_fd(int fd, uint64_t at, Region* out);
// Coalesces 4 KiB sub-page anonymous zero-fill tails installed inside a 16 KiB guest page
// back into their parent private file mapping so VM region queries report guest page boundaries.
void coalesce_subpage_tails(std::vector<Region>& regs);

// Keeps the per-process VMA cache in sync with unmaps, overwrites, mprotect, fork, and exec.
void on_unmap(uint64_t addr, uint64_t len);
// [addr, addr + len) is private anonymous memory ikernel has just made for the guest, readable and
// writable (region_notes.h).
void note_region(uint64_t addr, uint64_t len);
// Its mapping becomes another, with the same bytes at the same place (vm::make_shareable).
void forget_region(uint64_t addr, uint64_t len);
void on_protect(uint64_t addr, uint64_t len, int new_prot);
// Advances the per-process VMA snapshot generation. Any path that creates, replaces,
// unmaps, or changes protection on a host mapping in [vm::kGuestLo, vm::guest_hi()) must
// call bump_maps_gen() after its final mmap/munmap/mprotect/mremap syscall completes so
// concurrent mach_vm_region snapshots never retain pre-mutation or intermediate reservations.
// A change that knows its range says so (bump_maps_gen(lo, hi)): a thread's snapshot then
// stays good for the addresses no change since met, and is read again only where one did.
inline std::atomic<uint64_t> g_maps_gen{1};
struct MapsChange {
  std::atomic<uint64_t> gen{0}, lo{0}, hi{0};
};
inline constexpr uint64_t kMapsChanges = 512;
inline MapsChange g_maps_changes[kMapsChanges];
// A slot's generation while a writer fills it in. Change generations never reach it.
inline constexpr uint64_t kMapsChangeBusy = UINT64_MAX;
// Takes the slot of change g for its writer alone: nullptr where another writer still holds it
// (one paused while kMapsChanges more changes went by). That change then goes unrecorded, and
// a reader takes it as unknown. It never waits, as it may run in a signal handler.
inline MapsChange* claim_maps_change(uint64_t g) {
  MapsChange& c = g_maps_changes[g % kMapsChanges];
  uint64_t cur = c.gen.load(std::memory_order_relaxed);
  if (cur == kMapsChangeBusy ||
      !c.gen.compare_exchange_strong(cur, kMapsChangeBusy, std::memory_order_acquire, std::memory_order_relaxed))
    return nullptr;
  std::atomic_thread_fence(std::memory_order_release);
  return &c;
}
inline void publish_maps_change(MapsChange* c, uint64_t g, uint64_t lo, uint64_t hi) {
  c->lo.store(lo, std::memory_order_relaxed);
  c->hi.store(hi, std::memory_order_relaxed);
  c->gen.store(g, std::memory_order_release);
}
inline void bump_maps_gen(uint64_t lo, uint64_t hi) {
  const uint64_t g = g_maps_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
  // A seqlock of one write: a reader that finds the slot's generation other than g, before or
  // after it reads the range, takes the change as unknown and reads the whole map again.
  if (MapsChange* c = claim_maps_change(g)) publish_maps_change(c, g, lo, hi);
}
inline void bump_maps_gen() { bump_maps_gen(0, UINT64_MAX); }
void reset_local();
void reset_lock_after_fork();

// Returns the logical guest protection for `addr` (restoring PROT_WRITE if `addr` is
// temporarily write-protected for CoW). O(1) fast exit when no CoW mappings exist.
int logical_prot(uint64_t addr, int host_prot);

}  // namespace idroid::memobj
