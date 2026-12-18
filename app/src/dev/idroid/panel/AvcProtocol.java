// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.HashSet;

/** VideoToolbox link framing. All lengths and tags are big-endian u32s. */
final class AvcProtocol {
    // Bit 5 was the unfenced surface protocol. Never advertise it to an older guest.
    static final int AVC = 1, HEVC = 2, AERIAL = 4, VP9 = 8, AV1 = 16, SURFACES = 64;
    static final int AERIAL_REQUEST = 0x49484130; // IHA0
    // 首字节与旧版的固定回复 1 区分。工厂此时没有 SPS，不能先接管再判断位深。
    static int admission(boolean avc, boolean hevcMain, boolean hevcMain10P010) {
        return 0x80 | (avc ? AVC : 0) | (hevcMain && hevcMain10P010 ? HEVC : 0);
    }

    static final int MAX_SAMPLE = 4 * 1024 * 1024;
    private static final int MAX_PENDING = 64;
    private static final byte[] VIDEO_Y = videoLevels(235);
    private static final byte[] VIDEO_UV = videoLevels(240);
    final int width, height, panelWidth, panelHeight;
    final boolean hevc, tenBit, aerial, surfaces, vp9, av1;
    final ByteBuffer sps, pps, csd0;
    private final DataInputStream in;
    private final HashSet<Long> pending = new HashSet<>();
    private byte[] data = new byte[0];
    private int size = -1; // -1 between samples, 0 after the drain request
    private long submitted;

    private static byte[] videoLevels(int peak) {
        byte[] table = new byte[256];
        for (int i = 0; i < table.length; i++) table[i] = (byte) (16 + (i * (peak - 16) + 127) / 255);
        return table;
    }

    // P010's Cb plane is interleaved Cb/Cr, but its view can end at the last Cb.
    // Read the last pair's Cr from its own view. No row padding crosses the wire.
    void packP010(byte[] dst, ByteBuffer y, int yRow, ByteBuffer u, int uRow,
                  ByteBuffer v, int vRow) throws IOException {
        int row = 2 * width;
        if (yRow < row || uRow < row || vRow < row ||
                y.remaining() < (long) (height - 1) * yRow + row ||
                u.remaining() < (long) (height / 2 - 1) * uRow + row - 2 ||
                v.remaining() < (long) (height / 2 - 1) * vRow + row - 2)
            throw new IOException("Short P010 plane");
        int y0 = y.position(), u0 = u.position(), v0 = v.position();
        for (int i = 0; i < height; i++) {
            y.position(y0 + i * yRow);
            y.get(dst, i * row, row);
        }
        for (int i = 0; i < height / 2; i++) {
            int dstRow = (height + i) * row;
            u.position(u0 + i * uRow);
            u.get(dst, dstRow, row - 2);
            v.position(v0 + i * vRow + row - 4);
            v.get(dst, dstRow + row - 2, 2);
        }
    }

    // Only a full-range Main 10 stream needs the two 1024-entry tables.
    private static final class P010 {
        static final short[] Y = levels(876), UV = levels(896);

        private static short[] levels(int span) {
            short[] table = new short[1024];
            for (int i = 0; i < table.length; i++)
                table[i] = (short) ((64 + (i * span + 511) / 1023) << 6);
            return table;
        }

        // P010 and x420 use the high ten bits of each little-endian word.
        static void convert(byte[] data, int start, int end, short[] table) {
            for (int i = start; i < end; i += 2) {
                int sample = ((data[i] & 255) >> 6) | ((data[i + 1] & 255) << 2);
                short word = table[sample];
                data[i] = (byte) word;
                data[i + 1] = (byte) (word >> 8);
            }
        }
    }

    // The guest publishes 420v or x420. Only rescale explicitly full-range decoder output.
    void toVideoRange(byte[] nv12, boolean fullRange) {
        if (!fullRange) return;
        int chroma = width * height;
        if (tenBit && !aerial) {
            P010.convert(nv12, 0, 2 * chroma, P010.Y);
            P010.convert(nv12, 2 * chroma, nv12.length, P010.UV);
            return;
        }
        for (int i = 0; i < chroma; i++) nv12[i] = VIDEO_Y[nv12[i] & 255];
        for (int i = chroma; i < nv12.length; i++) nv12[i] = VIDEO_UV[nv12[i] & 255];
    }

