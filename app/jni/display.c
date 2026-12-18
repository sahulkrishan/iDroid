// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // cpu_set_t / sched_setaffinity below
#endif

// The app's end of the display link (kernel/display_link.h): the panel's pictures arrive as
// AHardwareBuffers the GPU drew into, and each becomes the buffer of a layer over the panel's
// view, which SurfaceFlinger composes or scans out as it is. Nothing
// is copied: not into this process, not into a bitmap.
//
// Java (DisplayLink) says what the layer lies on and where; a thread here serves the link.
#include <android/choreographer.h>
#include <android/looper.h>
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <jni.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../kernel/display_link.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroid", __VA_ARGS__)

enum { kBuffers = 16 };
struct Buffer {
  uint64_t id;
  AHardwareBuffer* buffer;
  uint32_t width, height;
};

// The layer, held by the surface it lies on and by each transaction whose end is yet to come
// (ASurfaceControl_acquire is Android 12's; this runs from 10).
struct Layer {
  ASurfaceControl* control;
  int holds;  // guarded by g_lock
  // What a transaction last told SurfaceFlinger of the layer and of the cursor's, apart from
  // their buffers (told_any: whether one has; both guarded by g_lock).
  int told_any;
  struct Look {
    int has_buffer, visible, placed;
    float alpha;
    ARect source, dest;
    int32_t transform;
    struct CursorLook {
      int shown;
      float alpha;
      ARect source, dest;
    } cursor;
  } told;
};

static void layer_drop(struct Layer* layer) {  // g_lock held
  if (--layer->holds) return;
  ASurfaceControl_release(layer->control);
  free(layer);
}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
// Changing the connection takes g_lock and then g_client_lock. The per-buffer callback only
// takes g_client_lock, since the compositor can also call it during a transaction.
static pthread_mutex_t g_client_lock = PTHREAD_MUTEX_INITIALIZER;
// Guarded by g_lock.
static ANativeWindow* g_window;      // the host window of g_parent (null when g_parent is a SurfaceView's)
static ASurfaceControl* g_parent;    // what the layer lies on
static int g_parent_owned;           // g_parent is ours (a window host layer), not the view's
static struct Layer* g_layer;
static int g_left, g_top, g_width, g_height;  // the panel's rectangle on the surface
static int32_t g_transform = ANATIVEWINDOW_TRANSFORM_IDENTITY;
static int g_shown = 1;                       // the panel is on
static int g_has_surface;                     // Android currently gave us a Surface (even if layer setup failed)
static float g_alpha = 0;                     // how much the layer shows (Java's boot animation is under it)
static int64_t g_frames;                      // frames the host has sent, all told
static int g_client = -1;                     // the host's connection
static uint32_t g_generation;                 // of g_client
static int g_on_screen;                       // a frame of this client's is the layer's buffer
static int g_layer_shown;                     // the layer's buffer has completed its first transaction
                                              // (since the host last hid it)
static int g_hidden;                          // the host hid the layer until its next frame
static uint32_t g_on_screen_seq;
static uint32_t g_frame_width, g_frame_height;  // of the frame on the screen
static int g_size_changed;                     // the frames' size is not the one last told
static struct Buffer g_buffers[kBuffers];
static int g_started;
static float g_rate;      // the pictures a second the layer gets at most (0: not said)
static float g_rate_set;  // what the layer was last told
static ASurfaceControl* g_cursor_control;
static AHardwareBuffer* g_cursor_buffer;
static uint32_t g_cursor_img_w, g_cursor_img_h;
static int32_t g_cursor_x, g_cursor_y, g_cursor_w, g_cursor_h;
static uint32_t g_cursor_panel_w, g_cursor_panel_h;
static int g_cursor_visible;

// The layer's frame rate goes with the next transaction where it changed (g_lock held).
// Prefer Android 12's ASurfaceTransaction_setFrameRateWithChangeStrategy so the panel holds
// iOS's rate (e.g. 120 Hz) even when the picture stands still; fall back to Android 11's call.
// The app's DisplayLink, told when the pictures' size changes (the panel lays out by it, and
// under hardware rendering its frames never reach the view's bitmap to say it themselves).
static JavaVM* g_vm;
static jclass g_display_link;
static jmethodID g_on_frame_size;
static jmethodID g_on_layer_shown;

static int32_t transform_for_quarter_turns(int q) {
  switch (q & 3) {
    case 1:
      return ANATIVEWINDOW_TRANSFORM_ROTATE_270;
    case 2:
      return ANATIVEWINDOW_TRANSFORM_ROTATE_180;
    case 3:
      return ANATIVEWINDOW_TRANSFORM_ROTATE_90;
    default:
      return ANATIVEWINDOW_TRANSFORM_IDENTITY;
  }
}

