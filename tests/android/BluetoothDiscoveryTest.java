// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;

public final class BluetoothDiscoveryTest {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public static void main(String[] args) {
        BluetoothDiscovery taps = new BluetoothDiscovery();
        taps.input(100);
        BluetoothDiscovery.Request first = taps.request(120);
        taps.input(200);  // another touch during the 350 ms wait
        check(taps.reserve(first));
        check(!taps.reserve(first));
        check(taps.reserve(taps.request(490)));  // the second touch survived
        BluetoothDiscovery.Request idle = taps.request(500);
        taps.input(500);
        check(!idle.hasInput() && !taps.reserve(idle));  // no retroactive authorization
        BluetoothDiscovery.Request stale = taps.request(501);
        taps.pause();
        taps.input(510);
        check(!taps.reserve(stale));  // a pending scan cannot survive losing focus
        check(taps.reserve(taps.request(511)));

        BluetoothDiscovery power = new BluetoothDiscovery();
        power.input(123);
        BluetoothDiscovery.Request delayed = power.request(2124);
        power.input(2125);  // still focused when the power notice is read
        check(!delayed.hasInput());  // reconcile without a permission prompt
        check(power.request(2126).hasInput());

        BluetoothDiscovery d = new BluetoothDiscovery();
        check(!d.request(0).hasInput());
        check(!d.reserve(d.request(0)));  // boot
        d.input(123);
        check(!d.request(122).hasInput());
        check(d.request(123).hasInput() && d.request(2123).hasInput() && !d.request(2124).hasInput());
        check(!d.reserve(d.request(122)));  // already queued before the touch
        check(d.reserve(d.request(124)));
        check(!d.request(125).hasInput());
        check(!d.reserve(d.request(125)));
        d.input(5000);
        d.pause();
        check(!d.request(5001).hasInput());
        check(!d.reserve(d.request(5001)));
        d.input(6000);
        check(d.reserve(d.request(6001)));  // switch from Settings straight to an app
        d.input(10010);
        check(d.reserve(d.request(10011)));
        d.input(29000);
        check(!d.reserve(d.request(30123)));  // no fourth start within thirty seconds
        check(!d.reserve(d.request(30124)));  // that input was consumed
        d.input(30124);
        check(d.reserve(d.request(30124)));   // first slot recovered
        d.input(30125);
        check(!d.reserve(d.request(30125)));  // the other slots are still occupied
        d.input(36000);
        check(d.reserve(d.request(36001)));
        check(!d.reserve(d.request(60000)));  // idle reconfiguration
        d.input(60001);
        check(!d.reserve(d.request(62002)));
        d.input(63000);
        d.pause();
        check(!d.reserve(d.request(63001)));  // a gesture does not survive focus loss
        d.input(64000);
        check(d.reserve(d.request(64001)));
        check(!d.reserve(d.request(95000)));  // never auto-renew

        BluetoothDiscovery classic = new BluetoothDiscovery();
        for (int i = 0; i < 3; ++i) {
            classic.input(i);
            check(classic.consume(classic.request(i)));  // active headset, skip radio
            check(!classic.request(i).hasInput());      // idle repeat cannot reuse the gesture
        }
        classic.input(4);
        check(classic.consume(classic.request(4)) && classic.tryStart(5, () -> true));
        classic.input(6);
        check(classic.consume(classic.request(6)) && !classic.tryStart(7, () -> false));  // Android rejected
        for (int i = 8; i <= 9; ++i) {
            classic.input(i);
            check(classic.consume(classic.request(i)) && classic.tryStart(i, () -> true));
        }
        check(!classic.tryStart(30004, () -> { throw new AssertionError("radio started despite limit"); }));
        check(classic.tryStart(30005, () -> true));  // expiry measured from start time

