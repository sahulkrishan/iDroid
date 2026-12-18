// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.net.TransportInfo;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;

import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The client end of ikernel's Wi-Fi link (kernel/hostlink.h): mirrors Android's live
 * Wi-Fi state, nearby scan tables, link properties, security type, and signal metrics
 * into iOS's en0 bridge (kernel/wifi.h), and triggers fresh scans on guest scan
 * requests using public Android SDK APIs. Without location permission Android redacts
 * SSID, BSSID, and scan results, in which case the guest receives the synthetic
 * "Android Wi-Fi" identity.
 */
final class WifiLink {
    private static final int MAGIC = 0x46574449;       // 'IDWF'
    private static final int SCAN_MAGIC = 0x53574449;  // 'IDWS'
    private static final int CMD_MAGIC = 0x43574449;   // 'IDWC'

    private static final int CMD_SCAN = 1;

    private static final int MAX_SCAN_RESULTS = 64;
    private static final int MAX_SCAN_IE_BYTES = 512;
    private static final int SCAN_ENTRY_BYTES = 564;
    private static final int COMMAND_BYTES = 16;

    private static final byte[] FALLBACK_SSID = "Android Wi-Fi".getBytes(StandardCharsets.UTF_8);
    private static final byte[] FALLBACK_BSSID = {0x02, (byte) 0xd2, 0x7a, 0x00, 0x00, 0x02};

    private static final byte SEC_UNKNOWN = 0;
    private static final byte SEC_OPEN = 1;
    private static final byte SEC_WEP = 2;
    private static final byte SEC_WPA2_PSK = 3;
    private static final byte SEC_WPA3_SAE = 4;
    private static final byte SEC_EAP = 5;

    private static final class NetEntry {
        NetworkCapabilities caps;
        LinkProperties props;
    }

    private static WifiLink instance;

    private final Context app;
    private final Object lock = new Object();
    private final LinkedHashMap<Network, NetEntry> wifiNetworks = new LinkedHashMap<>();
    private byte[] last;
    private byte[] lastScans;
    private boolean fresh;
    private boolean freshScans;
    private int scanSeq;
    private LocalSocket socket;
    private boolean started;
    private int sessionGen;
    private int pokeGen;
    private Thread worker;
    private ConnectivityManager.NetworkCallback networkCallback;
    private BroadcastReceiver receiver;

