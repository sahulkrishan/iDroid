// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.annotation.SuppressLint;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.content.AttributionSource;
import android.content.ContentProviderNative;
import android.content.Context;
import android.content.IContentProvider;
import android.net.wifi.IWifiManager;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.system.Os;
import android.util.Log;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.List;

/**
 * UID-0 Binder server for Direct Root ({@code su -> app_process}) mode, strictly scoped to the
 * three privileged Wi-Fi operations consumed by {@link WifiLink}.
 */
@SuppressLint({"PrivateApi", "NewApi", "SoonBlockedPrivateApi", "BlockedPrivateApi", "DiscouragedPrivateApi"})
public final class PrivilegeRootServer extends Binder {
    private static final String TAG = "iDroidPriv";
    static final String DESCRIPTOR = "dev.idroid.panel.IPrivilegeRootServer";

    static final int CODE_PING = IBinder.FIRST_CALL_TRANSACTION;                 // 1
    static final int CODE_WIFI_SCAN = IBinder.FIRST_CALL_TRANSACTION + 1;       // 2
    static final int CODE_WIFI_SCAN_RESULTS = IBinder.FIRST_CALL_TRANSACTION + 2; // 3
    static final int CODE_WIFI_CONNECTION_INFO = IBinder.FIRST_CALL_TRANSACTION + 3; // 4
    static final int CODE_SHUTDOWN = IBinder.FIRST_CALL_TRANSACTION + 4; // 5

    /** Public no-arg constructor required by Shizuku UserService. */
    public PrivilegeRootServer() {
        attachInterface(null, DESCRIPTOR);
    }