    AvcProtocol(DataInputStream in, int magic, boolean aerialReady) throws IOException {
        this.in = in;
        surfaces = (magic & 0x80000000) != 0;
        magic &= 0x7fffffff;
        aerial = magic == 0x49485632;
        if (aerial != aerialReady) throw new IOException("Unexpected Aerial header");
        hevc = aerial || magic == 0x49485631;
        vp9 = magic == 0x49565039; // IVP9
        av1 = magic == 0x49414f31; // IAO1 (IAV1 already denotes AVC)
        if (!hevc && !vp9 && !av1 && magic != 0x49415631) throw new IOException("Bad video header");
        width = in.readInt();
        height = in.readInt();
        if (width <= 0 || height <= 0 || ((width | height) & 1) != 0 ||
                width > 4096 || height > 4096 || width * height > 4096 * 2304)
            throw new IOException("Bad dimensions");
        panelWidth = aerial ? in.readInt() : 0;
        panelHeight = aerial ? in.readInt() : 0;
        if (vp9 || av1) {
            int n = in.readInt();
            if (n < 0 || n > 65535) throw new IOException("Bad configuration length");
            byte[] record = new byte[n];
            in.readFully(record);
            tenBit = n != 0 && configurationDepth(record);
            sps = pps = null;
            // MediaCodec accepts av1C. Its optional VP9 CodecPrivate is
            // a different format from vpcC, so use the in-band headers.
            csd0 = av1 && n != 0 ? ByteBuffer.wrap(record) : null;
        } else if (hevc) {
            ByteBuffer vps = parameter(32);
            sps = parameter(33);
            pps = parameter(34);
            tenBit = new HevcSps(sps.array()).tenBit(width, height);
            csd0 = ByteBuffer.allocate(vps.remaining() + sps.remaining() + pps.remaining());
            csd0.put(vps).put(sps.duplicate()).put(pps.duplicate());
            csd0.flip();
        } else {
            sps = parameter(7);
            pps = parameter(8);
            csd0 = sps;
            tenBit = false;
        }
    }

    // WebM VP Codec ISO Media File Format Binding §2 and AV1 ISOBMFF §2.3.
    // Limit the bridge to the 4:2:0 profiles supported by the pixel pool.
    private boolean configurationDepth(byte[] b) throws IOException {
        if (vp9) {
            if (b.length < 12 || b[0] != 1 || b[1] != 0 || b[2] != 0 || b[3] != 0 ||
                    ((b[10] & 255) << 8 | b[11] & 255) != b.length - 12)
                throw new IOException("Invalid vpcC");
            int depth = (b[6] & 255) >> 4;
            if ((b[6] & 14) > 2 || !(b[4] == 0 && depth == 8 || b[4] == 2 && depth == 10))
                throw new IOException("Unsupported VP9 profile");
            return depth == 10;
        }
        if (b.length < 4 || (b[0] & 255) != 0x81 || (b[1] & 0xe0) != 0 || (b[2] & 0x3c) != 0x0c)
            throw new IOException("Unsupported av1C");
        return (b[2] & 0x40) != 0;
    }

    // Only the parameter sets arrive without Annex B start codes.
    private ByteBuffer parameter(int type) throws IOException {
        int length = in.readInt();
        if (length < 2 || length > 65535) throw new IOException("Bad parameter size");
        byte[] bytes = new byte[4 + length];
        bytes[3] = 1;
        in.readFully(bytes, 4, length);
        if (hevc) {
            if (length < 3 || (bytes[4] & 255) != type * 2 || bytes[5] != 1)
                throw new IOException("Bad HEVC parameter header");
        } else if ((bytes[4] & 0x9f) != type) throw new IOException("Bad parameter type");
        return ByteBuffer.wrap(bytes);
    }

    // H.265 sections 7.3.2.2 and 7.3.3. A Main 10 profile may still carry 8-bit pictures;
    // read the actual sample depths before committing to a frame size in the handshake.
    private static final class HevcSps {
        private final byte[] rbsp;
        private int pos, bits;

        HevcSps(byte[] nal) throws IOException {
            rbsp = new byte[nal.length];
            // Skip the Annex B prefix, two-byte NAL header and emulation prevention bytes.
            int count = 0, zeros = 0;
            for (int i = 6; i < nal.length; i++) {
                if (zeros == 2 && nal[i] == 3) {
                    if (i + 1 == nal.length || (nal[i + 1] & 255) > 3) throw new IOException("Bad SPS escape");
                    zeros = 0;
                    continue;
                }
                rbsp[count++] = nal[i];
                zeros = nal[i] == 0 ? zeros + 1 : 0;
            }
            bits = count * 8;
        }

