#!/usr/bin/env python3
"""Random Own programs of closures that own nothing, held by others: what leaks?

    tests/own_closure_leaks.py --langwb ./langwb --seed 1 --programs 60

For the plan to count closures (docs/STEP24_FAILURE.md §15). A closure is given a
second name, held by another (`cp`, `tw`, `|k| o(k) + 1`), chosen, passed on,
kept in a record or a list, and replaced, in branches and loops (kind A). With
`--kinds B`, closures also assign a variable (its box); none is in a cycle (C).
Each program is written in Python too, which says what it must print, with freed
memory overwritten (`LANGWB_FREE_SCRIBBLE=1`), and nothing may be freed twice.
Leaks are counted; `--no-leaks`: and are an error. `--once`: closures are also given to
a function that uses up what some other call gives it (FV-83). `--tasks`: tasks make, hold
and call them too (C3), and each program is also built with OWN_THREADS=1 and run five times.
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

HEAD = '''#lang own
type List = Nil | Cons(head, tail);
type Rec = Rec(f, n);
fn mk(n) { |k| k + n }
fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g }
fn mc(n) { let m = n; |k| { m = m + k; m } }
fn cp(f, g) { |k| f(g(k)) }
fn tw(f) { |k| f(f(k)) }
fn id(f) { f }
fn ap(f, k) { f(k) }
fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } }
'''

ONCE = '''type File = File(k);
drop File(k) { 0 }
fn kp(x) { |k| { drop(x); k } }
fn once(f, k) { f(k) }
'''


def box(m, a):
    def f(k):
        m[0] += k + a
        return m[0]
    return f


PY = {'mk': lambda n: lambda k: k + n, 'mt': lambda n, c: (lambda k: k + n) if c > 0 else (lambda k: k - n),
      'mc': lambda n: box([n], 0), 'cp': lambda f, g: lambda k: f(g(k)), 'tw': lambda f: lambda k: f(f(k)), 'box': box}


class Gen:
    def __init__(self, r, boxes, once=False, tasks=False):
        self.r, self.boxes, self.n, self.own, self.py, self.once, self.tasks = r, boxes, 0, [], [], once, tasks

    def nm(self, x):
        self.n += 1
        return f'{x}{self.n}'

    def put(self, depth, own, py):
        self.own.append('  ' * (depth + 1) + own)
        if py:
            self.py.append('  ' * (depth + 1) + py)

    # A closure, in Own and in Python. `env`: names never assigned, which a closure may hold;
    # `var`: those that are, which one may not (it would hold a box).
    def clo(self, env, var, ms, d):
        r = self.r
        a = r.randint(1, 5)
        sub = lambda: self.clo(env, var, ms, d - 1)
        k = r.choice(['lam', 'mk', 'mt', 'name', 'name'] if d <= 0 else
                     ['lam', 'name', 'name', 'cp', 'cp', 'tw', 'tw', 'hold', 'hold', 'held2', 'if', 'id', 'block'])
        if self.boxes and r.random() < .3:
            if ms and r.random() < .6:
                m = r.choice(ms)
                return f'|k| {{ {m} = {m} + k + {a}; {m} }}', f'box({m}, {a})'
            return f'mc({a})', f'mc({a})'
        if k in ('name', 'hold', 'held2'):
            pool = env + var if k == 'name' else env
            if not pool:
                k = 'lam'
            elif k == 'name':
                return (r.choice(pool),) * 2
            else:
                x, y = r.choice(env), r.choice(env)
                if k == 'hold':
                    return f'|k| {x}(k) + {a}', f'(lambda k, {x}={x}: {x}(k) + {a})'
                return f'|k| {x}({y}(k + n))', f'(lambda k, {x}={x}, {y}={y}: {x}({y}(k + n)))' if x != y else f'(lambda k, {x}={x}: {x}({x}(k + n)))'
        if k == 'lam':
            return f'|k| k + n + {a}', f'(lambda k: k + n + {a})'
        if k == 'mk':
            return f'mk(n + {a})', f'mk(n + {a})'
        if k == 'mt':
            return f'mt({a}, c)', f'mt({a}, c)'
        o, p = sub()
        if k == 'cp':
            o2, p2 = sub()
            return f'cp({o}, {o2})', f'cp({p}, {p2})'
        if k == 'tw':
            return f'tw({o})', f'tw({p})'
        if k == 'if':
            o2, p2 = sub()
            return f'if c > 0 {{ {o} }} else {{ {o2} }}', f'({p} if c > 0 else {p2})'
        if k == 'id':
            return f'id({o})', p
        h = self.nm('h')
        return f'{{ let {h} = {o}; {h} }}', p

    def block(self, depth, env, var, ms, count):
        r = self.r
        env, var, ms = list(env), list(var), list(ms)
        for _ in range(count):
            k = r.choice(['let', 'let', 'let', 'var', 'set', 'set', 'grow', 'call', 'call', 'rec', 'list', 'if', 'loop'] + ['num'] * self.boxes)
            o, p = self.clo(env, var, ms, r.randint(0, 2))
            a = r.randint(0, 3)
            if self.tasks and depth < 2 and r.random() < .35:
                self.scope(depth, env, ms)
            elif self.once and r.random() < .3:
                self.put(depth, f'println(once({o}, {a}));', f'out.append(({p})({a}))')
            elif k == 'num':
                m = self.nm('m')
                self.put(depth, f'let {m} = {a};', f'{m} = [{a}]')
                ms.append(m)
            elif k in ('let', 'var'):
                g = self.nm('g')
                self.put(depth, f'let {g} = {o};', f'{g} = {p}')
                (env if k == 'let' else var).append(g)
            elif k == 'set' and var:
                g = r.choice(var)
                self.put(depth, f'{g} = {o};', f'{g} = {p}')
            elif k == 'grow' and var:
                g, h = r.choice(var), self.nm('o')
                self.put(depth, f'let {h} = {g}; {g} = |k| {h}(k) + {a};', f'{h} = {g}; {g} = (lambda k, {h}={h}: {h}(k) + {a})')
                env.append(h)
            elif k == 'rec':
                x = self.nm('r')
                self.put(depth, f'let {x} = Rec({o}, {a}); println(({x}.f)({x}.n));', f'out.append(({p})({a}))')
            elif k == 'list':
                self.put(depth, f'println(hd(Cons({o}, Nil), {a}));', f'out.append(({p})({a}))')
            elif k == 'if' and depth < 2:
                self.put(depth, 'if c > 0 {', 'if c > 0:')
                self.block(depth + 1, env, var, ms, r.randint(1, 2))
                self.put(depth, '  0 } else {', 'else:')
                self.block(depth + 1, env, var, ms, r.randint(1, 2))
                self.put(depth, '  0 };', '')
            elif k == 'loop' and depth < 2:
                i = self.nm('i')
                self.put(depth, f'let {i} = 3; while {i} > 0 {{ {i} = {i} - 1;', f'for {i} in range(3):')
                self.block(depth + 1, env, var, ms, r.randint(1, 3))
                self.put(depth, '};', '')
            elif r.random() < .5 and env + var:
                g = r.choice(env + var)
                self.put(depth, f'println({g}({a}));', f'out.append({g}({a}))')
            else:
                self.put(depth, f'println(ap({o}, {a}));', f'out.append(({p})({a}))')
        self.put(depth, 'println(n);', 'out.append(n)')

    # One task, or two. (The last spawned runs first, without threads. Where closures
    # assign variables, the second is given none from outside: that would be a race.)
    def scope(self, depth, env, ms):
        r = self.r
        at = len(self.py)
        self.put(depth, 'scope { spawn {', 'if True:')
        self.block(depth + 1, env, [], ms, r.randint(1, 3))
        if r.random() < .5:
            first, self.py = self.py[at:], self.py[:at]
            self.put(depth, '} spawn {', 'if True:')
            self.block(depth + 1, [] if self.boxes else env, [], [], r.randint(1, 3))
            self.py += first
        self.put(depth, '} };', '')

    def program(self):
        if self.once:
            self.put(0, 'println(once(kp(File(n)), 7));', 'out.append(7)')
        self.block(0, [], [], [], self.r.randint(3, 7))
        own = HEAD + (ONCE if self.once else '') + 'fn go(n, c) {\n' + '\n'.join(self.own) + '\n  0 }\nfn main() { go(1, 1); go(2, 0); go(3, 1); 0 }\n'
        env = {**PY, 'out': []}
        exec('def go(n, c):\n' + '\n'.join(self.py) + '\ngo(1, 1); go(2, 0); go(3, 1)', env)
        return own, [str(x) for x in env['out']] + ['0']


def run(a, out, i):
    f = os.path.join(out, f'p{i}')
    text, want = Gen(random.Random(a.seed * 100003 + i), 'B' in a.kinds, a.once, a.tasks).program()
    with open(f + '.own', 'w') as h:
        h.write(text)

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, errors='replace', env={**os.environ, **env}, timeout=120)
    b = sh([a.langwb, 'build', f + '.own', '-o', f + '.bin'])
    if b.returncode or 'error:' in b.stderr:
        return i, 'BAD: not compiled', 0
    r = sh([f + '.bin'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
    left = sum(int(x) for x in re.findall(r'^alloc (?:record|string|partial) .*not_freed=(\d+)', r.stderr, re.M))
    if r.returncode:
        return i, 'BAD: crashed', left
    if r.stdout.split() != want:
        return i, 'BAD: wrong output', left
    if 'freed_twice' in r.stderr:
        return i, 'BAD: freed twice', left
    if a.tasks:
        t = sh([a.langwb, 'build', f + '.own', '-o', f + '.thr'], OWN_THREADS='1')
        if t.returncode or 'error:' in t.stderr:
            return i, 'BAD: not compiled with threads', left
        for _ in range(5):
            r = sh([f + '.thr'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
            if r.returncode or 'freed_twice' in r.stderr or sorted(r.stdout.split()) != sorted(want):
                return i, 'BAD: with threads', left
    if left:
        return i, 'BAD: leaks' if a.no_leaks else 'leaks', left
    return i, 'right', left


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=60)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--kinds', default='A', choices=['A', 'AB'], help='AB: closures that assign a variable, too')
    ap.add_argument('--no-leaks', action='store_true', help='a leak is an error')
    ap.add_argument('--once', action='store_true', help='functions that use up a closure, too')
    ap.add_argument('--tasks', action='store_true', help='tasks, too, with threads and without')
    ap.add_argument('--keep', help='a directory for the programs')
    a = ap.parse_args()
    found, lost = defaultdict(list), 0
    with tempfile.TemporaryDirectory() as tmp:
        out = a.keep or tmp
        os.makedirs(out, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            for i, x, left in ex.map(lambda i: run(a, out, i), range(a.programs)):
                found[x].append(i)
                lost += left
    for x, l in sorted(found.items()):
        print(f'{x}: {len(l)}' + ('' if x == 'right' else f'  {l[:12]}'))
    if lost:
        print(f'bytes not freed: {lost}')
    return 1 if any(x.startswith('BAD') for x in found) else 0


if __name__ == '__main__':
    sys.exit(main())
