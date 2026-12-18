# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise NetworkLink's DNS publisher with real files and host Android stubs."""

from pathlib import Path
from fnmatch import fnmatchcase
import re
import subprocess
import sys
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

# Only platform types and the unused Wi-Fi notification are substituted. Compile
# the whole production NetworkLink; invoke its publisher without a network service.
STUBS = {
    "android.content.Context": """
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) { return null; }
    """,
    "android.net.Network": "",
    "android.net.NetworkCapabilities": """
        public static final int TRANSPORT_VPN=4, TRANSPORT_WIFI=1, TRANSPORT_CELLULAR=0, TRANSPORT_ETHERNET=3;
        public static final int NET_CAPABILITY_NOT_METERED=11, NET_CAPABILITY_TEMPORARILY_NOT_METERED=25;
        public boolean hasTransport(int t) { return false; }
        public boolean hasCapability(int c) { return false; }
        public static final int NET_CAPABILITY_NOT_VPN = 15;
    """,
    "android.net.NetworkRequest": """
        public static class Builder {
            public Builder addTransportType(int transport) { return this; }
            public Builder removeCapability(int capability) { return this; }
            public NetworkRequest build() { return new NetworkRequest(); }
        }
    """,
    "android.net.ConnectivityManager": """
        public static class NetworkCallback {
            public void onAvailable(Network network) {}
            public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {}
            public void onLost(Network network) {}
            public void onLinkPropertiesChanged(Network network, LinkProperties properties) {}
        }
        public Network getActiveNetwork() { return null; }
        public NetworkCapabilities getNetworkCapabilities(Network n) { return null; }
        public Network[] getAllNetworks() { return new Network[0]; }
        public LinkProperties getLinkProperties(Network network) { return null; }
        public void registerDefaultNetworkCallback(NetworkCallback callback) {}
        public void registerNetworkCallback(NetworkRequest request, NetworkCallback callback) {}
        public void unregisterNetworkCallback(NetworkCallback callback) {}
    """,
    "android.net.LinkAddress": """
        public java.net.InetAddress getAddress() { return null; }
        public int getPrefixLength() { return 0; }
    """,
    "android.net.IpPrefix": """
        public java.net.InetAddress getAddress() { return null; }
        public int getPrefixLength() { return 0; }
    """,
    "android.net.RouteInfo": """
        public static final int RTN_UNICAST = 1;
        public int getType() { return RTN_UNICAST; }
        public boolean isDefaultRoute() { return false; }
        public IpPrefix getDestination() { return null; }
        public java.net.InetAddress getGateway() { return null; }
    """,
    "android.net.LinkProperties": """
        private java.util.List<java.net.InetAddress> dns = java.util.Collections.emptyList();
        private String name;
        private boolean active;
        public java.util.List<LinkAddress> getLinkAddresses() { return java.util.Collections.emptyList(); }
        public java.util.List<RouteInfo> getRoutes() { return java.util.Collections.emptyList(); }
        public void setDnsServers(java.util.Collection<java.net.InetAddress> servers) {
            dns = new java.util.ArrayList<>(servers);
        }
        public java.util.List<java.net.InetAddress> getDnsServers() { return dns; }
        public void setPrivateDnsServerName(String value) { name = value; }
        public String getPrivateDnsServerName() { return name; }
        public String getInterfaceName() { return null; }
        public void setUsePrivateDns(boolean value) { active = value; }
        public boolean isPrivateDnsActive() { return active; }
    """,
    "android.system.Os": "public static int if_nametoindex(String name) { return 0; }",
    "android.os.Build": "public static class VERSION { public static final int SDK_INT = 33; }",
    "android.util.Log": """
        public static int w(String tag, String message) { return 0; }
        public static int w(String tag, String message, Throwable cause) { return 0; }
    """,
    "dev.idroid.panel.WifiLink": """
        static void refresh() { throw new AssertionError("unexpected Wi-Fi notification"); }
    """,
}

