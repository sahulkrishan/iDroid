// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

/** Video packet framing, levels and decoder bookkeeping. No Android runtime or hardware required. */
public final class AvcProtocolTest {
    private static final byte[] IDR = {0, 0, 0, 1, 0x65, 9};
    private static final byte[] SLICE = {0, 0, 1, 0x41, 8};

    private static ByteBuffer header() {
        return ByteBuffer.allocate(1024).putInt(0x49415631).putInt(320).putInt(192)
                .putInt(2).putShort((short) 0x6742).putInt(2).putShort((short) 0x6801);
    }

    private static AvcProtocol open(ByteBuffer data) throws IOException {
        return open(data, false);
    }

    private static AvcProtocol open(ByteBuffer data, boolean aerialReady) throws IOException {
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(data.array(), 0, data.position()));
        return new AvcProtocol(in, in.readInt(), aerialReady);
    }

    private static void sample(ByteBuffer data, int tag, byte[] unit) {
        data.putInt(unit.length).putInt(tag).put(unit);
    }

    private static void submit(AvcProtocol stream, int tag, byte[] expected) throws IOException {
        ByteBuffer bytes = ByteBuffer.allocate(expected.length);
        if (stream.readSample() != expected.length || stream.putSample(bytes) != tag * 1000L ||
                !Arrays.equals(bytes.array(), expected)) throw new AssertionError("sample " + tag);
    }

    private interface Operation { void run() throws IOException; }

    // Distinguish a rejected length from reading past the end of a short test packet.
    private static void reject(String name, Class<? extends IOException> type, Operation operation) {
        try {
            operation.run();
            throw new AssertionError("accepted " + name);
        } catch (IOException e) {
            if (e.getClass() != type) throw new AssertionError(name, e);
        }
    }

    private static void videoRange() throws IOException {
        AvcProtocol stream = open(header().putInt(4, 32).putInt(8, 32));
        int chroma = stream.width * stream.height;
        byte[] pixels = new byte[chroma * 3 / 2];
        // Exercise every input level in Y, Cb and Cr, including neutral chroma.
        for (int i = 0; i < chroma; i++) pixels[i] = (byte) i;
        for (int i = 0; i < 256; i++) {
            pixels[chroma + 2 * i] = (byte) i;
            pixels[chroma + 2 * i + 1] = (byte) (255 - i);
        }
        byte[] original = pixels.clone();
        stream.toVideoRange(pixels, false);
        if (!Arrays.equals(pixels, original)) throw new AssertionError("rescaled video range");
        stream.toVideoRange(pixels, true);
        for (int i = 0; i < pixels.length; i++) {
            int span = i < chroma ? 219 : 224;
            long expected = 16 + Math.round((original[i] & 255) * span / 255.0);
            if ((pixels[i] & 255) != expected) throw new AssertionError("420v level at " + i);
        }
    }

    // x265 testsrc2 at 322x194: coded dimensions include a conformance window.
    private static final String SPS8 = "42010101600000030090000003000003003ca00a480c9c926595924932bc05a02000000300200000030321";
    private static final String SPS10 = "42010102200000030090000003000003003ca00a480c9c9236595924932bc05a020000030002000003003210";

    private static byte[] hex(String s) {
        byte[] b = new byte[s.length() / 2];
        for (int i = 0; i < b.length; i++) b[i] = (byte) Integer.parseInt(s.substring(i * 2, i * 2 + 2), 16);
        return b;
    }

    private static ByteBuffer hevc(String sps) {
        ByteBuffer data = ByteBuffer.allocate(1024).putInt(0x49485631).putInt(322).putInt(194);
        for (String nal : new String[]{"40010c", sps, "4401c172b46240"}) data.putInt(nal.length() / 2).put(hex(nal));
        return data;
    }

    private static void hevc() throws IOException {
        byte[] idr = hex("000000012601ab");
        ByteBuffer data = hevc(SPS8);
        sample(data, 1, idr);
        AvcProtocol stream = open(data.putInt(0));
        byte[] config = hex("0000000140010c00000001" + SPS8 + "000000014401c172b46240");
        if (!stream.hevc || stream.tenBit || !stream.csd0.equals(ByteBuffer.wrap(config)))
            throw new AssertionError("HEVC Main configuration");
        submit(stream, 1, idr);
        if (stream.readSample() != 0 || stream.takeTag(1000) != 1) throw new AssertionError("HEVC EOS");
        stream.checkReply(true, false);
        reject("wrong VPS", IOException.class, () -> open(hevc(SPS8).put(16, (byte) 0x42)));
        reject("bad HEVC temporal ID", IOException.class, () -> open(hevc(SPS8).put(17, (byte) 0)));
        reject("short SPS", IOException.class, () -> open(hevc("420101")));
        reject("bad SPS escape", IOException.class, () -> open(hevc(SPS8.replace("00000300", "00000304"))));
        reject("wrong HEVC dimensions", IOException.class, () -> open(hevc(SPS10).putInt(8, 192)));
        reject("4:2:2", IOException.class, () -> open(hevc("4201010408000003009d0800000300003cb00a480c9c93b6")));
        reject("12-bit", IOException.class, () -> open(hevc("420101040800000300998800000300003ca00a480c9c9214a5")));
        reject("short HEVC NAL", IOException.class, () -> open(hevc(SPS8).putInt(5).putInt(1).put(IDR)).readSample());
    }

    private static void hevcReplies() throws IOException {
        byte[] idr = hex("000000012601ab");
        ByteBuffer requests = hevc(SPS8);
        for (int tag = 1; tag <= 14; tag++) sample(requests, tag, idr);
        AvcProtocol stream = open(requests.putInt(0));

        // A one-at-a-time client. The codec reports TRY_AGAIN_LATER several
        // times before a picture becomes available, without another request.
        for (int tag = 1; tag <= 2; tag++) {
            submit(stream, tag, idr);
            long readyMs = tag == 1 ? 43 : 24;
            long now = 0;
            while (now < readyMs) {
                long waitUs = stream.hevcWaitUs(now, now != 0);
                if (waitUs < 1000) throw new AssertionError("premature empty HEVC reply");
                now += waitUs / 1000;
            }
            if (stream.takeTag(tag * 1000L) != tag || stream.hevcWaitUs(now, false) >= 0)
                throw new AssertionError("completed HEVC picture");
            stream.checkReply(false, false);
        }

        // Reordered stream. The first picture needs more input. Permit the
        // next request after the deadline, then fill the pipeline without
        // a per-sample wait until it reaches the lead limit.
        submit(stream, 3, idr);
        if (stream.hevcWaitUs(250, true) >= 0) throw new AssertionError("unbounded HEVC wait");
        for (int tag = 4; tag <= 13; tag++) {
            submit(stream, tag, idr);
            if (stream.hevcWaitUs(0, false) != 0 || stream.hevcWaitUs(0, true) >= 0)
                throw new AssertionError("HEVC pipeline stalled");
        }
        submit(stream, 14, idr);
        if (stream.hevcWaitUs(0, false) <= 0 || stream.hevcWaitUs(18, true) >= 0)
            throw new AssertionError("HEVC lead limit");
        if (stream.takeTag(4000) != 4 || stream.readSample() != 0) throw new AssertionError("HEVC drain");
        reject("missing HEVC pictures", IOException.class, () -> stream.checkReply(true, false));
        for (int tag = 3; tag <= 14; tag++) if (tag != 4) stream.takeTag(tag * 1000L);
        stream.checkReply(true, false);
    }

    private static void p010() throws IOException {
        AvcProtocol stream = open(hevc(SPS10));
        if (!stream.hevc || !stream.tenBit) throw new AssertionError("HEVC Main 10");
        int w = stream.width, h = stream.height, pitch = 2 * w + 28;
        int luma = w * h, start = 8, uv = start + pitch * h;
        ByteBuffer source = ByteBuffer.allocate(uv + (h / 2 - 1) * pitch + 2 * w).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < luma * 3 / 2; i++)
            source.putShort(start + (i / w) * pitch + (i % w) * 2, (short) (i << 6));
        ByteBuffer y = source.duplicate(), u = source.duplicate(), v = source.duplicate();
        y.position(start);
        u.position(uv);
        u.limit(source.capacity() - 2); // last Cr only accessible in its own view
        v.position(uv + 2);
        byte[] pixels = new byte[3 * luma];
        reject("short stride", IOException.class, () -> stream.packP010(pixels, y, 1, u, pitch, v, pitch));
        stream.packP010(pixels, y, pitch, u, pitch, v, pitch);
        ByteBuffer packed = ByteBuffer.wrap(pixels).order(ByteOrder.LITTLE_ENDIAN);
        for (boolean fullRange : new boolean[]{false, true}) {
            stream.toVideoRange(pixels, fullRange);
            for (int i = 0; i < pixels.length / 2; i++) {
                int level = i & 1023;
                if (fullRange) level = 64 + (int) Math.round(level * (i < luma ? 876 : 896) / 1023.0);
                if (packed.getShort(2 * i) != (short) (level << 6)) throw new AssertionError("x420 sample " + i);
            }
        }
    }

    private static ByteBuffer shortView(ByteBuffer plane) {
        ByteBuffer copy = plane.duplicate();
        copy.limit(copy.limit() - 1);
        return copy;
    }

    private static void croppedP010() throws IOException {
        AvcProtocol stream = open(hevc(SPS10));
        int row = stream.width * 2, h = stream.height, top = 4, left = 6;
        int yPitch = row + 32, uvPitch = row + 64;
        int yStart = top * yPitch + left * 2, uvStart = (top / 2) * uvPitch + (left / 2) * 4;
        ByteBuffer luma = ByteBuffer.allocateDirect(yStart + (h - 1) * yPitch + row);
        ByteBuffer chroma = ByteBuffer.allocateDirect(uvStart + (h / 2 - 1) * uvPitch + row);
        byte[] expected = new byte[row * (h + h / 2)];
        for (int i = 0; i < expected.length; i += 2) {
            expected[i] = (byte) (i << 5);
            expected[i + 1] = (byte) (i * 13 + i / row);
        }
        for (int i = 0; i < h; i++) {
            luma.position(yStart + i * yPitch);
            luma.put(expected, i * row, row);
        }
        for (int i = 0; i < h / 2; i++) {
            chroma.position(uvStart + i * uvPitch);
            chroma.put(expected, (h + i) * row, row);
        }
        // 模拟裁切后的只读平面。Cb 和 Cr 从同一交错行的不同偏移开始，末行没有填充。
        ByteBuffer y = luma.asReadOnlyBuffer(), u = chroma.asReadOnlyBuffer(), v = chroma.asReadOnlyBuffer();
        y.position(yStart);
        u.position(uvStart);
        u.limit(chroma.capacity() - 2);
        v.position(uvStart + 2);
        byte[] dst = new byte[expected.length];
        reject("short Y", IOException.class, () -> stream.packP010(dst, shortView(y), yPitch, u, uvPitch, v, uvPitch));
        reject("short Cb", IOException.class, () -> stream.packP010(dst, y, yPitch, shortView(u), uvPitch, v, uvPitch));
        reject("short Cr", IOException.class, () -> stream.packP010(dst, y, yPitch, u, uvPitch, shortView(v), uvPitch));
        stream.packP010(dst, y, yPitch, u, uvPitch, v, uvPitch);
        if (!Arrays.equals(dst, expected)) throw new AssertionError("cropped interleaved P010");
    }

    private static ByteBuffer packet(int magic, String record) {
        return ByteBuffer.allocate(256).putInt(magic | 0x80000000).putInt(1280).putInt(720)
                .putInt(record.length() / 2).put(hex(record));
    }

    private static void packets() throws IOException {
        int vp9 = 0x49565039, av1 = 0x49414f31;
        for (boolean vp : new boolean[]{true, false}) {
            for (boolean ten : new boolean[]{false, true}) {
                String config = vp ? (ten ? "01000000021fa20202010000" : "01000000001f820202010000")
                        : (ten ? "81054c00" : "81050c00");
                byte[] picture = hex(vp ? "82498342" : "12000a0160");
                ByteBuffer data = packet(vp ? vp9 : av1, config);
                sample(data, 1, picture);
                AvcProtocol stream = open(data.putInt(0));
                if (stream.vp9 != vp || stream.av1 == vp || stream.tenBit != ten || !stream.surfaces
                        || (vp ? stream.csd0 != null : !ByteBuffer.wrap(hex(config)).equals(stream.csd0)))
                    throw new AssertionError("Packet codec configuration");
                submit(stream, 1, picture);
                if (stream.takeTag(1000) != 1 || stream.readSample() != 0) throw new AssertionError("packet tag");
                stream.checkReply(true, false);
            }
        }
        reject("truncated vpcC", IOException.class, () -> open(packet(vp9, "01000000")));
        reject("VP9 4:4:4", IOException.class, () -> open(packet(vp9, "01000000011f860202010000")));
        reject("AV1 12-bit", IOException.class, () -> open(packet(av1, "81056c00")));
        reject("AV1 version", IOException.class, () -> open(packet(av1, "82050c00")));
        ByteBuffer invalid = packet(av1, "");
        sample(invalid, 1, new byte[]{(byte) 0x80});
        reject("invalid OBU", IOException.class, () -> open(invalid).readSample());
    }

    private static void aerial() throws IOException {
        ByteBuffer layers = ByteBuffer.wrap(hex("0000000140010c000001420109"));
        if (AvcProtocol.temporalLimit(layers, 240, 30) != 2
                || AvcProtocol.temporalLimit(layers, 240, 60) != 3) throw new AssertionError("temporal limit");
        reject("non-scalable Aerial", IOException.class,
                () -> AvcProtocol.temporalLimit(open(hevc(SPS10)).csd0, 240, 30));
        byte[] terminal = hex("000001460180000000012605aa");
        ByteBuffer copy = ByteBuffer.allocateDirect(terminal.length);
        copy.put(terminal);
        if (AvcProtocol.pictureHeader(ByteBuffer.wrap(terminal)) != 0x2605) throw new AssertionError("IDR");
        AvcProtocol.normalizeIdr(copy);
        copy.flip();
        if (!copy.equals(ByteBuffer.wrap(hex("000001460180000000012601aa"))))
            throw new AssertionError("decoder-only reference");
        ByteBuffer sets = hevc(SPS10);
        ByteBuffer data = ByteBuffer.allocate(512).putInt(0x49485632).putInt(322).putInt(194)
                .putInt(320).putInt(180).put(sets.array(), 12, sets.position() - 12);
        sample(data, 1, terminal);
        reject("IHV2 without admission", IOException.class, () -> open(data));
        reject("IHV1 after Aerial admission", IOException.class, () -> open(sets, true));
        AvcProtocol stream = open(data, true);
        stream.readSample();
        reject("mismatched Aerial prediction", IOException.class, () -> stream.matchSample(new byte[terminal.length]));
        if (stream.matchSample(terminal) != 1000 || stream.takeTag(1000) != 1)
            throw new AssertionError("matched sample");
    }

    private static byte[] concat(byte[]... parts) {
        int total = 0;
        for (byte[] p : parts) total += p.length;
        byte[] out = new byte[total];
        int off = 0;
        for (byte[] p : parts) {
            System.arraycopy(p, 0, out, off, p.length);
            off += p.length;
        }
        return out;
    }

    private static void trailingNonVcl() throws IOException {
        byte[] sei = {0, 0, 0, 1, 0x06, 0x05, 0x04, 0x11, 0x22, 0x33, (byte) 0x80};
        byte[] filler = {0, 0, 0, 1, 0x0c, (byte) 0xff, (byte) 0x80};
        byte[] aud3 = {0, 0, 1, 0x09, 0x10};
        byte[] sps = {0, 0, 0, 1, 0x67, 0x42};

        // Leading SEI before IDR is legal per H.264 7.4.1.2.3 and must stay intact.
        byte[] leadingSei = concat(sei, IDR);
        // Trailing SEI after IDR (as seen in YouTube H.264 segments) must be stripped.
        byte[] trailingSei = concat(IDR, sei);
        // Multiple trailing non-VCL NALs (SEI + filler) and 3-byte start code AUD must be stripped.
        byte[] trailingMulti = concat(IDR, sei, filler);
        byte[] trailingAud3 = concat(IDR, aud3);
        // Multi-slice AU with SEI between two VCL slices must stay intact.
        byte[] midSei = concat(IDR, sei, IDR);
        // Non-suffix trailing SPS after SEI must not be truncated.
        byte[] trailingSps = concat(IDR, sei, sps);

        ByteBuffer data = header();
        sample(data, 1, leadingSei);
        sample(data, 2, trailingSei);
        sample(data, 3, trailingMulti);
        sample(data, 4, trailingAud3);
        sample(data, 5, midSei);
        sample(data, 6, trailingSps);
        AvcProtocol stream = open(data);

        submit(stream, 1, leadingSei);
        // For stripped samples, readSample() returns the truncated length and putSample() writes only the VCL prefix.
        if (stream.readSample() != IDR.length) throw new AssertionError("strip trailing SEI");
        ByteBuffer dst = ByteBuffer.allocate(IDR.length);
        if (stream.putSample(dst) != 2000 || !Arrays.equals(dst.array(), IDR))
            throw new AssertionError("trailing SEI payload");

        if (stream.readSample() != IDR.length) throw new AssertionError("strip trailing SEI+filler");
        dst = ByteBuffer.allocate(IDR.length);
        if (stream.putSample(dst) != 3000 || !Arrays.equals(dst.array(), IDR))
            throw new AssertionError("trailing SEI+filler payload");

        if (stream.readSample() != IDR.length) throw new AssertionError("strip 3-byte trailing AUD");
        dst = ByteBuffer.allocate(IDR.length);
        if (stream.putSample(dst) != 4000 || !Arrays.equals(dst.array(), IDR))
            throw new AssertionError("trailing AUD payload");

        submit(stream, 5, midSei);
        submit(stream, 6, trailingSps);

        // HEVC suffix SEI (NAL type 40) after VCL is legal per H.265 and must remain untouched.
        byte[] hevcIdr = hex("000000012601ab");
        byte[] hevcSuffixSei = hex("00000001500180");
        byte[] hevcSample = concat(hevcIdr, hevcSuffixSei);
        ByteBuffer hdata = hevc(SPS8);
        sample(hdata, 1, hevcSample);
        AvcProtocol hstream = open(hdata);
        submit(hstream, 1, hevcSample);
    }

    public static void main(String[] args) throws IOException {
        // AVC is independent. Main alone cannot guarantee Main 10 before the SPS arrives.
        int[] masks = {0x80, 0x81, 0x80, 0x81, 0x80, 0x81, 0x82, 0x83};
        for (int i = 0; i < masks.length; i++)
            if (AvcProtocol.admission((i & 1) != 0, (i & 2) != 0, (i & 4) != 0) != masks[i])
                throw new AssertionError("decoder admission " + i);
        videoRange();
        hevc();
        hevcReplies();
        packets();
        aerial();
        p010();
        croppedP010();
        trailingNonVcl();
        ByteBuffer data = header();
        sample(data, 1, IDR);
        sample(data, 2, SLICE);
        sample(data, 3, SLICE);
        AvcProtocol stream = open(data.putInt(0));
        if (stream.width != 320 || stream.height != 192 ||
                !stream.sps.equals(ByteBuffer.wrap(new byte[]{0, 0, 0, 1, 0x67, 0x42})) ||
                !stream.pps.equals(ByteBuffer.wrap(new byte[]{0, 0, 0, 1, 0x68, 1})))
            throw new AssertionError("AVC configuration");
        submit(stream, 1, IDR);
        stream.checkReply(false, false); // presentation order may wait for more input
        reject("decode order timeout", IOException.class, () -> stream.checkReply(false, true));
        submit(stream, 2, SLICE);
        submit(stream, 3, SLICE);
        reject("early EOS", IOException.class, () -> stream.checkReply(true, false));
        reject("fractional tag", IOException.class, () -> stream.takeTag(1001));
        reject("unknown tag", IOException.class, () -> stream.takeTag(4000));
        if (stream.takeTag(1000) != 1 || !stream.awaitingLatest()) throw new AssertionError("late picture");
        reject("late output is not current", IOException.class, () -> stream.checkReply(false, true));
        if (stream.takeTag(3000) != 3 || stream.awaitingLatest()) throw new AssertionError("latest picture");
        stream.checkReply(false, true);
        reject("duplicate output", IOException.class, () -> stream.takeTag(3000));
        if (stream.readSample() != 0) throw new AssertionError("drain request");
        reject("missing EOS", IOException.class, () -> stream.checkReply(false, false));
        reject("missing frame", IOException.class, () -> stream.checkReply(true, true));
        if (stream.takeTag(2000) != 2) throw new AssertionError("delayed frame");
        stream.checkReply(true, true);
        reject("sample after drain", IOException.class, stream::readSample);

        reject("magic", IOException.class, () -> open(header().putInt(0, 0)));
        reject("odd width", IOException.class, () -> open(header().putInt(4, 319)));
        reject("odd height", IOException.class, () -> open(header().putInt(8, 193)));
        reject("huge width", IOException.class, () -> open(header().putInt(4, 1 << 30)));
        reject("long SPS", IOException.class, () -> open(header().putInt(12, 65536)));
        reject("wrong PPS", IOException.class, () -> open(header().put(22, (byte) 0x67)));
        reject("truncated PPS", EOFException.class, () -> open(header().putInt(18, 3)));
        reject("long sample", IOException.class, () -> open(header().putInt(4 * 1024 * 1024 + 1)).readSample());
        reject("unsigned size", IOException.class, () -> open(header().putInt(-1)).readSample());
        reject("truncated sample", EOFException.class, () -> open(header().putInt(5).putInt(1)).readSample());
        reject("wrong tag", IOException.class, () -> open(header().putInt(5).putInt(2)).readSample());
        reject("missing start code", IOException.class, () -> open(header().putInt(4).putInt(1).putInt(2)).readSample());
        ByteBuffer replay = header();
        sample(replay, 1, IDR);
        sample(replay, 1, SLICE);
        AvcProtocol repeated = open(replay);
        submit(repeated, 1, IDR);
        repeated.takeTag(1000);
        reject("reused input tag", IOException.class, repeated::readSample);

        ByteBuffer full = header();
        for (int i = 1; i <= 65; i++) sample(full, i, SLICE);
        AvcProtocol blocked = open(full);
        for (int i = 1; i <= 64; i++) submit(blocked, i, SLICE);
        reject("pending limit", IOException.class, () -> submit(blocked, 65, SLICE));
        System.out.println("AvcProtocol OK");
    }
}
