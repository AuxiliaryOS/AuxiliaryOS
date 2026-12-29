// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.annotation.DrawableRes;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.widget.PopupMenu;
import androidx.core.view.ViewCompat;

import com.google.android.material.materialswitch.MaterialSwitch;

import java.util.List;
import java.util.function.IntConsumer;

import cn.classfun.auxos.launcher.R;

/** The launcher's design: its colours, and the parts that its screens are made of. */
public final class Ui {
    public static final int GROUND = 0xFF0E1116;
    public static final int PANE = 0xFF12151B; // the tablet's side panes
    public static final int CARD = 0xFF161A21;
    public static final int DIALOG = 0xFF1B2029;
    public static final int SUMMARY = 0xFF12161C;
    public static final int LOG = 0xFF090B0F;
    public static final int LOG_BORDER = 0xFF1D222B;
    public static final int LOG_TEXT = 0xFFB7C0CE;
    public static final int LINE = 0xFF232833; // card borders, dividers
    public static final int LINE2 = 0xFF2C323D;
    public static final int OUTLINE = 0xFF3A414E;
    public static final int SELECTED = 0xFF1C2431;
    public static final int ICON_BACK = 0xFF232A36;
    public static final int TEXT = 0xFFE6E9EF;
    public static final int SUB = 0xFFC3CAD6;
    public static final int MUTED = 0xFF9BA4B4;
    public static final int ICON = 0xFFC9D0DC;
    public static final int DIM = 0xFF5C6472;
    public static final int ACCENT = 0xFF4DA6FF; // the logo blue
    public static final int FILL = 0xFF1A73D9; // filled buttons: white text passes 4.5:1
    public static final int GREEN = 0xFF4FCB8D;
    public static final int ORANGE = 0xFFF2A14A;
    public static final int RED = 0xFFFF8A8A;

    public static final int MATCH = ViewGroup.LayoutParams.MATCH_PARENT;
    public static final int WRAP = ViewGroup.LayoutParams.WRAP_CONTENT;

    public final Context context;
    /** On the tablet layouts: slightly larger type and corners. */
    public final boolean large;
    public final float body;
    private final float density;

    public Ui(@NonNull Context context, boolean large) {
        this.context = context;
        this.large = large;
        body = large ? 16 : 15;
        density = context.getResources().getDisplayMetrics().density;
    }

    public int dp(float value) {
        return Math.round(value * density);
    }

    /** The colour, faint enough for a ground. */
    public static int tint(int color) {
        return color & 0xFFFFFF | 0x24000000;
    }

    // ---- shapes

    @NonNull
    public GradientDrawable shape(int fill, int stroke, float radius) {
        var shape = new GradientDrawable();
        shape.setColor(fill);
        if (stroke != 0) shape.setStroke(dp(1), stroke);
        shape.setCornerRadius(dp(radius));
        return shape;
    }

    /** Makes it a button: on `ground`, which may be null, and with rounded corners. */
    public void clickable(@NonNull View view, @Nullable Drawable ground, float radius, @NonNull Runnable action) {
        view.setBackground(new RippleDrawable(ColorStateList.valueOf(0x22FFFFFF), ground, shape(Color.WHITE, 0, radius)));
        view.setOnClickListener(v -> action.run());
    }

    // ---- boxes

    /** Lays its children out with `gap` between them. */
    @NonNull
    private LinearLayout box(int orientation, float gap) {
        var box = new LinearLayout(context);
        box.setOrientation(orientation);
        box.setBaselineAligned(false);
        if (gap > 0) {
            var space = new GradientDrawable();
            space.setSize(dp(gap), dp(gap));
            space.setColor(Color.TRANSPARENT);
            box.setDividerDrawable(space);
            box.setShowDividers(LinearLayout.SHOW_DIVIDER_MIDDLE);
        }
        return box;
    }

    @NonNull
    public LinearLayout column(float gap) {
        return box(LinearLayout.VERTICAL, gap);
    }

    /** Its children are centred vertically. */
    @NonNull
    public LinearLayout row(float gap) {
        var row = box(LinearLayout.HORIZONTAL, gap);
        row.setGravity(Gravity.CENTER_VERTICAL);
        return row;
    }

    public void pad(@NonNull View view, float start, float top, float end, float bottom) {
        view.setPaddingRelative(dp(start), dp(top), dp(end), dp(bottom));
    }