# This driver also runs on Android with the real platform classes. Only its
# locally constructed LinkProperties are used; no network state is queried.
DRIVER = r"""package dev.idroid.panel;

import android.net.ConnectivityManager;
import android.net.LinkProperties;
import java.io.File;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.Arrays;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public final class NetworkDnsReplay {
    static Object link;
    static Method publish;
    static Path dns, staging;
    static final byte[] FIRST = "192.0.2.1\n".getBytes(StandardCharsets.UTF_8);
    static final byte[] SECOND = "192.0.2.2\n".getBytes(StandardCharsets.UTF_8);

    static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
    }

    static LinkProperties properties(int last, String policy) throws Exception {
        return properties(policy, "192.0.2." + last);
    }

    static LinkProperties properties(String policy, String... addresses) throws Exception {
        LinkProperties p = new LinkProperties();
        List<InetAddress> servers = new ArrayList<>();
        for (String address : addresses) servers.add(InetAddress.getByName(address));
        p.setDnsServers(servers);
        if (policy.equals("strict"))
            LinkProperties.class.getMethod("setPrivateDnsServerName", String.class).invoke(p, "dns.example");
        if (policy.equals("active"))
            LinkProperties.class.getMethod("setUsePrivateDns", boolean.class).invoke(p, true);
        return policy.equals("offline") ? null : p;
    }

    static void update(List<LinkProperties> p) throws Exception { publish.invoke(link, (Object) p); }

    static void updateOne(LinkProperties p) throws Exception {
        update(p == null ? null : Collections.singletonList(p));
    }

    static List<LinkProperties> policy(String policy) throws Exception {
        if (policy.equals("offline")) return null;
        if (policy.equals("empty")) return Collections.emptyList();
        return Collections.singletonList(properties(1, policy));
    }

    static byte[] serialized(String... addresses) throws Exception {
        StringBuilder result = new StringBuilder();
        for (String address : addresses)
            result.append(InetAddress.getByName(address).getHostAddress()).append('\n');
        return result.toString().getBytes(StandardCharsets.UTF_8);
    }

    static void expect(byte[] bytes) throws Exception {
        check(Files.isRegularFile(dns) && Arrays.equals(bytes, Files.readAllBytes(dns)),
                "DNS publication missing or different");
    }

    static void block() throws Exception {
        Files.createDirectory(staging);
        Files.createFile(staging.resolve("busy"));
    }

    static void unblock() throws Exception {
        Files.delete(staging.resolve("busy"));
        Files.delete(staging);
    }

    static void duplicate(List<LinkProperties> first, List<LinkProperties> next, byte[] wanted)
            throws Exception {
        update(first);
        expect(wanted);
        Path saved = Files.createLink(dns.getParent().resolve("saved-dns"), dns);
        block();
        update(next);
        expect(wanted);
        check(Files.isSameFile(saved, dns), "duplicate replaced the publication");
        check(Files.exists(staging.resolve("busy")), "duplicate touched staging");
    }

    static List<LinkProperties> networks(String kind) throws Exception {
        if (kind.equals("primary"))
            return Arrays.asList(properties("plain", "2001:db8::1", "192.0.2.1", "192.0.2.1"),
                    properties("plain", "192.0.2.2"));
        if (kind.equals("fallback"))
            return Arrays.asList(properties("plain"), properties("plain", "192.0.2.1"),
                    properties("plain", "192.0.2.2"));
        if (kind.equals("caps"))
            return Arrays.asList(properties("plain", "::", "::1", "0.0.0.0", "127.0.0.1",
                    "2001:db8::1", "192.0.2.1", "192.0.2.1", "2001:db8::1",
                    "192.0.2.2", "2001:db8::2", "192.0.2.3", "2001:db8::3",
                    "192.0.2.4", "2001:db8::4", "192.0.2.5", "2001:db8::5"),
                    properties("plain", "192.0.2.6"));
        if (kind.startsWith("primary-"))
            return Arrays.asList(properties(1, kind.substring(8)), properties(2, "plain"));
        if (kind.startsWith("secondary-"))
            return Arrays.asList(properties("plain"), properties(1, kind.substring(10)),
                    properties(2, "plain"));
        if (kind.equals("unused-private"))
            return Arrays.asList(properties(1, "plain"), properties(2, "strict"));
        throw new AssertionError("unknown networks " + kind);
    }

    static byte[] networkBytes(String kind) throws Exception {
        if (kind.equals("primary"))
            return serialized("192.0.2.1", "2001:db8::1");
        if (kind.equals("fallback") || kind.equals("unused-private")) return FIRST;
        if (kind.equals("caps"))
            return serialized("192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.4",
                    "2001:db8::1", "2001:db8::2", "2001:db8::3", "2001:db8::4");
        return new byte[0];
    }

    public static void main(String[] args) {
        try {
            run(args);
        } catch (Throwable e) {
            e.printStackTrace();
            System.exit(1);
        }
    }

    static void run(String[] args) throws Exception {
        Path home = Paths.get(args[0]);
        dns = home.resolve("network-dns");
        staging = home.resolve("network-dns.tmp");
        Constructor<NetworkLink> constructor = NetworkLink.class.getDeclaredConstructor(
                ConnectivityManager.class, File.class);
        constructor.setAccessible(true);
        link = constructor.newInstance(null, home.toFile());
        publish = NetworkLink.class.getDeclaredMethod("writeDns", List.class);
        publish.setAccessible(true);
        String scenario = args[1];
        String policy = args.length > 2 ? args[2] : "plain";
        List<LinkProperties> p = policy(policy);
        byte[] wanted = policy.equals("plain") ? FIRST : new byte[0];

        if (scenario.equals("duplicate")) {
            duplicate(p, p, wanted);
        } else if (scenario.equals("missing")) {
            update(p);
            expect(wanted);
            Files.delete(dns);
            update(p);
            expect(wanted);
        } else if (scenario.equals("repair")) {
            // Absence is not the empty policy; compare content, not just size.
            updateOne(properties(1, "strict"));
            expect(new byte[0]);
            Files.delete(dns);
            updateOne(properties(1, "strict"));
            expect(new byte[0]);
            updateOne(properties(1, "plain"));
            expect(FIRST);
            Files.write(dns, SECOND);
            updateOne(properties(1, "plain"));
            expect(FIRST);
            updateOne(properties(2, "plain"));
            expect(SECOND);
            // An empty directory is not an already-published empty policy.
            Files.delete(dns);
            Files.createDirectory(dns);
            updateOne(properties(1, "strict"));
            check(!Files.isDirectory(dns), "directory mistaken for an empty policy");
            updateOne(properties(1, "strict"));
            expect(new byte[0]);
        } else if (scenario.equals("changed") || scenario.equals("multi-changed")) {
            if (scenario.equals("multi-changed")) {
                p = networks(policy);
                wanted = networkBytes(policy);
            }
            updateOne(properties(2, "plain"));
            expect(SECOND);
            block();
            update(p);
            check(!Files.exists(dns), "failed change kept the previous network's DNS");
            unblock();
            update(p);
            expect(wanted);
        } else if (scenario.equals("multi")) {
            update(networks(policy));
            expect(networkBytes(policy));
        } else if (scenario.equals("equivalent")) {
            duplicate(networks("primary"), Arrays.asList(
                    properties("plain", "192.0.2.1", "2001:db8::1"),
                    properties(2, "active")), networkBytes("primary"));
        } else {
            throw new AssertionError("unknown scenario " + scenario);
        }
        System.out.println("PASS " + scenario + " " + policy);
    }
}
"""


