#!/usr/bin/env python3
"""Random Own programs with `try`s that change what is outside them, against a
model (docs/STEP24_FAILURE.md, M2): after a `try` that fails, every variable,
field and cell is as it was. Each program is built and run with freed memory
overwritten, run under the oracle, and must free every record and string.

  tests/own_undo_random.py --langwb ./langwb --seed 1 --programs 40 --jobs 8
"""
import argparse
import copy
import os
import random
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

PRE = '''#lang own
type List = Nil | Cons(head, tail);
type Acct = Acct(name, n);
type Stack = Stack(items, n);
type Rs = End | R(h, t);
type Bank = Bank(from, to, rs);
type File = File(k);
drop File(k) { print_drop(k) }
fn print_drop(k) { println(k) }
fn sum(l) { match l { Nil => 0, Cons(h, t) => h + 3 * sum(t) } }
fn st(k) { str_concat("s", int_to_str(k)) }
fn may(k) { if k < 0 { fail } }
fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1; }
fn push_max(s, x, m) { push(s, x); if s.n > m { fail } }
fn add(a, k, m) { a.n = a.n + k; if a.n > m { fail } }
fn name(a, k) { a.name = str_concat(a.name, int_to_str(k)); }
fn move(b, k) { b.from.n = b.from.n - k; b.to.n = b.to.n + k; if b.from.n < 0 { fail } }
fn grow(b, k) { b.rs = R(Acct(st(k), k), b.rs); }
fn inc(l, k) { match &mut l { End => 0, R(h, t) => { h.n = h.n + k; inc(t, k); 0 } } }
fn rsum(l) { match &l { End => 0, R(h, t) => h.n + 3 * rsum(t) } }
fn bump(c, k) { set(c, get(c) + k); }
fn show(a, k, b, c, d) { println(a.name); println(a.n); println(sum(&k.items)); println(k.n); println(b.from.n); println(b.to.n); println(b.from.name); println(rsum(&b.rs)); println(get(c)); println(get(d)); }
'''


class Fail(Exception):
    pass


def fresh():
    return dict(x=1, s='q', l=[], a=['a', 1], k=[[], 0], b=[5, 5, 'f', [2, 3]], c=1, d='d')


