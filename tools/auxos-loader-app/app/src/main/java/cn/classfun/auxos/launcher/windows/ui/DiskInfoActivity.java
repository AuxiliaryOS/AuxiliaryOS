// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.os.Bundle;
import android.text.InputFilter;
import android.text.InputType;
import android.text.TextUtils;
import android.text.format.DateUtils;
import android.text.format.Formatter;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.widget.PopupMenu;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONException;
import org.json.JSONObject;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.ExportDialog;
import cn.classfun.auxos.launcher.windows.UsbExportDialog;
import cn.classfun.auxos.launcher.windows.disk.DiskFormat;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskConfig;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;

/** A disk: what it is, its snapshots, and what can be done with it. */
public final class DiskInfoActivity extends PageActivity {
    private static final int MOST_INDENTED = 6;
    private static final String SNAPSHOT = ".avhdx";

    /** One file of a disk and its snapshots, and those that stand on it. */
    private static final class Node {
        final String name, parent;
        final long modified, allocated;
        final boolean disk, current;
        final List<Node> children = new ArrayList<>();

        Node(@NonNull JSONObject row) throws JSONException {
            name = row.getString("name");
            parent = row.optString("parent");
            modified = row.optLong("modified") * 1000;
            allocated = row.optLong("allocated");
            disk = row.optBoolean("disk");
            current = row.optBoolean("current");
        }

        /** From this file up to the shown disk; empty if that stands on another one. */
        @NonNull
        List<Node> path() {
            var path = new ArrayList<Node>();
            if (current) path.add(this);
            for (var child : children) {
                if (!path.isEmpty()) break;
                path.addAll(child.path());
                if (!path.isEmpty()) path.add(0, this);
            }
            return path;
        }
    }

    private enum Tab {
        INFO(R.string.disk_info), SNAPSHOTS(R.string.disk_snapshots), LAYERS(R.string.disk_layers);

        final int title;

        Tab(int title) {
            this.title = title;
        }
    }

    private record Choice(@NonNull String title, @NonNull Runnable action) {
    }

    private UUID id;
    private List<DiskConfig> disks = List.of();
    @Nullable
    private DiskConfig disk;
    /** What is lent over USB. */
    @Nullable
    private UsbExport usb;
    /** Of its files to other apps. */
    @Nullable
    private String export;
    /** Why there is no root: somebody writes to the disk meanwhile. */
    @Nullable
    private String layersFailed;
    @Nullable
    private Node root;
    private Tab tab = Tab.INFO;
    private final Set<String> collapsed = new HashSet<>();
    private boolean busy;
    @Nullable
    private String phase;
    private float fraction;
    private int asked;
    /** What the page was drawn from. */
    private String shown = "";

