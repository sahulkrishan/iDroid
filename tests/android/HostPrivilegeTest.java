// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class HostPrivilegeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        check(HostPrivilege.Mode.fromKey("off") == HostPrivilege.Mode.OFF, "mode off");
        check(HostPrivilege.Mode.fromKey("shizuku") == HostPrivilege.Mode.SHIZUKU, "mode shizuku");
        check(HostPrivilege.Mode.fromKey("root") == HostPrivilege.Mode.ROOT, "mode root");
        check(HostPrivilege.Mode.fromKey("auto") == HostPrivilege.Mode.AUTO, "mode auto");
        check(HostPrivilege.Mode.fromKey(null) == HostPrivilege.Mode.OFF, "mode default is opt-in off");

        check(!HostPrivilege.verifyRootHandshakeToken(""), "empty handshake token rejected");
        check(!HostPrivilege.verifyRootHandshakeToken("forged-token"), "forged handshake token rejected");
    }
}
