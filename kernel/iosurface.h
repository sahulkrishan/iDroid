// SPDX-License-Identifier: GPL-3.0-or-later

// IOSurface, as IOSurface.framework's client sees the kernel (IOSurfaceRootUserClient):
// surfaces are files beside the guest root that every process maps by id, a table of them
// sits in the shared arena. Each file starts with one page of state shared by all clients
// (seed, use count, ...) followed by the pixels.
//
// With a GPU whose host has a surface RAM (kernel/gpu.h), a surface is a part of that one file
// instead, laid out the same, so the GPU works on its pixels in place: the host's device keeps
// its own copy of a surface it draws into, and a CPU's lock of the surface (the lock trap) is
// where that copy reaches the pixels.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace idroid::iosurface {

struct Plane {
  uint64_t width, height, offset, bytes_per_row, size;
  uint16_t bytes_per_element;
  uint8_t element_width, element_height;
  uint64_t base = 0;  // IOSurfacePlaneBase: byte offset of plane backing start (<= offset when extended pixels exist)
  bool has_base = false;
  bool has_offset = false;
  uint32_t ext_left = 0, ext_right = 0, ext_top = 0, ext_bottom = 0;
};

// The creation properties that decide a surface's layout (0: derive it).
struct Props {
  uint64_t width, height, bytes_per_row, alloc_size;
  uint32_t pixel_format, plane_count, cache_mode;
  uint16_t bytes_per_element;
  uint8_t element_width, element_height;
  Plane planes[4];
  uint64_t offset = 0;  // IOSurfaceOffset: byte offset of visible pixel (0, 0) for single-plane surfaces
};

// Derives missing stride/size fields and checks that explicit strides and sizes hold every row's elements.
bool layout(Props& p);

// A surface's bulk attachments (colour description, alpha, ...): every client reads them from the
// surface's shared state page. Puts those of `changed` (IOSurface.framework's mask) from `from`,
// which has the first `have` bytes of them, into the ones at `at`; with no `from` takes them away,
// which leaves zeros.
constexpr uint64_t kBulkAttachments = 0x84;
void set_bulk_attachments(uint8_t* at, const uint8_t* from, uint64_t have, uint64_t changed);

// Creates the shared table (first process, before any fork).
void init();
// Forgets this process's mappings (exec: the address space is gone).
void reset();
// Keep this process's local mapping table stable across the host fork.
void before_fork();
void after_fork(bool child);
// In a fork's child: a lock a thread of the parent's held is not held here.
void reset_after_fork();
// Releases orphaned mappings captured across fork once VM and memobj locks are reset.
void finish_fork_cleanup();
void port_gone(uint32_t id);

// A user-client method (io_connect_method on IOSurfaceRoot). props is set for selector 0.
// Returns an IOReturn; struct_out is resized to the bytes produced.
int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out);

// iokit_user_client_trap on IOSurfaceRoot: index and its arguments. Returns an IOReturn.
uint64_t trap(uint32_t index, const uint64_t* p);

// For the framebuffer: takes a reference to the surface (as the display does to the
// buffer it shows) and gives its layout and its pixels in this process, which stay mapped
// until unhold. False if there is no such surface.
bool hold(uint32_t id, Props* layout, void** base);
void unhold(uint32_t id);

// For the GPU (the bundle's ask for a surface's block in place): where the pixels of surface
// `id`, which this process maps at `base` and asks `length` bytes of, lie in the surface RAM,
// as whole pages. False for a surface that lies in none, or is not that. The surface's CPU
// locks go to the GPU's host from here on.
bool pages_for_gpu(uint32_t id, uint64_t base, uint64_t length, uint64_t* at, uint64_t* pages_length);
// A locked pixel range already mapped by this process. Unlike pages_for_gpu
// this is a CPU write, and must not mark the surface as GPU-backed.
bool ram_pixels(uint32_t id, uint64_t base, uint64_t length, uint64_t* at);
// Before this process reads the pixels of surface `id` without a lock of the client's (the
// panel link's scan of the front buffer): they hold what the GPU drew.
void cpu_reads(uint32_t id);
// Before this process writes the pixels of surface `id` without a lock of the client's (the
// scaler's copy into it): the GPU reads them at its next use, and the seed changes as at a
// writer's unlock.
void cpu_writes(uint32_t id);

}  // namespace idroid::iosurface
