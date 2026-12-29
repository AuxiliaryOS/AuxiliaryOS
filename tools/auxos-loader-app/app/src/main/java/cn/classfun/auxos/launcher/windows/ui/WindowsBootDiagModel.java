// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright DroidVM contributors
package cn.classfun.auxos.launcher.windows.ui;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * Pure-Java data model for Windows Boot Failure / BSOD Offline Diagnostics & Repair (#19).
 * Mirrors {@code wintool image diagnose-boot} and {@code wintool image repair-boot} payloads
 * surfaced through {@code WindowsOperationService}.
 */
public final class WindowsBootDiagModel {
    public static final String ACTION_DIAGNOSE_BOOT = "diagnose-boot";
    public static final String ACTION_REPAIR_BOOT = "repair-boot";
    public static final String WINDOWS_OPS_CAPABILITY = "tasks-v1";
    public static final String OPT_IN_DISCARD_HIBERNATION = "discard_hibernation";
    public static final String OPT_IN_DISCARD_JOURNAL = "discard_journal";
    public static final String OPT_IN_ALLOW_TESTSIGNING = "allow_testsigning";
    public static final String STATUS_SKIPPED_REQUIRES_OPT_IN = "skipped_requires_opt_in";

    private WindowsBootDiagModel() {
    }

    public enum Severity {
        CRITICAL(3),
        ERROR(2),
        WARNING(1),
        INFO(0);

        public final int rank;

        Severity(int rank) {
            this.rank = rank;
        }

        @NonNull
        public static Severity fromWire(@Nullable String wire) {
            if (wire == null) return INFO;
            String norm = wire.trim().toLowerCase(Locale.ROOT);
            switch (norm) {
                case "critical":
                    return CRITICAL;
                case "error":
                    return ERROR;
                case "warning":
                case "warn":
                    return WARNING;
                default:
                    return INFO;
            }
        }
    }

    public static final class Issue {
        @NonNull public final String code;
        @NonNull public final Severity severity;
        @NonNull public final String category;
        @NonNull public final String bsodCode;
        public final boolean repairable;
        @NonNull public final String detail;
        @NonNull public final String requiresOptIn;
        public final boolean dataLoss;
        public final boolean lowersSecurity;

        public Issue(
            @Nullable String code,
            @NonNull Severity severity,
            @Nullable String category,
            @Nullable String bsodCode,
            boolean repairable,
            @Nullable String detail
        ) {
            this(new Builder()
                .core(code, severity, category, bsodCode)
                .outcome(repairable, detail)
            );
        }

        private Issue(@NonNull Builder b) {
            this.code = b.code;
            this.severity = b.severity;
            this.category = b.category;
            this.bsodCode = b.bsodCode;
            this.repairable = b.repairable;
            this.detail = b.detail;
            this.requiresOptIn = b.requiresOptIn;
            this.dataLoss = b.dataLoss;
            this.lowersSecurity = b.lowersSecurity;
        }

        public static final class Builder {
            private String code = "";
            private Severity severity = Severity.INFO;
            private String category = "";
            private String bsodCode = "";
            private boolean repairable = false;
            private String detail = "";
            private String requiresOptIn = "";
            private boolean dataLoss = false;
            private boolean lowersSecurity = false;

            @NonNull public Builder core(
                @Nullable String code,
                @NonNull Severity severity,
                @Nullable String category,
                @Nullable String bsodCode
            ) {
                this.code = nonNull(code);
                this.severity = severity;
                this.category = nonNull(category);
                this.bsodCode = nonNull(bsodCode);
                return this;
            }

            @NonNull public Builder outcome(boolean repairable, @Nullable String detail) {
                this.repairable = repairable;
                this.detail = nonNull(detail);
                return this;
            }

            @NonNull public Builder safety(
                @Nullable String requiresOptIn,
                boolean dataLoss,
                boolean lowersSecurity
            ) {
                this.requiresOptIn = nonNull(requiresOptIn);
                this.dataLoss = dataLoss;
                this.lowersSecurity = lowersSecurity;
                return this;
            }

            @NonNull public Issue build() {
                return new Issue(this);
            }
        }
    }

    public static final class EspSummary {
        public final boolean bootmgfwPresent;
        public final boolean bootmgfwValidPe;
        @NonNull public final String bootmgfwArch;
        public final boolean ntfsBackupPresent;
        public final boolean fallbackPresent;
        public final boolean fallbackValidPe;
        public final boolean fallbackMatchesBootmgfw;
        public final boolean winloadPresent;
        public final boolean winloadValidPe;
        public final boolean bcdPresent;
        public final boolean bcdValidHive;
        public final boolean bcdSystemStore;
        public final boolean bcdDeviceMatches;
        public final boolean bcdOsDeviceMatches;
        public final boolean bcdPathValid;
        public final boolean bcdTestSigning;
        public final boolean bcdNoIntegrityChecks;
        @NonNull public final String bcdDeviceKind;
        @NonNull public final String bcdOsDeviceKind;
        @NonNull public final String bcdBootmgrDeviceKind;
        @NonNull public final String bcdError;

        private EspSummary(@NonNull Builder b) {
            this.bootmgfwPresent = b.bootmgfwPresent;
            this.bootmgfwValidPe = b.bootmgfwValidPe;
            this.bootmgfwArch = b.bootmgfwArch;
            this.ntfsBackupPresent = b.ntfsBackupPresent;
            this.fallbackPresent = b.fallbackPresent;
            this.fallbackValidPe = b.fallbackValidPe;
            this.fallbackMatchesBootmgfw = b.fallbackMatchesBootmgfw;
            this.winloadPresent = b.winloadPresent;
            this.winloadValidPe = b.winloadValidPe;
            this.bcdPresent = b.bcdPresent;
            this.bcdValidHive = b.bcdValidHive;
            this.bcdSystemStore = b.bcdSystemStore;
            this.bcdDeviceMatches = b.bcdDeviceMatches;
            this.bcdOsDeviceMatches = b.bcdOsDeviceMatches;
            this.bcdPathValid = b.bcdPathValid;
            this.bcdTestSigning = b.bcdTestSigning;
            this.bcdNoIntegrityChecks = b.bcdNoIntegrityChecks;
            this.bcdDeviceKind = b.bcdDeviceKind;
            this.bcdOsDeviceKind = b.bcdOsDeviceKind;
            this.bcdBootmgrDeviceKind = b.bcdBootmgrDeviceKind;
            this.bcdError = b.bcdError;
        }

        public static final class Builder {
            private boolean bootmgfwPresent;
            private boolean bootmgfwValidPe;
            private String bootmgfwArch = "";
            private boolean ntfsBackupPresent;
            private boolean fallbackPresent;
            private boolean fallbackValidPe;
            private boolean fallbackMatchesBootmgfw;
            private boolean winloadPresent;
            private boolean winloadValidPe;
            private boolean bcdPresent;
            private boolean bcdValidHive;
            private boolean bcdSystemStore;
            private boolean bcdDeviceMatches;
            private boolean bcdOsDeviceMatches;
            private boolean bcdPathValid;
            private boolean bcdTestSigning;
            private boolean bcdNoIntegrityChecks;
            private String bcdDeviceKind = "";
            private String bcdOsDeviceKind = "";
            private String bcdBootmgrDeviceKind = "";
            private String bcdError = "";

            @NonNull public Builder bootmgfw(boolean present, boolean validPe, @Nullable String arch, boolean backup) {
                this.bootmgfwPresent = present;
                this.bootmgfwValidPe = validPe;
                this.bootmgfwArch = nonNull(arch);
                this.ntfsBackupPresent = backup;
                return this;
            }

            @NonNull public Builder fallback(boolean present, boolean validPe, boolean matches) {
                this.fallbackPresent = present;
                this.fallbackValidPe = validPe;
                this.fallbackMatchesBootmgfw = matches;
                return this;
            }

            @NonNull public Builder winload(boolean present, boolean validPe) {
                this.winloadPresent = present;
                this.winloadValidPe = validPe;
                return this;
            }

            @NonNull public Builder bcdBasics(boolean present, boolean validHive, boolean systemStore, @Nullable String err) {
                this.bcdPresent = present;
                this.bcdValidHive = validHive;
                this.bcdSystemStore = systemStore;
                this.bcdError = nonNull(err);
                return this;
            }

            @NonNull public Builder bcdLoader(boolean devOk, boolean osDevOk, boolean pathOk) {
                this.bcdDeviceMatches = devOk;
                this.bcdOsDeviceMatches = osDevOk;
                this.bcdPathValid = pathOk;
                return this;
            }

            @NonNull public Builder bcdFlags(boolean testSigning, boolean noIntegrity) {
                this.bcdTestSigning = testSigning;
                this.bcdNoIntegrityChecks = noIntegrity;
                return this;
            }

            @NonNull public Builder bcdDeviceKinds(
                @Nullable String deviceKind,
                @Nullable String osDeviceKind,
                @Nullable String bootmgrDeviceKind
            ) {
                this.bcdDeviceKind = nonNull(deviceKind);
                this.bcdOsDeviceKind = nonNull(osDeviceKind);
                this.bcdBootmgrDeviceKind = nonNull(bootmgrDeviceKind);
                return this;
            }

            @NonNull public EspSummary build() {
                return new EspSummary(this);
            }
        }
    }

    public static final class StorageDriverEntry {
        @NonNull public final String name;
        public final boolean servicePresent;
        public final int startValue;
        public final boolean bootStart;
        public final boolean binaryPresent;
        public final boolean inDriverDatabase;
        public final boolean unsignedOrTestSigned;

        public StorageDriverEntry(
            @Nullable String name,
            boolean servicePresent,
            int startValue,
            boolean bootStart,
            boolean binaryPresent,
            boolean inDriverDatabase,
            boolean unsignedOrTestSigned
        ) {
            this.name = nonNull(name);
            this.servicePresent = servicePresent;
            this.startValue = startValue;
            this.bootStart = bootStart;
            this.binaryPresent = binaryPresent;
            this.inDriverDatabase = inDriverDatabase;
            this.unsignedOrTestSigned = unsignedOrTestSigned;
        }
    }

    public static final class StorageSummary {
        public final boolean virtioInstalled;
        public final boolean unsignedOrTestSignedVirtio;
        public final boolean siPolicyActive;
        @NonNull public final List<StorageDriverEntry> drivers;

        public StorageSummary(
            boolean virtioInstalled,
            boolean unsignedOrTestSignedVirtio,
            boolean siPolicyActive,
            @Nullable List<StorageDriverEntry> drivers
        ) {
            this.virtioInstalled = virtioInstalled;
            this.unsignedOrTestSignedVirtio = unsignedOrTestSignedVirtio;
            this.siPolicyActive = siPolicyActive;
            this.drivers = drivers == null
                ? Collections.emptyList()
                : Collections.unmodifiableList(new ArrayList<>(drivers));
        }
    }

    public static final class BrokenService {
        @NonNull public final String service;
        public final int start;
        @NonNull public final String imagePath;
        @NonNull public final String reason;

        public BrokenService(
            @Nullable String service,
            int start,
            @Nullable String imagePath,
            @Nullable String reason
        ) {
            this.service = nonNull(service);
            this.start = start;
            this.imagePath = nonNull(imagePath);
            this.reason = nonNull(reason);
        }
    }

    public static final class ServicesSummary {
        public final int checkedCount;
        public final int brokenCount;
        @NonNull public final List<BrokenService> broken;

        public ServicesSummary(
            int checkedCount,
            int brokenCount,
            @Nullable List<BrokenService> broken
        ) {
            this.checkedCount = Math.max(0, checkedCount);
            this.brokenCount = Math.max(0, brokenCount);
            this.broken = broken == null
                ? Collections.emptyList()
                : Collections.unmodifiableList(new ArrayList<>(broken));
        }
    }

    public static final class NtfsSummary {
        @NonNull public final String state;
        public final boolean dirty;
        public final boolean hibernated;
        public final boolean journalOpen;
        public final boolean probeFailed;
        public final boolean hiberfilPresent;
        public final long hiberfilBytes;
        public final boolean systemHiveDirty;
        public final boolean blocksOfflineRepair;

        public NtfsSummary(
            @Nullable String state,
            boolean dirty,
            boolean hibernated,
            boolean journalOpen,
            boolean probeFailed,
            boolean hiberfilPresent,
            long hiberfilBytes,
            boolean systemHiveDirty,
            boolean blocksOfflineRepair
        ) {
            this.state = nonNull(state).isEmpty() ? "clean" : nonNull(state);
            this.dirty = dirty;
            this.hibernated = hibernated;
            this.journalOpen = journalOpen;
            this.probeFailed = probeFailed;
            this.hiberfilPresent = hiberfilPresent;
            this.hiberfilBytes = Math.max(0L, hiberfilBytes);
            this.systemHiveDirty = systemHiveDirty;
            this.blocksOfflineRepair = blocksOfflineRepair;
        }
    }

    public static final class CrashDump {
        @NonNull public final String path;
        public final long sizeBytes;
        public final boolean headerValid;
        @NonNull public final String format;
        @NonNull public final String arch;
        @NonNull public final String bugcheckCodeHex;
        @NonNull public final String bugcheckName;
        @NonNull public final List<String> params;
        @NonNull public final String systemTime;

        private CrashDump(@NonNull Builder b) {
            this.path = b.path;
            this.sizeBytes = b.sizeBytes;
            this.headerValid = b.headerValid;
            this.format = b.format;
            this.arch = b.arch;
            this.bugcheckCodeHex = b.bugcheckCodeHex;
            this.bugcheckName = b.bugcheckName;
            this.params = Collections.unmodifiableList(new ArrayList<>(b.params));
            this.systemTime = b.systemTime;
        }

        public static final class Builder {
            private String path = "";
            private long sizeBytes = 0L;
            private boolean headerValid = false;
            private String format = "";
            private String arch = "";
            private String bugcheckCodeHex = "";
            private String bugcheckName = "";
            private List<String> params = Collections.emptyList();
            private String systemTime = "";

            @NonNull public Builder file(@Nullable String path, long sizeBytes) {
                this.path = nonNull(path);
                this.sizeBytes = Math.max(0L, sizeBytes);
                return this;
            }

            @NonNull public Builder header(boolean valid, @Nullable String format, @Nullable String arch) {
                this.headerValid = valid;
                this.format = nonNull(format);
                this.arch = nonNull(arch);
                return this;
            }

            @NonNull public Builder bugcheck(@Nullable String codeHex, @Nullable String name, @Nullable List<String> params) {
                this.bugcheckCodeHex = nonNull(codeHex);
                this.bugcheckName = nonNull(name);
                if (params != null) this.params = new ArrayList<>(params);
                return this;
            }

            @NonNull public Builder systemTime(@Nullable String ts) {
                this.systemTime = nonNull(ts);
                return this;
            }

            @NonNull public CrashDump build() {
                return new CrashDump(this);
            }
        }
    }

    public static final class Diagnosis {
        public final boolean windows;
        @NonNull public final String arch;
        @NonNull public final String controlSet;
        public final boolean healthy;
        @NonNull public final List<Issue> issues;
        @NonNull public final EspSummary esp;
        @NonNull public final StorageSummary storage;
        @NonNull public final ServicesSummary services;
        @NonNull public final NtfsSummary ntfs;
        @NonNull public final List<CrashDump> crashDumps;

        private Diagnosis(@NonNull Builder b) {
            this.windows = b.windows;
            this.arch = b.arch;
            this.controlSet = b.controlSet;
            this.healthy = b.healthy;
            this.issues = Collections.unmodifiableList(new ArrayList<>(b.issues));
            this.esp = b.esp;
            this.storage = b.storage;
            this.services = b.services;
            this.ntfs = b.ntfs;
            this.crashDumps = Collections.unmodifiableList(new ArrayList<>(b.crashDumps));
        }

        public int repairableIssueCount() {
            int n = 0;
            for (Issue i : issues) {
                if (i.repairable) n++;
            }
            return n;
        }

        public boolean hasRepairableIssues() {
            return repairableIssueCount() > 0;
        }

        public int criticalOrErrorCount() {
            int n = 0;
            for (Issue i : issues) {
                if (i.severity == Severity.CRITICAL || i.severity == Severity.ERROR) n++;
            }
            return n;
        }

        @NonNull
        public Severity highestSeverity() {
            Severity max = Severity.INFO;
            for (Issue i : issues) {
                if (i.severity.rank > max.rank) max = i.severity;
            }
            return max;
        }

        public static final class Builder {
            private boolean windows = false;
            private String arch = "";
            private String controlSet = "";
            private boolean healthy = false;
            private List<Issue> issues = Collections.emptyList();
            private EspSummary esp = new EspSummary.Builder().build();
            private StorageSummary storage = new StorageSummary(false, false, false, Collections.emptyList());
            private ServicesSummary services = new ServicesSummary(0, 0, Collections.emptyList());
            private NtfsSummary ntfs = new NtfsSummary("clean", false, false, false, false, false, 0L, false, false);
            private List<CrashDump> crashDumps = Collections.emptyList();

            @NonNull public Builder overview(boolean windows, @Nullable String arch, @Nullable String controlSet, boolean healthy) {
                this.windows = windows;
                this.arch = nonNull(arch);
                this.controlSet = nonNull(controlSet);
                this.healthy = healthy;
                return this;
            }

            @NonNull public Builder issues(@Nullable List<Issue> v) {
                if (v != null) this.issues = new ArrayList<>(v);
                return this;
            }

            @NonNull public Builder esp(@NonNull EspSummary v) { this.esp = v; return this; }
            @NonNull public Builder storage(@NonNull StorageSummary v) { this.storage = v; return this; }
            @NonNull public Builder services(@NonNull ServicesSummary v) { this.services = v; return this; }
            @NonNull public Builder ntfs(@NonNull NtfsSummary v) { this.ntfs = v; return this; }

            @NonNull public Builder crashDumps(@Nullable List<CrashDump> v) {
                if (v != null) this.crashDumps = new ArrayList<>(v);
                return this;
            }

            @NonNull public Diagnosis build() {
                return new Diagnosis(this);
            }
        }
    }

    public static final class BackupFile {
        @NonNull public final String target;
        @NonNull public final String backupPath;
        public final long bytes;

        public BackupFile(@Nullable String target, @Nullable String backupPath, long bytes) {
            this.target = nonNull(target);
            this.backupPath = nonNull(backupPath);
            this.bytes = Math.max(0L, bytes);
        }
    }

    public static final class RepairAction {
        @NonNull public final String action;
        @NonNull public final String status;
        @NonNull public final String detail;
        public final boolean dataLoss;
        public final boolean lowersSecurity;
        @NonNull public final String requiresOptIn;
        public final boolean suggestion;

        public RepairAction(@Nullable String action, @Nullable String status, @Nullable String detail) {
            this(action, status, detail, false, false, "", false);
        }

        public RepairAction(
            @Nullable String action,
            @Nullable String status,
            @Nullable String detail,
            boolean dataLoss,
            boolean lowersSecurity,
            @Nullable String requiresOptIn,
            boolean suggestion
        ) {
            this.action = nonNull(action);
            this.status = nonNull(status);
            this.detail = nonNull(detail);
            this.dataLoss = dataLoss;
            this.lowersSecurity = lowersSecurity;
            this.requiresOptIn = nonNull(requiresOptIn);
            this.suggestion = suggestion;
        }

        public boolean isApplied() {
            return "applied".equalsIgnoreCase(status);
        }

        public boolean isSkippedRequiresOptIn() {
            return STATUS_SKIPPED_REQUIRES_OPT_IN.equalsIgnoreCase(status);
        }
    }

    public static final class RepairResult {
        @NonNull public final String mode;
        public final boolean dryRun;
        public final boolean applied;
        public final boolean mutated;
        public final boolean healthyBefore;
        public final boolean healthyAfter;
        public final boolean optDiscardHibernation;
        public final boolean optDiscardJournal;
        public final boolean optAllowTestsigning;
        @NonNull public final List<RepairAction> actions;
        @NonNull public final List<BackupFile> backups;
        @Nullable public final Diagnosis diagnosisBefore;
        @Nullable public final Diagnosis diagnosisAfter;

        private RepairResult(@NonNull Builder b) {
            this.mode = b.mode;
            this.dryRun = b.dryRun;
            this.applied = b.applied;
            this.mutated = b.mutated;
            this.healthyBefore = b.healthyBefore;
            this.healthyAfter = b.healthyAfter;
            this.optDiscardHibernation = b.optDiscardHibernation;
            this.optDiscardJournal = b.optDiscardJournal;
            this.optAllowTestsigning = b.optAllowTestsigning;
            this.actions = Collections.unmodifiableList(new ArrayList<>(b.actions));
            this.backups = Collections.unmodifiableList(new ArrayList<>(b.backups));
            this.diagnosisBefore = b.diagnosisBefore;
            this.diagnosisAfter = b.diagnosisAfter;
        }

        public static final class Builder {
            private String mode = "dry-run";
            private boolean dryRun = true;
            private boolean applied = false;
            private boolean mutated = false;
            private boolean healthyBefore = false;
            private boolean healthyAfter = false;
            private boolean optDiscardHibernation = false;
            private boolean optDiscardJournal = false;
            private boolean optAllowTestsigning = false;
            private List<RepairAction> actions = Collections.emptyList();
            private List<BackupFile> backups = Collections.emptyList();
            @Nullable private Diagnosis diagnosisBefore;
            @Nullable private Diagnosis diagnosisAfter;

            @NonNull public Builder execution(@Nullable String mode, boolean dryRun, boolean applied, boolean mutated) {
                this.mode = nonNull(mode).isEmpty() ? (dryRun ? "dry-run" : "apply") : nonNull(mode);
                this.dryRun = dryRun;
                this.applied = applied;
                this.mutated = mutated;
                return this;
            }

            @NonNull public Builder health(boolean before, boolean after) {
                this.healthyBefore = before;
                this.healthyAfter = after;
                return this;
            }

            @NonNull public Builder options(boolean discardHibernation, boolean discardJournal, boolean allowTestsigning) {
                this.optDiscardHibernation = discardHibernation;
                this.optDiscardJournal = discardJournal;
                this.optAllowTestsigning = allowTestsigning;
                return this;
            }

            @NonNull public Builder actions(@Nullable List<RepairAction> list) {
                if (list != null) this.actions = new ArrayList<>(list);
                return this;
            }

            @NonNull public Builder backups(@Nullable List<BackupFile> list) {
                if (list != null) this.backups = new ArrayList<>(list);
                return this;
            }

            @NonNull public Builder diagnoses(@Nullable Diagnosis before, @Nullable Diagnosis after) {
                this.diagnosisBefore = before;
                this.diagnosisAfter = after;
                return this;
            }

            @NonNull public RepairResult build() {
                return new RepairResult(this);
            }
        }
    }

    /** True when diagnostics or preview show a gated discard-hibernation opt-in action. */
    public static boolean hasDiscardHibernationOptIn(
        @Nullable Diagnosis diag,
        @Nullable RepairResult repair
    ) {
        if (diag != null && diag.ntfs.probeFailed) {
            return false;
        }
        if (repair != null) {
            for (RepairAction a : repair.actions) {
                if (OPT_IN_DISCARD_HIBERNATION.equalsIgnoreCase(a.requiresOptIn)
                    || OPT_IN_DISCARD_HIBERNATION.equalsIgnoreCase(a.action)) {
                    return true;
                }
            }
        }
        if (diag != null) {
            for (Issue i : diag.issues) {
                if (OPT_IN_DISCARD_HIBERNATION.equalsIgnoreCase(i.requiresOptIn)) {
                    return true;
                }
            }
            return diag.ntfs.hibernated || diag.ntfs.hiberfilPresent;
        }
        return false;
    }

    /** True when diagnostics or preview show a gated discard-journal opt-in action. */
    public static boolean hasDiscardJournalOptIn(
        @Nullable Diagnosis diag,
        @Nullable RepairResult repair
    ) {
        if (diag != null && diag.ntfs.probeFailed) {
            return false;
        }
        if (repair != null) {
            for (RepairAction a : repair.actions) {
                if (OPT_IN_DISCARD_JOURNAL.equalsIgnoreCase(a.requiresOptIn)
                    || OPT_IN_DISCARD_JOURNAL.equalsIgnoreCase(a.action)) {
                    return true;
                }
            }
        }
        if (diag != null) {
            for (Issue i : diag.issues) {
                if (OPT_IN_DISCARD_JOURNAL.equalsIgnoreCase(i.requiresOptIn)) {
                    return true;
                }
            }
            return diag.ntfs.journalOpen;
        }
        return false;
    }

    /** True when diagnostics or preview show a gated test-signing opt-in suggestion/action. */
    public static boolean hasAllowTestsigningOptIn(
        @Nullable Diagnosis diag,
        @Nullable RepairResult repair
    ) {
        if (repair != null) {
            for (RepairAction a : repair.actions) {
                if (OPT_IN_ALLOW_TESTSIGNING.equalsIgnoreCase(a.requiresOptIn)
                    || "enable_testsigning".equalsIgnoreCase(a.action)
                    || OPT_IN_ALLOW_TESTSIGNING.equalsIgnoreCase(a.action)) {
                    return true;
                }
            }
        }
        if (diag != null) {
            for (Issue i : diag.issues) {
                if (OPT_IN_ALLOW_TESTSIGNING.equalsIgnoreCase(i.requiresOptIn)) {
                    return true;
                }
            }
            return diag.storage.unsignedOrTestSignedVirtio && !diag.esp.bcdTestSigning;
        }
        return false;
    }

    public static boolean isBootDiagCapabilitySupported(
        @Nullable String windowsOpsCapability,
        boolean bootDiagFlag
    ) {
        return WINDOWS_OPS_CAPABILITY.equals(windowsOpsCapability) && bootDiagFlag;
    }

    @NonNull
    public static String formatBytes(long bytes) {
        if (bytes < 0L) return "0 B";
        if (bytes < 1024L) return String.format(Locale.US, "%d B", bytes);
        if (bytes < 1024L * 1024L) return String.format(Locale.US, "%.1f KiB", bytes / 1024.0);
        if (bytes < 1024L * 1024L * 1024L) {
            return String.format(Locale.US, "%.1f MiB", bytes / (1024.0 * 1024.0));
        }
        return String.format(Locale.US, "%.2f GiB", bytes / (1024.0 * 1024.0 * 1024.0));
    }

    @NonNull
    private static String nonNull(@Nullable String s) {
        return s == null ? "" : s;
    }
}
