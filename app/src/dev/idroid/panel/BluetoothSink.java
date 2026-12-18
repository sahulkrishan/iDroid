// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.IOException;
import java.util.Arrays;

/**
 * One guest-facing A2DP sink for a verified Android media route. Basic
 * L2CAP and SDP (Core Vol 3 A/B), single-packet AVDTP and SBC (A2DP §4.3).
 * No HCI, service queries or compressed media are forwarded to the radio.
 */
final class BluetoothSink {
    interface Output {
        void send(byte[] pdu) throws IOException;
        void play(int rate, short[] samples, int count) throws IOException;
        void pause();
    }

    static final int MTU = 1000;
    private static final int SDP = 0x40, SIGNAL = 0x41, MEDIA = 0x42;
    private static final int SEID = 1 << 2;
    private final Output output;
    private final Channel[] channels = {new Channel(SDP), new Channel(SIGNAL), new Channel(MEDIA)};
    private int identifier;
    private byte[] configuration;
    private boolean opened, streaming;
    private int rate;
    private BluetoothSbc decoder;
    private final short[] pcm = new short[15 * 256];

    BluetoothSink(Output output) { this.output = output; }

    private static final class Channel {
        final int local;
        int remote, pending;
        boolean configured;

        Channel(int local) { this.local = local; }

        boolean ready() { return remote != 0 && configured && pending == 0; }
    }

    private static byte[] bytes(int... values) {
        byte[] result = new byte[values.length];
        for (int i = 0; i < values.length; ++i) result[i] = (byte) values[i];
        return result;
    }

    private static int le(byte[] b, int pos) { return (b[pos] & 255) | ((b[pos + 1] & 255) << 8); }
    private static int be(byte[] b, int pos) { return ((b[pos] & 255) << 8) | (b[pos + 1] & 255); }

    private static void require(boolean ok) throws IOException {
        if (!ok) throw new IOException("Invalid Bluetooth audio packet");
    }

    private static byte[] append(byte[] head, byte[] body) {
        byte[] result = Arrays.copyOf(head, head.length + body.length);
        System.arraycopy(body, 0, result, head.length, body.length);
        return result;
    }

    private void send(int cid, byte[] body) throws IOException {
        require(body.length <= 247);
        output.send(append(bytes(body.length, 0, cid, cid >> 8), body));
    }

    private void signal(int code, int id, byte[] params) throws IOException {
        send(1, append(bytes(code, id, params.length, 0), params));
    }

    private Channel channel(int local) throws IOException {
        require(local >= SDP && local <= MEDIA);
        return channels[local - SDP];
    }

    void receive(byte[] pdu) throws IOException {
        require(pdu.length >= 4 && pdu.length <= MTU + 4 && le(pdu, 0) == pdu.length - 4);
        int cid = le(pdu, 2);
        if (cid == 1) {
            int pos = 4;
            while (pos < pdu.length) {
                require(pos + 4 <= pdu.length);
                int end = pos + 4 + le(pdu, pos + 2);
                require(end <= pdu.length);
                command(pdu[pos] & 255, pdu[pos + 1] & 255, Arrays.copyOfRange(pdu, pos + 4, end));
                pos = end;
            }
            return;
        }
        Channel ch = channel(cid);
        require(ch.ready());
        if (cid == MEDIA) media(pdu);
        else {
            byte[] data = Arrays.copyOfRange(pdu, 4, pdu.length);
            send(ch.remote, cid == SDP ? service(data) : avdtp(data));
        }
    }

    private void connect(int id, int psm, int remote) throws IOException {
        int result = 0;
        Channel ch = channel(psm == 1 ? SDP : opened ? MEDIA : SIGNAL);
        if (psm != 1 && psm != 0x19) result = 2; // PSM not supported
        else if (remote < 0x40) result = 6;
        else {
            if (ch.remote != 0) result = 4;
            for (Channel other : channels) if (other.remote == remote) result = 7;
        }
        signal(3, id, bytes(result == 0 ? ch.local : 0, 0, remote, remote >> 8, result, 0, 0, 0));
        if (result != 0) return;
        ch.remote = remote;
        if (++identifier > 255) identifier = 1;
        ch.pending = identifier;
        signal(4, identifier, bytes(remote, remote >> 8, 0, 0, 1, 2, MTU, MTU >> 8));
    }

    private void command(int code, int id, byte[] p) throws IOException {
        require(id != 0);
        if (code == 10) { // Information Request. Basic mode only.
            require(p.length == 2);
            signal(11, id, le(p, 0) == 2 ? bytes(2,0,0,0,0,0,0,0) : bytes(p[0],p[1],1,0));
        } else if (code == 2) {
            require(p.length == 4);
            connect(id, le(p, 0), le(p, 2));
        } else if (code == 4 || code == 5 || code == 6) {
            require(p.length >= 4);
            Channel ch = channel(le(p, 0));
            require(ch.remote != 0);
            if (code == 4) { // Configure Request
                require(le(p, 2) == 0);
                for (int i = 4; i < p.length; ) {
                    require(i + 2 <= p.length);
                    int size = p[i + 1] & 255;
                    require(i + 2 + size <= p.length);
                    if (p[i] == 1) require(size == 2 && le(p, i + 2) >= 96);
                    else require(p[i] < 0 || (p[i] == 2 && size == 2));
                    i += 2 + size;
                }
                ch.configured = true;
                signal(5, id, bytes(ch.remote, ch.remote >> 8, 0,0,0,0));
            } else if (code == 5) {
                require(ch.pending == id && p.length >= 6 && le(p, 2) == 0 && le(p, 4) == 0);
                ch.pending = 0;
            } else {
                require(p.length == 4 && le(p, 2) == ch.remote);
                signal(7, id, p);
                if (ch.local != SDP) reset();
                ch.remote = ch.pending = 0;
                ch.configured = false;
            }
        } else if (code == 8 && p.length <= 44) signal(9, id, p);
        else if (code != 1) signal(1, id, bytes(0, 0));
    }

