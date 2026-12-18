// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU: an accelerator service Metal finds (IOAcceleratorES) and the user clients of
// reims-vgpu's guest Metal bundle on it (/System/Library/Extensions/reims-graphics.bundle,
// class RgfxMetalDevice), with ikernel in the place of that project's guest kext.
//
// Apple's IOGPU base's two calls are answered here. The bundle's own client is one of two:
//  - with a host (--gpu SOCKET), the process's client at the GPU's host process, which holds
//    reims-vgpu's device and does the kext's part (kernel/gpu_link.h): its calls go there as
//    they are, and the blocks of the device's region it is given are mapped here, in its window;
//  - with none (--gpu-record FILE), the open of a device recorded on a host (the registers a
//    driver's start reads and the device info, as the host library gave them there): the
//    features, device info, context and completion wait, and nothing the device would carry out.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpu_link.h"

namespace idroid::gpu {

// The class of the accelerator's registry entry Metal matches.
inline constexpr char kServiceClass[] = "IOAcceleratorES";
// The connect type of the bundle's own client on it ('RGFX'): the one whose calls are many.
inline constexpr uint32_t kBundleClient = 0x52474658;

// --gpu-record FILE (a host path): the device the accelerator answers for. False, with
// the reason logged, where the file is not a record this kernel reads.
bool use_record(const char* host_path);
// --gpu SOCKET: the GPU's host process, at a unix socket's path ("@name": the abstract
// namespace). False, with the reason logged, where no host answers there with a device.
bool use_host(const char* socket_path);
// Whether there is a device: the registry has the accelerator only then.
bool present();
// A recorded accelerator can be enumerated but cannot execute Metal blits.
bool has_host();
// The immutable boot-time liveness descriptor, inherited by guest forks.
bool is_host_pidfd(int fd);
// --gpu-only NAME (repeatable): only these programs may see an accelerator.
void allow_only(const char* program);
bool restricted();
// --gpu-not NAME: a program (its file's name) that finds no accelerator, so Metal gives it no
// device, as in a boot without a GPU. For one whose use of it the host's driver cannot take.
void keep_from(const char* program);
// Whether this process's program is one of those.
bool kept_from_here();
// Whether the program of that name is one of them.
bool kept_from(const char* program);

// IOServiceOpen on the accelerator with this connect type. Returns an IOReturn.
int32_t open(uint32_t type);
// IOServiceClose of such a connection.
void close(uint32_t type);
// Forgets this process's context (exec: the address space is gone).
void reset();
// Keep clientless sockets and the surface RAM descriptor stable across
// the host fork. Acquire after the IOSurface local lock.
void before_fork();
void after_fork(bool child);
// In a fork's child: the parent's client and context are not its own.
void reset_after_fork();

// A user-client method on a connection of `type`. struct_out_max is the size the caller
// gave for its struct output. Returns an IOReturn; out keeps the count asked for,
// struct_out is resized to the bytes produced.
int32_t method(uint32_t type, uint32_t selector, std::span<const uint64_t> in,
               const std::string& struct_in, uint64_t struct_out_max, std::span<uint64_t> out,
               std::vector<uint8_t>& struct_out);

// ---- shared events across processes (with a host) ------------------------------------------------
//
// reims-vgpu's kext hands a process's shared event to another through a port: a connection of
// type 'RGSE' on the accelerator, which the process that opened it makes name its event
// (selector 10) and of which any process that holds it makes an event of its own (selector
// 11). Here the port is a kernel object every process reads the same, its datum
// kEventPortTag | the name the host gave it (kernel/gpu_link.h).
inline constexpr uint32_t kEventClient = 0x52475345;
inline constexpr uint64_t kEventPortTag = 1ull << 63;

// A new port's name, 0 where the device makes none.
uint64_t event_port_open();
// A call on the port `name`. Returns an IOReturn; out keeps the count asked for.
int32_t event_method(uint64_t name, uint32_t selector, std::span<const uint64_t> in,
                     std::span<uint64_t> out);
// The port's last send right is gone. Called with the IPC tables locked: the host hears of
// it at this or another process's next call.
void event_port_gone(uint64_t name);

// The display's part in a swap (kernel/iokit.cpp), on the thread that shows swaps. Waits
// until the event of port `name` is at least `value`: false where it is not after
// `timeout_ms`.
bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms);
// Sets the event of port `name` to `value`.
void event_signal(uint64_t name, uint64_t value);
// Shows surface `surface` on the display from the GPU's own picture of it (the host's display
// link, kernel/display_link.h). False where the host shows nothing now. `*copied` (where
// asked for): the picture is in the display's own buffer, and the surface may be drawn into
// again though it is what the screen shows. `since_ns` (CLOCK_MONOTONIC), where nonzero, is when
// the compositor gave the swap, and `period_ns` the panel's refresh period, which the host times
// its part of the frame against (kernel/gpu_link.h's kPresent). `swap`, where nonzero, is the
// swap's id, which shown() names it by once it is on the screen. `not_before_ns`
// (CLOCK_MONOTONIC), where nonzero, is the time the screen is not to show the picture before
// (kernel/frame_pace.h).
bool present_surface(uint32_t surface, bool* copied = nullptr, uint64_t since_ns = 0, uint64_t period_ns = 0,
                     uint32_t swap = 0, uint64_t not_before_ns = 0);
