// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the display link (kernel/display_link.h): the window the library presents
// the panel's pictures into, and each picture's way to the app as the buffer it was drawn in.
//
// The window is an AImageReader's: a buffer queue this process consumes. The library's swapchain
// on it gives each presented frame as an image whose AHardwareBuffer goes to the app, which
// sets it on its panel layer and says when it is off the screen; then the image goes back to
// the queue. Nothing reads or copies a pixel here.
//
// The app listens on a socket this process (adb's shell user) may not connect to, so a relay
// run as the app's user carries the packets: `relay` is its command line, to which the number
// of the inherited socket is appended.
#pragma once
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImageReader.h>
#include <reims_vgpu.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "display_gate.hpp"
#include "display_link.h"
#include "display_socket.hpp"
#include "gpu_link.h"
#include "swap_images.hpp"

class DisplayOut {
 public:
  // `say` writes a line of the host's log.
  explicit DisplayOut(void (*say)(const char* fmt, ...)) : say_(say) {}

  bool start(uint32_t width, uint32_t height, const std::string& relay) {
    width_ = width, height_ = height, relay_ = relay;
    const char* drv = getenv("IDROID_VULKAN_DRIVER_NAME");
    panvk_ = drv && strcmp(drv, "libvulkan_panfrost.so") == 0;
    reader_ = make_reader(&window_);
    if (!reader_) return false;
    const pid_t parent = display_socket::direct_parent(getenv("IDROID_DISPLAY_DIRECT"), relay.c_str());
    std::thread([this, parent] { link_loop(parent); }).detach();
    return true;
  }

