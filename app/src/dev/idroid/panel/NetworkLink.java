// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.os.Build;
import android.system.Os;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;

/**
 * Publishes active IPv4 prefixes, next-hop gateways, and DNS servers across both the underlying
 * default network and any active TUN VPN or 464XLAT CLAT link, which an app UID cannot read from
 * Linux's routing tables. Keeps one subscription across panel reconnections and activity recreation.
 */
final class NetworkLink extends ConnectivityManager.NetworkCallback {
    private static NetworkLink current;
    private final ConnectivityManager cm;
    private final File file;
    private final File lockFile;
    private RandomAccessFile lockRaf;
    private FileLock publisherLock;
    private Network defaultNetwork;
    private final LinkedHashSet<Network> vpnNetworks = new LinkedHashSet<>();
    private final HashMap<Network, NetworkCapabilities> capabilities = new HashMap<>();

    private final ConnectivityManager.NetworkCallback vpnCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this || !vpnNetworks.contains(network)) return;
                capabilities.put(network, caps);
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.remove(network);
                capabilities.remove(network);
                refreshAll();
            }
        }
    };

    private NetworkLink(ConnectivityManager cm, File home) {
        this.cm = cm;
        this.file = new File(home, "network-v4");
        this.lockFile = new File(home, "network-dns.lock");
    }

    private void acquireLock() {
        try {
            lockRaf = new RandomAccessFile(lockFile, "rw");
            FileChannel ch = lockRaf.getChannel();
            publisherLock = ch.tryLock();
            if (publisherLock == null) {
                releaseLock();
                Log.w("iDroid", "Cannot lock network-dns.lock: already held");
            }
        } catch (IOException | RuntimeException e) {
            releaseLock();
            Log.w("iDroid", "Cannot lock network-dns.lock", e);
        }
    }

    private void releaseLock() {
        if (publisherLock != null) {
            try { publisherLock.release(); } catch (IOException | RuntimeException ignored) { }
            publisherLock = null;
        }
        if (lockRaf != null) {
            try { lockRaf.close(); } catch (IOException ignored) { }
            lockRaf = null;
        }
    }

    static synchronized void start(Context context, File home) {
        ConnectivityManager cm = context.getApplicationContext().getSystemService(ConnectivityManager.class);
        if (cm == null || (current != null && current.file.getParentFile().equals(home))) return;
        try {
            if (current != null) {
                try { cm.unregisterNetworkCallback(current); } catch (RuntimeException ignored) { }
                try { cm.unregisterNetworkCallback(current.vpnCallback); } catch (RuntimeException ignored) { }
                current.releaseLock();
            }
            current = new NetworkLink(cm, home);
            current.defaultNetwork = cm.getActiveNetwork();
            cm.registerDefaultNetworkCallback(current);
            NetworkRequest vpnReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(vpnReq, current.vpnCallback);
            current.refreshAll();
            current.acquireLock();
        } catch (RuntimeException e) {
            if (current != null) {
                try { cm.unregisterNetworkCallback(current); } catch (RuntimeException ignored) { }
                try { cm.unregisterNetworkCallback(current.vpnCallback); } catch (RuntimeException ignored) { }
                current.releaseLock();
            }
            current = null;
            Log.w("iDroid", "Default network unavailable", e);
        }
    }

    @Override public void onAvailable(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            if (!network.equals(defaultNetwork)) capabilities.remove(network);
            defaultNetwork = network;
            refreshAll();
        }
    }

    @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            defaultNetwork = network;
            refreshAll();
        }
    }

    @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
        synchronized (NetworkLink.class) {
            if (current != this || !network.equals(defaultNetwork)) return;
            capabilities.put(network, caps);
            refreshAll();
        }
    }

    @Override public void onLost(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            if (network.equals(defaultNetwork)) defaultNetwork = null;
            capabilities.remove(network);
            refreshAll();
        }
    }

    private static boolean isUsableRoute(RouteInfo r) {
        return Build.VERSION.SDK_INT < 33 || r.getType() == RouteInfo.RTN_UNICAST;
    }

    // Usable IPv4 prefixes can describe a full default with /0, two /1s,
    // four /2s, or a mixture. Merge their coverage rather than special-casing /1.
    private static boolean hasFullV4Default(LinkProperties lp) {
        if (lp == null) return false;
        List<long[]> ranges = new ArrayList<>();
        for (RouteInfo r : lp.getRoutes()) {
            if (!isUsableRoute(r)) continue;
            if (!(r.getDestination().getAddress() instanceof Inet4Address)) continue;
            int prefix = r.getDestination().getPrefixLength();
            if (prefix == 0) return true;
            byte[] bytes = r.getDestination().getAddress().getAddress();
            long start = 0;
            for (byte b : bytes) start = (start << 8) | (b & 0xff);
            ranges.add(new long[] {start, start + (1L << (32 - prefix))});
        }
        ranges.sort((left, right) -> Long.compare(left[0], right[0]));
        long end = 0;
        for (long[] range : ranges) {
            if (range[0] > end) return false;
            end = Math.max(end, range[1]);
            if (end == (1L << 32)) return true;
        }
        return false;
    }

    private List<LinkSnapshot> collectOrderedLinkProperties() {
        List<LinkSnapshot> out = new ArrayList<>();
        LinkedHashSet<Network> seen = new LinkedHashSet<>();
        // Active full-tunnel IPv4 VPNs take precedence over the underlying physical default
        // network so TUN addresses and VPN-scoped DNS resolvers lead without leaking to IMS/MMS.
        // Only record a VPN in seen when accepted, so an unpromoted split-tunnel VPN that is also
        // Android's defaultNetwork is still retained by the default-network branch below.
        for (Network vpn : vpnNetworks) {
            if (vpn == null || seen.contains(vpn)) continue;
            try {
                LinkProperties lp = cm.getLinkProperties(vpn);
                if (hasFullV4Default(lp)) {
                    seen.add(vpn);
                    out.add(snapshot(vpn, lp));
                }
            } catch (RuntimeException ignored) {
            }
        }
        Network def = defaultNetwork;
        if (def == null) {
            try { def = cm.getActiveNetwork(); } catch (RuntimeException ignored) { }
        }
        if (def != null && !seen.contains(def)) {
            try {
                LinkProperties lp = cm.getLinkProperties(def);
                if (lp != null) {
                    seen.add(def);
                    out.add(snapshot(def, lp));
                }
            } catch (RuntimeException ignored) {
            }
        }
        return out;
    }

    private static final class LinkSnapshot {
        final LinkProperties properties;
        final int flags;
        LinkSnapshot(LinkProperties properties, int flags) {
            this.properties = properties;
            this.flags = flags;
        }
    }

    private LinkSnapshot snapshot(Network network, LinkProperties properties) {
        int value = indexBits(properties.getInterfaceName());
        // The delivered callback is authoritative; a synchronous query inside
        // that callback can still return the preceding capabilities.
        try { value |= flags(capabilities.containsKey(network)
                ? capabilities.get(network) : cm.getNetworkCapabilities(network)); }
        catch (RuntimeException ignored) { }
        return new LinkSnapshot(properties, value);
    }

    // network-v4 uses the transport bits and host index from tiann/iDroid #1685.
    // Cost is independent of transport, including on VPNs and metered Wi-Fi.
    private static int flags(NetworkCapabilities caps) {
        if (caps == null) return 0;
        int value = 4 | 32;  // transport known, cost known
        boolean unmetered = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
                || (Build.VERSION.SDK_INT >= 30 &&
                    caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_TEMPORARILY_NOT_METERED));
        if (!unmetered) value |= 64;
        if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) value |= 2;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) value |= 8;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) value |= 16;
        }
        return value;
    }

    private static int indexBits(String name) {
        if (name == null) return 0;
        try {
            int index = Os.if_nametoindex(name);
            return index > 0 && index <= 0xffffff ? index << 8 : 0;
        } catch (SecurityException hidden) {
            return 0;  // The route remains usable when Android hides the interface.
        }
    }

    // Select the default gateway for a LinkProperties that already satisfies hasFullV4Default().
    // Prefer an explicit usable IPv4 /0 default route (including a zero gateway for a direct
    // route) so a preceding /1 split-default route cannot override it; fall back to /1 routes
    // only when no explicit /0 default route is present.
    static byte[] selectDefaultGateway(List<RouteInfo> routes) {
        byte[] halfGateway = null;
        for (RouteInfo r : routes) {
            if (!isUsableRoute(r)) continue;
            if (!(r.getDestination().getAddress() instanceof Inet4Address)) continue;
            if (r.isDefaultRoute()) {
                if (r.getGateway() instanceof Inet4Address && !r.getGateway().isAnyLocalAddress()) {
                    return r.getGateway().getAddress();
                }
                return new byte[4];
            }
            if (halfGateway == null && r.getDestination().getPrefixLength() == 1) {
                int first = r.getDestination().getAddress().getAddress()[0] & 0xff;
                if ((first == 0 || first == 128)
                        && r.getGateway() instanceof Inet4Address
                        && !r.getGateway().isAnyLocalAddress()) {
                    halfGateway = r.getGateway().getAddress();
                }
            }
        }
        return halfGateway != null ? halfGateway : new byte[4];
    }

    // 16-byte IPv4 records: address, mask, gateway, flags (bit 0: default), all network order.
    private void refreshAll() {
        List<LinkSnapshot> snapshots = collectOrderedLinkProperties();
        List<LinkProperties> allProps = new ArrayList<>();
        for (LinkSnapshot snapshot : snapshots) allProps.add(snapshot.properties);
        File tmp = new File(file.getParentFile(), "network-v4.tmp");
        try {
            LinkedHashSet<Integer> writtenAddrs = new LinkedHashSet<>();
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
                for (LinkSnapshot snapshot : snapshots) {
                    LinkProperties properties = snapshot.properties;
                    boolean hasDefault = hasFullV4Default(properties);
                    byte[] gateway = hasDefault ? selectDefaultGateway(properties.getRoutes()) : new byte[4];
                    for (LinkAddress a : properties.getLinkAddresses()) {
                        if (!(a.getAddress() instanceof Inet4Address)) continue;
                        byte[] addrBytes = a.getAddress().getAddress();
                        int ipInt = ((addrBytes[0] & 0xff) << 24) | ((addrBytes[1] & 0xff) << 16)
                                | ((addrBytes[2] & 0xff) << 8) | (addrBytes[3] & 0xff);
                        if (ipInt == 0 || !writtenAddrs.add(ipInt)) continue;
                        int prefix = a.getPrefixLength();
                        int mask = prefix <= 0 ? 0 : -1 << (32 - prefix);
                        out.write(addrBytes);
                        out.writeInt(mask);
                        out.write(gateway);
                        out.writeInt(snapshot.flags | (hasDefault ? 1 : 0));
                    }
                }
            }
            writeDns(allProps);
            if (!tmp.renameTo(file)) throw new IOException("Cannot publish IPv4 routes");
            WifiLink.refresh();
        } catch (IOException e) {
            tmp.delete();
            file.delete();
            // No routes were published, so no DNS servers of this network either:
            // clear the previous network's list rather than leave it stale.
            writeDns(null);
            Log.w("iDroid", "Cannot update network-v4", e);
        }
    }

    // Active DNS servers, one per line (IPv4 servers first so carrier IPv6 resolvers do not
    // crowd them out), for the kernel's UDP resolver fallback and idroid-dns's ServerAddresses.
    // Publishes an empty list when strict or active opportunistic Private DNS is enabled.
    private void writeDns(List<LinkProperties> allProps) {
        File dns = new File(file.getParentFile(), "network-dns");
        File tmp = new File(file.getParentFile(), "network-dns.tmp");
        try {
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            try (DataOutputStream out = new DataOutputStream(bytes)) {
                if (allProps != null && !allProps.isEmpty()) {
                    LinkProperties primary = allProps.get(0);
                    if (!privateDnsActive(primary)) {
                        LinkedHashSet<String> v4Servers = new LinkedHashSet<>();
                        LinkedHashSet<String> v6Servers = new LinkedHashSet<>();
                        // Use the leading (VPN or primary) network's resolvers alone whenever it
                        // supplies any, falling back to the underlying network only for split VPNs
                        // that carry no DNS servers of their own.
                        for (LinkProperties lp : allProps) {
                            if (privateDnsActive(lp)) break;
                            for (InetAddress a : lp.getDnsServers()) {
                                if (a == null || a.isAnyLocalAddress() || a.isLoopbackAddress()) continue;
                                String host = a.getHostAddress();
                                if (host == null || host.isEmpty()) continue;
                                if (a instanceof Inet4Address) {
                                    if (v4Servers.size() < 4) v4Servers.add(host);
                                } else {
                                    if (v6Servers.size() < 4) v6Servers.add(host);
                                }
                            }
                            if (!v4Servers.isEmpty() || !v6Servers.isEmpty()) break;
                        }
                        LinkedHashSet<String> servers = new LinkedHashSet<>(v4Servers);
                        for (String v6 : v6Servers) {
                            if (servers.size() >= 8) break;
                            servers.add(v6);
                        }
                        for (String host : servers) {
                            out.write((host + "\n").getBytes(StandardCharsets.UTF_8));
                        }
                    }
                }
            }
            byte[] next = bytes.toByteArray();
            // A duplicate callback must not lose a valid publication to a failed
            // staging write. Compare the file itself: absence is not an empty policy.
            try {
                if (Files.isRegularFile(dns.toPath(), LinkOption.NOFOLLOW_LINKS) && dns.length() == next.length
                        && Arrays.equals(next, Files.readAllBytes(dns.toPath()))) return;
            } catch (IOException ignored) {
                // An unreadable publication still needs replacing.
            }
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(next);
            }
            if (!tmp.renameTo(dns)) throw new IOException("Cannot publish DNS servers");
        } catch (IOException e) {
            tmp.delete();
            dns.delete();
            Log.w("iDroid", "Cannot update network-dns", e);
        }
    }

    static boolean privateDnsActive(LinkProperties properties) {
        return Build.VERSION.SDK_INT >= 28
                && (properties.getPrivateDnsServerName() != null || properties.isPrivateDnsActive());
    }
}
