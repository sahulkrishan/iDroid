// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of whose image is whose (gpu/host/swap_images.hpp): the swap each image the window
// queues is told of as, by the presents' order, the times they were posted and seen drawn, and
// the time the image was queued; and whether it is that swap's for certain. And of the order
// the swaps are told of in, as the app tells of their frames (FrameSwaps).
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>

#include "../../gpu/host/swap_images.hpp"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

// Times are microseconds after the start.
constexpr int64_t kUs = 1000;
constexpr int64_t kStart = 5000000 * kUs;

struct Told {
  uint32_t swap;
  bool sure;
  uint64_t time;
};

// What is told of the image queued at `queued` and taken 100 us later.
Told image(SwapImages& images, int64_t queued) {
  Told told = {0, true, 9};
  told.swap = images.image(kStart + queued * kUs, kStart + (queued + 100) * kUs, &told.time, &told.sure);
  return told;
}

// What is told of an image whose time is not of the presents' clock, taken at `taken`.
Told untimed(SwapImages& images, int64_t queued_ns, int64_t taken) {
  Told told = {0, true, 9};
  told.swap = images.image(queued_ns, kStart + taken * kUs, &told.time, &told.sure);
  return told;
}

// The image is `swap`'s for certain, with the time its present gave.
bool its(const Told& told, uint32_t swap) { return told.swap == swap && told.sure && told.time == 1000 + swap; }
// The image is told of as `swap`'s, as one shown and no more: no time.
bool shown(const Told& told, uint32_t swap) { return told.swap == swap && !told.sure && told.time == 0; }
// The image is told of as no swap's.
bool none(const Told& told) { return told.swap == 0 && !told.sure && told.time == 0; }

void posted(SwapImages& images, uint32_t swap, int64_t at) { images.posted(swap, kStart + at * kUs, 1000 + swap); }
void drawn(SwapImages& images, uint32_t swap, int64_t at) { images.drawn(swap, kStart + at * kUs); }

// A present whose wait gave up, 50 ms after it was posted: it is never told of as seen drawn.
void gave_up(SwapImages& images, uint32_t swap, int64_t at) { posted(images, swap, at); }

}  // namespace

