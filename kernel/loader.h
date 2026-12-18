// SPDX-License-Identifier: GPL-3.0-or-later

// Builds a guest process image: the shared cache, the commpages, the main executable and
// the initial stack dyld expects (KernelArgs).
#pragma once
#include <cstdint>

namespace idroid::loader {

struct SharedCache {
  uint64_t base = 0;   // mapped address of the first subcache header
  uint64_t size = 0;   // shared region size (end of the last mapping - base)
  uint8_t uuid[16] = {};
  uint64_t dyld_entry = 0;  // dyldInCacheEntry
  uint64_t dyld_mh = 0;     // dyldInCacheMH
  uint64_t dev = 0, ino = 0;
  uint64_t dynamic_offset = 0, dynamic_size = 0;
};
extern SharedCache g_cache;
extern uint32_t g_platform;  // LC_BUILD_VERSION platform: 1 macOS, 2 iOS
inline bool is_macos() { return g_platform == 1; }

// (device, inode) -> guest path for the files the kernel opened itself (fsgetpath).
void register_file(uint64_t dev, uint64_t ino, const char* guest_path);
const char* known_path(uint64_t dev, uint64_t ino);

// Maps every subcache found in the guest directory with the cache (resolved under the
// root). Fatal on failure.
// The guest directory of the firmware's shared cache (the OS cryptex's, or the System
// volume's where the firmware has no cryptex).
const char* shared_cache_dir();
void map_shared_cache(const char* guest_dir);
// Resets guest VM and prepares the shared cache for a fresh exec: when this process
// inherited pristine read-only/RX shared cache mappings, keeps them intact and only
// remaps the writable subcache data segments; otherwise performs a full vm::reset +
// map_shared_cache.
void reset_and_map_shared_cache(const char* guest_dir);
// A PACGA in the shared cache's code that trapped (a host without FEAT_PAuth, which
// ikernel then emulates): rewrites it to a branch into a stub that computes the same code
// without a signal (kernel/pacga.h). Called from the SIGILL handler; does nothing where no
// stub region is in reach, the site is not the cache's code, or another thread is patching.
void patch_pacga(uint64_t site, uint32_t insn);
// True when `insn` at `site` in the shared cache's code is a `B` into a published PACGA
// stub (another thread rewrote the PACGA after this thread trapped on it).
bool is_pacga_branch(uint64_t site, uint32_t insn);

struct Image {
  uint64_t mh = 0;  // address of the image's mach_header_64
  uint64_t entry = 0;  // LC_UNIXTHREAD pc (dyld), slid
  uint64_t all_image_info_addr = 0;  // slid __DATA/__DATA_DIRTY,__all_image_info (dyld)
  uint64_t all_image_info_size = 0;
  uint64_t dev = 0, ino = 0;
  uint32_t platform = 2;  // LC_BUILD_VERSION platform (default PLATFORM_IOS)
  uint8_t cdhash[20] = {};
  bool has_cdhash = false;
};
// Maps /usr/lib/dyld (MH_DYLINKER) at a slide. Returns 0 or a Darwin errno.
int map_dylinker(const char* guest_path, Image* out);
// Rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in a writable code range.
void rewrite_tpidrro(uint64_t addr, uint64_t len);
// Maps a thin or fat arm64/arm64e MH_EXECUTE. Returns 0 or a Darwin errno.
int map_executable(const char* guest_path, Image* out);

// Allocates the main thread's stack and writes KernelArgs:
//   [mh] [argc] argv... 0 envp... 0 apple... 0
// Returns the initial sp.
uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port);

}  // namespace idroid::loader