// Android ADPF (API 33+ / 35+): resolved dynamically so this library still loads on Android 10+.
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
static APerformanceHintManager* (*g_hint_mgr)(void);
static APerformanceHintSession* (*g_hint_create)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
static int (*g_hint_update_target)(APerformanceHintSession*, int64_t);
static int (*g_hint_report_work)(APerformanceHintSession*, int64_t);
static APerformanceHintSession* g_hint_session;
static int64_t g_hint_target_ns = 8333333LL;  // 120 Hz default until iOS reports its rate (g_lock)
static int64_t g_hint_applied_ns;             // the target the session was told (listener thread)
static _Atomic float g_display_rate;          // live presented display refresh rate in Hz (0: unset)

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void hint_init_for_tid(int32_t tid) {
  static int looked;
  if (!looked) {
    looked = 1;
    g_hint_mgr = (APerformanceHintManager* (*)(void))dlsym(RTLD_DEFAULT, "APerformanceHint_getManager");
    g_hint_create = (APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_createSession");
    g_hint_update_target = (int (*)(APerformanceHintSession*, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_updateTargetWorkDuration");
    g_hint_report_work = (int (*)(APerformanceHintSession*, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_reportActualWorkDuration");
  }
  if (!g_hint_mgr || !g_hint_create || g_hint_session) return;
  APerformanceHintManager* mgr = g_hint_mgr();
  if (!mgr) return;
  int64_t target = g_rate > 10.0f ? (int64_t)(1000000000.0 / g_rate) : g_hint_target_ns;
  g_hint_target_ns = target;
  int64_t initial = display_clamp_period_ns(
      target, display_refresh_period_ns(atomic_load_explicit(&g_display_rate, memory_order_relaxed)));
  g_hint_session = g_hint_create(mgr, &tid, 1, initial);
  if (g_hint_session) {
    g_hint_applied_ns = initial;
    LOGI("display link: ADPF hint session active (target %lld ns)", (long long)initial);
  } else {
    // A rate of -1: the power HAL has no hint sessions, for this process or any other.
    int64_t (*rate)(APerformanceHintManager*) = (int64_t (*)(APerformanceHintManager*))
        dlsym(RTLD_DEFAULT, "APerformanceHint_getPreferredUpdateRateNanos");
    LOGI("display link: ADPF hint session refused (preferred rate %lld ns)", rate ? (long long)rate(mgr) : 0LL);
  }
}

// This revision uses the Android 13+ work-duration session API and omits the
// Android 16 workload-increase hint (APerformanceHint_notifyWorkloadIncrease).
// The layer's frame rate goes with the next transaction where it changed (g_lock held).
// Prefer Android 12's ASurfaceTransaction_setFrameRateWithChangeStrategy so the panel holds
// iOS's rate (e.g. 120 Hz) even when the picture stands still; fall back to Android 11's call.
static void set_rate(ASurfaceTransaction* t) {
  static void (*set_strategy)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t);
  static void (*set_compat)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t);
  static int looked;
  if (!looked) {
    looked = 1;
    set_strategy = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRateWithChangeStrategy");
    set_compat = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRate");
  }
  if (!g_layer || g_rate == g_rate_set) return;
  if (set_strategy) {
    set_strategy(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */,
                 1 /* ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS */);
    g_rate_set = g_rate;
  } else if (set_compat) {
    set_compat(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    g_rate_set = g_rate;
  }
}

// Returns an errno value on failure. Sending a fence must not block SurfaceFlinger's callback.
static int send_released(int fd, uint32_t seq, int fence) {
  struct DisplayPacket p = {kDisplayReleased, seq, fence >= 0 ? kDisplayReleaseFence : 0, 0, 0};
  struct iovec iov = {&p, sizeof p};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {0};
  if (fence >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fence, sizeof fence);
  }
  ssize_t sent;
  do sent = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent < 0) return errno;
  return sent == (ssize_t)sizeof p ? 0 : EIO;
}

typedef void (*SetBufferWithRelease)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int,
                                     void*, ASurfaceTransaction_OnBufferRelease);

static SetBufferWithRelease buffer_release_api(void) {  // g_lock held
  static SetBufferWithRelease set;
  static int looked;
  if (!looked) {
    looked = 1;
    set = (SetBufferWithRelease)dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease");
  }
  return set;
}

static void send_showing(void) {  // g_lock held
  if (g_client < 0) return;
  const uint32_t flags = ((!g_layer && !g_has_surface) ? kDisplayShowingHidden : 0u) | kDisplayTellsGlassTimes |
                         kDisplayPacesFrames;
  struct DisplayPacket p = {kDisplayShowing, g_layer != NULL, buffer_release_api() != NULL, kDisplayVersion, flags};
  ssize_t sent;
  do sent = send(g_client, &p, sizeof p, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent != (ssize_t)sizeof p) shutdown(g_client, SHUT_RDWR);
}

static struct DisplayRefreshState g_display_state;  // active display refresh selection state (g_client_lock)
static int64_t g_display_sent_ns;                   // last kDisplayRefresh period sent on g_client (g_client_lock)
static int64_t g_frame_times[kDisplayFlowFrames];   // recent frame arrival timestamps (g_client_lock)
static int g_frame_idx;                             // next slot in g_frame_times (g_client_lock)

static int frames_flowing_locked(int64_t now_ns) {  // g_client_lock held
  const int64_t newest = g_frame_times[(g_frame_idx + kDisplayFlowFrames - 1) % kDisplayFlowFrames];
  const int64_t oldest = g_frame_times[g_frame_idx];
  return display_frames_flowing(oldest, newest, now_ns);
}

static void send_display_refresh_locked(void) {  // g_client_lock held
  const int64_t period_ns = display_refresh_period_ns(atomic_load_explicit(&g_display_rate, memory_order_relaxed));
  if (g_client < 0 || period_ns <= 0 || period_ns == g_display_sent_ns) return;
  struct DisplayPacket p = display_make_refresh_packet(period_ns);
  ssize_t sent;
  do sent = send(g_client, &p, sizeof p, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent == (ssize_t)sizeof p) {
    g_display_sent_ns = period_ns;
  } else if (!(sent < 0 && errno == EAGAIN)) {
    shutdown(g_client, SHUT_RDWR);
  }
}

static void send_display_refresh(void) {
  pthread_mutex_lock(&g_client_lock);
  send_display_refresh_locked();
  pthread_mutex_unlock(&g_client_lock);
}

struct FrameRelease {
  uint32_t generation, seq;
  int forward_fence;
  int fence;
};

// The generation check also covers a worker completing after the socket has been replaced.
static int acknowledge(const struct FrameRelease* frame, int fence) {
  int error = 0;
  pthread_mutex_lock(&g_client_lock);
  if (frame->generation == g_generation && g_client >= 0) {
    error = send_released(g_client, frame->seq, fence);
    if (error && error != EAGAIN && !(fence >= 0 && error == ETOOMANYREFS))
      shutdown(g_client, SHUT_RDWR);
  }
  pthread_mutex_unlock(&g_client_lock);
  return error;
}

// A successful or terminal ACK has nothing left for a worker to do.
static int release_now(const struct FrameRelease* frame) {
  const int fence = frame->fence;
  if (fence >= 0 && !frame->forward_fence) return 0;
  const int error = acknowledge(frame, fence);
  return error != EAGAIN && !(fence >= 0 && error == ETOOMANYREFS);
}

// The host can only have the image reader's in-flight frames waiting for release.
// Callbacks enqueue without waiting for a fence. A single worker polls the whole
// set, so an earlier unsignalled fence cannot delay a later ready buffer.
enum { kDeferredReleases = 32 };
static struct {
  int used;
  struct FrameRelease frame;
} g_deferred[kDeferredReleases];  // guarded by g_client_lock
static int g_release_wake = -1;   // published when the worker starts; lives with the link

static void clear_deferred(int slot) {  // g_client_lock held
  if (g_deferred[slot].frame.fence >= 0) close(g_deferred[slot].frame.fence);
  g_deferred[slot].used = 0;
}

static void* release_worker(void* unused) {
  (void)unused;
  const short failed = POLLERR | POLLHUP | POLLNVAL;
  int peer = -1;
  uint32_t generation = 0;
  for (;;) {
    struct pollfd fds[2 + kDeferredReleases] = {{g_release_wake, POLLIN, 0}, {-1, POLLRDHUP, 0}};
    int slots[kDeferredReleases];
    int count = 0;
    pthread_mutex_lock(&g_client_lock);
    if (peer >= 0 && (g_client < 0 || generation != g_generation)) {
      close(peer);
      peer = -1;
    }
    for (int i = 0; i < kDeferredReleases; ++i) {
      if (!g_deferred[i].used) continue;
      struct FrameRelease* frame = &g_deferred[i].frame;
      if (g_client < 0 || frame->generation != g_generation) {
        clear_deferred(i);
        continue;
      }
      slots[count] = i;
      fds[2 + count++] = (struct pollfd){frame->fence, POLLIN, 0};
      if (frame->fence < 0) fds[1].events |= POLLOUT;
    }
    if (count && peer < 0) {
      generation = g_generation;
      peer = fcntl(g_client, F_DUPFD_CLOEXEC, 0);
      if (peer < 0) {
        shutdown(g_client, SHUT_RDWR);
        for (int i = 0; i < count; ++i) clear_deferred(slots[i]);
        count = 0;
      }
    }
    fds[1].fd = peer;
    pthread_mutex_unlock(&g_client_lock);

    int ready;
    do ready = poll(fds, (nfds_t)(2 + count), -1);
    while (ready < 0 && errno == EINTR);
    if (fds[0].revents & POLLIN) {
      eventfd_t value;
      eventfd_read(g_release_wake, &value);
    }
    pthread_mutex_lock(&g_client_lock);
    if (peer >= 0 && (ready < 0 || (fds[1].revents & (failed | POLLRDHUP)))) {
      if (generation == g_generation && g_client >= 0) shutdown(g_client, SHUT_RDWR);
      for (int i = 0; i < count; ++i) clear_deferred(slots[i]);
      close(peer);
      peer = -1;
    } else if (generation == g_generation && g_client >= 0) {
      for (int i = 0; i < count; ++i) {
        const int slot = slots[i];
        struct FrameRelease* frame = &g_deferred[slot].frame;
        const short events = fds[2 + i].revents;
        if (events & failed) {
          shutdown(g_client, SHUT_RDWR);
          clear_deferred(slot);
        } else if ((events & POLLIN) || (frame->fence < 0 && (fds[1].revents & POLLOUT))) {
          if (frame->fence >= 0) {
            close(frame->fence);
            frame->fence = -1;
          }
          int error = send_released(g_client, frame->seq, -1);
          if (error == EAGAIN) continue;
          if (error) shutdown(g_client, SHUT_RDWR);
          clear_deferred(slot);
        }
      }
    }
    pthread_mutex_unlock(&g_client_lock);
  }
}

// Takes ownership of the fence even when the socket has already gone away.
static void defer_release(const struct FrameRelease* frame) {
  pthread_mutex_lock(&g_client_lock);
  if (frame->generation == g_generation && g_client >= 0) {
    if (g_release_wake < 0) {
      g_release_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
      if (g_release_wake >= 0) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, release_worker, NULL) == 0) {
          pthread_detach(worker);
        } else {
          close(g_release_wake);
          g_release_wake = -1;
        }
      }
    }
    for (int i = 0; g_release_wake >= 0 && i < kDeferredReleases; ++i) {
      if (g_deferred[i].used) continue;
      g_deferred[i].frame = *frame;
      g_deferred[i].used = 1;
      int result;
      do result = eventfd_write(g_release_wake, 1);
      while (result < 0 && errno == EINTR);
      if (result < 0 && errno != EAGAIN) shutdown(g_client, SHUT_RDWR);
      pthread_mutex_unlock(&g_client_lock);
      return;
    }
    shutdown(g_client, SHUT_RDWR);
  }
  pthread_mutex_unlock(&g_client_lock);
  if (frame->fence >= 0) close(frame->fence);
}

