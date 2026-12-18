// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.net.LocalSocket;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;

import java.io.Closeable;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;

/** Transport for one session's decoded NV12 or P010 images. */
final class VideoFrames implements Closeable {
    final int width, height;
    private final LocalSocket peer;
    private final DataInputStream input;
    private final AvcProtocol stream;
    private final int luma;
    private final byte[] claim = new byte[1];
    private ByteBuffer mapped, packed, reduced;
    private long device, inode;
    long direct;

    // Keep the source resolution for ordinary video, including export and thumbnails.
    // Aerial is display-only. A 2:3 reduction is useful only when both output axes
    // still cover the whole panel. Never negotiate scaling without the native path.
    VideoFrames(LocalSocket peer, DataInputStream input, AvcProtocol stream) {
        this.peer = peer;
        this.input = input;
        this.stream = stream;
        int w = stream.width, h = stream.height;
        if (stream.aerial && w % 48 == 0 && h % 6 == 0 && stream.panelWidth > 0 && stream.panelHeight > 0
                && w / 3 * 2 >= stream.panelWidth && h / 3 * 2 >= stream.panelHeight && DisplayLink.LOADED) {
            w = w / 3 * 2;
            h = h / 3 * 2;
        }
        width = w;
        height = h;
        luma = w * h * (stream.tenBit && !stream.aerial ? 2 : 1);
    }

    private static native ByteBuffer map(int fd, int length);
    private static native void unmap(ByteBuffer data);
    static native boolean reduce(ByteBuffer dst, ByteBuffer y, ByteBuffer u, ByteBuffer v, int width, int height);

    @Override public void close() {
        if (mapped != null) {
            unmap(mapped);
            mapped = null;
        }
    }

    // Received descriptors are not trusted. Verify the underlying object and
    // range on every frame. A mapping is kept alive only for this stream.
    private void check(FileDescriptor fd, long start, int offset) throws IOException, ErrnoException {
        StructStat st = Os.fstat(fd);
        if (!OsConstants.S_ISREG(st.st_mode) || st.st_uid != android.os.Process.myUid() || start < 0
                || offset < luma || offset > luma + 65536 || start + offset + luma / 2 > st.st_size)
            throw new IOException("Invalid video surface");
        if (mapped != null) {
            if (device != st.st_dev || inode != st.st_ino || mapped.capacity() != st.st_size)
                throw new IOException("Surface memory changed during playback");
            return;
        }
        try (ParcelFileDescriptor copy = ParcelFileDescriptor.dup(fd)) {
            String name = Os.readlink("/proc/self/fd/" + copy.getFd());
            if (!"/memfd:idroid-surfaces (deleted)".equals(name))
                throw new IOException("Invalid video surface storage");
            if (st.st_size <= Integer.MAX_VALUE && DisplayLink.LOADED) {
                mapped = map(copy.getFd(), (int) st.st_size);
                device = st.st_dev;
                inode = st.st_ino;
            }
        }
    }

    private void plane(FileDescriptor memory, ByteBuffer data, long offset) throws IOException, ErrnoException {
        if (memory != null && mapped != null) {
            mapped.position((int) offset);
            mapped.put(data);
            return;
        }
        while (data.hasRemaining()) {
            int n = memory == null ? Os.write(peer.getFileDescriptor(), data) : Os.pwrite(memory, data, offset);
            if (n <= 0) throw new IOException("Short video write");
            offset += n;
        }
    }

    // A camera-style interleaved Cb view can end one component short.
    // In that case cr is the parallel Cr view containing the final component.
    private void scale(ByteBuffer dst, ByteBuffer y, ByteBuffer uv, ByteBuffer cr) throws IOException {
        int w = stream.width, h = stream.height, size = w * h;
        if (cr != null && reduce(dst, y.slice(), uv.slice(), cr.slice(), w, h)) return;
        // Handle repacked (padded, planar or full-range) images too. The size
        // of the VT pool cannot change once the first picture has been sent.
        if (packed == null) packed = ByteBuffer.allocateDirect(size + size / 2);
        packed.clear();
        packed.put(y).put(uv);
        if (cr != null) packed.put(cr.get(cr.limit() - 1));
        packed.flip();
        ByteBuffer py = packed.slice();
        packed.position(size);
        ByteBuffer pu = packed.slice();
        packed.position(size + 1);
        if (!reduce(dst, py, pu, packed.slice(), w, h)) throw new IOException("Invalid Aerial image");
    }

    // The guest locks the pool buffer after receiving the tag. Send the
    // acknowledgement only after both planes have been written.
    void write(DataOutputStream out, int tag, ByteBuffer y, ByteBuffer uv, ByteBuffer cr)
            throws IOException, ErrnoException {
        out.writeInt(tag);
        int mode = stream.surfaces ? input.readUnsignedByte() : 0;
        FileDescriptor[] fds = stream.surfaces ? peer.getAncillaryFileDescriptors() : null;
        try {
            if (mode == 2) return; // replayed reference or do-not-output picture
            FileDescriptor memory = null;
            long start = 0;
            int offset = luma;
            if (mode != 0) {
                if (mode != 1 || fds == null || fds.length != 2 || !OsConstants.S_ISFIFO(Os.fstat(fds[0]).st_mode))
                    throw new IOException("Missing surface fence or memory");
                memory = fds[1];
                start = input.readInt();
                offset = input.readInt();
                check(memory, start, offset);
                // The kernel can reclaim the token before the first write.
                // Once claimed, hold the read end until all writes stop.
                if (Os.read(fds[0], claim, 0, 1) != 1 || claim[0] != 1)
                    throw new IOException("Cancelled surface write");
            }
            if (width != stream.width) {
                if (memory != null && mapped != null && offset == luma) {
                    mapped.position((int) start);
                    scale(mapped.slice(), y, uv, cr);
                } else {
                    if (reduced == null) reduced = ByteBuffer.allocateDirect(luma + luma / 2);
                    reduced.clear();
                    scale(reduced, y, uv, cr);
                    reduced.limit(luma);
                    plane(memory, reduced, start);
                    reduced.limit(reduced.capacity());
                    plane(memory, reduced, start + offset);
                }
            } else {
                int length = uv.remaining();
                plane(memory, y, start);
                plane(memory, uv, start + offset);
                if (cr != null) {
                    cr.position(cr.limit() - (luma / 2 - length));
                    plane(memory, cr, start + offset + length);
                }
            }
        } finally {
            if (fds != null) for (FileDescriptor fd : fds) Os.close(fd);
        }
        if (mode == 1) {
            out.writeInt(1);
            direct++;
        }
    }
}
