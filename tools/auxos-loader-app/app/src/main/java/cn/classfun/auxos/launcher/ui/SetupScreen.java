// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.os.SystemClock;
import android.text.Editable;
import android.text.InputType;
import android.text.TextUtils;
import android.text.format.Formatter;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Space;
import android.widget.TextView;

import androidx.annotation.DrawableRes;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.core.widget.NestedScrollView;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONArray;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.SetupLog;
import cn.classfun.auxos.launcher.SetupPlan;
import cn.classfun.auxos.launcher.SetupPlan.Kind;
import cn.classfun.auxos.launcher.SetupPlan.Place;
import cn.classfun.auxos.launcher.SetupPlan.Step;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.UpdateCheck;
import cn.classfun.auxos.launcher.windows.UserdataWarning;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.ui.SimpleTextWatcher;
import cn.classfun.auxos.launcher.windows.lib.utils.StringUtils;
import cn.classfun.auxos.launcher.windows.ui.WindowsLocaleHelper;

/** The way to a system: which one, where to, how it is set up, and its installation. */
public final class SetupScreen implements Screen {
    private static final int WIDEST = 720;
    private static final List<Integer> STEPS = List.of(R.string.setup_step_place, R.string.setup_step_system, R.string.setup_step_check, R.string.setup_step_work);
    private static final List<String> EDITIONS = List.of("professional", "core", "education", "enterprise");

    private final Ui ui;
    private final Context context;
    private final LauncherViewModel vm;
    private final Host host;
    private final Width width;
    private final FrameLayout page;
    private LinearLayout content, footer;
    private UiState state;
    /** What is on the screen now. */
    private String drawn = "";
    private boolean reading;
    /** Of the installation: what changes without the rest being drawn anew. `told`: how many lines of `logged` are in `logText`. */
    private LinearProgressIndicator bar;
    @Nullable
    private TextView doing, percent;
    @Nullable
    private SetupLog logged;
    private TextView logText;
    private NestedScrollView logBox;
    private int told;
    private final Runnable tick = this::tick;

