// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;

/**
 * Receives the live {@link IBinder} of {@link PrivilegeRootServer} when launched in Direct Root
 * mode via {@code app_process}. Only UID 0 callers presenting the current process's one-time
 * random handshake token are accepted.
 */
public final class PrivilegeBinderProvider extends ContentProvider {
    static final String AUTHORITY = "dev.idroid.panel.privilege";
    static final String METHOD_REGISTER = "register_root_binder";
    static final String KEY_SERVER_BINDER = "server_binder";
    static final String KEY_CLIENT_LIFE = "client_life";

    private static final Binder CLIENT_LIFE_TOKEN = new Binder();

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        if (!METHOD_REGISTER.equals(method)) return null;
        if (Binder.getCallingUid() != 0) {
            throw new SecurityException("Direct Root binder registration requires UID 0");
        }
        IBinder server = extras != null ? extras.getBinder(KEY_SERVER_BINDER) : null;
        if (!HostPrivilege.acceptDirectRootBinder(arg, server)) {
            throw new SecurityException("Invalid or stale Direct Root handshake");
        }
        Bundle reply = new Bundle();
        reply.putBinder(KEY_CLIENT_LIFE, CLIENT_LIFE_TOKEN);
        return reply;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        return null;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }
}
