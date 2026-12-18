// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

/**
 * The one card-and-row kit the settings and the first-run guide are built from, so that a
 * new setting or a new step looks like every other. Colours come from res/values/colors.xml
 * and the sizes below; nothing here draws a colour of its own.
 *
 * The pieces the two screens share: a card of rows ({@link #card}), a row ({@link #row}),
 * a line of a check ({@link #check}), a block of code ({@link #code}), a button
 * ({@link #button}), and a bar of progress ({@link #progress}). The first-run guide's own
 * layout helpers ({@link #text}, {@link #paragraph}, {@link #label}) ride along, because the
 * guide is nothing but these.
 */
final class Ui {
    final Activity a;
    final int bg, card, line, textPrimary, textSecondary, accent, ok, info, warn, error;
    /** The card's corner, and how tall a row stands. */
    private final int radius, rowHeight;

    Ui(Activity a) {
        this.a = a;
        bg = a.getColor(R.color.bg);
        card = a.getColor(R.color.card);
        line = a.getColor(R.color.line);
        textPrimary = a.getColor(R.color.text_primary);
        textSecondary = a.getColor(R.color.text_secondary);
        accent = a.getColor(R.color.accent);
        ok = a.getColor(R.color.ok);
        info = a.getColor(R.color.info);
        warn = a.getColor(R.color.warn);
        error = a.getColor(R.color.error);
        radius = dp(22);
        rowHeight = dp(58);
    }