static void on_buffer_release(void* context, int fence) {
  struct FrameRelease* frame = context;
  if (!frame) {
    if (fence >= 0) close(fence);
    return;
  }
  frame->fence = fence;
  if (release_now(frame)) {
    if (fence >= 0) close(fence);
  } else {
    defer_release(frame);
  }
  free(frame);
}

// A skipped frame or a legacy transaction already has its fence.
static void release_frame(uint32_t generation, uint32_t seq, int fence, int forward) {
  const struct FrameRelease request = {.generation = generation, .seq = seq,
                                       .forward_fence = forward, .fence = fence};
  if (release_now(&request)) {
    if (fence >= 0) close(fence);
    return;
  }
  defer_release(&request);
}

// The app's end of a link notification: invokes a static void DisplayLink method from a
// thread of its own (this one may not be the main one).
static void tell_java(jmethodID method) {
  JNIEnv* env = NULL;
  if (!g_vm || !g_display_link || !method) return;
  if ((*g_vm)->GetEnv(g_vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) {
    if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK) return;
    (*env)->CallStaticVoidMethod(env, g_display_link, method);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*g_vm)->DetachCurrentThread(g_vm);
    return;
  }
  (*env)->CallStaticVoidMethod(env, g_display_link, method);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// A timeline belongs to the Choreographer callback only. Copy its scalar
// values on the view looper. At most one callback is outstanding, and no
// new callbacks are posted while the guest is idle.
struct Slot {
  int64_t expected, deadline;
  AVsyncId id;
};
struct Timing {
  int64_t expected, deadline, submitted, period;
  int acquire;  // owned only if submitted != 0 and acquire >= 0
};
enum { kSlots = 16 };
static struct {
  AChoreographer* clock;
  void (*post)(AChoreographer*, AChoreographer_vsyncCallback, void*);
  size_t (*length)(const AChoreographerFrameCallbackData*);
  int64_t (*expected)(const AChoreographerFrameCallbackData*, size_t);
  int64_t (*deadline)(const AChoreographerFrameCallbackData*, size_t);
  AVsyncId (*id)(const AChoreographerFrameCallbackData*, size_t);
  void (*set)(ASurfaceTransaction*, AVsyncId);
  int pending;
  size_t count;
  struct Slot slots[kSlots];
} g_timeline;  // g_lock

static void timeline_init(void) {
  // The APK still runs on API 29. Timelines require API 33.
  g_timeline.post = dlsym(RTLD_DEFAULT, "AChoreographer_postVsyncCallback");
  g_timeline.length = dlsym(RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelinesLength");
  g_timeline.expected = dlsym(RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos");
  g_timeline.deadline = dlsym(RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos");
  g_timeline.id = dlsym(RTLD_DEFAULT, "AChoreographerFrameCallbackData_getFrameTimelineVsyncId");
  g_timeline.set = dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameTimeline");
  if (g_timeline.post && g_timeline.length && g_timeline.expected && g_timeline.deadline &&
      g_timeline.id && g_timeline.set && ALooper_forThread())
    g_timeline.clock = AChoreographer_getInstance();
}

static void timeline_update(const AChoreographerFrameCallbackData* data, void* context) {
  pthread_mutex_lock(&g_lock);
  g_timeline.pending = 0;
  g_timeline.count = 0;
  if ((uint32_t)(uintptr_t)context == g_generation && g_layer) {
    size_t n = g_timeline.length(data);
    if (n > kSlots) n = kSlots;
    for (size_t i = 0; i < n; ++i) {
      g_timeline.slots[i] = (struct Slot){g_timeline.expected(data, i), g_timeline.deadline(data, i),
                                          g_timeline.id(data, i)};
    }
    g_timeline.count = n;
  }
  pthread_mutex_unlock(&g_lock);
}

// The guest's target describes a refresh a quarter-period past not_before.
// Match that refresh only. A late submit must not be pushed out one more
// refresh just because the next deadline looks easier to meet.
static struct Timing timeline_target(ASurfaceTransaction* t, int64_t not_before) {
  if (!g_timeline.clock || !not_before) return (struct Timing){0};
  if (!g_timeline.pending) {
    g_timeline.pending = 1;
    g_timeline.post(g_timeline.clock, timeline_update, (void*)(uintptr_t)g_generation);
  }
  if (g_timeline.count < 2) return (struct Timing){0};
  const int64_t now = mono_ns();
  for (size_t i = 0; i < g_timeline.count; ++i) {
    const struct Slot s = g_timeline.slots[i];
    int64_t period = i ? s.expected - g_timeline.slots[i - 1].expected
                       : g_timeline.slots[1].expected - s.expected;
    if (period < kDisplayRefreshPeriodMinNs || period > kDisplayRefreshPeriodMaxNs ||
        s.expected < not_before || s.expected - not_before > 3 * period / 4 ||
        s.deadline <= 0 || s.deadline >= s.expected || s.expected < now || s.id < 0) continue;
    if (now < s.deadline) g_timeline.set(t, s.id);
    return (struct Timing){s.expected, s.deadline, 0, period, -1};
  }
  return (struct Timing){0};
}

// When a frame is on the glass, for a host that asks (kDisplayGlassTime): the guest's display
// tells iOS of each swap by it, and iOS keeps its beat by those times (kernel/iokit.cpp, the
// display's frame info). A transaction's end comes with the time SurfaceFlinger took (latched)
// its frame and a fence that signals as the panel shows it; the fence's time is the refresh's
// own. The end comes before that refresh, and other frames' callbacks stand behind this one,
// so a thread of its own waits for each fence.
struct Glass {
  struct Timing timing;
  uint32_t generation, seq;
  int64_t latch_ns;
  int fence;  // the present fence, owned; -1 where the screen gives none
};
enum { kGlassWaiting = 16 };
static pthread_mutex_t g_glass_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_glass_changed = PTHREAD_COND_INITIALIZER;
static struct Glass g_glass[kGlassWaiting];  // a ring: g_glass_count from g_glass_first
static int g_glass_first, g_glass_count, g_glass_started;

// When the fence signalled, CLOCK_MONOTONIC nanoseconds: 0 where it has not or does not say.
static int64_t fence_time(int fd) {
  struct sync_fence_info fences[8];
  struct sync_file_info info;
  memset(&info, 0, sizeof info);
  if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) != 0 || info.status != 1) return 0;  // how many, first
  if (!info.num_fences || info.num_fences > sizeof fences / sizeof fences[0]) return 0;
  memset(fences, 0, sizeof fences);
  info.sync_fence_info = (uint64_t)(uintptr_t)fences;
  if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) != 0) return 0;
  int64_t t = 0;
  for (uint32_t i = 0; i < info.num_fences; ++i)
    if ((int64_t)fences[i].timestamp_ns > t) t = (int64_t)fences[i].timestamp_ns;
  return t;
}

static void* glass_main(void* arg) {
  (void)arg;
  pthread_setname_np(pthread_self(), "display-glass");
  for (;;) {
    pthread_mutex_lock(&g_glass_lock);
    while (!g_glass_count) pthread_cond_wait(&g_glass_changed, &g_glass_lock);
    struct Glass frame = g_glass[g_glass_first];
    g_glass_first = (g_glass_first + 1) % kGlassWaiting;
    --g_glass_count;
    pthread_mutex_unlock(&g_glass_lock);
    int64_t glass_ns = 0;
    if (frame.fence >= 0) {
      struct pollfd p = {frame.fence, POLLIN, 0};
      int ready;
      do ready = poll(&p, 1, 100);
      while (ready < 0 && errno == EINTR);
      if (ready > 0 && (p.revents & POLLIN)) glass_ns = fence_time(frame.fence);
      close(frame.fence);
    }
    int64_t ready = frame.timing.submitted;
    if (frame.timing.submitted && frame.timing.acquire >= 0) {
      const int64_t signal = fence_time(frame.timing.acquire);
      close(frame.timing.acquire);
      if (!signal) ready = 0;
      else if (signal > ready) ready = signal;
    }
    // With no time of the panel's, the frame was shown all the same: the host says so with none.
    int64_t lead_ns = glass_ns > frame.latch_ns ? glass_ns - frame.latch_ns : 0;
    if (lead_ns > 100000000LL) lead_ns = 0;
    struct DisplayPacket packet = {kDisplayOnGlass, frame.seq, (uint32_t)glass_ns, (uint32_t)(glass_ns >> 32),
                                   (uint32_t)lead_ns};
    pthread_mutex_lock(&g_client_lock);
    if (frame.generation == g_generation && g_client >= 0) {
      ssize_t sent;
      if (ready && glass_ns > ready && glass_ns - ready <= UINT32_MAX) {
        int64_t due = frame.timing.deadline;
        if (frame.latch_ns < due) due = frame.latch_ns;
        int64_t slack = frame.timing.period ? due - ready : 0;
        if (glass_ns > frame.timing.expected + frame.timing.period / 2 && slack > 0) slack = 0;
        if (slack >= INT32_MIN && slack <= INT32_MAX) {
          struct DisplayPacket budget = {kDisplaySlack, frame.seq, (uint32_t)slack,
                                         (uint32_t)frame.timing.period, (uint32_t)(glass_ns - ready)};
          // Optional and paired by sequence. Losing it cannot lose the swap's timestamp.
          send(g_client, &budget, sizeof budget, MSG_NOSIGNAL | MSG_DONTWAIT);
        }
      }
      do sent = send(g_client, &packet, sizeof packet, MSG_NOSIGNAL | MSG_DONTWAIT);
      while (sent < 0 && errno == EINTR);
      // A full socket loses this frame's time, no more: the next frame's tells the host again.
      if (sent != (ssize_t)sizeof packet && !(sent < 0 && errno == EAGAIN)) shutdown(g_client, SHUT_RDWR);
    }
    pthread_mutex_unlock(&g_client_lock);
  }
  return NULL;
}

