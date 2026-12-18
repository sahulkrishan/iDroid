// SPDX-License-Identifier: GPL-3.0-or-later

package android.content;

import android.os.Bundle;
import android.os.IInterface;
import android.os.RemoteException;

public interface IContentProvider extends IInterface {
    Bundle call(String callingPkg, String method, String arg, Bundle extras) throws RemoteException;
    Bundle call(String callingPkg, String authority, String method, String arg, Bundle extras) throws RemoteException;
    Bundle call(AttributionSource attributionSource, String authority, String method, String arg, Bundle extras) throws RemoteException;
}