        private int read(int n) throws IOException {
            if (pos + n > bits) throw new IOException("Short HEVC SPS");
            int value = 0;
            for (int i = 0; i < n; i++, pos++)
                value = (value << 1) | ((rbsp[pos >> 3] >> (7 - (pos & 7))) & 1);
            return value;
        }

        private int ue() throws IOException {
            int n = 0;
            while (read(1) == 0) if (++n > 16) throw new IOException("Oversized SPS field");
            return (1 << n) - 1 + read(n);
        }

        boolean tenBit(int width, int height) throws IOException {
            int layers = (read(8) >> 1) & 7;
            if (layers > 6) throw new IOException("Bad HEVC sub-layer count");
            pos += 96; // general profile, compatibility, constraints and level
            int subBits = 0;
            for (int i = 0; i < layers; i++) subBits += read(1) * 88 + read(1) * 8;
            if (layers != 0) pos += 2 * (8 - layers) + subBits;
            if (ue() > 15 || ue() != 1) throw new IOException("Expected HEVC 4:2:0");
            int w = ue(), h = ue();
            if (read(1) != 0) {
                w -= 2 * (ue() + ue());
                h -= 2 * (ue() + ue());
            }
            int depth = ue();
            if (w != width || h != height || depth != ue() || (depth != 0 && depth != 2))
                throw new IOException("Unsupported HEVC geometry or bit depth");
            return depth == 2;
        }
    }

    int readSample() throws IOException {
        if (size != -1) throw new IOException("Unexpected video request");
        size = in.readInt();
        if (size == 0) return 0; // no tag or payload
        if (size < (vp9 || av1 ? 1 : 4) || size > MAX_SAMPLE) throw new IOException("Bad access unit size");
        if (Integer.toUnsignedLong(in.readInt()) != submitted + 1) throw new IOException("Bad input tag");
        if (size > data.length) data = new byte[Math.min(MAX_SAMPLE, size * 2)];
        in.readFully(data, 0, size);
        if (vp9 || av1) {
            if (vp9 ? (data[0] & 0xc0) != 0x80 : (data[0] & 0x81) != 0)
                throw new IOException("Invalid video packet");
            return size;
        }
        if (data[0] != 0 || data[1] != 0 ||
                !(data[2] == 1 || (size >= 5 && data[2] == 0 && data[3] == 1)))
            throw new IOException("Expected Annex B access unit");
        if (hevc) {
            int start = data[2] == 1 ? 3 : 4;
            if (size < start + 3 || (data[start] & 0x81) != 0 ||
                    (data[start + 1] & 0xf8) != 0 || (data[start + 1] & 7) == 0)
                throw new IOException("Bad HEVC NAL header");
        } else {
            size = stripTrailingNonVcl(data, size);
        }
        return size;
    }

    // Per ITU-T H.264 7.4.1.2.3, SEI (6), AUD (9), and filler (12) NALs after VCL slices
    // start a new Annex B access unit. Some AVCC/MP4 streams append a trailing SEI after
    // an IDR slice, which stalls Samsung Exynos s5p-mfc-dec on the first picture.
    // Strip only trailing SEI/AUD/filler suffixes that follow the last VCL slice.
    static int stripTrailingNonVcl(byte[] buf, int len) {
        boolean seenVcl = false;
        int trailingStart = -1;
        int i = 0;
        while (i + 3 < len) {
            int sc = 0;
            if (i + 4 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1)
                sc = 4;
            else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
                sc = 3;
            if (sc == 0) {
                i++;
                continue;
            }
            int type = buf[i + sc] & 31;
            if (type >= 1 && type <= 5) {
                seenVcl = true;
                trailingStart = -1;
            } else if (seenVcl && (type == 6 || type == 9 || type == 12)) {
                if (trailingStart < 0) trailingStart = i;
            } else {
                trailingStart = -1;
            }
            i += sc + 1;
        }
        return trailingStart > 0 ? trailingStart : len;
    }

    // The decoder can return older frames while we wait for an input buffer. Register
    // the new tag only once the buffer is available.
    long putSample(ByteBuffer buffer) throws IOException {
        if (size <= 0 || buffer == null || size > buffer.remaining() || pending.size() >= MAX_PENDING)
            throw new IOException("Decoder capacity exceeded");
        buffer.put(data, 0, size);
        return registerSample();
    }

