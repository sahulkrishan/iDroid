// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;

/**
 * Aerial waits for the current picture. Returning delayed pictures after
 * another request can leave its display layer parked on the first frame.
 * Keep a short decode queue using the same open movie, then match each
 * compressed sample before giving its image to the requesting VT frame.
 */
final class AerialDecoder implements Closeable {
    private static final int WINDOW = 5;
    // The 26B131 Wallpaper client requests the 30 Hz substream (the
    // 60 Hz samples do not reach VideoToolbox). Ordinary video is uncapped.
    private static final int FRAME_RATE = 30;
    private final MediaExtractor extractor;
    final MediaCodec codec;
    final boolean semiPlanar;
    private final MediaFormat track;
    private final ByteBuffer sample = ByteBuffer.allocateDirect(AvcProtocol.MAX_SAMPLE);
    private final ArrayDeque<byte[]> queued = new ArrayDeque<>();
    private final int limit;
    private boolean end;

    // No filename is accepted from the wire. Only use a regular movie
    // already held open by this same-UID peer in the system wallpaper tree.
    private static FileInputStream movie(File home, int peer) throws IOException {
        File[] files = new File("/proc/" + peer + "/fd").listFiles();
        if (files == null) return null;
        String root = new File(home, "root/System/Library/Wallpapers").getCanonicalPath() + "/";
        File found = null;
        String movie = null;
        for (File fd : files) {
            try {
                String name = Os.readlink(fd.getPath());
                if (!name.startsWith(root) || !name.endsWith(".mov")) continue;
                if (found != null && !name.equals(movie)) return null;
                movie = name;
                found = fd;
            } catch (ErrnoException ignored) {
                // A different descriptor may have closed during enumeration.
            }
        }
        if (found == null) return null;
        ParcelFileDescriptor input = ParcelFileDescriptor.open(found, ParcelFileDescriptor.MODE_READ_ONLY);
        try {
            StructStat st = Os.fstat(input.getFileDescriptor());
            String name = Os.readlink("/proc/self/fd/" + input.getFd());
            if (OsConstants.S_ISREG(st.st_mode) && name.equals(movie))
                return new ParcelFileDescriptor.AutoCloseInputStream(input);
        } catch (ErrnoException ignored) {}
        input.close();
        return null;
    }

    static AerialDecoder open(File home, int peer) {
        if (Build.VERSION.SDK_INT < 33) return null;
        MediaExtractor source = null;
        MediaCodec decoder = null;
        try (FileInputStream file = movie(home, peer)) {
            if (file == null) return null;
            source = new MediaExtractor();
            source.setDataSource(file.getFD());
            if (source.getTrackCount() != 1) return null;
            MediaFormat track = source.getTrackFormat(0);
            String mime = MediaFormat.MIMETYPE_VIDEO_HEVC;
            // Only the SDR Aerial path negotiates 8-bit output for Main10.
            // HDR, full-range and unknown transfers retain the guest decoder.
            if (!mime.equals(track.getString(MediaFormat.KEY_MIME))
                    || track.getInteger(MediaFormat.KEY_COLOR_TRANSFER, 0) != MediaFormat.COLOR_TRANSFER_SDR_VIDEO
                    || track.getInteger(MediaFormat.KEY_COLOR_RANGE, 0) != MediaFormat.COLOR_RANGE_LIMITED
                    || track.getInteger(MediaFormat.KEY_COLOR_STANDARD, 0) != MediaFormat.COLOR_STANDARD_BT709
                    || track.getInteger(MediaFormat.KEY_FRAME_RATE, 0) <= 30) return null;
            // Decline before acknowledging IHA0 if the track cannot supply
            // the substream the guest requests.
            int limit = AvcProtocol.temporalLimit(track.getByteBuffer("csd-0"),
                    track.getInteger(MediaFormat.KEY_FRAME_RATE), FRAME_RATE);
            source.selectTrack(0);
            MediaFormat format = MediaFormat.createVideoFormat(mime, track.getInteger(MediaFormat.KEY_WIDTH),
                    track.getInteger(MediaFormat.KEY_HEIGHT));
            format.setByteBuffer("csd-0", track.getByteBuffer("csd-0").duplicate());
            format.setInteger(MediaFormat.KEY_PROFILE, track.getInteger(MediaFormat.KEY_PROFILE));
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            format.setInteger(MediaFormat.KEY_PRIORITY, 0);
            decoder = VideoDecoderLink.decoder(format, mime, false);
            format.setInteger(MediaFormat.KEY_OPERATING_RATE, FRAME_RATE);
            if (!VideoDecoderLink.startDecoder(decoder, format, true)) return null;
            AerialDecoder ready = new AerialDecoder(source, decoder, track, limit, VideoDecoderLink.isSemiPlanar(format));
            source = null;
            decoder = null;
            return ready;
        } catch (IOException | RuntimeException unsupported) {
            Log.w("iDroidVideo", "Aerial unavailable: " + unsupported);
            return null;
        } finally {
            if (source != null) source.release();
            if (decoder != null) decoder.release();
        }
    }

