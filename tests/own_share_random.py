#!/usr/bin/env python3
"""Random Own programs of plain values (no `drop`) that closures keep, share
and outlive (MU-35, MU-36).

    tests/own_share_random.py --langwb ./langwb --seed 1 --programs 60

Such values are shared by counting them, and freed. Each program is built and
run with freed memory overwritten (`LANGWB_FREE_SCRIBBLE=1`): its output must
be what it is when nothing is freed (`OWN_FREE=0`), nothing may be freed
twice, and every record and closure must be freed.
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


def prog(rng):
    k=[0]
    def nm(p): k[0]+=1; return f'{p}{k[0]}'
    def show(v,t): return f'println({v}.id);' if t=='B' else f'println({v}.f.id);'
    def clo(vals,cl):
        b=''
        for v,t in vals:
            if rng.random()<.7: b+=show(v,t)+' '
            b+=rng.choice([f'drop({v}); ',f'let {nm("z")} = H({v}); ',f'drop({v}); '])
        for c in cl: b+=rng.choice([f'{c}(); ',f'{c}(); ',f'drop({c}); '])
        return '|| { '+b+f'{k[0]} }}'
    def body(ret):
        s='';vals=[];clos=[]
        for _ in range(rng.randint(1,3)):
            v=nm('v');
            if vals and rng.random()<.3: o=rng.choice(vals)
            else: o=None
            if o and o[1]=='B': s+=f'let {v} = H({o[0]}); '; vals.append((v,'H'))
            else: s+=f'let {v} = Bx(i + {rng.randint(1,9)}); '; vals.append((v,'B'))
        for _ in range(rng.randint(1,3)):
            g=nm('g'); vs=rng.sample(vals,rng.randint(1,min(2,len(vals)))); cs=[clos.pop()] if clos and rng.random()<.3 else []
            r=rng.random()
            if r<.2: s+=f'let {g} = if i > {rng.randint(0,1)} {{ {clo(vs,[])} }} else {{ {clo(vs,[])} }}; '; clos+=cs
            else: s+=f'let {g} = {clo(vs,cs)}; '
            if rng.random()<.25: h=nm('h'); s+=f'let {h} = {g}; '; g=h
            clos.append(g)
            if rng.random()<.6: x=rng.choice(vals); s+=show(*x)+' '
        keep=clos.pop(rng.randrange(len(clos))) if ret else None
        for g in clos:
            r=rng.random()
            if r<.25: s+=f'{g}(); '
            elif r<.55: s+=f'if i > {rng.randint(0,1)} {{ {g}(); 0 }} else {{ 0 }}; '
            elif r<.65: s+=f'if i > 0 {{ {g}(); 0 }} else {{ drop({g}); 0 }}; '
            elif r<.75: s+=f'ap({g}, i); '
            elif r<.85: c=nm('c'); s+=f'let {c} = K({g}); match {c} {{ K(q) => if i > 0 {{ q(); 0 }} else {{ 0 }} }}; '
        if rng.random()<.5: s+=show(*rng.choice(vals))+' '
        return s,keep
    a,g=body(True); b,_=body(False)
    use=rng.choice(['h(); ','if i > 0 { h(); 0 } else { 0 }; ','','let w = Bx(77); h(); println(w.id); '])
    return ('#lang own\ntype Bx = Bx(id);\ntype H = H(f);\ntype K = K(f);\nfn ap(k, c) { if c > 0 { k(); 0 } else { 0 } }\n'
      f'fn mk(i) {{ {a}{g} }}\nfn two(i) {{ {b}0 }}\nfn main() {{ let i = 0; while i < 3 {{ let h = mk(i); {use}two(i); i = i + 1; }}; 0 }}\n')

def run(lw, out, seed, i):
    f = os.path.join(out, f'p{i}')
    text = prog(random.Random(seed * 100003 + i))
    with open(f + '.own', 'w') as h:
        h.write(text)

    def sh(cmd, **env):
        return subprocess.run(cmd, capture_output=True, text=True, env={**os.environ, **env}, timeout=120)
    b = sh([lw, 'build', f + '.own', '-o', f + '.bin'])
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
    if any(re.match(r'alloc (record|partial) ', x) and 'not_freed=0' not in x for x in r.stderr.split('\n')):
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
        print(f'{x}: {len(l)}' + ('' if x == 'right' else f'  {l[:12]}'))
    return 1 if any(x.startswith('BAD') for x in found) else 0


if __name__ == '__main__':
    sys.exit(main())