    @NonNull
    public static LinearLayout.LayoutParams fill() {
        return new LinearLayout.LayoutParams(MATCH, WRAP);
    }

    /** The rest of the row. */
    @NonNull
    public static LinearLayout.LayoutParams wide() {
        return new LinearLayout.LayoutParams(0, WRAP, 1);
    }

    /** The rest of the column. */
    @NonNull
    public static LinearLayout.LayoutParams tall() {
        return new LinearLayout.LayoutParams(MATCH, 0, 1);
    }

    @NonNull
    public LinearLayout.LayoutParams size(float width, float height) {
        return new LinearLayout.LayoutParams(width < 0 ? (int) width : dp(width), height < 0 ? (int) height : dp(height));
    }

    /** Out of where it is now, to be put somewhere else. */
    @NonNull
    public static <T extends View> T detach(@NonNull T view) {
        if (view.getParent() instanceof ViewGroup parent) parent.removeView(view);
        return view;
    }

    // ---- text and icons

    @NonNull
    public TextView text(@Nullable CharSequence text, int color, float size) {
        var view = new TextView(context);
        view.setText(text);
        view.setTextColor(color);
        view.setTextSize(size);
        return view;
    }

    @NonNull
    public TextView title(@NonNull CharSequence text, float size) {
        var view = text(text, TEXT, size);
        view.setTypeface(Typeface.DEFAULT_BOLD);
        ViewCompat.setAccessibilityHeading(view, true);
        return view;
    }

    @NonNull
    public static TextView medium(@NonNull TextView view) {
        view.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return view;
    }

    @NonNull
    public static TextView mono(@NonNull TextView view) {
        view.setTypeface(Typeface.MONOSPACE);
        return view;
    }

    @NonNull
    public static TextView oneLine(@NonNull TextView view, @NonNull TextUtils.TruncateAt cut) {
        view.setSingleLine(true);
        view.setEllipsize(cut);
        return view;
    }

    @NonNull
    public ImageView icon(@DrawableRes int icon, int color, float size) {
        var view = new ImageView(context);
        view.setImageResource(icon);
        view.setColorFilter(color);
        view.setLayoutParams(size(size, size));
        return view;
    }

    // ---- parts

    @NonNull
    public LinearLayout card() {
        var card = column(0);
        card.setBackground(shape(CARD, LINE, large ? 18 : 16));
        card.setClipToOutline(true);
        pad(card, 16, 4, 16, 4);
        return card;
    }

    @NonNull
    public TextView label(@NonNull CharSequence text) {
        var label = text(text, MUTED, 13);
        pad(label, 0, 8, 0, 2);
        return label;
    }

    /** A line of a card that says how things are. */
    @NonNull
    public TextView note(@NonNull CharSequence text) {
        var note = text(text, MUTED, 13);
        pad(note, 0, 12, 0, 12);
        return note;
    }

    @NonNull
    public View divider() {
        var line = new View(context);
        line.setBackgroundColor(LINE);
        line.setLayoutParams(new LinearLayout.LayoutParams(MATCH, dp(1)));
        return line;
    }

    @NonNull
    public TextView pill(@NonNull CharSequence text, int color) {
        var pill = medium(text(text, color, 12));
        pill.setBackground(shape(tint(color), 0, 20));
        pad(pill, 10, 3, 10, 3);
        return pill;
    }

    /** A row of a card: all of it is the button if there is an `action`. */
    @NonNull
    public LinearLayout entry(@Nullable Runnable action) {
        var row = row(12);
        row.setMinimumHeight(dp(52));
        row.setLayoutParams(fill());
        if (action != null) clickable(row, null, 10, action);
        return row;
    }

    @NonNull
    public View toggle(@NonNull String title, boolean on, @NonNull Runnable action) {
        var row = entry(action);
        row.addView(text(title, TEXT, body), wide());
        var button = new MaterialSwitch(context);
        button.setChecked(on);
        button.setClickable(false);
        button.setFocusable(false);
        button.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        row.addView(button);
        ViewCompat.setStateDescription(row, context.getString(on ? R.string.c_on : R.string.c_off));
        return row;
    }

    @NonNull
    public View link(@NonNull String title, @Nullable String trailing, @NonNull Runnable action) {
        var row = entry(action);
        row.addView(text(title, TEXT, body), wide());
        if (trailing != null) row.addView(mono(text(trailing, MUTED, 13)));
        row.addView(icon(R.drawable.ic_line_chevron, MUTED, 18));
        return row;
    }

