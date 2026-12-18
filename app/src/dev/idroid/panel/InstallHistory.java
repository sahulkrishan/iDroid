// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.app.Dialog;
import android.os.Build;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.List;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

final class InstallHistory {
    private final Activity activity;
    private final Device device;
    private final InstallJobs jobs;
    private final LinearLayout rows;
    private final ProgressBar progress;
    private final float scale;
    private final Dialog dialog;
    private final Ui ui;
    private String last;

    static void show(Activity a) {
        if (!a.isFinishing() && !a.isDestroyed()) new InstallHistory(a).open();
    }

    private InstallHistory(Activity a) {
        activity = a;
        ui = new Ui(a);
        device = Device.current(a);
        jobs = new InstallJobs(device.home(a));
        scale = a.getResources().getDisplayMetrics().density;
        rows = column();
        progress = new ProgressBar(a, null, android.R.attr.progressBarStyleHorizontal);
        progress.setIndeterminate(true);
        progress.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(ui.accent));
        dialog = new Dialog(a, R.style.Idroid_Dialog);
    }

    private int dp(int n) { return Math.round(n * scale); }

    private LinearLayout column() {
        LinearLayout v = new LinearLayout(activity);
        v.setOrientation(LinearLayout.VERTICAL);
        return v;
    }

    private TextView label(LinearLayout parent, String text, int size, int color) {
        TextView v = new TextView(activity);
        v.setText(text);
        v.setTextColor(color);
        v.setTextSize(size);
        v.setPadding(0, dp(2), 0, dp(2));
        parent.addView(v, -1, -2);
        return v;
    }

    private void open() {
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout card = column();
        card.setPadding(dp(24), dp(22), dp(24), dp(8));
        TextView title = label(card, activity.getString(R.string.ipa_history), 22, ui.textPrimary);
        title.setGravity(Gravity.START);
        title.setTypeface(android.graphics.Typeface.create("sans-serif-medium",
                android.graphics.Typeface.NORMAL));
        card.addView(progress, -1, dp(12));
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(rows, -1, -2);
        card.addView(scroll, new LinearLayout.LayoutParams(-1, -2, 1));
        label(card, activity.getString(R.string.ipa_note), 12, ui.textSecondary);
        // M3-style right-aligned text action instead of a full-width centered label.
        LinearLayout actions = new LinearLayout(activity);
        actions.setGravity(Gravity.END);
        actions.setPadding(0, dp(4), 0, dp(4));
        TextView close = label(actions, activity.getString(android.R.string.ok), 14, ui.accent);
        close.setLayoutParams(new LinearLayout.LayoutParams(-2, -2));
        close.setMinHeight(dp(40));
        close.setGravity(Gravity.CENTER);
        close.setPadding(dp(14), 0, dp(14), 0);
        android.util.TypedValue outValue = new android.util.TypedValue();
        activity.getTheme().resolveAttribute(android.R.attr.selectableItemBackground, outValue, true);
        if (outValue.resourceId != 0) close.setBackgroundResource(outValue.resourceId);
        close.setOnClickListener(v -> dialog.dismiss());
        card.addView(actions, -1, -2);
        dialog.setContentView(card);
        Window w = dialog.getWindow();
        w.setBackgroundDrawable(ui.sheet(dp(28)));
        if (Build.VERSION.SDK_INT >= 31) w.setBackgroundBlurRadius(dp(20));
        ScheduledThreadPoolExecutor timer = new ScheduledThreadPoolExecutor(1);
        dialog.setOnDismissListener(d -> timer.shutdownNow());
        w.getDecorView().addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            public void onViewAttachedToWindow(View v) { }
            public void onViewDetachedFromWindow(View v) { timer.shutdownNow(); }
        });
        dialog.show();
        int width = Math.min(activity.getResources().getDisplayMetrics().widthPixels - dp(40), dp(390));
        w.setLayout(width, ViewGroup.LayoutParams.WRAP_CONTENT);
        timer.scheduleWithFixedDelay(() -> {
            if (activity.isFinishing() || activity.isDestroyed()) {
                timer.shutdownNow();
                return;
            }
            List<InstallJobs.Job> all = jobs.list();
            activity.runOnUiThread(() -> {
                if (activity.isDestroyed() || activity.isFinishing() || !dialog.isShowing()) {
                    timer.shutdownNow();
                    return;
                }
                render(all);
            });
        }, 0, 450, TimeUnit.MILLISECONDS);
    }

    private void render(List<InstallJobs.Job> all) {
        StringBuilder state = new StringBuilder();
        for (InstallJobs.Job j : all) state.append(j.id).append(j.stage).append(j.bytes).append(j.detail);
        if (state.toString().equals(last)) return;
        last = state.toString();
        rows.removeAllViews();
        boolean active = false;
        if (all.isEmpty()) label(rows, activity.getString(R.string.ipa_none), 15, ui.textPrimary);
        for (InstallJobs.Job j : all) {
            View line = new View(activity);
            line.setBackgroundColor(ui.line);
            rows.addView(line, -1, 1);
            LinearLayout item = column();
            item.setPadding(0,dp(10),0,dp(10));
            rows.addView(item, -1, -2);
            boolean running = !j.finished() && !"recovery".equals(j.stage);
            active |= running;
            int color = running ? ui.textPrimary : stageColor(j.stage);
            TextView name = label(item, j.name, 16, ui.textPrimary);
            name.setMaxLines(2);
            name.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
            label(item, device.words(activity.getString(stage(j.stage))).toString(), 15, color);
            String time = j.id.substring(4,6) + "/" + j.id.substring(6,8) + "  " + j.id.substring(9,11)
                    + ":" + j.id.substring(11,13) + ":" + j.id.substring(13,15);
            if (j.bytes > 0) time += "   ·   " + activity.getString(R.string.ipa_unpacked, Setup.bytes(j.bytes));
            label(item, time, 12, ui.textSecondary);
            if (!j.detail.isEmpty() && !"installed".equals(j.stage)) label(item, detail(j.detail), 13, ui.warn);
        }
        progress.setVisibility(active ? View.VISIBLE : View.INVISIBLE);
    }

    /** The palette's colour for a stage that is not running: done, failed, or in between. */
    private int stageColor(String stage) {
        switch (stage) {
            case "installed": return ui.ok;
            case "failed": case "invalid": case "unpack_failed": return ui.error;
            default: return ui.warn;
        }
    }

    // Keep the daemon receipt unchanged. Unknown diagnostics stay visible verbatim.
    static int executableProblem(String s) {
        if (s.startsWith("Its executable is missing") || s.equals("Its executable is cut short."))
            return R.string.ipa_bad_executable;
        if (s.equals("It has no 64-bit ARM code.")) return R.string.ipa_no_arm64;
        if (s.equals("It is encrypted by the App Store. Only decrypted IPA files can be installed."))
            return R.string.ipa_store_encrypted;
        return 0;
    }

    private String detail(String s) {
        int problem = executableProblem(s);
        if (problem != 0) return activity.getString(problem);
        if (s.startsWith("Its Info.plist")) return activity.getString(R.string.ipa_bad_info);
        if (s.startsWith("The IPA file does not have one app")) return activity.getString(R.string.ipa_bad_payload);
        if (s.startsWith("LaunchServices did not")) return device.words(activity.getString(R.string.ipa_register_reason)).toString();
        if (s.startsWith("Cannot move") || s.startsWith("Cannot preserve"))
            return activity.getString(R.string.ipa_move_reason);
        if (s.startsWith("Installation was interrupted")) return activity.getString(R.string.ipa_interrupted_reason);
        return s;
    }

    private static int stage(String stage) {
        switch (stage) {
            case "queued": return R.string.ipa_queued_job;
            case "unpacking": return R.string.ipa_unpacking;
            case "waiting": return R.string.ipa_waiting;
            case "checking": return R.string.ipa_checking;
            case "moving": return R.string.ipa_moving;
            case "registering": return R.string.ipa_registering;
            case "installed": return R.string.ipa_installed;
            case "restoring": return R.string.ipa_restoring;
            case "restored": return R.string.ipa_restored;
            case "recovery": return R.string.ipa_recovery;
            case "invalid": return R.string.ipa_invalid;
            case "failed": return R.string.ipa_failed;
            case "unpack_failed": return R.string.ipa_unpack_failed;
            case "interrupted": return R.string.ipa_interrupted;
            case "unknown": return R.string.ipa_no_receipt;
            default: return R.string.ipa_result_unknown;
        }
    }
}
