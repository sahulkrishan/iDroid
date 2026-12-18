# AVC playback with one outstanding sample

A player can submit one access unit and wait for the picture before
sending the next one. A hardware decoder that holds that picture for
presentation order can then wait forever for input. On a test tablet
the standard low-latency feature was absent. Even forcing the standard
low-latency key in a separate probe left multiple pictures buffered.
Draining only the first IDR moved the stall to the next sample.

When the selected AVC decoder advertises
`vendor.qti-ext-dec-picture-order.enable` on Android 12 or later,
the app requests decode order. A returned buffer still carries the
tag of the input sample. The guest uses its original presentation time.
The app waits up to one second for the current picture on each
such request, returning as soon as it arrives. If the current picture
is still missing at the deadline, close the session so VideoToolbox
gets a decode failure instead of waiting for a callback that needs
another input to make progress. With the default decoder
configuration the app keeps the shorter wait after the initial picture
so a reorder queue can fill. No stream headers are changed.

## Reproduce on an Android device

Use a test device with the parameter above, JDK 17+, Android SDK 36,
FFmpeg, Python 3 and Bash. Select the device with `ANDROID_SERIAL`.
From the repository root, build the test with the app's codec setup
and pixel packer. The test does not boot an iPhone or use a network.

```sh
out=$(mktemp -d)
sdk="$ANDROID_HOME/platforms/android-36/android.jar"
src=app/src/dev/idroid/panel
mkdir "$out/classes"
# This standalone probe reads the decoded images itself and needs no display library.
cat > "$out/DisplayLink.java" <<'EOF'
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class DisplayLink { static final boolean LOADED = false; }
EOF
javac --release 8 -encoding UTF-8 -cp "$sdk" -d "$out/classes" \
  "$src"/{CameraYuv,AvcProtocol,VideoFrames,VideoDecoderLink,AerialDecoder}.java \
  "$out/DisplayLink.java" spikes/avplayer/AvcOrder.java
"$ANDROID_HOME/build-tools/36.0.0/d8" --lib "$sdk" --min-api 31 \
  --output "$out/test.jar" "$out"/classes/dev/idroid/panel/*.class
ffmpeg -v error -f lavfi -i testsrc2=size=854x480:rate=30:duration=2 \
  -c:v libx264 -pix_fmt yuv420p -bf 3 -g 60 -movflags +faststart "$out/order.mp4"
dir=$(adb shell mktemp -d /data/local/tmp/avc.XXXXXXXX | tr -d '\r')
adb push "$out/test.jar" "$out/order.mp4" "$dir/"
adb shell chmod 444 "$dir/test.jar"
probe="CLASSPATH=$dir/test.jar app_process /system/bin dev.idroid.panel.AvcOrder $dir/order.mp4"
adb shell "$probe --default"
adb shell "$probe" > "$out/decode.log"
python3 spikes/avplayer/verify-order.py "$out/order.mp4" "$out/decode.log" --ordered
adb shell rm "$dir/test.jar" "$dir/order.mp4"
adb shell rmdir "$dir"
```

To test cropped AVC previews, repeat with `size=160x90`. On hardware
that rejects 90 lines but accepts 96, the original selection fails
with `No compatible hardware decoder`. The retry must still return a
160x90 crop. Use the same `--ordered` check against the original MP4
to catch any padding in the visible Y or UV plane.

The control uses the default order. On the affected decoder it exits
with a timeout at tag 1. The second run must return each picture with
its own tag before any later input or end-of-stream signal. The probe keeps
its stricter 250 ms limit. The app allows for scheduling delays when the
screen is off and still returns immediately on output. The verifier maps FFmpeg output back to packets
by file offset and checks both visible planes. Expect 60 matching frames
and zero displaced tags. Also test an actual player including navigation
to a second video. A single decoded preview cannot prove playback.
