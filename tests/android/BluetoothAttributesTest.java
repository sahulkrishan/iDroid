// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;
import java.util.UUID;

public final class BluetoothAttributesTest {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    private static byte[] bytes(int... values) {
        byte[] p = new byte[values.length];
        for (int i = 0; i < p.length; i++) p[i] = (byte) values[i];
        return p;
    }

    private static void expect(byte[] actual, int... values) {
        if (!Arrays.equals(actual, bytes(values))) throw new AssertionError(Arrays.toString(actual));
    }

    private static void reconnect(UUID service, UUID id) {
        BluetoothAttributes.Declarations cache = new BluetoothAttributes.Declarations();
        Object first = new Object(), second = new Object();
        UUID other = new UUID(3, 4);
        BluetoothAttributes<Object> att = new BluetoothAttributes<>(cache);
        att.service(service);
        att.characteristic(other, 2, first);
        att.characteristic(id, 10, second);
        check(att.request(bytes(8,4,0,5,0,3,40))[0] == 9);

        // Adding a CCC moves the old value at 5 to 6. Reading 5 must
        // neither return declaration bytes nor authorize the shifted value.
        att = new BluetoothAttributes<>(cache);
        att.service(service);
        att.characteristic(other, 18, first);
        att.characteristic(id, 10, second);
        expect(att.request(bytes(10,5,0)), 1,10,5,0,18);
        expect(att.request(bytes(18,6,0,9)), 1,18,6,0,18);
        check(att.request(bytes(8,5,0,6,0,3,40))[0] == 9);
        check(att.request(bytes(10,5,0))[0] == 11);
        check(att.request(bytes(10,6,0)) == null && att.pending().target == second);

        cache = new BluetoothAttributes.Declarations();
        att = new BluetoothAttributes<>(cache);
        att.service(service);
        att.characteristic(id, 10, first);
        check(att.request(bytes(8,2,0,3,0,3,40))[0] == 9);
        att = new BluetoothAttributes<>(cache);
        att.service(service);
        att.characteristic(id, 10, first);
        att.characteristic(id, 10, second);
        expect(att.request(bytes(18,3,0,9)), 1,18,3,0,18);
        BluetoothAttributes<Object> single = new BluetoothAttributes<>(cache);
        single.service(service);
        single.characteristic(id, 10, second);
        expect(single.request(bytes(18,3,0,9)), 1,18,3,0,18);
        check(att.request(bytes(8,2,0,5,0,3,40))[0] == 9);
        check(att.request(bytes(18,3,0,9)) == null && att.pending().target == first);
        expect(att.complete(true, null), 19);
        expect(att.request(bytes(18,5,0,9)), 1,18,5,0,18);
        check(att.request(bytes(8,4,0,5,0,3,40))[0] == 9);
        check(att.request(bytes(18,5,0,9)) == null && att.pending().target == second);

        // Removing the first instance must not redirect its cached writes.
        att = new BluetoothAttributes<>(cache);
        att.service(service);
        att.characteristic(id, 10, second);
        expect(att.request(bytes(18,3,0,9)), 1,18,3,0,18);
        check(att.pending() == null);
        check(att.request(bytes(8,2,0,3,0,3,40))[0] == 9);
        check(att.request(bytes(18,3,0,9)) == null && att.pending().target == second);
    }