class WorkflowSelectionTest(unittest.TestCase):
    def test_fixture_change_enables_host_python_checks(self):
        workflow = Path(__file__).resolve().parents[2] / ".github/workflows/test.yml"
        case = workflow.read_text(encoding="utf-8").split('case "$f" in', 1)[1].split("esac", 1)[0]
        for patterns, commands in re.findall(r"^\s*([^\n()]+)\)(.*?);;", case, re.M | re.S):
            if any(fnmatchcase("tests/host/test_network_dns.py", p.strip()) for p in patterns.split("|")):
                self.assertIn("host_py=true", commands)
                self.assertNotIn("android=true", commands)
                return
        self.fail("DNS fixture does not match a workflow filter")

    def test_fixture_is_automatically_discovered(self):
        workflow = Path(__file__).resolve().parents[2] / ".github/workflows/test.yml"
        step = workflow.read_text(encoding="utf-8").split("- name: Host Python tests", 1)[1].split("- name:", 1)[0]
        self.assertIn("needs.plan.outputs.host_py == 'true'", step)
        self.assertIn("unittest discover -s tests/host -p 'test_*.py'", step)


class NetworkDnsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.classes = Path(cls.tmp.name)
        for qualified, body in STUBS.items():
            package, name = qualified.rsplit(".", 1)
            (cls.classes / (name + ".java")).write_text(
                f"package {package}; public class {name} {{{body}}}\n", encoding="utf-8")
        (cls.classes / "NetworkDnsReplay.java").write_text(DRIVER, encoding="utf-8")
        subprocess.run(["javac", "--release", "8", "-Xlint:all", "-Xlint:-options", "-d", cls.classes,
                        *cls.classes.glob("*.java"), PANEL / "NetworkLink.java"], check=True)

    def replay(self, scenario, policy="plain"):
        with tempfile.TemporaryDirectory() as home:
            result = subprocess.run(["java", "-cp", self.classes, "dev.idroid.panel.NetworkDnsReplay",
                                     home, scenario, policy], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_duplicate_servers_survive_staging_failure(self):
        self.replay("duplicate")

    def test_duplicate_empty_policy_survives_staging_failure(self):
        for policy in ("strict", "active", "offline", "empty"):
            with self.subTest(policy=policy):
                self.replay("duplicate", policy)

    def test_missing_empty_policy_is_republished(self):
        for policy in ("strict", "active", "offline", "empty"):
            with self.subTest(policy=policy):
                self.replay("missing", policy)

    @unittest.skipIf(sys.platform == "win32", "File.renameTo does not replace existing files on Windows")
    def test_missing_and_changed_files_are_repaired(self):
        self.replay("repair")

    def test_failed_changes_withdraw_old_servers_and_recover(self):
        for policy in ("plain", "strict", "active", "offline", "empty"):
            with self.subTest(policy=policy):
                self.replay("changed", policy)

    def test_multiple_networks_preserve_resolver_order_and_caps(self):
        for kind in ("primary", "fallback", "caps"):
            with self.subTest(kind=kind):
                self.replay("multi", kind)

    def test_private_dns_is_checked_per_network(self):
        for kind in ("primary-strict", "primary-active", "secondary-strict", "secondary-active", "unused-private"):
            with self.subTest(kind=kind):
                self.replay("multi", kind)

    def test_equivalent_network_lists_preserve_publication(self):
        self.replay("equivalent")

    def test_failed_multi_network_changes_withdraw_old_servers(self):
        for kind in ("primary", "fallback", "secondary-strict", "secondary-active"):
            with self.subTest(kind=kind):
                self.replay("multi-changed", kind)


if __name__ == "__main__":
    unittest.main()