int main() {
  // Presents in turn, each drawn before the next is posted: an image is its present's.
  {
    SwapImages images;
    check(none(image(images, 0)), "an image with no present noted is no swap's");
    posted(images, 1, 0);
    check(its(image(images, 700), 1), "an image is of the present posted before it, with its time");
    drawn(images, 1, 750);  // seen drawn after its image was taken: nothing to it
    posted(images, 2, 16000);
    drawn(images, 2, 16800);
    posted(images, 3, 33000);
    check(its(image(images, 16750), 2), "one taken after the next present was posted, and queued before, is the earlier one's");
    check(its(image(images, 33900), 3) && images.waiting() == 0, "and the next image the next present's");
    posted(images, 4, 50000);
    check(none(image(images, 49000)) && images.waiting() == 1, "an image queued before its present was noted is no swap's");
    check(its(image(images, 50800), 4), "and leaves the present its own image");
    posted(images, 5, 66000);
    images.refused(5);
    posted(images, 6, 82000);
    check(its(image(images, 82700), 6), "a refused present makes no image");
  }

  // The device says a picture is drawn and then queues the image, so with the next present
  // posted at once the image's time may fall after that present's. It may then be either's
  // (the later one's where the earlier present's image never came): it is told of as the
  // earlier one's with no time, and the image after it is the later one's for certain, no
  // present having been posted since. (The times of two such images on a Pixel 9.)
  {
    SwapImages images;
    posted(images, 1, 0);
    drawn(images, 1, 440);
    posted(images, 2, 449);
    const Told raced = image(images, 451);
    check(shown(raced, 1),
          "an image queued 2 us after the next present was posted is told of as the earlier one's, with no time");
    check(raced.time != 1001 && raced.time != 1002, "and with neither present's time");
    drawn(images, 2, 990);
    check(its(image(images, 1022), 2) && images.waiting() == 0, "the image after it is the later present's, with its time");
    posted(images, 3, 20000);
    drawn(images, 3, 22600);
    posted(images, 4, 22629);
    check(shown(image(images, 23166), 3), "as with one queued half a millisecond after the next present was posted");
    check(its(image(images, 24250), 4) && images.waiting() == 0,
          "the next image is the next present's, seen drawn yet or not: no other is posted");
    drawn(images, 4, 24300);
  }

  // An image held up between its present's draw and its queueing. How long that took gives it
  // to no other present: alone it is its present's, and with the next present posted by then
  // it is told of with no time, the next present keeping its own image and time. (The device
  // draws the next present only once this image is queued, so that one is seen drawn after.)
  {
    SwapImages images;
    posted(images, 1, 0);
    drawn(images, 1, 1000);
    check(its(image(images, 9000), 1), "an image queued 8 ms after its present was seen drawn, with no other posted, is its");
    posted(images, 2, 20000);
    drawn(images, 2, 21000);
    posted(images, 3, 22000);
    const Told late = image(images, 28000);
    check(shown(late, 2), "one queued 7 ms after, with the next present posted, is told of as its present's with no time");
    check(late.swap != 3 && late.time != 1003, "and not as the next present's, nor with that one's time");
    drawn(images, 3, 28400);
    check(its(image(images, 28500), 3) && images.waiting() == 0, "the image after it is the next present's, with its own time");
  }

  // An image that never comes. A present seen drawn before an image was queued rules out the
  // presents before it, whose images the device queued first if it queued them at all.
  {
    SwapImages images;
    posted(images, 1, 0);
    drawn(images, 1, 700);
    posted(images, 2, 16000);
    drawn(images, 2, 16650);
    check(its(image(images, 16700), 2) && images.waiting() == 0,
          "an image queued after a later present was seen drawn is that one's, not the earlier one's that never came");
    // Where the host has yet to see the later present drawn, the image may be the earlier
    // one's, late: it is told of with no time, and the image after it is told again.
    posted(images, 3, 32000);
    drawn(images, 3, 32700);
    posted(images, 4, 48000);
    check(shown(image(images, 48700), 3) && images.waiting() == 1,
          "queued before the later present was seen drawn, it is told of as the earlier one's with no time");
    drawn(images, 4, 48750);
    posted(images, 5, 64000);
    drawn(images, 5, 64650);
    check(its(image(images, 64700), 5) && images.waiting() == 0, "and the next image is its present's again");
    // The same with the next present posted at once, and its image queued soon after the
    // first was seen drawn: that the first one's picture was drawn does not make the image its.
    posted(images, 6, 80000);
    drawn(images, 6, 80700);
    posted(images, 7, 80800);
    const Told next = image(images, 81500);
    check(shown(next, 6) && next.time != 1006,
          "with the next present posted at once, it has no time, and not the earlier present's");
    drawn(images, 7, 81550);
    // That image was the later present's, which is kept all the same: the image after it may
    // be that present's, and has no time either, until a present seen drawn rules it out.
    posted(images, 8, 96000);
    check(shown(image(images, 96600), 7) && images.waiting() == 1,
          "a present kept whose image has come costs the next image its time, and gives it no wrong one");
    drawn(images, 8, 96650);
    posted(images, 9, 112000);
    drawn(images, 9, 112650);
    check(its(image(images, 112700), 9) && images.waiting() == 0,
          "and the one after, queued after its present was seen drawn, is told right");
  }

  // A present whose wait gave up, and whose image comes after the next present was posted: it
  // is told of with no time, and the next one is the later present's.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    posted(images, 2, 60000);
    check(shown(image(images, 60500), 1), "a late image after the next present was posted is told of with no time");
    drawn(images, 2, 61150);
    check(its(image(images, 61200), 2), "the image after it is the later present's, with its own time");
    check(images.waiting() == 0, "and nothing is left waiting");
  }

  // The same present, never drawn at all: the next present's image is told by that present
  // being seen drawn before it was queued, and with no time where the host saw that after.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    posted(images, 2, 60000);
    drawn(images, 2, 60650);
    check(its(image(images, 60700), 2) && images.waiting() == 0,
          "a present seen drawn before its image was queued is told, whatever gave up before it");
    gave_up(images, 3, 80000);
    posted(images, 4, 140000);
    check(shown(image(images, 140700), 3), "an image that may be the present's that gave up is told of with no time");
    drawn(images, 4, 140750);
    posted(images, 5, 156000);
    drawn(images, 5, 156650);
    check(its(image(images, 156700), 5) && images.waiting() == 0, "the present after it is told by its image again");
  }

  // A present that gave up but whose image comes before the next is posted is still its own.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    check(its(image(images, 55000), 1), "a late image with no present after it is its own present's");
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    check(its(image(images, 110000), 2), "as is one queued before the next present was posted");
    check(its(image(images, 120700), 3), "and the next present's image is then its own");
  }

  // Two presents that gave up in a row, the images of all three queued after the third was
  // posted: neither late image has the third's time, which keeps its own.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    check(shown(image(images, 120300), 1), "after two presents gave up, the first image is told of with no time");
    check(shown(image(images, 120600), 2) && images.waiting() == 1, "as is the second: it may be the second's that gave up");
    drawn(images, 3, 120850);
    check(its(image(images, 120900), 3), "the third image is the third present's, with its time");
    check(images.waiting() == 0, "and nothing is left waiting");
  }

  // The same two, of which only the second drew, late: two images, the later present's last.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    check(shown(image(images, 120300), 1), "with one of the two drawn late, its image is told of with no time");
    drawn(images, 3, 120850);
    check(its(image(images, 120900), 3) && images.waiting() == 0,
          "and the third present's own, queued after it was seen drawn, is its");
  }
  {
    SwapImages images;
    gave_up(images, 1, 0);
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    check(shown(image(images, 120300), 1), "the same, the third present seen drawn only after its image was queued");
    check(shown(image(images, 120900), 2) && images.waiting() == 1, "its image may be the other's late one: no time");
    drawn(images, 3, 120950);
    posted(images, 4, 136000);
    drawn(images, 4, 136650);
    check(its(image(images, 136700), 4) && images.waiting() == 0, "the present after them is told by its image again");
  }

  // The same two, neither ever drawn.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    drawn(images, 3, 120850);
    check(its(image(images, 120900), 3) && images.waiting() == 0, "with neither drawn, the third present's image is its");
  }

  // Presents that gave up with one between them that did not.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    posted(images, 2, 60000);
    check(shown(image(images, 60700), 1), "an image that may be the earlier present's late one is told of with no time");
    drawn(images, 2, 60750);
    gave_up(images, 3, 80000);
    posted(images, 4, 140000);
    check(shown(image(images, 140300), 2) && images.waiting() == 2,
          "one that may be any of three presents' is told of as the earliest's, with no time");
    drawn(images, 4, 140850);
    check(its(image(images, 140900), 4) && images.waiting() == 0, "and the image after it is the last present's");
  }

  // More presents giving up in a row than are kept: those kept no longer are counted, and no
  // late image has the last present's time.
  {
    SwapImages images;
    for (uint32_t swap = 1; swap <= 18; ++swap) gave_up(images, swap, swap * 60000);
    posted(images, 19, 19 * 60000);
    check(images.waiting() == 16, "no more presents are kept than sixteen");
    bool unnamed = true;
    for (int late = 0; late < 3; ++late) unnamed = none(image(images, 19 * 60000 + 100 + late * 10)) && unnamed;
    check(unnamed && images.waiting() == 16, "the late images of three presents kept no longer are no swap's, and take none kept");
    bool in_turn = true;
    for (uint32_t swap = 4; swap <= 18; ++swap) in_turn = shown(image(images, 19 * 60000 + 100 + swap * 10), swap) && in_turn;
    check(in_turn && images.waiting() == 1, "those of the fifteen kept are told of in their turn, with no time");
    drawn(images, 19, 19 * 60000 + 650);
    check(its(image(images, 19 * 60000 + 700), 19), "and the image after them is the last present's");
  }
  {
    SwapImages images;
    for (uint32_t swap = 1; swap <= 18; ++swap) gave_up(images, swap, swap * 60000);
    posted(images, 19, 19 * 60000);
    drawn(images, 19, 19 * 60000 + 650);
    check(its(image(images, 19 * 60000 + 700), 19) && images.waiting() == 0,
          "after as many that drew nothing, the last present's image, queued after it was seen drawn, is its");
  }
  {
    SwapImages images;
    for (uint32_t swap = 1; swap <= 17; ++swap) gave_up(images, swap, swap * 60000);
    check(none(image(images, 30000)), "an image queued before every present kept is no swap's");
    check(images.waiting() == 16, "and takes none of them");
  }

  // A present seen drawn after its image came, or one never noted, changes nothing.
  {
    SwapImages images;
    posted(images, 1, 0);
    check(its(image(images, 700), 1), "an image in time");
    drawn(images, 1, 800);
    drawn(images, 8, 800);
    images.refused(1);
    images.refused(9);
    posted(images, 2, 60000);
    check(its(image(images, 60700), 2), "a present told of after its image came is not in the way of the next");
  }

  // An image whose time is not of the presents' clock: nothing says when it was queued. The
  // earliest present still awaited is told of as shown, with no time.
  {
    SwapImages images;
    posted(images, 1, 0);
    posted(images, 2, 16000);
    check(shown(untimed(images, 0, 20000), 1), "with no time to go by, the earlier present is told of as shown, with no time");
    check(shown(untimed(images, kStart + 3600000000LL * kUs, 21000), 2), "then the later one, the same");
    gave_up(images, 3, 33000);
    posted(images, 4, 90000);
    check(shown(untimed(images, 0, 95000), 3), "as is one that gave up, in its turn");
    check(shown(untimed(images, 0, 96000), 4) && images.waiting() == 0, "and the one after it");
    check(none(untimed(images, 0, 97000)), "and one with no present waiting is no swap's");
  }

  // Such an image takes one present and no more. Two presents gave up and a third is posted:
  // the first late image has no usable time, the second has, and neither has the third's time.
  {
    SwapImages images;
    gave_up(images, 1, 0);
    gave_up(images, 2, 60000);
    posted(images, 3, 120000);
    check(shown(untimed(images, 0, 120400), 1) && images.waiting() == 2,
          "a late image with no usable time is told of as the earliest present's, and takes that one alone");
    const Told second = image(images, 120600);
    check(shown(second, 2) && images.waiting() == 1, "the late image after it is told of with no time");
    check(second.swap != 3 && second.time != 1003, "and not as the third present's, nor with its time");
    drawn(images, 3, 120850);
    check(its(image(images, 120900), 3) && images.waiting() == 0, "the third image is the third present's, with its time");
  }

  // No more presents are kept than could wait for an image.
  {
    SwapImages images;
    for (uint32_t swap = 1; swap <= 40; ++swap) {
      posted(images, swap, swap * 16000);
      drawn(images, swap, swap * 16000 + 650);
    }
    check(images.waiting() == 16, "presents whose images never come are not kept for ever");
    check(its(image(images, 40 * 16000 + 700), 40) && images.waiting() == 0, "and the newest is still told");
  }

  // The swaps are told of as the app tells of their frames, in the frames' order. A swap whose
  // frame has no time of its own waits behind the one before it, whose frame's time is awaited.
  {
    FrameSwaps frames;
    bool timed = false;
    check(frames.sent(1, 11, true) == 0 && frames.sent(2, 12, false) == 0 && frames.awaited() == 2,
          "a swap with no time for its frame is not told of ahead of the one before it, which waits for its time");
    check(frames.on_glass(1, &timed) == 11 && timed, "the earlier swap is told of first, with the time the app gives");
    check(frames.on_glass(2, &timed) == 12 && !timed && frames.awaited() == 0, "and the later one after it, with no time");
    check(frames.on_glass(2, &timed) == 0 && !timed, "a frame told of twice, or one never sent, is no swap's");
    // A frame the screen never took is not told of, and neither is its swap.
    frames.sent(3, 13, true);
    frames.sent(4, 14, false);
    frames.sent(5, 15, true);
    frames.sent(6, 16, false);
    check(frames.on_glass(5, &timed) == 15 && timed && frames.awaited() == 1,
          "frames before one on the glass that were not told of never were: their swaps are not told of");
    check(frames.on_glass(4, &timed) == 0 && frames.awaited() == 1, "nor later, out of their turn");
    check(frames.on_glass(6, &timed) == 16 && !timed && frames.awaited() == 0, "and the frame after is told of in its own");
    // An app that tells of no frame (its window is away): the swaps are told of all the same.
    bool none_yet = true;
    for (uint32_t seq = 10; seq < 18; ++seq) none_yet = frames.sent(seq, 100 + seq, seq % 2 == 0) == 0 && none_yet;
    check(none_yet && frames.awaited() == 8, "eight frames are awaited");
    check(frames.sent(18, 118, true) == 110 && frames.awaited() == 8,
          "with a ninth, the oldest one's swap is told of, with no time");
    check(frames.sent(19, 119, true) == 111, "and so each in its turn");
    frames.clear();
    check(frames.awaited() == 0 && frames.on_glass(19, &timed) == 0, "an app that is gone tells of none");
  }

  {
    FrameSwaps frames;
    uint64_t stamp;
    bool timed;
    frames.sent(1, 31, true, 111);
    frames.sent(2, 32, true, 222);
    frames.sent(3, 33, false, 333);
    check(frames.on_glass(2, &timed, &stamp) == 32 && timed && stamp == 222,
          "a replaced frame cannot donate its send time");
    check(!frames.on_glass(1, &timed, &stamp) && !stamp, "no time for a discarded frame");
    check(frames.on_glass(3, &timed, &stamp) == 33 && !stamp, "no transit sample for an uncertain match");
  }

  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
