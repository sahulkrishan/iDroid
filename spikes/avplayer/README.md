# Trying the experimental Android video decoders

The phone app can start a hardware decoder for samples submitted to
the guest's VideoToolbox. An application continues to use AVPlayer. The
guest still opens the file, parses the container, runs the playback clock and
presents the pictures. Only compressed access units and decoded pixels cross
the link. No new Android permissions or network listeners are needed.

## Enable for one test boot

Build the APK from this branch. Use the iPhone14,7 guest (24B156) and
compatible hardware (Android 10+ for AVC, Android 13+ with P010 for HEVC).
Add `--avc-decoder` for
H.264, `--hevc-decoder` for H.265 or both flags on separate lines
in [files/ikernel.args](../../docs/development.md#configuring-and-inspecting-the-apps-boot)
and start a fresh boot. Remove the flags and reboot the guest to turn them off.
Both default to off. A command-line kernel on its own has no Android listener.

Look for `registered Android AVC decoder` or `registered Android HEVC decoder`
in the kernel log. This only proves registration. Confirm a hardware component
and frame counts with
`adb logcat -s iDroidVideo:I` or the test app's records in
`adb shell dumpsys media.metrics`. A short initial session can decode one
preview picture before the main playback session starts.

For a client that waits for each picture before sending the next sample,
run the [AVC decode-order test](order.md). On API 31+ the bridge asks for
decode order only if the AVC component advertises the corresponding
parameter. The guest retains the presentation clock. Components without
that parameter can still buffer pictures until another sample arrives.

## macOS video playback

On the macOS 26B131 cache the app also accepts `--avc-decoder`,
`--hevc-decoder`, `--vp9-decoder` and `--av1-decoder`. All are opt-in.
The app checks the hardware component list before passing flags to the
kernel. Software-only components such as Android's dav1d are excluded.
Main 10 output needs Android 13+ and readable P010.

macOS chooses a decoder in the client before starting a remote service.
The first decompression session registers the requested factories in
QuickTime Player, WebKit's GPU process, Photos and QuickLookUIService.
WallpaperAerialsExtension only takes the HEVC path below. The bridge
leaves file recognition and demuxing to the player. A player can reject
an MP4 containing VP9 or AV1 before making any VideoToolbox call. Apps
using a bundled decoder are unaffected.

To check a boot, play a local movie with B frames in QuickTime, pause,
resume and let it finish. Check `iDroidVideo` for the component, output
dimensions and counts after closing the player. The `direct` count is
the number of frames written into shared surfaces. A skipped preview
replay can make this one lower than the number decoded. Measure displayed
frames separately with the [panel tools](../../gpu/README.md).

### Aerial

`fwprep` normally seeds a static Sonoma Horizon wallpaper. Boot the Mac
guest with `--hevc-decoder`, select the installed Golden Gate movie in the
guest's screen saver picker and start its preview. Check `iDroidVideo`
for the decoder name, output size and frame counts. For a baseline,
repeat on a fresh boot without the flag, using the same original movie.

For the system's high-rate, temporally scalable, SDR BT.709 HEVC movies,
the wallpaper process requests a 30 Hz substream and can wait for each
picture before submitting the next. The listener can read ahead from
the same open movie in the system wallpaper directory. It checks the
parameter sets and matches every requested access unit byte for byte
before handing back a picture. A high-layer terminal IDR can still be
needed as a reference for lower-layer RADL pictures. That reference uses
a reserved timestamp and is never returned as a guest frame.

This path decodes to video-range NV12. For a source large enough to
cover both panel axes after a two-thirds reduction, the ARM64 display
library scales the decoded image on its way to the guest pool. Ordinary
video retains its original size. No alternate movie is stored. Check at
least two complete loops, since the wallpaper player may open the next
session before closing the first.

## Check Photos import

In a disposable guest, save a short local movie with a recognizable first
frame to Photos. Check the grid **before** opening the movie. Expect an
image and the duration, a hardware output for the preview, and no new
`videocodecd` faults in the kernel log. Then open the tile and check that
playback advances. Reopen Photos after a restart to check persistence.
Use a fresh import for each run. A missing thumbnail from a previous
failed import can stay blank even when playback works.

## Exercise AVPlayer

Use a disposable test system with the normal media daemons and the app's
`VideoDecoderLink`. On a Mac with the iOS SDK, build the guest program and
generate an unprotected test movie with FFmpeg and libx264:

```sh
mkdir -p build/avc
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=17.0 -O2 -fno-objc-arc \
  spikes/avplayer/player.m -framework Foundation -framework CoreFoundation -framework AVFoundation \
  -framework CoreVideo -framework CoreMedia -o build/avc/player
codesign -s - -f build/avc/player
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30:duration=6 -an -c:v libx264 \
  -profile:v high -pix_fmt yuv420p -bf 3 -g 90 -sc_threshold 0 -movflags +faststart build/avc/film.mp4
```

Place the executable at `/usr/local/bin/player` and the movie at
`/usr/local/film.mp4` in the test guest. Use a one-boot launchd job as in
[scripts/test-audio.sh](../../scripts/test-audio.sh), with `UserName` set to
`mobile`, `RunAtLoad` true, `ProgramArguments` containing only
`/usr/local/bin/player` and stdout redirected to `/private/var/tmp/player.log`.
Restore the original job cache after the test. Keep the Android listener and
the guest under the same app UID. A standalone `scripts/run.sh` process lacks
the booted media services.

The program attaches AVPlayerItemVideoOutput, starts playback, checks the
first and last timestamps, and requires changing pictures and a stopped clock
near the duration. For each observed frame it prints the display PTS and the
32-bit FNV-1a hash of the visible Y plane. The player polls, so a delayed
reader can miss frames. Check coverage separately. For this 180-frame clip,
compare a complete run against the reference in display order:

```sh
ffmpeg -v error -i build/avc/film.mp4 -vf extractplanes=y -fps_mode passthrough \
  -f rawvideo - | python3 -c '
import sys
for i in range(180):
    y = sys.stdin.buffer.read(1280 * 720)
    assert len(y) == 1280 * 720
    h = 2166136261
    for b in y:
        h = ((h ^ b) * 16777619) & 0xffffffff
    print("pts=%.4f y=%08x" % (i / 30, h))
' > build/avc/reference
grep '^frame=' build/avc/player.log | cut -d' ' -f3,4 | tr -d '\r' | diff -u build/avc/reference -
```

## Exercise HEVC

Use the same player and job with the following 144-frame test clip. Set
`pix=yuv420p` for Main or `pix=yuv420p10le` for Main 10. For 10-bit output
add `-DPLAYER_MAIN10=1` to the clang command above and sign the rebuilt player.
The factory does not know the stream depth until the SPS arrives. Both HEVC
profiles therefore stay with the original guest decoder unless Android 13+
advertises hardware Main with flexible YUV420 and Main 10 with P010.
AVC is checked separately. Specific dimensions, profile data and readable
images still need to work after admission. There is no conversion to 8-bit.

```sh
pix=yuv420p10le
ffmpeg -f lavfi -i "testsrc2=size=1920x1080:rate=24:duration=6,format=$pix" \
  -an -c:v libx265 -preset ultrafast -crf 22 -pix_fmt "$pix" -color_range tv \
  -x265-params scenecut=0:open-gop=0:keyint=240:min-keyint=1:bframes=3:b-adapt=0:range=limited \
  -forced-idr 1 -force_key_frames 2,3 -tag:v hvc1 -movflags +faststart build/avc/hevc.mp4
```

Install `hevc.mp4` as `/usr/local/film.mp4`. For 4K, repeat with
`size=3840x2160`. Expect `format=34323076` (420v) for Main or
`format=78343230` (x420) for Main 10. To adapt the reference above, decode
with `-pix_fmt nv12` or `-pix_fmt p010le` in place of `-vf extractplanes=y`.
Read 144 frames at 24 fps. Hash the first `width * height * bytes` bytes of
each frame, then skip half as many bytes for the UV plane. Use one byte per
sample for NV12 and two for P010. Both P010 and x420 store each sample in the
high ten bits of a little-endian word. Compare by display PTS and count any
missing timestamps separately, especially when hashing 4K frames.

### Check both planes

For the six-second HEVC clips above, build the player with
`-DPLAYER_CRC32=1 -lz`. Keep `-DPLAYER_MAIN10=1` for 10-bit clips only.
Sign the executable again and repeat the same playback job. In this mode
`y` and `crc32uv` are separate CRC32 checksums of all visible bytes in
the Y and interleaved UV planes, excluding row padding. The printed
brightness range is a sampled diagnostic. Copy the log back to the host
and run the reference check with Python 3, FFmpeg and ffprobe.

```sh
python3 spikes/avplayer/check-planes.py build/avc/hevc.mp4 build/avc/player.log --complete
```

Use `--complete` to require all 144 display timestamps in one run. Omit it
to check the pixels that the polling client actually observed and report
the missing count. Compare the latter with the Android component's output
count separately. A complete decode can still leave gaps in the polling log.

### Open GOP and seeking

To exercise an open GOP, use `open-gop=1:keyint=72:min-keyint=72` in place of
`open-gop=0:keyint=240:min-keyint=1` and remove `-forced-idr 1 -force_key_frames 2,3`.
Check uninterrupted playback across the CRA at 3 seconds, including the
leading pictures displayed just before it. Then use an AVPlayer client to
seek from 2 seconds to 4 seconds with zero tolerance and check the remaining
48 frames against the same reference.

## Range and reconnection checks

For a full-range source, generate a clip with black and white patches plus
a moving edge. Replace the movie in the disposable guest and repeat the test:

```sh
ffmpeg -f lavfi -i "nullsrc=s=320x192:r=24:d=6,geq=lum='if(between(Y,80,110),if(lt(X,N*2+16),180,70),if(lt(X,160),0,255))':cb='128':cr='128',setrange=full" \
  -an -c:v libx264 -bf 0 -g 48 -pix_fmt yuv420p -color_range pc -crf 14 -movflags +faststart build/avc/full.mp4
```

For this clip use 144 frames at 24 fps, 320×192. Map each reference Y sample
`b` to `round(16 + b * 219 / 255)` before hashing. The source spans 0–255.
The guest requests video range (16–235). The link also maps full-range
chroma to 16–240. Limited or unspecified decoder output passes through.

When the Android app process exits while the guest stays up, the next app
process reads the running boot's `avc.enabled` marker and reopens the listener.
Check with a new playback session after reattaching to that panel. Editing
`ikernel.args` should only affect the next boot. Starting a guest with the
last decoder flag removed clears the marker. An in-flight decode cannot
survive losing its Android codec.

## How it works and where it stops

* On iOS the existing process-local probe observes decoder registration in
  `videocodecd`. For `avc1` it substitutes the selected factory in place. For
  `hvc1` it redirects once into `avc::register_ios_hevc`, which keeps the
  built-in `VCPHEVCDecoder` factory registered (so `ImageIO` / `CMPhoto` HEIC
  still images, including monochrome alpha channels, fall back cleanly) and
  registers `avc::create_hevc` alongside it at `VTRating` 500 for hardware
  video playback. The probe retires once all requested registrations match. The
  cache fingerprint, executable mappings and expected factory address guard the
  version-specific ABI. The registration point and resolver are guest exports.
  The factory argument was observed at registration. No on-disk firmware
  changes are made. Explicit debugger probes and pokes take priority.
* The factory uses the guest's CoreMedia object and VideoToolbox decoder
  interfaces (see [WebKit r268805](https://www.mail-archive.com/webkit-changes@lists.webkit.org/msg163548.html)).
  Missing symbols, an absent listener or a busy slot at creation leave the
  original factory in charge. A configuration or decoding failure after that
  point is returned to VideoToolbox. There is no seamless mid-stream fallback.
* The listener accepts one same-UID client on iOS and up to two on macOS.
  It sends one byte, `0x80` plus capability bits 0–4 and 6 for AVC, HEVC, Aerial,
  VP9, AV1 and the surface protocol respectively. The kernel checks the
  requested capabilities before returning a descriptor. The legacy reply
  of `1`, an unknown version or a missing bit leaves the guest decoder in charge.
  Only the wallpaper client sends `IHA0` after the capability byte. This
  asks the listener to check the open movie and reserve a decoder. A
  one-byte reply of 1 permits IHV2. Any other result leaves the guest
  factory in charge. Ordinary clients send their header immediately,
  without scanning open files or starting a second decoder.
  Subsequent wire integers are big-endian 32-bit words.
  The header gives magic, width, height and length-prefixed parameter sets.
  IAV1 carries SPS/PPS for AVC. IHV1 carries VPS/SPS/PPS for HEVC. Optional
  prefix and suffix SEI entries in hvcC are skipped. IHV2 adds the panel
  dimensions before the HEVC parameter sets. IVP9 and IAO1 carry a single
  optional vpcC or av1C record. The decoder replies with 0 for NV12 or
  10 for P010. IHV2 also returns the highest accepted temporal ID plus
  one and the output dimensions. Each request sends size, tag and Annex B
  bytes for AVC/HEVC or the original packet for VP9/AV1.
  Zero size drains the decoder. Each reply has zero or more
  tagged pictures and a zero terminator. Tags tie reordered output to the
  correct guest frame tokens.
* The high bit of the magic requests a per-picture choice after each tag.
  Mode 0 streams pixels over the socket. Mode 1 passes a pipe read end
  and the surface RAM descriptor with SCM_RIGHTS, then the start and UV
  offsets. After validating the range, the listener claims the pipe's
  single byte before writing. It closes the read end after copying both
  planes and acknowledges over the socket. On timeout or cancellation the
  kernel either reclaims the byte or waits for the writer's read end to
  close before returning the locked buffer to the guest.
  Mode 2 discards a decoded reference that needs no output buffer.
* Fixed, even dimensions, 4:2:0, one set of parameters and four-byte NAL
  lengths for AVC/HEVC. Eight-bit output uses the guest's 420v pool,
  ten-bit output uses x420. The link supports an initial preview drain
  and a fresh IDR, HEVC CRA or VP9/AV1 sync sample after a seek. When restarting on a CRA, the
  decoder skips RASL pictures that may need earlier references. During
  continuous playback it preserves those pictures. The link does not retain
  an arbitrary GOP across drains. A pause over five minutes can end the
  connection. HDR, protected content, audio sync and compositor behavior
  are outside this test.

## Check local MP3 playback

For [#1641](https://github.com/tiann/iDroid/issues/1641), test compressed audio
independently of video decoding, network access and the Android volume setting.
This probe uses a four-second 440 Hz stereo fixture generated locally.

```sh
mkdir -p build/avc
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=17.0 -O2 -fobjc-arc \
  spikes/avplayer/mp3.m -framework Foundation -framework AVFoundation -framework CoreMedia \
  -o build/avc/mp3
codesign -s - -f build/avc/mp3
ffmpeg -f lavfi -i sine=frequency=440:sample_rate=44100:duration=4 -ac 2 \
  -c:a libmp3lame -b:a 128k build/avc/tone.mp3
```

Use the same one-boot job as in [Exercise AVPlayer](#exercise-avplayer),
substituting `/usr/local/bin/mp3` for the player and placing the sample at
`/usr/local/tone.mp3`. Neither hardware decoder flag is needed. The test plays
a tone, so mute the phone first if needed. Restore the original job cache
and remove both test files afterwards.

Look for `ok MP3` in the job's stdout. AVAudioFile must decode about 176400
frames and 1760 cycles per channel. Separately, AVPlayer must advance and
report the end of the same file near four seconds. A silent MP3 of the same
duration should fail the cycle check. This does not check the physical speaker,
the Files preview UI or streaming sites.