    int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, a.getResources().getDisplayMetrics()));
    }

    private static int shade(int color, float blackRatio) {
        int a = Color.alpha(color);
        int r = (int) (Color.red(color) * (1f - blackRatio));
        int g = (int) (Color.green(color) * (1f - blackRatio));
        int b = (int) (Color.blue(color) * (1f - blackRatio));
        return Color.argb(a, r, g, b);
    }

    private static int tint(int color, float whiteRatio) {
        int a = Color.alpha(color);
        int r = (int) (Color.red(color) + (255 - Color.red(color)) * whiteRatio);
        int g = (int) (Color.green(color) + (255 - Color.green(color)) * whiteRatio);
        int b = (int) (Color.blue(color) + (255 - Color.blue(color)) * whiteRatio);
        return Color.argb(a, r, g, b);
    }

    /**
     * Keeps a page's single column to a comfortable width on a large screen: a list stretched
     * over a tablet reads worse than one with margins. Below that width nothing changes.
     */
    void column(LinearLayout body) {
        if (a.getResources().getConfiguration().screenWidthDp <= 600) return;
        int width = dp(600);
        ViewGroup.LayoutParams existing = body.getLayoutParams();
        if (existing instanceof FrameLayout.LayoutParams) {
            FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) existing;
            p.width = width;
            p.gravity = Gravity.CENTER_HORIZONTAL;
            body.setLayoutParams(p);
        } else if (existing instanceof LinearLayout.LayoutParams) {
            LinearLayout.LayoutParams p = (LinearLayout.LayoutParams) existing;
            p.width = width;
            p.gravity = Gravity.CENTER_HORIZONTAL;
            body.setLayoutParams(p);
        } else {
            FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(
                    width, ViewGroup.LayoutParams.WRAP_CONTENT);
            p.gravity = Gravity.CENTER_HORIZONTAL;
            body.setLayoutParams(p);
        }
    }

    /** The guide's words, for the device the app is now (Device.words). */
    CharSequence words(CharSequence s) {
        return Device.current(a).words(s);
    }

    // ---- text ----

    /** A plain label in the given size and colour. */
    TextView label(LinearLayout parent, CharSequence s, float sp, int color) {
        TextView t = new TextView(a);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        t.setLineSpacing(0, 1.15f);
        parent.addView(t);
        return t;
    }

    /** A line of the guide's prose, spaced from what is above it by {@code top}. */
    TextView text(LinearLayout parent, CharSequence s, float sp, int color, int top) {
        TextView t = new TextView(a);
        t.setText(words(s));
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        t.setLineSpacing(0, 1.2f);
        parent.addView(t, wrap(top));
        return t;
    }

    /** A grey paragraph under a card (the about and license pages). */
    void paragraph(LinearLayout parent, CharSequence s) {
        TextView t = label(parent, s, 14, textSecondary);
        t.setPadding(dp(4), dp(16), dp(4), 0);
    }

    // ---- cards and rows ----

    /** A card of rows, with a heading above it if one is given. Added to {@code body}. */
    LinearLayout card(LinearLayout body, String heading) {
        return card(body, heading, 0);
    }

    /**
     * The same card, its outline in {@code stroke} where that is not 0: the one the start
     * notice is framed with, so that the page reads as one warning rather than two cards.
     */
    LinearLayout card(LinearLayout body, String heading, int stroke) {
        if (heading != null) {
            TextView h = label(body, heading, 13, textSecondary);
            h.setPadding(dp(18), dp(14), dp(18), dp(2));
            h.setTag("setting:" + heading);
        }
        LinearLayout g = new LinearLayout(a);
        g.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bgDrawable = new GradientDrawable();
        bgDrawable.setColor(card);
        bgDrawable.setCornerRadius(radius);
        if (stroke != 0) bgDrawable.setStroke(dp(2), stroke);
        g.setBackground(bgDrawable);
        g.setClipToOutline(true);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(heading != null ? 6 : 12);
        body.addView(g, lp);
        return g;
    }

    /**
     * A row of a card: its label, a line under it if given (returned, to change), a chevron
     * and a tap. The separator above a row after the first is the card's own hairline.
     */
    TextView row(LinearLayout group, String label, String detail, View.OnClickListener click) {
        return row(group, label, detail, 0, click);
    }

    /** An optional help message, opened independently of the row's action. */
    TextView row(LinearLayout group, String label, String detail, int help, View.OnClickListener click) {
        separator(group);
        LinearLayout r = createRow(label, detail, chevron(), dp(12), dp(12), click);
        TextView d = detail != null ? (TextView) ((LinearLayout) r.getChildAt(0)).getChildAt(1) : null;
        if (help == 0) {
            group.addView(r);
        } else {
            // 说明按钮和主操作并排，查看说明时不会触发设置变更或日志收集。
            LinearLayout actions = new LinearLayout(a);
            actions.addView(r, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
            ImageButton info = new ImageButton(a);
            info.setBackground(ripple());
            info.setImageResource(R.drawable.ic_ui_info);
            info.setScaleType(ImageButton.ScaleType.CENTER_INSIDE);
            info.setColorFilter(accent);
            info.setContentDescription(a.getString(R.string.settings_help_button, label));
            info.setTooltipText(info.getContentDescription());
            info.setOnClickListener(v -> Dialogs.builder(a)
                    .setTitle(label).setMessage(help).setPositiveButton(android.R.string.ok, null).show());
            actions.addView(info, new LinearLayout.LayoutParams(dp(48), LinearLayout.LayoutParams.MATCH_PARENT));
            group.addView(actions);
        }
        return d;
    }

    /**
     * A row that carries a view on its right instead of a chevron (a switch, a value): the
     * label on the left, the view on the right, the whole row tappable if asked.
     */
    void controlRow(LinearLayout group, String label, String detail, View control,
                    View.OnClickListener click) {
        separator(group);
        group.addView(createRow(label, detail, control, dp(8), dp(16), click));
    }

    /** HyperOS-style home row with a rounded colour icon. */
    TextView leadingRow(LinearLayout group, int iconRes, int color,
                        String title, String detail, String value, View.OnClickListener click) {
        if (group.getChildCount() > 0) separator(group, dp(63));

        LinearLayout trailing = new LinearLayout(a);
        trailing.setGravity(Gravity.CENTER_VERTICAL);
        if (value != null && !value.isEmpty()) {
            TextView valueView = label(trailing, value, 15, textSecondary);
            valueView.setMaxWidth(dp(168));
            valueView.setSingleLine(true);
            valueView.setEllipsize(android.text.TextUtils.TruncateAt.END);
        }
        if (click != null) trailing.addView(chevron());

        LinearLayout row = createRow(title, detail, trailing, dp(11), dp(16), click);
        ImageView leading = new ImageView(a);
        leading.setImageResource(iconRes);
        leading.setColorFilter(Color.WHITE);
        leading.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
        leading.setPadding(0, 0, 0, 0);
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.RECTANGLE);
        bg.setCornerRadius(dp(11));
        bg.setColor(color);
        leading.setBackground(bg);
        LinearLayout.LayoutParams iconParams = new LinearLayout.LayoutParams(dp(35), dp(35));
        iconParams.rightMargin = dp(12);
        row.addView(leading, 0, iconParams);
        group.addView(row);
        return detail != null
                ? (TextView) ((LinearLayout) row.getChildAt(1)).getChildAt(1)
                : null;
    }

    private LinearLayout createRow(String label, String detail, View trailing,
                                   int padV, int padRight, View.OnClickListener click) {
        LinearLayout r = new LinearLayout(a);
        if (label != null) r.setTag("setting:" + label);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setPadding(dp(16), padV, padRight, padV);
        r.setMinimumHeight(rowHeight);
        if (click != null) {
            r.setBackground(ripple());
            r.setOnClickListener(click);
            r.setOnTouchListener((v, event) -> {
                switch (event.getActionMasked()) {
                    case android.view.MotionEvent.ACTION_DOWN:
                        v.animate().cancel();
                        v.animate().scaleX(0.985f).scaleY(0.985f).setDuration(70)
                                .setInterpolator(new android.view.animation.DecelerateInterpolator(1.5f)).start();
                        break;
                    case android.view.MotionEvent.ACTION_UP:
                    case android.view.MotionEvent.ACTION_CANCEL:
                        v.animate().cancel();
                        v.animate().scaleX(1f).scaleY(1f).setDuration(120)
                                .setInterpolator(new android.view.animation.DecelerateInterpolator())
                                .start();
                        break;
                    default:
                        break;
                }
                return false;
            });
        }
        LinearLayout texts = new LinearLayout(a);
        texts.setOrientation(LinearLayout.VERTICAL);
        label(texts, label, 17, textPrimary);
        if (detail != null) label(texts, detail, 13, textSecondary);
        r.addView(texts, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        r.addView(trailing);
        return r;
    }

    /**
     * A row that is on or off: the label and its explanation on the left, a switch on the
     * right, and a tap anywhere on the row flipping it. What the settings use for a choice
     * with two states, instead of a row whose detail words change.
     */
    Switch switchRow(LinearLayout group, String label, String detail, boolean on,
                     CompoundButton.OnCheckedChangeListener changed) {
        Switch toggle = new Switch(a);
        toggle.setChecked(on);
        toggle.setOnCheckedChangeListener(changed);
        controlRow(group, label, detail, toggle, v -> toggle.toggle());
        return toggle;
    }

    /** A grey note at the foot of a card: what applies at the next boot, a default, a caveat. */
    void footer(LinearLayout card, CharSequence note) {
        TextView t = label(card, note, 13, textSecondary);
        t.setPadding(dp(16), dp(2), dp(16), dp(14));
    }

    /** A line of a check: a mark in the colour of the verdict, what was checked, the finding. */
    void check(LinearLayout body, CharSequence label, String finding, int color) {
        LinearLayout row = new LinearLayout(a);
        row.setTag("setting:" + label);
        ImageView mark = new ImageView(a);
        int icon = color == ok ? R.drawable.ic_ui_check_circle
                : color == error ? R.drawable.ic_ui_error
                : color == info ? R.drawable.ic_ui_info
                : R.drawable.ic_ui_warning;
        mark.setImageResource(icon);
        mark.setColorFilter(color);
        mark.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
        LinearLayout.LayoutParams markParams =
                new LinearLayout.LayoutParams(dp(26), dp(26));
        markParams.rightMargin = dp(10);
        row.addView(mark, markParams);
        LinearLayout words = new LinearLayout(a);
        words.setOrientation(LinearLayout.VERTICAL);
        TextView l = new TextView(a);
        l.setText(words(label));
        l.setTextColor(textPrimary);
        l.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        l.setTypeface(Typeface.DEFAULT_BOLD);
        words.addView(l);
        TextView f = new TextView(a);
        f.setText(words(finding));
        f.setTextColor(color == ok ? textSecondary : color);
        f.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        words.addView(f);
        row.addView(words, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        body.addView(row, wrap(dp(16)));
    }

    /**
     * A row of a card that says something rather than going somewhere: its label and a line
     * under it, with no chevron and nothing to tap (the start notice's "what to expect").
     */
    void noteRow(LinearLayout group, CharSequence title, CharSequence detail) {
        separator(group);
        LinearLayout r = new LinearLayout(a);
        r.setOrientation(LinearLayout.VERTICAL);
        r.setPadding(dp(16), dp(12), dp(16), dp(12));
        TextView l = label(r, title, 16, textPrimary);
        l.setTypeface(Typeface.DEFAULT_BOLD);
        l.setText(words(title));
        if (detail != null) {
            TextView d = label(r, detail, 14, warn);
            d.setText(words(detail));
        }
        group.addView(r);
    }

    /** A block of code: monospaced, selectable, on the card's own colour. */
    TextView code(LinearLayout parent, String s) {
        TextView t = new TextView(a);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        t.setTextColor(textPrimary);
        t.setLineSpacing(0, 1.2f);
        t.setTypeface(Typeface.MONOSPACE);
        t.setTextIsSelectable(true);
        GradientDrawable bgDrawable = new GradientDrawable();
        bgDrawable.setColor(card);
        bgDrawable.setCornerRadius(dp(8));
        t.setBackground(bgDrawable);
        t.setPadding(dp(12), dp(10), dp(12), dp(10));
        parent.addView(t, wrap(dp(12)));
        return t;
    }

    /** A bar of progress, from 0 to 1000 (a permille), added to {@code parent}. */
    ProgressBar progress(LinearLayout parent, int top) {
        ProgressBar p = new ProgressBar(a, null, android.R.attr.progressBarStyleHorizontal);
        p.setMax(1000);
        p.setProgressTintList(ColorStateList.valueOf(accent));
        p.setProgressBackgroundTintList(ColorStateList.valueOf(line));
        parent.addView(p, wrap(top));
        return p;
    }

    // ---- buttons (the guide's own) ----

    /** A secondary button: the card's colour, the accent's words. */
    Button button(LinearLayout parent, String label, View.OnClickListener click) {
        Button b = new Button(a);
        b.setText(words(label));
        b.setAllCaps(false);
        b.setOnClickListener(click);
        b.setBackgroundTintList(ColorStateList.valueOf(card));
        b.setTextColor(accent);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(8);
        lp.rightMargin = dp(8);
        parent.addView(b, lp);
        return b;
    }

    /** The guide's forward button: filled with the accent. */
    void primary(Button b) {
        b.setAllCaps(false);
        b.setBackgroundTintList(ColorStateList.valueOf(accent));
        b.setTextColor(Color.BLACK);
        b.setMinWidth(dp(120));
    }

    /** The guide's back button: flat, in the secondary grey. */
    void flat(Button b) {
        b.setAllCaps(false);
        b.setBackgroundTintList(ColorStateList.valueOf(bg));
        b.setTextColor(textSecondary);
    }

    // ---- the pieces both screens reach for ----

    /** A full-width layout parameter with a top margin. */
    LinearLayout.LayoutParams wrap(int top) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.topMargin = top;
        return lp;
    }

    /** The hairline above a row, inset from the card's edge, when the card already has one. */
    private void separator(LinearLayout group) {
        separator(group, dp(16));
    }

    private void separator(LinearLayout group, int leftMarginPx) {
        if (group.getChildCount() == 0) return;
        View v = new View(a);
        v.setTag("home_separator");
        v.setBackgroundColor(line);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 1);
        lp.leftMargin = leftMarginPx;
        group.addView(v, lp);
    }

    private ImageView chevron() {
        ImageView chevron = new ImageView(a);
        chevron.setImageResource(R.drawable.ic_ui_chevron);
        chevron.setColorFilter(textSecondary);
        chevron.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
        chevron.setPadding(dp(8), 0, 0, dp(2));
        // The row's own words say where it goes; the glyph itself is punctuation to a reader.
        chevron.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return chevron;
    }

    private Drawable ripple() {
        int rippleColor = (textPrimary & 0x00FFFFFF) | 0x22000000;
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), null,
                new ColorDrawable(textPrimary));
    }

    // ---- the glass sheet (the install history, the guest quick actions) ----

    /**
     * The rounded sheet a dialog floats on: the palette's glass, a hairline round it. The
     * install history and the guest quick actions both use this one, so the two read alike.
     */
    GradientDrawable sheet(int radius) {
        return glass(radius, a.getColor(R.color.glass_top), a.getColor(R.color.glass_bottom),
                a.getColor(R.color.glass_line));
    }

    /**
     * A rounded sheet of the two colours (top then bottom): a tile, a card, a dialog's back.
     */
    static GradientDrawable glass(int radius, int top, int bottom) {
        return glass(radius, top, bottom, 0x77ffffff);
    }

    private static GradientDrawable glass(int radius, int top, int bottom, int stroke) {
        GradientDrawable bgDrawable = new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
                new int[] {top, bottom});
        bgDrawable.setCornerRadius(radius);
        bgDrawable.setStroke(1, stroke);
        return bgDrawable;
    }

    /**
     * A custom bottom-sheet single-choice picker in the app's glass/rounded visual language:
     * no framework Dialogs.Modal list items, a grabber, accent check on the selected row and a
     * slide-up/fade animation. Used by every settings dropdown.
     */
    android.app.Dialog choose(CharSequence title, String[] labels, int checked, ChoiceChoice picked) {
        final android.app.Dialog dialog = new android.app.Dialog(a);
        dialog.requestWindowFeature(android.view.Window.FEATURE_NO_TITLE);
        dialog.setCanceledOnTouchOutside(true);

        FrameLayout wrap = new FrameLayout(a);
        wrap.setPadding(dp(10), 0, dp(10), dp(14));

        LinearLayout sheet = new LinearLayout(a);
        sheet.setOrientation(LinearLayout.VERTICAL);
        sheet.setBackground(sheet(dp(26)));
        sheet.setClipToOutline(true);
        sheet.setPadding(dp(6), dp(8), dp(6), dp(8));

        View grab = new View(a);
        GradientDrawable grabBg = new GradientDrawable();
        grabBg.setColor(line);
        grabBg.setCornerRadius(dp(2));
        grab.setBackground(grabBg);
        LinearLayout.LayoutParams glp = new LinearLayout.LayoutParams(dp(38), dp(4));
        glp.gravity = Gravity.CENTER_HORIZONTAL;
        glp.topMargin = dp(2);
        glp.bottomMargin = dp(6);
        sheet.addView(grab, glp);

        if (title != null && title.length() > 0) {
            TextView head = new TextView(a);
            head.setText(title);
            head.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
            head.setTextColor(textPrimary);
            head.setTypeface(Typeface.DEFAULT_BOLD);
            head.setGravity(Gravity.CENTER);
            head.setPadding(dp(16), dp(8), dp(16), dp(10));
            sheet.addView(head);
        }

        ScrollView choices = new ScrollView(a);
        choices.setVerticalScrollBarEnabled(false);
        LinearLayout list = new LinearLayout(a);
        list.setOrientation(LinearLayout.VERTICAL);
        choices.addView(list, new FrameLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        if (labels.length > 8) {
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, dp(54 * 8));
            sheet.addView(choices, clp);
        } else {
            sheet.addView(choices, new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        }

        for (int i = 0; i < labels.length; i++) {
            final int which = i;
            boolean selected = i == checked;
            LinearLayout row = new LinearLayout(a);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setMinimumHeight(dp(52));
            row.setPadding(dp(16), dp(11), dp(14), dp(11));
            row.setBackground(ripple());
            row.setContentDescription(labels[i]);
            row.setSelected(selected);
            row.setAccessibilityDelegate(new View.AccessibilityDelegate() {
                @Override
                public void onInitializeAccessibilityNodeInfo(View host, AccessibilityNodeInfo info) {
                    super.onInitializeAccessibilityNodeInfo(host, info);
                    info.setClassName("android.widget.RadioButton");
                    info.setCheckable(true);
                    info.setChecked(selected);
                }

                @Override
                public void onInitializeAccessibilityEvent(View host, AccessibilityEvent event) {
                    super.onInitializeAccessibilityEvent(host, event);
                    event.setClassName("android.widget.RadioButton");
                    event.setChecked(selected);
                }
            });
            TextView label = new TextView(a);
            label.setText(labels[i]);
            label.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
            label.setTextColor(selected ? accent : textPrimary);
            if (selected) label.setTypeface(Typeface.DEFAULT_BOLD);
            row.addView(label, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
            if (selected) {
                ImageView mark = new ImageView(a);
                mark.setImageResource(R.drawable.ic_ui_check_circle);
                mark.setColorFilter(accent);
                mark.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
                row.addView(mark, new LinearLayout.LayoutParams(dp(22), dp(22)));
            }
            row.setOnClickListener(v -> {
                if (dialog.isShowing()) dialog.dismiss();
                picked.onChoice(which);
            });
            list.addView(row, new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        }

        View divider = new View(a);
        divider.setBackgroundColor(line);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, Math.max(1, dp(0.5f)));
        dlp.leftMargin = dp(14);
        dlp.rightMargin = dp(14);
        dlp.topMargin = dp(4);
        sheet.addView(divider, dlp);

        TextView cancel = new TextView(a);
        cancel.setText(android.R.string.cancel);
        cancel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        cancel.setTextColor(accent);
        cancel.setTypeface(Typeface.DEFAULT_BOLD);
        cancel.setGravity(Gravity.CENTER);
        cancel.setMinHeight(dp(52));
        cancel.setBackground(ripple());
        cancel.setOnClickListener(v -> dialog.dismiss());
        sheet.addView(cancel, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(52)));

        FrameLayout.LayoutParams sheetLp = new FrameLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        sheetLp.gravity = Gravity.BOTTOM;
        wrap.addView(sheet, sheetLp);
        dialog.setContentView(wrap);

        android.view.Window w = dialog.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(0));
            w.setGravity(Gravity.BOTTOM);
            w.setWindowAnimations(R.style.Animation_Idroid_Sheet);
            android.view.WindowManager.LayoutParams lp = w.getAttributes();
            lp.width = android.view.WindowManager.LayoutParams.MATCH_PARENT;
            lp.height = android.view.WindowManager.LayoutParams.WRAP_CONTENT;
            lp.gravity = Gravity.BOTTOM;
            lp.dimAmount = 0.28f;
            lp.flags |= android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND;
            // Frost the activity behind the sheet (Android 12+ / HyperOS cross-window blur).
            if (android.os.Build.VERSION.SDK_INT >= 31) {
                lp.flags |= android.view.WindowManager.LayoutParams.FLAG_BLUR_BEHIND;
                w.setBackgroundBlurRadius(dp(22));
            }
            w.setAttributes(lp);
        }
        // Also blur the activity itself so the frosted backdrop works even if the OEM
        // disables cross-window blur.
        final View backdrop = a.getWindow() != null ? a.getWindow().getDecorView() : null;
        if (android.os.Build.VERSION.SDK_INT >= 31 && backdrop != null) {
            Dialogs.blurBackdrop(backdrop, dp(10));
        }
        dialog.setOnDismissListener(d -> {
            if (android.os.Build.VERSION.SDK_INT >= 31 && backdrop != null) {
                Dialogs.unblurBackdrop(backdrop);
            }
        });
        dialog.show();
        return dialog;
    }

    interface ChoiceChoice {
        void onChoice(int which);
    }
}