    public static void main(String[] args) {
        BluetoothAttributes.Declarations cache = new BluetoothAttributes.Declarations();
        BluetoothAttributes<Object> att = new BluetoothAttributes<>(cache);
        Object io = new Object(), updates = new Object();
        UUID service = UUID.fromString("0f0e0d0c-0b0a-0908-0706-050403020100");
        UUID characteristic = UUID.fromString("00002a19-0000-1000-8000-00805f9b34fb");
        reconnect(service, characteristic);
        check(BluetoothAttributes.custom(service));
        check(!BluetoothAttributes.custom(characteristic));
        check(!BluetoothAttributes.custom(UUID.fromString("12345678-0000-1000-8000-00805f9b34fb")));
        att.service(service);
        att.characteristic(characteristic, 0x0e, io);
        att.characteristic(new UUID(1, 2), 0x10, updates);
        expect(att.request(bytes(2, 247, 0)), 3, 23, 0);
        expect(att.request(bytes(16,1,0,255,255,0,40)), 17,20,1,0,6,0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
        expect(att.request(bytes(6,1,0,255,255,0,40,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15)), 7,1,0,6,0);
        expect(att.request(bytes(8,1,0,6,0,3,40)), 9,7,2,0,10,3,0,25,42);
        check(att.request(bytes(8,3,0,6,0,3,40)).length == 23);
        expect(att.request(bytes(8,5,0,6,0,3,40)), 1,8,5,0,10);
        expect(att.request(bytes(4,6,0,6,0)), 5,1,6,0,2,41);
        expect(att.request(bytes(10,5,0)), 1,10,5,0,2);
        expect(att.request(bytes(18,2,0,5)), 1,18,2,0,3);
        expect(att.request(bytes(18,6,0,2,0)), 1,18,6,0,19);
        check(att.request(bytes(10,3,0)) == null && att.pending().target == io);
        expect(att.complete(true, bytes(42)), 11,42);
        check(att.request(bytes(18,3,0,60)) == null && att.pending().target == io);
        expect(att.complete(false, null), 1,18,3,0,14);
        check(att.request(bytes(18,3,0,61)) == null && att.pending().target == io);
        expect(att.complete(true, null), 19);
        check(att.request(bytes(18,6,0,1,0)) == null && att.pending().target == updates);
        check(att.notification(updates, bytes(88)) == null);
        check(att.nextNotification() == null);
        expect(att.complete(false, null), 1,18,6,0,14);
        check(att.nextNotification() == null);
        check(att.request(bytes(18,6,0,1,0)) == null);
        byte[] early = bytes(91);
        check(att.notification(updates, early) == null);
        early[0] = 92;
        check(att.notification(updates, early) == null);
        check(att.nextNotification() == null);
        expect(att.complete(true, null), 19);
        expect(att.nextNotification(), 27,5,0,91);
        expect(att.nextNotification(), 27,5,0,92);
        check(att.nextNotification() == null);
        expect(att.request(bytes(10,6,0)), 11,1,0);
        expect(att.notification(updates, bytes(88)), 27,5,0,88);
        check(att.notification(io, bytes(88)) == null);
        check(att.notification(updates, new byte[21]) == null);
        check(att.request(bytes(18,6,0,0,0)) == null);
        expect(att.complete(true, null), 19);
        check(att.notification(updates, bytes(88)) == null);

        // A reconnect may skip discovery, but a new service at the same
        // handle must not receive a write meant for the previous service.
        BluetoothAttributes<Object> next = new BluetoothAttributes<>(cache);
        next.service(service);
        next.characteristic(characteristic, 10, io);
        check(next.request(bytes(10,3,0)) == null && next.pending().target == io);
        next = new BluetoothAttributes<>(cache);
        next.service(new UUID(12, 13));
        next.characteristic(characteristic, 10, updates);
        expect(next.request(bytes(18,3,0,55)), 1,18,3,0,18);
        check(next.pending() == null);
        expect(next.request(bytes(8,1,0,3,0,3,40)), 9,7,2,0,10,3,0,25,42);
        check(next.request(bytes(18,3,0,55)) == null && next.pending().target == updates);
        next = new BluetoothAttributes<>(cache);
        next.service(new UUID(12, 13));
        next.characteristic(new UUID(14, 15), 10, io);
        expect(next.request(bytes(10,3,0)), 1,10,3,0,18);

        for (int op = 0; op < 256; op++) {
            for (int n = 1; n <= 23; n++) {
                byte[] p = new byte[n];
                p[0] = (byte) op;
                byte[] reply = att.request(p);
                check(att.pending() == null && (reply == null || reply.length <= 23));
            }
        }
        System.out.println("BluetoothAttributesTest: ok");
    }
}