    // Never publish a speculative picture until the guest submitted the
    // identical access unit. A queued picture has no guest token before this.
    long matchSample(byte[] queued) throws IOException {
        if (!aerial || size <= 0 || queued == null || !pending.isEmpty())
            throw new IOException("Unexpected Aerial sample");
        if (size != queued.length)
            throw new IOException("Aerial sample " + (submitted + 1) + ": expected " + queued.length + ", got " + size);
        for (int i = 0; i < size; i++)
            if (data[i] != queued[i]) throw new IOException("Aerial sample changed");
        return registerSample();
    }

    // Return the first VCL NAL header. Non-VCL prefixes don't describe
    // the picture. The low three bits are nuh_temporal_id_plus1.
    static int pictureHeader(ByteBuffer sample) throws IOException {
        for (int i = sample.position(); i + 5 <= sample.limit(); i++) {
            if (sample.get(i) != 0 || sample.get(i + 1) != 0 || sample.get(i + 2) != 1) continue;
            int first = sample.get(i + 3) & 255, second = sample.get(i + 4) & 255;
            int type = first >> 1 & 63;
            if ((first & 0x81) != 0 || (second & 0xf8) != 0 || (second & 7) == 0)
                throw new IOException("Bad HEVC layer header");
            if (type < 32) return first << 8 | second;
        }
        throw new IOException("No HEVC picture");
    }

    // The closing IDR in some Aerial movies carries the highest temporal
    // id. Decoders can then discard its lower-layer RADL pictures, leaving
    // the synchronous client waiting forever. Only adjust the decoder's
    // input copy. Keep the original bytes for matching the guest sample.
    static void normalizeIdr(ByteBuffer input) {
        for (int i = 0; i + 5 <= input.position(); i++) {
            if (input.get(i) != 0 || input.get(i + 1) != 0 || input.get(i + 2) != 1) continue;
            int type = input.get(i + 3) >> 1 & 63;
            if (type == 19 || type == 20) input.put(i + 4, (byte) 1);
        }
    }

    static int temporalLimit(ByteBuffer csd, int fps, int target) throws IOException {
        if (fps <= 0 || fps > 480 || target <= 0) throw new IOException("Bad Aerial frame rate");
        int layers = 0;
        for (int i = csd.position(); i + 6 <= csd.limit(); i++) {
            if (csd.get(i) == 0 && csd.get(i + 1) == 0 && csd.get(i + 2) == 1
                    && (csd.get(i + 3) & 0x7e) == 66) { // SPS
                layers = 1 + ((csd.get(i + 5) >> 1) & 7);
                break;
            }
        }
        if (layers < 1 || layers > 7) throw new IOException("Bad Aerial layer count");
        // The high-rate Aerial MOV uses a dyadic hierarchy. Keep whole
        // temporal layers, without assigning new times to any retained frame.
        while (fps > target && layers > 1 && (fps & 1) == 0) {
            fps /= 2;
            layers--;
        }
        if (fps > target) throw new IOException("Unsupported Aerial temporal hierarchy");
        return layers;
    }

    private long registerSample() {
        size = -1;
        long pts = ++submitted * 1000;
        pending.add(pts);
        return pts;
    }

    long submitted() { return submitted; }

    // 旧帧迟到时仍要等当前请求的帧，播放器可能在回调前不再送包。
    boolean awaitingLatest() { return pending.contains(submitted * 1000); }

    // A Mac client can wait for its only outstanding picture before sending
    // more input. Keep that reply open through transient TRY_AGAIN_LATERs.
    // A codec reordering B frames may actually need more input, so the wait
    // must end. Once the client has queued more pictures, allow pipelining
    // up to the lead limit. A negative timeout ends this reply.
    long hevcWaitUs(long elapsedMs, boolean tryAgain) {
        int depth = pending.size();
        long remaining = (depth == 1 ? 250 : 18) - elapsedMs;
        if (depth == 0 || remaining <= 0) return -1;
        if (depth > 1 && depth < 12) return tryAgain ? -1 : 0;
        return Math.min(remaining, 10) * 1000;
    }

    int takeTag(long pts) throws IOException {
        // B 帧可能改变输出顺序，按原时间戳找回 tag，禁止重复回传。
        if (!pending.remove(pts)) throw new IOException("Unmatched output timestamp");
        return (int) (pts / 1000);
    }

    void checkReply(boolean outputEos, boolean decodeOrder) throws IOException {
        // 按解码顺序出帧时，空回复会让等待回调的播放器和等下一包的线程相互等待。
        if (decodeOrder && size != 0 && awaitingLatest())
            throw new IOException("Timed out waiting for the current AVC picture");
        if (outputEos != (size == 0) || (outputEos && !pending.isEmpty()))
            throw new IOException("Incomplete video drain");
    }
}
