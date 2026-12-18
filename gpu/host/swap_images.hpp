// SPDX-License-Identifier: GPL-3.0-or-later

// Whose image is whose: the swap whose present made each image the window queues.
//
// The display tells the guest when each swap's picture was on the glass and sends each frame's
// time ahead of it (display_out.hpp), so it has to know which present an image is of. Nothing
// names it: the device draws the window's picture for a present and queues the image, and the
// image carries only the time it was queued at, on the clock the presents are noted by. So the
// presents' order and those times tell, and an image they leave to more than one present is
// told of with no time.
//
// What is certain of an image:
//
// - Presents come one at a time, each waiting for its picture before the next is posted, and
//   their images come in their order, one for a present at most.
// - An image is of a present posted before it was queued.
// - An image is not of a present before one that was seen drawn (drawn) before it was queued.
//   The device draws the window's frames one after another, each to its end: the frame's draw
//   committed and scheduled, and then its image queued (reims-vgpu's
//   rt_platform/swapchain.rs, "Each frame, in rt's order"). It says a present's picture is
//   drawn from within that present's frame or after it (gpu/patches/reims-vgpu, "The window's
//   draw says which display image it read"). So when a present is seen drawn, the image of
//   every present before it has been queued, or never will be.
//
// The presents an image may be of are those these leave: the ones kept (below) that were
// posted before it was queued and are not before one seen drawn by then. Where that is one
// present, the image is its (`*sure`). Nothing less makes it so. Not how long before the image
// a present was seen drawn: a frame held up between its draw and its image is that present's
// all the same. And not that a present's picture was drawn: the window's own present may fail
// after that and its image never come, and the next image is then the next present's.
//
// Where it is more than one, nothing says which. The image is then told of as the earliest's,
// as one shown and no more: no time is given for its frame and none of the screen's is told
// of it. (A swap told of with no time is told of as every swap was before the screen's times
// were; a wrong time would be new.) That present is done with, since it made this image or
// makes none, a later one's having come. The others are kept, since the image may have been
// the earliest's. One of them may then have made this image and be kept all the same: it is
// one present more that later images may be of, which costs them their times and gives none
// a wrong one, until it is the earliest that an image may be of or a later present seen drawn
// rules it out.
//
// So a present is done with by an image that is its or may be, with none before it kept, or
// by a later present seen drawn before an image was queued. Each leaves every present kept
// whose image may come yet, and so the one present an image may be of is the one that made
// it.
//
// An image is left to more than one present where a present's wait gave up and its image
// comes, if it does, after the next present was posted; and where an image is queued after
// the next present was posted and before that one was seen drawn. **Measured** on a Pixel 9
// with an iPhone guest (2026-12-16, three boots of some 4650 images each): five images in six
// are queued after their present was seen drawn, by under 0.1 ms as a rule and by 2.9 ms at
// the most (7.9 ms in a boot of the day after), and the rest up to some 0.5 ms before; and in
// five boots none to two images a boot were queued after the next present was posted, by
// 2 us, 16 us and 0.5 ms where that was timed.
//
// No more than kKept presents are kept. One dropped may make its image yet, so it is counted,
// and an image that may be such a one's is given no swap, there being none to name.
//
// This goes by every image the window queues, shown or not: the display gives each one it
// takes (display_out.hpp).
//
// An image whose time cannot be one of the presents' clock says nothing of when it was
// queued, so the order alone tells: it is told of as the earliest present's kept, as one
// shown and no more, and that present alone is done with.
//
// Plain C++ with nothing of Android's, so its test builds it alone
// (tests/host/swapimagestest.cpp). Every time is CLOCK_MONOTONIC nanoseconds. Not locked: the
// display's lock is held around it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <map>

class SwapImages {
 public:
  // A present of swap `swap` is posted at `now_ns`. `not_before_ns`: the time the screen is not
  // to show its frame before (0: none).
  void posted(uint32_t swap, int64_t now_ns, uint64_t not_before_ns) {
    presents_.push_back({swap, now_ns, not_before_ns, 0});
    if (presents_.size() > kKept) {
      // It may make its image yet, so it is counted: until that many images have come, or one
      // that is not theirs (image).
      ++forgotten_;
      presents_.pop_front();
    }
  }

  // The present of `swap` makes no image: the device refused it.
  void refused(uint32_t swap) {
    for (auto it = presents_.begin(); it != presents_.end(); ++it)
      if (it->swap == swap) {
        presents_.erase(it);
        break;
      }
  }

  // The present of `swap` saw its picture drawn, at `now_ns`: the image of every present
  // before it has been queued by then, or never will be.
  void drawn(uint32_t swap, int64_t now_ns) {
    for (Present& present : presents_)
      if (present.swap == swap) present.drawn_ns = now_ns;
  }