// Takes the fence. A frame more than the thread can hold loses its time (the oldest waiting).
static void glass_wait(uint32_t generation, uint32_t seq, int64_t latch_ns, int fence, struct Timing timing) {
  pthread_mutex_lock(&g_glass_lock);
  if (!g_glass_started) {
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    g_glass_started = pthread_create(&t, &attr, glass_main, NULL) == 0;
    pthread_attr_destroy(&attr);
  }
  if (!g_glass_started) {
    if (timing.submitted && timing.acquire >= 0) close(timing.acquire);
    pthread_mutex_unlock(&g_glass_lock);
    if (fence >= 0) close(fence);
    return;
  }
  if (g_glass_count == kGlassWaiting) {
    struct Timing old = g_glass[g_glass_first].timing;
    if (old.submitted && old.acquire >= 0) close(old.acquire);
    if (g_glass[g_glass_first].fence >= 0) close(g_glass[g_glass_first].fence);
    g_glass_first = (g_glass_first + 1) % kGlassWaiting;
    --g_glass_count;
  }
  g_glass[(g_glass_first + g_glass_count++) % kGlassWaiting] = (struct Glass){timing, generation, seq, latch_ns, fence};
  pthread_cond_signal(&g_glass_changed);
  pthread_mutex_unlock(&g_glass_lock);
}

// A transaction's end: the frame it replaced is off the screen once its release fence
// signals. The context is the frame replaced, and the frame itself where the host asks when it
// is on the glass.
struct Shown {
  uint32_t generation;
  uint32_t replaced_seq;
  int replaced;
  uint32_t seq;
  struct Timing timing;
  int timed;            // the host asks when frame `seq` is on the glass
  struct Layer* layer;  // held
};

static void on_complete(void* context, ASurfaceTransactionStats* stats) {
  struct Shown* shown = context;
  if (shown->replaced) {
    int fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, shown->layer->control);
    release_frame(shown->generation, shown->replaced_seq, fence, 0);
  }
  if (shown->timed) {
    // A frame SurfaceFlinger never took (a later one replaced it first) has no latch time,
    // and was never on the glass.
    const int64_t latch_ns = ASurfaceTransactionStats_getLatchTime(stats);
    const int fence = ASurfaceTransactionStats_getPresentFenceFd(stats);
    if (latch_ns > 0) glass_wait(shown->generation, shown->seq, latch_ns, fence, shown->timing);
    else {
      if (fence >= 0) close(fence);
      if (shown->timing.submitted && shown->timing.acquire >= 0) close(shown->timing.acquire);
    }
  }
  int notify_shown = 0;
  pthread_mutex_lock(&g_lock);
  if (shown->layer == g_layer && shown->generation == g_generation && g_on_screen && !g_hidden && !g_layer_shown) {
    g_layer_shown = 1;
    notify_shown = 1;
  }
  layer_drop(shown->layer);
  pthread_mutex_unlock(&g_lock);
  free(shown);
  if (notify_shown) tell_java(g_on_layer_shown);
}

// Two frames in one refresh followed by an empty refresh look like a stop. During a
// drag at matched high rates allow one refresh for a commit, through the flick at
// the same rate. Other flicks get half a refresh. Keep the compositor's default
// queue policy: a faster guest (144 on a 120 Hz screen) would fill a FIFO.
static pthread_mutex_t g_pace = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_committed = PTHREAD_COND_INITIALIZER;
static int64_t g_pace_end, g_wait_ns, g_commit_deadline;
static int g_drag, g_matched;
static uintptr_t g_ticket, g_pending;  // late commits must not unblock a newer transaction
static void (*g_on_commit)(ASurfaceTransaction*, void*, ASurfaceTransaction_OnCommit);

static void pace(int64_t period_ns, int64_t duration_ns, int drag) {
  pthread_mutex_lock(&g_pace);
  const int64_t now = mono_ns();
  // A flick at the same rate continues the live drag, including its pending commit.
  const int lift = !drag && g_drag && now < g_pace_end && period_ns == g_wait_ns;
  const int matched = (drag && period_ns) || lift;
  const int64_t wait_ns = matched ? period_ns : period_ns / 2;
  // Each MOVE extends the drag. Keep the previous frame's ticket and the listener's
  // original deadline across those renewals. A stop or a new pace cancels the wait.
  if (!wait_ns || matched != g_matched || wait_ns != g_wait_ns || now >= g_pace_end) {
    g_pending = 0;
    pthread_cond_signal(&g_committed);
  }
  g_drag = drag && period_ns;
  g_matched = matched;
  g_wait_ns = wait_ns;
  g_pace_end = wait_ns ? now + duration_ns : 0;
  pthread_mutex_unlock(&g_pace);
}

static void on_commit(void* context, ASurfaceTransactionStats* stats) {
  (void)stats;
  pthread_mutex_lock(&g_pace);
  if (g_pending == (uintptr_t)context) {
    g_pending = 0;
    pthread_cond_signal(&g_committed);
  }
  pthread_mutex_unlock(&g_pace);
}

// Leave buffer handles and acquire fences to recvmsg. Never discard the last frame.
static int next_is_frame(int fd) {
  struct DisplayPacket next;
  return recv(fd, &next, sizeof next, MSG_PEEK | MSG_DONTWAIT) == sizeof next &&
         next.magic == kDisplayFrame;
}