    /** Optional Context constructor supported by Shizuku UserService v13+. */
    public PrivilegeRootServer(Context context) {
        this();
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code == INTERFACE_TRANSACTION) {
            if (reply != null) reply.writeString(DESCRIPTOR);
            return true;
        }
        if (code == CODE_PING) {
            data.enforceInterface(DESCRIPTOR);
            if (reply != null) {
                reply.writeNoException();
                reply.writeInt(Os.getuid());
                reply.writeInt(Os.getpid());
            }
            return true;
        }
        if (code == CODE_WIFI_SCAN) {
            data.enforceInterface(DESCRIPTOR);
            long ident = Binder.clearCallingIdentity();
            boolean ok = false;
            try {
                ok = performWifiScan();
            } finally {
                Binder.restoreCallingIdentity(ident);
            }
            if (reply != null) {
                reply.writeNoException();
                reply.writeInt(ok ? 1 : 0);
            }
            return true;
        }
        if (code == CODE_WIFI_SCAN_RESULTS) {
            data.enforceInterface(DESCRIPTOR);
            long ident = Binder.clearCallingIdentity();
            List<ScanResult> list = null;
            try {
                list = performWifiScanResults();
            } finally {
                Binder.restoreCallingIdentity(ident);
            }
            if (reply != null) {
                reply.writeNoException();
                if (list != null) {
                    reply.writeInt(1);
                    reply.writeTypedList(list);
                } else {
                    reply.writeInt(0);
                }
            }
            return true;
        }
        if (code == CODE_WIFI_CONNECTION_INFO) {
            data.enforceInterface(DESCRIPTOR);
            long ident = Binder.clearCallingIdentity();
            WifiInfo info = null;
            try {
                info = performWifiConnectionInfo();
            } finally {
                Binder.restoreCallingIdentity(ident);
            }
            if (reply != null) {
                reply.writeNoException();
                reply.writeParcelable(info, 0);
            }
            return true;
        }
        if (code == CODE_SHUTDOWN) {
            data.enforceInterface(DESCRIPTOR);
            if (reply != null) {
                reply.writeNoException();
            }
            new Handler(Looper.getMainLooper()).post(() -> System.exit(0));
            return true;
        }
        return super.onTransact(code, data, reply, flags);
    }

    private static IWifiManager getWifiService() {
        IBinder wb = ServiceManager.getService(Context.WIFI_SERVICE);
        return wb != null ? IWifiManager.Stub.asInterface(wb) : null;
    }

    private static boolean performWifiScan() {
        IWifiManager svc = getWifiService();
        if (svc == null) return false;
        for (String pkg : new String[]{"com.android.shell", "root", "android"}) {
            try {
                boolean ok = (Build.VERSION.SDK_INT >= 30) ? svc.startScan(pkg, null) : svc.startScan(pkg);
                if (ok) return true;
            } catch (Throwable ignored) {
                try {
                    if (svc.startScan(pkg)) return true;
                } catch (Throwable ignored2) {
                }
            }
        }
        return false;
    }

    @SuppressWarnings("unchecked")
    private static List<ScanResult> performWifiScanResults() {
        IWifiManager svc = getWifiService();
        if (svc == null) return null;
        Method m2 = HostPrivilege.findMethod(svc.getClass(), "getScanResults", String.class, String.class);
        Method m2b = HostPrivilege.findMethod(svc.getClass(), "getScanResults", String.class, Bundle.class);
        Method m1 = HostPrivilege.findMethod(svc.getClass(), "getScanResults", String.class);
        for (String pkg : new String[]{"com.android.shell", "root", "android"}) {
            try {
                Object res = null;
                if (m2 != null) res = m2.invoke(svc, pkg, null);
                else if (m2b != null) res = m2b.invoke(svc, pkg, null);
                else if (m1 != null) res = m1.invoke(svc, pkg);
                if (res instanceof List) return (List<ScanResult>) res;
                if (res != null) {
                    Method getList = HostPrivilege.findMethod(res.getClass(), "getList");
                    if (getList != null) {
                        Object list = getList.invoke(res);
                        if (list instanceof List) return (List<ScanResult>) list;
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        return null;
    }

    private static WifiInfo performWifiConnectionInfo() {
        IWifiManager svc = getWifiService();
        if (svc == null) return null;
        for (String pkg : new String[]{"com.android.shell", "root", "android"}) {
            try {
                WifiInfo info = (Build.VERSION.SDK_INT >= 30)
                        ? svc.getConnectionInfo(pkg, null)
                        : svc.getConnectionInfo(pkg);
                if (info != null) return info;
            } catch (Throwable ignored) {
                try {
                    WifiInfo info = svc.getConnectionInfo(pkg);
                    if (info != null) return info;
                } catch (Throwable ignored2) {
                }
            }
        }
        return null;
    }

    /**
     * Entry point for Direct Root mode:
     * {@code CLASSPATH=<apk> /system/bin/app_process /system/bin --nice-name=idroid-priv
     * dev.idroid.panel.PrivilegeRootServer <authority> <userId> <token>}
     */
    public static void main(String[] args) {
        if (args == null || args.length < 3) {
            System.err.println("PrivilegeRootServer: expected <authority> <userId> <token>");
            System.exit(2);
            return;
        }
        final String authority = args[0];
        final int userId;
        try {
            userId = Integer.parseInt(args[1]);
        } catch (NumberFormatException e) {
            System.exit(2);
            return;
        }
        final String token = args[2];

        try {
            if (Looper.getMainLooper() == null) {
                Looper.prepareMainLooper();
            }
        } catch (Throwable ignored) {
        }

        final PrivilegeRootServer server = new PrivilegeRootServer();

        IBinder clientLife = deliverBinderToApp(authority, userId, token, server);
        if (clientLife == null) {
            Log.e(TAG, "Direct Root handshake failed; exiting");
            System.exit(3);
            return;
        }
        try {
            clientLife.linkToDeath(() -> {
                Log.i(TAG, "Client app process died; exiting UID-0 server");
                System.exit(0);
            }, 0);
        } catch (RemoteException e) {
            System.exit(0);
            return;
        }

        Log.i(TAG, "Direct Root server active (uid=" + Os.getuid() + " pid=" + Os.getpid() + ")");
        Looper.loop();
    }

    private static IBinder deliverBinderToApp(String authority, int userId, String token, IBinder server) {
        IBinder amRaw = ServiceManager.getService("activity");
        if (amRaw == null) return null;
        IActivityManager am = IActivityManager.Stub.asInterface(amRaw);
        if (am == null) return null;
        Binder holderToken = new Binder();
        try {
            ContentProviderHolder holder = null;
            try {
                holder = am.getContentProviderExternal(authority, userId, holderToken, "*idroid-priv*");
            } catch (Throwable t) {
                for (Method m : am.getClass().getMethods()) {
                    if ("getContentProviderExternal".equals(m.getName()) && m.getParameterTypes().length == 3) {
                        holder = (ContentProviderHolder) m.invoke(am, authority, userId, holderToken);
                        break;
                    }
                }
            }
            if (holder == null) return null;
            IBinder provRaw = null;
            try {
                if (holder.provider != null) provRaw = holder.provider.asBinder();
            } catch (Throwable t) {
                Field f = holder.getClass().getField("provider");
                Object p = f.get(holder);
                if (p instanceof IInterface) provRaw = ((IInterface) p).asBinder();
            }
            if (provRaw == null) return null;
            IContentProvider prov = ContentProviderNative.asInterface(provRaw);
            if (prov == null) return null;

            Bundle extras = new Bundle();
            extras.putBinder(PrivilegeBinderProvider.KEY_SERVER_BINDER, server);
            Bundle reply = null;
            if (Build.VERSION.SDK_INT >= 31) {
                try {
                    AttributionSource.Builder b = new AttributionSource.Builder(Os.getuid());
                    b.setPackageName("root");
                    if (Build.VERSION.SDK_INT >= 34) {
                        b.setPid(-1);
                    }
                    reply = prov.call(b.build(), authority, PrivilegeBinderProvider.METHOD_REGISTER, token, extras);
                } catch (Throwable ignored) {
                }
            }
            if (reply == null) {
                try {
                    reply = (Build.VERSION.SDK_INT >= 29)
                            ? prov.call("root", authority, PrivilegeBinderProvider.METHOD_REGISTER, token, extras)
                            : prov.call("root", PrivilegeBinderProvider.METHOD_REGISTER, token, extras);
                } catch (Throwable ignored) {
                }
            }
            return reply != null ? reply.getBinder(PrivilegeBinderProvider.KEY_CLIENT_LIFE) : null;
        } catch (Throwable t) {
            Log.e(TAG, "deliverBinderToApp failed", t);
            return null;
        } finally {
            try {
                am.removeContentProviderExternalAsUser(authority, holderToken, userId);
            } catch (Throwable ignored) {
                try {
                    am.removeContentProviderExternal(authority, holderToken);
                } catch (Throwable ignored2) {
                }
            }
        }
    }
}