// A swap the screen has shown (kernel/gpu_link.h's kShown): the id its present gave, when its
// picture was on the glass (CLOCK_MONOTONIC nanoseconds) and how long before that the screen's
// compositor took it (0: not known).
using Shown = gpulink::Shown;
// Waits up to `timeout_ms` for swaps the screen has shown and writes up to `max` of them, oldest
// first, on a connection of the calling thread's own (`*link`, -1 before the first call; the
// caller closes it): how many, 0 after the wait; -1 where no host answers (there is none, or it
// is gone), -2 where the host tells of no swap (it has no display of its own, or is from before
// kShown).
int shown(int* link, Shown* out, int max, uint32_t timeout_ms, unsigned feedback);
// The calling thread carries iOS's frames (the compositor's render thread, `compositor`, or
// an app's main thread): the host gives it the frame's performance hint (kernel/gpu_link.h's
// kFrameThread). Nothing where there is no host.
void frame_thread(bool compositor = false);

// The single-layer case with no outstanding release from the previous swap. `swap` and
// `not_before_ns` as present_surface's.
gpulink::SwapResult swap_surface(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                                 uint64_t wait_name, uint64_t wait_value, uint32_t timeout_ms,
                                 uint64_t signal_name, uint64_t signal_value, uint32_t swap = 0,
                                 uint64_t not_before_ns = 0);

// ---- surfaces in place (with a host) -------------------------------------------------------------
//
// The GPU works on an IOSurface's own pages where they are bytes of the host's surface RAM, one
// file every surface is then allocated from (kernel/iosurface.cpp, kernel/gpu_link.h): the
// bundle's ask for the surface's block in place carries where the surface lies in it, and the
// host's device keeps a copy of the surface in the GPU's memory, which meets the pages at a
// CPU's lock of the surface.
//
// The surface RAM's file, open in this process, and its size: false where the host has none.
bool surface_ram(int* fd, uint64_t* size);
// A CPU's lock of surface `id`, one a block in place was asked for: returns once its pages
// hold what the GPU drew; a lock that writes has the GPU read them again.
void surface_lock(uint32_t id, bool read_only);
// Surface `id` is gone from every process. False where the host still uses its pages, which
// then are no other surface's.
bool surface_gone(uint32_t id);
// The bytes IOSurface aligns the bytes per row and the plane offsets it works out to, so that the
// host's GPU can lie a linear image over a surface's pages in place (kernel/iosurface.cpp). It is
// the device info's linear_row_alignment, read as reims-vgpu's guest kext reads it: a power of two
// past 64 and at most a page, else IOSurface's own 64. It is 64 without a device. Set before the
// first fork, and so the same in every process.
uint32_t surface_row_alignment();
// Has CoreVideo lay out its buffers' rows at surface_row_alignment() too: writes the guest's
// preference com.apple.corevideo corevideo_minimum_alignment (in /Library/Preferences, every
// user's) under the root. CoreVideo aligns the bytes per row of the buffers it makes to the least
// common multiple of that preference (64 where it is not set) and what the creator asks for, and
// never asks IOSurface for its alignment: at 64 bytes, the surfaces of CVPixelBufferPools (the
// camera's frames) are copies for the GPU. Called once at boot, before launchd, so that cfprefsd
// reads it as it starts.
void write_corevideo_alignment();

}  // namespace idroid::gpu
