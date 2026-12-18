// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.Random;

public final class CameraYuvTest {
    private static final Random random = new Random(42);
    private static final int HEADER = 9;

    private static ByteBuffer samples(int size) {
        byte[] bytes = new byte[size];
        random.nextBytes(bytes);
        return ByteBuffer.allocateDirect(size).put(bytes).asReadOnlyBuffer();
    }

    // No padding after the last sample, even for an interleaved plane with a row stride.
    private static ByteBuffer plane(ByteBuffer data, int offset, int w, int h, int row, int pixel) {
        ByteBuffer view = data.duplicate();
        view.position(offset);
        view.limit(offset + (h - 1) * row + (w - 1) * pixel + 1);
        return view;
    }

    // Walk the output in display order and find the source sample for each pixel.
    private static void reference(byte[] expected, int at, int step, ByteBuffer src, int w, int h,
                                  int row, int pixel, int rotation) {
        boolean swap = rotation == 90 || rotation == 270;
        for (int y = 0; y < (swap ? w : h); y++) {
            for (int x = 0; x < (swap ? h : w); x++) {
                int sx = swap ? y : x, sy = swap ? x : y;
                if (rotation == 180 || rotation == 270) sx = w - 1 - sx;
                if (rotation == 90 || rotation == 180) sy = h - 1 - sy;
                expected[at] = src.get(src.position() + sy * row + sx * pixel);
                at += step;
            }
        }
    }

    private static void check(CameraYuv converter, int w, int h, int rotation, int pad, int pixel, int order) {
        int yRow = w + pad, uRow = w / 2 * pixel + pad, vRow = uRow + (order == 0 ? 3 : 0);
        ByteBuffer y = plane(samples(5 + h * yRow), 5, w, h, yRow, 1);
        // order 0: separate planes. +1: NV12. -1: NV21.
        ByteBuffer chroma = samples(8 + h / 2 * uRow);
        ByteBuffer u = plane(chroma, 4, w / 2, h / 2, uRow, pixel);
        ByteBuffer v = plane(order == 0 ? samples(8 + h / 2 * vRow) : chroma,
                4 + order, w / 2, h / 2, vRow, pixel);

        byte[] actual = new byte[HEADER + w * h * 3 / 2 + 5];
        random.nextBytes(actual);
        byte[] expected = actual.clone();  // Includes the frame tag, timestamp and a guard at the end.
        reference(expected, HEADER, 1, y, w, h, yRow, 1, rotation);
        reference(expected, HEADER + w * h, 2, u, w / 2, h / 2, uRow, pixel, rotation);
        reference(expected, HEADER + w * h + 1, 2, v, w / 2, h / 2, vRow, pixel, rotation);
        converter.copy(actual, HEADER, y.duplicate(), yRow, 1, u.duplicate(), uRow, pixel, v.duplicate(), vRow, pixel);
        if (!Arrays.equals(expected, actual))
            throw new AssertionError(w + "x" + h + " rotation " + rotation + " pad " + pad
                    + " stride " + pixel + " order " + order);
        if (rotation == 0 && w >= 4 && h >= 4) {
            boolean detected = CameraYuv.isInterleavedNv12(u, uRow, pixel, v, vRow, pixel, w, h);
            boolean expectNv12 = pixel == 2 && order == 1;
            if (detected != expectNv12)
                throw new AssertionError("isInterleavedNv12=" + detected + " expected " + expectNv12
                        + " for " + w + "x" + h + " pad " + pad + " stride " + pixel + " order " + order);
            if (expectNv12) {
                ByteBuffer shortU = u.duplicate(), shortV = v.duplicate();
                shortU.limit(u.limit() - 1);
                shortV.limit(v.limit() - 1);
                if (CameraYuv.isInterleavedNv12(shortU, uRow, pixel, v, vRow, pixel, w, h)
                        || CameraYuv.isInterleavedNv12(u, uRow, pixel, shortV, vRow, pixel, w, h))
                    throw new AssertionError("truncated chroma plane");
                byte[] direct = new byte[actual.length];
                System.arraycopy(expected, 0, direct, 0, HEADER);
                System.arraycopy(expected, HEADER + w * h * 3 / 2, direct, HEADER + w * h * 3 / 2, 5);
                converter.copyNv12Direct(direct, HEADER, y.duplicate(), yRow,
                        u.duplicate(), uRow, v.duplicate(), vRow);
                if (!Arrays.equals(expected, direct))
                    throw new AssertionError("copyNv12Direct mismatch for " + w + "x" + h + " pad " + pad);
            }
        }
    }

    // Equal strides and a few matching samples do not prove NV12. Only one Cr
    // differs, outside the first/middle/last columns and the sampled rows.
    private static void separateChroma() {
        int w = 32, h = 16, row = w + 4;
        ByteBuffer u = plane(ByteBuffer.allocateDirect(row * h / 2), 2, w / 2, h / 2, row, 2);
        ByteBuffer v = plane(ByteBuffer.allocateDirect(row * h / 2), 3, w / 2, h / 2, row, 2);
        v.put(v.position() + row + 6, (byte) 99);
        u = u.asReadOnlyBuffer();
        v = v.asReadOnlyBuffer();
        if (CameraYuv.isInterleavedNv12(u, row, 2, v, row, 2, w, h))
            throw new AssertionError("separate planes lose a Cr sample");
        if (u.position() != 2 || v.position() != 3)
            throw new AssertionError("moved planes before fallback");
        byte[] frame = new byte[w * h * 3 / 2];
        new CameraYuv(w, h, 0).copy(frame, 0, ByteBuffer.allocate(w * h), w, 1, u, row, 2, v, row, 2);
        if (frame[w * h + w + 7] != 99) throw new AssertionError("fallback Cr");
    }

    public static void main(String[] args) {
        separateChroma();
        for (int rotation : new int[]{0, 90, 180, 270}) {
            for (int[] size : new int[][]{{2, 2}, {4, 4}, {18, 14}, {32, 32}, {34, 38}, {640, 480}}) {
                int w = size[0], h = size[1];
                CameraYuv converter = new CameraYuv(w, h, rotation);
                for (int pad : new int[]{0, 7}) {
                    for (int stride : new int[]{1, 2, 3}) check(converter, w, h, rotation, pad, stride, 0);
                    check(converter, w, h, rotation, pad, 2, 1);
                    check(converter, w, h, rotation, pad, 2, -1);
                }
            }
        }
        System.out.println("CameraYuv OK");
    }
}
