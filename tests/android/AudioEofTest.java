// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.File;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Run with a writable java.io.tmpdir and working audio output. All PCM is silent. */
public final class AudioEofTest {
    private static void burst(boolean eof) throws Exception {
        AudioLink link = new AudioLink();
        File path = File.createTempFile("audio", ".sock");
        if (!path.delete()) throw new AssertionError("cannot prepare socket path");
        try (LocalSocket listener = new LocalSocket(LocalSocket.SOCKET_STREAM)) {
            listener.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            LocalServerSocket server = new LocalServerSocket(listener.getFileDescriptor());
            link.start(null, path);
            StructPollfd poll = new StructPollfd();
            poll.fd = listener.getFileDescriptor();
            poll.events = (short) OsConstants.POLLIN;
            if (Os.poll(new StructPollfd[]{poll}, 3000) == 0) throw new AssertionError("no connection");
            try (LocalSocket peer = server.accept()) {
                OutputStream out = peer.getOutputStream();
                out.write(ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
                        .putInt(0x55414449).putInt(48000).putInt(2).putInt(16).array());
                out.write(new byte[1920]); // 10 ms
                long deadline = System.nanoTime() + 2_000_000_000L;
                while (link.outputLatencyMs() == 0 && System.nanoTime() < deadline) Thread.sleep(1);
                if (link.outputLatencyMs() == 0) throw new AssertionError("track did not start");
                long start = System.nanoTime();
                out.write(new byte[3840]); // another 20 ms, then either EOF or idle
                if (eof) peer.shutdownOutput();
                while (link.outputLatencyMs() != 0 && System.nanoTime() - start < 1_000_000_000L)
                    Thread.sleep(1);
                long ms = (System.nanoTime() - start) / 1_000_000L;
                if (ms < 20 || link.outputLatencyMs() != 0)
                    throw new AssertionError("drain took " + ms + " ms, eof=" + eof);
            }
        } finally {
            link.stop();
            path.delete();
        }
    }

    public static void main(String[] args) throws Exception {
        burst(true);
        burst(false);
        System.out.println("AudioEofTest passed");
    }
}
