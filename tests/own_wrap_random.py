#!/usr/bin/env python3
"""Random Own programs that wrap closures in closures (FV-95, FV-96, FV-97).

    tests/own_wrap_random.py --langwb ./langwb --seed 1 --programs 40 [--mixed | --small]

Closures of a few functions are wrapped in one another, kept in records and
lists, and called. What each program should print comes from the same program
written in Python, not from Own: it must print that and free nothing twice, or
be refused by Own's checker (how many were is printed). `--mixed` also keeps
them in fields that hold a record elsewhere; `--small` writes short programs of
such fields.
"""
import argparse
import os
import random
import subprocess
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
type List = Nil | Cons(head, tail);
type R = R(f, n);
type P = P(a, b);
fn mk(n) { |k| k + n }
fn mm(n) { |k| k * n }
fn on(f) { |k| f(k) + 1 }
fn tw(f) { |k| f(k) * 2 }
fn cm(f, g) { |k| f(g(k)) }
fn id(f) { f }
fn ap(f, k) { f(k) }
fn all(l, k) { match l { Nil => k, Cons(h, t) => all(t, h(k)) } }
'''


def _all(fs, k):
    for f in fs:
        k = f(k)
    return k


# The same functions in Python. A record variable is a list of its one field.
MODEL = {
    'mk': lambda n: lambda k: k + n,
    'mm': lambda n: lambda k: k * n,
    'on': lambda f: lambda k: f(k) + 1,
    'tw': lambda f: lambda k: f(k) * 2,
    'cm': lambda f, g: lambda k: f(g(k)),
    'id': lambda f: f,
    'all': _all,
}


def program(r, mixed, small):
    """The lines of `go(n)`, in Own and in Python."""
    own, py, recs = [], [], []

    def expr(d=0):
        """A closure, in both."""
        if small:
            c = r.choice([0, 2, 7, 8]) if d < 2 else 0
        else:
            c = r.randrange(9) if d < 3 else 0
        if c < 2 or (c < 4 and not recs):
            e = f"{'mk' if small else r.choice(['mk', 'mm'])}(n + {r.randint(1, 4)})"
            return e, e
        if c < 4:
            v = r.choice(recs)
            return f'{v}.f', f'{v}[0]'
        x, px = expr(d + 1)
        if c < 7:
            w = r.choice(['on', 'tw', 'id'])
            return f'{w}({x})', f'{w}({px})'
        z = r.randrange(5) if small else r.randrange(8) if mixed else 9
        if z < 2:
            return f'P({x}, {d}).a', px
        if z < 4:
            return f'P(R({x}, {d}), 1).a.f', px
        if z == 4:
            return f'copy(&P(R({x}, {d}), 1)).a.f', px
        y, py = expr(d + 1)
        return f'cm({x}, {y})', f'cm({px}, {py})'

    for i in range(r.randint(2, 3) if small else r.randint(4, 8)):
        what = 'call' if small else r.choice(['rec', 'rec', 'set', 'set', 'loop', 'loop', 'loop', 'see', 'call', 'list']) if recs else 'rec'
        k = r.randrange(5)
        if what == 'see':
            v = r.choice(recs)
            own.append(f'println(({v}.f)({k}));')
            py.append(f'out.append({v}[0]({k}))')
        elif what == 'loop':
            v, w, t = r.choice(recs), r.choice(['on', 'tw']), r.randint(1, 4)
            own.append(f'let i{i} = 0; while i{i} < {t} {{ let q{i} = {v}.f; {v}.f = {w}(q{i}); i{i} = i{i} + 1; }}')
            py.append(f'for _ in range({t}): {v}[0] = {w}({v}[0])')
        else:
            x, px = expr()
            if what == 'rec':
                own.append(f'let r{i} = R({x}, {i});')
                py.append(f'r{i} = [{px}]')
                recs.append(f'r{i}')
            elif what == 'set':
                v = r.choice(recs)
                own.append(f'{v}.f = {x};')
                py.append(f'{v}[0] = {px}')
            elif what == 'list':
                y, py2 = expr()
                own.append(f'let l{i} = Cons({x}, Cons({y}, Nil)); println(all(&l{i}, {k}));')
                py.append(f'out.append(all([{px}, {py2}], {k}))')
            else:
                if (mixed or small) and r.random() < .6:
                    own.append(f'let p{i} = P({x}, 1); println((p{i}.a)({k}));')
                else:
                    own.append(f'println(ap({x}, {k}));')
                py.append(f'out.append(({px})({k}))')
    if recs:
        own.append(f'println(({recs[-1]}.f)(2));')
        py.append(f'out.append({recs[-1]}[0](2))')
    return own, py


def expected(py):
    out = []
    for n in (0, 1):
        exec('\n'.join(py), {**MODEL, 'n': n, 'out': out})
    return ' '.join(map(str, out + [0, 0]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=40)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--mixed', action='store_true')
    ap.add_argument('--small', action='store_true')
    ap.add_argument('--keep', help='a directory for the programs that fail')
    a = ap.parse_args()
    langwb = os.path.abspath(a.langwb)

    with tempfile.TemporaryDirectory() as tmp:
        def one(i):
            own, py = program(random.Random(a.seed * 1000 + i), a.mixed, a.small)
            src = HEAD + 'fn go(n) {\n  ' + '\n  '.join(own) + '\n  0 }\nfn main() { go(0); go(1); println(0); 0 }\n'
            f = os.path.join(tmp, f'w{i}.own')
            exe = f + '.x'
            with open(f, 'w') as h:
                h.write(src)
            want = expected(py)
            try:
                b = subprocess.run([langwb, 'build', f, '-o', exe], capture_output=True, text=True, timeout=120)
                if b.returncode or not os.path.exists(exe):
                    msg = b.stderr + b.stdout
                    if 'error:' in msg and 'codegen:' not in msg:
                        return i, 'refused', '', src
                    return i, 'not built', (msg.strip().splitlines() or ['no message'])[-1], src
                q = subprocess.run([exe], capture_output=True, text=True, timeout=60,
                                   env={**os.environ, 'LANGWB_FREE_SCRIBBLE': '1', 'LANGWB_ALLOC_STATS': '1'})
            except subprocess.TimeoutExpired:
                return i, 'timeout', '', src
            got = ' '.join(q.stdout.split())
            if q.returncode:
                return i, 'crash', f'exit {q.returncode}', src
            if 'freed_twice' in q.stderr:
                return i, 'freed twice', '', src
            if got != want:
                return i, 'wrong', f'expected {want}, got {got}', src
            return i, 'right', '', src

        with ThreadPoolExecutor(a.jobs) as ex:
            res = list(ex.map(one, range(a.programs)))
    bad = [x for x in res if x[1] not in ('right', 'refused')]
    for i, kind, why, src in bad:
        print(f'program {i}: {kind}: {why}')
        if a.keep:
            os.makedirs(a.keep, exist_ok=True)
            with open(os.path.join(a.keep, f'wrap_{a.seed}_{i}.own'), 'w') as h:
                h.write(src)
        elif i == bad[0][0]:
            print(src)
    print(', '.join(f'{n} {k}' for k, n in Counter(x[1] for x in res).items()))
    # All of them refused would check nothing.
    return 1 if bad or not any(x[1] == 'right' for x in res) else 0


if __name__ == '__main__':
    raise SystemExit(main())
