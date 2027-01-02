#!/usr/bin/env python3
"""Random Own programs whose tasks use variables of the code around them (FV-103).

    tests/own_task_random.py --langwb ./langwb --seed 1 --programs 60

Variables hold numbers, strings or closures. Closures and local functions read or assign
them, or call each other; some are kept in records. A scope's tasks, and its own code after
each `spawn`, read, assign and call these. The generator knows who touches what: two that
may run at once, one of them assigning, is a race, and Own must refuse such a program (rule
4 or 9), and no other. One it takes must print the same with threads and without.
"""
import argparse
import os
import random
import subprocess
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
fn ap(f, k) { f(k) }
fn two(f) { f(1); f(2) }
'''


class Gen:
    def __init__(self, r):
        self.r, self.n = r, 0
        self.vars = {}   # name: kind (n, s, f)
        self.clos = {}   # how it is called ('{}' for the argument): (reads, writes)
        self.race = self.inside = False
        self.types = []

    def nm(self, x):
        self.n += 1
        return f'{x}{self.n}'

    def value(self, kind):
        a = self.r.randint(1, 9)
        return str(a) if kind == 'n' else f'"s{a}"' if kind == 's' else f'|j| j * {a} + n'

    def use(self, v):
        return f'println({v}({self.r.randint(1, 9)}));' if self.vars[v] == 'f' else f'println({v});'

    # A statement: (text, reads, writes).
    def stmt(self, writes=True):
        r = self.r
        k = r.choice(['read', 'write', 'call', 'call', 'plain'])
        if k == 'plain':
            return f'println(n + {r.randint(1, 9)});', set(), set()
        # (Nor can one that has a record be kept in another.)
        cs = [x for x in self.clos.items() if not (self.inside and '.f' in x[0])]
        if k == 'call' and cs:
            c, (rd, wr) = r.choice(cs)
            if writes or not wr:
                return f'println({c.format(r.randint(1, 9))});', set(rd), set(wr)
        # (A closure that has a string borrows it, which other rules are about.)
        vs = [v for v in self.vars if not (self.inside and self.vars[v] == 's')]
        if not vs:
            return f'println(n + {r.randint(1, 9)});', set(), set()
        v = r.choice(vs)
        if k == 'write' and writes:
            return f'{v} = {self.value(self.vars[v])};', set(), {v}
        return self.use(v), {v}, set()

    def block(self, n, writes=True):
        ts, rd, wr = [], set(), set()
        for _ in range(n):
            t, a, b = self.stmt(writes)
            ts.append(t)
            rd |= a
            wr |= b
        return ' '.join(ts), rd, wr

    def closure(self):
        r = self.r
        self.inside = True
        t, rd, wr = self.block(r.randint(1, 2), r.random() < .4)
        self.inside = False
        body = f'{{ {t} k }}'
        k = r.choice(['clo', 'clo', 'fn', 'rec', 'ap'])
        c = self.nm('c')
        if k == 'fn':
            self.clos[c + '({})'] = rd, wr
            return f'fn {c}(k) {body}'
        if k == 'rec':
            self.clos[f'({c}.f)({{}})'] = rd, wr
            # (A type of its own: closures in two records of one type aren't told apart.)
            self.types.append(f'type R{c} = R{c}(f, n);\n')
            return f'let {c} = R{c}(|k| {body}, 1);'
        self.clos[f'ap({c}, {{}})' if k == 'ap' else c + '({})'] = rd, wr
        return f'let {c} = |k| {body};'

    # A scope: what it touches, its tasks too.
    def scope(self, d):
        r = self.r
        parts, before = [], []
        allr, allw = set(), set()
        # (Few of what one touches another assigns: else all would race.)
        quiet = r.random() < .6
        for i in range(r.randint(2, 4)):
            spawn = r.random() < .6
            if d > 0 and r.random() < .15:
                t, rd, wr = self.scope(d - 1)
            else:
                t, rd, wr = self.block(r.randint(1, 2), not quiet or r.random() < .3)
            for a, b in before:
                if a & wr or b & (rd | wr):
                    self.race = True
            if spawn:
                before.append((rd, wr))
                parts.append(f'spawn {{ {t} 0 }}')
            else:
                parts.append(t)
            allr |= rd
            allw |= wr
        # (A task is the last thing, or a value is.)
        return f'scope {{ {" ".join(parts)} n; }};' if not parts[-1].startswith('spawn') else f'scope {{ {" ".join(parts)} }};', allr, allw

    def program(self):
        r = self.r
        out = []
        for _ in range(r.randint(1, 3)):
            v = self.nm('v')
            k = r.choice(['n', 'n', 'n', 's', 'f'])
            out.append(f'let {v} = {self.value(k)};')
            self.vars[v] = k
            # (Assigned, so that it is in a box even if nothing else does.)
            if r.random() < .3:
                out.append(f'{v} = {self.value(k)};')
        for _ in range(r.randint(0, 3)):
            out.append(self.closure())
        for _ in range(r.randint(1, 2)):
            out.append(self.stmt()[0])
            out.append(self.scope(1)[0])
        for v in self.vars:
            out.append(self.use(v))
        return HEAD + ''.join(self.types) + 'fn go(n) {\n  ' + '\n  '.join(out) + '\n  0 }\nfn main() { go(1); go(2); 0 }\n'


def run(a, out, i):
    g = Gen(random.Random(a.seed * 100003 + i))
    f = os.path.join(out, f'p{i}')
    with open(f + '.own', 'w') as h:
        h.write(g.program())

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, errors='replace', env={**os.environ, **env}, timeout=120)
    b = sh([a.langwb, 'build', f + '.own', '-o', f + '.bin'])
    errs = [x for x in b.stderr.split('\n') if 'error:' in x]
    if b.returncode:
        if not errs:
            return i, 'not built (not by a rule)'
        if all('(rule 4)' in x or '(rule 9)' in x for x in errs):
            return i, 'refused, a race' if g.race else 'BAD: refused, no race'
        return i, 'BAD: another error' if not g.race else 'refused, with another error'
    if g.race:
        return i, 'BAD: a race accepted'
    env = {'LANGWB_FREE_SCRIBBLE': '1'}
    r = sh([f + '.bin'], **env)
    if r.returncode or 'freed_twice' in r.stderr:
        return i, 'BAD: crashed'
    if sh([a.langwb, 'build', f + '.own', '-o', f + '.thr'], OWN_THREADS='1').returncode:
        return i, 'BAD: not built with threads'
    for _ in range(5):
        t = sh([f + '.thr'], **env)
        if t.returncode or sorted(t.stdout.split()) != sorted(r.stdout.split()):
            return i, 'BAD: another output with threads'
    return i, 'right'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=60)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--keep', help='a directory for the programs')
    a = ap.parse_args()
    n, which = Counter(), {}
    with tempfile.TemporaryDirectory() as tmp:
        out = a.keep or tmp
        os.makedirs(out, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            for i, w in ex.map(lambda i: run(a, out, i), range(a.programs)):
                n[w] += 1
                which.setdefault(w, []).append(i)
    for w, c in sorted(n.items()):
        print(f'{w}: {c}' + (f'  {which[w][:12]}' if w not in ('right', 'refused, a race') else ''))
    raise SystemExit(any(w.startswith('BAD') for w in n))


if __name__ == '__main__':
    main()
