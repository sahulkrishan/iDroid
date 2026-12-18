// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.res.ColorStateList;
import android.os.SystemClock;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;

/** A quiet way to inspect a slow phone boot. Only an explicit confirmation can restart it. */
final class BootHelp {
    private final Activity activity;
    private final Button button;
    private BootStats shown;
    private Dialogs.Modal dialog;
    private boolean confirming;

    BootHelp(Activity a) {
        activity = a;
        button = new Button(a);
        button.setVisibility(View.GONE);
        button.setAllCaps(false);
        button.setTextColor(a.getColor(R.color.accent));
        button.setBackgroundTintList(ColorStateList.valueOf(a.getColor(R.color.card)));
        button.setOnClickListener(v -> inspect(shown));
        FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        int inset = Math.round(16 * a.getResources().getDisplayMetrics().density);
        p.setMargins(inset, 0, inset, 3 * inset);
        a.addContentView(button, p);
    }

    void hide() {
        shown = null;
        button.setVisibility(View.GONE);
        if (dialog != null) dialog.dismiss();
        dialog = null;
    }

    private static int stage(BootStats.Waiting waiting) {
        switch (waiting) {
            case PREPARATION: return R.string.boot_preparing;
            case PANEL: return R.string.boot_panel;
            case FRAME: return R.string.boot_frame;
            default: return R.string.boot_home;
        }
    }

    // On the activity's foreground frame sample, once a second. No new timer or worker.
    void update() {
        BootStats boot = Kernel.stats;
        long now = SystemClock.elapsedRealtime();
        BootStats.Waiting waiting = boot == null ? null : boot.help(now);
        if (shown != null && (boot != shown || waiting == null)) hide();
        if (waiting == null) return;
        shown = boot;
        String title = activity.getString(stage(waiting), (now - boot.start) / 1000);
        button.setText(activity.getString(R.string.boot_help, title));
        button.setVisibility(View.VISIBLE);
        if (dialog != null && dialog.isShowing() && !confirming) {
            dialog.setTitle(title);
            dialog.setMessage(BootDiagnostics.summary(activity, boot));
            // Never stop a preparation that may still be changing files in the firmware.
            dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setEnabled(waiting != BootStats.Waiting.PREPARATION);
        }
    }

    private boolean current(BootStats boot) {
        return boot != null && boot == shown && boot == Kernel.stats
                && !activity.isFinishing() && !activity.isDestroyed() && !activity.isInPictureInPictureMode()
                && boot.help(SystemClock.elapsedRealtime()) != null;
    }

    private void inspect(BootStats boot) {
        if (!current(boot) || (dialog != null && dialog.isShowing())) return;
        confirming = false;
        dialog = Dialogs.builder(activity).setTitle(R.string.diag_title).setMessage("")
                .setNegativeButton(R.string.boot_wait, null)
                .setNeutralButton(R.string.boot_hide, (d, w) -> {
                    if (current(boot)) { boot.dismissHelp(); hide(); }
                })
                .setPositiveButton(R.string.boot_restart, (d, w) -> confirm(boot)).show();
        update();
    }

    private void confirm(BootStats boot) {
        if (!current(boot)) return;
        confirming = true;
        dialog = Dialogs.builder(activity).setTitle(R.string.nav_confirm_restart)
                .setMessage(R.string.boot_confirm)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.boot_restart, (d, w) -> restart(boot)).show();
    }

    private void restart(BootStats boot) {
        if (!current(boot) || !boot.beginRestart(SystemClock.elapsedRealtime())) return;
        hide();
        Context app = activity.getApplicationContext();
        new Thread(() -> {
            boolean restarted = Kernel.restartWaitingPhone(app, boot);
            activity.runOnUiThread(() -> {
                boot.endRestart();
                if (restarted && !activity.isFinishing() && !activity.isDestroyed()) activity.recreate();
            });
        }, "restart waiting phone").start();
    }
}
