# Camera2 capture on the D27 guest

Build the arm64e guest provider with `scripts/build-camera.sh` before
`scripts/build-apk.sh`. The APK carries the provider. Before booting a new or
existing firmware root, the app enumerates front and rear Camera2 YUV outputs.
fwprep configures the D27 capture profile from that root, installs the provider
and publishes its IOKit services. The app keeps the profile found on first setup alongside the
configured file so later upgrades can regenerate either lens. It selects JPEG
when the guest user has not previously chosen an encoding. A first camera request prompts for
Android camera access.

The bridge sends NV12 preview and still buffers over a local socket. If Camera2
rejects the paired streams, it uses preview frames for still capture. During a
socket write, the bridge keeps just the most recent waiting preview. Still
images are delivered in order.

The guest viewfinder skips closely spaced late frames at the preview sink,
downstream of the recording branch. It converts NV12 to BGRA with vImage for
BT.601 and BT.709 and falls back to VideoToolbox for other matrices or if
conversion fails. Check preview latency during and after recording, then
inspect the saved frame timestamps separately.

On a foreground device, close the guest Camera and run
`python3 spikes/camera/test-stream.py --package dev.idroid.panel` to exercise
the two Android streams and reopen the first available lens.

## Hardware AVC recording

For H.264 camera recordings the ISP registers a local VideoToolbox encoder.
It opens camera socket mode 8 through `/dev/idroid-camera-encoder`. Android
selects a hardware AVC encoder on API 29 or later by its advertised format,
dimensions and NV12 support. A black test frame must produce output without
lookahead. Its SPS and PPS configure the guest format, and the first real
frame requests a new keyframe. If setup fails, VideoToolbox can select the
original software encoder. An error after recording starts is reported to
the session so the movie does not mix two encoders' parameter sets.

The encoder accepts up to six outstanding frames so the first replies can
arrive while the capture graph drains. During hardware setup and the next
three continuous frames, the capture pool can grow from six to eighteen
buffers on demand. This gives the synchronous codec probe another 400 ms
at 30 fps before the provider starts dropping input. The guest supplies the
sample timestamps and drains the queue before completing the recording.
The bridge pairs replies with frames in submission order. A failed transfer
or invalid reply ends the session and reports the error for the remaining
frames and the final drain. Pausing the activity keeps the session open.
Closing the camera link disconnects all encoder sessions.

Run `python3 spikes/camera/test-encoder.py --package dev.idroid.panel` with
the app in front to test two hardware sessions, keyframes and chroma order
without opening either lens. The first session pauses for longer than the
socket handshake timeout before sending the final frame.
