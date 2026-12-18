// SPDX-License-Identifier: GPL-3.0-or-later

package android.app;

import android.content.IContentProvider;
import android.os.Parcel;
import android.os.Parcelable;

public class ContentProviderHolder implements Parcelable {
    public IContentProvider provider;

    public ContentProviderHolder() {
        throw new RuntimeException("Stub!");
    }

    @Override
    public int describeContents() {
        throw new RuntimeException("Stub!");
    }

    @Override
    public void writeToParcel(Parcel dest, int flags) {
        throw new RuntimeException("Stub!");
    }
}
