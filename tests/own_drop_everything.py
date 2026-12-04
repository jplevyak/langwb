#!/usr/bin/env python3
"""Print an Own program with a silent `drop C(..) { 0 }` for each constructor
with fields that has none, so the drop oracle (OWN_ORACLE=1) tracks every
record value, not only the program's resources.

The checker must then reject the program or the oracle must find nothing:
a program it accepts that traps is a bug in Own (tests/run_tests.sh,
s17_drop_everything_*).
"""
import re
import sys

src = open(sys.argv[1]).read()
drops = []
for m in re.finditer(r'^type\s+\w+\s*=\s*(.+?);', src, re.M):
    for alt in m.group(1).split('|'):
        cm = re.match(r'(\w+)\s*\((.*)\)$', alt.strip())
        if not cm:
            continue  # nullary: no fields to hold anything
        name, fields = cm.group(1), cm.group(2)
        if not re.search(r'^drop\s+' + name + r'\b', src, re.M):
            drops.append(f'drop {name}({fields}) {{ 0 }}')
lines = src.split('\n')
last = max(i for i, l in enumerate(lines) if l.startswith('type '))
lines[last + 1:last + 1] = drops
sys.stdout.write('\n'.join(lines))