// Listener only. Neither the UI nor the release callbacks need to wait for a commit.
static int superseded(int fd) {
  pthread_mutex_lock(&g_pace);
  if (!g_pace_end) {
    pthread_mutex_unlock(&g_pace);
    return 0;
  }
  const int64_t now = mono_ns();
  // At matching rates a frame that arrives during the wait is the next tick,
  // not backlog. Coalesce only frames already queued before the wait.
  const int matched = g_matched;
  const int queued = matched && next_is_frame(fd);
  if (g_pending && now < g_pace_end) {
    // Charge time spent drawing the next frame against the wait. A slow page transition
    // must not start a fresh refresh-long timeout after the previous frame's deadline.
    int64_t limit = g_commit_deadline < g_pace_end ? g_commit_deadline : g_pace_end;
    if (now >= limit) g_pending = 0;
    struct timespec until = {limit / 1000000000, limit % 1000000000};
    while (g_pending) {
      if (pthread_cond_timedwait_monotonic_np(&g_committed, &g_pace, &until) != 0) {
        g_pending = 0;  // one timeout per transaction, even when draining a burst
        break;
      }
    }
  }
  if (mono_ns() >= g_pace_end) g_pace_end = 0;
  int pacing = g_pace_end != 0;
  pthread_mutex_unlock(&g_pace);
  return pacing && (matched ? queued : next_is_frame(fd));
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// Where the hardware cursor's layer lies and whether it shows (g_lock held): `c` cleared, then
// filled.
static void cursor_look(struct CursorLook* c) {
  memset(c, 0, sizeof *c);
  const int can_show = g_layer && g_shown && g_on_screen && g_alpha > 0 &&
                       g_cursor_visible && g_width > 0 && g_height > 0 &&
                       g_cursor_panel_w > 0 && g_cursor_panel_h > 0 &&
                       g_cursor_w > 0 && g_cursor_h > 0 &&
                       g_cursor_img_w > 0 && g_cursor_img_h > 0;
  if (!can_show) return;
  const double sx = (double)g_width / g_cursor_panel_w;
  const double sy = (double)g_height / g_cursor_panel_h;
  const double dl = g_left + (double)g_cursor_x * sx;
  const double dt = g_top + (double)g_cursor_y * sy;
  const double dr = g_left + (double)(g_cursor_x + g_cursor_w) * sx;
  const double db = g_top + (double)(g_cursor_y + g_cursor_h) * sy;
  const double pl = g_left < 0 ? 0.0 : (double)g_left;
  const double pt = g_top < 0 ? 0.0 : (double)g_top;
  const double pr = (double)(g_left + g_width);
  const double pb = (double)(g_top + g_height);
  const double cl = dl < pl ? pl : dl;
  const double ct = dt < pt ? pt : dt;
  const double cr = dr > pr ? pr : dr;
  const double cb = db > pb ? pb : db;
  const double dw = dr - dl;
  const double dh = db - dt;
  if (cr <= cl || cb <= ct || dw <= 0.0 || dh <= 0.0) return;
  const int32_t iw = (int32_t)g_cursor_img_w;
  const int32_t ih = (int32_t)g_cursor_img_h;
  const int32_t sl = clamp_i32((int32_t)(((cl - dl) / dw) * iw + 0.5), 0, iw);
  const int32_t st = clamp_i32((int32_t)(((ct - dt) / dh) * ih + 0.5), 0, ih);
  const int32_t sr = clamp_i32((int32_t)(((cr - dl) / dw) * iw + 0.5), 0, iw);
  const int32_t sb = clamp_i32((int32_t)(((cb - dt) / dh) * ih + 0.5), 0, ih);
  const int32_t dst_l = (int32_t)(cl + 0.5);
  const int32_t dst_t = (int32_t)(ct + 0.5);
  const int32_t dst_r = (int32_t)(cr + 0.5);
  const int32_t dst_b = (int32_t)(cb + 0.5);
  if (sr <= sl || sb <= st || dst_r <= dst_l || dst_b <= dst_t) return;
  c->shown = 1;
  c->alpha = g_alpha;
  c->source = (ARect){sl, st, sr, sb};
  c->dest = (ARect){dst_l, dst_t, dst_r, dst_b};
}

// Positions and shows or hides the hardware cursor layer (g_lock held).
static void set_cursor_state(ASurfaceTransaction* t) {
  if (!g_cursor_control) return;
  struct CursorLook c;
  cursor_look(&c);
  if (g_layer) g_layer->told.cursor = c;
  if (!c.shown) {
    ASurfaceTransaction_setVisibility(t, g_cursor_control, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    return;
  }
  ASurfaceTransaction_setGeometry(t, g_cursor_control, &c.source, &c.dest, ANATIVEWINDOW_TRANSFORM_IDENTITY);
  ASurfaceTransaction_setZOrder(t, g_cursor_control, 2);
  ASurfaceTransaction_setVisibility(t, g_cursor_control, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
  ASurfaceTransaction_setBufferAlpha(t, g_cursor_control, c.alpha);
}

// Called on a new layer or a new image (g_lock held). Until there is a cursor
// image, leave the cursor out of the panel's per-frame transactions entirely.
static void attach_cursor_image(void) {
  if (!g_layer || !g_parent || !g_cursor_buffer) return;
  if (!g_cursor_control) g_cursor_control = ASurfaceControl_create(g_parent, "iDroid cursor");
  if (!g_cursor_control) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  ASurfaceTransaction_setBuffer(t, g_cursor_control, g_cursor_buffer, -1);
  ASurfaceTransaction_setBufferTransparency(t, g_cursor_control,
                                            ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
  set_cursor_state(t);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

// The layer's place and look and the cursor's as they should be now (g_lock held, g_layer
// there): `look` cleared, then filled, so two of them compare as bytes.
static void look_now(struct Look* look) {
  memset(look, 0, sizeof *look);
  look->has_buffer = g_on_screen;
  look->visible = g_shown && g_on_screen && !g_hidden && g_alpha > 0;
  if (look->visible) look->alpha = g_alpha;
  if (g_on_screen && g_width > 0 && g_height > 0) {
    look->placed = 1;
    look->source = (ARect){0, 0, (int32_t)g_frame_width, (int32_t)g_frame_height};
    look->dest = (ARect){g_left, g_top, g_left + g_width, g_top + g_height};
    look->transform = g_transform;
  }
  if (g_cursor_control) cursor_look(&look->cursor);
}

// Tells SurfaceFlinger the layer's place and look and the cursor's, all of them (g_lock held,
// g_layer there), and keeps what it told.
static void set_look(ASurfaceTransaction* t) {
  struct Look look;
  look_now(&look);
  if (look.has_buffer) {
    ASurfaceTransaction_setBufferTransparency(t, g_layer->control, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setBufferDataSpace(t, g_layer->control, ADATASPACE_SRGB);
  }
  if (look.placed) ASurfaceTransaction_setGeometry(t, g_layer->control, &look.source, &look.dest, look.transform);
  ASurfaceTransaction_setVisibility(t, g_layer->control,
                                    look.visible ? ASURFACE_TRANSACTION_VISIBILITY_SHOW
                                                 : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  if (look.visible) ASurfaceTransaction_setBufferAlpha(t, g_layer->control, look.alpha);
  ASurfaceTransaction_setZOrder(t, g_layer->control, 1);
  set_cursor_state(t);
  g_layer->told = look;
  g_layer->told_any = 1;
}

// Places the layer and shows or hides it (g_lock held). With a buffer, a frame of it, which
// the screen is not to show before its refresh at `not_before_ns` (0: as soon as it can).
static void apply(AHardwareBuffer* buffer, uint32_t width, uint32_t height, int fence, uint32_t seq,
                  uint32_t flags, int64_t not_before_ns) {
  if (!g_layer) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  if (buffer) {
    // A frame that comes with its time is kept to it by SurfaceFlinger itself, which takes the
    // transaction at the first refresh past its desired present time: one ready early waits
    // there for its refresh, and does not replace the frame before it unseen. The others are
    // paced here, by the commit of the frame before.
    if (not_before_ns) ASurfaceTransaction_setDesiredPresentTime(t, not_before_ns);
    pthread_mutex_lock(&g_pace);
    const int64_t now = g_pace_end && !not_before_ns ? mono_ns() : 0;
    uintptr_t ticket = now && now < g_pace_end ? ++g_ticket : 0;
    if (ticket) g_commit_deadline = now + g_wait_ns;
    g_pending = ticket;
    pthread_mutex_unlock(&g_pace);
    if (ticket) g_on_commit(t, (void*)ticket, on_commit);
    SetBufferWithRelease set = buffer_release_api();
    const int timed = (flags & kDisplayGlassTime) != 0;
    struct Timing timing = {0};
    if (timed && (flags & kDisplayTimeline)) timing = timeline_target(t, not_before_ns);
    if (timed && (timing.period || (flags & kDisplayMeasure))) {
      // Keep our own descriptor: setBuffer takes the original. Read its
      // signal time on the present worker without blocking the listener.
      timing.acquire = fence >= 0 ? fcntl(fence, F_DUPFD_CLOEXEC, 0) : -1;
      if (fence < 0 || timing.acquire >= 0) timing.submitted = mono_ns();
    }
    if (set) {
      struct FrameRelease* frame = malloc(sizeof *frame);
      *frame = (struct FrameRelease){.generation = g_generation, .seq = seq,
                                     .forward_fence = (flags & kDisplayReleaseFences) != 0};
      set(t, g_layer->control, buffer, fence, frame, on_buffer_release);
      // The first frame, or the first since the host hid the layer; and any the host asks the
      // time of.
      if (!g_on_screen || g_hidden || timed) {
        struct Shown* shown = calloc(1, sizeof *shown);
        if (shown) {
          shown->generation = g_generation;
          shown->seq = seq;
          shown->timing = timing;
          shown->timed = timed;
          shown->layer = g_layer;
          ++g_layer->holds;
          ASurfaceTransaction_setOnComplete(t, shown, on_complete);
        } else if (timing.submitted && timing.acquire >= 0) close(timing.acquire);
      }
    } else {
      ASurfaceTransaction_setBuffer(t, g_layer->control, buffer, fence);
      struct Shown* shown = calloc(1, sizeof *shown);
      shown->generation = g_generation;
      shown->timing = timing;
      shown->replaced = g_on_screen;
      shown->replaced_seq = g_on_screen_seq;
      shown->seq = seq;
      shown->timed = timed;
      shown->layer = g_layer;
      ++g_layer->holds;
      ASurfaceTransaction_setOnComplete(t, shown, on_complete);
    }
    g_on_screen = 1;
    g_hidden = 0;
    g_on_screen_seq = seq;
    if (width != g_frame_width || height != g_frame_height) g_size_changed = 1;
    g_frame_width = width, g_frame_height = height;
  }
  // The layer's place and look go with the transaction only where they are not what
  // SurfaceFlinger was last told, so a frame's transaction is as a rule its buffer and nothing
  // else, of the one layer. That is the kind SurfaceFlinger may take while the frame's GPU work
  // is still going ("latch unsignaled": a simple buffer update of a single layer, the first
  // transaction of its commit), leaving the display to wait for the fence; a frame then has
  // until the display's own deadline rather than the compositor's wake-up some milliseconds
  // before it. A transaction that also names the cursor's layer, the order or the visibility
  // is never taken so, and its frame waits a refresh whenever the GPU is not done by then.
  struct Look look;
  look_now(&look);
  if (!g_layer->told_any || memcmp(&look, &g_layer->told, sizeof look) != 0) set_look(t);
  set_rate(t);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

static void forget_buffers(void) {
  for (int i = 0; i < kBuffers; ++i) {
    if (g_buffers[i].buffer) AHardwareBuffer_release(g_buffers[i].buffer);
    g_buffers[i].buffer = NULL;
  }
}

static void serve(int fd) {
  pthread_mutex_lock(&g_lock);
  pthread_mutex_lock(&g_client_lock);
  g_client = fd;
  ++g_generation;
  g_timeline.count = 0;
  g_display_sent_ns = 0;
  memset(g_frame_times, 0, sizeof g_frame_times);
  g_frame_idx = 0;
  pthread_mutex_unlock(&g_client_lock);
  g_on_screen = 0;
  g_layer_shown = 0;
  g_hidden = 0;
  send_showing();
  send_display_refresh();
  pthread_mutex_unlock(&g_lock);
  LOGI("display link: the host is here");
  // The time sent ahead of a frame ('IDTM'), and the sequence of the frame it is of.
  uint32_t timed_seq = 0;
  int64_t timed_ns = 0;
  for (;;) {
    struct DisplayPacket p;
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = {&p, sizeof p};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    int fence = -1;
    size_t descriptors = 0;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      int count = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
      descriptors += count;
      for (int i = 0; i < count; ++i) {
        int got;
        memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof got);
        if (fence < 0) fence = got; else close(got);
      }
    }
    if (n != (ssize_t)sizeof p || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
      if (fence >= 0) close(fence);
      break;
    }
    uint64_t id = (uint64_t)p.b << 32 | p.a;
    if (p.magic == kDisplayBuffer) {
      if (fence >= 0) close(fence);
      AHardwareBuffer* buffer = NULL;
      if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buffer) != 0 || !buffer) break;
      pthread_mutex_lock(&g_lock);
      int slot = -1;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) slot = i;
      for (int i = 0; slot < 0 && i < kBuffers; ++i)
        if (!g_buffers[i].buffer) slot = i;
      if (slot < 0) slot = (int)(id % kBuffers);
      if (g_buffers[slot].buffer && g_buffers[slot].id == id) {
        // The same buffer again (the host forgets what this end knows while the panel has no
        // surface): the handle held stays. Both carry the buffer's id, which SurfaceFlinger
        // caches the layer's buffers by; releasing the held one would uncache the id while the
        // new handle is sent as cached, and each frame in it would be lost ("invalid buffer id").
        AHardwareBuffer_release(buffer);
        g_buffers[slot].width = p.c, g_buffers[slot].height = p.d;
      } else {
        if (g_buffers[slot].buffer) AHardwareBuffer_release(g_buffers[slot].buffer);
        g_buffers[slot] = (struct Buffer){id, buffer, p.c, p.d};
      }
      pthread_mutex_unlock(&g_lock);
    } else if (p.magic == kDisplayFrameTime) {
      if (fence >= 0) close(fence);
      timed_seq = p.a;
      timed_ns = (int64_t)((uint64_t)p.c << 32 | p.b);
    } else if (p.magic == kDisplayFrame) {
      if (descriptors != ((p.d & kDisplayAcquireFence) != 0)) {
        if (fence >= 0) close(fence);
        break;
      }
      if (id == 0) {
        // The host hides the layer: the panel link's pictures under it show. Its frame stays,
        // released when the next one replaces it. The panel draws the link's pictures again
        // (DisplayLink.onScreen), and is told when the next frame is on the glass, as for the first.
        if (fence >= 0) close(fence);
        pthread_mutex_lock(&g_lock);
        g_hidden = 1;
        g_layer_shown = 0;
        apply(NULL, 0, 0, -1, 0, 0, 0);
        pthread_mutex_unlock(&g_lock);
        continue;
      }
      // Its time, where one came ahead of it that the screen can still keep it to: one long
      // past or far off is no refresh's.
      int64_t t0 = mono_ns();
      int64_t not_before_ns = id && timed_ns && timed_seq == p.c ? timed_ns : 0;
      if (not_before_ns < t0 - 1000000000LL || not_before_ns > t0 + 250000000LL) not_before_ns = 0;
      timed_ns = 0;
      int skip = not_before_ns ? 0 : superseded(fd);
      t0 = mono_ns();
      pthread_mutex_lock(&g_lock);
      struct Buffer* b = NULL;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) b = &g_buffers[i];
      int resized = 0;
      const int had_frame = b && g_layer;
      if (had_frame) ++g_frames;
      if (had_frame && !skip) {
        apply(b->buffer, b->width, b->height, fence, p.c, p.d, not_before_ns);
        resized = g_size_changed;
        g_size_changed = 0;
        pthread_mutex_unlock(&g_lock);
      } else {
        uint32_t generation = g_generation;
        pthread_mutex_unlock(&g_lock);
        release_frame(generation, p.c, fence, (p.d & kDisplayReleaseFences) != 0);
      }
      // ADPF, every call of it made here on the listener: it created the session, it retargets
      // the panel's rate, and it reports the work this frame took (the copy's apply, or the
      // release handed off). Android 13's updateTargetWorkDuration clears the same sample
      // vectors that reportActualWorkDuration appends to (native/android/performance_hint.cpp),
      // so a setter calling in from the panel's thread would race this one.
      int64_t want;
      pthread_mutex_lock(&g_lock);
      want = display_clamp_period_ns(
          g_hint_target_ns,
          display_refresh_period_ns(atomic_load_explicit(&g_display_rate, memory_order_relaxed)));
      pthread_mutex_unlock(&g_lock);
      // Record active frame flow and retry any EAGAIN-deferred kDisplayRefresh once the socket drains.
      pthread_mutex_lock(&g_client_lock);
      if (had_frame) {
        g_frame_times[g_frame_idx] = t0;
        g_frame_idx = (g_frame_idx + 1) % kDisplayFlowFrames;
      }
      send_display_refresh_locked();
      pthread_mutex_unlock(&g_client_lock);
      if (g_hint_session && want != g_hint_applied_ns && g_hint_update_target &&
          g_hint_update_target(g_hint_session, want) == 0)
        g_hint_applied_ns = want;
      if (g_hint_session && g_hint_report_work) {
        int64_t dt = mono_ns() - t0;
        if (dt > 0) g_hint_report_work(g_hint_session, dt);
      }
      if (resized) tell_java(g_on_frame_size);
    } else {
      if (fence >= 0) close(fence);
      break;
    }
  }
  pthread_mutex_lock(&g_lock);
  pthread_mutex_lock(&g_client_lock);
  g_client = -1;
  ++g_generation;
  g_display_sent_ns = 0;
  memset(g_frame_times, 0, sizeof g_frame_times);
  g_frame_idx = 0;
  // Wake the release worker if it holds a duplicate of this socket.
  shutdown(fd, SHUT_RDWR);
  pthread_mutex_unlock(&g_client_lock);
  pace(0, 0, 0);
  if (g_layer && g_on_screen) {
    SetBufferWithRelease set = buffer_release_api();
    if (set) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      set(t, g_layer->control, NULL, -1, NULL, on_buffer_release);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  g_on_screen = 0;
  g_layer_shown = 0;
  g_hidden = 0;
  // The size stays: it is the guest's panel, which a new host draws the same, and a panel laid
  // out while no frame is coming (the app coming back to the front) reads it. The next frame is
  // news either way.
  g_size_changed = 1;
  forget_buffers();
  apply(NULL, 0, 0, -1, 0, 0, 0);  // the layer hides: what is under it shows
  pthread_mutex_unlock(&g_lock);
  close(fd);
  LOGI("display link: the host is gone");
}

// Pins the calling thread to the performance clusters (every cpufreq policy faster than
// the slowest by 10%), when there are at least four of those CPUs; a homogeneous host is
// left alone. The mask is intersected with the thread's inherited affinity.
static void pin_to_perf_cores(void) {
  struct { long khz; cpu_set_t mask; } pols[16];
  int npol = 0;
  long min_khz = 0, max_khz = 0;
  DIR* d = opendir("/sys/devices/system/cpu/cpufreq");
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d)) != NULL && npol < 16) {
    if (strncmp(e->d_name, "policy", 6) != 0) continue;
    char path[256], buf[256];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_max_freq", e->d_name);
    FILE* f = fopen(path, "r");
    if (!f) continue;
    long khz = 0;
    if (fscanf(f, "%ld", &khz) != 1) khz = 0;
    fclose(f);
    if (khz <= 0) continue;
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/related_cpus", e->d_name);
    f = fopen(path, "r");
    if (!f) continue;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    pols[npol].khz = khz;
    CPU_ZERO(&pols[npol].mask);
    const char* p = buf;
    while (*p) {
      while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
      if (!*p) break;
      char* end = NULL;
      long a = strtol(p, &end, 10);
      if (end == p) break;
      p = end;
      long b = (*p == '-') ? strtol(p + 1, &end, 10) : a;
      if (end > p) p = end;
      for (long c = a; c <= b && c >= 0 && c < CPU_SETSIZE; ++c) CPU_SET((int)c, &pols[npol].mask);
    }
    if (CPU_COUNT(&pols[npol].mask) == 0) continue;
    if (min_khz == 0 || khz < min_khz) min_khz = khz;
    if (khz > max_khz) max_khz = khz;
    ++npol;
  }
  closedir(d);
  if (npol < 2 || max_khz <= min_khz + min_khz / 10) return;
  cpu_set_t want;
  CPU_ZERO(&want);
  for (int i = 0; i < npol; ++i)
    if (pols[i].khz > min_khz + min_khz / 20) CPU_OR(&want, &want, &pols[i].mask);
  if (CPU_COUNT(&want) < 4) return;
  cpu_set_t cur, eff;
  if (sched_getaffinity(0, sizeof cur, &cur) != 0) return;
  CPU_AND(&eff, &want, &cur);
  if (CPU_COUNT(&eff) > 0) sched_setaffinity(0, sizeof eff, &eff);
}