  // The swap to tell of for the image queued at `queued_ns` and taken now, at `now_ns` (0:
  // none, the image being of no present kept). `*sure`: whether the image is that swap's
  // present's for certain. Where it is, `*not_before_ns` is the time the present gave for its
  // frame (0: none), and the screen's time of the frame is the swap's. Where it is not, the
  // swap is the earliest the image may be of: one to tell of as shown, with no time.
  uint32_t image(int64_t queued_ns, int64_t now_ns, uint64_t* not_before_ns, bool* sure) {
    *not_before_ns = 0;
    *sure = false;
    // Whether the image's time is one to go by: of the presents' clock, and not after now.
    const bool timed = presents_.empty() ||
                       (queued_ns >= presents_.front().posted_ns - 1000000000LL && queued_ns <= now_ns);
    size_t may = presents_.size();  // the first `may` presents may have made the image
    if (timed) {
      // Those posted before it was queued.
      may = 0;
      while (may < presents_.size() && presents_[may].posted_ns <= queued_ns) ++may;
      // Not those before the last one seen drawn by then, nor any kept no longer.
      for (size_t i = may; i-- > 0;)
        if (presents_[i].drawn_ns && presents_[i].drawn_ns <= queued_ns) {
          presents_.erase(presents_.begin(), presents_.begin() + static_cast<std::ptrdiff_t>(i));
          may -= i;
          forgotten_ = 0;
          break;
        }
    }
    if (forgotten_) {
      // It may be one's that is kept no longer, the earliest of all: there is no swap to name.
      --forgotten_;
      return 0;
    }
    if (may == 0) return 0;  // of no present noted
    const uint32_t swap = presents_.front().swap;
    const uint64_t time = presents_.front().not_before_ns;
    // The earliest is done with: it made this image, or makes none.
    presents_.pop_front();
    if (may == 1 && timed) {
      *sure = true;
      *not_before_ns = time;
    }
    return swap;
  }

  // How many presents wait for their images.
  size_t waiting() const { return presents_.size(); }

 private:
  struct Present {
    uint32_t swap;
    int64_t posted_ns;
    uint64_t not_before_ns;
    int64_t drawn_ns;  // when its picture was seen drawn (0: not, or not yet)
  };
  static constexpr size_t kKept = 16;
  std::deque<Present> presents_;  // those an image may be of yet, oldest first
  uint32_t forgotten_ = 0;        // those kept no longer that may have one to come, less the images since
};

// The frames sent to an app that says when each is on the glass, with their swaps: a swap is
// told of as its frame is, so the swaps are told of in the frames' order. One whose image is
// not its present's for certain waits its turn here like any other, and is then told of with
// no time. Told of at once it would go ahead of the swaps before it whose frames are not on
// the glass yet, and QuartzCore drops its record of a swap when a later one is told of
// (kernel/iokit.cpp): those swaps' times would then come for nothing.
class FrameSwaps {
 public:
  // Frame `seq`, of `swap`, goes to the app. `timed`: the time the app tells of the frame is
  // the swap's. Returns the swap of a frame the app is taken not to tell of any more (0:
  // none), which is told of with no time, as each has to be: one with kAwaited frames after
  // it (the app shows none: its window is away).
  uint32_t sent(uint32_t seq, uint32_t swap, bool timed, uint64_t sent_ns = 0) {
    frames_[seq] = {swap, timed, sent_ns};
    if (frames_.size() <= kAwaited) return 0;
    const uint32_t oldest = frames_.begin()->second.swap;
    frames_.erase(frames_.begin());
    return oldest;
  }

  // The app says frame `seq` is on the glass. Returns its swap (0: no frame of that number
  // is awaited); `*timed`: whether the time the app gives with it is the swap's. Frames reach
  // the glass in their order: one before this that was not told of never did, and is told of
  // no more.
  uint32_t on_glass(uint32_t seq, bool* timed, uint64_t* sent_ns = nullptr) {
    if (sent_ns) *sent_ns = 0;
    *timed = false;
    const auto it = frames_.find(seq);
    if (it == frames_.end()) return 0;
    const uint32_t swap = it->second.swap;
    *timed = it->second.timed;
    if (sent_ns && *timed) *sent_ns = it->second.sent_ns;
    frames_.erase(frames_.begin(), std::next(it));
    return swap;
  }

  // The app is gone: no one tells of its frames now.
  void clear() { frames_.clear(); }

  // How many frames the app is to tell of yet.
  size_t awaited() const { return frames_.size(); }

 private:
  struct Frame {
    uint32_t swap;
    bool timed;
    uint64_t sent_ns;
  };
  // The app says a frame is on the glass a refresh or two after it took it: some three frames
  // wait at 120 Hz.
  static constexpr size_t kAwaited = 8;
  std::map<uint32_t, Frame> frames_;  // by the frame's sequence
};
