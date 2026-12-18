// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;

import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.UUID;

/** A logical controller. Keep intact pairs together before looking for matches
 * among free halves. Android reports no association between two Bluetooth IDs. */
final class GamepadPairing {
    static final int SLOTS = 4;
    private static int generation;

    // IDGD and its feedback share a slot word. Samples still use the bare index.
    static synchronized int nextFeedbackId(int index) { return ++generation << 8 | index; }

    static boolean sameSources(int before, int after) {
        int mouse = InputDevice.SOURCE_MOUSE | InputDevice.SOURCE_MOUSE_RELATIVE;
        return (before & ~mouse) == (after & ~mouse);
    }
    static final int NINTENDO = 0x057e;
    private static final int LEFT = 0x2006, RIGHT = 0x2007;

    static final class Device {
        final int id, vendor, product;
        final String name, descriptor;
        final InputDevice input;
        GamepadInput.Controls controls = new GamepadInput.Controls();

        Device(InputDevice d) {
            this(d, d.getId(), d.getVendorId(), d.getProductId(), d.getName(), d.getDescriptor());
        }

        Device(InputDevice input, int id, int vendor, int product, String name, String descriptor) {
            this.input = input;
            this.id = id;
            this.vendor = vendor;
            this.product = product;
            this.name = name;
            this.descriptor = descriptor;
        }

        private boolean same(Device other) {
            return id == other.id && vendor == other.vendor && product == other.product
                    && descriptor.equals(other.descriptor) && name.equals(other.name);
        }

        int side() { return side(vendor, product, name); }

        static int side(int vendor, int product, String name) {
            if (vendor == NINTENDO && (product == LEFT || product == RIGHT)) return product;
            if (product == 0 && (vendor == 0 || vendor == NINTENDO)) {
                if (name.equalsIgnoreCase("Joy-Con (L)")) return LEFT;
                if (name.equalsIgnoreCase("Joy-Con (R)")) return RIGHT;
            }
            return 0;
        }
    }

    Device first, right;  // first is always the left member of a pair
    String uuid;

    private GamepadPairing(Device a, Device b) {
        boolean swap = b != null && a.side() == RIGHT;
        first = swap ? b : a;
        right = swap ? a : b;
    }

    // Each half has a separate frame accumulator. A pulse or fade on the other
    // half must not cancel or restart this one's Android waveform.
    static int motors(int levels, boolean right) {
        return levels & (right ? 0xff00ff00 : 0x00ff00ff);
    }

    static int pulse(int pulse, boolean right) {
        return ((pulse & 0x100) != 0) == right ? pulse : 0;
    }

    // IDGD encodes the battery as percentage plus one, zero for unknown.
    static int battery(int left, int right) {
        return left == 0 || (right != 0 && right < left) ? right : left;
    }

    int vendor() { return right == null ? first.vendor : NINTENDO; }
    int product() { return right == null ? first.product : 0x200e; }
    String name() { return right == null ? first.name : "Joy-Con (L/R)"; }

    private static Device take(List<Device> pool, Device old) {
        for (int i = 0; i < pool.size(); i++) if (old.same(pool.get(i))) {
            Device next = pool.remove(i);
            next.controls = old.controls;
            return next;
        }
        return null;
    }

    private static Device mate(List<Device> pool, Device a) {
        int side = a.side();
        if (side == 0) return null;
        int other = side == LEFT ? RIGHT : LEFT;
        for (int i = 0; i < pool.size(); i++) if (pool.get(i).side() == other) return pool.remove(i);
        return null;
    }

    // Consume a fresh list in Android ID order. A survivor keeps its slot even
    // if its partner leaves. A fifth physical device can still complete a pair.
    static GamepadPairing[] assign(List<Device> pool, GamepadPairing[] previous) {
        GamepadPairing[] next = new GamepadPairing[SLOTS];
        if (previous != null) for (int i = 0; i < SLOTS; i++) {
            GamepadPairing old = previous[i];
            if (old == null) continue;
            Device a = take(pool, old.first), b = old.right == null ? null : take(pool, old.right);
            if (a == null && b == null) continue;
            if (a == null || (old.right != null && b == null)) {
                next[i] = new GamepadPairing(a == null ? b : a, null);
            } else {
                old.first = a;
                old.right = b;
                next[i] = old;
            }
        }
        for (int i = 0; i < SLOTS; i++) {
            GamepadPairing p = next[i];
            if (p == null || p.right != null || p.first.side() == 0) continue;
            Device b = null;
            // Two previously occupied slots can each lose the opposite half.
            for (int j = i + 1; j < SLOTS; j++) {
                GamepadPairing q = next[j];
                if (q != null && q.right == null && q.first.side() != 0 && q.first.side() != p.first.side()) {
                    b = q.first;
                    next[j] = null;
                    break;
                }
            }
            if (b == null) b = mate(pool, p.first);
            if (b != null) next[i] = new GamepadPairing(p.first, b);
        }
        for (int i = 0; i < SLOTS && !pool.isEmpty(); i++) if (next[i] == null) {
            Device a = pool.remove(0);
            next[i] = new GamepadPairing(a, mate(pool, a));
        }
        // Reserve all surviving UUIDs before assigning duplicate descriptors.
        for (GamepadPairing p : next) if (p != null && p.uuid == null) p.uuid = p.identity(next);
        return next;
    }

    private String identity(GamepadPairing[] slots) {
        String key = right == null ? "gamepad\0" + first.descriptor
                : "joy-con\0" + first.descriptor + "\0" + right.descriptor;
        for (int n = 0; ; n++) {
            String uuid = UUID.nameUUIDFromBytes((key + "\0" + n).getBytes(StandardCharsets.UTF_8)).toString();
            boolean used = false;
            for (GamepadPairing p : slots) if (p != null && uuid.equals(p.uuid)) used = true;
            if (!used) return uuid;
        }
    }
}
