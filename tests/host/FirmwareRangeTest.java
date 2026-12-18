// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public final class FirmwareRangeTest {
    private static final long SIZE = 11000000000L;

    private static void retry(String header) throws IOException {
        try {
            FirmwareRange.sameArchive(header, SIZE, 50, 79);
            throw new AssertionError(header);
        } catch (IOException expected) { }
    }

    private static void badRange(long from, long to) throws IOException {
        try {
            FirmwareRange.requestHeader(from, to);
            throw new AssertionError("requestHeader accepted " + from + "-" + to);
        } catch (IllegalArgumentException expected) { }
        try {
            FirmwareRange.sameArchive("bytes 0-0/1", 1, from, to);
            throw new AssertionError("sameArchive accepted " + from + "-" + to);
        } catch (IllegalArgumentException expected) { }
    }

    private static void badTail(long size, int maxBytes) {
        try {
            FirmwareRange.tailStart(size, maxBytes);
            throw new AssertionError("tailStart accepted " + size + ", " + maxBytes);
        } catch (IllegalArgumentException expected) { }
    }

    private static void responseHeaders() throws IOException {
        String match = "bytes 50-79/11000000000";
        String other = "bytes 0-29/11000000000";
        Map<String, List<String>> fields = new HashMap<>();
        fields.put(null, Collections.singletonList("HTTP/1.1 206 Partial Content"));
        fields.put("ETag", Collections.singletonList("abc"));
        retry(FirmwareRange.singleContentRange(fields));
        fields.put("content-range", Collections.singletonList(match));
        if (!match.equals(FirmwareRange.singleContentRange(fields))) throw new AssertionError("single range");
        fields.put("content-range", Arrays.asList(other, match));
        retry(FirmwareRange.singleContentRange(fields));
        fields.put("content-range", Arrays.asList(match, match));
        retry(FirmwareRange.singleContentRange(fields));
        fields.put("content-range", Collections.singletonList(match));
        fields.put("Content-Range", Collections.singletonList(other));
        retry(FirmwareRange.singleContentRange(fields));
        fields.put("Content-Range", Collections.singletonList("bytes */5000000000"));
        if (!FirmwareRange.unsatisfiedSameArchive(FirmwareRange.singleContentRange(fields), SIZE))
            throw new AssertionError("ambiguous 416");
    }

    private static void ifRange() {
        Map<String, List<String>> fields = new HashMap<>();
        fields.put(null, Collections.singletonList("HTTP/1.1 206 Partial Content"));
        if (FirmwareRange.strongETag(fields) != null) throw new AssertionError("missing ETag");
        for (String tag : Arrays.asList("W/\"v1\"", "v1", "\"a\", \"b\"", "\"two words\"")) {
            fields.put("etag", Collections.singletonList(tag));
            if (FirmwareRange.strongETag(fields) != null) throw new AssertionError(tag);
        }
        for (String tag : Arrays.asList("\"\"", "\"v1\"", "\"a,b\"")) {
            fields.put("etag", Collections.singletonList(tag));
            if (!tag.equals(FirmwareRange.strongETag(fields))) throw new AssertionError(tag);
        }
        fields.put("ETag", Collections.singletonList("\"other\""));
        if (FirmwareRange.strongETag(fields) != null) throw new AssertionError("repeated ETag");
    }

    public static void main(String[] args) throws Exception {
        long tailFrom = FirmwareRange.tailStart(SIZE, 65536);
        if (tailFrom != 10999934464L
                || FirmwareRange.tailStart(1024, 65536) != 0L
                || FirmwareRange.tailStart(65536, 65536) != 0L)
            throw new AssertionError("tailStart");
        badTail(0, 65536);
        badTail(-1, 65536);
        badTail(SIZE, 0);
        badTail(SIZE, -1);

        if (!"bytes=10999934464-10999999999".equals(FirmwareRange.requestHeader(tailFrom, SIZE - 1))
                || !"bytes=0-0".equals(FirmwareRange.requestHeader(0, 0)))
            throw new AssertionError("requestHeader");
        badRange(-65536, -1);
        badRange(-1, 0);
        badRange(80, 79);

        if (!FirmwareRange.sameArchive("bytes 10999934464-10999999999/11000000000", SIZE, tailFrom, SIZE - 1)
                || !FirmwareRange.sameArchive("Bytes 50-79/*", SIZE, 50, 79)
                || !FirmwareRange.sameArchive("bytes 50-79/11000000000", SIZE, 50, 79)
                || FirmwareRange.sameArchive("bytes 50-79/12000000000", SIZE, 50, 79)
                || FirmwareRange.sameArchive("bytes 10999934464-10999950000/10999950001", SIZE, tailFrom, SIZE - 1))
            throw new AssertionError("archive length or range");
        responseHeaders();
        ifRange();
        retry(null);
        retry("bytes 0-29/*, bytes 50-79/*");
        retry("bytes 51-80/11000000000");
        retry("bytes 50-78/11000000000");
        retry("bytes 50-79/unknown");
        retry("bytes 50-79/99999999999999999999");

        if (FirmwareRange.unsatisfiedSameArchive("bytes */5000000000", SIZE)
                || FirmwareRange.unsatisfiedSameArchive("Bytes  */0", SIZE)
                || !FirmwareRange.unsatisfiedSameArchive("bytes */11000000000", SIZE)
                || !FirmwareRange.unsatisfiedSameArchive(null, SIZE)
                || !FirmwareRange.unsatisfiedSameArchive("", SIZE)
                || !FirmwareRange.unsatisfiedSameArchive("bytes */99999999999999999999", SIZE)
                || !FirmwareRange.unsatisfiedSameArchive("bytes 0-10/5000000000", SIZE))
            throw new AssertionError("unsatisfiedSameArchive");

        byte[] header = new byte[30];
        header[29] = 7;
        if (!Arrays.equals(header, FirmwareRange.metadata(new ByteArrayInputStream(header), 30)))
            throw new AssertionError("complete local header");
        try {
            FirmwareRange.metadata(new ByteArrayInputStream(header, 0, 29), 30);
            throw new AssertionError("truncated local header");
        } catch (EOFException expected) { }
        System.out.println("FirmwareRangeTest passed");
    }
}
