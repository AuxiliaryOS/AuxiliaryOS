// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.content.Context;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.math.BigDecimal;
import java.math.RoundingMode;
import java.util.List;

import cn.classfun.auxos.launcher.R;

/** Asks for a size, in the unit that is chosen next to it. Another unit converts what is there. */
public final class SizeField {
    private static final List<String> UNITS = List.of("MiB", "GiB", "TiB", "MB", "GB", "TB");
    private static final long[] BYTES = {1L << 20, 1L << 30, 1L << 40, 1_000_000L, 1_000_000_000L, 1_000_000_000_000L};
    private static final int DIGITS = 3;

    private final LinearLayout row;
    private final TextInputLayout box;
    private final TextInputEditText input;
    private long least, most, bytes;
    private int unit;
    /** Set while this writes into the field itself. */
    private boolean own;
    @Nullable
    private Runnable changed;

    /** In bytes, all three. */
    public SizeField(@NonNull Ui ui, @NonNull String hint, long now, long least, long most) {
        this.least = least;
        this.most = most;
        bytes = now;
        unit = now >= BYTES[1] ? 1 : 0;
        var context = ui.context;
        box = new TextInputLayout(context);
        box.setHint(hint);
        input = new TextInputEditText(box.getContext());
        input.setInputType(InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL);
        input.setSingleLine(true);
        input.setSelectAllOnFocus(true);
        box.addView(input);
        row = ui.row(8);
        row.setGravity(android.view.Gravity.TOP);
        row.addView(box, Ui.wide());
        row.addView(units(ui, context), new LinearLayout.LayoutParams(ui.dp(108), Ui.WRAP));
        write();
        input.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence text, int start, int count, int after) {
            }

            @Override
            public void onTextChanged(CharSequence text, int start, int before, int count) {
            }

            @Override
            public void afterTextChanged(Editable text) {
                if (own) return;
                bytes = read(text.toString().trim());
                check();
                if (changed != null) changed.run();
            }
        });
    }

    @NonNull
    private View units(@NonNull Ui ui, @NonNull Context context) {
        var layout = new TextInputLayout(context, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint(str(R.string.c_unit));
        var choice = new MaterialAutoCompleteTextView(layout.getContext());
        choice.setInputType(InputType.TYPE_NULL);
        choice.setAdapter(new ArrayAdapter<>(context, android.R.layout.simple_list_item_1, UNITS));
        choice.setText(UNITS.get(unit), false);
        choice.setPadding(ui.dp(12), choice.getPaddingTop(), 0, choice.getPaddingBottom());
        choice.setOnItemClickListener((parent, view, position, id) -> {
            unit = position;
            write();
        });
        layout.addView(choice);
        return layout;
    }

    @NonNull
    public View view() {
        return row;
    }

    public void listen(@NonNull Runnable changed) {
        this.changed = changed;
    }

    public long bytes() {
        return bytes;
    }

    public boolean good() {
        return bytes >= least && bytes <= most;
    }

    /** Does not tell the listener. */
    public void set(long now) {
        if (now == bytes) return;
        bytes = now;
        write();
    }

    public void limit(long most) {
        this.most = most;
        check();
    }

    private void write() {
        own = true;
        input.setText(bytes < 0 ? "" : text(bytes));
        own = false;
        check();
    }

    private void check() {
        box.setHelperText(String.join(" ", str(R.string.c_range, text(least), text(most)), UNITS.get(unit)));
        boolean error = !good() && input.length() > 0;
        box.setError(error ? box.getHelperText() : null);
        box.setErrorEnabled(error);
    }

    /** As the field shows it in its unit. */
    @NonNull
    private String text(long size) {
        var text = BigDecimal.valueOf(size).divide(BigDecimal.valueOf(BYTES[unit]), DIGITS, RoundingMode.HALF_UP).stripTrailingZeros();
        return text.toPlainString();
    }

    /** -1 for what is no number. The limits are taken for what they are, although they may be shown rounded. */
    private long read(@NonNull String text) {
        try {
            var plain = new BigDecimal(text).stripTrailingZeros().toPlainString();
            if (plain.equals(text(most))) return most;
            if (plain.equals(text(least))) return least;
            var size = new BigDecimal(text).multiply(BigDecimal.valueOf(BYTES[unit]));
            return size.compareTo(BigDecimal.valueOf(Long.MAX_VALUE)) > 0 ? -1 : size.longValue();
        } catch (NumberFormatException e) {
            return -1;
        }
    }
}