class Gen:
    def __init__(self, rng):
        self.r = rng
        self.funs = []
        self.uid = 0

    def name(self, p):
        self.uid += 1
        return f'{p}{self.uid}'

    # One step: its text and what it does to a state `w` (raising Fail).
    # `loc`: whether the plain variables x, s, l are there.
    def step(self, depth, asks, loc):
        r = self.r
        k = r.randint(1, 9)
        kinds = ['an', 'nm', 'push', 'cell', 'cells', 'mut', 'bump', 'file', 'newf', 'grow', 'inc', 'head', 'end']
        if loc:
            kinds += ['x', 's', 'l', 'l0', 'x', 's', 'l']
        if asks:
            kinds += ['may', 'pushm', 'add', 'move', 'may']
        if depth < 3:
            kinds += ['if', 'try', 'try', 'loop']
        if depth < 3 and not loc:
            kinds += []
        if depth < 2 and self.funs:
            kinds += ['call', 'call']
        kind = r.choice(kinds)
        m = r.randint(2, 14)

        def setk(key, f):
            def do(w):
                w[key] = f(w[key])
            return do
        if kind == 'x':
            return f'x = x + {k};', setk('x', lambda v: v + k)
        if kind == 's':
            if r.random() < .5:
                return f's = st({k});', setk('s', lambda v: f's{k}')
            return f's = str_concat(s, "{k}");', setk('s', lambda v: v + str(k))
        if kind == 'l':
            return f'l = Cons({k}, l);', setk('l', lambda v: [k] + v)
        if kind == 'l0':
            return 'l = Nil;', setk('l', lambda v: [])
        if kind == 'an':
            return f'a.n = a.n + {k};', setk('a', lambda v: [v[0], v[1] + k])
        if kind == 'nm':
            if r.random() < .5:
                return f'name(a, {k});', setk('a', lambda v: [v[0] + str(k), v[1]])
            return f'a.name = st({k});', setk('a', lambda v: [f's{k}', v[1]])
        if kind == 'push':
            return f'push(k, {k});', setk('k', lambda v: [[k] + v[0], v[1] + 1])
        if kind == 'cell':
            return f'set(c, {k});', setk('c', lambda v: k)
        if kind == 'bump':
            return f'bump(c, {k});', setk('c', lambda v: v + k)
        if kind == 'cells':
            return f'set(d, st({k}));', setk('d', lambda v: f's{k}')
        if kind == 'mut':
            q = self.name('q')
            if r.random() < .5:
                return f'{{ let {q} = &mut a; {q}.n = {q}.n + {k}; }}', setk('a', lambda v: [v[0], v[1] + k])
            return f'{{ let {q} = &mut b.to; {q}.n = {k}; }}', setk('b', lambda v: [v[0], k, v[2], v[3]])
        if kind == 'newf':
            return f'b.from = Acct(st({k}), {k});', setk('b', lambda v: [k, v[1], f's{k}', v[3]])
        if kind == 'grow':
            return f'grow(b, {k});', setk('b', lambda v: v[:3] + [[k] + v[3]])
        if kind == 'inc':
            return f'inc(&mut b.rs, {k});', setk('b', lambda v: v[:3] + [[n + k for n in v[3]]])
        if kind == 'head':
            q = self.name('h')
            return (f'match &mut b.rs {{ End => 0, R({q}, t) => {{ {q}.n = {k}; 0 }} }};',
                    setk('b', lambda v: v[:3] + [[k] + v[3][1:] if v[3] else []]))
        if kind == 'end':
            return 'b.rs = End;', setk('b', lambda v: v[:3] + [[]])
        if kind == 'file':
            q = self.name('f')
            return f'{{ let {q} = File({k + 100}); a.n = a.n + 1; }}', self.seq([setk('a', lambda v: [v[0], v[1] + 1]), lambda w: w['out'].append(str(k + 100))])
        if kind == 'may':
            v = k - 3
            if loc and r.random() < .5:
                def do(w):
                    if m + 8 - w['x'] < 0:
                        raise Fail
                return f'may({m + 8} - x)?;', do

            def do(w):
                if v < 0:
                    raise Fail
            return (f'may({v})?;' if v >= 0 else f'may(0 - {-v})?;'), do
        if kind == 'pushm':
            def do(w):
                w['k'] = [[k] + w['k'][0], w['k'][1] + 1]
                if w['k'][1] > m:
                    raise Fail
            return f'push_max(k, {k}, {m})?;', do
        if kind == 'add':
            def do(w):
                w['a'] = [w['a'][0], w['a'][1] + k]
                if w['a'][1] > m * 3:
                    raise Fail
            return f'add(a, {k}, {m * 3})?;', do
        if kind == 'move':
            def do(w):
                w['b'] = [w['b'][0] - k // 2, w['b'][1] + k // 2] + w['b'][2:]
                if w['b'][0] < 0:
                    raise Fail
            return f'move(b, {k // 2})?;', do
        if kind == 'if':
            t1, d1 = self.body(depth + 1, asks, loc)
            t2, d2 = self.body(depth + 1, asks, loc)

            def do(w):
                (d1 if w['a'][1] > m else d2)(w)
            return f'if a.n > {m} {{ {t1} }} else {{ {t2} }}', do
        if kind == 'loop':
            t, d = self.body(depth + 1, False, loc)
            i = self.name('i')

            def do(w):
                d(w)
                d(w)
            return f'let {i} = 0; while {i} < 2 {{ {t} {i} = {i} + 1; }}', do
        if kind == 'try':
            return self.attempt(depth, asks, loc)
        name, body, may = r.choice(self.funs)
        if may and not asks:
            def do(w):
                keep = w['out']
                old = copy.deepcopy(w)
                try:
                    body(w)
                except Fail:
                    w.clear()
                    w.update(old)
                    w['out'] = keep
            return f'try {{ {name}(a, k, b, c, d)?; }}', do
        return f'{name}(a, k, b, c, d){"?" if may else ""};', body

    @staticmethod
    def seq(ds):
        def do(w):
            for d in ds:
                d(w)
        return do

    def attempt(self, depth, asks, loc):
        t, d = self.body(depth + 1, True, loc)
        t1, d1 = self.body(depth + 1, asks, loc)
        t2, d2 = self.body(depth + 1, asks, loc)
        t += ' may(1)?;'

        def do(w):
            keep = w['out']  # (What a drop printed stays printed.)
            old = {n: copy.deepcopy(v) for n, v in w.items() if n != 'out'}
            try:
                d(w)
            except Fail:
                w.update(old)
                w['out'] = keep
                d2(w)
                return
            d1(w)
        return f'try {{ {t} }} then {{ {t1} }} else {{ {t2} }}', do

    def body(self, depth, asks, loc):
        parts = [self.step(depth, asks, loc) for _ in range(self.r.randint(1, 3 if depth < 3 else 2))]
        return ' '.join(p[0] for p in parts), self.seq([p[1] for p in parts])

    def program(self):
        text = PRE
        for _ in range(self.r.randint(1, 2)):
            may = self.r.random() < .5
            t, d = self.body(1, may, False)
            name = self.name('g')
            text += f'fn {name}(a, k, b, c, d) {{ {t} {"may(1)?;" if may else ""} }}\n'
            self.funs.append((name, d, may))
        dump = 'show(a, k, b, c, d); println(x); println(s); println(sum(&l));'
        main = ('let x = 1; let s = "q"; let l = Nil; let a = Acct("a", 1); let k = Stack(Nil, 0); '
                'let b = Bank(Acct("f", 5), Acct("t", 5), R(Acct("r", 2), R(Acct("r", 3), End))); let c = shared(1); let d = shared("d"); inc(&mut b.rs, 0);\n')
        w = fresh()
        w['out'] = []
        for _ in range(self.r.randint(2, 4)):
            t, d = self.attempt(1, False, True)
            main += f'  {t}\n  {dump}\n'
            d(w)
            show(w)
        return text + f'fn main() {{ {main} 0 }}\n', w['out'] + ['0']


def total(l):
    return 0 if not l else l[0] + 3 * total(l[1:])


def show(w):
    w['out'] += [w['a'][0], str(w['a'][1]), str(total(w['k'][0])), str(w['k'][1]), str(w['b'][0]), str(w['b'][1]),
                 w['b'][2], str(total(w['b'][3])),
                 str(w['c']), w['d'], str(w['x']), w['s'], str(total(w['l']))]


def one(i, a, d):
    text, want = Gen(random.Random(a.seed * 100003 + i)).program()
    src, exe = os.path.join(d, f'p{i}.own'), os.path.join(d, f'p{i}')
    with open(src, 'w') as f:
        f.write(text)

    def run(cmd, **env):
        return subprocess.run(cmd, env={**os.environ, **env}, capture_output=True, text=True, errors='replace', timeout=120)
    try:
        b = run([a.langwb, 'build', src, '-o', exe])
        if b.returncode:
            return i, 'BAD: not compiled'
        if run([exe], LANGWB_FREE_SCRIBBLE='1').stdout.split() != want:
            return i, 'BAD: wrong output'
        left = [x for x in run([exe], LANGWB_ALLOC_STATS='1').stderr.split('\n')
                if x.startswith(('alloc record', 'alloc string', 'alloc partial', 'alloc error')) and not x.endswith('not_freed=0')]
        if left:
            return i, 'BAD: freed twice' if 'alloc error' in ' '.join(left) else 'BAD: leaks'
        if run([a.langwb, src], OWN_ORACLE='1').stdout.split() != want:
            return i, 'BAD: the oracle'
    except subprocess.TimeoutExpired:
        return i, 'BAD: too slow'
    return i, 'right'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--langwb', default='./langwb')
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--programs', type=int, default=40)
    p.add_argument('--jobs', type=int, default=8)
    p.add_argument('--keep', help='a directory to leave the programs in')
    a = p.parse_args()
    a.langwb = os.path.abspath(a.langwb)
    with tempfile.TemporaryDirectory() as t:
        d = a.keep or t
        os.makedirs(d, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            got = list(ex.map(lambda i: one(i, a, d), range(a.programs)))
    kinds = {}
    for i, x in got:
        kinds.setdefault(x, []).append(i)
    for x, l in sorted(kinds.items()):
        print(f'{x}: {len(l)}' + ('' if x == 'right' else f'  {l[:12]}'))
    return 1 if any(x.startswith('BAD') for x in kinds) else 0


if __name__ == '__main__':
    sys.exit(main())