    public SetupScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull Host host, @NonNull Width width) {
        this.ui = ui;
        this.vm = vm;
        this.host = host;
        this.width = width;
        context = ui.context;
        page = new FrameLayout(context);
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @Override
    public void bind(@NonNull UiState s) {
        state = s;
        var plan = s.setup;
        boolean works = plan.step == Step.WORK;
        var wanted = String.format(Locale.ROOT, "%s %s %s %s %s", plan.step, s.root, plan.fileName, works ? plan.running : "", works ? plan.stage : "");
        if (wanted.equals(drawn)) {
            if (works) progress();
            return;
        }
        boolean same = drawn.split(" ")[0].equals(plan.step.name());
        drawn = wanted;
        if (!same) {
            page.removeAllViews();
            page.addView(plan.step == Step.WELCOME ? open() : frame(plan.step), Ui.MATCH, Ui.MATCH);
        }
        draw();
        if (plan.step == Step.PLACE && s.root == UiState.Root.GRANTED) read();
        if (plan.step == Step.SYSTEM && !same && plan.versions == null) readVersions();
        if (plan.step == Step.SYSTEM && plan.local && plan.file != null && plan.images == null) readImages();
        page.setKeepScreenOn(plan.step == Step.WORK && plan.running);
    }

    /** The content anew; the frame around it stays as it is, and so does how far it was scrolled. */
    private void draw() {
        content.removeAllViews();
        footer.removeAllViews();
        switch (state.setup.step) {
            case WELCOME -> welcome();
            case PLACE -> place();
            case SYSTEM -> system();
            case CHECK -> check();
            case WORK -> work();
            case DONE -> done();
        }
    }

    // ---- frames

    @NonNull
    private ScrollView scroll(int widest, boolean middle) {
        content = ui.column(width.tablet() ? 16 : 12);
        var scroll = new ScrollView(context);
        scroll.setClipToPadding(false);
        scroll.setFillViewport(true);
        if (middle) content.setGravity(Gravity.CENTER_VERTICAL);
        scroll.addView(content);
        scroll.addOnLayoutChangeListener((v, left, top, right, bottom, l, t, r, b) -> {
            int side = Math.max(ui.dp(width.tablet() ? 32 : 20), (right - left - ui.dp(widest)) / 2);
            var box = content;
            if (box.getPaddingLeft() != side) scroll.post(() -> box.setPadding(side, ui.dp(20), side, ui.dp(24)));
        });
        return scroll;
    }

    @NonNull
    private View open() {
        var box = ui.column(0);
        box.addView(scroll(880, true), Ui.tall());
        footer = ui.row(12);
        ui.pad(footer, 32, 12, 32, 20);
        footer.setGravity(Gravity.CENTER);
        box.addView(footer, Ui.fill());
        return box;
    }

    @NonNull
    private View frame(@NonNull Step step) {
        var body = ui.column(0);
        int now = Math.min(step.ordinal() - 1, STEPS.size());
        if (width != Width.LAND) {
            var top = ui.column(8);
            ui.pad(top, 20, 12, 20, 0);
            boolean back = step.compareTo(Step.WORK) < 0;
            top.addView(back ? ui.header(titleOf(step), vm::back) : ui.title(titleOf(step), 20), Ui.fill());
            var bar = new LinearProgressIndicator(context);
            bar.setMax(STEPS.size());
            bar.setProgress(Math.min(now + 1, STEPS.size()));
            bar.setIndicatorColor(Ui.ACCENT);
            bar.setTrackColor(Ui.LINE);
            top.addView(bar, Ui.fill());
            body.addView(top, Ui.fill());
        }
        body.addView(scroll(WIDEST, step == Step.DONE), Ui.tall());
        var line = ui.divider();
        body.addView(line);
        footer = ui.row(12);
        ui.pad(footer, width.tablet() ? 32 : 20, 14, width.tablet() ? 32 : 20, 18);
        body.addView(footer, Ui.fill());
        if (width != Width.LAND) return body;
        var side = ui.column(0);
        side.setBackgroundColor(Ui.PANE);
        ui.pad(side, 32, 28, 32, 32);
        side.addView(ui.logo());
        var title = ui.title(str(R.string.setup_windows), 24);
        ui.pad(title, 0, 36, 0, 16);
        side.addView(title);
        for (int i = 0; i < STEPS.size(); i++) {
            var row = ui.row(14);
            row.setMinimumHeight(ui.dp(52));
            var mark = new BootScreen.MarkView(context, ui.dp(2));
            mark.set(i < now ? BootScreen.Mark.DONE : i == now ? BootScreen.Mark.ACTIVE : BootScreen.Mark.WAITING);
            row.addView(mark, ui.size(26, 26));
            var name = ui.text(str(STEPS.get(i)), i > now ? Ui.MUTED : Ui.TEXT, ui.body);
            if (i == now) name.setTypeface(Typeface.DEFAULT_BOLD);
            row.addView(name);
            side.addView(row, Ui.fill());
        }
        var both = ui.row(0);
        both.addView(side, new LinearLayout.LayoutParams(ui.dp(340), Ui.MATCH));
        var edge = new View(context);
        edge.setBackgroundColor(Ui.LINE);
        both.addView(edge, new LinearLayout.LayoutParams(ui.dp(1), Ui.MATCH));
        both.addView(body, new LinearLayout.LayoutParams(0, Ui.MATCH, 1));
        return both;
    }

    @NonNull
    private static String titleOf(@NonNull Step step) {
        return switch (step) {
            case WELCOME -> "";
            case PLACE -> str(R.string.setup_where);
            case SYSTEM -> str(R.string.setup_system);
            case CHECK -> str(R.string.setup_step_check);
            case WORK -> str(R.string.setup_working);
            case DONE -> str(R.string.c_done);
        };
    }

    /** On the phone the title is above the content already. */
    private void heading() {
        var row = ui.row(12);
        if (width == Width.LAND) row.addView(ui.title(titleOf(state.setup.step), 24), Ui.wide());
        if (row.getChildCount() > 0) content.addView(row, Ui.fill());
    }

    private void buttons(@Nullable String back, @NonNull String next, boolean ready, @NonNull Runnable go) {
        footer.removeAllViews();
        if (back != null) footer.addView(ui.outlined(back, Ui.TEXT, true, vm::back), Ui.wide());
        else footer.addView(new Space(context), Ui.wide());
        footer.addView(ui.filled(next, ready, go), Ui.wide());
    }

    // ---- parts

    /** All of it is the button. */
    @NonNull
    private LinearLayout option(@DrawableRes int icon, @NonNull String title, @Nullable String about, boolean chosen, boolean enabled, @NonNull Runnable action) {
        var card = ui.row(16);
        ui.pad(card, 18, 16, 18, 16);
        card.setMinimumHeight(ui.dp(88));
        var ground = ui.shape(chosen ? Ui.SELECTED : Ui.CARD, chosen ? Ui.ACCENT : Ui.LINE, 18);
        if (enabled) ui.clickable(card, ground, 18, action);
        else card.setBackground(ground);
        card.setSelected(chosen);
        var tile = new FrameLayout(context);
        tile.setBackground(ui.shape(Ui.ICON_BACK, 0, 14));
        var image = new ImageView(context);
        image.setImageResource(icon);
        if (icon != R.drawable.auxos_logo) image.setImageTintList(ColorStateList.valueOf(!enabled ? Ui.DIM : chosen ? Ui.ACCENT : Ui.ICON));
        else if (!enabled) image.setAlpha(0.4f);
        tile.addView(image, new FrameLayout.LayoutParams(ui.dp(28), ui.dp(28), Gravity.CENTER));
        card.addView(tile, ui.size(52, 52));
        var text = ui.column(4);
        text.addView(Ui.medium(ui.text(title, enabled ? Ui.TEXT : Ui.MUTED, 17)));
        if (about != null) text.addView(ui.text(about, Ui.MUTED, 13));
        card.addView(text, Ui.wide());
        return card;
    }

    @NonNull
    private View pair(@NonNull View first, @NonNull View second) {
        var box = width.tablet() ? ui.row(16) : ui.column(12);
        box.addView(first, width.tablet() ? new LinearLayout.LayoutParams(0, Ui.MATCH, 1) : Ui.fill());
        box.addView(second, width.tablet() ? new LinearLayout.LayoutParams(0, Ui.MATCH, 1) : Ui.fill());
        return box;
    }

    @NonNull
    private LinearLayout setting(@NonNull String title, @NonNull View value) {
        var row = ui.entry(null);
        row.setMinimumHeight(ui.dp(60));
        row.addView(ui.text(title, Ui.TEXT, ui.body), Ui.wide());
        row.addView(value);
        return row;
    }

    @NonNull
    private View input(@NonNull String hint, @NonNull String value, boolean secret, @NonNull Consumer<String> changed) {
        var box = new TextInputLayout(context);
        box.setHint(hint);
        if (secret) box.setEndIconMode(TextInputLayout.END_ICON_PASSWORD_TOGGLE);
        var input = new TextInputEditText(box.getContext());
        input.setInputType(InputType.TYPE_CLASS_TEXT | (secret ? InputType.TYPE_TEXT_VARIATION_PASSWORD : InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS));
        input.setSingleLine(true);
        input.setText(value);
        input.addTextChangedListener(new SimpleTextWatcher() {
            @Override
            public void afterTextChanged(Editable text) {
                changed.accept(text.toString());
            }
        });
        box.addView(input);
        return box;
    }

    @NonNull
    private String size(long bytes) {
        return Formatter.formatFileSize(context, Math.max(0, bytes));
    }

    // ---- which system

    private void welcome() {
        var head = ui.column(6);
        head.setGravity(Gravity.CENTER_HORIZONTAL);
        head.addView(ui.logo(), new LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP));
        var title = ui.title(str(R.string.setup_welcome), width.tablet() ? 34 : 28);
        ui.pad(title, 0, 20, 0, 12);
        head.addView(title, new LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP));
        content.addView(head, Ui.fill());
        content.addView(pair(
            system(R.drawable.auxos_logo, str(R.string.setup_only_auxos), true, vm::leaveSetup),
            system(R.drawable.ic_key_windows, str(R.string.setup_windows), true, () -> vm.setupStep(Step.PLACE))), Ui.fill());
        content.addView(pair(
            system(R.drawable.ic_system_linux, str(R.string.setup_linux), false, () -> { }),
            system(R.drawable.ic_system_xnu, str(R.string.setup_xnu), false, () -> { })), Ui.fill());
        if (state.root != UiState.Root.GRANTED) footer.addView(HomeScreen.root(ui, vm, state), new LinearLayout.LayoutParams(ui.dp(360), Ui.WRAP));
    }

    @NonNull
    private View system(@DrawableRes int icon, @NonNull String title, boolean there, @NonNull Runnable action) {
        var card = option(icon, title, null, false, there, action);
        card.addView(there ? ui.icon(R.drawable.ic_line_chevron, Ui.MUTED, 20) : ui.pill(str(R.string.setup_not_there), Ui.MUTED));
        return card;
    }

    // ---- where to

    private void read() {
        if (reading) return;
        reading = true;
        runOnPool(() -> {
            String error = null;
            var store = new DiskStore();
            List<cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk> disks = List.of();
            try {
                store.load(context);
                disks = DiskStore.physicalDisks();
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var found = disks;
            var why = error;
            page.post(() -> {
                reading = false;
                var plan = state.setup;
                plan.failed = why;
                if (why == null) plan.read(found, store.freeBytes);
                if (plan.step == Step.PLACE) draw();
            });
        });
    }

    private void place() {
        var plan = state.setup;
        heading();
        buttons(str(R.string.setup_previous), str(R.string.setup_next), plan.placed(), () -> vm.setupStep(Step.SYSTEM));
        if (state.root != UiState.Root.GRANTED) {
            content.addView(HomeScreen.root(ui, vm, state), Ui.fill());
            return;
        }
        if (plan.failed != null) {
            content.addView(ui.text(DaemonMessages.explain(context, plan.failed), Ui.RED, 14));
            content.addView(ui.outlined(str(R.string.c_retry), Ui.ACCENT, true, this::read));
            return;
        }
        if (plan.places == null) {
            var bar = new LinearProgressIndicator(context);
            bar.setIndeterminate(true);
            bar.setTrackColor(Ui.LINE);
            content.addView(bar, Ui.fill());
            return;
        }
        var image = option(R.drawable.ic_line_file, str(R.string.setup_disk), str(R.string.c_available, size(plan.free)), !plan.own, true, () -> choose(false, plan.place));
        var storage = plan.storage;
        boolean any = plan.places.stream().anyMatch(Place::enough);
        var ufs = option(R.drawable.ic_line_disk, str(R.string.setup_ufs), storage == null ? null : dots(storage.storage(), size(storage.size())), plan.own, any,
            () -> choose(true, plan.place));
        if (!any) ufs.addView(ui.pill(str(R.string.setup_no_room), Ui.ORANGE));
        content.addView(pair(image, ufs), Ui.fill());
        if (plan.own) {
            var card = ui.card();
            for (int i = 0; i < plan.places.size(); i++) {
                if (i > 0) card.addView(ui.divider());
                card.addView(place(plan.places.get(i), i));
            }
            content.addView(card, Ui.fill());
        }
        if (!plan.own) image();
        var at = plan.chosen();
        if (at == null ? plan.own : at.kind() == Kind.REPLACE) return;
        long most = at == null ? plan.virtualMost() : at.most();
        if (most < SetupPlan.LEAST) {
            content.addView(ui.text(str(R.string.setup_fixed_short, size(SetupPlan.LEAST), size(SetupPlan.LEAST - most)), Ui.RED, 14));
            return;
        }
        var field = new SizeField(ui, str(R.string.setup_windows_size), plan.size, SetupPlan.LEAST, most);
        field.listen(() -> {
            plan.size = field.bytes();
            buttons(str(R.string.setup_previous), str(R.string.setup_next), plan.placed(), () -> vm.setupStep(Step.SYSTEM));
        });
        content.addView(field.view(), Ui.fill());
    }

    /** What kind of file the virtual disk is. */
    private void image() {
        var plan = state.setup;
        var card = ui.card();
        var formats = List.of("vhdx", "qcow2", "raw");
        var row = setting(str(R.string.c_format), ui.dropdown(List.of("VHDX", "QCOW2", "RAW"), formats.indexOf(plan.format), i -> {
            plan.format = formats.get(i);
            // only a VHDX comes both ways
            if (i > 0) plan.fixed = i == 2;
            plan.settle();
            draw();
        }));
        if (!plan.format.equals("vhdx")) row.addView(ui.pill(str(R.string.setup_cannot_start), Ui.ORANGE), 1);
        card.addView(row);
        card.addView(ui.divider());
        var kinds = List.of(str(R.string.setup_dynamic), str(R.string.setup_fixed));
        card.addView(setting(str(R.string.setup_space), plan.format.equals("vhdx") ? ui.dropdown(kinds, plan.fixed ? 1 : 0, i -> {
            plan.fixed = i == 1;
            plan.settle();
            draw();
        }) : ui.text(kinds.get(plan.fixed ? 1 : 0), Ui.MUTED, 15)));
        content.addView(card, Ui.fill());
    }

    private void choose(boolean own, int place) {
        var plan = state.setup;
        plan.own = own;
        plan.place = place;
        plan.target = null;
        plan.settle();
        draw();
    }

    @NonNull
    private View place(@NonNull Place place, int index) {
        var part = place.part();
        boolean chosen = index == state.setup.place, enough = place.enough();
        var row = ui.entry(enough ? () -> choose(true, index) : null);
        row.setMinimumHeight(ui.dp(68));
        var dot = new BootScreen.MarkView(context, ui.dp(2));
        dot.set(chosen ? BootScreen.Mark.ACTIVE : BootScreen.Mark.WAITING);
        row.addView(dot, ui.size(24, 24));
        var text = ui.column(2);
        var name = switch (place.kind()) {
            case REPLACE -> str(R.string.setup_replace, part.title());
            case ROOM -> str(R.string.c_free_space);
            case CARVE -> str(R.string.setup_carve);
        };
        text.addView(ui.text(name, enough ? Ui.TEXT : Ui.MUTED, 16));
        text.addView(ui.text(switch (place.kind()) {
            case REPLACE -> dots(part.typeName(), size(part.size()), str(R.string.c_partition, part.number()));
            case ROOM -> size(part.size());
            case CARVE -> str(R.string.setup_at_most, size(place.most()));
        }, Ui.MUTED, 13));
        row.addView(text, Ui.wide());
        if (!enough) row.addView(ui.pill(str(R.string.setup_at_least, size(SetupPlan.LEAST)), Ui.ORANGE));
        else if (place.kind() == Kind.REPLACE) row.addView(ui.pill(str(R.string.setup_erase), Ui.RED));
        return row;
    }

    // ---- how it is set up

    /** From the catalog of wintool. */
    private void readVersions() {
        var plan = state.setup;
        plan.versionsFailed = null;
        runOnPool(() -> {
            JSONArray rows = null;
            WindowsOperationClient.UupOptions options = null;
            String error = null;
            try {
                var answer = WindowsOperationClient.runBlocking(WindowsOperationClient.uupUpdatesOp("arm64", "", 50), null).optJSONObject("uupCatalog");
                rows = answer == null ? null : answer.optJSONArray("items");
                options = UpdateCheck.windowsVersions();
            } catch (Exception e) {
                error = String.valueOf(e.getMessage()); // without their names the versions can still be chosen
            }
            var found = rows;
            var names = options;
            var why = error;
            page.post(() -> {
                if (found != null) plan.readVersions(found, names);
                plan.versionsFailed = found == null ? String.valueOf(why) : plan.versions.isEmpty() ? str(R.string.setup_no_versions) : null;
                if (state.setup == plan && plan.step == Step.SYSTEM) draw();
            });
        });
    }

    @NonNull
    private View versions() {
        var plan = state.setup;
        if (plan.versionsFailed != null) {
            var row = ui.entry(null);
            row.setMinimumHeight(ui.dp(60));
            row.addView(ui.text(DaemonMessages.explain(context, plan.versionsFailed).split("\n", 2)[0], Ui.RED, 14), Ui.wide());
            row.addView(ui.action(str(R.string.c_retry), () -> {
                readVersions();
                draw();
            }));
            return row;
        }
        if (plan.versions == null) return setting(str(R.string.setup_version), ui.text(str(R.string.c_reading), Ui.MUTED, 15));
        var names = new ArrayList<String>();
        for (var one : plan.versions) names.add(String.format(Locale.ROOT, "%s (%s)", one.name(), one.build()));
        return setting(str(R.string.setup_version), ui.dropdown(names, plan.version, i -> {
            plan.version = i;
            draw();
        }));
    }

    /** What the chosen file has in it. */
    private void readImages() {
        var plan = state.setup;
        var file = plan.file;
        plan.imagesFailed = null;
        runOnPool(() -> {
            List<WindowsOperationClient.SourceImage> found = null;
            String error = null;
            try {
                var client = new WindowsOperationClient(DaemonConnection.getInstance()::request);
                var path = StringUtils.resolveUriPath(context, file);
                var end = client.await(client.start(WindowsOperationClient.inspectSourceOp(String.valueOf(path))), null);
                var source = end.succeeded() ? end.sourceInfo() : null;
                if (source != null) {
                    found = new ArrayList<>(source.images);
                    found.removeIf(one -> !one.arch.isEmpty() && !one.arch.equalsIgnoreCase("arm64"));
                } else error = String.valueOf(end.message);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var images = found;
            var why = error;
            page.post(() -> {
                if (plan.file != file) return;
                plan.images = images;
                plan.image = 0;
                plan.imagesFailed = images == null ? why : images.isEmpty() ? str(R.string.setup_no_arm) : null;
                if (state.setup == plan && plan.step == Step.SYSTEM) draw();
            });
        });
    }

    private void system() {
        var plan = state.setup;
        heading();
        Runnable ready = () -> buttons(str(R.string.setup_previous), str(R.string.setup_next), plan.described(), () -> vm.setupStep(Step.CHECK));
        ready.run();
        var image = ui.card();
        image.addView(setting(str(R.string.setup_source), ui.dropdown(List.of(str(R.string.setup_online), str(R.string.setup_local)), plan.local ? 1 : 0, i -> {
            plan.local = i == 1;
            draw();
        })));
        if (plan.local) {
            image.addView(ui.divider());
            var row = ui.entry(null);
            row.setMinimumHeight(ui.dp(60));
            row.addView(Ui.oneLine(ui.text(plan.file == null ? "ISO / WIM / ESD" : plan.fileName, plan.file == null ? Ui.MUTED : Ui.TEXT, ui.body), TextUtils.TruncateAt.MIDDLE), Ui.wide());
            row.addView(ui.action(str(plan.file == null ? R.string.c_choose : R.string.c_change), host::pickSystem));
            image.addView(row);
            if (plan.file != null) {
                image.addView(ui.divider());
                var names = new ArrayList<String>();
                if (plan.images != null) for (var one : plan.images) names.add(one.name.isEmpty() ? one.edition : one.name);
                image.addView(names.isEmpty() ? setting(str(R.string.setup_edition), ui.text(plan.imagesFailed == null ? str(R.string.c_reading) : DaemonMessages.explain(context, plan.imagesFailed), plan.imagesFailed == null ? Ui.MUTED : Ui.RED, 15))
                    : setting(str(R.string.setup_edition), ui.dropdown(names, plan.image, i -> {
                        plan.image = i;
                        draw();
                    })));
            }
        } else {
            image.addView(ui.divider());
            image.addView(versions());
            image.addView(ui.divider());
            var names = new ArrayList<String>();
            for (var one : EDITIONS) names.add(WindowsLocaleHelper.formatEdition(context, one, one));
            image.addView(setting(str(R.string.setup_edition), ui.dropdown(names, Math.max(0, EDITIONS.indexOf(plan.edition)), i -> {
                plan.edition = EDITIONS.get(i);
                draw();
            })));
            image.addView(ui.divider());
            var tongues = new ArrayList<String>();
            for (var one : SetupPlan.LANGUAGES) tongues.add(WindowsLocaleHelper.formatLocale(context, one));
            image.addView(setting(str(R.string.setup_language), ui.dropdown(tongues, plan.languageAt(), i -> {
                plan.language = SetupPlan.LANGUAGES.get(i);
                draw();
            })));
        }
        content.addView(image, Ui.fill());
        var account = ui.card();
        ui.pad(account, 16, 4, 16, 8);
        account.addView(ui.label(str(R.string.setup_account_title)));
        account.addView(ui.toggle(str(R.string.setup_skip_oobe), plan.skipOobe, () -> {
            plan.skipOobe = !plan.skipOobe;
            draw();
        }));
        content.addView(account, Ui.fill());
        if (!plan.skipOobe) return; // Windows asks for the account then
        var fields = ui.column(10);
        ui.pad(fields, 0, 6, 0, 4);
        fields.addView(input(str(R.string.setup_user), plan.user, false, text -> {
            plan.user = text;
            ready.run();
        }), Ui.fill());
        fields.addView(input(str(R.string.setup_password), plan.password, true, text -> plan.password = text), Ui.fill());
        account.addView(fields, Ui.fill());
        account.addView(ui.toggle(str(R.string.setup_sign_in), plan.signIn, () -> {
            plan.signIn = !plan.signIn;
            draw();
        }));
    }

    // ---- is that right

    private void check() {
        var plan = state.setup;
        var at = plan.chosen();
        heading();
        var card = ui.card();
        line(card, str(R.string.setup_check_system), !plan.local ? String.join(" ", plan.system(), WindowsLocaleHelper.formatEdition(context, plan.edition, plan.edition))
            : plan.images == null || plan.images.isEmpty() ? plan.system() : dots(plan.images.get(plan.image).name, plan.system()));
        if (!plan.local) line(card, str(R.string.setup_language), WindowsLocaleHelper.formatLocale(context, plan.tag()));
        line(card, str(R.string.setup_check_place), at == null ? dots(str(R.string.setup_disk), plan.format.toUpperCase(Locale.ROOT)) : switch (at.kind()) {
            case REPLACE -> str(R.string.setup_replace_what, at.part().title(), at.part().number());
            case ROOM -> dots("UFS", str(R.string.c_free_space));
            case CARVE -> dots("UFS", str(R.string.setup_carve));
        });
        line(card, str(R.string.c_size), dots(size(plan.size), at != null ? "" : str(plan.fixed ? R.string.setup_fixed : R.string.setup_dynamic)));
        line(card, str(R.string.setup_check_account), !plan.skipOobe ? str(R.string.setup_at_first_start)
            : dots(plan.user, plan.password.isEmpty() ? str(R.string.setup_no_password) : "", plan.signIn ? str(R.string.setup_sign_in) : ""));
        content.addView(card, Ui.fill());
        if (at != null && at.kind() != Kind.ROOM) content.addView(danger(at), Ui.fill());
        Runnable ready = () -> buttons(str(R.string.setup_previous), str(at != null && at.kind() == Kind.REPLACE ? R.string.setup_erase_install : R.string.setup_install), plan.agreed() && !plan.running, () -> UserdataWarning.install(context, ui, vm::install));
        ready.run();
        if (at == null || at.kind() != Kind.CARVE) return;
        var boxes = ui.column(0);
        boxes.addView(box(str(R.string.userdata_known), plan.known, on -> {
            plan.known = on;
            ready.run();
        }), Ui.fill());
        boxes.addView(box(str(R.string.userdata_saved), plan.saved, on -> {
            plan.saved = on;
            ready.run();
        }), Ui.fill());
        content.addView(boxes, Ui.fill());
    }

    private void line(@NonNull LinearLayout card, @NonNull String title, @NonNull String value) {
        if (card.getChildCount() > 0) card.addView(ui.divider());
        var row = ui.entry(null);
        row.setMinimumHeight(ui.dp(46));
        row.addView(ui.text(title, Ui.MUTED, ui.body));
        var text = ui.text(value, Ui.TEXT, ui.body);
        text.setGravity(Gravity.END);
        row.addView(text, Ui.wide());
        card.addView(row);
    }

    @NonNull
    private View danger(@NonNull Place at) {
        var box = ui.row(14);
        box.setBackground(ui.shape(Ui.tint(Ui.RED), Ui.RED, 18));
        ui.pad(box, 18, 16, 18, 16);
        box.addView(ui.icon(R.drawable.ic_line_warning, Ui.RED, 28));
        var text = ui.column(4);
        boolean all = at.kind() == Kind.REPLACE;
        text.addView(Ui.medium(ui.text(all ? str(R.string.setup_files_lost, at.part().title()) : str(R.string.setup_data_risk), Ui.RED, 16)));
        text.addView(ui.text(all ? dots(str(R.string.c_partition, at.part().number()), size(at.part().size()), str(R.string.setup_no_return))
            : str(R.string.part_userdata_from_to, size(at.part().size()), size(at.part().size() - state.setup.size - SetupPlan.BESIDE)), Ui.SUB, 13));
        box.addView(text, Ui.wide());
        return box;
    }

    @NonNull
    private View box(@NonNull String text, boolean on, @NonNull Consumer<Boolean> changed) {
        var box = new MaterialCheckBox(context);
        box.setText(text);
        box.setTextColor(Ui.TEXT);
        box.setTextSize(15);
        box.setMinHeight(ui.dp(48));
        box.setChecked(on);
        box.setOnCheckedChangeListener((view, now) -> changed.accept(now));
        return box;
    }

    // ---- the installation

    @NonNull
    private static String nameOf(@NonNull SetupPlan.Stage stage, @NonNull SetupPlan plan) {
        return str(switch (stage) {
            case PARTITION -> plan.own ? R.string.setup_phase_partition : R.string.disks_create;
            case SOURCE -> plan.local ? R.string.setup_phase_check : R.string.update_download;
            case FILES -> R.string.setup_windows;
            case DRIVERS -> R.string.setup_phase_drivers;
        });
    }

    private void work() {
        var plan = state.setup;
        boolean failed = !plan.running;
        content.addView(ui.title(str(failed ? R.string.setup_failed : R.string.setup_working_windows), 24), Ui.fill());
        var stages = plan.stages();
        int at = plan.stage == null ? 0 : stages.indexOf(plan.stage);
        bar = new LinearProgressIndicator(context);
        bar.setMax(1000);
        bar.setTrackThickness(ui.dp(6));
        bar.setTrackCornerRadius(ui.dp(3));
        bar.setIndicatorColor(failed ? Ui.RED : Ui.ACCENT);
        bar.setTrackColor(Ui.LINE);
        content.addView(bar, Ui.fill());
        var card = ui.card();
        ui.pad(card, 16, 8, 16, 8);
        doing = percent = null;
        for (int i = 0; i < stages.size(); i++) {
            boolean over = i < at, now = i == at;
            var row = ui.row(14);
            row.setMinimumHeight(ui.dp(52));
            var mark = new BootScreen.MarkView(context, ui.dp(2));
            mark.set(over ? BootScreen.Mark.DONE : now ? failed ? BootScreen.Mark.FAILED : BootScreen.Mark.ACTIVE : BootScreen.Mark.WAITING);
            row.addView(mark, ui.size(26, 26));
            var text = ui.text(nameOf(stages.get(i), plan), over || now ? Ui.TEXT : Ui.MUTED, ui.body);
            if (now) text.setTypeface(Typeface.DEFAULT_BOLD);
            if (now && !failed) {
                var lines = ui.column(2);
                ui.pad(lines, 0, 8, 0, 8);
                lines.addView(text, Ui.fill());
                doing = ui.text("", Ui.MUTED, 13);
                lines.addView(doing, Ui.fill());
                row.addView(lines, Ui.wide());
                percent = Ui.mono(ui.text("", Ui.TEXT, 15));
                row.addView(percent);
            } else {
                row.addView(text, Ui.wide());
            }
            card.addView(row, Ui.fill());
        }
        content.addView(card, Ui.fill());
        if (failed) content.addView(ui.text(String.join("", DaemonMessages.explain(context, String.valueOf(plan.error)), touched(plan.touched)), Ui.RED, 14), Ui.fill());
        content.addView(logCard(plan.log), Ui.fill());
        progress();
        if (failed) {
            footer.addView(ui.outlined(str(R.string.c_back), Ui.TEXT, true, () -> vm.setupStep(Step.CHECK)), Ui.wide());
            footer.addView(ui.filled(str(R.string.c_retry), true, vm::install), Ui.wide());
            return;
        }
        footer.addView(ui.outlined(str(R.string.c_cancel), Ui.TEXT, true, this::cancel), Ui.wide());
        footer.addView(new Space(context), Ui.wide());
    }

    @NonNull
    private View logCard(@NonNull SetupLog log) {
        var card = ui.card();
        ui.pad(card, 16, 12, 16, 12);
        var head = Ui.medium(ui.text(str(R.string.setup_log), Ui.TEXT, 14));
        ui.pad(head, 0, 0, 0, 8);
        card.addView(head, Ui.fill());
        // The same view for the whole installation, so that it stays where it was scrolled to and keeps what is selected.
        if (logged != log) {
            logged = log;
            told = 0;
            logText = Ui.mono(ui.text("", Ui.MUTED, 12));
            logText.setTextIsSelectable(true);
            logBox = new NestedScrollView(context);
            // Made in code it has no picture of a scroll bar, and stops the app when it is to draw one.
            logBox.setVerticalScrollbarThumbDrawable(new ColorDrawable(Ui.OUTLINE));
            logBox.setVerticalScrollBarEnabled(true);
            logBox.setScrollbarFadingEnabled(false);
            logBox.addView(logText);
            var box = logBox;
            // The page around it scrolls too, and would take the finger away.
            logText.setOnTouchListener((view, event) -> {
                if (box.canScrollVertically(1) || box.canScrollVertically(-1)) box.getParent().requestDisallowInterceptTouchEvent(true);
                return false;
            });
        }
        if (logBox.getParent() instanceof ViewGroup parent) parent.removeView(logBox);
        card.addView(logBox, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, ui.dp(width.tablet() ? 300 : 220)));
        return card;
    }

    /** What changes all the time, in the views that are there already. */
    private void progress() {
        var plan = state.setup;
        var log = plan.log;
        // How long one stage takes against the others is not known, so this is only for the one that runs.
        boolean counted = plan.part >= 0 && !log.waiting;
        if (plan.running && !counted) {
            if (!bar.isIndeterminate()) {
                bar.setVisibility(View.GONE); // it takes no other mode while it is seen
                bar.setIndeterminate(true);
                bar.setVisibility(View.VISIBLE);
            }
        } else {
            bar.setProgressCompat(Math.round(Math.max(0, plan.part) * 1000), false);
        }
        if (doing != null) {
            long now = SystemClock.elapsedRealtime();
            var lines = new ArrayList<String>();
            lines.add(dots(plan.phase.isEmpty() ? "" : WindowsLocaleHelper.formatOperationPhase(context, plan.phase),
                log.waiting ? str(R.string.setup_waited, (now - log.since) / 1000) : "",
                log.waiting && log.attempt > 1 ? str(R.string.setup_try, log.attempt) : ""));
            lines.add(log.figures);
            lines.add(log.file);
            lines.add(str(R.string.setup_total_time, SetupLog.time((now - log.began) / 1000)));
            lines.removeIf(String::isEmpty);
            var text = String.join("\n", lines);
            if (!text.contentEquals(doing.getText())) doing.setText(text);
            percent.setText(counted ? String.format(Locale.ROOT, "%.1f%%", plan.part * 100) : "");
        }
        fillLog();
        page.removeCallbacks(tick);
        if (plan.running) page.postDelayed(tick, 1000);
    }

    private void tick() {
        if (page.isAttachedToWindow() && state.setup.step == Step.WORK && state.setup.running) progress();
    }

    private void fillLog() {
        var log = logged;
        if (log != null && told < log.lines.size()) {
            boolean end = !logBox.canScrollVertically(1);
            var more = new StringBuilder();
            for (; told < log.lines.size(); told++) more.append(told == 0 ? "" : "\n").append(log.lines.get(told));
            logText.append(more);
            var box = logBox;
            if (end) box.post(() -> box.scrollTo(0, Math.max(0, logText.getHeight() - box.getHeight())));
        }
    }

    @NonNull
    private static String touched(@NonNull String what) {
        return switch (what) {
            case "none" -> String.format(Locale.ROOT, "\n\n%s", str(R.string.setup_untouched));
            case "windows" -> String.format(Locale.ROOT, "\n\n%s", str(R.string.setup_touched_windows));
            case "both" -> String.format(Locale.ROOT, "\n\n%s", str(R.string.setup_touched_both));
            default -> "";
        };
    }

    private void cancel() {
        new MaterialAlertDialogBuilder(context)
            .setTitle(R.string.setup_cancel_ask)
            .setMessage(state.setup.own ? R.string.setup_cancel_partition : R.string.setup_cancel_disk)
            .setPositiveButton(R.string.windows_build_cancel_action, (dialog, which) -> vm.cancelInstall())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void done() {
        var plan = state.setup;
        var head = ui.column(16);
        head.setGravity(Gravity.CENTER_HORIZONTAL);
        var mark = new BootScreen.MarkView(context, ui.dp(4));
        mark.set(BootScreen.Mark.DONE);
        head.addView(mark, ui.size(88, 88));
        head.addView(ui.title(str(R.string.setup_installed), 26), new LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP));
        head.addView(ui.text(plan.problem != null ? str(R.string.setup_not_startable, plan.problem) : str(R.string.setup_first_start), Ui.MUTED, 15),
            new LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP));
        content.addView(head, Ui.fill());
        if (plan.entry != null) {
            var card = ui.card();
            card.addView(ui.toggle(str(R.string.default_set), plan.start, vm::toggleStart));
            content.addView(card, Ui.fill());
        }
        content.addView(logCard(plan.log), Ui.fill());
        fillLog();
        footer.addView(ui.outlined(str(R.string.setup_home), Ui.TEXT, true, vm::leaveSetup), Ui.wide());
        footer.addView(ui.filled(str(R.string.home_start), state.canBoot(), () -> {
            vm.leaveSetup();
            host.confirmBoot();
        }), Ui.wide());
    }
}
