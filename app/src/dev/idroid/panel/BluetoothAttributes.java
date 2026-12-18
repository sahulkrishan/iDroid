// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;

/**
 * One ATT bearer for a foreground GATT client. Number Android's GATT objects
 * for discovery. Characteristic reads and writes go to the peripheral.
 * Bluetooth Core, Vol 3, Parts F (3.4) and G (3, 4).
 */
final class BluetoothAttributes<T> {
    static final int MTU = 23;
    static final int READ = 2, WRITE = 8, NOTIFY = 16;

    private static byte[] shortId(int id) {
        return new byte[]{(byte) id, (byte) (id >> 8)};
    }

    static boolean custom(UUID uuid) {
        // The Bluetooth base UUID expands both 16-bit and 32-bit assigned numbers.
        return uuid.getLeastSignificantBits() != 0x800000805f9b34fbL
                || (uuid.getMostSignificantBits() & 0xffffffffL) != 0x1000;
    }

    private static byte[] id(UUID uuid) {
        long hi = uuid.getMostSignificantBits(), lo = uuid.getLeastSignificantBits();
        if (!custom(uuid) && (hi >>> 48) == 0)
            return shortId((int) (hi >>> 32));
        return ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN).putLong(lo).putLong(hi).array();
    }

    static final class Attribute<T> {
        final int handle, properties;
        final byte[] type, value;
        final T target;
        int end;
        boolean configuration, subscribed, discovered;

        Attribute(int handle, byte[] type, byte[] value, T target, int properties) {
            this.handle = handle;
            this.type = type;
            this.value = value;
            this.target = target;
            this.properties = properties;
        }
    }

    private final ArrayList<Attribute<T>> rows = new ArrayList<>();
    private Attribute<T> service;
    private UUID serviceId;
    private final HashMap<Integer, List<UUID>> definitions = new HashMap<>();
    private final HashSet<List<UUID>> repeated = new HashSet<>();
    private final Declarations known;
    private final ArrayDeque<byte[]> early = new ArrayDeque<>();
    private Attribute<T> pending;
    private boolean write, subscribe;

    // 24B156 may skip discovery on reconnect. Never reinterpret a cached
    // value handle as another characteristic if the server changed its table.
    static final class Declarations {
        private final ConcurrentHashMap<Integer, List<UUID>> values = new ConcurrentHashMap<>();
    }

    BluetoothAttributes(Declarations known) {
        this.known = known;
    }

    boolean usable() { return !definitions.isEmpty(); }

    void service(UUID uuid) {
        serviceId = uuid;
        service = new Attribute<>(rows.size() + 1, shortId(0x2800), id(uuid), null, 0);
        rows.add(service);
        service.end = rows.size();
    }

    void characteristic(UUID uuid, int flags, T target) {
        int properties = flags & (READ | WRITE | NOTIFY);
        if (properties == 0) return;
        byte[] type = id(uuid);
        int handle = rows.size() + 2;
        List<UUID> definition = Arrays.asList(serviceId, uuid);
        if (definitions.containsValue(definition) && repeated.add(definition)) {
            // Invalidate a formerly unique instance even if the guest
            // never rediscovers either copy during this connection.
            known.values.replaceAll((key, old) -> old.equals(definition) ? Collections.emptyList() : old);
        }
        definitions.put(handle, definition);
        byte[] declaration = buffer(3 + type.length).put((byte) properties)
                .putShort((short) handle).put(type).array();
        rows.add(new Attribute<>(handle - 1, shortId(0x2803), declaration, null, 0));
        rows.add(new Attribute<>(handle, type, null, target, properties));
        if ((properties & NOTIFY) != 0) {
            Attribute<T> ccc = new Attribute<>(handle + 1, shortId(0x2902), null, target, 0);
            ccc.configuration = true;
            rows.add(ccc);
        }
        service.end = rows.size();
    }

    private static ByteBuffer buffer(int n) {
        return ByteBuffer.allocate(n).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static int word(byte[] p, int i) {
        return (p[i] & 255) | (p[i + 1] & 255) << 8;
    }

    private static byte[] error(int op, int handle, int reason) {
        return new byte[]{1, (byte) op, (byte) handle, (byte) (handle >> 8), (byte) reason};
    }

    private void discovered(Attribute<T> row) {
        // An explicit discovery can reassign a former value handle to a
        // service or declaration. A cached Read alone cannot do that.
        known.values.remove(row.handle);
        List<UUID> definition = definitions.get(row.handle + 1);
        if (definition == null) return;
        Attribute<T> value = rows.get(row.handle);
        value.discovered = true;
        // Repeated UUIDs have no stable ordinal. Trust each instance only
        // on this connection, even if just one survives the next reconnect.
        known.values.put(value.handle, repeated.contains(definition) ? Collections.emptyList() : definition);
    }

    // One result per response also works for 128-bit types at the default MTU.
    private byte[] discover(byte[] p, int op, int first) {
        if (p.length < 5 || (op == 4 ? p.length != 5
                : op == 6 ? p.length != 9 && p.length != 23 : p.length != 7 && p.length != 21))
            return error(op, 0, 4);
        int last = word(p, 3);
        if (first == 0 || first > last) return error(op, first, 1);
        int type = op == 4 ? 0 : word(p, 5);
        if (op == 16 && (p.length != 7 || (type != 0x2800 && type != 0x2801)))
            return error(op, first, 0x10);
        byte[] pattern = Arrays.copyOfRange(p, op == 6 ? 7 : 5, p.length);
        for (int i = first; i <= last && i <= rows.size(); i++) {
            Attribute<T> row = rows.get(i - 1);
            if (op == 4)
                return buffer(4 + row.type.length).put((byte) 5).put((byte) (row.type.length == 2 ? 1 : 2))
                        .putShort((short) i).put(row.type).array();
            if (op == 6) {
                if (type == 0x2800 && row.end != 0 && Arrays.equals(pattern, row.value))
                    return buffer(5).put((byte) 7).putShort((short) i).putShort((short) row.end).array();
                continue;
            }
            if (!Arrays.equals(pattern, row.type)) continue;
            if (row.value == null) return error(op, i, 6);
            discovered(row);
            int length = (op == 16 ? 4 : 2) + row.value.length;
            ByteBuffer out = buffer(2 + length).put((byte) (op + 1)).put((byte) length).putShort((short) i);
            if (op == 16) out.putShort((short) row.end);
            return out.put(row.value).array();
        }
        return error(op, first, 0x0a);
    }

    // A null reply with a pending attribute is an asynchronous operation.
    byte[] request(byte[] p) {
        if (p.length == 0 || p.length > MTU || pending != null) throw new IllegalArgumentException();
        int op = p[0] & 255;
        if ((op & 0x40) != 0 || op == 0x1e) return null;  // commands have no reply
        if (op == 2) return p.length == 3 && word(p, 1) >= MTU ? new byte[]{3, MTU, 0} : error(op, 0, 4);
        int handle = p.length >= 3 ? word(p, 1) : 0;
        if (op == 4 || op == 6 || op == 8 || op == 16) return discover(p, op, handle);
        if (op != 10 && op != 18) return error(op, 0, 6);
        if (p.length < 3 || (op == 10 && p.length != 3)) return error(op, 0, 4);
        if (handle == 0 || handle > rows.size()) return error(op, handle, 1);
        Attribute<T> row = rows.get(handle - 1);
        write = op == 18;
        if (row.value != null) {
            if (write) return error(op, handle, 3);
            if (known.values.containsKey(handle)) return error(op, handle, 0x12);
            discovered(row);
            return buffer(1 + row.value.length).put((byte) 11).put(row.value).array();
        }
        int valueHandle = row.configuration ? handle - 1 : handle;
        List<UUID> definition = definitions.get(valueHandle);
        if (!rows.get(valueHandle - 1).discovered
                && (repeated.contains(definition) || !definition.equals(known.values.get(valueHandle))))
            return error(op, handle, 0x12);  // Database Out Of Sync
        if (row.configuration) {
            if (!write) return new byte[]{11, (byte) (row.subscribed ? 1 : 0), 0};
            if (p.length != 5 || word(p, 3) > 1) return error(op, handle, 0x13);
            subscribe = p[3] == 1;
        } else if ((row.properties & (write ? WRITE : READ)) == 0) {
            return error(op, handle, write ? 3 : 2);
        }
        pending = row;
        return null;
    }

    Attribute<T> pending() { return pending; }

    byte[] complete(boolean success, byte[] value) {
        Attribute<T> row = pending;
        pending = null;
        if (!success) {
            early.clear();
            return error(write ? 18 : 10, row.handle, 14);
        }
        if (write) {
            if (row.configuration) row.subscribed = subscribe;
            return new byte[]{19};
        }
        if (value == null || value.length >= MTU) return error(10, row.handle, 13);
        return buffer(1 + value.length).put((byte) 11).put(value).array();
    }

    byte[] notification(T target, byte[] value) {
        if (value == null || value.length > MTU - 3) return null;
        for (Attribute<T> row : rows) {
            if (!row.configuration || target != row.target) continue;
            byte[] packet = buffer(3 + value.length).put((byte) 27)
                    .putShort((short) (row.handle - 1)).put(value).array();
            if (row.subscribed) return packet;
            // macOS can notify before Android acknowledges the CCC write.
            // CoreBluetooth needs the write response first.
            if (pending == row && subscribe) {
                if (early.size() >= 8) throw new IllegalStateException("notification overflow");
                early.addLast(packet);
            }
            break;
        }
        return null;
    }

    byte[] nextNotification() {
        return pending == null ? early.pollFirst() : null;
    }
}
