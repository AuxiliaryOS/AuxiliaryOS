// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.annotation.NonNull;

import com.google.android.material.progressindicator.LinearProgressIndicator;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.kexec.BootRunner;

/** The boot while it runs: its steps, how far it is, and the log. */
public final class BootScreen implements Screen {
    private static final int[] TITLES = {R.string.boot_step_check, R.string.boot_step_module, R.string.boot_step_image,
        R.string.boot_step_tree, R.string.boot_step_prepare, R.string.boot_step_jump};

    enum Mark {WAITING, ACTIVE, DONE, FAILED}

    /** A ring, a dot in it, a tick or a cross. */
    @SuppressLint("ViewConstructor")
    static final class MarkView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float stroke;
        private Mark mark = Mark.WAITING;

        MarkView(@NonNull Context context, float stroke) {
            super(context);
            this.stroke = stroke;
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
        }

        void set(@NonNull Mark mark) {
            this.mark = mark;
            invalidate();
        }

        private void line(@NonNull Canvas canvas, float... points) {
            var path = new Path();
            path.moveTo(points[0] * getWidth(), points[1] * getHeight());
            for (int i = 2; i < points.length; i += 2) path.lineTo(points[i] * getWidth(), points[i + 1] * getHeight());
            paint.setStyle(Paint.Style.STROKE);
            paint.setColor(Ui.GROUND);
            canvas.drawPath(path, paint);
        }

        @Override
        protected void onDraw(@NonNull Canvas canvas) {
            float middle = getWidth() / 2f;
            paint.setStrokeWidth(stroke);
            paint.setColor(switch (mark) {
                case WAITING -> Ui.OUTLINE;
                case ACTIVE -> Ui.ACCENT;
                case DONE -> Ui.GREEN;
                case FAILED -> Ui.RED;
            });
            boolean full = mark == Mark.DONE || mark == Mark.FAILED;
            paint.setStyle(full ? Paint.Style.FILL : Paint.Style.STROKE);
            canvas.drawCircle(middle, middle, middle * (full ? 10f : 9.5f) / 12f, paint);
            switch (mark) {
                case ACTIVE -> {
                    paint.setStyle(Paint.Style.FILL);
                    canvas.drawCircle(middle, middle, middle * 4.5f / 12f, paint);
                }
                case DONE -> line(canvas, 0.31f, 0.52f, 0.44f, 0.65f, 0.69f, 0.375f);
                case FAILED -> {
                    line(canvas, 0.36f, 0.36f, 0.64f, 0.64f);
                    line(canvas, 0.64f, 0.36f, 0.36f, 0.64f);
                }
                case WAITING -> {
                }
            }
        }
    }

    private final Ui ui;
    private final LauncherViewModel vm;
    private final LinearLayout page, buttons;
    private final TextView title, detail;
    private final LinearProgressIndicator progress;
    private final List<MarkView> marks = new ArrayList<>();
    private final List<TextView> names = new ArrayList<>();
    private final LogBox log;
    private int shown;

    public BootScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull Width width) {
        this.ui = ui;
        this.vm = vm;
        title = ui.title("", ui.large ? 24 : 21);
        detail = ui.text("", Ui.MUTED, ui.large ? 14 : 13);
        detail.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        var header = ui.column(4);
        header.addView(title);
        header.addView(detail);
        progress = new LinearProgressIndicator(ui.context);
        progress.setMax(BootRunner.STEPS);
        progress.setTrackThickness(ui.dp(6));
        progress.setTrackCornerRadius(ui.dp(3));
        progress.setTrackColor(Ui.LINE);
        log = new LogBox(ui);
        buttons = ui.column(0);
        var rows = new ArrayList<View>();
        for (var name : TITLES) rows.add(step(str(name)));
        if (width == Width.LAND) {
            page = ui.row(0);
            var side = ui.column(20);
            side.setBackgroundColor(Ui.PANE);
            ui.pad(side, 32, 28, 32, 32);
            side.addView(header, Ui.fill());
            side.addView(progress, Ui.fill());
            var steps = ui.column(0);
            for (var row : rows) steps.addView(row, Ui.fill());
            side.addView(steps, Ui.fill());
            side.addView(new View(ui.context), Ui.tall());
            side.addView(buttons, Ui.fill());
            page.addView(side, new LinearLayout.LayoutParams(ui.dp(460), Ui.MATCH));
            var right = ui.column(12);
            ui.pad(right, 32, 28, 32, 32);
            right.addView(ui.label(str(R.string.set_logs)));
            right.addView(log.view, Ui.tall());
            page.addView(right, new LinearLayout.LayoutParams(0, Ui.MATCH, 1));
            return;
        }
        page = ui.column(width.tablet() ? 20 : 16);
        if (width.tablet()) ui.pad(page, 40, 32, 40, 40);
        else ui.pad(page, 20, 12, 20, 24);
        page.addView(header, Ui.fill());
        page.addView(progress, Ui.fill());
        var card = ui.card();
        ui.pad(card, 16, 8, 16, 8);
        if (width.tablet()) {
            for (int i = 0; i < 3; i++) {
                var pair = ui.row(20);
                pair.addView(rows.get(i), Ui.wide());
                pair.addView(rows.get(i + 3), Ui.wide());
                card.addView(pair, Ui.fill());
            }
        } else {
            for (var row : rows) card.addView(row, Ui.fill());
        }
        page.addView(card, Ui.fill());
        page.addView(log.view, Ui.tall());
        page.addView(buttons, Ui.fill());
    }

    @NonNull
    private View step(@NonNull String name) {
        var row = ui.row(14);
        row.setMinimumHeight(ui.dp(52));
        row.setGravity(Gravity.CENTER_VERTICAL);
        var mark = new MarkView(ui.context, ui.dp(2));
        marks.add(mark);
        row.addView(mark, ui.size(26, 26));
        var text = ui.text(name, Ui.MUTED, ui.body);
        names.add(text);
        row.addView(text);
        return row;
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @Override
    public void bind(@NonNull UiState s) {
        var boot = s.boot;
        if (boot == null) return;
        boolean failed = boot.error != null;
        title.setText(str(failed ? R.string.boot_failed : R.string.boot_starting));
        detail.setText(failed ? boot.error : dots(boot.step >= BootRunner.STEP_JUMP ? str(R.string.boot_jumping)
            : str(R.string.boot_step, boot.step + 1, BootRunner.STEPS), s.kernelName()));
        detail.setTextColor(failed ? Ui.RED : Ui.MUTED);
        progress.setIndicatorColor(failed ? Ui.RED : Ui.ACCENT);
        progress.setProgressCompat(boot.step == BootRunner.STEP_JUMP ? BootRunner.STEPS : boot.step, true);
        for (int i = 0; i < marks.size(); i++) {
            boolean here = i == boot.step;
            marks.get(i).set(i < boot.step ? Mark.DONE : !here ? Mark.WAITING : failed ? Mark.FAILED : Mark.ACTIVE);
            names.get(i).setTextColor(here && failed ? Ui.RED : i > boot.step ? Ui.MUTED : Ui.TEXT);
            names.get(i).setTypeface(here ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
        }
        if (shown < boot.logs.size()) {
            while (shown < boot.logs.size()) log.append(String.format(Locale.ROOT, "%s\n", boot.logs.get(shown++)));
            log.toEnd();
        }
        buttons.removeAllViews();
        // armed: the jump is all that is left
        buttons.addView(ui.outlined(str(failed ? R.string.c_back : R.string.c_cancel), Ui.TEXT, failed || boot.step < BootRunner.STEP_ARM, vm::leaveBoot));
    }
}
