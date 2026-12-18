// SPDX-License-Identifier: GPL-3.0-or-later

package android.content;

import android.os.Binder;
import android.os.IBinder;

public abstract class ContentProviderNative extends Binder implements IContentProvider {
    public static IContentProvider asInterface(IBinder obj) {
        throw new RuntimeException("Stub!");
    }
}
