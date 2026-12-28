#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""The order in which disk images are mapped and the boot menu looks for them.

vhdmap --first maps what the menu starts by default, so bootmgrd has to start
after it, and to count as running only once its first scan is out. The other
images are mapped after both. android-data (vhdmap --follow) runs on and maps
the same files once the userdata is there, at any time during all this: neither
may wait for it.
"""

import re
import sys
from pathlib import Path

UNITS = Path(__file__).resolve().parent.parent / 'user/esysmgr/units'
NAMES = ('vhdmap', 'vhdmap-rest', 'bootmgrd', 'android-data')


def values(text, key):
    """What follows key at any depth: its scalar, or the items of its list."""
    lines = [line for line in text.splitlines() if line.strip() and not line.lstrip().startswith('#')]
    found = []
    for at, line in enumerate(lines):
        match = re.fullmatch(r'(\s*)' + re.escape(key) + r':\s*(.*?)\s*', line)
        if not match:
            continue
        if match[2]:
            found.append(match[2])
            continue
        for item in lines[at + 1:]:
            entry = re.fullmatch(r'(\s*)- (.*?)\s*', item)
            if not entry or len(entry[1]) < len(match[1]):
                break
            found.append(entry[2])
    return found


def problems(units):
    commands = {name: ' '.join(values(text, 'command')).split() for name, text in units.items()}
    early = ('vhdmap', 'bootmgrd')
    waits = [name for name in early if name in values(units['android-data'], 'before') or
             'android-data' in values(units[name], 'after') + values(units[name], 'requires')]
    checks = [
        ('--follow' in commands['android-data'], 'android-data has to follow the userdata, with --follow'),
        (not waits, f'{" and ".join(waits)} must not wait for android-data'),
        ('--first' in commands['vhdmap'], 'vhdmap has to map the default image alone, with --first'),
        ('bootmgrd' in values(units['vhdmap'], 'before') or 'vhdmap' in values(units['bootmgrd'], 'after'),
         'bootmgrd has to start after vhdmap, to find the default image at once'),
        (values(units['bootmgrd'], 'startup-pipe') == ['true'],
         'bootmgrd has to count as running only once its first scan is out'),
        ('--first' not in commands['vhdmap-rest'], 'vhdmap-rest has to map the other images, without --first'),
        ({'vhdmap', 'bootmgrd'} <= set(values(units['vhdmap-rest'], 'after')),
         'vhdmap-rest has to start after vhdmap and bootmgrd'),
    ]
    return [message for good, message in checks if not good]


def self_test(units):
    """Each requirement is noticed when it is taken away."""
    changes = [
        ('vhdmap', ' --first', ''),
        ('vhdmap', '  - bootmgrd\n', ''),
        ('bootmgrd', 'startup-pipe: true', 'startup-pipe: false'),
        ('vhdmap-rest', '--boot', '--boot --first'),
        ('vhdmap-rest', '  - vhdmap\n', ''),
        ('vhdmap-rest', '  - bootmgrd\n', ''),
        ('android-data', ' --follow', ''),
        ('android-data', 'after:\n', 'before:\n  - bootmgrd\nafter:\n'),
        ('bootmgrd', 'after:\n', 'after:\n  - android-data\n'),
        ('vhdmap', 'before:\n', 'after:\n  - android-data\nbefore:\n'),
    ]
    bad = []
    for name, old, new in changes:
        changed = dict(units)
        if old not in changed[name]:
            bad.append(f'{name}: {old!r} is not there to be changed')
            continue
        changed[name] = changed[name].replace(old, new)
        if len(problems(changed)) != 1:
            bad.append(f'{name}: without {old!r}: {problems(changed)}')
    return bad


def main():
    units = {name: (UNITS / f'{name}.yaml').read_text(encoding='utf-8') for name in NAMES}
    bad = problems(units)
    if not bad and sys.argv[1:] == ['--self-test']:
        bad = self_test(units)
    for message in bad:
        print(f'vhdmap units: {message}', file=sys.stderr)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
