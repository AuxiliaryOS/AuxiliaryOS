#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Go through the boot menu the desktop session starts: its countdown, and its Boot button."""

import argparse
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import shutil
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
spec = spec_from_file_location("settings", Path(__file__).with_name("test-settings-desktop.py"))
settings = module_from_spec(spec)
spec.loader.exec_module(settings)

WIDTH, HEIGHT = 1024, 768
MARKER = "/tmp/.bootmenu-shown"
# At the end of the footer, inside the button from 96 to 240 dots an inch.
BOOT_BUTTON = (940, 740)
# Past the countdown of ten seconds.
UNTOUCHED = 13


class Guest(settings.Guest):
    def yes(self, condition):
        return "ANSWER=yes" in self.command(f"if {condition}; then echo ANSWER=\"\"yes; fi")

    def shown(self):
        return self.yes("busctl --json get /desktop/session DesktopShown 2>/dev/null | "
                        "grep -q '\"value\":1'")

    def menu_up(self):
        # The manager keeps the screen for a boot menu only while its window shows.
        return self.yes("pidof bootmenu >/dev/null && busctl --json get /desktop/wm/0 Scene "
                        "2>/dev/null | grep -q '\"locked\":true'")

    def wait_for(self, what, condition):
        for _ in settings.Wait(what).poll(self.wait_diagnostics):
            if condition():
                return
            time.sleep(0.2)

    def start_again(self):
        """The session as at boot: nothing of the last menu or shell is left."""
        self.command(f"rm -f {MARKER}; esysctl stop desktop-session")
        self.wait_for("the old session to go", lambda: not self.yes(
            "pidof desktop-session bootmenu desktop-shell >/dev/null"))
        self.command("esysctl start desktop-session")
        self.wait_for("the boot menu on the screen", self.menu_up)
        assert not self.yes("pidof desktop-shell >/dev/null"), \
            "no shell starts while the boot menu waits for an answer"

    def click(self, x, y):
        self.control("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // (WIDTH - 1)}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // (HEIGHT - 1)}},
            {"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.1)
        self.control("input-send-event", {"events": [
            {"type": "btn", "data": {"down": False, "button": "left"}}]})

    def wait_desktop(self, reason):
        self.wait_for(f"the desktop after {reason}", self.shown)
        self.wait_for(f"the boot menu to go after {reason}",
                      lambda: not self.yes("pidof bootmenu >/dev/null"))


def run(build, output):
    guest = Guest(build, output, WIDTH, HEIGHT)
    try:
        guest.wait_desktop("the first boot's countdown")
        assert guest.yes(f"test -e {MARKER}"), "the first boot showed its menu"
        print("ok   the first boot shows the menu, and its countdown opens the desktop", flush=True)

        guest.start_again()
        guest.screenshot("menu")
        guest.wait_desktop("the countdown")
        print("ok   the menu is on the screen, and its countdown opens the desktop", flush=True)

        guest.start_again()
        guest.click(WIDTH // 2, HEIGHT * 2 // 3)
        time.sleep(UNTOUCHED)
        assert guest.menu_up() and not guest.shown(), "a touch stops the countdown"
        guest.click(*BOOT_BUTTON)
        guest.wait_desktop("a click on Boot")
        print("ok   a touch stops the countdown, and Boot opens the desktop", flush=True)
    finally:
        guest.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    run(args.build.resolve(), output)
    print("bootmenu desktop: all checks passed", flush=True)


if __name__ == "__main__":
    main()
