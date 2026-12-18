// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;

public final class SendToAndroidStateTest {
    private static int failed = 0;

    private static void check(String name, boolean ok) {
        if (!ok) {
            System.err.println("FAIL: " + name);
            failed++;
        }
    }

    private static Set<String> setOf(String... items) {
        return new HashSet<>(Arrays.asList(items));
    }

    public static void main(String[] args) {
        File a = new File("/root/group-a/File Provider Storage");
        File b = new File("/root/group-b/File Provider Storage");

        // Watcher teardown when leaving iOS (nextStorage == null) or changing container.
        check("unwatch when switching away from iOS", SendToAndroidState.shouldUnwatch(true, a, null));
        check("unwatch when storage path changes", SendToAndroidState.shouldUnwatch(true, a, b));
        check("keep watch when storage unchanged", !SendToAndroidState.shouldUnwatch(true, a, new File(a.getPath())));
        check("no unwatch when not watching", !SendToAndroidState.shouldUnwatch(false, a, null));

        // Idle look with nothing new produces zero prefs writes.
        long since = 10_000L;
        long mark = SendToAndroidState.downloadMark(since, since, Long.MAX_VALUE);
        Set<String> kept = SendToAndroidState.pruneDone(mark, Collections.emptySet());
        check("idle mark unchanged", mark == since);
        check("idle skips prefs write", !SendToAndroidState.downloadsChanged(since, mark, Collections.emptySet(), kept));

        // Out-of-order completion: slow file at t=11000 holds mark behind fast file at t=12000.
        long waiting = 11_000L;
        long markBehind = SendToAndroidState.downloadMark(since, 12_000L, waiting);
        check("mark stops before waiting file", markBehind == 10_999L);
        Set<String> afterFast1 = setOf("fast1.pdf\n42 12000");
        Set<String> kept1 = SendToAndroidState.pruneDone(markBehind, afterFast1);
        check("fast1 retained above mark", kept1.equals(afterFast1));
        check("first fast export writes prefs",
                SendToAndroidState.downloadsChanged(since, markBehind, Collections.emptySet(), kept1));

        // Second fast file exported while slow still waiting: mark == since, but done set grew.
        Set<String> afterFast2 = setOf("fast1.pdf\n42 12000", "fast2.pdf\n99 13000");
        long markSame = SendToAndroidState.downloadMark(markBehind, 13_000L, waiting);
        Set<String> kept2 = SendToAndroidState.pruneDone(markSame, afterFast2);
        check("mark held at 10999", markSame == markBehind);
        check("done set growth still writes prefs when mark == since",
                SendToAndroidState.downloadsChanged(markBehind, markSame, kept1, kept2));

        // Idle tick while slow still waiting skips prefs write.
        check("idle tick with unchanged done set skips write",
                !SendToAndroidState.downloadsChanged(markBehind, markSame, kept2, kept2));

        // Once slow file finishes, mark advances past all files and prunes done set to empty.
        long markDone = SendToAndroidState.downloadMark(markBehind, 13_000L, Long.MAX_VALUE);
        Set<String> afterSlow = setOf("slow.bin\n100 11000", "fast1.pdf\n42 12000", "fast2.pdf\n99 13000");
        Set<String> keptDone = SendToAndroidState.pruneDone(markDone, afterSlow);
        check("mark advances to newest", markDone == 13_000L);
        check("prunes covered entries", keptDone.isEmpty());
        check("advancing mark writes prefs",
                SendToAndroidState.downloadsChanged(markBehind, markDone, kept2, keptDone));

        // Malformed done keys are dropped safely without throwing.
        Set<String> bad = SendToAndroidState.pruneDone(100L, setOf("broken", "a\n1 bad", "ok\n5 200"));
        check("malformed entries ignored cleanly", bad.equals(setOf("ok\n5 200")));

        if (failed > 0) System.exit(1);
        System.out.println("SendToAndroidStateTest: ok");
    }
}
