#!/usr/bin/env python3
"""Random Own programs with `try`s that change what is outside them, against a
model (docs/STEP24_FAILURE.md, M2 and M6): after a `try` that fails, every variable,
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
fn mv(k) { if k < 0 { fail } k }
fn sv(k) { if k < 0 { fail } st(k) }
fn fv(k, n) { if k < 0 { fail } File(n) }
fn addv(a, k, m) { a.n = a.n + k; if a.n > m { fail } a.n }
fn eat(f, k) { drop(f); k }
fn eat2(f, g, k) { drop(f); drop(g); k }
fn push(s, x) { s.items = Cons(x, s.items); s.n = s.n + 1; }
fn push_max(s, x, m) { push(s, x); if s.n > m { fail } }
fn add(a, k, m) { a.n = a.n + k; if a.n > m { fail } }
fn name(a, k) { a.name = str_concat(a.name, int_to_str(k)); }
fn move(b, k) { b.from.n = b.from.n - k; b.to.n = b.to.n + k; if b.from.n < 0 { fail } }
fn grow(b, k) { b.rs = R(Acct(st(k), k), b.rs); }
fn inc(l, k) { match &mut l { End => 0, R(h, t) => { h.n = h.n + k; inc(t, k); 0 } } }
fn rsum(l) { match &l { End => 0, R(h, t) => h.n + 3 * rsum(t) } }
fn ap(f, k) { f(k); }
fn apf(f, k) { f(k)?; }
fn bump(c, k) { set(c, get(c) + k); }
fn show(a, k, b, c, d) { println(a.name); println(a.n); println(sum(&k.items)); println(k.n); println(b.from.n); println(b.to.n); println(b.from.name); println(rsum(&b.rs)); println(get(c)); println(get(d)); }
'''


class Fail(Exception):
    pass


def fresh():
    return dict(x=1, s='q', l=[], a=['a', 1], k=[[], 0], b=[5, 5, 'f', [2, 3]], c=1, d='d', e=['e', 1], z=1)


class Gen:
    def __init__(self, rng):
        self.r = rng
        self.funs = []
        self.uid = 0
        self.clo = None  # a closure made before the `try`: name, what it does, may it fail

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
            kinds += ['may', 'pushm', 'add', 'move', 'may', 'inner', 'inner', 'inner']
        if depth < 3:
            kinds += ['if', 'try', 'try', 'loop']
        if depth < 3 and not loc:
            kinds += []
        if depth < 2 and self.funs:
            kinds += ['call', 'call']
        if self.clo and loc and (asks or not self.clo[2]):
            kinds += ['clo'] * 6
        if loc and not self.clo:
            kinds += ['clonow']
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
        if kind == 'clo':
            g, f, may = self.clo
            q = '?' if may else ''
            return r.choice([f'{g}({k}){q};', f'ap{"f" if may else ""}({g}, {k}){q};']), lambda w: f(w, k)
        if kind == 'clonow':
            text, f, _ = self.closure(False)
            g = self.name('g')
            return f'{{ let {g} = {text}; {g}({k}); }}', lambda w: f(w, k)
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
        if kind == 'inner':
            return self.inner(depth, asks, loc)
        if kind == 'if':
            t1, d1 = self.body(depth + 1, asks, loc)
            t2, d2 = self.body(depth + 1, asks, loc)

            def do(w):
                (d1 if w['a'][1] > m else d2)(w)
            return f'if a.n > {m} {{ {t1} }} else {{ {t2} }}', do
        if kind == 'loop':
            # (A failure in it, or in its test, leaves it: M6.)
            asked = asks and r.random() < .8
            t, d = self.body(depth + 1, asked, loc)
            i = self.name('i')
            test = r.choice([f'{i} < 2', f'{i} < mv(2)?', f'mv({k - 2 if k > 1 else "0 - 1"} - {i})? >= 0 and {i} < 2']) if asked else f'{i} < 2'

            def do(w):
                for turn in range(3):
                    if '>= 0' in test and (k - 2 if k > 1 else -1) - turn < 0:
                        raise Fail
                    if turn < 2:
                        d(w)
            return f'let {i} = 0; while {test} {{ {t} {i} = {i} + 1; }}', do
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

    # A `?` inside an expression (M5): parts run in order, and one that fails
    # drops what those before it made.
    def inner(self, depth, asks, loc):
        r = self.r
        k, m = r.randint(1, 9), r.randint(10, 45)
        vs = [r.randint(-1, 9) if r.random() < .5 else r.randint(0, 9) for _ in range(2)]
        a1, a2 = [str(v) if v >= 0 else '0 - 1' for v in vs]

        def ok(v):
            if v < 0:
                raise Fail
            return v

        def addv(w):
            w['a'] = [w['a'][0], w['a'][1] + k]
            if w['a'][1] > m:
                raise Fail
            return w['a'][1]

        def eat(w, *fs):
            w['out'] += [str(f) for f in fs]
        kinds = ['field', 'name', 'eat', 'eat2', 'rs', 'cell', 'nest']
        if loc:
            kinds += ['x', 'l', 'x', 'l', 's']
        if depth < 3:
            kinds += ['iff', 'and', 'or', 'match']
        kind = r.choice(kinds)
        if kind == 'x':
            def do(w):
                w['x'] = w['x'] + ok(vs[0]) * 2 + addv(w)
            return f'x = x + mv({a1})? * 2 + addv(a, {k}, {m})?;', do
        if kind == 'l':
            def do(w):
                w['l'] = [ok(vs[0]), addv(w)] + w['l']
            return f'l = Cons(mv({a1})?, Cons(addv(a, {k}, {m})?, l));', do
        if kind == 's':
            def do(w):
                w['s'] = w['s'] + f's{ok(vs[0])}' + f's{ok(vs[1])}'
            return f's = str_concat(s, str_concat(sv({a1})?, sv({a2})?));', do
        if kind == 'field':
            def do(w):
                n = w['b'][0] + addv(w) + ok(vs[1])
                w['k'] = [w['k'][0], n]
            return f'k.n = b.from.n + addv(a, {k}, {m})? + mv({a2})?;', do
        if kind == 'name':
            def do(w):
                w['a'] = [w['a'][0] + f's{ok(vs[0])}', w['a'][1]]
            return f'a.name = str_concat(a.name, sv({a1})?);', do
        if kind == 'eat':
            def do(w):
                try:
                    ok(vs[0])
                finally:
                    eat(w, k + 100)
                w['a'] = [w['a'][0], vs[0]]
            return f'a.n = eat(File({k + 100}), mv({a1})?);', do
        if kind == 'eat2':
            def do(w):
                if vs[0] < 0:
                    eat(w, k + 100)
                    raise Fail
                if vs[1] < 0:
                    eat(w, k + 200, k + 100)
                    raise Fail
                eat(w, k + 100, k + 200)
                w['a'] = [w['a'][0], vs[1]]
            return f'a.n = eat2(File({k + 100}), fv({a1}, {k + 200})?, mv({a2})?);', do
        if kind == 'rs':
            def do(w):
                w['b'] = w['b'][:3] + [[ok(vs[0]), ok(vs[1])]]
            return f'b.rs = R(Acct(st({k}), mv({a1})?), R(Acct(sv({a2})?, {vs[1] if vs[1] >= 0 else 0}), End));', do
        if kind == 'cell':
            def do(w):
                w['c'] = w['c'] + ok(vs[0])
            return f'set(c, get(c) + mv({a1})?);', do
        if kind == 'nest':
            def do(w):
                w['a'] = [w['a'][0], ok(ok(vs[0]) - vs[1])]
            return f'a.n = mv(mv({a1})? - {vs[1]})?;' if vs[1] >= 0 else f'a.n = mv(mv({a1})? + 1)?;', do
        t1, d1 = self.body(depth + 1, asks, loc)
        t2, d2 = self.body(depth + 1, asks, loc)
        if kind == 'iff':
            def do(w):
                (d1 if ok(vs[0]) > 4 else d2)(w)
            return f'if mv({a1})? > 4 {{ {t1} }} else {{ {t2} }}', do
        if kind == 'and':
            def do(w):
                (d1 if ok(vs[0]) > 4 and ok(vs[1]) > 2 else d2)(w)
            return f'if mv({a1})? > 4 and mv({a2})? > 2 {{ {t1} }} else {{ {t2} }}', do
        if kind == 'or':
            def do(w):
                (d1 if ok(vs[0]) > 4 or ok(vs[1]) > 2 else d2)(w)
            return f'if mv({a1})? > 4 or mv({a2})? > 2 {{ {t1} }} else {{ {t2} }}', do

        def do(w):
            (d1 if ok(vs[0]) == 3 else d2)(w)
        return f'match mv({a1})? {{ 3 => {{ {t1} 0 }}, _ => {{ {t2} 0 }} }}', do

    @staticmethod
    def seq(ds):
        def do(w):
            for d in ds:
                d(w)
        return do

    # A closure that changes `e`, which only closures use (rule 4), or `z`.
    def closure(self, may):
        r = self.r
        text, ds = '', []
        for _ in range(r.randint(1, 2)):
            kind = r.choice(['n', 'n', 'name', 'new', 'z'] if r.random() < .6 else ['n', 'n', 'name'])
            if kind == 'n':
                text += 'e.n = e.n + j; '
                ds.append(lambda w, j: w.update(e=[w['e'][0], w['e'][1] + j]))
            elif kind == 'name':
                text += 'e.name = st(j); '
                ds.append(lambda w, j: w.update(e=[f's{j}', w['e'][1]]))
            elif kind == 'new':
                text += 'e = Acct(st(j), j); '
                ds.append(lambda w, j: w.update(e=[f's{j}', j]))
            else:
                text += 'z = z + j; '
                ds.append(lambda w, j: w.update(z=w['z'] + j))
            if may and r.random() < .6:
                m = r.randint(1, 5)
                text += f'may(j - {m})?; '

                def fail(w, j, m=m):
                    if j < m:
                        raise Fail
                ds.append(fail)
        if may and 'may(' not in text:
            text += 'may(1)?; '

        def do(w, j):
            for d in ds:
                d(w, j)
        return f'|j| {{ {text}0 }}', do, may

    def attempt(self, depth, asks, loc):
        if loc and not self.clo and self.r.random() < .4:
            text, f, may = self.closure(self.r.random() < .5)
            self.clo = (self.name('g'), f, may)
            # (Called once for sure: one nothing calls has no analysis.)
            use = f'try {{ {self.clo[0]}(9)?; }}' if may else f'{self.clo[0]}(9);'
            t, d = self.attempt(depth, asks, loc)
            t = f'{{ let {self.clo[0]} = {text}; {use} {t} }}'
            self.clo = None
            return t, self.seq([lambda w: f(w, 9), d])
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
        dump = 'show(a, k, b, c, d); println(x); println(s); println(sum(&l)); println(e.name); println(e.n); println(z);'
        main = ('let x = 1; let s = "q"; let l = Nil; let a = Acct("a", 1); let k = Stack(Nil, 0); '
                'let b = Bank(Acct("f", 5), Acct("t", 5), R(Acct("r", 2), R(Acct("r", 3), End))); let c = shared(1); let d = shared("d"); let e = Acct("e", 1); let z = 1; inc(&mut b.rs, 0);\n')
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
                 str(w['c']), w['d'], str(w['x']), w['s'], str(total(w['l'])), w['e'][0], str(w['e'][1]), str(w['z'])]


def one(i, a, d):
    text, want = Gen(random.Random(a.seed * 100003 + i)).program()
    src, exe = os.path.join(d, f'p{i}.own'), os.path.join(d, f'p{i}')
    with open(src, 'w') as f:
        f.write(text)

    def run(cmd, **env):
        return subprocess.run(cmd, env={**os.environ, **env}, capture_output=True, text=True, errors='replace', timeout=400)
    try:
        b = run([a.langwb, 'build', src, '-o', exe])
        if b.returncode:
            return i, 'BAD: not compiled'
        if run([exe], LANGWB_FREE_SCRIBBLE='1').stdout.split() != want:
            return i, 'BAD: wrong output'
        kinds = ('alloc record', 'alloc string', 'alloc partial', 'alloc error')
        left = [x for x in run([exe], LANGWB_ALLOC_STATS='1').stderr.split('\n')
                if x.startswith(kinds) and not x.endswith('not_freed=0')]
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