    private WifiLink(Context c) {
        app = c;
    }

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "wifi.sock");
    }

    static synchronized void start(Context c) {
        // The privileged Wi-Fi backend is an iOS feature; Mac keeps the standard Android
        // APIs and the location-permission path so switching guests does not silently
        // activate a backend the Mac settings cannot inspect.
        if (Device.current(c).ios()) HostPrivilege.onWifiLinkStarted(c);
        if (instance == null) instance = new WifiLink(c.getApplicationContext());
        instance.begin();
    }

    /** Wakes any reconnect backoff immediately when a new ikernel process starts. */
    static void poke() {
        WifiLink cur;
        synchronized (WifiLink.class) {
            cur = instance;
        }
        if (cur == null) return;
        synchronized (cur.lock) {
            cur.pokeGen++;
            cur.lock.notifyAll();
        }
    }

    static synchronized void stop() {
        if (instance != null) instance.shutdown();
        HostPrivilege.onWifiLinkStopped();
    }

    /** Nudges the link to re-send when Android's default IPv4 route changes (e.g. VPN or cellular). */
    static void refresh() {
        WifiLink cur;
        synchronized (WifiLink.class) {
            cur = instance;
        }
        if (cur != null) cur.publishIfStarted();
    }

    private void begin() {
        final int gen;
        synchronized (lock) {
            if (started) return;
            started = true;
            gen = ++sessionGen;
            wifiNetworks.clear();
        }

        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm != null) {
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            ConnectivityManager.NetworkCallback cb = createNetworkCallback(cm);
            try {
                cm.registerNetworkCallback(req, cb);
                synchronized (lock) {
                    if (sessionGen == gen) networkCallback = cb;
                    else cm.unregisterNetworkCallback(cb);
                }
            } catch (SecurityException ignored) {
            }

            // Seed initial snapshot from the current active network if it is non-VPN Wi-Fi.
            try {
                Network cur = cm.getActiveNetwork();
                if (cur != null) {
                    NetworkCapabilities caps = cm.getNetworkCapabilities(cur);
                    if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) &&
                            caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)) {
                        LinkProperties props = cm.getLinkProperties(cur);
                        synchronized (lock) {
                            if (sessionGen == gen) {
                                NetEntry e = new NetEntry();
                                e.caps = caps;
                                e.props = props;
                                wifiNetworks.put(cur, e);
                            }
                        }
                    }
                }
            } catch (SecurityException ignored) {
            }
        }

        BroadcastReceiver r = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                if (intent != null && WifiManager.SCAN_RESULTS_AVAILABLE_ACTION.equals(intent.getAction())) {
                    publishScansIfStarted();
                } else {
                    publishIfStarted();
                }
            }
        };
        IntentFilter filter = new IntentFilter();
        filter.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.RSSI_CHANGED_ACTION);
        filter.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
        if (Build.VERSION.SDK_INT >= 33)
            app.registerReceiver(r, filter, Context.RECEIVER_NOT_EXPORTED);
        else
            app.registerReceiver(r, filter);

        Thread t;
        synchronized (lock) {
            if (sessionGen != gen) {
                try {
                    app.unregisterReceiver(r);
                } catch (IllegalArgumentException ignored) {
                }
                return;
            }
            receiver = r;
            t = new Thread(() -> run(gen), "wifi-link");
            worker = t;
        }

        // Publish the primary Wi-Fi state and start the worker before querying scan results
        // so ikernel's initial wifi::wait_for_report() receives the link state right away.
        publish();
        t.start();
        publishScansIfStarted();
    }

    private void shutdown() {
        ConnectivityManager.NetworkCallback cb;
        BroadcastReceiver r;
        LocalSocket s;
        Thread t;
        synchronized (lock) {
            if (!started) return;
            started = false;
            sessionGen++;
            fresh = false;
            freshScans = false;
            wifiNetworks.clear();
            cb = networkCallback;
            networkCallback = null;
            r = receiver;
            receiver = null;
            s = socket;
            socket = null;
            t = worker;
            worker = null;
            lock.notifyAll();
        }
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm != null && cb != null) {
            try {
                cm.unregisterNetworkCallback(cb);
            } catch (IllegalArgumentException ignored) {
            }
        }
        if (r != null) {
            try {
                app.unregisterReceiver(r);
            } catch (IllegalArgumentException ignored) {
            }
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
        if (t != null) t.interrupt();
    }

    private ConnectivityManager.NetworkCallback createNetworkCallback(ConnectivityManager cm) {
        if (Build.VERSION.SDK_INT >= 31) {
            return new ConnectivityManager.NetworkCallback(
                    ConnectivityManager.NetworkCallback.FLAG_INCLUDE_LOCATION_INFO) {
                @Override
                public void onAvailable(Network network) {
                    onWifiAvailable(cm, network);
                }

                @Override
                public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                    onWifiCapabilitiesChanged(cm, network, caps);
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties props) {
                    onWifiLinkPropertiesChanged(cm, network, props);
                }

                @Override
                public void onLost(Network network) {
                    onWifiLost(network);
                }
            };
        }
        return new ConnectivityManager.NetworkCallback() {
            @Override
            public void onAvailable(Network network) {
                onWifiAvailable(cm, network);
            }

            @Override
            public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                onWifiCapabilitiesChanged(cm, network, caps);
            }

            @Override
            public void onLinkPropertiesChanged(Network network, LinkProperties props) {
                onWifiLinkPropertiesChanged(cm, network, props);
            }

            @Override
            public void onLost(Network network) {
                onWifiLost(network);
            }
        };
    }

    private void onWifiAvailable(ConnectivityManager cm, Network network) {
        NetworkCapabilities caps = null;
        LinkProperties props = null;
        try {
            caps = cm.getNetworkCapabilities(network);
            props = cm.getLinkProperties(network);
        } catch (SecurityException ignored) {
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            if (caps != null) e.caps = caps;
            if (props != null) e.props = props;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiCapabilitiesChanged(ConnectivityManager cm, Network network, NetworkCapabilities caps) {
        boolean needProps;
        synchronized (lock) {
            if (!started) return;
            NetEntry cur = wifiNetworks.get(network);
            needProps = cur == null || cur.props == null;
        }
        LinkProperties fetchedProps = null;
        if (needProps) {
            try {
                fetchedProps = cm.getLinkProperties(network);
            } catch (SecurityException ignored) {
            }
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            e.caps = caps;
            if (e.props == null && fetchedProps != null) e.props = fetchedProps;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiLinkPropertiesChanged(ConnectivityManager cm, Network network, LinkProperties props) {
        boolean needCaps;
        synchronized (lock) {
            if (!started) return;
            NetEntry cur = wifiNetworks.get(network);
            needCaps = cur == null || cur.caps == null;
        }
        NetworkCapabilities fetchedCaps = null;
        if (needCaps) {
            try {
                fetchedCaps = cm.getNetworkCapabilities(network);
            } catch (SecurityException ignored) {
            }
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            e.props = props;
            if (e.caps == null && fetchedCaps != null) e.caps = fetchedCaps;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiLost(Network network) {
        synchronized (lock) {
            if (!started) return;
            if (wifiNetworks.remove(network) == null) return;
        }
        publish();
    }

    private NetEntry selectActiveWifiLocked(Network active) {
        if (wifiNetworks.isEmpty()) return null;
        if (active != null) {
            NetEntry e = wifiNetworks.get(active);
            if (e != null && e.caps != null && e.caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI))
                return e;
        }
        List<Map.Entry<Network, NetEntry>> entries = new ArrayList<>(wifiNetworks.entrySet());
        NetEntry fallback = null;
        for (int i = entries.size() - 1; i >= 0; i--) {
            NetEntry e = entries.get(i).getValue();
            if (e == null || e.caps == null || !e.caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI))
                continue;
            if (e.caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED))
                return e;
            if (fallback == null) fallback = e;
        }
        return fallback;
    }

    private void publishIfStarted() {
        synchronized (lock) {
            if (!started) return;
        }
        publish();
    }

    @SuppressWarnings("deprecation")
    private WifiInfo currentWifiInfo(NetworkCapabilities caps) {
        if (useHostPrivilege()) {
            WifiInfo priv = HostPrivilege.getPrivilegedConnectionInfo();
            if (priv != null) return priv;
        }
        WifiInfo fromCaps = null;
        if (Build.VERSION.SDK_INT >= 29 && caps != null) {
            TransportInfo ti = caps.getTransportInfo();
            if (ti instanceof WifiInfo) fromCaps = (WifiInfo) ti;
        }
        // A callback registered before location permission was granted keeps a redacted
        // WifiInfo in its capabilities. Query WifiManager live so a later grant plus
        // WifiLink.refresh() can still report the real SSID.
        if (fromCaps != null) {
            String ssid = fromCaps.getSSID();
            if (ssid != null && !ssid.isEmpty() && !"<unknown ssid>".equals(ssid))
                return fromCaps;
        }
        WifiManager wm = app.getSystemService(WifiManager.class);
        if (wm != null) {
            try {
                WifiInfo fresh = wm.getConnectionInfo();
                if (fresh != null) return fresh;
            } catch (SecurityException ignored) {
            }
        }
        return fromCaps;
    }

    private static byte mapSecurityType(WifiInfo info) {
        if (info == null || Build.VERSION.SDK_INT < 31) return SEC_UNKNOWN;
        switch (info.getCurrentSecurityType()) {
            case WifiInfo.SECURITY_TYPE_OPEN:
            case WifiInfo.SECURITY_TYPE_OWE:
                return SEC_OPEN;
            case WifiInfo.SECURITY_TYPE_WEP:
                return SEC_WEP;
            case WifiInfo.SECURITY_TYPE_PSK:
                return SEC_WPA2_PSK;
            case WifiInfo.SECURITY_TYPE_SAE:
                return SEC_WPA3_SAE;
            case WifiInfo.SECURITY_TYPE_EAP:
            case WifiInfo.SECURITY_TYPE_EAP_WPA3_ENTERPRISE:
            case WifiInfo.SECURITY_TYPE_EAP_WPA3_ENTERPRISE_192_BIT:
            case WifiInfo.SECURITY_TYPE_PASSPOINT_R1_R2:
            case WifiInfo.SECURITY_TYPE_PASSPOINT_R3:
                return SEC_EAP;
            default:
                return SEC_UNKNOWN;
        }
    }

    private void publish() {
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        WifiManager wm = app.getSystemService(WifiManager.class);
        boolean powered = false;
        if (wm != null) {
            try {
                powered = wm.isWifiEnabled();
            } catch (SecurityException ignored) {
            }
        }
        Network active = null;
        if (cm != null) {
            try {
                active = cm.getActiveNetwork();
            } catch (SecurityException ignored) {
            }
        }
        NetworkCapabilities caps = null;
        LinkProperties props = null;
        synchronized (lock) {
            if (!started) return;
            NetEntry chosen = selectActiveWifiLocked(active);
            if (chosen != null) {
                caps = chosen.caps;
                props = chosen.props;
            }
        }
        boolean associated = caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI);
        if (associated) powered = true;

        int rssi = -52;
        int freq = 5180;
        int speed = 866;
        byte security = SEC_UNKNOWN;
        byte[] ssidBytes = FALLBACK_SSID;
        byte[] bssidBytes = FALLBACK_BSSID;

        WifiInfo info = currentWifiInfo(caps);
        if (info != null) {
            int r = info.getRssi();
            if (r > -120 && r < 0) rssi = r;
            int f = info.getFrequency();
            if (f >= 2400 && f <= 7200) freq = f;
            int s = Build.VERSION.SDK_INT >= 29 ? info.getTxLinkSpeedMbps() : info.getLinkSpeed();
            if (s <= 0) s = info.getLinkSpeed();
            if (s > 0) speed = s;
            security = mapSecurityType(info);
            String rawSsid = info.getSSID();
            if (rawSsid != null && !rawSsid.isEmpty() && !"<unknown ssid>".equals(rawSsid)) {
                if (rawSsid.length() >= 2 && rawSsid.startsWith("\"") && rawSsid.endsWith("\"")) {
                    rawSsid = rawSsid.substring(1, rawSsid.length() - 1);
                }
                if (!rawSsid.isEmpty()) {
                    byte[] utf8 = rawSsid.getBytes(StandardCharsets.UTF_8);
                    if (utf8.length <= 32) ssidBytes = utf8;
                }
            }
            byte[] parsedBssid = parseMac(info.getBSSID());
            if (parsedBssid != null) bssidBytes = parsedBssid;
        }

        byte[] ip4 = new byte[4];
        byte[] mask4 = new byte[4];
        byte[] gw4 = new byte[4];
        if (associated && props != null) {
            for (LinkAddress la : props.getLinkAddresses()) {
                InetAddress addr = la.getAddress();
                if (addr instanceof Inet4Address && !addr.isLoopbackAddress()) {
                    ip4 = addr.getAddress();
                    int prefix = Math.max(0, Math.min(32, la.getPrefixLength()));
                    int m = prefix == 0 ? 0 : (int) (0xffffffffL << (32 - prefix));
                    mask4[0] = (byte) ((m >>> 24) & 0xff);
                    mask4[1] = (byte) ((m >>> 16) & 0xff);
                    mask4[2] = (byte) ((m >>> 8) & 0xff);
                    mask4[3] = (byte) (m & 0xff);
                    break;
                }
            }
            for (RouteInfo ri : props.getRoutes()) {
                InetAddress gw = ri.getGateway();
                if (ri.isDefaultRoute() && gw instanceof Inet4Address) {
                    gw4 = gw.getAddress();
                    break;
                }
            }
        }

        // 88-byte little-endian record: u32 'IDWF' + wifi::Report (84 bytes).
        ByteBuffer b = ByteBuffer.allocate(88).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(MAGIC);
        b.putInt(powered ? 1 : 0);
        b.putInt(associated ? 1 : 0);
        b.putInt(rssi);
        b.putInt(freq);
        b.putInt(speed);
        b.put(ip4);    // network byte order
        b.put(mask4);  // network byte order
        b.put(gw4);    // network byte order
        int slen = associated ? Math.min(ssidBytes.length, 32) : 0;
        b.putInt(slen);
        byte[] ssidField = new byte[32];
        if (slen > 0) System.arraycopy(ssidBytes, 0, ssidField, 0, slen);
        b.put(ssidField);
        b.put(bssidBytes, 0, 6);
        b.put(associated ? security : SEC_UNKNOWN);
        b.put((byte) 0);  // reserved0
        b.putInt(0);      // reserved[0]
        b.putInt(0);      // reserved[1]

        synchronized (lock) {
            if (!started) return;
            last = b.array();
            fresh = true;
            lock.notifyAll();
        }
    }

    private void publishScansIfStarted() {
        synchronized (lock) {
            if (!started) return;
        }
        publishScans();
    }

    private static byte mapScanCapabilities(String caps) {
        if (caps == null || caps.isEmpty()) return SEC_OPEN;
        String u = caps.toUpperCase(java.util.Locale.ROOT);
        if (u.contains("SAE")) return SEC_WPA3_SAE;
        if (u.contains("EAP")) return SEC_EAP;
        if (u.contains("OWE")) return SEC_OPEN;
        if (u.contains("PSK") || u.contains("WPA2") || u.contains("WPA"))
            return SEC_WPA2_PSK;
        if (u.contains("WEP")) return SEC_WEP;
        return SEC_OPEN;
    }

    private static int packScanIes(ScanResult sr, byte[] dst) {
        if (Build.VERSION.SDK_INT < 30 || sr == null) return 0;
        List<ScanResult.InformationElement> elems;
        try {
            elems = sr.getInformationElements();
        } catch (RuntimeException e) {
            return 0;
        }
        if (elems == null || elems.isEmpty()) return 0;
        int pos = 0;
        for (ScanResult.InformationElement ie : elems) {
            if (ie == null) continue;
            int id = ie.getId();
            if (id < 0 || id > 255) continue;
            ByteBuffer bb = ie.getBytes();
            if (bb == null) continue;
            int payloadLen = bb.remaining();
            if (payloadLen < 0) continue;
            boolean hasExt = (id == 255);
            int totalLen = payloadLen + (hasExt ? 1 : 0);
            if (totalLen > 255) continue;
            if (pos + 2 + totalLen > dst.length) break;
            dst[pos++] = (byte) id;
            dst[pos++] = (byte) totalLen;
            if (hasExt) {
                dst[pos++] = (byte) ie.getIdExt();
            }
            bb.get(dst, pos, payloadLen);
            pos += payloadLen;
        }
        return pos;
    }

    @SuppressWarnings("deprecation")
    private void publishScans() {
        List<ScanResult> raw = useHostPrivilege()
                ? HostPrivilege.getPrivilegedWifiScanResults() : null;
        if (raw == null) {
            WifiManager wm = app.getSystemService(WifiManager.class);
            if (wm != null) {
                try {
                    raw = wm.getScanResults();
                } catch (SecurityException ignored) {
                    raw = null;
                }
            }
        }

        List<ScanResult> filtered = new ArrayList<>();
        if (raw != null) {
            for (ScanResult sr : raw) {
                if (sr == null || sr.frequency < 2400 || sr.frequency > 7200) continue;
                if (sr.SSID == null || sr.SSID.isEmpty()) continue;
                if (sr.SSID.getBytes(StandardCharsets.UTF_8).length > 32) continue;
                filtered.add(sr);
            }
        }
        Collections.sort(filtered, new Comparator<ScanResult>() {
            @Override
            public int compare(ScanResult a, ScanResult b) {
                return Integer.compare(b.level, a.level);
            }
        });
        int count = Math.min(filtered.size(), MAX_SCAN_RESULTS);

        int seq;
        synchronized (lock) {
            if (!started) return;
            seq = ++scanSeq;
        }
        ByteBuffer b = ByteBuffer.allocate(12 + count * SCAN_ENTRY_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(SCAN_MAGIC);
        b.putInt(seq);
        b.putInt(count);
        byte[] ieBuf = new byte[MAX_SCAN_IE_BYTES];
        byte[] ssidField = new byte[32];
        for (int i = 0; i < count; i++) {
            ScanResult sr = filtered.get(i);
            b.putInt(sr.level);
            b.putInt(sr.frequency);
            b.putShort((short) 0);  // capability synthesized from security
            b.put(mapScanCapabilities(sr.capabilities));
            byte[] ssidBytes = sr.SSID.getBytes(StandardCharsets.UTF_8);
            int slen = Math.min(ssidBytes.length, 32);
            b.put((byte) slen);
            java.util.Arrays.fill(ssidField, (byte) 0);
            System.arraycopy(ssidBytes, 0, ssidField, 0, slen);
            b.put(ssidField);
            byte[] bssid = parseMac(sr.BSSID);
            b.put(bssid != null ? bssid : FALLBACK_BSSID, 0, 6);
            int ieLen = packScanIes(sr, ieBuf);
            b.putShort((short) ieLen);
            if (ieLen > 0) b.put(ieBuf, 0, ieLen);
            if (ieLen < MAX_SCAN_IE_BYTES) b.put(new byte[MAX_SCAN_IE_BYTES - ieLen]);
        }

        synchronized (lock) {
            if (!started) return;
            lastScans = b.array();
            freshScans = true;
            lock.notifyAll();
        }
    }

    @SuppressWarnings("deprecation")
    private void handleCommand(byte[] pkt) {
        ByteBuffer b = ByteBuffer.wrap(pkt).order(ByteOrder.LITTLE_ENDIAN);
        int magic = b.getInt();
        if (magic != CMD_MAGIC) return;
        b.getInt(); // seq
        int op = b.getInt();
        b.getInt(); // arg

        if (op == CMD_SCAN) {
            boolean startedScan = useHostPrivilege() && HostPrivilege.startWifiScan();
            if (!startedScan) {
                WifiManager wm = app.getSystemService(WifiManager.class);
                if (wm != null) {
                    try {
                        wm.startScan();
                    } catch (SecurityException ignored) {
                    }
                }
            }
            publishScansIfStarted();
        }
    }

    private boolean useHostPrivilege() {
        return Device.current(app).ios() && HostPrivilege.isAvailable();
    }

    private static void readFully(InputStream in, byte[] buf) throws IOException {
        int off = 0;
        while (off < buf.length) {
            int n = in.read(buf, off, buf.length - off);
            if (n < 0) throw new EOFException();
            off += n;
        }
    }

    private static byte[] parseMac(String s) {
        if (s == null || "02:00:00:00:00:00".equals(s)) return null;
        String[] parts = s.split(":");
        if (parts.length != 6) return null;
        byte[] out = new byte[6];
        try {
            for (int i = 0; i < 6; i++) out[i] = (byte) Integer.parseInt(parts[i], 16);
        } catch (NumberFormatException e) {
            return null;
        }
        return out;
    }

    private void run(int gen) {
        int attempt = 0;
        while (true) {
            byte[] packet = null;
            LocalSocket s;
            int seenPoke;
            synchronized (lock) {
                while (started && sessionGen == gen && !fresh && !freshScans) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        return;
                    }
                }
                if (!started || sessionGen != gen) return;
                seenPoke = pokeGen;
                if (fresh && last != null) {
                    packet = last;
                    fresh = false;
                } else if (freshScans && lastScans != null) {
                    packet = lastScans;
                    freshScans = false;
                }
                s = socket;
            }
            if (packet == null) continue;
            try {
                if (s == null) s = connect(gen);
                if (s == null) return;
                OutputStream out = s.getOutputStream();
                out.write(packet);
                out.flush();
                attempt = 0;
            } catch (IOException e) {
                lost(s, gen);
                long delayMs = BootWait.retryDelayMs(attempt++, 1000);
                long deadline = System.nanoTime() + delayMs * 1_000_000L;
                synchronized (lock) {
                    while (started && sessionGen == gen && pokeGen == seenPoke) {
                        long leftNs = deadline - System.nanoTime();
                        if (leftNs <= 0) break;
                        try {
                            lock.wait(leftNs / 1_000_000L, (int) (leftNs % 1_000_000L));
                        } catch (InterruptedException x) {
                            return;
                        }
                    }
                    if (!started || sessionGen != gen) return;
                    if (pokeGen != seenPoke) attempt = 0;
                }
            }
        }
    }

    private LocalSocket connect(int gen) throws IOException {
        LocalSocket s = new LocalSocket();
        try {
            s.connect(new LocalSocketAddress(socketPath(app).getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            if (s.getPeerCredentials().getUid() != android.os.Process.myUid())
                throw new IOException("unexpected wifi socket peer");
        } catch (IOException e) {
            s.close();
            throw e;
        }
        synchronized (lock) {
            if (!started || sessionGen != gen) {
                try {
                    s.close();
                } catch (IOException ignored) {
                }
                return null;
            }
            socket = s;
        }
        new Thread(() -> {
            try {
                InputStream in = s.getInputStream();
                byte[] cmd = new byte[COMMAND_BYTES];
                while (true) {
                    readFully(in, cmd);
                    handleCommand(cmd);
                }
            } catch (IOException ignored) {
            }
            lost(s, gen);
        }, "wifi-link-watch").start();
        return s;
    }

    private void lost(LocalSocket s, int gen) {
        synchronized (lock) {
            if (socket != s) return;
            socket = null;
            if (started && sessionGen == gen) {
                if (last != null) fresh = true;
                if (lastScans != null) freshScans = true;
                lock.notifyAll();
            }
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }
}