        // A computer began pairing 42 s into a 45 s window. Both users
        // accepted 9 s later, after Android had stopped being discoverable.
        BluetoothDiscovery.BondWindow<String> window = new BluetoothDiscovery.BondWindow<>(45, 0);
        check(!window.matches("computer") && !window.start("computer", false, 41_000));
        check(window.start("computer", true, 42_000));
        check(window.remaining(51_000) == 36_000 && window.matches("computer"));
        check(!window.start("other", true, 53_000) && !window.matches("other"));
        check(window.remaining(87_000) == 0);  // another peer cannot renew the timeout
        window = new BluetoothDiscovery.BondWindow<>(120, 0);
        check(!window.start("late", true, 45_000));  // cap an unexpectedly long grant
        window = new BluetoothDiscovery.BondWindow<>(5, 100);
        check(!window.start("late", true, 5_100));
        window = new BluetoothDiscovery.BondWindow<>(45, 0);
        check(window.start("computer", true, 0));
        window.waitForGuest(20_000);
        check(window.remaining(49_999) == 1 && window.remaining(50_000) == 0);

        // Android bonds at 40 s and routes A2DP at 47 s, past the original
        // paging deadline but within the separate 12 s route window.
        window = new BluetoothDiscovery.BondWindow<>(45, 0);
        check(window.start("headset", true, 0));
        check(window.waitForRoute(40_000) == 52_000);
        check(window.matches("headset") && window.remaining(47_000) == 5_000);
        check(window.remaining(52_000) == 0);

        // A headset can reconnect after the computer's Classic ACL event,
        // either before BOND_BONDING or while iOS is asking for confirmation.
        window = new BluetoothDiscovery.BondWindow<>(45, 0);
        window.observeClassicLink("computer");
        window.observeClassicLink("headset");
        check(window.start("computer", true, 100));
        check(window.sawClassicLink("computer") && !window.sawClassicLink("headset"));
        window.waitForGuest(200);
        window.observeClassicLink("headset");
        check(window.sawClassicLink("computer") && !window.sawClassicLink("headset"));

        // A new window requires fresh evidence for its own peer.
        window = new BluetoothDiscovery.BondWindow<>(45, 0);
        window.observeClassicLink("headset");
        check(window.start("computer", true, 100) && !window.sawClassicLink("computer"));
        window.observeClassicLink("computer");
        check(window.sawClassicLink("computer"));

        byte[] address = {1,2,3,4,5,6};
        BluetoothDiscovery.Peers<String> peers = new BluetoothDiscovery.Peers<>();
        byte[] connect = {'G',1,2,3,4,5,6,1,0};
        byte[] peer = {1,2,3,4,5,6,1,1};
        peers.add(peer, "stale");
        check(peers.take(connect, 8, 1) == null);
        peers.begin(100);
        peers.add(new byte[]{1,2,3,4,5,6,1,0}, "beacon");
        check(peers.take(connect, 8, 102) == null);
        peers.add(peer, "computer");
        check(peers.take(connect, 7, 103) == null);
        check(peers.take(connect, 9, 103) == null);
        check(peers.take(new byte[]{'G',1,2,3,4,5,6,0}, 8, 103) == null);
        check(peers.take(new byte[]{'G',1,2,3,4,5,7,1}, 8, 104) == null);
        check("computer".equals(peers.take(connect, 8, 105)));
        peers.add(peer, "duplicate");
        check(peers.take(connect, 8, 106) == null);
        peers.begin(200);
        peers.add(peer, "old scan");
        peers.begin(300);
        check(peers.take(connect, 8, 301) == null);
        peers.add(peer, "expired");
        check(peers.take(connect, 8, 12_300) == null);
        peers.begin(13_000);
        peers.add(peer, "lost focus");
        peers.clear();
        check(peers.take(connect, 8, 13_001) == null);