  ANativeWindow* window() const { return window_; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  int64_t display_period_ns() const { return display_period_ns_.load(std::memory_order_relaxed); }

  // Whether the app shows what is presented now.
  bool showing() const { return gate_.showing(); }

  // Waits up to `timeout` while a compatible app explicitly reports no visible display
  // surface, waking immediately when the surface returns or the link falls back.
  bool wait_until_showing(std::chrono::milliseconds timeout) {
    return gate_.wait_until_showing(timeout);
  }

  // A second's count, for the log: frames sent, and since the start. A present shows the
  // layer again. `swap`, where nonzero, is the id of the swap the present is of: the frame the
  // present makes is the swap's, and take_shown tells of the swap once that frame is on the glass.
  // `not_before_ns`, where nonzero, is the time the screen is not to show that frame before
  // (CLOCK_MONOTONIC), which goes to the app with it.
  void note_presented(uint32_t swap, uint64_t not_before_ns = 0) {
    std::lock_guard<std::mutex> hold(lock_);
    ++presented_;
    hidden_ = false;
    if (swap) presents_.posted(swap, mono_ns(), not_before_ns);
  }

  // The present of `swap` makes no frame (the device refused it).
  void forget_presented(uint32_t swap) {
    std::lock_guard<std::mutex> hold(lock_);
    if (swap) presents_.refused(swap);
  }

  // The present of `swap` saw its picture drawn: no frame queued from now on is an earlier
  // present's (swap_images.hpp).
  void note_drawn(uint32_t swap) {
    std::lock_guard<std::mutex> hold(lock_);
    if (swap) presents_.drawn(swap, mono_ns());
  }

  // A swap whose frame the screen has shown: when the panel lit it (CLOCK_MONOTONIC nanoseconds;
  // 0 where the app that shows it does not tell) and how long before that the screen's
  // compositor took it (0: not known).
  using Shown = idroid::gpulink::Shown;

  // Waits up to `timeout_ms` for swaps shown that no one has been told of, and gives up to `max`
  // of them, oldest first: how many.
  int take_shown(Shown* out, int max, uint64_t timeout_ms, unsigned feedback) {
    std::unique_lock<std::mutex> hold(lock_);
    feedback_ = feedback;
    shown_changed_.wait_for(hold, std::chrono::milliseconds(timeout_ms), [&] { return !shown_.empty(); });
    int n = 0;
    for (; n < max && !shown_.empty(); ++n) {
      out[n] = shown_.front();
      shown_.pop_front();
    }
    return n;
  }

  // The layer hides until the next present: the screen is the panel link's (a picture the CPU
  // made, which the device holds no texture of). A frame of an earlier present that comes after
  // this is not sent: it would show the layer again.
  void hide() {
    std::lock_guard<std::mutex> hold(lock_);
    if (hidden_) return;
    hidden_ = true;
    if (link_ < 0 || !showing_) return;
    DisplayPacket p = {kDisplayFrame, 0, 0, 0, 0};
    if (send(link_, &p, sizeof p, MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof p)) shutdown(link_, SHUT_RDWR);
  }

 private:
  // 120 Hz presentation with async release-fence feedback can legitimately keep 5-6 images
  // in flight at once (app/jni/display.c caches up to kBuffers = 16).
  static constexpr int32_t kImages = 8;
  // One ID scheme per link. Android 11 has no AHardwareBuffer_getId.
  using GetId = int (*)(const AHardwareBuffer*, uint64_t*);
  const GetId get_id_ = reinterpret_cast<GetId>(dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId"));

  AImageReader* make_reader(ANativeWindow** window) {
    // On ARM Mali with PanVK over mali_kbase, COMPOSER_OVERLAY selects vendor AFBC/tiled
    // layouts that SurfaceFlinger shows black; linear uncompressed buffers stay zero-copy.
    const uint64_t usage = panvk_
        ? (AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
           AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN)
        : (AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
    AImageReader* reader = nullptr;
    media_status_t result = AImageReader_newWithUsage(static_cast<int32_t>(width_), static_cast<int32_t>(height_),
                                                      AIMAGE_FORMAT_RGBA_8888, usage, kImages, &reader);
    if (result != AMEDIA_OK || !reader) {
      say_("the display: no image reader (%d)", result);
      return nullptr;
    }
    AImageReader_ImageListener listener = {this, [](void* ctx, AImageReader* source) {
                                             static_cast<DisplayOut*>(ctx)->image_available(source);
                                           }};
    AImageReader_BufferRemovedListener removed = {
        this, [](void* ctx, AImageReader* source, AHardwareBuffer* buffer) {
          static_cast<DisplayOut*>(ctx)->buffer_removed(source, buffer);
        }};
    if (AImageReader_getWindow(reader, window) != AMEDIA_OK || !*window ||
        AImageReader_setImageListener(reader, &listener) != AMEDIA_OK ||
        (!get_id_ && AImageReader_setBufferRemovedListener(reader, &removed) != AMEDIA_OK)) {
      say_("the display: cannot set up the image reader");
      AImageReader_delete(reader);
      return nullptr;
    }
    ANativeWindow_setBuffersDataSpace(*window, ADATASPACE_SRGB);
    return reader;
  }

  // The old images are still acquired. Once the window thread has destroyed its
  // producer, deleting that reader cannot return them to a live swapchain.
  bool replace_reader() {
    ANativeWindow* next_window = nullptr;
    AImageReader* next = make_reader(&next_window);
    if (!next) return false;
    {
      std::lock_guard<std::mutex> hold(lock_);
      next_reader_ = next;
    }
    const bool replaced = rvg_android_replace_native_window(next_window);
    AImageReader* discard = next;
    std::vector<AHardwareBuffer*> drop;
    {
      std::lock_guard<std::mutex> hold(lock_);
      next_reader_ = nullptr;
      if (replaced) {
        discard = reader_;
        reader_ = next;
        held_.clear();  // AImageReader_delete also deletes each acquired image.
        retired_ = false;
        sync_gate_locked();
      }
      drop = take_fallback_buffers_locked(discard);
    }
    if (!get_id_) AImageReader_setBufferRemovedListener(discard, nullptr);
    release_buffers(drop);
    AImageReader_delete(discard);
    return replaced;
  }

  static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  static int64_t mono_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
  }

  void shown_locked(const Shown& shown) {
    shown_.push_back(shown);
    if (shown_.size() > kShownKept) shown_.pop_front();  // no one asks
    shown_changed_.notify_all();
  }

  void reset_counts_locked(double since) {
    since_ = since;
    frames_ = presented_ = released_ = dropped_ = waited_ = 0;
  }

  static void release_buffers(const std::vector<AHardwareBuffer*>& buffers) {
    for (AHardwareBuffer* b : buffers) AHardwareBuffer_release(b);
  }

  std::vector<AHardwareBuffer*> take_fallback_buffers_locked(AImageReader* source) {
    std::vector<AHardwareBuffer*> drop;
    for (auto it = fallback_ids_.begin(); it != fallback_ids_.end();) {
      if (!source || it->first.first == source) {
        sent_.erase(it->second);
        drop.push_back(it->first.second);
        it = fallback_ids_.erase(it);
      } else {
        ++it;
      }
    }
    return drop;
  }

  void buffer_removed(AImageReader* source, AHardwareBuffer* buffer) {
    AHardwareBuffer* release = nullptr;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = fallback_ids_.find({source, buffer});
      if (it != fallback_ids_.end()) {
        sent_.erase(it->second);
        release = it->first.second;
        fallback_ids_.erase(it);
      }
    }
    if (release) AHardwareBuffer_release(release);
  }

  // Without platform IDs, retain each live buffer until its reader removes it or
  // the link ends. A recycled address must never reuse an ID the app may have cached.
  uint64_t buffer_id_locked(AImageReader* source, AHardwareBuffer* buffer) {
    uint64_t id = 0;
    if (get_id_) return get_id_(buffer, &id) == 0 ? id : 0;
    const auto key = std::make_pair(source, buffer);
    auto it = fallback_ids_.find(key);
    if (it != fallback_ids_.end()) return it->second;
    AHardwareBuffer_acquire(buffer);
    id = next_fallback_id_++;
    if (next_fallback_id_ == 0) next_fallback_id_ = 1;
    fallback_ids_.emplace(key, id);
    return id;
  }

  // The reader's thread: a frame the library presented.
  void image_available(AImageReader* source) {
    std::unique_lock<std::mutex> hold(lock_);
    if (source == reader_ && held_.size() == kImages) {
      // SurfaceFlinger may still be scanning out the oldest image.
      ++waited_;
      image_released_.wait(hold, [&] { return held_.size() < kImages || retired_ || source != reader_; });
    }
    // The new producer may draw before the replacement call returns. Drain its
    // frames while there is no link. Never acquire from the retired reader.
    if (source != next_reader_ && (source != reader_ || retired_)) return;
    AImage* image = nullptr;
    int fence = -1;
    media_status_t r = AImageReader_acquireNextImageAsync(source, &image, &fence);
    if (r != AMEDIA_OK || !image) {
      if (++failures_ <= 5) say_("the display: no image of a presented frame (%d)", r);
      return;
    }
    // The swap whose present made the image, by when the device queued it (the window's
    // default time: CLOCK_MONOTONIC as the buffer is queued), and the time that present gave for
    // the frame: 0 where none is known. Where more than one present may have made it (`sure`
    // false), the swap is one to report as shown and no more. Of every image taken, before any
    // is dropped: the images are told apart by their order too (swap_images.hpp).
    int64_t queued_ns = 0;
    AImage_getTimestamp(image, &queued_ns);
    uint64_t not_before_ns = 0;
    bool sure = false;
    const uint32_t swap = presents_.image(queued_ns, mono_ns(), &not_before_ns, &sure);
    // PanVK's acquire fence is not always signalled cleanly across MediaTek SurfaceFlinger;
    // wait here and publish without a fence only once the fence has signalled.
    if (panvk_ && fence >= 0) {
      pollfd p = {fence, POLLIN, 0};
      int waited;
      do {
        p.revents = 0;
        waited = poll(&p, 1, 200);
      } while (waited < 0 && errno == EINTR);
      if (waited <= 0 || !(p.revents & POLLIN)) {
        if (++failures_ <= 5) say_("the display: PanVK acquire fence did not signal (%d)", waited);
        AImage_deleteAsync(image, fence);
        ++dropped_;
        return;
      }
      close(fence);
      fence = -1;
    }
    AHardwareBuffer* buffer = nullptr;
    if (link_ < 0 || !showing_ || hidden_ || AImage_getHardwareBuffer(image, &buffer) != AMEDIA_OK || !buffer) {
      AImage_deleteAsync(image, fence);
      ++dropped_;
      return;
    }
    const uint64_t id = buffer_id_locked(source, buffer);
    if (!id) {
      // A transient platform error must not mix native and generated IDs.
      if (++failures_ <= 5) say_("the display: cannot get a buffer ID");
      AImage_deleteAsync(image, fence);
      ++dropped_;
      return;
    }
    bool ok = true;
    if (!sent_.count(id)) {
      AHardwareBuffer_Desc d = {};
      AHardwareBuffer_describe(buffer, &d);
      DisplayPacket p = {kDisplayBuffer, static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32), d.width,
                         d.height};
      ok = send(link_, &p, sizeof p, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p) &&
           AHardwareBuffer_sendHandleToUnixSocket(buffer, link_) == 0;
      if (ok) sent_.insert(id);
    }
    const uint32_t seq = ++seq_;
    // An app that says when a frame is on the glass is asked of every swap's frame, so that the
    // swaps are told of in their frames' order (swap_images.hpp, FrameSwaps); the time it gives
    // is the swap's only where the image is its present's for certain.
    const bool awaited = swap && tells_glass_times_;
    uint64_t sent_ns = 0;
    // The frame's time goes ahead of it, to an app that keeps frames to their times.
    if (ok && not_before_ns && paces_frames_) {
      DisplayPacket p = {kDisplayFrameTime, seq, static_cast<uint32_t>(not_before_ns),
                         static_cast<uint32_t>(not_before_ns >> 32), 0};
      ok = send(link_, &p, sizeof p, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p);
    }
    if (ok) {
      DisplayPacket p = {kDisplayFrame, static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32), seq,
                         (fence >= 0 ? kDisplayAcquireFence : 0u) |
                             (release_fences_ ? kDisplayReleaseFences : 0u) | (awaited ? kDisplayGlassTime : 0u) |
                             (awaited && sure && (feedback_ & idroid::gpulink::kTimeline) ? kDisplayTimeline : 0u) |
                             (awaited && sure && (feedback_ & idroid::gpulink::kTransit) ? kDisplayMeasure : 0u)};
      iovec iov = {&p, sizeof p};
      msghdr msg = {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
      if (fence >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fence, sizeof(int));
      }
      if (awaited && sure && (feedback_ & idroid::gpulink::kTransit)) sent_ns = mono_ns();
      ok = sendmsg(link_, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p);
    }
    if (!ok) {
      // An IDBF header may have arrived without its handle. Restart the packet stream.
      shutdown(link_, SHUT_RDWR);
      AImage_deleteAsync(image, fence);
      ++dropped_;
      return;
    }
    if (fence >= 0) close(fence);
    held_[seq] = image;
    // The swap is told of once the app says its frame is on the glass, in the frames' order:
    // with the screen's time where the image is its present's for certain, and with none where
    // it is not. Where the app does not say, at once and with no time.
    if (awaited) {
      if (const uint32_t unseen = frame_swaps_.sent(seq, swap, sure, sent_ns)) shown_locked({unseen, 0, 0});
    } else if (swap) {
      shown_locked({swap, 0, 0});
    }
    ++frames_;
    const double t = now();
    if (!since_) since_ = t;
    if (t - since_ >= 1.0) {
      say_("the display: %u frames to the app in %.2f s (%u presents asked, %u released, %u dropped, %u waits "
          "for release, %zu held)",
          frames_, t - since_, presented_, released_, dropped_, waited_, held_.size());
      reset_counts_locked(t);
    }
  }

  void sync_gate_locked() {
    gate_.set_state(DisplayGate::classify(link_ >= 0, retired_, showing_, hidden_by_app_));
  }

  pid_t start_relay(int& fd) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
      say_("the display: no socket pair (%s)", strerror(errno));
      return -1;
    }
    const std::string command = "exec " + relay_ + " " + std::to_string(sv[1]);
    const pid_t pid = fork();
    if (pid == 0) {
      fcntl(sv[1], F_SETFD, 0);
      for (int fd = 3; fd < 1024; ++fd)
        if (fd != sv[1]) close(fd);
      execl("/system/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    close(sv[1]);
    if (pid < 0) {
      close(sv[0]);
      say_("the display: no relay (%s)", strerror(errno));
      return -1;
    }
    fd = sv[0];
    return pid;
  }

  bool wait_relay(pid_t pid) {
    int status = 0;
    pid_t ended;
    do ended = waitpid(pid, &status, 0);
    while (ended < 0 && errno == EINTR);
    // The relay ends with 0 (this end closed) or 3 (the app went); anything else is a relay
    // that cannot run, or run-as refusing the package.
    if (ended < 0) {
      say_("the display: waiting for the relay failed (%s)", strerror(errno));
      return false;
    }
    if (!WIFEXITED(status) || (WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 3)) {
      say_("the display: the relay cannot run (%s: status %#x); frames go the panel link's way", relay_.c_str(),
          status);
      return false;
    }
    return true;
  }

  // One transport per connection. A disconnect retires held images on either path.
  void link_loop(pid_t parent) {
    pthread_setname_np(pthread_self(), "display-link");
    for (;;) {
      auto link = display_socket::connect_parent(parent, IDROID_DISPLAY_LINK_NAME);
      if (link.retry) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
      }
      int socket_fd = link.fd;
      pid_t pid = 0;
      if (socket_fd < 0) {
        pid = start_relay(socket_fd);
        if (pid < 0) return;
      } else {
        say_("the display: direct app link");
      }
      {
        std::lock_guard<std::mutex> hold(lock_);
        link_ = socket_fd;
        sync_gate_locked();
      }
      for (;;) {
        DisplayPacket p;
        iovec iov = {&p, sizeof p};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
        msghdr msg = {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        ssize_t n;
        do n = recvmsg(socket_fd, &msg, MSG_CMSG_CLOEXEC);
        while (n < 0 && errno == EINTR);
        int fence = -1;
        size_t descriptors = 0;
        for (cmsghdr* c = n > 0 ? CMSG_FIRSTHDR(&msg) : nullptr; c; c = CMSG_NXTHDR(&msg, c)) {
          if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
          const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
          descriptors += count;
          for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof fd);
            if (fence < 0) fence = fd;
            else close(fd);
          }
        }
        const bool received = n == static_cast<ssize_t>(sizeof p) && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
        const bool released = received && p.magic == kDisplayReleased;
        const bool with_fence = released && p.b == kDisplayReleaseFence;
        if (!received || (released && p.b && !with_fence) || descriptors != static_cast<size_t>(with_fence)) {
          if (fence >= 0) close(fence);
          if (n > 0) say_("the display: incomplete release packet");
          break;
        }
        std::lock_guard<std::mutex> hold(lock_);
        if (released) {
          auto it = held_.find(p.a);
          if (it != held_.end()) {
            AImage_deleteAsync(it->second, fence);
            fence = -1;
            held_.erase(it);
            image_released_.notify_one();
            ++released_;
          }
        } else if (p.magic == kDisplaySlack) {
          budget_seq_ = p.a;
          ready_age_ = p.d;
          budget_ = static_cast<uint64_t>(p.c) << 32 | p.b;
        } else if (p.magic == kDisplayOnGlass) {
          const uint64_t budget = p.a == budget_seq_ ? budget_ : 0;
          const uint64_t ready_age = p.a == budget_seq_ ? ready_age_ : 0;
          ready_age_ = 0;
          budget_ = 0;
          // The frame's swap, with the time where it is the swap's (swap_images.hpp).
          bool timed = false;
          uint64_t sent = 0;
          if (const uint32_t swap = frame_swaps_.on_glass(p.a, &timed, &sent)) {
            const uint64_t glass = timed ? (static_cast<uint64_t>(p.c) << 32 | p.b) : 0;
            const uint64_t age = sent && glass > sent && glass - sent <= UINT32_MAX ? glass - sent : 0;
            const uint64_t transit = ready_age && ready_age < age ? age - ready_age : 0;
            if (timed) shown_locked({swap, glass, p.d, budget, (age << 32) | transit});
            else shown_locked({swap, 0, 0});
          }
        } else if (p.magic == kDisplayShowing) {
          // Older APKs can acknowledge a buffer while SurfaceFlinger still uses it.
          const bool compatible = p.c == kDisplayVersion;
          const bool showing = compatible && p.a != 0;
          if (showing != showing_) say_("the display: the app %s", showing ? "shows it" : "has no surface");
          // Losing the layer does not release submitted images. The app can still acknowledge them.
          release_fences_ = compatible && p.b != 0;
          tells_glass_times_ = compatible && (p.d & kDisplayTellsGlassTimes) != 0;
          paces_frames_ = compatible && (p.d & kDisplayPacesFrames) != 0;
          // 重新取得显示层后从首帧开始计时，同一层的重复通知保留当前统计。
          if (showing && !showing_) reset_counts_locked(0);
          showing_ = showing;
          hidden_by_app_ = DisplayGate::is_hidden_showing(compatible, showing, p.d, kDisplayShowingHidden);
          sync_gate_locked();
        } else if (p.magic == kDisplayRefresh) {
          int64_t period_ns = 0;
          if (display_parse_refresh_packet(&p, &period_ns) &&
              display_period_ns_.exchange(period_ns, std::memory_order_relaxed) != period_ns) {
            say_("the display: live refresh %.1f Hz (%lld ns)", 1e9 / static_cast<double>(period_ns),
                 static_cast<long long>(period_ns));
          }
        }
        if (fence >= 0) close(fence);
      }
      // Wake any producer send before taking its lock and closing the link.
      shutdown(socket_fd, SHUT_RDWR);
      std::vector<AHardwareBuffer*> drop;
      bool retired;
      {
        std::lock_guard<std::mutex> hold(lock_);
        if (showing_) say_("the display: the app is gone");
        link_ = -1;
        showing_ = false;
        hidden_by_app_ = false;
        release_fences_ = false;
        display_period_ns_.store(0, std::memory_order_relaxed);
        budget_ = ready_age_ = 0;
        tells_glass_times_ = false;
        paces_frames_ = false;
        frame_swaps_.clear();  // of this app's frames, which no one tells of now
        sent_.clear();
        drop = take_fallback_buffers_locked(nullptr);
        // Keep unresolved images acquired while this producer still owns the queue.
        retired = retired_ = !held_.empty();
        sync_gate_locked();
        image_released_.notify_one();
      }
      release_buffers(drop);
      close(socket_fd);
      if (pid > 0 && !wait_relay(pid)) return;
      if (retired && !replace_reader()) {
        say_("the display: cannot replace the retired queue; frames go the panel link's way");
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }

  void (*say_)(const char* fmt, ...);
  uint32_t width_ = 0, height_ = 0;
  std::string relay_;
  bool panvk_ = false;
  ANativeWindow* window_ = nullptr;  // initial window, for graphics device creation only
  DisplayGate gate_;
  std::atomic<int64_t> display_period_ns_{0};  // live physical panel period from kDisplayRefresh (0: unset)

  std::mutex lock_;  // all below
  AImageReader* reader_ = nullptr;
  AImageReader* next_reader_ = nullptr;
  std::condition_variable image_released_;
  int link_ = -1;
  bool showing_ = false;
  bool hidden_by_app_ = false;  // compatible app explicitly sent kDisplayShowing(0)
  bool release_fences_ = false;
  unsigned feedback_ = 0;
  uint32_t ready_age_ = 0;
  uint32_t budget_seq_ = 0;
  uint64_t budget_ = 0;
  bool tells_glass_times_ = false;  // the app says when a frame is on the glass ('IDPT')
  bool paces_frames_ = false;       // the app keeps a frame to the time sent ahead of it ('IDTM')
  bool retired_ = false;
  bool hidden_ = false;  // the app's layer is hidden (hide), until the next present
  std::set<uint64_t> sent_;          // the buffers this link's app knows
  std::map<std::pair<AImageReader*, AHardwareBuffer*>, uint64_t> fallback_ids_;
  uint64_t next_fallback_id_ = 1;
  std::map<uint32_t, AImage*> held_;  // the frames the app has, by sequence
  uint32_t seq_ = 0;
  // The presents whose frames have yet to come, the frames the app has yet to tell of, and the
  // swaps shown that no one has been told of.
  static constexpr size_t kShownKept = 64;
  SwapImages presents_;
  FrameSwaps frame_swaps_;  // the frames the app is to tell of, and their swaps
  std::deque<Shown> shown_;
  std::condition_variable shown_changed_;
  double since_ = 0;
  uint32_t frames_ = 0, presented_ = 0, released_ = 0, dropped_ = 0, waited_ = 0, failures_ = 0;
};
