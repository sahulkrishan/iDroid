// SPDX-License-Identifier: GPL-3.0-or-later

// A booted guest job, like player.m. Check the decoded tone separately from the
// playback clock: an advancing clock alone cannot distinguish silence (#1641).
#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include <stdio.h>

static BOOL decode(NSURL* url) {
  NSError* error = nil;
  AVAudioFile* file = [[AVAudioFile alloc] initForReading:url error:&error];
  if (!file) {
    fprintf(stderr, "open: %s\n", error.description.UTF8String);
    return NO;
  }
  AVAudioFormat* format = file.processingFormat;
  if (format.sampleRate != 44100 || format.channelCount != 2) return NO;
  AVAudioPCMBuffer* buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:4096];
  if (!buffer.floatChannelData) return NO;
  unsigned frames = 0, rising[2] = {};
  float last[2] = {};
  AVAudioFramePosition length = file.length;
  if (length <= 0 || length > 5 * 44100) return NO;
  while (frames < length) {
    if (![file readIntoBuffer:buffer frameCount:MIN(length - frames, buffer.frameCapacity) error:&error]) {
      fprintf(stderr, "read at %u of %lld: %s\n", frames, length, error.description.UTF8String);
      return NO;
    }
    if (!buffer.frameLength) return NO;
    for (unsigned c = 0; c < 2; ++c) {
      for (unsigned i = 0; i < buffer.frameLength; ++i) {
        float sample = buffer.floatChannelData[c][i];
        if (!isfinite(sample)) return NO;
        // Hysteresis rejects low-level ringing around the encoder delay and padding.
        if (fabsf(sample) < 0.01f) continue;
        if (last[c] < 0 && sample > 0) ++rising[c];
        last[c] = sample;
      }
    }
    frames += buffer.frameLength;
  }
  printf("MP3 frames=%u cycles=%u,%u\n", frames, rising[0], rising[1]);
  return fabs(frames / 44100.0 - 4) < 0.1 && fabs(rising[0] - 1760.0) < 10 && fabs(rising[1] - 1760.0) < 10;
}

static BOOL play(NSURL* url) {
  AVPlayer* player = [AVPlayer playerWithURL:url];
  if (!player) return NO;
  __block BOOL ended = NO;
  NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
  id token = [center addObserverForName:AVPlayerItemDidPlayToEndTimeNotification object:player.currentItem
                                 queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* note) {
                                   ended = YES;
                                 }];
  [player play];
  double limit = NSProcessInfo.processInfo.systemUptime + 30;
  BOOL advanced = NO, ok = NO;
  while (NSProcessInfo.processInfo.systemUptime < limit) {
    @autoreleasepool {
      [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
      AVPlayerItem* item = player.currentItem;
      if (item.status == AVPlayerItemStatusFailed || player.status == AVPlayerStatusFailed) {
        fprintf(stderr, "play: %s\n", (item.error ?: player.error).description.UTF8String);
        break;
      }
      if (item.status != AVPlayerItemStatusReadyToPlay) continue;
      double pos = CMTimeGetSeconds(player.currentTime), duration = CMTimeGetSeconds(item.duration);
      if (pos > 0.1 && pos < 3.5 && player.rate > 0) advanced = YES;
      if (ended && advanced && fabs(duration - 4) < 0.1 && fabs(pos - duration) < 0.05 && player.rate == 0) {
        printf("AVPlayer stopped at %.3f of %.3f s\n", pos, duration);
        ok = YES;
        break;
      }
    }
  }
  [center removeObserver:token];
  [player pause];
  return ok;
}

int main(void) {
  @autoreleasepool {
    NSURL* url = [NSURL fileURLWithPath:@"/usr/local/tone.mp3"];
    BOOL ok = decode(url) && play(url);
    puts(ok ? "ok MP3" : "FAIL MP3");
    return ok ? 0 : 1;
  }
}
