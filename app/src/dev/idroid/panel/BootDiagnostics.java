// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.PowerManager;
import android.os.SystemClock;

final class BootDiagnostics {
    private Runnable refresh;
    private android.view.View anchor;

    void pause() {
        if (anchor != null) anchor.removeCallbacks(refresh);
    }

    void resume() {
        pause();
        if (refresh != null) refresh.run();
    }

    void show(Activity a) {
        pause();
        Dialogs.Builder builder = Dialogs.builder(a).setTitle(R.string.diag_title)
                .setMessage("").setPositiveButton(android.R.string.ok, null);
        SharedPreferences history = history(a);
        String previous = history.getString("previous", null);
        if (previous != null) builder.setNeutralButton(R.string.boot_previous, (d, which) ->
                Dialogs.builder(a).setTitle(R.string.boot_previous).setMessage(previous)
                        .setPositiveButton(android.R.string.ok, null)
                        .setNeutralButton(R.string.exit_clear, (dialog, button) -> {
                            synchronized (BootDiagnostics.class) {
                                if (previous.equals(history.getString("previous", null)))
                                    history.edit().remove("previous").apply();
                            }
                        }).show());
        Dialogs.Modal dialog = builder.show();
        android.view.View view = dialog.getWindow().getDecorView();
        Runnable tick = new Runnable() {
            public void run() {
                if (!dialog.isShowing() || a.isDestroyed() || a.isFinishing()) return;
                dialog.setMessage(summary(a, Kernel.stats));
                view.postDelayed(this, 1000);
            }
        };
        dialog.setOnDismissListener(d -> {
            view.removeCallbacks(tick);
            if (refresh == tick) {
                refresh = null;
                anchor = null;
            }
        });
        anchor = view;
        refresh = tick;
        tick.run();
    }

    private static String seconds(long stamp, long base) {
        return stamp < 0 ? "—" : String.format("%.1f s", Math.max(0, stamp - base) / 1000.0);
    }

    private static SharedPreferences history(Context c) {
        return c.getSharedPreferences("boot-diagnostics", Context.MODE_PRIVATE);
    }

    // One snapshot, only on a confirmed restart. No logs, screenshots or application names.
    static synchronized void keepPrevious(Context c, String report) {
        String at = java.time.Instant.now().truncatedTo(java.time.temporal.ChronoUnit.SECONDS).toString();
        history(c).edit().putString("previous", at + "\n\n" + report).apply();
    }

    static String summary(Context a, BootStats b) {
        ActivityManager.MemoryInfo m = new ActivityManager.MemoryInfo();
        a.getSystemService(ActivityManager.class).getMemoryInfo(m);
        String heat = "—";
        if (Build.VERSION.SDK_INT >= 29) {
            int status = a.getSystemService(PowerManager.class).getCurrentThermalStatus();
            String[] levels = a.getResources().getStringArray(R.array.diag_heat);
            if (status >= 0 && status < levels.length) heat = levels[status];
        }
        String host = a.getString(R.string.diag_host, m.availMem >> 20, m.totalMem >> 20, heat);
        String boot = a.getString(R.string.diag_none);
        if (b != null) synchronized (b) {
            long now = SystemClock.elapsedRealtime();
            boot = a.getString(R.string.diag_boot,
                    b.ended() ? a.getString(R.string.diag_ended) : seconds(now, b.start),
                    seconds(b.launched, b.start), seconds(b.connected, b.start),
                    seconds(b.first, b.start), seconds(b.ready, b.start),
                    b.last < 0 ? "—" : seconds(now, b.last),
                    b.fps < 0 ? "—" : Long.toString(b.fps),
                    b.sampled < 0 ? "—" : seconds(now, b.sampled),
                    b.launched < 0 ? "—" : b.serviceGpu ? a.getString(R.string.diag_service_gpu)
                            : b.gpu ? "GPU" : "CPU",
                    b.displayHz > 0 ? Integer.toString(b.displayHz) : "—");
        }
        return boot + "\n\n" + host;
    }
}