    @NonNull
    public static Intent createIntent(@NonNull Context context, @NonNull UUID id) {
        return withDisk(new Intent(context, DiskInfoActivity.class), id);
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        id = diskId();
        clear("");
    }

    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        // also after a change on another page
        if (focused && !busy && id != null) load();
    }

    // ---- what there is

    private void load() {
        int mine = ++asked;
        runOnPool(() -> {
            var store = new DiskStore();
            var all = new ArrayList<DiskConfig>();
            DiskConfig own = null;
            Node tree = null;
            String error = null, answer = "", lent = null, hidden = null;
            UsbExport lentUsb = null;
            try {
                store.load(this);
                for (int i = 0; i < store.size(); i++) {
                    all.add(store.get(i));
                    if (store.get(i).getId().equals(id)) own = store.get(i);
                    answer += store.get(i).getFullPath() + store.get(i).diskSize + store.get(i).allocated;
                }
                lent = ExportDialog.exportOf(this, id.toString());
                lentUsb = UsbExport.status();
                answer += lent + lentUsb;
                if (own != null && own.getFormat() == DiskFormat.VHDX) try {
                    var nodes = WindowsOperationClient.runBlocking(operation("disk-layers", id), null);
                    tree = tree(nodes);
                    answer += nodes;
                } catch (Exception e) {
                    // Lent for writing. That is ended on this page, so all the rest of it has to be there.
                    if (lent == null && (lentUsb == null || !lentUsb.id().equals(id.toString()))) throw e;
                    hidden = String.valueOf(e.getMessage());
                    answer += hidden;
                }
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var found = own;
            var first = tree;
            var why = error;
            var said = answer;
            var exported = lent;
            var overUsb = lentUsb;
            var noLayers = hidden;
            runOnUiThread(() -> {
                if (gone() || mine != asked || busy) return;
                if (found == null && why == null) {
                    finish(); // it was deleted
                    return;
                }
                if (why != null) fail(why);
                if (found == null || said.equals(shown)) return; // drawing it again would swallow a tap
                shown = said;
                disks = all;
                disk = found;
                export = exported;
                usb = overUsb;
                root = first;
                layersFailed = noLayers;
                show();
            });
        });
    }

    @Nullable
    private static Node tree(@NonNull JSONObject answer) throws JSONException {
        var payload = answer.optJSONObject("payload");
        var rows = (payload == null ? answer : payload).getJSONArray("nodes");
        var nodes = new HashMap<String, Node>();
        for (int i = 0; i < rows.length(); i++) {
            var node = new Node(rows.getJSONObject(i));
            nodes.put(node.name, node);
        }
        Node first = null;
        for (int i = 0; i < rows.length(); i++) {
            var node = nodes.get(rows.getJSONObject(i).getString("name"));
            if (node == null) continue;
            var parent = nodes.get(node.parent);
            if (parent != null) parent.children.add(node);
            else first = node;
        }
        for (var node : nodes.values()) node.children.sort((a, b) -> a.modified != b.modified ? Long.compare(a.modified, b.modified) : a.name.compareTo(b.name));
        return first;
    }

    @NonNull
    private static JSONObject operation(@NonNull String action, @NonNull UUID of, @NonNull String... arguments) {
        try {
            var operation = new JSONObject().put("action", action).put("diskId", of.toString());
            for (int i = 0; i < arguments.length; i += 2) operation.put(arguments[i], arguments[i + 1]);
            return operation;
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private void run(@NonNull JSONObject operation) {
        run(operation, payload -> {
        });
    }

    private void run(@NonNull JSONObject operation, @NonNull Consumer<JSONObject> then) {
        run(operation, then, this::fail);
    }

    /** One at a time. `then` follows only on success. */
    private void run(@NonNull JSONObject operation, @NonNull Consumer<JSONObject> then, @NonNull Consumer<String> failed) {
        if (busy) return;
        busy = true;
        phase = null;
        fraction = -1;
        show();
        runOnPool(() -> {
            String error = null;
            JSONObject payload = null;
            try {
                var client = new WindowsOperationClient(DaemonConnection.getInstance()::request);
                var status = client.await(client.start(operation), now -> runOnUiThread(() -> {
                    if (gone() || !busy) return;
                    phase = now.phase;
                    fraction = now.total > 0 ? Math.min(1f, (float) now.completed / now.total) : -1;
                    show();
                }));
                if (status.succeeded()) payload = status.payload();
                else error = String.valueOf(status.message);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var why = error;
            var answer = payload == null ? new JSONObject() : payload;
            runOnUiThread(() -> {
                busy = false;
                if (gone()) return;
                show();
                if (why == null) then.accept(answer);
                else failed.accept(why);
                if (!busy) load();
            });
        });
    }

    // ---- what can be done

    private void askName(@NonNull String title, @NonNull String hint, @NonNull String text, @NonNull Consumer<String> then) {
        var field = new TextInputLayout(this);
        field.setHint(hint);
        var input = new TextInputEditText(field.getContext());
        input.setInputType(InputType.TYPE_CLASS_TEXT);
        input.setSingleLine(true);
        input.setFilters(new InputFilter[]{new InputFilter.LengthFilter(40)});
        input.setText(text);
        field.addView(input);
        var box = new FrameLayout(this);
        ui.pad(box, 24, 8, 24, 0);
        box.addView(field);
        new MaterialAlertDialogBuilder(this)
            .setTitle(title)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (dialog, which) -> {
                var name = String.valueOf(input.getText()).trim();
                // As the service checks it: what neither Windows nor Linux has a use for in a file name.
                if (name.isEmpty() || name.startsWith(".") || name.endsWith(".") || name.matches("(?s).*[/\\\\:*?\"<>|\\p{Cntrl}].*"))
                    fail(str(R.string.disk_name_bad, name));
                else then.accept(name);
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void resize(@NonNull DiskConfig disk) {
        run(operation("disk-size-limits", id), plan -> ResizeDiskDialog.show(this, disk, plan, mib -> {
            try {
                run(WindowsOperationClient.resizeDiskOp(id.toString(), mib > ResizeDiskDialog.sizeGib(disk) * 1024, mib));
            } catch (JSONException e) {
                throw new IllegalStateException(e);
            }
        }));
    }

    private void snapshot(@NonNull DiskConfig of) {
        askName(str(R.string.disk_snapshot), str(R.string.c_name), timestamp(), name -> run(operation("disk-snapshot", of.getId(), "name", name)));
    }

    @NonNull
    private static String timestamp() {
        return new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
    }

    /** `of`: the disk that has the snapshot. */
    private void derive(@NonNull UUID of, @NonNull String snapshot, @NonNull String name) {
        run(operation("disk-derive", of, "snapshot", snapshot, "name", name), made -> settle(made.optString("diskId")));
    }

    /**
     * What a disk stands on must not change any more. So the disk as it is now becomes the base, and the disk
     * goes on on top of it next to the new one.
     */
    private void derive(@NonNull DiskConfig from) {
        askName(str(R.string.disk_derive), str(R.string.disk_name), "", name -> {
            var base = timestamp();
            var stem = from.getName().substring(0, from.getName().lastIndexOf('.'));
            run(operation("disk-snapshot", from.getId(), "name", base), done -> derive(from.getId(), String.format(Locale.ROOT, "%s.%s%s", stem, base, SNAPSHOT), name));
        });
    }

    private void revert(@NonNull DiskConfig disk, @NonNull Node snapshot) {
        confirm(str(R.string.disk_revert), String.join("\n\n", str(R.string.part_from_to, disk.getName(), label(snapshot)), str(R.string.disk_revert_lost)), () ->
            run(operation("disk-revert", id, "snapshot", snapshot.name), done -> settle(id.toString())));
    }

    private void drop(@NonNull Node snapshot) {
        var user = snapshot.children.size() == 1 ? diskAbove(snapshot.children.get(0)) : null;
        confirm(str(R.string.disk_snapshot_delete), label(snapshot), () -> {
            if (user != null) run(operation("disk-merge", user.getId(), "snapshot", snapshot.name));
            else run(operation("disk-drop-snapshot", id, "snapshot", snapshot.name));
        });
    }

    /** A Windows that was copied from another disk still looks for that one. */
    private void settle(@NonNull String of) {
        if (of.isEmpty()) return;
        try {
            var setUp = WindowsOperationClient.winvdisksSetupOp(of);
            run(WindowsOperationClient.winvdisksStatusOp(of), status -> {
                if (status.optBoolean("installed")) run(setUp);
            }, notWindows -> {
            });
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    @Nullable
    private DiskConfig configOf(@NonNull Node node) {
        if (disk == null) return null;
        var own = disk.getFullPath();
        var path = own.substring(0, own.lastIndexOf('/') + 1) + node.name;
        for (var one : disks) if (one.getFullPath().equals(path)) return one;
        return null;
    }

    /** A disk that stands on this file, the shown one if it does. */
    @Nullable
    private DiskConfig diskAbove(@NonNull Node node) {
        if (node.disk) return configOf(node);
        DiskConfig found = null;
        for (var child : node.children) {
            var above = diskAbove(child);
            if (above != null && (found == null || above.getId().equals(id))) found = above;
        }
        return found;
    }

    /** What the user called it: the file is DISK.LABEL.avhdx. */
    @NonNull
    private String label(@NonNull Node node) {
        if (!node.name.endsWith(SNAPSHOT)) return node.name;
        var name = node.name.substring(0, node.name.length() - SNAPSHOT.length());
        int cut = 0;
        for (var one : disks) {
            var stem = one.getName().substring(0, one.getName().lastIndexOf('.') + 1); // with its dot
            if (stem.isEmpty()) continue;
            if (name.startsWith(stem) && name.length() > stem.length()) cut = Math.max(cut, stem.length());
        }
        return name.substring(cut);
    }

    @NonNull
    private List<Choice> choices(@NonNull Node node) {
        var choices = new ArrayList<Choice>();
        if (disk == null) return choices;
        var own = disk;
        if (node.disk) {
            var config = configOf(node);
            if (config == null) return choices;
            choices.add(new Choice(str(R.string.disk_derive), () -> derive(config)));
            if (!node.current) choices.add(new Choice(str(R.string.disk_open), () -> startActivity(createIntent(this, config.getId()))));
            return choices;
        }
        choices.add(new Choice(str(R.string.disk_derive), () ->
            askName(str(R.string.disk_derive), str(R.string.disk_name), "", name -> derive(id, node.name, name))));
        if (tab == Tab.LAYERS) return choices;
        choices.add(new Choice(str(R.string.disk_snapshot_from), () -> askName(str(R.string.disk_snapshot_from), str(R.string.c_name), timestamp(), name ->
            run(operation("disk-snapshot", id, "snapshot", node.name, "name", name)))));
        choices.add(new Choice(str(R.string.disk_revert), () -> revert(own, node)));
        if (node.children.isEmpty() || (node.children.size() == 1 && diskAbove(node.children.get(0)) != null))
            choices.add(new Choice(str(R.string.disk_snapshot_delete), () -> drop(node)));
        return choices;
    }

    /** The shown disk with its snapshots: those it stands on, and those it was taken back from. */
    @NonNull
    private static List<Layer> snapshots(@NonNull String stem, @NonNull Node from, @NonNull List<Node> path) {
        var above = new ArrayList<Layer>();
        for (var child : from.children) above.addAll(snapshots(stem, child, path));
        return path.contains(from) || (!from.disk && from.name.startsWith(stem)) ? List.of(new Layer(from, above)) : above;
    }

    /** What is left of the tree without snapshots that only one disk stands on. */
    @NonNull
    private static List<Layer> layers(@NonNull Node from) {
        var above = new ArrayList<Layer>();
        for (var child : from.children) above.addAll(layers(child));
        return from.disk || above.size() > 1 ? List.of(new Layer(from, above)) : above;
    }

    private record Layer(@NonNull Node node, @NonNull List<Layer> above) {
        int count() {
            int count = above.size();
            for (var layer : above) count += layer.count();
            return count;
        }
    }

    // ---- the page

    private void show() {
        if (disk == null) return;
        clear(disk.getName());
        if (busy) add(progress(phase == null || phase.isEmpty() ? null : WindowsLocaleHelper.formatOperationPhase(this, phase), fraction));
        boolean vhdx = disk.getFormat() == DiskFormat.VHDX;
        if (vhdx) {
            var tabs = ui.row(8);
            for (var one : Tab.values()) tabs.addView(tabButton(one));
            add(tabs);
        }
        if (!vhdx || tab == Tab.INFO) showInfo(disk, vhdx);
        else if (tab == Tab.SNAPSHOTS) showSnapshots(disk);
        else showLayers(disk);
    }

    @NonNull
    private View tabButton(@NonNull Tab which) {
        boolean here = which == tab;
        var button = Ui.medium(ui.text(str(which.title), here ? Ui.ACCENT : Ui.MUTED, 15));
        button.setGravity(Gravity.CENTER);
        button.setMinHeight(ui.dp(44));
        ui.pad(button, 18, 0, 18, 0);
        button.setSelected(here);
        ui.clickable(button, ui.shape(here ? Ui.tint(Ui.ACCENT) : Color.TRANSPARENT, 0, 12), 12, () -> {
            tab = which;
            show();
        });
        return button;
    }

    @NonNull
    private String size(long bytes) {
        return Formatter.formatFileSize(this, bytes);
    }

    private void showInfo(@NonNull DiskConfig disk, boolean vhdx) {
        var format = disk.getName().substring(disk.getName().lastIndexOf('.') + 1).toUpperCase(Locale.ROOT);
        var head = ui.card();
        ui.pad(head, 16, 16, 16, 16);
        var row = ui.row(16);
        row.addView(ui.icon(R.drawable.ic_line_disk, Ui.ACCENT, 44));
        var text = ui.column(2);
        text.addView(ui.title(dots(size(disk.diskSize), format), 18));
        text.addView(Ui.mono(ui.text(disk.getFullPath(), Ui.MUTED, 13)));
        row.addView(text, Ui.wide());
        head.addView(row, Ui.fill());
        add(head);

        var actions = new ArrayList<Choice>();
        actions.add(new Choice(str(R.string.windows_settings), () -> startActivity(WindowsDiskServiceActivity.createIntent(this, id))));
        actions.add(export == null
            ? new Choice(str(R.string.export_title), () -> ExportDialog.disk(this, ui, id.toString(), disk.getName(), this::load))
            : new Choice(str(R.string.export_stop), () -> ExportDialog.stop(this, export, this::load)));
        var usbDialog = new UsbExportDialog(this, ui, this::load);
        actions.add(usb != null && usb.id().equals(id.toString()) ? new Choice(str(R.string.usb_disconnect), usbDialog::stop)
            : new Choice(str(R.string.usb_title), () -> usbDialog.image(id.toString(), disk.getName())));
        actions.add(new Choice(str(R.string.disk_partitions), () -> startActivity(DiskPartitionsActivity.createIntent(this, id))));
        if (vhdx && !disk.differencing) actions.add(new Choice(str(R.string.disk_resize), () -> resize(disk)));
        if (vhdx) actions.add(new Choice(str(R.string.disk_snapshot), () -> snapshot(disk)));
        LinearLayout pair = null;
        for (var action : actions) {
            if (pair == null) add(pair = ui.row(10));
            pair.addView(ui.outlined(action.title, Ui.ACCENT, !busy, action.action), Ui.wide());
            if (pair.getChildCount() == 2) pair = null;
        }
        var delete = ui.outlined(str(R.string.disk_delete), Ui.RED, !busy, () ->
            confirm(str(R.string.disk_delete), String.join("\n\n", disk.getFullPath(), str(R.string.c_files_of_disk_lost)), () -> run(operation("disk-delete", id))));
        if (pair == null) add(delete);
        else pair.addView(delete, Ui.wide());

        var card = ui.card();
        card.addView(ui.label(str(R.string.c_basics)));
        card.addView(ui.info(str(R.string.c_format), format));
        card.addView(ui.divider());
        card.addView(ui.info(str(R.string.disk_virtual_size), size(disk.diskSize)));
        card.addView(ui.divider());
        card.addView(ui.info(str(R.string.disk_real_size), size(disk.allocated)));
        var path = root == null ? List.<Node>of() : root.path();
        if (!path.isEmpty()) {
            card.addView(ui.divider());
            card.addView(ui.info(str(R.string.disk_snapshots), String.valueOf(path.size() - 1)));
        }
        if (path.size() > 1) {
            card.addView(ui.divider());
            card.addView(ui.info(str(R.string.disk_base), label(path.get(path.size() - 2))));
        }
        add(card);
    }

    @NonNull
    private LinearLayout listCard(@NonNull String title, @NonNull String action, @NonNull Runnable run) {
        var card = ui.card();
        var top = ui.row(12);
        top.addView(ui.label(title), Ui.wide());
        if (!busy) top.addView(ui.action(action, run));
        card.addView(top, Ui.fill());
        return card;
    }

    private void showSnapshots(@NonNull DiskConfig disk) {
        if (root == null) { showNoLayers(); return; }
        var card = listCard(str(R.string.disk_snapshots), str(R.string.disk_snapshot), () -> snapshot(disk));
        var path = root.path();
        var stem = disk.getName().substring(0, disk.getName().lastIndexOf('.') + 1);
        for (var layer : snapshots(stem, root, path)) addLayer(card, layer, 0, new HashSet<>(path));
        add(card);
    }

    private void showLayers(@NonNull DiskConfig disk) {
        if (root == null) { showNoLayers(); return; }
        var card = listCard(str(R.string.disk_layers), str(R.string.disk_derive), () -> derive(disk));
        for (var layer : layers(root)) addLayer(card, layer, 0, new HashSet<>(root.path()));
        add(card);
    }

    private void showNoLayers() {
        if (layersFailed == null) return;
        var card = ui.card();
        ui.pad(card, 16, 16, 16, 16);
        card.addView(ui.text(DaemonMessages.explain(this, layersFailed), Ui.MUTED, 14));
        add(card);
    }

    private void addLayer(@NonNull LinearLayout card, @NonNull Layer layer, int depth, @NonNull Set<Node> own) {
        var node = layer.node;
        boolean closed = collapsed.contains(node.name), base = tab == Tab.LAYERS && !node.disk;
        var row = row(node, base ? node.name.substring(0, node.name.length() - SNAPSHOT.length()) : label(node),
            node.disk ? R.drawable.ic_line_disk : base ? R.drawable.ic_line_lock : R.drawable.ic_line_snapshot, own.contains(node),
            closed ? String.format(Locale.ROOT, "+%d", layer.count()) : "", node.current ? str(R.string.disk_current) : base ? str(R.string.disk_base) : null);
        ui.pad(row, Math.min(depth, MOST_INDENTED) * 20, 0, 0, 0);
        var fold = ui.iconButton(R.drawable.ic_line_chevron, str(closed ? R.string.c_unfold : R.string.c_fold), Ui.MUTED, () -> {
            if (!collapsed.remove(node.name)) collapsed.add(node.name);
            show();
        });
        int side = ui.dp(9);
        fold.setPadding(side, side, side, side);
        fold.setRotation(closed ? 0 : 90);
        if (layer.above.isEmpty()) fold.setVisibility(View.INVISIBLE);
        row.addView(fold, 0, ui.size(36, 36));
        card.addView(row);
        if (!closed) for (var above : layer.above) addLayer(card, above, depth + 1, own);
    }

    /** One file; a tap opens what can be done with it. */
    @NonNull
    private LinearLayout row(@NonNull Node node, @NonNull String title, int icon, boolean own, @NonNull String more, @Nullable String mark) {
        var choices = choices(node);
        var row = ui.entry(null);
        row.setShowDividers(LinearLayout.SHOW_DIVIDER_NONE);
        row.setMinimumHeight(ui.dp(56));
        if (!busy && !choices.isEmpty()) ui.clickable(row, null, 10, () -> {
            var menu = new PopupMenu(this, row, Gravity.END);
            for (int i = 0; i < choices.size(); i++) menu.getMenu().add(0, i, i, choices.get(i).title);
            menu.setOnMenuItemClickListener(item -> {
                choices.get(item.getItemId()).action.run();
                return true;
            });
            menu.show();
        });
        row.addView(ui.icon(icon, own ? Ui.ACCENT : Ui.MUTED, 22));
        var text = ui.column(2);
        ui.pad(text, 12, 8, 8, 8);
        text.addView(Ui.oneLine(ui.text(title, Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        text.addView(ui.text(dots(DateUtils.formatDateTime(this, node.modified, DateUtils.FORMAT_SHOW_DATE | DateUtils.FORMAT_SHOW_TIME),
            size(node.allocated), more), Ui.MUTED, 12));
        row.addView(text, Ui.wide());
        if (mark != null) row.addView(ui.pill(mark, node.disk || own ? Ui.ACCENT : Ui.MUTED));
        return row;
    }
}