    @NonNull
    public LinearLayout info(@NonNull String title, @NonNull String value) {
        var row = entry(null);
        row.setMinimumHeight(dp(44));
        row.addView(text(title, TEXT, body));
        var shown = mono(text(value, SUB, 13));
        shown.setGravity(Gravity.END);
        shown.setTextIsSelectable(true);
        row.addView(shown, wide());
        return row;
    }

    /** At the end of a row, flush with the edge of the card. */
    @NonNull
    public TextView action(@NonNull String text, @NonNull Runnable action) {
        var view = medium(text(text, ACCENT, 14));
        view.setGravity(Gravity.CENTER);
        view.setMinHeight(dp(44));
        pad(view, 12, 0, 12, 0);
        clickable(view, null, 10, action);
        var at = new LinearLayout.LayoutParams(WRAP, WRAP);
        at.setMarginEnd(-dp(12));
        view.setLayoutParams(at);
        return view;
    }

    @NonNull
    public ImageView iconButton(@DrawableRes int icon, @NonNull String description, int color, @NonNull Runnable action) {
        var view = icon(icon, color, 44);
        int side = dp(11);
        view.setPadding(side, side, side, side);
        view.setContentDescription(description);
        clickable(view, null, 22, action);
        return view;
    }

    @NonNull
    private TextView button(@NonNull String text, int color, @NonNull Drawable ground, float radius, boolean enabled, @NonNull Runnable action) {
        var view = medium(text(text, color, 16));
        view.setGravity(Gravity.CENTER);
        view.setMinHeight(dp(52));
        pad(view, 12, 6, 12, 6);
        clickable(view, ground, radius, action);
        view.setEnabled(enabled);
        view.setLayoutParams(fill());
        return view;
    }

    @NonNull
    public TextView filled(@NonNull String text, boolean enabled, @NonNull Runnable action) {
        return button(text, enabled ? Color.WHITE : DIM, shape(enabled ? FILL : LINE, 0, 14), 14, enabled, action);
    }

    @NonNull
    public TextView outlined(@NonNull String text, int color, boolean enabled, @NonNull Runnable action) {
        return button(text, enabled ? color : DIM, shape(Color.TRANSPARENT, enabled ? OUTLINE : LINE, 14), 14, enabled, action);
    }

    @NonNull
    public LinearLayout header(@NonNull String title, @NonNull Runnable back) {
        var row = row(4);
        row.setMinimumHeight(dp(56));
        var button = iconButton(R.drawable.ic_line_back, context.getString(R.string.c_back), TEXT, back);
        ((LinearLayout.LayoutParams) button.getLayoutParams()).setMarginStart(-dp(12));
        row.addView(button);
        row.addView(oneLine(title(title, 20), TextUtils.TruncateAt.MIDDLE), wide());
        row.setLayoutParams(fill());
        return row;
    }

    /** Shows what is chosen; a tap lists what there is. */
    @NonNull
    public View dropdown(@NonNull List<String> choices, int chosen, @NonNull IntConsumer pick) {
        var box = row(6);
        pad(box, 16, 0, 12, 0);
        box.setMinimumHeight(dp(44));
        box.addView(medium(text(choices.get(chosen), ACCENT, 15)));
        var arrow = icon(R.drawable.ic_line_chevron, ACCENT, 16);
        arrow.setRotation(90);
        box.addView(arrow);
        clickable(box, shape(tint(ACCENT), 0, 12), 12, () -> {
            var menu = new PopupMenu(context, box, Gravity.END);
            for (int i = 0; i < choices.size(); i++) menu.getMenu().add(0, i, i, choices.get(i));
            menu.setOnMenuItemClickListener(item -> {
                pick.accept(item.getItemId());
                return true;
            });
            menu.show();
        });
        return box;
    }

    @NonNull
    public View logo() {
        var row = row(10);
        row.setContentDescription("AuxiliaryOS");
        float mark = large ? 40 : 34, word = large ? 32 : 28;
        var logo = new ImageView(context);
        logo.setImageResource(R.drawable.auxos_logo);
        row.addView(logo, size(mark, mark));
        var name = new ImageView(context);
        name.setImageResource(R.drawable.auxos_wordmark);
        row.addView(name, size(word * (370.71f / 96f), word));
        return row;
    }
}
