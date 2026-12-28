#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# Fast host-only checks: test selection rules, runner-groups policy probes,
# data-table guard and packaging checks, without booting QEMU.

set -eu

TOPDIR="$(cd "$(dirname "$0")/.." && pwd)"
TOPDIR_REAL="$(realpath -m -- "$TOPDIR")"
if [ -z "${O:-}" ];then
	echo "fast-check requires O=<out-of-tree build dir>" >&2
	exit 2
fi
BUILD_DIR="$(realpath -m -- "$O")"
case "$BUILD_DIR" in
	"$TOPDIR_REAL"|"$TOPDIR_REAL"/*)
		echo "refusing fast-check output inside source tree: $BUILD_DIR" >&2
		exit 2;;
esac
cd "$TOPDIR"
mkdir -p "$BUILD_DIR"

run_check(){
	local label="$1"
	shift
	if "$@";then
		echo "  ok   $label"
	else
		echo "FAIL $label" >&2
		return 1
	fi
}

run_check "atomic-warning-check" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/atomic-warning-check.py" --self-test
run_check "check-data-tables self-test" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/check-data-tables.py" --self-test
run_check "check-data-tables" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/check-data-tables.py"
run_check "esysmgr-network-ownership" \
	"$TOPDIR/utils/check-esysmgr-network-ownership.sh" "$TOPDIR"
run_check "esysmgr-network-ownership self-test" \
	"$TOPDIR/utils/check-esysmgr-network-ownership.sh" --self-test
run_check "check-vhdmap-units" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/check-vhdmap-units.py" --self-test
run_check "test-aux-app" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/test-aux-app.py"
run_check "test-run-tests-groups" \
	env -u QEMU_CPU O="$BUILD_DIR" RUNNER_TEST_TMPDIR="$BUILD_DIR" \
	python3 -B "$TOPDIR/utils/test-run-tests-groups.py"
run_check "test-ipcbus-method-policy-checker" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/test-ipcbus-method-policy-checker.py"
run_check "test-ipcbus-window-policy" \
	env -u QEMU_CPU O="$BUILD_DIR" \
	python3 -B "$TOPDIR/utils/test-ipcbus-window-policy.py"
run_check "test-ipcbus-session-policy" \
	env -u QEMU_CPU O="$BUILD_DIR" \
	python3 -B "$TOPDIR/utils/test-ipcbus-session-policy.py"
run_check "test-ipcbus-vm-policy" \
	env -u QEMU_CPU O="$BUILD_DIR" \
	python3 -B "$TOPDIR/utils/test-ipcbus-vm-policy.py"
run_check "test-ipcbus-method-policy" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/test-ipcbus-method-policy.py"
run_check "test-confd-desktop-harness" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/test-confd-desktop-harness.py"
run_check "test-account-tables" \
	env -u QEMU_CPU python3 -B "$TOPDIR/utils/test-account-tables.py"

echo "PASS: fast-check"
