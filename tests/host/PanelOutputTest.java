// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

/** Host JVM; no Android classes needed. */
public final class PanelOutputTest {
    private static final int MOUSE = 0x524D4449, KEY = 0x4B4B4449;
    private static final long START = 0x123456789ABCDEL;

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    private static void mouse(PanelOutput out, long time, int buttons) {
        out.mouse(time, MOUSE, 3, buttons, -1.5f, 2, 0, -1);
    }

    private static void timestamp(ByteBuffer b, long nanos) {
        check(b.getInt() == 0x4D544449 && b.getLong() == nanos && b.getLong() == 0, "wrong IDTM");
    }

    private static void report(ByteBuffer b, int buttons) {
        check(b.getInt() == MOUSE && b.getInt() == 3 && b.getInt() == buttons
                && b.getFloat() == -1.5f && b.getFloat() == 2 && b.getFloat() == 0
                && b.getFloat() == -1 && b.getInt() == 0, "misordered or corrupted IDMR");
    }

    private static ByteBuffer write(PanelOutput.Batch batch) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream() {
            @Override public void write(byte[] b, int offset, int length) {
                check(size() == 0, "batch split over multiple writes");
                super.write(b, offset, length);
            }
        };
        batch.writeTo(bytes);
        return ByteBuffer.wrap(bytes.toByteArray()).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static void burst() throws IOException {
        PanelOutput out = new PanelOutput();
        for (int i = 0; i < 200; ++i) mouse(out, START + i, i);
        check(out.size() == 400, "sensor backlog must count records, not writes");
        int i = 0, writes = 0;
        while (out.size() != 0) {
            PanelOutput.Batch batch = out.removeFirst();
            ByteBuffer b = write(batch);
            check(b.remaining() % 52 == 0, "timestamp split from sample");
            while (b.hasRemaining()) {
                timestamp(b, START + i);
                report(b, i++);
            }
            ++writes;
            out.recycle(batch);
        }
        check(i == 200 && writes < i, "burst was lost or not batched");

        // Reuse after a full batch: the time survives a write, its bytes do not.
        byte[] device = new byte[188];
        device[0] = 'I';
        device[187] = 7;
        out.add(device);
        out.sample(START + 199, KEY).putInt(1).putInt(7).putInt(4).putInt(0);
        mouse(out, 0, 0);
        ByteBuffer b = write(out.removeFirst());
        check(Arrays.equals(device, Arrays.copyOf(b.array(), 188)), "device order or padding");
        b.position(188);
        check(b.getInt() == KEY && b.getInt() == 1 && b.getInt() == 7 && b.getInt() == 4
                && b.getInt() == 0, "repeated timestamp or misplaced keyboard event");
        timestamp(b, 0);
        report(b, 0);
        check(!b.hasRemaining() && out.size() == 0, "stale bytes after reuse");
    }

    private static void stalledPointer() throws IOException {
        PanelOutput out = new PanelOutput();
        for (int i = 0; i < 4096; ++i) out.mouse(START + i, MOUSE, 2, 1, 1, -2, 0, 0);
        out.mouse(START + 4096, MOUSE, 2, 0, 0, 0, 0, 0);
        out.mouse(START + 4097, MOUSE, 2, 0, 3, 4, 0, 0);
        check(out.size() < 100, "motion backlog grew with poll rate");
        long time = 0;
        int distance = 0, releases = 0;
        while (out.size() != 0) {
            ByteBuffer b = write(out.removeFirst());
            while (b.hasRemaining()) {
                check(b.getInt() == 0x4D544449, "missing timestamp");
                long next = b.getLong();
                check(next > time && b.getLong() == 0, "timestamp went backwards");
                time = next;
                check(b.getInt() == MOUSE && b.getInt() == 2, "wrong device");
                int buttons = b.getInt();
                float x = b.getFloat(), y = b.getFloat();
                if (buttons == 1) {
                    distance += (int)x;
                    check(y == -2 * x && time == START + distance - 1, "lost travel or timestamp");
                } else if (++releases == 1) check(x == 0 && y == 0 && distance == 4096, "lost release");
                else check(x == 3 && y == 4, "movement crossed release");
                check(b.getLong() == 0 && b.getInt() == 0, "spurious scroll");
            }
        }
        check(releases == 2, "missing post-release sample");
    }

    private static void reconnect() throws IOException {
        PanelOutput out = new PanelOutput();
        mouse(out, 0, 1);
        PanelOutput.Batch inFlight = out.removeFirst();
        mouse(out, START, 2);
        out.clear();
        mouse(out, START, 4);
        ByteBuffer old = write(inFlight);
        report(old, 1);
        check(!old.hasRemaining(), "old write included another connection's data");
        out.recycle(inFlight);
        ByteBuffer current = write(out.removeFirst());
        timestamp(current, START);
        report(current, 4);
        check(!current.hasRemaining() && out.size() == 0, "queued input crossed a reconnect");
    }

    public static void main(String[] args) throws IOException {
        burst();
        stalledPointer();
        reconnect();
        System.out.println("PanelOutputTest: ok");
    }
}
