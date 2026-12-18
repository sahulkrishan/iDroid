#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the foreground app's AVC bridge with synthetic NV12 frames. Requires adb and ffmpeg."""
import argparse
import struct
import subprocess
import time


def record(package, width, height, colors, pause):
    command = ["adb", "shell", "-T", "run-as", package, "toybox", "nc", "-W", "8", "-U", "files/camera.sock"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as link:
        try:
            link.stdin.write(struct.pack(">BII", 8, width, height))
            link.stdin.flush()
            sizes = link.stdout.read(8)
            if len(sizes) != 8:
                raise RuntimeError("Hardware encoder unavailable")
            stream = bytearray()
            for size, kind in zip(struct.unpack(">II", sizes), [7, 8]):
                param = link.stdout.read(size)
                if not param or (param[0] & 31) != kind:
                    raise ValueError("Invalid AVC parameter set")
                stream.extend(b"\0\0\0\1" + param)
            # Fill the guest encoder's six slots before reading the first reply.
            for start in range(0, len(colors), 6):
                if pause and start == 6:
                    # An established session must outlive the five-second handshake timeout.
                    time.sleep(5.6)
                batch = colors[start:start + 6]
                for i, (y, u, v) in enumerate(batch, start):
                    link.stdin.write(bytes([i == 2]) + bytes([y]) * (width * height)
                                     + bytes([u, v]) * (width * height // 4))
                link.stdin.flush()
                for i in range(start, start + len(batch)):
                    size, = struct.unpack(">i", link.stdout.read(4))
                    if i in (0, 2) and size <= 0:
                        raise ValueError(f"Missing sync frame {i}")
                    stream.extend(link.stdout.read(abs(size)))
            return stream
        finally:
            link.terminate()


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--package", default="dev.idroid.panel")
args = parser.parse_args()
w, h = 1280, 720
colors = [(81, 90, 240), (145, 54, 34), (41, 240, 110), (235, 128, 128),
          (16, 128, 128), (170, 166, 16), (106, 202, 222)]
for attempt in range(2):
    data = record(args.package, w, h, colors, pause=attempt == 0)
    raw = subprocess.check_output(["ffmpeg", "-v", "error", "-xerror", "-f", "h264", "-i", "pipe:0",
                                   "-pix_fmt", "yuv420p", "-f", "rawvideo", "pipe:1"], input=data)
    frame = w * h * 3 // 2
    if len(raw) != frame * len(colors):
        raise ValueError("Wrong frame count or dimensions")
    for i, expected in enumerate(colors):
        actual = tuple(raw[i * frame + offset] for offset in (0, w * h, w * h * 5 // 4))
        if any(abs(a - b) > 8 for a, b in zip(actual, expected)):
            raise ValueError(f"Frame {i} expected YUV {expected}, got {actual}")
    print(f"Session {attempt + 1}: AVC sync frames and YUV colors OK")
