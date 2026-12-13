// SPDX-License-Identifier: GPL-3.0-or-later

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>

int main(void) {
  @autoreleasepool {
    NSError *err = nil;
    AVAudioSession *session = [AVAudioSession sharedInstance];
    if (![session setCategory:AVAudioSessionCategoryPlayAndRecord
                         mode:AVAudioSessionModeMeasurement
                      options:0
                        error:&err]) {
      printf("setCategory failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }
    if (![session setActive:YES error:&err]) {
      printf("setActive failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }

    NSString *inputPort = nil;
    for (AVAudioSessionPortDescription *desc in session.currentRoute.inputs) {
      inputPort = desc.portType;
      break;
    }
    if (!inputPort) {
      for (AVAudioSessionPortDescription *desc in session.availableInputs) {
        if ([desc.portType isEqualToString:AVAudioSessionPortBuiltInMic]) {
          inputPort = desc.portType;
          break;
        }
      }
    }
    if (![inputPort isEqualToString:AVAudioSessionPortBuiltInMic]) {
      printf("expected BuiltInMic, got %s\n", inputPort ? inputPort.UTF8String : "(null)");
      return 1;
    }

    AVAudioEngine *engine = [[AVAudioEngine alloc] init];
    AVAudioInputNode *input = engine.inputNode;
    AVAudioFormat *fmt = [input inputFormatForBus:0];
    __block uint64_t totalSamples = 0;
    __block double sumSq = 0.0;
    __block float peak = 0.0f;

    [input installTapOnBus:0
                bufferSize:1024
                    format:fmt
                     block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
      (void)when;
      const float *ch = buffer.floatChannelData ? buffer.floatChannelData[0] : NULL;
      AVAudioFrameCount n = buffer.frameLength;
      if (!ch || n == 0) return;
      for (AVAudioFrameCount i = 0; i < n; ++i) {
        float s = ch[i];
        float a = fabsf(s);
        if (a > peak) peak = a;
        sumSq += (double)s * (double)s;
      }
      totalSamples += n;
    }];

    if (![engine startAndReturnError:&err]) {
      printf("engine start failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }
    [NSThread sleepForTimeInterval:2.0];
    [input removeTapOnBus:0];
    [engine stop];
    [session setActive:NO error:nil];

    double rms = totalSamples ? sqrt(sumSq / (double)totalSamples) : 0.0;
    printf("mic: port=%s samples=%llu rms=%.6f peak=%.6f\n",
           inputPort.UTF8String, (unsigned long long)totalSamples, rms, peak);
    puts(totalSamples > 0 ? "done" : "no samples");
    return totalSamples > 0 ? 0 : 1;
  }
}
