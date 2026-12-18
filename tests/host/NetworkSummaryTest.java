// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.file.Files;

public final class NetworkSummaryTest {
    private static void check(File file, String expected) {
        String actual = NetworkSummary.ipv4(file);
        if (!expected.equals(actual)) throw new AssertionError(expected + " != " + actual);
    }

    private static void write(File file, int... words) throws Exception {
        try (DataOutputStream out = new DataOutputStream(new FileOutputStream(file))) {
            for (int word : words) out.writeInt(word);
        }
    }

    public static void main(String[] args) throws Exception {
        File file = Files.createTempFile("network-v4", ".bin").toFile();
        try {
            check(file, "no IPv4 records");
            int address = 0xc0000201, mask = 0xfffffffc, gateway = 0xc0000202;
            // Three equally sized snapshots. A zero gateway alone says nothing
            // about whether the network has a default route.
            write(file, address, mask, 0, 0);
            check(file, "none");
            write(file, address, mask, 0, 1);
            check(file, "direct");
            write(file, address, mask, gateway, 1);
            check(file, "via gateway");
            write(file, address, mask, gateway, 1, 0xc6336401, 0xffffff00, gateway, 1);
            check(file, "via gateway");
            // The upper 24 bits are the Linux interface index. The other
            // low bits describe the transport and cost, even without a route.
            write(file, address, mask, 0, 0x0707);  // Wi-Fi without cost information
            check(file, "direct");
            write(file, address, mask, gateway, 0x0727);
            check(file, "via gateway");
            write(file, address, mask, gateway, 0x076d);  // metered cellular
            check(file, "via gateway");
            write(file, address, mask, 0, 0xffffff2d);
            check(file, "direct");
            for (int flags : new int[]{0x20, 0x60, 0x0726, 0x076c, 0x80000000}) {
                write(file, address, mask, 0, flags);
                check(file, "none");
            }
            write(file, address, mask, gateway, 0x076c);
            check(file, "invalid record");
            write(file, address, mask, 0, 1, address);
            check(file, "invalid record");
            write(file, address, mask, gateway, 0);
            check(file, "invalid record");
            write(file, address, mask, 0, 2);
            check(file, "invalid record");
        } finally {
            Files.delete(file.toPath());
        }
        check(file, "unavailable");
        System.out.println("NetworkSummaryTest passed");
    }
}
