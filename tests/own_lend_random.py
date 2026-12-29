#!/usr/bin/env python3
"""Random Own programs that lend through branches and blocks (FV-34, 37, 40 to 44).

    tests/own_lend_random.py --langwb ./langwb --seed 1 --programs 60

Lists of `File`s, which have a `drop`, are given to calls that read them: as an
`if`'s, a `match`'s or a block's value, each branch lending one (`&a`, a borrow),
or each making one. Fields are read of values lent, or made, so. Variables borrow lists, and closures borrow them, from other
blocks or by a branch, or while a later argument of the call ends one. The generator knows what each program prints, and whether
a borrow is used after what it borrows ended: Own must refuse such a program, for
rule 3 or 4, and no other. One it takes must print each length right and drop
each `File` once, with freed memory overwritten (`LANGWB_FREE_SCRIBBLE=1`), free
everything, and, one in four, pass the oracle (`OWN_ORACLE=1`).
"""
import argparse
import os
import random
import subprocess
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
type File = File(k);
drop File(k) { println(1000 + k) }
type List = Nil | Cons(head, tail);
fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } }
fn first(l) { &l }
fn both(a, b) { len(a) * 10 + len(b) }
type Pair = Pair(l, s);
fn part(p) { &p }
fn eat(l) { let n = len(l); drop(l); n }
fn at(f, n) { f(0) * 10 + n }
fn yes(k) { str_len(int_to_str(k)) > 0 }
'''


class Gen:
    def __init__(self, rng):
        self.r, self.n, self.files = rng, 0, 0
        self.lens, self.dropped = [], []
        # Whether it uses a borrow too late, and where that is run: Own may
        # take what never runs.
        self.bad = self.runs_bad = False

    def late(self, run):
        self.bad = True
        self.runs_bad = self.runs_bad or run

    def name(self, p):
        self.n += 1
        return f'{p}{self.n}'

    def cond(self):
        t = self.r.random() < 0.5
        return ('yes(1)' if t else 'yes(1) == false'), t

    # A new list's text, and its length. (`run`: the code is run.)
    def new(self, run):
        k = self.r.randint(0, 2)
        s = 'Nil'
        for _ in range(k):
            self.files += 1
            s = f'Cons(File({self.files}), {s})'
            if run:
                self.dropped.append(1000 + self.files)
        return s, k

    # What lends a list, for a call: its text and length. Only what is alive.
    def lent(self, env, depth, run):
        r = self.r
        kind = r.choice(['place', 'place', 'if', 'block', 'first', 'match', 'alias'] if depth < 3 else ['place'])
        v = r.choice([x for x in env if x[1] in ('list', 'borrow')])
        if kind == 'place':
            return ('&' + v[0] if v[1] == 'list' else v[0]), v[2]
        if kind == 'first':
            return (f'first(&{v[0]})' if v[1] == 'list' else f'first({v[0]})'), v[2]
        if kind == 'alias' and v[1] == 'list':
            m = self.name('m')
            return f'{{ let {m} = &{v[0]}; {m} }}', v[2]
        if kind == 'block':
            x = self.name('n')
            pre = self.show(env, depth + 1, run) if r.random() < 0.5 else f'let {x} = 1;'
            s, k = self.lent(env, depth + 1, run)
            return f'{{ {pre} {s} }}', k
        if kind == 'alias':
            return v[0], v[2]
        c, t = self.cond()
        if kind == 'match':
            t = v[2] == 0
        a, ka = self.lent(env, depth + 1, run and t)
        b, kb = self.lent(env, depth + 1, run and not t)
        if kind == 'match':
            s = '&' + v[0] if v[1] == 'list' else v[0]
            h = self.name('h')
            return f'match {s} {{ Nil => {a}, Cons({h}, t{h}) => {b} }}', ka if t else kb
        return f'if {c} {{ {a} }} else {{ {b} }}', ka if t else kb

    # A list made for a call.
    def made(self, env, depth, run):
        kind = self.r.choice(['new', 'if', 'block', 'local'] if depth < 3 else ['new'])
        if kind == 'new':
            return self.new(run)
        if kind == 'local':
            s, k = self.new(run)
            v = self.name('l')
            return f'{{ let {v} = {s}; {v} }}', k
        if kind == 'block':
            pre = self.show(env, depth + 1, run)
            s, k = self.made(env, depth + 1, run)
            return f'{{ {pre} {s} }}', k
        c, t = self.cond()
        a, ka = self.made(env, depth + 1, run and t)
        b, kb = self.made(env, depth + 1, run and not t)
        return f'if {c} {{ {a} }} else {{ {b} }}', ka if t else kb

    def arg(self, env, depth, run):
        return self.lent(env, depth, run) if self.r.random() < 0.6 else self.made(env, depth, run)

    def show(self, env, depth, run):
        calls = [x for x in env if x[1] == 'closure']
        if calls and self.r.random() < 0.3:
            f, _, k = self.r.choice(calls)
            text = f'println({f}(0));'
        elif self.r.random() < 0.25:
            (a, ka), (b, kb) = self.lent(env, depth, run), self.arg(env, depth, run)
            text, k = f'println(both({a}, {b}));', ka * 10 + kb
        else:
            a, k = self.arg(env, depth, run)
            text = f'println(len({a}));'
        if run:
            self.lens.append(k)
        return text

    def closure(self, env):
        v = self.r.choice([x for x in env if x[1] == 'list'])
        return f'|k| len({v[0]}) + k', v[2]

    def block(self, env, depth, run):
        r, out = self.r, []
        env = list(env)
        for _ in range(r.randint(2, 4)):
            kind = r.choice(['show', 'show', 'list', 'borrow', 'closure', 'if', 'while', 'inner'])
            if kind == 'show':
                out.append(self.show(env, 0, run))
            elif kind == 'list':
                s, k = self.new(run)
                v = self.name('l')
                out.append(f'let {v} = {s};')
                env.append((v, 'list', k))
            elif kind == 'borrow':
                v = r.choice([x for x in env if x[1] == 'list'])
                b = self.name('r')
                out.append(f'let {b} = &{v[0]};')
                env.append((b, 'borrow', v[2]))
            elif kind == 'closure':
                g, (a, ka) = self.name('g'), self.closure(env)
                if r.random() < 0.5:
                    out.append(f'let {g} = {a};')
                    env.append((g, 'closure', ka))
                else:
                    c, t = self.cond()
                    b, kb = self.closure(env)
                    x = self.name('n')
                    out.append(f'let {g} = if {c} {{ {a} }} else {{ let {x} = 0; {b} }};')
                    env.append((g, 'closure', ka if t else kb))
            elif depth < 2:
                if kind == 'inner' and r.random() < 0.3:
                    out.append(self.fields(env, run))
                elif kind == 'inner' and r.random() < 0.3 and not self.bad:
                    out.append(self.ends(env, run))
                elif kind == 'inner' and r.random() < 0.35 and not self.bad:
                    out.append(self.across(env, run))
                elif kind == 'while':
                    i = self.name('i')
                    out.append(f'let {i} = 1; while {i} > 0 {{ {self.block(env, depth + 1, run)} {i} = {i} - 1; }}')
                else:
                    c, t = self.cond()
                    out.append(f'if {c} {{ {self.block(env, depth + 1, run and t)} 0 }} else {{ {self.block(env, depth + 1, run and not t)} 0 }};')
        return ' '.join(out)

    # A borrow from an inner block: used there, and sometimes after it.
    def across(self, env, run):
        r = self.r
        v = r.choice([x for x in env if x[1] == 'list'])
        b, l = self.name('r'), self.name('l')
        s, k = self.new(run)
        late, back = r.random() < 0.3, r.random() < 0.5
        call = r.random() < 0.4
        lend = (lambda n: f'|k| len({n}) + k') if call else (lambda n: f'&{n}')
        use = f'println({b}(0));' if call else f'println(len({b}));'
        kind = r.choice(['assign', 'assign', 'block', 'drop'])
        if kind == 'block':
            self.late(run)
            return f'let {b} = {{ let {l} = Cons(File(0), {s}); {lend(l)} }}; {use}'
        if kind == 'drop':
            if late:
                self.late(run and k > 0)  # (`Nil` has nothing to free.)
            if run:
                self.lens += [k, k] if late else [k]
            return f'let {l} = {s}; let {b} = {lend(l)}; {use} drop({l}); {use if late else ""}'
        if late and not back:
            self.late(run and k > 0)
        if run:
            self.lens += [v[2], k] + ([v[2] if back else k] if late else [])
        return (f'let {b} = {lend(v[0])}; {use} {{ let {l} = {s}; {b} = {lend(l)}; {use} '
                f'{b + " = " + lend(v[0]) + ";" if back else ""} 0 }}; {use if late else ""}')

    # A field of a value that no variable names (FV-43, FV-44): lent by a call, a
    # branch or a block, or, for the string, made there.
    def fields(self, env, run):
        r, p, m = self.r, self.name('p'), self.name('r')
        s, k = self.new(run)
        n = r.randint(1, 999)
        lent = r.choice([f'part(&{p})', f'(if yes(1) {{ &{p} }} else {{ part(&{p}) }})', f'{{ &{p} }}', f'{{ let {m} = &{p}; {m} }}',
                         f'part(part(&{p}))', f'(if yes(1) == false {{ {p} }} else {{ &{p} }})'])
        out = f'let {p} = Pair({s}, int_to_str({n})); '
        if r.random() < 0.5:
            out += r.choice([f'println(len({lent}.l));', f'let l{m} = {lent}.l; println(len(l{m}));'])
            shown = k
        else:
            obj, shown = lent, len(str(n))
            if r.random() < 0.6:
                c, t = self.cond()
                j = r.randint(1, 99999)
                s2, _ = self.new(run and t)
                made = f'Pair({s2}, int_to_str({j}))'
                if r.random() < 0.4:
                    made = f'let v{m} = {made}; v{m}'
                # (Here a bare `p`, beside a value made, gives `p` away: Own refuses its use after.)
                lent = lent.replace(f'{{ {p} }}', f'{{ &{p} }}')
                obj = f'(if {c} {{ {made} }} else {{ {lent} }})'
                shown = len(str(j)) if t else shown
            out += r.choice([f'println(str_len({obj}.s));', f'let s{m} = {obj}.s; println(str_len(s{m}));', f'println(str_len(str_concat({obj}.s, "")));'])
        if run:
            self.lens += [shown, k]
        return out + f' println(len({p}.l));'

    # A call whose second argument drops, moves or replaces a list: the first may
    # lend it (FV-41), itself, by a branch, a block, a borrow or a closure.
    def ends(self, env, run):
        r = self.r
        l, m = self.name('l'), self.name('r')
        s, k = self.new(run)
        v = r.choice([x for x in env if x[1] == 'list'])
        hit = r.random() < 0.35
        n, kn = (l, k) if hit else (v[0], v[2])
        how = r.choice(['lend', 'if', 'block', 'alias', 'closure', 'closure if'])
        a = {'lend': f'&{n}', 'if': f'if yes(1) {{ &{n} }} else {{ &{v[0]} }}', 'block': f'{{ let {m} = &{n}; {m} }}', 'alias': m,
             'closure': f'|k| len({n}) + k', 'closure if': f'if yes(1) {{ |k| len({n}) + k }} else {{ |k| len({v[0]}) }}'}[how]
        b = r.choice([f'eat({l})', f'if yes(1) {{ eat({l}) }} else {{ 0 }}', f'{{ let e{m} = len({l}); drop({l}); e{m} }}',
                      f'{{ let e{m} = len({l}); {l} = Nil; e{m} }}'])
        if hit:
            self.late(run and k > 0)
        if run:
            self.lens.append(kn * 10 + k)
        call = f'at({a}, {b})' if 'closure' in how else f'both({a}, {{ let q{m} = {b}; if q{m} == 2 {{ Cons(1, Cons(1, Nil)) }} else {{ if q{m} == 1 {{ Cons(1, Nil) }} else {{ Nil }} }} }})'
        return f'let {l} = {s}; {f"let {m} = &{n};" if how == "alias" else ""} println({call});'

    def program(self):
        a, ka = self.new(True)
        b, kb = self.new(True)
        body = self.block([('a', 'list', ka), ('b', 'list', kb)], 0, True)
        return HEAD + f'fn main() {{ let a = {a}; let b = {b}; {body} 0 }}\n'


def sh(cmd, **env):
    return subprocess.run(cmd, capture_output=True, text=True, errors='replace', timeout=90, env={**os.environ, **env})


def one(args):
    seed, i, langwb, d, keep = args
    g = Gen(random.Random(f'{seed}/{i}'))
    f = os.path.join(d, f'p{i}')
    with open(f + '.own', 'w') as o:
        o.write(g.program())
    b = sh([langwb, 'build', f + '.own', '-o', f + '.bin'])
    if b.returncode != 0:
        errors = [x for x in b.stderr.split('\n') if 'error:' in x]
        if g.bad and errors and all(any(w in x for w in ('(rule 3)', '(rule 4)', 'a borrow from a branch or a block', 'before this call uses it')) for x in errors):
            return i, 'right, refused'
        return i, 'BAD: refused: ' + (errors or ['?'])[0]
    if g.runs_bad:
        return i, 'BAD: a borrow used too late was taken'

    def wrong(out):
        got = [int(x) for x in out.split()] if all(x.lstrip('-').isdigit() for x in out.split()) else None
        if got is None or not got:
            return 'output'
        got = got[:-1]  # (`main`'s 0)
        if [x for x in got if x < 1000] != g.lens:
            return f'lengths {[x for x in got if x < 1000]}, not {g.lens}'
        if Counter(x for x in got if x >= 1000) != Counter(g.dropped):
            return 'drops'
        return ''
    r = sh([f + '.bin'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
    w = wrong(r.stdout)
    if r.returncode < 0 or w:
        return i, f'BAD: {w or "died"}'
    if 'freed_twice' in r.stderr:
        return i, 'BAD: freed twice'
    if any(x.startswith(('alloc record ', 'alloc string ', 'alloc partial ')) and 'not_freed=0' not in x for x in r.stderr.split('\n')):
        return i, 'BAD: not freed'
    if i % 4 == 0:
        o = sh([langwb, f + '.own'], OWN_ORACLE='1')
        if o.returncode != 0 or wrong(o.stdout):
            return i, 'BAD: oracle: ' + (o.stderr.strip().split('\n') or ['?'])[-1][:120]
    return i, 'right, accepted'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=60)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--keep', help='a directory for the programs')
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as t:
        d = a.keep or t
        os.makedirs(d, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            rs = list(ex.map(one, [(a.seed, i, os.path.abspath(a.langwb), d, a.keep) for i in range(a.programs)]))
    for i, r in rs:
        if r.startswith('BAD'):
            print(f'{a.seed}/{i}: {r}')
    print(', '.join(f'{k}: {n}' for k, n in sorted(Counter(r for _, r in rs if not r.startswith('BAD')).items())))
    raise SystemExit(any(r.startswith('BAD') for _, r in rs))


if __name__ == '__main__':
    main()
