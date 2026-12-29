#!/usr/bin/env python3
"""Random Own functions that move, assign and read values with a `drop`, in
branches and loops that a failure may leave, against a model
(docs/STEP24_FAILURE.md, M6). The model says whether each is right (a path that
fails ends: what it moved is not moved on the others), and what it prints. One
that is right must be accepted, print that, and free all; one that is not must
be refused.

  tests/own_fail_random.py --langwb ./langwb --seed 1 --programs 60 --jobs 8
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

PRE = '''#lang own
type File = File(k);
drop File(k) { println(100 + k) }
fn eat(x) { drop(x); 0 }
fn look(x) { x.k }
fn ap(f) { f(1); }
fn may(k) { if k < 0 { fail } }
fn mv(k) { if k < 0 { fail } k }
fn mf(k) { if k < 0 { fail } File(k) }
'''


class Fail(Exception):
    pass


class Bad(Exception):
    pass


# A node: its text, run(env) and check(state). An env is a dict of names to
# numbers or files ([number], or None once moved); a state is the set of names
# that may be moved, or None where nothing gets to.
class Gen:
    def __init__(self, rng):
        self.r = rng
        self.uid = 0
        self.files = 0
        self.taken = set()

    def name(self, p):
        self.uid += 1
        return f'{p}{self.uid}'

    def file(self):
        self.files += 1
        return self.files

    # A test, by `k` and the loops' counters: true for some of what runs.
    def cond(self, nums):
        v = self.r.choice(nums)
        op, c = self.r.choice(['==', '==', '<', '>']), self.r.randint(0, 3)
        return f'{v} {op} {c}', lambda e: {'==': e[v] == c, '<': e[v] < c, '>': e[v] > c}[op]

    def block(self, vs, nums, depth, n=None):
        parts = [self.step(vs, nums, depth) for _ in range(n or self.r.randint(1, 3))]

        def run(e):
            for p in parts:
                p[1](e)

        def check(s):
            for p in parts:
                s = p[2](s)
            return s
        return ' '.join(p[0] for p in parts), run, check

    def step(self, vs, nums, depth):
        r = self.r
        kinds = ['eat', 'eat', 'eat', 'set', 'set', 'look', 'fail', 'may', 'setm', 'eatfail', 'eatfail']
        if depth < 4:
            kinds += ['if', 'if', 'if', 'ife', 'while', 'while', 'local', 'local', 'letif', 'match']
        kind = r.choice(kinds)
        v = r.choice(vs)
        # (One a closure takes is not assigned: Own refuses many such programs,
        # FV-26, and leaks the variable's box in others.)
        taken = v in self.taken
        if taken and kind in ('set', 'setm'):
            kind = 'eat'

        def move(e):
            e['out'].append(100 + e[v][0])
            e[v] = None

        def moves(s):
            if s is None:
                return s
            if v in s:
                raise Bad(v)
            return s | {v}

        def put(e, f):
            if e[v] is not None:
                e['out'].append(100 + e[v][0])
            e[v] = [f]

        def sets(s):
            return s if s is None else s - {v}
        if kind == 'eat':
            how, h = r.random() / 2 if taken else 1, self.name('h')
            if how < .12:
                return f'{{ let {h} = |j| {{ eat({v}) }}; {h}(1); }}', move, moves
            if how < .2:
                return f'{{ fn {h}(j) {{ eat({v}) }} {h}(1); }}', move, moves
            if how < .28:
                return f'ap(|j| {{ eat({v}) }});', move, moves
            return f'eat({v});', move, moves
        if kind == 'set':
            f = self.file()
            return f'{v} = File({f});', lambda e: put(e, f), sets
        if kind == 'look':
            def look(e):
                e['n'] += e[v][0]

            def looks(s):
                if s is not None and v in s:
                    raise Bad(v)
                return s
            return f'n = n + look({v});', look, looks
        if kind in ('fail', 'eatfail'):
            c, t = self.cond(nums)
            first = kind == 'eatfail'

            def run(e):
                if t(e):
                    if first:
                        move(e)
                    raise Fail

            def check(s):
                if first:
                    moves(s)
                return s
            return f'if {c} {{ {f"eat({v}); " if first else ""}fail }}', run, check
        if kind in ('may', 'setm'):
            x, c = r.choice(nums), r.randint(0, 2)

            def run(e):
                if e[x] < c:
                    raise Fail
                if kind == 'setm':
                    put(e, e[x] - c)
            if kind == 'may':
                return f'may({x} - {c})?;', run, lambda s: s
            return f'{v} = mf({x} - {c})?;', run, sets
        if kind == 'if':
            c, t = self.cond(nums)
            a = self.block(vs, nums, depth + 1)

            def run(e):
                if t(e):
                    a[1](e)
            return f'if {c} {{ {a[0]} }}', run, lambda s: join(a[2](s), s)
        if kind == 'ife':
            c, t = self.cond(nums)
            a, b = self.block(vs, nums, depth + 1), self.block(vs, nums, depth + 1)
            return (f'if {c} {{ {a[0]} }} else {{ {b[0]} }}', lambda e: (a if t(e) else b)[1](e),
                    lambda s: join(a[2](s), b[2](s)))
        if kind == 'match':
            x = r.choice(nums)
            a, b = self.block(vs, nums, depth + 1), self.block(vs, nums, depth + 1)
            fails = r.random() < .5
            c = r.randint(0, 3)

            def run(e):
                if e[x] == c:
                    a[1](e)
                    if fails:
                        raise Fail
                else:
                    b[1](e)

            def check(s):
                sa, sb = a[2](s), b[2](s)
                return sb if fails else join(sa, sb)
            return f'match {x} {{ {c} => {{ {a[0]} {"fail" if fails else "0"} }}, _ => {{ {b[0]} 0 }} }};', run, check
        if kind == 'letif':
            c, t = self.cond(nums)
            q = self.name('q')
            a, b = self.block(vs, nums, depth + 1), self.block(vs, nums, depth + 1)

            def run(e):
                if t(e):
                    a[1](e)
                    raise Fail
                b[1](e)
                e['n'] += 2

            def check(s):
                a[2](s)
                return b[2](s)
            return f'let {q} = if {c} {{ {a[0]} fail }} else {{ {b[0]} 2 }}; n = n + {q};', run, check
        if kind == 'local':
            w, f = self.name('w'), self.file()
            if r.random() < .3:
                self.taken.add(w)
            a = self.block(vs + [w, w], nums, depth + 1)

            def run(e):
                e[w] = [f]
                try:
                    a[1](e)
                finally:
                    if e[w] is not None:
                        e['out'].append(100 + e[w][0])
                    del e[w]

            def check(s):
                s = a[2](s)
                return s if s is None else s - {w}
            return f'{{ let {w} = File({f}); {a[0]} }}', run, check
        i, m = self.name('i'), r.randint(1, 3)
        # (One the analysis can tell never runs isn't checked.)
        less = r.randint(0, 2) if r.random() < .4 else None
        a = self.block(vs, nums + [i, i], depth + 1)
        asks = r.random() < .3
        c = r.randint(0, 2)

        def run(e):
            e[i] = 0
            while True:
                if asks and 2 - e[i] < c:
                    raise Fail
                if not e[i] < (m if less is None else e['k'] - less):
                    break
                a[1](e)
                e[i] += 1

        def check(s):
            while s is not None:
                end = join(s, a[2](s))
                if end == s:
                    break
                s = end
            return s
        test = f'{i} < {m}' if less is None else f'{i} < k - {less}'
        if asks:
            test = f'mv(2 - {i} - {c})? >= 0 and ' + test
        return f'let {i} = k * 0; while {test} {{ {a[0]} {i} = {i} + 1; }}', run, check

    def program(self):
        r = self.r
        vs = [self.name('v') for _ in range(r.randint(1, 3))]
        fs = [self.file() for _ in vs]
        self.taken = {v for v in vs if r.random() < .3}
        param = r.random() < .4
        # (Most by chance are wrong: three in four are to be right.)
        for _ in range(1 if r.random() < .25 else 40):
            body = self.block(vs, ['k'], 0, r.randint(3, 5))
            try:
                body[2](frozenset())
                right = True
                break
            except Bad:
                right = False
        text, out = PRE, []
        lets = ' '.join(f'let {v} = File({f});' for v, f in list(zip(vs, fs))[1 if param else 0:])
        call = r.random() < .7 or param
        if call:
            text += f'fn g({vs[0] + ", " if param else ""}k) {{ let n = 0; {lets} {body[0]} may(0)?; n }}\n'
        # (`k` from a loop: the analysis would know a constant.)
        if call:
            main = f'try {{ let q = g({f"File({fs[0]}), " if param else ""}z)?; }} then {{ println(q); }} else {{ println(7); }}'
        else:
            main = f'try {{ let k = z; let n = 0; {lets} {body[0]} may(0)?; }} then {{ println(n); }} else {{ println(7); }}'
        for k in range(4):
            if right:
                e = {'k': k, 'n': 0, 'out': [], **{v: [f] for v, f in zip(vs, fs)}}
                try:
                    body[1](e)
                    last = lambda: e['n']
                except Fail:
                    last = lambda: 7
                for v in reversed(vs):
                    if e[v] is not None:
                        e['out'].append(100 + e[v][0])
                out += e['out'] + [last()]
        return text + f'fn main() {{ let z = 0; while z < 4 {{ {main} z = z + 1; }} 0 }}\n', right, [str(x) for x in out + [0]]


def join(a, b):
    return b if a is None else a if b is None else a | b


def one(i, a, d):
    text, right, want = Gen(random.Random(a.seed * 100003 + i)).program()
    src, exe = os.path.join(d, f'p{i}.own'), os.path.join(d, f'p{i}')
    with open(src, 'w') as f:
        f.write(text)

    def run(cmd, **env):
        return subprocess.run(cmd, env={**os.environ, **env}, capture_output=True, text=True, errors='replace', timeout=300)
    try:
        b = run([a.langwb, 'build', src, '-o', exe])
        err = [x for x in (b.stderr + b.stdout).split('\n') if 'error' in x]
        if b.returncode:
            moved = any("was moved" in x for x in err)
            if not right:
                return i, 'right, refused' if moved else 'BAD: refused, but not for its move: ' + (err or ['?'])[0]
            return i, 'BAD: a right one refused: ' + (err or ['?'])[0]
        if not right:
            return i, 'BAD: a wrong one accepted'
        got = run([exe], LANGWB_FREE_SCRIBBLE='1').stdout.split()
        # (A parameter the function only reads is its caller's, dropped later.)
        rest = lambda o: [x for x in o if x != '101']
        if (rest(got), len(got)) != (rest(want), len(want)):
            return i, 'BAD: wrong output'
        left = [x for x in run([exe], LANGWB_ALLOC_STATS='1').stderr.split('\n')
                if x.startswith(('alloc record', 'alloc string', 'alloc partial', 'alloc error')) and not x.endswith('not_freed=0')]
        if left:
            return i, 'BAD: freed twice' if 'alloc error' in ' '.join(left) else 'BAD: leaks'
        if i % a.every == 0 and run([a.langwb, src], OWN_ORACLE='1').stdout.split() != got:
            return i, 'BAD: the oracle'
    except subprocess.TimeoutExpired:
        return i, 'BAD: too slow'
    return i, 'right, accepted'


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--langwb', default='./langwb')
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--programs', type=int, default=60)
    p.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    p.add_argument('--every', type=int, default=1, help='run every Nth under the oracle too')
    p.add_argument('--keep', help='a directory to write the programs to')
    a = p.parse_args()
    with tempfile.TemporaryDirectory() as t:
        d = a.keep or t
        os.makedirs(d, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as pool:
            res = list(pool.map(lambda i: one(i, a, d), range(a.programs)))
    bad = [x for x in res if x[1].startswith('BAD')]
    for i, what in bad:
        print(f'seed {a.seed} program {i}: {what}')
    print(', '.join(f'{k}: {n}' for k, n in sorted(Counter(w.split(':')[0] if w.startswith('BAD') else w for _, w in res).items())))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
