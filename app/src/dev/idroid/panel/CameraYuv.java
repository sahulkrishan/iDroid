// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;

/** Packs Camera2 YUV_420_888 into the guest's NV12 frame. One scratch buffer per reader. */
final class CameraYuv {
    private static final int ROWS = 16;
    private final int width, height, rotation;
    private final byte[] scratch;

    CameraYuv(int width, int height, int rotation) {
        this.width = width;
        this.height = height;
        this.rotation = rotation;
        scratch = new byte[width * (rotation == 90 || rotation == 270 ? ROWS : 2)];
    }

    void copy(byte[] dst, int start, ByteBuffer y, int yRow, int yPixel,
              ByteBuffer u, int uRow, int uPixel, ByteBuffer v, int vRow, int vPixel) {
        int uv = start + width * height;
        plane(y, yRow, yPixel, dst, start, width, height, 1);
        if ((rotation == 0 || rotation == 180) && uPixel == vPixel && (uPixel == 1 || uPixel == 2)) {
            chroma(u, uRow, v, vRow, uPixel, dst, uv);
        } else {
            plane(u, uRow, uPixel, dst, uv, width / 2, height / 2, 2);
            plane(v, vRow, vPixel, dst, uv + 1, width / 2, height / 2, 2);
        }
    }

    // Unrotated decoder output only, after isInterleavedNv12. The U view may end
    // at the final Cb, so read the last Cr from V even when the rows are packed.
    void copyNv12Direct(byte[] dst, int start, ByteBuffer y, int yRow,
                        ByteBuffer u, int uRow, ByteBuffer v, int vRow) {
        plane(y, yRow, 1, dst, start, width, height, 1);
        int uv = start + width * height;
        int pu = u.position(), pv = v.position();
        int halfH = height / 2;
        if (uRow == width && vRow == width) {
            int total = width * halfH;
            u.get(dst, uv, total - 1);
            dst[uv + total - 1] = v.get(pv + total - 2);
            return;
        }
        int rowBulk = width - 1;
        for (int row = 0; row < halfH; row++) {
            u.position(pu + row * uRow);
            u.get(dst, uv + row * width, rowBulk);
            dst[uv + row * width + rowBulk] = v.get(pv + row * vRow + width - 2);
        }
    }

    // A stride and a few samples cannot distinguish NV12 from separate planes
    // with flat regions. Check every byte used in place of V, without moving
    // either input view. Equal contents suffice; aliasing is not required.
    static boolean isInterleavedNv12(ByteBuffer u, int uRow, int uPixel,
                                     ByteBuffer v, int vRow, int vPixel, int width, int height) {
        if (uPixel != 2 || vPixel != 2 || uRow != vRow || uRow < width || width < 4 || height < 4)
            return false;
        long span = (long) (height / 2 - 1) * uRow + width - 1;
        if (span > u.remaining() || span > v.remaining()) return false;
        ByteBuffer fromU = u.duplicate(), fromV = v.duplicate();
        fromU.position(u.position() + 1);
        fromU.limit(u.position() + (int) span);
        fromV.limit(v.position() + (int) span - 1);
        return fromU.equals(fromV);
    }

    private void chroma(ByteBuffer u, int uRow, ByteBuffer v, int vRow, int pixel, byte[] dst, int at) {
        // A pixel stride of two doesn't guarantee shared storage or the order of U and V.
        // 最后一行可能没有尾部填充，只读到该平面的最后一个采样点。
        int count = (width / 2 - 1) * pixel + 1;
        int pu = u.position(), pv = v.position();
        if (rotation == 180) at += width * (height / 2 - 1);
        for (int row = 0; row < height / 2; row++) {
            u.position(pu + row * uRow);
            v.position(pv + row * vRow);
            u.get(scratch, 0, count);
            v.get(scratch, width, count);
            if (rotation == 180) {
                for (int x = 0, i = count - 1; x < width; x += 2, i -= pixel) {
                    dst[at + x] = scratch[i];
                    dst[at + x + 1] = scratch[width + i];
                }
            } else if (pixel == 2) {
                for (int x = 0; x < width; x += 2) {
                    dst[at + x] = scratch[x];
                    dst[at + x + 1] = scratch[width + x];
                }
            } else {
                for (int x = 0; x < width / 2; x++) {
                    dst[at + 2 * x] = scratch[x];
                    dst[at + 2 * x + 1] = scratch[width + x];
                }
            }
            at += rotation == 180 ? -width : width;
        }
    }

    private void plane(ByteBuffer src, int row, int pixel, byte[] dst, int at, int w, int h, int step) {
        int first = src.position(), count = (w - 1) * pixel + 1;
        int dx = step, dy = w * step;
        switch (rotation) {
            case 90:  at += (h - 1) * step; dx = h * step; dy = -step; break;
            case 180: at += (w * h - 1) * step; dx = -step; dy = -w * step; break;
            case 270: at += (w - 1) * h * step; dx = -h * step; dy = step; break;
        }
        if (rotation == 0 && step == 1 && pixel == 1) {
            if (row == w) {
                src.get(dst, at, w * h);
                return;
            }
            for (int y = 0; y < h; y++) {
                src.position(first + row * y);
                src.get(dst, at + w * y, w);
            }
            return;
        }
        if (rotation == 180 && step == 1 && pixel == 1) {
            for (int y = 0; y < h; y++) {
                src.position(first + row * y);
                src.get(scratch, 0, w);
                // Reverse eight luma samples per iteration. A camera row can end mid-group.
                int x = 0;
                for (; x <= w - 8; x += 8) {
                    dst[at - x] = scratch[x];
                    dst[at - x - 1] = scratch[x + 1];
                    dst[at - x - 2] = scratch[x + 2];
                    dst[at - x - 3] = scratch[x + 3];
                    dst[at - x - 4] = scratch[x + 4];
                    dst[at - x - 5] = scratch[x + 5];
                    dst[at - x - 6] = scratch[x + 6];
                    dst[at - x - 7] = scratch[x + 7];
                }
                for (; x < w; x++) dst[at - x] = scratch[x];
                at -= w;
            }
            return;
        }
        int rows = rotation == 90 || rotation == 270 ? ROWS : 1;
        if (count > width) {
            for (int y = 0; y < h; y++, at += dy) {
                int base = first + y * row;
                for (int x = 0; x < w; x++) dst[at + dx * x] = src.get(base + x * pixel);
            }
            return;
        }
        // For a quarter turn, consecutive source rows become adjacent output columns.
        for (int top = 0; top < h; top += rows) {
            int n = Math.min(h - top, rows);
            if (row == width && count == width) {
                src.position(first + top * row);
                src.get(scratch, 0, n * width);
            } else {
                for (int y = 0; y < n; y++) {
                    src.position(first + (top + y) * row);
                    src.get(scratch, y * width, count);
                }
            }
            for (int x = 0; x < w; x++) {
                int out = at + dx * x, in = x * pixel;
                for (int y = 0; y < n; y++, out += dy, in += width) dst[out] = scratch[in];
            }
            at += dy * n;
        }
    }
}