    private AerialDecoder(MediaExtractor extractor, MediaCodec codec, MediaFormat track, int limit, boolean semiPlanar) {
        this.extractor = extractor;
        this.codec = codec;
        this.track = track;
        this.limit = limit;
        this.semiPlanar = semiPlanar;
    }

    int configure(AvcProtocol stream) throws IOException {
        ByteBuffer csd = track.getByteBuffer("csd-0").duplicate();
        if (stream.width != track.getInteger(MediaFormat.KEY_WIDTH)
                || stream.height != track.getInteger(MediaFormat.KEY_HEIGHT)
                || csd.remaining() < stream.csd0.remaining()) throw new IOException("Aerial format changed");
        csd.limit(csd.position() + stream.csd0.remaining());
        if (!csd.equals(stream.csd0)) throw new IOException("Aerial parameter sets changed");
        return limit;
    }

    private void fill(long submitted, int target) throws IOException {
        while (!end && queued.size() < target) {
            long size = extractor.getSampleSize();
            if (size < 0) {
                end = true;
                break;
            }
            sample.clear();
            if (size < 6 || size > sample.capacity() || extractor.readSampleData(sample, 0) != size)
                throw new IOException("Invalid Aerial access unit");
            sample.position(0);
            sample.limit((int) size);
            int header = AvcProtocol.pictureHeader(sample);
            int type = header >> 9;
            boolean referenceOnly = (header & 7) > limit;
            if (referenceOnly && type != 19 && type != 20) {
                extractor.advance();
                continue;
            }
            // The codec may need an output buffer released before it gives us
            // more input. Leave the extractor on this sample for the next pass.
            int index = codec.dequeueInputBuffer(0);
            if (index < 0) break;
            ByteBuffer input = codec.getInputBuffer(index);
            if (input == null || input.remaining() < size) throw new IOException("Short Aerial input buffer");
            byte[] bytes = new byte[(int) size];
            sample.get(bytes);
            input.put(bytes);
            // AVFoundation filters the high-layer terminal IDR, but its
            // following RADL frames still need it. Timestamp 0 is reserved
            // for this decoder-only reference, never a guest frame token.
            if (referenceOnly) AvcProtocol.normalizeIdr(input);
            else queued.addLast(bytes);
            long time = referenceOnly ? 0 : (submitted + queued.size()) * 1000;
            codec.queueInputBuffer(index, 0, bytes.length, time, 0);
            extractor.advance();
        }
    }

    boolean trySubmit(AvcProtocol stream) throws IOException {
        if (queued.isEmpty()) {
            if (end) {
                extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
                end = false;
            }
            fill(stream.submitted(), 1);
            if (queued.isEmpty()) {
                if (end) throw new IOException("Missing Aerial sample");
                return false;
            }
        }
        stream.matchSample(queued.removeFirst());
        return true;
    }

    void readAhead(AvcProtocol stream) throws IOException {
        fill(stream.submitted(), WINDOW);
    }

    @Override public void close() {
        extractor.release();
        codec.release();
    }
}
