// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;

/** Pure-Java state transitions and download-mark pruning for {@link SendToAndroid}. */
final class SendToAndroidState {
    private SendToAndroidState() {}

    static boolean shouldUnwatch(boolean hasWatch, File lastStorage, File nextStorage) {
        if (!hasWatch) return false;
        return nextStorage == null || !nextStorage.equals(lastStorage);
    }

    static long downloadMark(long since, long newest, long waiting) {
        return waiting == Long.MAX_VALUE ? newest : Math.max(since, Math.min(newest, waiting - 1));
    }

    static Set<String> pruneDone(long mark, Set<String> currentDone) {
        if (currentDone == null || currentDone.isEmpty()) return Collections.emptySet();
        Set<String> kept = new HashSet<>();
        for (String k : currentDone) {
            int nl = k.indexOf('\n');
            if (nl < 0) continue;
            String[] parts = k.substring(nl + 1).split(" ");
            if (parts.length == 2) {
                try {
                    if (Long.parseLong(parts[1]) > mark) kept.add(k);
                } catch (NumberFormatException ignored) {
                }
            }
        }
        return kept;
    }

    static boolean downloadsChanged(long since, long mark, Set<String> storedDone, Set<String> kept) {
        Set<String> prev = storedDone != null ? storedDone : Collections.emptySet();
        return mark != since || !kept.equals(prev);
    }
}
