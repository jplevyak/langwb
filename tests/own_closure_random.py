#!/usr/bin/env python3
"""Random Own programs whose closures assign, read or take one variable `l`,
which holds a value with a `drop` (FV-21, 23 to 26).

    tests/own_closure_random.py --langwb ./langwb --seed 1 --programs 60

Beside each program the generator keeps what `l` holds and what is printed.
`l` is moved, dropped and assigned, here and by closures and local `fn`s:
called or not, in loops, one calling another, given to a call with a borrow of
`l`, or while a borrow is held. Own may refuse a program (for a borrow or a
move; `refused`), and must refuse one that assigns `l` while a closure that took
it is still to be called. One it takes must print what the generator says, with
freed memory overwritten (`LANGWB_FREE_SCRIBBLE=1`), free everything once, and,
for one in four, pass the oracle (`OWN_ORACLE=1`).
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor

HEAD = '''#lang own
type File = File(k);
drop File(k) { println(100 + k) }
fn ap(f, k) { f(k) }
fn eat(x) { println(x.k); drop(x); 0 }
fn before(f, a, k) { f(k); println(a.k); 0 }
fn after(a, f, k) { f(k); println(a.k); 0 }
'''
# What a refusal may be for; any other error is a failure.
REFUSED = ['(rule ', ' was dropped at ', ' was moved into ', ' was used up by a call', ' is moved on this path but not on the other', ' a value of its own: it borrows ']
BORROWS = REFUSED[-1]
TAKEN = 'a closure took it, and would find the new value'


class Gen:
    def __init__(self, rng):
        self.r, self.out, self.src, self.n = rng, [], [], 20
        self.held, self.others, self.must_refuse = 9, [], False

    def new(self):
        self.n += 1
        return self.n

    def drop(self):
        if self.held is not None:
            self.out.append(100 + self.held)
        self.held = None

    def put(self, v):
        self.drop()
        self.held = v

    def show(self, v):
        self.out.append(v)

    def closure(self, how, name, body):
        return (f'let {name} = |k| {{ {body} 0 }};' if how == 'let' else f'fn {name}(k) {{ {body} 0 }}')

    # A closure's body that assigns `l`: (text, what it does given k, whether
    # it reads `l` first).
    def body(self, depth):
        r, put = self.r, self.put
        kind = r.choice(['set', 'set', 'twice', 'moved', 'read', 'if', 'nest', 'loop'] if depth < 2 else ['set', 'twice'])
        if kind == 'set':
            return 'l = File(k);', put, False
        if kind == 'twice':
            return 'l = File(k); l = File(k + 40);', lambda k: (put(k), put(k + 40)), False
        if kind == 'moved':
            return 'l = File(k); drop(l); l = File(k + 40);', lambda k: (put(k), self.drop(), put(k + 40)), False
        if kind == 'read':
            return 'println(l.k); l = File(k);', lambda k: (self.show(self.held), put(k)), True
        if kind == 'if':
            c = r.randint(20, 30)
            return f'if k > {c} {{ l = File(k); 0 }} else {{ 0 }};', lambda k: put(k) if k > c else None, False
        if kind == 'loop':
            return 'let j = 0; while j < 2 { l = File(k + j); j = j + 1; }', lambda k: (put(k), put(k + 1)), False
        text, run, reads = self.body(depth + 1)
        how, name = r.choice(['let', 'fn', 'ap']), f'h{self.new()}'
        if how == 'ap':
            return f'ap(|k| {{ {text} 0 }}, k);', run, reads
        return f'{self.closure(how, name, text)} {name}(k);', run, reads

    # The same, or one that only reads `l`, or doesn't name it.
    def any_body(self):
        return self.r.choice([self.body(0)[:2], ('println(3);', lambda k: self.show(3)),
                              ('println(k);', self.show), ('println(l.k);', lambda k: self.show(self.held))])

    def step(self):
        r, src = self.r, self.src
        kind = r.choice(['move', 'move', 'call', 'call', 'call', 'set', 'move_if', 'loop', 'read', 'borrow', 'borrow',
                         'arg', 'take', 'take', 'other'] + (['late'] if r.random() < .7 else []))
        if self.held is None and kind in ('move', 'move_if', 'read', 'borrow', 'arg', 'take', 'late'):
            kind = 'call'
        if kind == 'move':
            if r.random() < .5:
                src.append('drop(l);')
            else:
                src.append('eat(l);')
                self.show(self.held)
            self.drop()
        elif kind == 'read':
            src.append('println(l.k);')
            self.show(self.held)
        elif kind == 'set':
            v = self.new()
            src.append(f'l = File({v});')
            self.put(v)
        elif kind == 'move_if':
            yes = r.random() < .5
            src.append(f'if one == {1 if yes else 2} {{ drop(l); 0 }} else {{ 0 }};')
            if yes:
                self.drop()
        elif kind == 'other':
            v = self.new()
            src.append(f'let o{v} = File({v});')
            self.others.append(v)
        elif kind == 'loop':
            text, run, reads = self.body(1)
            if reads and self.held is None:
                return
            name, turns, first = f'g{self.new()}', r.randint(1, 3), self.new()
            self.n += 4
            made, inside = self.closure('let', name, text), r.random() < .5
            src.append(f'{"" if inside else made} let i = 0; while i < {turns} '
                       f'{{ {made if inside else ""} {name}({first} + i); i = i + 1; }}')
            for i in range(turns):
                run(first + i)
        elif kind == 'borrow':  # held while a closure runs
            text, run = self.any_body()
            name, ref, v = f'g{self.new()}', f'r{self.new()}', self.new()
            made = self.closure(r.choice(['let', 'fn']), name, text)
            if r.random() < .4:
                outer = f'h{self.new()}'
                made += ' ' + self.closure(r.choice(['let', 'fn']), outer, f'{name}(k);')
                name = outer
            parts, old = [made, f'let {ref} = &l;'], self.held
            r.shuffle(parts)
            src.append(f'{" ".join(parts)} {name}({v}); println({ref}.k);')
            run(v)
            self.show(old)
        elif kind == 'arg':  # a closure and a borrow in one call
            text, run = self.any_body()
            v, old, lent = self.new(), self.held, r.choice(['&l', 'l'])
            src.append(f'before(|k| {{ {text} 0 }}, {lent}, {v});' if r.random() < .5
                       else f'after({lent}, |k| {{ {text} 0 }}, {v});')
            run(v)
            self.show(old)
        elif kind == 'take':  # (one never called takes nothing)
            name = f't{self.new()}'
            src.append(self.closure(r.choice(['let', 'fn']), name, 'println(k); drop(l);'))
            if r.random() < .6:
                v = self.new()
                src.append(f'{name}({v});')
                self.show(v)
                self.drop()
        elif kind == 'late':
            name, v = f't{self.new()}', self.new()
            src.append(self.closure(r.choice(['let', 'fn']), name, 'println(l.k); drop(l);') + f' l = File({v}); {name}(1);')
            self.must_refuse = True
        else:
            text, run, reads = self.body(0)
            if reads and self.held is None:
                return
            name, how = f'g{self.new()}', r.choice(['let', 'let', 'fn', 'ap'])
            if how == 'ap':
                v = self.new()
                src.append(f'ap(|k| {{ {text} 0 }}, {v});')
                run(v)
                return
            src.append(self.closure(how, name, text))
            for _ in range(r.randint(0, 2)):
                v = self.new()
                src.append(f'{name}({v});')
                run(v)

    # (text, what it prints, whether Own must refuse it)
    def program(self):
        param = self.r.random() < .3
        for _ in range(self.r.randint(2, 6)):
            self.step()
        for v in reversed(self.others):
            self.show(100 + v)
        self.drop()
        body = '\n  '.join(self.src)
        text = (f'fn f(p, one) {{\n  let l = p;\n  {body}\n  0 }}\nfn main() {{ f(File(9), 1); 0 }}\n' if param
                else f'fn main() {{\n  let one = 1;\n  let l = File(9);\n  {body}\n  0 }}\n')
        return HEAD + text, [str(v) for v in self.out + [0]], self.must_refuse


def run(lw, out, seed, i):
    f = os.path.join(out, f'p{i}')
    text, want, must_refuse = Gen(random.Random(seed * 100003 + i)).program()
    with open(f + '.own', 'w') as h:
        h.write(text)

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, errors='replace', env={**os.environ, **env}, timeout=400)
    b = sh([lw, 'build', f + '.own', '-o', f + '.bin'])
    if b.returncode or 'error:' in b.stderr:
        errors = [x for x in b.stderr.split('\n') if 'error:' in x]
        # (`let l = p` borrows a parameter that is only read: assigning `l` is an error, and
        # so is each place that gives `l` away.)
        borrows = any(BORROWS in x for x in errors)
        if errors and all(any(w in x for w in REFUSED + [TAKEN] + [' an owned value, not a borrow'] * borrows) for x in errors):
            return i, 'refused'
        return i, 'BAD: not compiled'
    if must_refuse:
        return i, 'BAD: not refused'
    r = sh([f + '.bin'], LANGWB_FREE_SCRIBBLE='1', LANGWB_ALLOC_STATS='1')
    if r.returncode:
        return i, 'BAD: crashed'
    if r.stdout.split() != want:
        return i, 'BAD: wrong output'
    if 'freed_twice' in r.stderr:
        return i, 'BAD: freed twice'
    if any(x.startswith(('alloc record ', 'alloc string ', 'alloc partial ')) and 'not_freed=0' not in x for x in r.stderr.split('\n')):
        return i, 'BAD: not freed'
    if i % 4 == 0 and sh([lw, f + '.own'], OWN_ORACLE='1').stdout.split() != want:
        return i, 'BAD: the oracle'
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
