// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.IOException;
import java.util.ArrayDeque;
import java.util.Arrays;

public final class BluetoothSinkTest implements BluetoothSink.Output {
    private final ArrayDeque<byte[]> replies = new ArrayDeque<>();
    private final BluetoothSink sink = new BluetoothSink(this);
    private int rate, samples, pauses;

    @Override public void send(byte[] pdu) { replies.add(pdu); }
    @Override public void pause() { ++pauses; }
    @Override public void play(int hz, short[] pcm, int count) {
        rate = hz;
        samples += count;
    }

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    private static byte[] bytes(int... values) {
        byte[] b = new byte[values.length];
        for (int i = 0; i < values.length; ++i) b[i] = (byte) values[i];
        return b;
    }

    private static byte[] packet(int cid, byte[] data) {
        byte[] result = Arrays.copyOf(bytes(data.length, data.length >> 8, cid, cid >> 8), data.length + 4);
        System.arraycopy(data, 0, result, 4, data.length);
        return result;
    }

    private void rejects(byte[] packet) {
        try {
            sink.receive(packet);
            throw new AssertionError();
        } catch (IOException expected) { }
    }

    private void send(int cid, int... data) throws IOException {
        sink.receive(packet(cid, bytes(data)));
    }

    private byte[] reply(int cid) {
        byte[] p = replies.remove();
        byte[] data = Arrays.copyOfRange(p, 4, p.length);
        check(Arrays.equals(p, packet(cid, data)));
        return data;
    }

    private void expect(int cid, int... data) {
        check(Arrays.equals(reply(cid), bytes(data)));
    }

    private void open(int local, int psm) throws IOException {
        int low = local + 1;
        send(1, 2,9,4,0, psm,0,low,1);
        expect(1, 3,9,8,0, local,0,low,1,0,0,0,0);
        byte[] cfg = reply(1);
        check(Arrays.equals(cfg, bytes(4,cfg[1],8,0, low,1,0,0,1,2,0xe8,3)));
        send(1, 4,10,8,0, local,0,0,0,1,2,0,3);
        expect(1, 5,10,6,0, low,1,0,0,0,0);
        rejects(packet(local, bytes(0,1)));
        send(1, 5,cfg[1],6,0, local,0,0,0,0,0);
    }

    private void discovery() throws IOException {
        rejects(bytes(2,0,1,0,3));
        rejects(new byte[1005]);
        rejects(packet(1, bytes(2,1,4,0,1,0)));
        rejects(packet(64, bytes(0)));
        send(1, 10,2,2,0,2,0);
        expect(1, 11,2,8,0,2,0,0,0,0,0,0,0);
        send(1, 2,4,4,0, 0x17,0,64,1);
        expect(1, 3,4,8,0, 0,0,64,1,2,0,0,0);
        open(64, 1);
        send(64, 2,0,5,0,8, 0x35,3,0x19,1,0,0,20,0);
        expect(321, 3,0,5,0,9, 0,1,0,1,0,1,0,1,0);
        send(64, 2,0,6,0,8, 0x35,3,0x19,0x12,0,0,20,0);
        expect(321, 3,0,6,0,5, 0,0,0,0,0);
        send(64, 4,0,7,0,14, 0,1,0,1,3,0, 0x35,5,10,0,0,255,255,0);
        byte[] record = reply(321);
        check(record[0] == 5 && record[2] == 7 && record[4] == record.length - 5
                && record[6] == record.length - 8 && record[7] == 0x35 && record[8] == record.length - 10);
        send(1, 6,11,4,0, 64,0,65,1);
        expect(1, 7,11,4,0, 64,0,65,1);
        rejects(packet(64, bytes(1)));
    }

    // Deterministic scale factors and compressed bits. Tail samples
    // independently checked with FFmpeg's SBC decoder (16-bit PCM).
    private static byte[] frame(boolean joint) {
        byte[] header = bytes(0x9c, joint ? 0xbd : 0xf9, 32, joint ? 104 : 17,
                0x82,0x87,0x54,0x31,0x21,0x98,0x32,0x10,0x21);
        int offset = joint ? 13 : 12;
        byte[] frame = Arrays.copyOf(header, offset + 64);
        if (!joint) System.arraycopy(header, 5, frame, 4, 8);
        for (int i = 0; i < 64; ++i) frame[offset + i] = (byte) (i * 17 + 3);
        return frame;
    }

    private static void decode(boolean joint, int... tail) {
        BluetoothSbc d = new BluetoothSbc(joint ? 44100 : 48000, joint, 2, 53);
        byte[] frame = frame(joint);
        short[] pcm = new short[256];
        check(d.decode(Arrays.copyOf(frame, frame.length - 1), 0, pcm, 0) == -1);
        frame[3] ^= 1;
        check(d.decode(frame, 0, pcm, 0) == -1);
        frame[3] ^= 1;
        check(d.decode(frame, 0, pcm, 0) == frame.length);
        for (int i = 0; i < tail.length; ++i)
            check(Math.abs(pcm[256 - tail.length + i] - tail[i]) <= 3);
    }

    private void stream() throws IOException {
        open(65, 25);
        send(65, 0x10,1);
        expect(322, 0x12,1,4,8);
        send(65, 0x20,12,4);
        expect(322, 0x22,12,1,0,7,6,0,0,0x33,0x15,2,53);
        send(65, 0x30,3,4,8, 1,0,7,6,0,0,0x21,0x15,2,54);
        expect(322, 0x33,3,7,0x29);
        send(65, 0x40,3,4,8, 1,0,7,6,0,0,0x21,0x15,2,53);
        expect(322, 0x42,3);
        send(65, 0x50,6,4);
        expect(322, 0x52,6);
        send(65, 0x60,7,4);
        expect(322, 0x63,7,4,0x31);
        open(66, 25);
        byte[] frame = frame(true);
        byte[] data = new byte[13 + frame.length * 2];
        data[0] = (byte) 0x80;
        data[12] = 2;
        for (int i = 0; i < 2; ++i) System.arraycopy(frame, 0, data, 13 + i * frame.length, frame.length);
        rejects(packet(66, data));
        send(65, 0x70,7,4);
        expect(322, 0x72,7);
        sink.receive(packet(66, data));
        check(samples == 512 && rate == 44100);
        data[12] = 1;
        rejects(packet(66, data));
        data[12] = (byte) 0x82;
        rejects(packet(66, data));
        send(65, 0x80,9,4);
        expect(322, 0x82,9);
        data[12] = 2;
        rejects(packet(66, data));
        check(samples == 512 && pauses == 1);
        send(65, 0x90,8,4);
        expect(322, 0x92,8);
        check(replies.isEmpty());
    }

    public static void main(String[] args) throws IOException {
        decode(true, -517,871,-272,1055,-86,1209,-1,1315,34,1373);
        decode(false, 120,-476,356,-368,532,-303,606,-279,631,-292);
        BluetoothSinkTest test = new BluetoothSinkTest();
        test.discovery();
        test.stream();
        System.out.println("BluetoothSinkTest: ok");
    }
}
