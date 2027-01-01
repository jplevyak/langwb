#!/usr/bin/env python3
"""Random Own programs whose functions are given a string in one call, a
number in another, and a record or a value with a `drop` in a third (FV-3,
FV-4).

    tests/own_mixed_random.py --langwb ./langwb --seed 1 --programs 60

A call lends a string, which is counted, and gives a record away, so code
given either has to do right by both. Each program is built and run with
freed memory overwritten (`LANGWB_FREE_SCRIBBLE=1`): its output must be what
it is when nothing is freed (`OWN_FREE=0`), nothing may be freed twice, and
every record and string must be freed.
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

SHAPES = ['same', 'ok', 'opt', 'pair', 'list', 'none']


def prog(rng):
    n = [0]
    fns = []  # (name, what it makes of its argument)

    def nm(p):
        n[0] += 1
        return f'{p}{n[0]}'

    def make(x, shape):
        return {'same': x, 'ok': f'Ok({x})', 'opt': f'Ok({x})', 'pair': rng.choice([f'P({x}, c)', f'P({x}, 7)']),
                'list': f'Cons({x}, Nil)', 'none': f'drop({x}); 0'}[shape]

    def body(x, shape, depth):
        """Statements that take `x` and end in a value of `shape`."""
        r = rng.random()
        if depth and r < .2:
            y = nm('y')
            return f'let {y} = {x}; ' + body(y, shape, depth - 1)
        if depth and r < .35:
            return f'peek({x}); ' + body(x, shape, depth - 1)
        if depth and r < .6:
            other = 'Failed' if shape == 'opt' and rng.random() < .6 else body(x, shape, depth - 1)
            a, b = body(x, shape, depth - 1), other
            if rng.random() < .5:
                a, b = b, a
            return f'if c > {rng.randint(0, 1)} {{ {a} }} else {{ {b} }}'
        if depth and r < .85:
            same = [f for f, s in fns if s == 'same']
            whole = [f for f, s in fns if s == shape]
            if whole and rng.random() < .5:
                return f'{rng.choice(whole)}({x}, c)'
            if same:
                y = nm('y')
                return f'let {y} = {rng.choice(same)}({x}, c); ' + body(y, shape, depth - 1)
        if depth and r < .92:
            y = nm('y')
            return f'let {y} = if c > 0 {{ {x} }} else {{ {x} }}; ' + body(y, shape, depth - 1)
        return make(x, shape)

    text = ''
    for _ in range(rng.randint(2, 4)):
        f, shape = nm('f'), rng.choice(['same', 'same'] + SHAPES)
        text += f'fn {f}(x, c) {{ {body("x", shape, 3)} }}\n'
        fns.append((f, shape))

    def show(v, kind):
        return f'println({v});' if kind in ('str', 'num') else f'println({v}.k);'

    def use(r, shape, kind):
        v = nm('v')
        if shape == 'same':
            return show(r, kind)
        if shape in ('ok', 'opt'):
            if shape == 'ok' and rng.random() < .4:
                return show(r + '.v', kind)
            return f'match {r} {{ Ok({v}) => {{ {show(v, kind)} 0 }}, Failed => 0 }};'
        if shape == 'pair':
            return show(r + '.a', kind) if rng.random() < .5 else f'match {r} {{ P({v}, w) => {{ {show(v, kind)} 0 }} }};'
        if shape == 'list':
            return f'match {r} {{ Nil => 0, Cons({v}, t) => {{ {show(v, kind)} 0 }} }};'
        return f'println({r});'

    main = ''
    calls = [(f, s, k) for f, s in fns for k in rng.sample(['str', 'str', 'num', 'rec', 'file'], 3)]
    rng.shuffle(calls)
    for f, shape, kind in calls:
        e = {'str': f'st({rng.randint(1, 99)} + i)', 'num': f'{rng.randint(1, 99)} + i',
             'rec': f'B({rng.randint(1, 99)} + i)', 'file': f'F({rng.randint(1, 99)} + i)'}[kind]
        r, after = nm('r'), ''
        if rng.random() < .6:
            a = nm('a')
            main += f'let {a} = {e}; '
            e = a
            if kind == 'str' and rng.random() < .5:
                after = f' println({a});'
        main += f'let {r} = {f}({e}, {rng.choice(["i", "i", "1"])}); println(st(0)); {use(r, shape, kind)}{after}\n  '
    return ('#lang own\ntype B = B(k);\ntype F = F(k);\ndrop F(k) { println(1000 + k) }\ntype P = P(a, b);\n'
            'type Res = Ok(v) | Failed;\ntype List = Nil | Cons(head, tail);\n'
            'fn st(k) { str_concat("string", int_to_str(k)) }\nfn peek(x) { 0 }\n' + text +
            f'fn main() {{ let i = 0; while i < 3 {{\n  {main}i = i + 1; }}; 0 }}\n')


def run(lw, out, seed, i):
    f = os.path.join(out, f'p{i}')
    text = prog(random.Random(seed * 100003 + i))
    with open(f + '.own', 'w') as h:
        h.write(text)

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, errors='replace', env={**os.environ, **env}, timeout=120)
    b = sh([lw, 'build', f + '.own', '-o', f + '.bin'])
    if "it is lent to this function, and its owner drops it" in b.stderr:
        return i, 'refused'  # (stricter than it need be, and says so)
    if b.returncode:
        return i, 'BAD: not compiled'
    r = sh([f + '.bin'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
    o = sh([lw, f + '.own'], OWN_FREE='0')
    if r.returncode:
        return i, 'BAD: crashed'
    if r.stdout != o.stdout:
        return i, 'BAD: wrong output'
    wrong = own_model.check(text, r.stdout)
    if wrong:
        return i, 'BAD: ' + wrong
    if 'freed_twice' in r.stderr:
        return i, 'BAD: freed twice'
    if any(re.match(r'alloc (record|string|partial) ', x) and 'not_freed=0' not in x for x in r.stderr.split('\n')):
        return i, 'BAD: not freed'
    return i, 'right'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', type=int, default=60)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--keep', help='a directory for the programs')
    a = ap.parse_args()
    found = defaultdict(list)
    with tempfile.TemporaryDirectory() as tmp:
        out = a.keep or tmp
        os.makedirs(out, exist_ok=True)
        with ThreadPoolExecutor(a.jobs) as ex:
            for i, x in ex.map(lambda i: run(a.langwb, out, a.seed, i), range(a.programs)):
                found[x].append(i)
    for x, l in sorted(found.items()):
        print(f'{x}: {len(l)}' + ('' if x in ('right', 'refused') else f'  {l[:12]}'))
    return 1 if any(x.startswith('BAD') for x in found) else 0


if __name__ == '__main__':
    sys.exit(main())
