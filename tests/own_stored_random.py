#!/usr/bin/env python3
"""Random Own programs that keep closures in records, lists and cells (C4).

    tests/own_stored_random.py --langwb ./langwb --seed 1 --programs 40

Closures are stored, read out, called there, replaced, copied with their record,
moved with it, taken by a `match`, given to functions that store or call them, and
held by other closures. Some borrow a list, and are given out of the block that made
them. What each program must print is worked out beside it. It is
run with freed memory overwritten and counted: a wrong line, a crash or a block
freed twice is an error; a leak is only reported (`--no-leaks`: an error too).
`--call-all`: every closure
left at the end is called, since one nothing calls has no type, and leaks.
`--made`: some closures are read out of a record, a pair or a copy of a cell's record
made where it is read (`mr(mk(1), 2).f`), which is dropped at once. A pair's field then holds
a record in some values and a closure in others.
`--plain`: about half of the closures written in place capture nothing (FV-104).
`--names`: the first variables that hold closures are named as fields are (FV-106).
With `--tasks`, some of it runs in tasks, and is run with threads as well.
"""
import argparse
import os
import random
import re
import subprocess
import tempfile
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
type List = Nil | Cons(head, tail);
type R = R(f, n);
type P = P(a, b);
fn mk(n) { |k| k + n }
fn mt(n, c) { let g = if c > 0 { |k| k + n } else { |k| k - n }; g }
fn on(f) { |k| f(k) + 1 }
fn id(f) { f }
fn pk(f, g, c) { if c > 0 { f } else { g } }
fn ap(f, k) { f(k) }
fn wr(f, n) { R(f, n) }
fn wl(f, l) { Cons(f, l) }
fn gf(r) { r.f }
fn hd(l, k) { match l { Nil => 0, Cons(h, t) => h(k) } }
fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } }
fn nth(l, i) { match l { Nil => mk(0), Cons(h, t) => if i > 0 { nth(t, i - 1) } else { h } } }
fn rev(l, a) { match l { Nil => a, Cons(h, t) => rev(t, Cons(h, a)) } }
fn map(l, d) { match l { Nil => Nil, Cons(h, t) => Cons(|x| h(x) + d, map(t, d)) } }
fn chg(r, d) { r.f = mk(d); 0 }
fn eat(r) { (r.f)(r.n) }
fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } }
fn mr(f, n) { R(f, n) }
fn aq(f, k) { if k > 90 { aq(f, k - 1) } else { let z = Cons(k, Cons(k, Nil)); f(k) + len(&z) } }
'''

# (`--used`: functions that call a closure and then drop it or store it, FV-99.)
USED = '''fn eu(f, k) { println(f(k)); drop(f); 0 }
fn du(f, c) { if c > 0 { drop(f); 0 } else { f(1) } }
fn hu(f, k) { let h = f; println(h(k)); drop(h); k }
fn su(f, n) { println(f(n)); R(f, n) }
fn lu(f, l) { println(f(1)); Cons(f, l) }
fn cu(f, c) { println(f(1)); set(c, f); 0 }
fn ru(f, r) { println(f(1)); r.f = f; 0 }
'''


class Gen:
    def __init__(self, r, every=False, made=False, used=False, turns=False, plain=False):
        self.plain = plain
        self.held = set()
        self.all, self.made, self.used, self.turns = every, made, used or turns, turns
        self.r, self.n, self.out, self.src = r, 0, [], []
        # Each a list of (name, value): closures, records [f, n], lists, cells [f], pairs [f, g].
        self.clo, self.rec, self.lst, self.cel, self.par = [], [], [], [], []

    def nm(self, x):
        self.n += 1
        return f'{x}{self.n}'

    # A closure: (text, function).
    def c(self, d=2):
        r = self.r
        a = r.randint(1, 9)
        opts = ['mk', 'lam', 'mt']
        if d > 0:
            opts += ['on', 'id', 'hold', 'if', 'blk', 'pk']
        if self.clo:
            opts += ['var'] * 4
        if self.rec:
            opts += ['fld'] * 3 + ['gf']
        if self.par:
            opts += ['pa'] * 2
        if self.lst:
            opts += ['nth'] * 2
        if self.cel:
            opts += ['get'] * 2
        if self.made and d > 0:
            opts += ['made'] * 4
        k = r.choice(opts)
        if k == 'made':
            t, f = self.c(d - 1)
            u, g = self.c(0)
            s = r.randint(0, 1)
            return r.choice([(f'R({t}, {a}).f', f), (f'mr({t}, {a}).f', f), (f'P({t}, {u}).a', f), (f'P({u}, {t}).b', f),
                             (f'get(shared(R({t}, {a}))).f', f), (f'P(mr({t}, {a}), 1).a.f', f), (f'copy(&P(R({t}, {a}), {u})).a.f', f),
                             (f'(if n > {s} {{ R({t}, {a}) }} else {{ mr({u}, {a}) }}).f', g if s else f)])
        if k == 'mk':
            return f'mk(n + {a})', lambda x: x + 1 + a
        if k == 'pk':
            t, f = self.c(d - 1)
            u, g = self.c(d - 1)
            s = r.randint(0, 2)
            return f'pk({t}, {u}, n - {s})', g if s else f
        if k == 'lam':
            if self.plain and r.random() < .5:
                return f'|k| k * {a}', lambda x: x * a
            return f'|k| k * {a} + n', lambda x: x * a + 1
        if k == 'mt':
            s = r.randint(0, 1)
            return f'mt({a}, {s})', (lambda x: x + a) if s else (lambda x: x - a)
        if k in ('on', 'id'):
            t, f = self.c(d - 1)
            return f'{k}({t})', (lambda x: f(x) + 1) if k == 'on' else f
        if k == 'hold' and self.clo:
            v, f = r.choice(self.clo)
            self.held.add(v)
            return f'|k| {v}(k) + {a}', lambda x: f(x) + a
        if k == 'if':
            t, f = self.c(d - 1)
            u, g = self.c(d - 1)
            s = r.randint(0, 1)
            return f'if n > {s} {{ {t} }} else {{ {u} }}', g if s else f
        if k == 'blk':
            t, f = self.c(d - 1)
            v = self.nm('b')
            return f'{{ let {v} = {t}; println({v}({a})); {v} }}', self.say(f, a)
        if k == 'var':
            return r.choice(self.clo)
        if k in ('fld', 'gf') and self.rec:
            v, x = r.choice(self.rec)
            return (f'{v}.f' if k == 'fld' else f'gf(&{v})'), x[0]
        if k == 'pa':
            v, x = r.choice(self.par)
            i = r.randint(0, 1)
            return f'{v}.{"ab"[i]}', x[i]
        if k == 'nth':
            v, x = r.choice(self.lst)
            i = r.randint(0, len(x))
            return f'nth(&{v}, {i})', x[i] if i < len(x) else (lambda y: y)
        if k == 'get':
            v, x = r.choice(self.cel)
            return f'get({v})', x[0]
        return self.c(0)

    def say(self, f, a):
        self.late.append((f, a))
        return f

    # The text's `println`s, in the order they are reached, before what follows.
    def expr(self, d=2):
        while True:
            self.late = []
            t, f = self.c(d)
            # (Of a branch not taken, or out of order: not worked out.)
            if 'if ' in t and self.late or len(self.late) > 1:
                continue
            for g, a in self.late:
                self.out.append(g(a))
            return t, f

    def put(self, t):
        self.src.append(t)

    # One that borrows list `v`, `m` long: (text, function).
    def bor(self, v, m, d=1):
        r = self.r
        a = r.randint(1, 9)
        if d and r.random() < .4:
            t, f = self.bor(v, m, 0)
            u, g = self.bor(v, m, 0)
            s = r.randint(0, 1)
            return f'if n > {s} {{ {t} }} else {{ {u} }}', g if s else f
        if r.random() < .5:
            return f'|k| len({v}) * k + {a}', lambda x: m * x + a
        return f'|k| k * {a} + len({v})', lambda x: x * a + m

    def lend(self):
        r = self.r
        v, m = self.nm('s'), r.randint(0, 3)
        self.put(f'let {v} = {"Cons(n, " * m}Nil{")" * m};')
        t, f = self.bor(v, m)
        g, h = self.nm('g'), self.nm('h')
        a, b = r.randint(1, 9), r.randint(1, 9)
        say = f'println({g}({b})); ' if r.random() < .5 else ''
        k = r.choice(['give', 'give', 'let', 'let', 'set'])
        if k == 'set':
            u, _ = self.bor(v, m)
            self.put(f'let {h} = {u}; {{ let {g} = {t}; {h} = {g}; {say}}};')
        else:
            e = r.choice(['one', 'one', 'name', 'if'])
            last, res = g, f
            if e == 'name':
                last = f'{{ let q = {g}; q }}'
            elif e == 'if':
                u, w = self.bor(v, m, 0)
                s = r.randint(0, 1)
                last, res = f'if n > {s} {{ {g} }} else {{ {u} }}', w if s else f
            t = f'{{ let {g} = {t}; {say}{last} }}'
        if say:
            self.out.append(f(b))
        f = f if k == 'set' else res
        self.put(f'println(aq({t}, {a}));' if k == 'give' else f'println(aq({h}, {a}));' if k == 'set' else f'let {h} = {t}; println(aq({h}, {a})); println({h}({b}));')
        self.out.append(f(a) + 2)
        if k == 'let':
            self.out.append(f(b))

    def use(self, a):
        r = self.r
        k = r.choice(['eu', 'eu', 'du', 'hu', 'su', 'su', 'lu', 'cu', 'ru', 'drop'] + ['turn'] * 3 * self.turns)
        if k == 'turn':
            return self.turn(a)
        if k == 'drop':
            if self.clo:  # (It owns nothing: it can be used after.)
                self.put(f'drop({r.choice(self.clo)[0]});')
            return
        t, f = self.expr()
        if k in ('eu', 'hu'):
            self.put(f'{k}({t}, {a});')
            self.out.append(f(a))
        elif k == 'du':
            s = r.randint(0, 1)
            self.put(f'println(du({t}, {s}));')
            self.out.append(0 if s else f(1))
        elif k == 'su':
            v = self.nm('r')
            self.put(f'let {v} = su({t}, {a});')
            self.out.append(f(a))
            self.rec.append((v, [f, a]))
        else:
            self.out.append(f(1))
            if k == 'cu' and self.cel:
                v, x = r.choice(self.cel)
                self.put(f'cu({t}, {v});')
                x[0] = f
            elif k == 'ru' and self.rec:
                v, x = r.choice(self.rec)
                self.put(f'ru({t}, &mut {v});')
                x[0] = f
            elif self.lst:
                i = r.randrange(len(self.lst))
                v, x = self.lst[i]
                w = self.nm('l')
                self.put(f'let {w} = lu({t}, {v});')
                self.lst[i] = (w, [f] + x)
            else:
                v = self.nm('l')
                self.put(f'let {v} = lu({t}, Nil);')
                self.lst.append((v, [f]))

    # A variable given another closure, or a name of one (FV-100).
    def turn(self, a):
        r = self.r
        v = [x for x in self.clo if r.random() < .7] or self.clo
        if not v:
            return
        g, f = r.choice(v)
        k = r.choice(['name', 'new', 'if', 'loop', 'swap', 'made', 'box', 'box', 'box'])
        h = self.nm('g')
        t, e = self.expr()
        self.put(f'let {h} = {t};')
        if k == 'name':
            self.put(f'{h} = {g};')
            e = f
        elif k == 'new':
            self.put(f'let {h}x = {g}; {h}x = {h}; println({h}x({a}));')
            self.out.append(e(a))
        elif k == 'if':
            s = r.randint(0, 1)
            self.put(f'if n > {s} {{ {h} = {g}; 0 }} else {{ 0 }};')
            e = e if s else f
        elif k == 'loop':
            self.put(f'let {h}i = 0; while {h}i < 3 {{ {h} = {g}; {h}i = {h}i + 1; }}')
            e = f
        elif k == 'box':  # A closure that has the variable, before and after (FV-102).
            c, b, x = self.nm('g'), r.randint(1, 9), r.randint(1, 9)
            self.put(f'let {c} = |k| {h}(k) + {b};')
            if r.random() < .5:
                self.put(f'println({c}({x}));')
                self.out.append(e(x) + b)
            j = r.choice(['name', 'made', 'if', 'loop'])
            if j == 'name':
                self.put(f'{h} = {g};')
                e = f
            elif j == 'if':
                s = r.randint(0, 1)
                self.put(f'if n > {s} {{ {h} = {g}; 0 }} else {{ 0 }};')
                e = e if s else f
            elif j == 'made':
                u, e = self.expr()
                self.put(f'{h} = {u};')
            else:
                self.put(f'let {h}i = 0; while {h}i < 3 {{ {h} = mk({h}i + n); {h}i = {h}i + 1; }}')
                e = lambda y: y + 3
            self.held.add(h)
            self.clo.append((c, (lambda e: lambda y: e(y) + b)(e)))
        elif k == 'swap':
            if g in self.held:  # (Those closures would call what it is given.)
                self.clo.append((h, e))
                return
            i = self.clo.index((g, f))
            self.put(f'{{ let t = {h}; {h} = {g}; {g} = t; }}')
            self.clo[i] = (g, e)
            e = f
        else:
            u, w = self.expr()
            self.put(f'{h} = {u};')
            e = w
        self.clo.append((h, e))

    def stmt(self, depth=0):
        r = self.r
        a = r.randint(1, 9)
        k = r.choice(['clo', 'clo', 'rec', 'rec', 'lst', 'lst', 'cel', 'par', 'set', 'set', 'pset', 'cset', 'call', 'call', 'lcall', 'cons', 'rev', 'map', 'rep',
                      'copy', 'eat', 'drop', 'match', 'mlist', 'chg', 'loop', 'wr', 'alias', 'if', 'lend', 'lend'])
        if self.used and r.random() < .4:
            self.use(a)
        elif k == 'lend':
            self.lend()
        elif k == 'clo':
            t, f = self.expr()
            v = self.nm('g')
            self.put(f'let {v} = {t};')
            self.clo.append((v, f))
        elif k in ('rec', 'wr'):
            t, f = self.expr()
            v = self.nm('r')
            self.put(f'let {v} = {"R" if k == "rec" else "wr"}({t}, {a});')
            self.rec.append((v, [f, a]))
        elif k == 'par':
            t, f = self.expr()
            u, g = self.expr()
            v = self.nm('p')
            self.put(f'let {v} = P({t}, {u});')
            self.par.append((v, [f, g]))
        elif k == 'lst':
            t, f = self.expr()
            v = self.nm('l')
            u, g = self.expr(1)
            self.put(f'let {v} = Cons({t}, Cons({u}, Nil));')
            self.lst.append((v, [f, g]))
        elif k == 'cel':
            t, f = self.expr()
            v = self.nm('c')
            self.put(f'let {v} = shared({t});')
            self.cel.append((v, [f]))
        elif k == 'set' and self.rec:
            v, x = r.choice(self.rec)
            t, f = self.expr()
            self.put(f'{v}.f = {t};')
            x[0] = f
        elif k == 'pset' and self.par:
            v, x = r.choice(self.par)
            i = r.randint(0, 1)
            t, f = self.expr()
            self.put(f'{v}.{"ab"[i]} = {t};')
            x[i] = f
        elif k == 'cset' and self.cel:
            v, x = r.choice(self.cel)
            t, f = self.expr()
            self.put(f'set({v}, {t});')
            x[0] = f
        elif k == 'call':
            t, f = self.expr()
            self.put(r.choice([f'println(ap({t}, {a}));', f'println(({t})({a}));', f'{{ let z = {t}; println(z({a})); }}']))
            self.out.append(f(a))
        elif k == 'lcall' and self.lst:
            v, x = r.choice(self.lst)
            if r.random() < .5:
                self.put(f'println(hd(&{v}, {a}));')
                self.out.append(x[0](a) if x else 0)
            else:
                self.put(f'println(all(&{v}, {a}));')
                y = a
                for f in x:
                    y = f(y)
                self.out.append(y)
        elif k == 'cons' and self.lst:
            i = r.randrange(len(self.lst))
            v, x = self.lst[i]
            t, f = self.expr()
            w = self.nm('l')
            self.put(r.choice([f'let {w} = Cons({t}, {v});', f'let {w} = wl({t}, {v});']))
            self.lst[i] = (w, [f] + x)
        elif k in ('rev', 'map') and self.lst:
            i = r.randrange(len(self.lst))
            v, x = self.lst[i]
            w = self.nm('l')
            if k == 'rev':
                self.put(f'let {w} = rev({v}, Nil);')
                self.lst[i] = (w, x[::-1])
            else:
                self.put(f'let {w} = map({v}, {a});')
                self.lst[i] = (w, [(lambda f: lambda y: f(y) + a)(f) for f in x])
        elif k == 'rep' and self.rec:
            v, x = r.choice(self.rec)
            t, f = self.expr()
            w = self.nm('g')
            self.put(f'let {w} = replace({v}.f, {t});')
            self.clo.append((w, x[0]))
            x[0] = f
        elif k == 'copy' and self.rec + self.lst:
            v, x = r.choice(self.rec + self.lst)
            w = self.nm('r' if v[0] == 'r' else 'l')
            self.put(f'let {w} = copy(&{v});')
            (self.rec if v[0] == 'r' else self.lst).append((w, list(x)))
        elif k == 'eat' and self.rec and depth == 0:
            v, x = self.rec.pop(r.randrange(len(self.rec)))
            self.put(f'println(eat({v}));')
            self.out.append(x[0](x[1]))
        elif k == 'drop' and self.rec + self.par and depth == 0:
            l = r.choice([l for l in (self.rec, self.par) if l])
            v, x = l.pop(r.randrange(len(l)))
            self.put(f'drop({v});')
        elif k == 'match' and self.rec and depth == 0:
            v, x = self.rec.pop(r.randrange(len(self.rec)))
            w = self.nm('g')
            self.put(f'let {w} = match {v} {{ R(f, n1) => f }};')
            self.clo.append((w, x[0]))
        elif k == 'mlist' and self.lst and depth == 0:
            i = r.randrange(len(self.lst))
            v, x = self.lst[i]
            if len(x) < 2 or r.random() < .5:
                self.put(f'println(match &{v} {{ Nil => 0, Cons(h, t) => {{ let q = h; q({a}) }} }});')
                self.out.append(x[0](a) if x else 0)
            else:
                del self.lst[i]
                self.put(f'println(match {v} {{ Nil => 0, Cons(h, t) => h(hd(t, {a})) }});')
                self.out.append(x[0](x[1](a)))
        elif k == 'chg' and self.rec:
            v, x = r.choice(self.rec)
            self.put(f'chg(&mut {v}, {a});')
            x[0] = lambda y: y + a
        elif k == 'loop' and self.rec:
            v, x = r.choice(self.rec)
            i = self.nm('i')
            q = self.nm('q')
            f0 = x[0]
            self.put(f'let {i} = 0; while {i} < 3 {{ let {q} = {v}.f; {v}.f = |k| {q}(k) + {i}; {i} = {i} + 1; }}' if r.random() < .0 else
                     f'let {i} = 0; while {i} < 3 {{ let {q} = {v}.f; {v}.f = on({q}); {i} = {i} + 1; }}')
            x[0] = lambda y: f0(y) + 3
        elif k == 'alias' and self.clo:
            v, f = r.choice(self.clo)
            w = self.nm('g')
            self.put(f'let {w} = {v};')
            self.clo.append((w, f))
        elif k == 'if' and self.rec and depth == 0:
            v, x = r.choice(self.rec)
            t, f = self.expr(0)
            s = r.randint(0, 1)
            self.put(f'if n > {s} {{ {v}.f = {t}; 0 }} else {{ 0 }};')
            if not s:
                x[0] = f

    def program(self, tasks):
        m = self.r.randint(4, 14)
        for i in range(m):
            self.stmt()
        for l in (self.rec, self.par, self.cel, self.clo):
            for v, x in l:
                if self.r.random() < .5 or self.all:
                    t, f = (v, x) if l is self.clo else (f'get({v})', x[0]) if l is self.cel else (f'({v}.{"f" if l is self.rec else "a"})', x[0])
                    self.put(f'println({t}(2));')
                    self.out.append(f(2))
                if self.all and l is self.par:
                    self.put(f'println(({v}.b)(3));')
                    self.out.append(x[1](3))
        for v, x in self.lst if self.all else []:
            y = 1
            for f in x:
                y = f(y)
            self.put(f'println(all(&{v}, 1));')
            self.out.append(y)
        body = '\n  '.join(self.src)
        main = 'go(1); go(1);' if not tasks else 'scope { spawn { go(1); } spawn { go(1); } spawn { go(1); } };'
        return HEAD + (USED if self.used else '') + f'fn go(n) {{\n  {body}\n  0 }}\nfn main() {{ {main} println(0); 0 }}\n', self.out * (3 if tasks else 2) + [0, 0]


def run(a, out, i):
    f = os.path.join(out, f'p{i}')
    text, want = Gen(random.Random(a.seed * 100003 + i), a.call_all, a.made, a.used, a.turns, a.plain).program(a.tasks)
    if a.names:
        h, g = text.split('\nfn go(')
        for v, w in zip(re.findall(r'let (g\d+) =', g), 'fab'):
            g = re.sub(rf'\b{v}\b', w, g)
        text = f'{h}\nfn go({g}'
    with open(f + '.own', 'w') as h:
        h.write(text)
    want = [str(x) for x in want]

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, errors='replace', env={**os.environ, **env}, timeout=120)
    b = sh([a.langwb, 'build', f + '.own', '-o', f + '.bin'])
    if b.returncode or 'error:' in b.stderr:
        m = re.search(r'error: (.*)', b.stderr)
        w = m[1] if m else 'no message'
        # (A rule: a borrow, or a value moved.)
        return i, ('refused' if '(rule' in w or 'needs an owned value' in w else 'BAD: not compiled: ' + re.sub(r"'[^']*'|\d+", '_', w)[:90]), 0

    def look(r, want, order):
        got = r.stdout.split()
        if r.returncode:
            return 'BAD: crashed'
        if (got if order else sorted(got)) != (want if order else sorted(want)):
            return 'BAD: wrong output'
        return 'BAD: freed twice' if 'freed_twice' in r.stderr else ''
    env = {'LANGWB_FREE_SCRIBBLE': '1', 'LANGWB_ALLOC_STATS': '1'}
    r = sh([f + '.bin'], **env)
    left = sum(int(x) for x in re.findall(r'^alloc (?:record|string|partial) .*not_freed=(\d+)', r.stderr, re.M))
    w = look(r, want, True)
    if not w and a.tasks:
        t = sh([a.langwb, 'build', f + '.own', '-o', f + '.thr'], OWN_THREADS='1')
        if t.returncode:
            return i, 'BAD: not compiled with threads', left
        for _ in range(5):
            w = w or look(sh([f + '.thr'], **env), want, False)
        w = w and w + ' (threads)'
    return i, w or ('right' if not left else 'BAD: leaks' if a.no_leaks else 'leaks'), left


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=40)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--no-leaks', action='store_true', help='a leak is an error')
    ap.add_argument('--call-all', action='store_true')
    ap.add_argument('--made', action='store_true', help='read some out of records made there')
    ap.add_argument('--used', action='store_true', help='functions that call a closure, then drop or store it')
    ap.add_argument('--turns', action='store_true', help='as --used, and variables given other closures')
    ap.add_argument('--plain', action='store_true', help='some closures capture nothing')
    ap.add_argument('--names', action='store_true', help='some variables are named as fields are')
    ap.add_argument('--tasks', action='store_true', help='in tasks, with threads and without')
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
    raise SystemExit(any(x.startswith('BAD') for x in found))


if __name__ == '__main__':
    main()
