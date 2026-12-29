// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.size.SizeUtils.formatSize;

import android.content.Context;
import android.os.SystemClock;

import androidx.annotation.NonNull;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.Status;
import cn.classfun.auxos.launcher.windows.ui.WindowsLocaleHelper;

/** What an installation has done, line by line, and the figures of what it does now. Only touched on the main thread. */
public final class SetupLog {
    /** Lines are only added. */
    public final List<String> lines = new ArrayList<>();
    /** How much of it, how fast and how long still; and which file. Empty when that is not known. */
    @NonNull
    public String figures = "", file = "";
    /** When the installation began, and what it does now, by elapsedRealtime(). */
    public final long began = SystemClock.elapsedRealtime();
    public long since = began;
    /** It waits for an answer from the server, and there is nothing to count. */
    public boolean waiting;
    /** Which try of it this is, 0 if that is not known. */
    public long attempt;

    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.ROOT);
    private String phase = "", name = "";
    private long index = -1, speed;
    private int quarter;
    private boolean cacheTold;

    public void add(@NonNull String line) {
        lines.add(String.format(Locale.ROOT, "[%s] %s", clock.format(new Date()), line));
    }

    void tell(@NonNull Context context, @NonNull Status s) {
        if (s.phase.isEmpty()) return;
        if (s.hasCacheSummary && !cacheTold) {
            cacheTold = true;
            if (s.cachedFiles > 0) add(context.getString(R.string.windows_uup_cached_skip_fmt, s.cachedFiles, formatSize(s.cachedBytes)));
            if (s.downloadFiles > 0) add(str(R.string.log_to_download, s.downloadFiles, formatSize(s.downloadBytes)));
        }
        boolean changed = !s.phase.equals(phase);
        if (changed) {
            if (waiting && (s.phase.equals("transfer") || s.phase.equals("resume_transfer"))) add(str(R.string.log_addresses, (SystemClock.elapsedRealtime() - since) / 1000));
            phase = s.phase;
            since = SystemClock.elapsedRealtime();
        }
        waiting = phase.equals("resolve");
        if (waiting && s.attempt > 1 && s.attempt > attempt) add(str(R.string.log_try, s.attempt));
        attempt = waiting ? s.attempt : 0;
        boolean files = s.hasFileProgress(), transfer = files && (phase.equals("transfer") || phase.equals("resume_transfer"));
        long total = s.total > 0 ? s.total : files ? s.downloadBytes : 0, done = Math.min(Math.max(0, s.completed), total);
        if (transfer) {
            speed = s.speedBps; // 0 while it is not known
            if (s.fileIndex != index) {
                var named = String.format(Locale.ROOT, "%s (%s)", s.fileName, formatSize(s.fileTotal));
                add(s.fileCount > 0 ? String.format(Locale.ROOT, "%d/%d %s", s.fileIndex, s.fileCount, named) : named);
            }
            index = s.fileIndex;
        }
        file = !files ? "" : dots(s.fileCount > 0 ? str(R.string.log_file, s.fileIndex, s.fileCount) : "", s.fileName,
            transfer ? String.format(Locale.ROOT, "%d%%", Math.min(100, s.fileDone * 100 / s.fileTotal)) : "");
        figures = total <= 0 ? "" : files || s.unit.equals("bytes") ? String.format(Locale.ROOT, "%s / %s", formatSize(done), formatSize(total))
            : s.unit.equals("files") ? context.getString(R.string.windows_op_unit_files_fmt, done, total)
            : s.unit.equals("percent") ? "" : String.format(Locale.ROOT, "%d / %d", done, total);
        if (transfer && speed > 0) figures = dots(figures, String.format(Locale.ROOT, "%s/s", formatSize(speed)), str(R.string.log_left, time((total - done) / speed)));
        // Every file has a line of its own above; what else there is gets one when it begins and at each quarter.
        if (transfer || files && phase.equals("verify_package")) return;
        var now = WindowsLocaleHelper.formatOperationPhase(context, phase);
        if (changed && (waiting || !now.equals(name))) {
            add(now);
            quarter = 0;
        }
        name = now;
        int at = waiting || total <= 0 ? 0 : (int) (done * 4 / total);
        if (at > quarter) {
            var part = String.format(Locale.ROOT, "%s %d%%", now, at * 25);
            add(figures.isEmpty() ? part : String.format(Locale.ROOT, "%s (%s)", part, figures));
        }
        quarter = Math.max(quarter, at);
    }

    /** Seconds as 1:05 or 1:02:03. */
    @NonNull
    public static String time(long seconds) {
        return seconds < 3600 ? String.format(Locale.ROOT, "%d:%02d", seconds / 60, seconds % 60)
            : String.format(Locale.ROOT, "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    }
}
