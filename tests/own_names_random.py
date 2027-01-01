#!/usr/bin/env python3
"""Random Own programs whose variables are named as fields are (FV-86).

    tests/own_names_random.py --langwb ./langwb --seed 1 --programs 40

A closure reads, assigns, lends and uses up what it captures, and is called,
given another name, passed on, or not called. Each program is built twice, with
the fields named as its variables are (`z.v` beside `v`) and with names of their
own, which can change nothing: both must be refused, or both print the same and
free the same, with nothing freed twice.
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import own_model  # noqa: E402

# `#0`, `#1`, `#2` are the fields' names.
HEAD = '''#lang own
type File = File(#2);
drop File(#2) { println(200 + #2) }
type Box = Box(#0, #1);
fn see(f) { f.#2 }
fn ap(f) { f(); 0 }
'''


def program(r):
    # `a`: a Box of a number and a File; `b`: a File; `c`: a number.
    a, b, c = r.sample(['v', 'w', 'k'], 3)
    body, gone = [], set()
    for _ in range(r.randint(1, 4)):
        s = r.choice([f'println({a}.#0);', f'println({a}.#0);', f'println({a}.#1.#2);', f'{a}.#0 = {a}.#0 + 1;', f'println({b}.#2);',
                      f'println(see(&{b}));', f'{c} = {c} + {a}.#0;', f'println({c});', f'{a}.#1 = File(i + 40);', f'{b} = File(i + 60);'])
        body.append(s)
    for x in (a, b):
        if r.random() < .4:
            body.append(f'drop({x});')
            gone.add(x)
    if r.random() < .2:
        r.shuffle(body)
    use = r.choice(['g();', 'g();', 'let h = g; h();', 'let h = g; if i > 0 { h(); 0 } else { 0 };', 'if i > 0 { g(); 0 } else { 0 };', 'ap(g);', 'ap(&g);', '', 'let h = g;'])
    after = [s for x, s in ((a, f'println({a}.#0);'), (b, f'println({b}.#2);'), ('', f'println({c});')) if x not in gone and r.random() < .5]
    lets = [f'let {a} = Box(48 + i, File(i + 20));', f'let {b} = File(i);', f'let {c} = i;']
    r.shuffle(lets)
    return HEAD + f'fn go(i) {{ {" ".join(lets)} let g = || {{ {" ".join(body)} 0 }}; {use} {" ".join(after)} 0 }}\nfn main() {{ go(0); go(1); 0 }}\n'


def run(a, out, i):
    r = random.Random(a.seed * 100003 + i)
    text, names = program(r), r.sample(['v', 'w', 'k'], 3)
    got = []
    for kind, to in (('same', names), ('own', ['fa', 'fb', 'fc'])):
        f = os.path.join(out, f'p{i}.{kind}')
        src = re.sub(r'#(\d)', lambda m: to[int(m[1])], text)
        with open(f + '.own', 'w') as h:
            h.write(src)
        b = subprocess.run([a.langwb, 'build', f + '.own', '-o', f + '.bin'], capture_output=True, text=True, errors='replace', timeout=120)
        if b.returncode or 'error:' in b.stderr:
            got.append('refused')
            continue
        p = subprocess.run([f + '.bin'], capture_output=True, text=True, errors='replace', timeout=60,
                           env={**os.environ, 'LANGWB_FREE_SCRIBBLE': '1', 'LANGWB_ALLOC_STATS': '1'})
        if p.returncode:
            return i, f'BAD: crashed ({kind})'
        wrong = own_model.check(src, p.stdout)
        if wrong:
            return i, f'BAD: {wrong} ({kind})'
        if 'freed_twice' in p.stderr:
            return i, f'BAD: freed twice ({kind})'
        got.append((p.stdout, re.findall(r'^alloc bytes.* not_freed=(\d+)', p.stderr, re.M)))
    if got[0] != got[1]:
        return i, 'BAD: refused by its names' if got[0] == 'refused' else 'BAD: accepted by its names' if got[1] == 'refused' else 'BAD: the names change it'
    return i, 'refused' if got[0] == 'refused' else 'right'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=40)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--keep', help='a directory for the programs')
    a = ap.parse_args()
    found = defaultdict(list)
    with tempfile.TemporaryDirectory() as tmp:
        out = a.keep or tmp
        os.makedirs(out, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            for i, x in ex.map(lambda i: run(a, out, i), range(a.programs)):
                found[x].append(i)
    for x, l in sorted(found.items()):
        print(f'{x}: {len(l)}' + (f'  {l[:12]}' if x.startswith('BAD') else ''))
    raise SystemExit(any(x.startswith('BAD') for x in found))


if __name__ == '__main__':
    main()
