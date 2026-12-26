#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Measure system call, page fault and fork plus exec cost on one guest CPU."""

import argparse
import importlib.util
import os
from pathlib import Path
import re
import sys

spec = importlib.util.spec_from_file_location("recovery", Path(__file__).with_name("f2fs-recovery.py"))
recovery = importlib.util.module_from_spec(spec)
spec.loader.exec_module(recovery)


def best(output, name):
    return min(float(value) for value in re.findall(rf"{name}=([0-9.]+)", output))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("work", type=Path)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=False)
    binary = args.work / "init"
    recovery.run([os.environ.get("CC", "aarch64-linux-gnu-gcc"), "-static", "-O2", "-Wall", "-Werror",
                  str(Path(__file__).with_name("fault-cost-init.c")), "-o", str(binary)])
    initramfs = args.work / "initramfs.cpio"
    initramfs.write_bytes(recovery.cpio_newc([("init", 0o100755, binary.read_bytes())]))
    accel = os.environ.get("QEMU_ACCEL", "kvm")
    outputs = []
    for cpus in (1, 8):
        log = args.work / f"guest-smp{cpus}.log"
        output = recovery.run([
            os.environ.get("QEMU", "qemu-system-aarch64"),
            "-machine", "virt,virtualization=off", "-accel", accel,
            "-cpu", "host" if accel == "kvm" else "cortex-a72",
            "-m", "1024", "-smp", str(cpus), "-nographic", "-monitor", "none",
            "-no-reboot", "-nic", "none", "-kernel", str(args.build.resolve() / "kernel.kern"),
            "-initrd", str(initramfs),
            "-append", "console=ttyAMA0 loglevel=3 rdinit=/init panic=-1 usb_gadget_functions=adb",
        ], log, timeout=1800)
        if "FAULT-COST-DONE" not in output or "FAULT-COST-FAIL" in output:
            raise RuntimeError(f"guest failed, see {log}")
        outputs.append(output)
    single, shared = outputs
    print("fault-cost (best round): " + " ".join(
        f"{name}={best(single, name):g}" for name in ("syscall_ns", "anon_ns", "file_ns", "fork_exec_us"))
        + f" smp8_contended_ns={best(shared, 'contended_ns'):g}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as error:
        print(f"fault-cost: {error}", file=sys.stderr)
        raise SystemExit(1)
