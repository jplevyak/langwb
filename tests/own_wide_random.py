#!/usr/bin/env python3
"""Random Own programs: every kind of expression in every place one can be used.

    tests/own_wide_random.py --langwb ./langwb --seed 1 --programs 40

Each program has many small cases, a function each, over strings, a type with a
`drop`, lists, and records of these. A value comes from a variable, a field, a
call (that makes it, passes it on, or returns a borrow), a branch, a block, a
`match`, a closure or a copy; it goes to a `let`, an assignment, a field, an
argument (read, written or kept), a new record, a `match`, a capture or a
result. The generator doesn't know which cases Own must refuse: those with an
error are left out, and the rest built again. What is left is run with freed
memory overwritten (`LANGWB_FREE_SCRIBBLE=1`), and as it is when nothing is freed
(`OWN_FREE=0`): each case must print the same, nothing may be freed twice, and
each value with a `drop` must be dropped once. (`--leaks`: and all be freed.)
"""
import argparse
import os
import random
import re
import subprocess
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
type File = File(k);
drop File(k) { println(200000 + k) }
type List = Nil | Cons(head, tail);
type Rec = Rec(f, s, l, n);
type Box = Box(r, s);
fn mk(k) { println(100000 + k); File(k) }
fn st(k) { str_concat("s", int_to_str(k)) }
fn len(l) { match l { Nil => 0, Cons(h, t) => h.k + len(t) } }
fn shS(s) { str_len(s) }
fn shF(f) { f.k }
fn shL(l) { len(l) }
fn shR(r) { r.f.k + str_len(r.s) + len(r.l) + r.n }
fn shB(b) { shR(b.r) + str_len(b.s) }
fn refS(x) { &x }
fn refF(x) { &x }
fn refL(x) { &x }
fn refR(x) { &x }
fn refB(x) { &x }
fn idS(x) { x }
fn idF(x) { x }
fn idL(x) { x }
fn idR(x) { x }
fn idB(x) { x }
fn eatS(x) { drop(x); 1 }
fn eatF(x) { drop(x); 1 }
fn eatL(x) { drop(x); 1 }
fn eatR(x) { drop(x); 1 }
fn eatB(x) { drop(x); 1 }
fn getf(r) { &r.f }
fn getl(r) { &r.l }
fn getr(b) { &b.r }
fn gets(r) { r.s }
fn setf(r, x) { r.f = x; 1 }
fn sets(r, x) { r.s = x; 1 }
fn setl(r, x) { r.l = x; 1 }
fn setr(b, x) { b.r = x; 1 }
fn two(a, b, n) { a + b + n }
fn ap(f) { f(1) }
fn pick(a, b, c) { if c > 0 { &a } else { &b } }
fn wrap(f, s) { Rec(f, s, Nil, 1) }
fn mkc(n) { |k| k + n }
fn mkd(n) { let g = if n > 1 { |k| k + n } else { |k| k - n }; g }
fn idc(f) { f }
fn comp(f, g) { |k| f(g(k)) }
'''
FIELDS = {'R': [('f', 'F'), ('s', 'S'), ('l', 'L'), ('n', 'N')], 'B': [('r', 'R'), ('s', 'S')], 'F': [('k', 'N')]}
OWNED = 'SFLRB'
DROP = re.compile(r'2\d{5}')


class Case:
    def __init__(self, rng):
        self.r, self.n = rng, 0
        self.fns = []

    def nm(self, p):
        self.n += 1
        return f'{p}{self.n}'

    def cond(self):
        return self.r.choice(['c > 0', 'c > 1', 'c == 1', 'str_len(int_to_str(c)) > 0'])

    def vars(self, env, t, kinds):
        return [v for v in env if v[1] == t and v[2] in kinds and not v[3]]

    def make(self, t):
        self.n += 1
        k = self.n
        if t == 'N':
            return str(k)
        if t == 'S':
            return self.r.choice([f'st({k})', f'st({k})', f'"a{k}"'])
        if t == 'F':
            return f'mk({k})'
        if t == 'L':
            return self.r.choice(['Nil', f'Cons({self.make("F")}, Nil)', f'Cons({self.make("F")}, Cons({self.make("F")}, Nil))'])
        if t == 'R':
            return self.r.choice([f'Rec({self.make("F")}, {self.make("S")}, {self.make("L")}, {k})', f'wrap({self.make("F")}, {self.make("S")})'])
        return f'Box({self.make("R")}, {self.make("S")})'

    def block(self, env, d, tail):
        """`{ ..; tail }`, with a variable or a statement before it."""
        env = list(env)
        pre = self.stmt(env, d - 1) if self.r.random() < .4 else self.let(env, d - 1)
        return f'{{ {pre} {tail(env)} }}'

    def arms(self, env, d, tail):
        """A `match`: on a record, a list or a box, lent or given."""
        t = self.r.choice('RLB')
        lent = self.r.random() < .75
        of = self.lend(env, t, d - 1) if lent else self.own(env, t, d - 1)
        kind = 'ref' if lent else 'own'
        a, b, c = self.nm('m'), self.nm('m'), self.nm('m')
        if t == 'R':
            e = env + [[a, 'F', kind, False], [b, 'S', kind, False], [c, 'L', kind, False]]
            return f'match {of} {{ Rec({a}, {b}, {c}, _) => {tail(e)} }}'
        if t == 'B':
            return f'match {of} {{ Box({a}, {b}) => {tail(env + [[a, "R", kind, False], [b, "S", kind, False]])} }}'
        e = env + [[a, 'F', kind, False], [b, 'L', kind, False]]
        return f'match {of} {{ Nil => {tail(list(env))}, Cons({a}, {b}) => {tail(e)} }}'

    def branch(self, env, d, tail):
        return f'if {self.cond()} {{ {tail(list(env))} }} else {{ {tail(list(env))} }}'

    def own(self, env, t, d):
        """A value of its own."""
        r = self.r
        if t == 'N':
            return self.num(env, d)
        vs = self.vars(env, t, ('own',))
        if d <= 0 or r.random() < .3:
            if vs and r.random() < .6:
                v = r.choice(vs)
                if r.random() < .93:
                    v[3] = t != 'S'
                return v[0]
            return self.make(t)
        k = r.choice(['make', 'id', 'if', 'block', 'match', 'copy', 'closure', 'part', 'lent', 'new', 'fn'])
        sub = lambda e: self.own(e, t, d - 1)
        if k == 'id':
            return f'id{t}({sub(env)})'
        if k == 'if':
            return self.branch(env, d, sub)
        if k == 'block':
            return self.block(env, d, sub)
        if k == 'match':
            return self.arms(env, d, sub)
        if k == 'copy' and t == 'S':  # (A copied `File` is dropped too.)
            return f'copy({self.lend(env, t, d - 1)})'
        if k == 'closure':
            g = self.nm('g')
            return f'{{ let {g} = |{self.nm("k")}| {{ {sub(env)} }}; {g}(1) }}'
        if k == 'part':
            of, f = r.choice([(o, f) for o in 'RB' for f, ft in FIELDS[o] if ft == t] or [(None, None)])
            if of:
                return f'({self.own(env, of, d - 1)}).{f}'
        if k == 'lent' and t == 'S':
            return self.lend(env, t, d - 1)
        if k == 'new' and t in 'RB':
            return f'Rec({self.own(env, "F", d - 1)}, {self.own(env, "S", d - 1)}, {self.own(env, "L", d - 1)}, 1)' if t == 'R' else \
                f'Box({self.own(env, "R", d - 1)}, {self.own(env, "S", d - 1)})'
        if k == 'fn':
            return self.fn(env, t, d, 'own')
        return self.make(t)

    def fn(self, env, t, d, how):
        """A call of a function written for it."""
        f, p, q = self.nm('f'), self.nm('p'), self.nm('p')
        tp, tq = self.r.choice(OWNED), self.r.choice(OWNED)
        if how == 'lend':
            tp = self.r.choice([x for x in 'RB' if any(y == t for _, y in FIELDS[x])] + [t])
        e = [[p, tp, 'own' if how == 'own' else 'ref', False], [q, tq, 'ref', False]]
        body = self.own(e, t, d - 1) if how == 'own' else self.lend(e, t, d - 1)
        pre = self.stmt(e, d - 1) if self.r.random() < .3 else ''
        self.fns.append(f'fn {f}({p}, {q}, c) {{ {pre} {body} }}')
        a = self.own(env, tp, d - 1) if how == 'own' else self.lend(env, tp, d - 1)
        return f'{f}({a}, {self.lend(env, tq, d - 1)}, c)'

    def lend(self, env, t, d):
        """A borrow, or a value where one will do."""
        r = self.r
        if t == 'N':
            return self.num(env, d)
        vs = self.vars(env, t, ('own', 'ref'))
        if d <= 0 or r.random() < .35:
            if vs:
                v = r.choice(vs)
                return v[0] if v[2] == 'ref' or r.random() < .4 else '&' + v[0]
            return self.make(t) if r.random() < .5 else '&' + self.make(t)
        k = r.choice(['ref', 'if', 'block', 'match', 'part', 'part', 'get', 'pick', 'fn', 'own', 'closure'])
        sub = lambda e: self.lend(e, t, d - 1)
        if k == 'ref':
            return f'ref{t}({sub(env)})'
        if k == 'if':
            return self.branch(env, d, sub)
        if k == 'block':
            return self.block(env, d, sub)
        if k == 'match':
            return self.arms(env, d, sub)
        if k == 'part':
            of, f = r.choice([(o, f) for o in 'RB' for f, ft in FIELDS[o] if ft == t] or [(None, None)])
            if of:
                o = self.lend(env, of, d - 1)
                if o.startswith('&') and re.fullmatch(r'&\w+', o):
                    o = o[1:]
                o = o if re.fullmatch(r'\w+|\w+\([^()]*\)', o) else f'({o})'
                return r.choice(['', '&']) + f'{o}.{f}'
        if k == 'get':
            g = {'F': 'getf({})', 'L': 'getl({})', 'R': 'getr({})', 'S': 'gets({})'}.get(t)
            if g:
                return g.format(self.lend(env, 'B' if t == 'R' else 'R', d - 1))
        if k == 'pick':
            return f'pick({sub(env)}, {sub(env)}, c)'
        if k == 'fn':
            return self.fn(env, t, d, 'lend')
        if k == 'closure':
            g = self.nm('g')
            return f'{{ let {g} = |{self.nm("k")}| {{ {sub(env)} }}; {g}(1) }}'
        o = self.own(env, t, d - 1)
        return o if r.random() < .5 else f'&({o})'

    def num(self, env, d):
        r = self.r
        if d <= 0:
            return str(r.randint(0, 9))
        k = r.choice(['sh', 'sh', 'sh', 'eat', 'field', 'two', 'if', 'block', 'match', 'eq', 'eq', 'ap', 'set', 'clo'])
        t = r.choice(OWNED)
        sub = lambda e: self.num(e, d - 1)
        if k == 'eat':
            return f'eat{t}({self.own(env, t, d - 1)})'
        if k == 'field':
            o = self.lend(env, 'R', d - 1)
            return f'({o}).n'
        if k == 'two':
            return f'two({sub(env)}, {sub(env)}, {sub(env)})'
        if k == 'if':
            return self.branch(env, d, sub)
        if k == 'block':
            return self.block(env, d, sub)
        if k == 'match':
            return self.arms(env, d, sub)
        if k == 'clo':
            f, g = self.clo(env, d - 1), self.nm('g')
            return r.choice([f'ap({f})', f'{{ let {g} = {f}; {g}(1) + {g}(2) }}', f'({f})(1)' if not f.startswith('|') else f'ap({f})',
                             f'{{ let {g} = {f}; {g} = {self.clo(env, 0)}; {g}(1) }}', f'{{ let {g} = {f}; ap({g}) + {g}(1) }}'])
        if k == 'eq' and r.random() < .6:
            return f'(if {self.few(env, d)} == {self.few(env, d)} {{ 1 }} else {{ 2 }})'
        if k == 'eq':
            return f'(if {self.lend(env, "S", d - 1)} == {self.lend(env, "S", d - 1)} {{ 1 }} else {{ 2 }})'
        if k == 'ap':
            f = f'|{self.nm("k")}| {{ {sub(env)} }}'
            return f'ap({f})' if r.random() < .6 else f'ap(if {self.cond()} {{ {f} }} else {{ |{self.nm("k")}| {{ {sub(env)} }} }})'
        if k == 'set':
            return self.set(env, d)
        return f'sh{t}({self.lend(env, t, d - 1)})'

    # What two strings are compared as: often the same.
    def few(self, env, d):
        r = self.r
        k = r.randint(1, 3)
        t = r.choice([f'st({k})', f'"s{k}"', f'Rec(mk({self.nm("")}), st({k}), Nil, 1).s', f'&Box({self.make("R")}, st({k})).s',
                      f'{{ let {self.nm("q")} = {self.num(env, 0)}; st({k}) }}', f'{{ let z{self.n} = st({k}); z{self.n} }}', f'refS(&st({k}))',
                      f'copy(st({k}))', f'(if {self.cond()} {{ st({k}) }} else {{ "s{k}" }})'])
        vs = self.vars(env, 'S', ('own',))
        if vs and r.random() < .3:
            v = r.choice(vs)[0]
            t = r.choice([v, f'{{ {v} = st({k}); {v} }}', f'{{ {v} = {t}; "s{k}" }}'])
        return t

    # A closure of a number (one that owns nothing).
    def clo(self, env, d):
        r = self.r
        sub = lambda: self.clo(env, d - 1)
        g = self.nm('g')
        k = r.choice(['lam', 'mkc', 'mkd'] if d <= 0 else ['lam', 'mkc', 'mkc', 'mkd', 'idc', 'comp', 'if', 'block'])
        if k == 'lam':
            return f'|{g}| {g} + c'
        if k in ('mkc', 'mkd'):
            return f'{k}({r.choice(["c", "2", "c + 1"])})'
        if k == 'idc':
            return f'idc({sub()})'
        if k == 'comp':
            return f'comp({sub()}, {sub()})'
        if k == 'if':
            return f'if {self.cond()} {{ {sub()} }} else {{ {sub()} }}'
        return f'{{ let {g} = {sub()}; {r.choice([g, f"idc({g})", f"comp({g}, {sub()})"])} }}'

    def set(self, env, d):
        t = self.r.choice('RB')
        vs = self.vars(env, t, ('own',))
        if not vs:
            return self.num(env, d - 1)
        v = self.r.choice(vs)[0]
        f, ft = self.r.choice([('r', 'R')] if t == 'B' else [('f', 'F'), ('s', 'S'), ('l', 'L')])
        return f'set{f}(&mut {v}, {self.own(env, ft, d - 1)})'

    def let(self, env, d):
        r = self.r
        t = r.choice(OWNED)
        x = self.nm('x')
        k = r.random()
        if k < .55:
            s = f'let {x} = {self.own(env, t, d)};'
            env.append([x, t, 'own', False])
        elif k < .88:
            s = f'let {x} = {self.lend(env, t, d)};'
            env.append([x, t, 'ref', False])
        else:
            t2 = r.choice('NNS')
            b = self.num(env, d) if t2 == 'N' else self.lend(env, 'S', d)
            s = f'let {x} = |{self.nm("k")}| {{ {b} }};'
            env.append([x, t2, 'fun', False])
        return s

    def stmt(self, env, d):
        r = self.r
        k = r.choice(['let', 'let', 'show', 'show', 'assign', 'field', 'drop', 'if', 'while', 'call', 'match', 'throw'])
        t = r.choice(OWNED)
        if k == 'let':
            return self.let(env, d)
        if k == 'assign':
            vs = self.vars(env, t, ('own', 'ref'))
            if vs:
                v = r.choice(vs)
                return f'{v[0]} = {self.own(env, t, d) if v[2] == "own" else self.lend(env, t, d)};'
        if k == 'field':
            o = r.choice('RB')
            vs = self.vars(env, o, ('own',))
            if vs:
                f, ft = r.choice(FIELDS[o])
                return f'{r.choice(vs)[0]}.{f} = {self.own(env, ft, d)};'
        if k == 'drop':
            vs = self.vars(env, t, ('own',))
            if vs:
                v = r.choice(vs)
                v[3] = t != 'S'
                return f'drop({v[0]});'
        if k == 'if' and d > 0:
            return f'if {self.cond()} {{ {self.stmt(list(env), d - 1)} 0 }} else {{ {self.stmt(list(env), d - 1)} 0 }};'
        if k == 'while' and d > 0:
            i = self.nm('i')
            return f'let {i} = 2; while {i} > 0 {{ {self.stmt(list(env), d - 1)} {i} = {i} - 1; }}'
        if k == 'call':
            vs = [v for v in env if v[2] == 'fun']
            if vs:
                return f'println({r.choice(vs)[0]}(1));'
        if k == 'match' and d > 0:
            return self.arms(env, d, lambda e: f'{{ {self.stmt(e, d - 1)} 0 }}') + ';'
        if k == 'throw' and d > 0:
            return f'{self.own(env, t, d)};'
        return f'println({self.num(env, d) if r.random() < .7 else self.lend(env, "S", d)});'

    def text(self, name):
        env = []
        s = [self.let(env, 1) for _ in range(self.r.randint(1, 2))]
        s += [self.stmt(env, self.r.randint(1, 3)) for _ in range(self.r.randint(1, 3))]
        for v in env:
            if not v[3] and v[1] in OWNED and self.r.random() < .5:
                s.append(f'println({v[0]}(1));' if v[2] == 'fun' else f'println(sh{v[1]}({v[0]}));')
        return ''.join(f.replace('fn f', f'fn {name}_f', 1) + '\n' for f in self.fns).replace('\n', ' ') + \
            f'fn {name}(c) {{ {" ".join(s)} 0 }}'


def case(seed, i, j):
    c = Case(random.Random(f'{seed}/{i}/{j}'))
    t = c.text(f'c{j}')
    return re.sub(r'(?<![\w])f(\d+)\(', rf'c{j}_f\1(', t)


def sh(cmd, **env):
    return subprocess.run(cmd, capture_output=True, text=True, errors='replace', timeout=120, env={**os.environ, **env})


def parts(out, js):
    """What each case printed."""
    d, at = {}, None
    for l in out.split('\n'):
        m = re.fullmatch(r'== (\d+)', l)
        if m:
            at = int(m[1])
            d[at] = []
        elif at is not None:
            d[at].append(l)
    return d


def one(args):
    seed, i, a, d = args
    f = os.path.join(d, f'p{i}')
    js = list(range(a.cases)) if a.case is None else [a.case]
    res, bad = Counter(), []
    text = {j: case(seed, i, j) for j in js}
    n = HEAD.count('\n')

    def build(out, **env):
        with open(f + '.own', 'w') as o:
            o.write(HEAD + '\n'.join(text[j] for j in js) + '\nfn main() { ' +
                    ' '.join(f'println("== {j}"); c{j}(1); c{j}(0);' for j in js) + ' 0 }\n')
        return sh([a.langwb, 'build', f + '.own', '-o', out], **env)
    while js:
        b = build(f + '.bin')
        if b.returncode == 0:
            break
        out = set()
        for m in re.finditer(r'\.own:(\d+):\d+: error: (.*)', b.stderr):
            k = int(m[1]) - n - 1
            if 0 <= k < len(js):
                if js[k] not in out:
                    res['refused'] += 1
                    if a.why:
                        res[re.sub(r"'[^']*'|\d+", '_', m[2])[:110]] += 1
                out.add(js[k])
        if not out:
            if len(js) == 1:
                return res, [(i, js[0], 'build: ' + (b.stderr.strip().split('\n') or ['?'])[-1][:200])]
            # (No case is named: each by itself.)
            for j in js:
                r2, b2 = one((seed, i, argparse.Namespace(**{**vars(a), 'case': j}), os.path.join(d)))
                res += r2
                bad += b2
            return res, bad
        js = [j for j in js if j not in out]
    if not js:
        return res, bad
    ref = build(f + '.ref', OWN_FREE='0')
    if ref.returncode != 0:
        return res, bad + [(i, -1, 'build with OWN_FREE=0')]
    r = sh([f + '.bin'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
    q = sh([f + '.ref'])
    pr, pq = parts(r.stdout, js), parts(q.stdout, js)
    n0 = len(bad)
    for j in js:
        if j not in pq:
            bad.append((i, j, 'not reached with OWN_FREE=0'))
            break
        if j not in pr:
            break
        # (A value made for a field's read isn't dropped with OWN_FREE=0.)
        if [x for x in pr[j] if not DROP.fullmatch(x)] != [x for x in pq[j] if not DROP.fullmatch(x)]:
            bad.append((i, j, 'MEMORY: ' + ('died' if j == max(pr) and r.returncode != 0 else 'prints another thing')))
            continue
        v = [int(x) for x in pr[j] if x.lstrip('-').isdigit()]
        made = Counter(x - 100000 for x in v if 100000 <= x < 200000)
        gone = Counter(x - 200000 for x in v if x >= 200000)
        if gone - made:
            bad.append((i, j, f'TWICE: dropped twice: {dict(gone - made)}'))
        elif made - gone:
            bad.append((i, j, f'UNDROPPED: {dict(made - gone)}'))
        else:
            res['right'] += 1
    if len(js) > 1 and len(bad) > n0:
        # (One case's error may show in the next: each by itself.)
        again, bad = bad[n0:], bad[:n0]
        for _, j, w in again:
            if j >= 0:
                r2, b2 = one((seed, i, argparse.Namespace(**{**vars(a), 'case': j}), d))
                bad += b2
                res += r2
    elif len(bad) == n0:
        for w, pat in (('MEMORY: freed twice', 'freed_twice'),) + ((('LEAK', r'alloc (?:record|string|partial) .*not_freed=[1-9]'),) if a.leaks else ()):
            if re.search(pat, r.stderr):
                if len(js) == 1:
                    bad.append((i, js[0], w))
                else:
                    for j in js:
                        r2, b2 = one((seed, i, argparse.Namespace(**{**vars(a), 'case': j}), d))
                        bad += b2
                break
    return res, bad


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=40)
    ap.add_argument('--cases', type=int, default=25, help='cases in a program')
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--keep', help='a directory for the programs')
    ap.add_argument('--leaks', action='store_true')
    ap.add_argument('--why', action='store_true', help='count why cases are refused')
    ap.add_argument('--only', type=int, help='this program')
    ap.add_argument('--case', type=int, help='this case of it')
    a = ap.parse_args()
    a.langwb = os.path.abspath(a.langwb)
    with tempfile.TemporaryDirectory() as t:
        d = a.keep or t
        os.makedirs(d, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            rs = list(ex.map(one, [(a.seed, i, a, d) for i in (range(a.programs) if a.only is None else [a.only])]))
    total = Counter()
    for res, bad in rs:
        total += res
        for i, j, w in bad:
            total['BAD'] += 1
            print(f'{a.seed}/{i}/{j}: {w}')
    print(', '.join(f'{k}: {n}' for k, n in total.most_common()))
    raise SystemExit(total['BAD'] > 0)


if __name__ == '__main__':
    main()