static void* listen_main(void* arg) {
  (void)arg;
  setpriority(PRIO_PROCESS, 0, -8);
  pin_to_perf_cores();
  pthread_mutex_lock(&g_lock);
  hint_init_for_tid((int32_t)syscall(SYS_gettid));
  pthread_mutex_unlock(&g_lock);
  struct sockaddr_un sa = {0};
  sa.sun_family = AF_UNIX;
  const size_t n = strlen(IDROID_DISPLAY_LINK_NAME);
  memcpy(sa.sun_path + 1, IDROID_DISPLAY_LINK_NAME, n);
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0 || bind(ls, (struct sockaddr*)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0 ||
      listen(ls, 1) != 0) {
    LOGI("display link: cannot listen: %s", strerror(errno));
    if (ls >= 0) close(ls);
    return NULL;
  }
  for (;;) {
    int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    serve(fd);
  }
  close(ls);
  return NULL;
}

// The surface the layer lies on (null: none), from the panel's view.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setSurface(JNIEnv* env, jclass cls, jobject surface,
                                                                   jobject parent) {
  if (g_vm == NULL) (*env)->GetJavaVM(env, &g_vm);
  if (g_display_link == NULL) g_display_link = (jclass)(*env)->NewGlobalRef(env, cls);
  if (g_on_frame_size == NULL) {
    g_on_frame_size = (*env)->GetStaticMethodID(env, cls, "onFrameSize", "()V");
    if (g_on_frame_size == NULL) (*env)->ExceptionClear(env);  // no such method: the panel stays as it is
  }
  if (g_on_layer_shown == NULL) {
    g_on_layer_shown = (*env)->GetStaticMethodID(env, cls, "onLayerShown", "()V");
    if (g_on_layer_shown == NULL) (*env)->ExceptionClear(env);
  }
  pthread_mutex_lock(&g_lock);
  // The parent the layer lies on: the view's own control (Android 14's bridge from
  // SurfaceView.getSurfaceControl()), else a host layer of ours on the window.
  ANativeWindow* new_window = NULL;
  ASurfaceControl* new_parent = NULL;
  int new_owned = 0;
  if (surface) {
    if (parent) {
      ASurfaceControl* (*from_java)(JNIEnv*, jobject) = dlsym(RTLD_DEFAULT, "ASurfaceControl_fromJava");
      if (from_java) new_parent = from_java(env, parent);
    }
    if (!new_parent) {
      new_window = ANativeWindow_fromSurface(env, surface);
      if (new_window) new_parent = ASurfaceControl_createFromWindow(new_window, "iDroid panel host");
      if (new_parent) new_owned = 1;
      else if (new_window) { ANativeWindow_release(new_window); new_window = NULL; }
    }
  }
  if (g_layer && new_parent) {
    // Move the live buffer-bearing layer onto the new output parent atomically so an
    // active or idle frame keeps its buffer ownership and fences across display switches.
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (new_owned) {
      ASurfaceTransaction_setVisibility(t, new_parent, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
      ASurfaceTransaction_setZOrder(t, new_parent, 1);
    }
    ASurfaceTransaction_reparent(t, g_layer->control, new_parent);
    if (g_cursor_control) ASurfaceTransaction_reparent(t, g_cursor_control, new_parent);
    if (g_parent && g_parent_owned) ASurfaceTransaction_reparent(t, g_parent, NULL);
    g_rate_set = 0;  // a new display surface may target a different refresh rate
    set_look(t);
    set_rate(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    if (g_parent) ASurfaceControl_release(g_parent);
    if (g_window) ANativeWindow_release(g_window);
    g_parent = new_parent;
    g_window = new_window;
    g_parent_owned = new_owned;
  } else {
    if (g_layer) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      SetBufferWithRelease set = buffer_release_api();
      if (set && g_on_screen) set(t, g_layer->control, NULL, -1, NULL, on_buffer_release);
      if (g_cursor_control) {
        ASurfaceTransaction_setVisibility(t, g_cursor_control, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
        ASurfaceTransaction_reparent(t, g_cursor_control, NULL);
        ASurfaceControl_release(g_cursor_control);
        g_cursor_control = NULL;
      }
      ASurfaceTransaction_reparent(t, g_layer->control, NULL);
      if (g_parent && g_parent_owned) ASurfaceTransaction_reparent(t, g_parent, NULL);
      if (!set && g_on_screen && g_client >= 0) {
        // Removing the layer is the transaction that releases its last buffer.
        struct Shown* shown = malloc(sizeof *shown);
        *shown = (struct Shown){.generation = g_generation, .replaced_seq = g_on_screen_seq, .replaced = 1,
                                .layer = g_layer};
        ++g_layer->holds;
        ASurfaceTransaction_setOnComplete(t, shown, on_complete);
      }
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
      layer_drop(g_layer);
      g_layer = NULL;
    } else if (g_parent && g_parent_owned) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      ASurfaceTransaction_reparent(t, g_parent, NULL);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
    if (g_parent) {
      ASurfaceControl_release(g_parent);
      g_parent = NULL;
    }
    if (g_window) {
      ANativeWindow_release(g_window);
      g_window = NULL;
    }
    g_parent_owned = 0;
    g_on_screen = 0;
    g_layer_shown = 0;
    g_hidden = 0;
    if (new_parent) {
      ASurfaceControl* control = ASurfaceControl_create(new_parent, "iDroid panel");
      if (control) {
        g_layer = calloc(1, sizeof *g_layer);
        g_layer->control = control;
        g_layer->holds = 1;
        g_parent = new_parent;
        g_window = new_window;
        g_parent_owned = new_owned;
        attach_cursor_image();
        if (new_owned) {
          ASurfaceTransaction* t = ASurfaceTransaction_create();
          ASurfaceTransaction_setVisibility(t, g_parent, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
          ASurfaceTransaction_setZOrder(t, g_parent, 1);
          ASurfaceTransaction_apply(t);
          ASurfaceTransaction_delete(t);
        }
      } else {
        ASurfaceControl_release(new_parent);
        if (new_window) ANativeWindow_release(new_window);
      }
    } else if (new_window) {
      ANativeWindow_release(new_window);
    }
    g_rate_set = 0;  // a new layer has no rate yet
  }
  g_timeline.count = 0;
  g_has_surface = (surface != NULL);
  pace(0, 0, 0);
  send_showing();
  if (!g_started) {
    timeline_init();
    g_on_commit = dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setOnCommit");
    g_started = 1;
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, listen_main, NULL);
    pthread_attr_destroy(&attr);
  }
  pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setPacing(JNIEnv* env, jclass cls, jlong period_ns,
                                                                   jlong duration_ns, jboolean drag) {
  (void)env;
  (void)cls;
  if (g_on_commit) pace(period_ns, duration_ns, drag);
}

// How many pictures a second the host sends at most.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setFrameRate(JNIEnv* env, jclass cls, jfloat hz) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_rate = hz;
  // Only recorded here: the listener applies a changed target before the next frame it
  // reports (g_hint_applied_ns), so the session's calls stay on that one thread.
  if (hz > 10.0f) g_hint_target_ns = (int64_t)(1000000000.0 / hz);
  if (g_layer && g_rate != g_rate_set) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    set_rate(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// The panel's rectangle on the surface, in its pixels, and whether the panel is on.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setPanel(JNIEnv* env, jclass cls, jint left, jint top,
                                                                   jint width, jint height, jint quarter_turns,
                                                                   jboolean on) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_left = left, g_top = top, g_width = width, g_height = height;
  g_transform = transform_for_quarter_turns(quarter_turns);
  g_shown = on;
  if (!on) pace(0, 0, 0);
  if (g_layer) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    set_look(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// How much the layer shows, from 0 (hidden) to 1: the panel fades in over the boot animation.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setAlpha(JNIEnv* env, jclass cls, jfloat alpha) {
  (void)env;
  (void)cls;
  if (alpha < 0) alpha = 0;
  if (alpha > 1) alpha = 1;
  pthread_mutex_lock(&g_lock);
  if (alpha != g_alpha) {
    g_alpha = alpha;
    if (g_layer) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      set_look(t);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

// How many frames the host has sent: the panel tells from them when iOS's screen moves.
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_DisplayLink_frameCount(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  int64_t n = g_frames;
  pthread_mutex_unlock(&g_lock);
  return n;
}

// The size of the picture the host's frames carry, as the last one said it, in one read: width
// in the high half, height in the low, and 0 where none has come. Under hardware rendering no
// frame reaches PanelView's bitmap, so this is what its layout reads the panel's shape from.
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_DisplayLink_frameSizeNative(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  jlong size = (jlong)g_frame_width << 32 | (jlong)g_frame_height;
  pthread_mutex_unlock(&g_lock);
  return size;
}

// Whether the layer's first transaction has completed on SurfaceFlinger.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_DisplayLink_onScreenNative(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  jboolean shown = g_layer_shown ? JNI_TRUE : JNI_FALSE;
  pthread_mutex_unlock(&g_lock);
  return shown;
}

JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setCursorImage(
    JNIEnv* env, jclass cls, jint width, jint height, jbyteArray rgba) {
  (void)cls;
  if (!rgba || width <= 0 || height <= 0 || width > 1024 || height > 1024) return;
  const jsize need = width * height * 4;
  if ((*env)->GetArrayLength(env, rgba) < need) return;
  jbyte* bytes = (*env)->GetByteArrayElements(env, rgba, NULL);
  if (!bytes) return;

  // Allocate a fresh buffer for each bitmap change so rapid cursor changes never overwrite
  // a buffer SurfaceFlinger has not yet finished presenting.
  AHardwareBuffer* buf = NULL;
  AHardwareBuffer_Desc desc = {
      .width = (uint32_t)width,
      .height = (uint32_t)height,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
  };
  int copied = 0;
  if (AHardwareBuffer_allocate(&desc, &buf) == 0 && buf) {
    AHardwareBuffer_Desc info = {0};
    AHardwareBuffer_describe(buf, &info);
    void* mapped = NULL;
    if (AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &mapped) == 0 &&
        mapped) {
      const size_t row_bytes = (size_t)width * 4;
      const size_t dst_stride = (size_t)info.stride * 4;
      const uint8_t* src = (const uint8_t*)bytes;
      uint8_t* dst = (uint8_t*)mapped;
      for (jint y = 0; y < height; ++y) {
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * row_bytes, row_bytes);
      }
      AHardwareBuffer_unlock(buf, NULL);
      copied = 1;
    }
    if (!copied) {
      AHardwareBuffer_release(buf);
      buf = NULL;
    }
  }
  (*env)->ReleaseByteArrayElements(env, rgba, bytes, JNI_ABORT);
  if (!copied) return;

  pthread_mutex_lock(&g_lock);
  if (g_cursor_buffer) AHardwareBuffer_release(g_cursor_buffer);
  g_cursor_buffer = buf;
  g_cursor_img_w = (uint32_t)width;
  g_cursor_img_h = (uint32_t)height;
  attach_cursor_image();
  pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setCursorPos(
    JNIEnv* env, jclass cls, jint x, jint y, jint w, jint h, jint panel_w, jint panel_h,
    jboolean visible) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_cursor_x = x;
  g_cursor_y = y;
  g_cursor_w = w;
  g_cursor_h = h;
  g_cursor_panel_w = panel_w > 0 ? (uint32_t)panel_w : 0;
  g_cursor_panel_h = panel_h > 0 ? (uint32_t)panel_h : 0;
  g_cursor_visible = visible ? 1 : 0;
  if (g_cursor_control) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    set_cursor_state(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// Whether a system listens at the panel link's socket (Kernel.panelAnswers): it takes the
// connection, or its queue is full (EAGAIN: a nonblocking connect to a Unix socket never
// waits for one). The socket is in the app's private directory; a peer that answers is
// checked to be this app's user all the same.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_DisplayLink_listeningNative(JNIEnv* env, jclass cls,
                                                                            jstring path) {
  (void)cls;
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  const char* chars = (*env)->GetStringUTFChars(env, path, NULL);
  if (!chars) return JNI_FALSE;
  const size_t n = strlen(chars);
  const int fits = n < sizeof addr.sun_path;
  if (fits) memcpy(addr.sun_path, chars, n + 1);
  (*env)->ReleaseStringUTFChars(env, path, chars);
  if (!fits) return JNI_FALSE;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return JNI_FALSE;
  jboolean answers = JNI_FALSE;
  if (connect(fd, (struct sockaddr*)&addr, sizeof addr) == 0) {
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == getuid()) answers = JNI_TRUE;
  } else if (errno == EAGAIN) {
    answers = JNI_TRUE;
  }
  close(fd);
  return answers;
}

// Live presented refresh rate of the physical Android display (bounded by its active mode),
// used to relax ADPF targets under thermal or power caps without reacting to idle LTPO dips.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setDisplayRefreshRate(
    JNIEnv* env, jclass cls, jint display_id, jfloat mode_hz, jfloat live_hz, jboolean capped) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_client_lock);
  int switched = 0;
  const float hz = display_update_refresh_state(&g_display_state, display_id, mode_hz, live_hz,
                                                capped ? 1 : 0, frames_flowing_locked(mono_ns()),
                                                &switched);
  if (switched) {
    memset(g_frame_times, 0, sizeof g_frame_times);
    g_frame_idx = 0;
  }
  if (display_refresh_period_ns(hz) > 0) {
    atomic_store_explicit(&g_display_rate, hz, memory_order_relaxed);
    send_display_refresh_locked();
  }
  pthread_mutex_unlock(&g_client_lock);
}