    // Record 0x10001: Audio Sink, AVDTP over L2CAP, Public Browse Group,
    // A2DP profile descriptor, service name and headphone feature.
    private static final byte[] RECORD = bytes(
            9,0,0, 10,0,1,0,1,
            9,0,1, 0x35,3, 0x19,0x11,0x0b,
            9,0,4, 0x35,16, 0x35,6, 0x19,1,0, 9,0,0x19, 0x35,6, 0x19,0,0x19, 9,1,3,
            9,0,5, 0x35,3, 0x19,0x10,2,
            9,0,9, 0x35,8, 0x35,6, 0x19,0x11,0x0d, 9,1,3,
            9,1,0, 0x25,10, 'A','u','d','i','o',' ','S','i','n','k',
            9,3,0x11, 9,0,1);

    // 24B156 searches for a 16-bit UUID, then reads the full attribute range.
    private byte[] service(byte[] p) throws IOException {
        require(p.length >= 5 && be(p, 3) == p.length - 5);
        byte[] body;
        int op;
        if (p[0] == 2 && p.length == 13 && p[5] == 0x35 && p[6] == 3 && p[7] == 0x19
                && be(p, 10) != 0 && p[12] == 0) {
            int uuid = be(p, 8);
            boolean hit = uuid == 0x100 || uuid == 0x110b || uuid == 0x110d || uuid == 0x19 || uuid == 0x1002;
            op = 3;
            body = hit ? bytes(0,1,0,1, 0,1,0,1, 0) : bytes(0,0,0,0,0);
        } else if (p[0] == 4 && p.length == 19 && be(p, 9) >= RECORD.length + 2
                && p[11] == 0x35 && p[12] == 5 && p[13] == 10
                && be(p, 14) == 0 && be(p, 16) == 0xffff && p[18] == 0) {
            if (be(p, 5) == 1 && be(p, 7) == 1) {
                op = 5;
                body = append(bytes(0, RECORD.length + 2, 0x35, RECORD.length), append(RECORD, bytes(0)));
            } else {
                op = 1;
                body = bytes(0,2);
            }
        } else {
            op = 1;
            body = bytes(0,3);
        }
        return append(bytes(op, p[1], p[2], 0, body.length), body);
    }

    private void reset() {
        output.pause();
        configuration = null;
        decoder = null;
        streaming = opened = false;
    }

    private static final byte[] CAPABILITIES = bytes(1,0, 7,6,0,0, 0x33,0x15,2,53);

    private byte[] avdtp(byte[] p) throws IOException {
        require(p.length >= 2 && (p[0] & 15) == 0 && (p[1] & 0xc0) == 0);
        int op = p[1];
        byte[] accept = bytes(p[0] | 2, op);
        if (op == 1 && p.length == 2) // Discover a single audio sink.
            return append(accept, bytes(SEID | (configuration == null ? 0 : 2), 8));
        if (p.length < 3 || p[2] != SEID) return bytes(p[0] | 3, op, 0x12);
        if ((op == 2 || op == 12) && p.length == 3) return append(accept, CAPABILITIES);
        if (op == 3 && configuration == null) {
            // Set Configuration: media transport and one SBC codec.
            if (p.length != 14 || (p[3] & 3) != 0 || (p[3] & 255) < 4 || (p[3] & 255) >= 252
                    || p[4] != 1 || p[5] != 0 || p[6] != 7 || p[7] != 6 || p[8] != 0 || p[9] != 0
                    || (p[10] != 0x21 && p[10] != 0x22 && p[10] != 0x11 && p[10] != 0x12)
                    || p[11] != 0x15 || p[12] < 2 || p[13] < p[12] || p[13] > 53)
                return bytes(p[0] | 3, op, 7, 0x29);
            configuration = Arrays.copyOfRange(p, 4, p.length);
            rate = (p[10] & 0x20) != 0 ? 44100 : 48000;
        } else if (op == 4 && configuration != null && p.length == 3) {
            return append(accept, configuration);
        } else if (op == 6 && configuration != null && !opened && p.length == 3) {
            opened = true;
        } else if (op == 7 && opened && !streaming && channel(MEDIA).ready() && p.length == 3) {
            decoder = new BluetoothSbc(rate, (configuration[6] & 1) != 0, configuration[8], configuration[9]);
            streaming = true;
        } else if (op == 9 && streaming && p.length == 3) {
            streaming = false;
            output.pause();
        } else if ((op == 10 || (op == 8 && opened)) && p.length == 3) {
            reset();
        } else if (op == 7 || op == 9) {
            return bytes(p[0] | 3, op, SEID, 0x31);
        } else return bytes(p[0] | 3, op, 0x31);
        return accept;
    }

    private void media(byte[] p) throws IOException {
        // Four-byte L2CAP header, plain RTP v2 and a whole number of SBC frames.
        require(streaming && p.length >= 17 && (p[4] & 255) == 0x80 && p[16] > 0 && p[16] <= 15);
        int pos = 17, count = 0;
        for (int i = 0; i < p[16]; ++i) {
            pos = decoder.decode(p, pos, pcm, count);
            require(pos >= 0);
            count += 256;
        }
        require(pos == p.length);
        output.play(rate, pcm, count);
    }
}