        BluetoothDiscovery.AudioPeers<String> audio = new BluetoothDiscovery.AudioPeers<>();
        byte[] page = {'C',1,2,3,4,5,6};
        byte[] headset = BluetoothDiscovery.accessory(address, 0x240404, -30, "Headset");
        audio.input(1);
        audio.report(headset, "first", 2);
        check(audio.take(page, 3) == null);  // the tap that started the inquiry
        audio.input(4);
        check(audio.take(new byte[]{'C',6,5,4,3,2,1}, 5) == null);
        check(audio.take(new byte[]{'C',1,2,3,4,5,6,7}, 5) == null);
        check("first".equals(audio.take(page, 5)));
        check(audio.take(page, 6) == null);
        audio.report(BluetoothDiscovery.accessory(address, 0x38010c, -30, "Computer"), "other", 8);
        audio.input(9);
        check(audio.take(page, 10) == null);
        audio.report(headset, "second", 11);
        audio.input(12);
        check(audio.take(page, 2013) == null);  // expired interaction
        audio.input(45_010);
        check(audio.take(page, 45_011) == null);  // expired sighting
        audio.report(headset, "third", 45_012);
        audio.input(45_013);
        audio.clear();
        check(audio.take(page, 45_014) == null);
        audio.report(headset, "later", 50_000);
        audio.input(50_002);
        check(audio.take(page, 50_001) == null);  // input after the controller request
        audio.input(0);  // system dialog took focus
        check(audio.take(page, 50_003) == null);
        audio.input(50_004);
        check("later".equals(audio.take(page, 50_005)));
        check(!audio.recent(page, 50_006));
        audio.input(50_007);
        audio.report(headset, "previous", 50_008);
        audio.route(headset, 50_009);
        check(!audio.routed(page, 50_010)); // opening Settings is not selection
        audio.input(50_011);
        check(audio.routed(page, 50_012));
        check(!audio.routed(new byte[]{'C',6,5,4,3,2,1}, 50_012));
        check(audio.take(page, 50_012) == null); // cannot start a physical bond
        audio.input(95_009);
        check(!audio.routed(page, 95_009));
        audio.route(headset, 95_010);
        audio.input(95_011);
        audio.clear();
        check(!audio.routed(page, 95_012));

        byte[] ad = {2,1,6};
        check(Arrays.equals(BluetoothDiscovery.record(address, 1, true, -59, ad),
                new byte[]{1,2,3,4,5,6,1,1,-59,2,1,6}));
        check(BluetoothDiscovery.record(address, 0, false, 127, new byte[62]).length == 71);
        check(BluetoothDiscovery.record(address, 0, false, -50, new byte[63]) == null);
        check(BluetoothDiscovery.record(address, 0, false, -50, null) == null);
        check(BluetoothDiscovery.record(address, 0, false, 128, ad) == null);
        check(BluetoothDiscovery.record(address, 0, false, -128, ad) == null);
        check(BluetoothDiscovery.record(address, 255, false, -50, ad) == null);
        check(BluetoothDiscovery.record(new byte[5], 0, true, -50, ad) == null);
        check(BluetoothDiscovery.record(null, 0, false, -50, ad) == null);

        check(Arrays.equals(BluetoothDiscovery.accessory(address, 0x240418, -56, "音"),
                new byte[]{1,2,3,4,5,6,0x18,4,0x24,-56,(byte)0xe9,(byte)0x9f,(byte)0xb3}));
        check(BluetoothDiscovery.accessory(null, 0x540, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -128, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, 21, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, 127, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -127, "Keys") != null);
        check(BluetoothDiscovery.accessory(address, 0x1000540, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x541, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, null) == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, "   ") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, "a\0b") == null);
        String max = new String(new char[248]).replace('\0', 'a');
        check(BluetoothDiscovery.accessory(address, 0x540, -12, max).length == 258);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, max.substring(1) + "音") == null);
        check(Arrays.equals(BluetoothDiscovery.bond(address, 0x38010c, "机"),
                new byte[]{1,2,3,4,5,6,12,1,0x38,(byte)0xe6,(byte)0x9c,(byte)0xba}));
        check(BluetoothDiscovery.bond(address, 0x38010c, max).length == 257);
        check(BluetoothDiscovery.bond(address, 0x38010c, max + "x") == null);
        check(BluetoothDiscovery.bond(address, 0x38010c, "\t") == null);
        check(BluetoothDiscovery.bond(address, 0x38010c, null) == null);
        check(BluetoothDiscovery.bond(address, 0x38010f, "PC") == null);
        check(BluetoothDiscovery.bond(new byte[5], 0x38010c, "PC") == null);
        System.out.println("BluetoothDiscoveryTest: ok");
    }
}
