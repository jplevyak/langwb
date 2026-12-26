#!/usr/bin/env python3
"""Random programs of variables, assignments and closures (Step 22, MU-23).

usage: tests/closure_random.py [--seed N] [--programs N] [--jobs N]
                               [--langwb PATH] [--keep DIR]

Each MLite program mixes `var`, `:=`, `val f = fn ...`, `if`, `while` and
`println`. The generator builds, beside the text, a function that runs it, in
which a closure shares every variable it names. The compiler boxes only the
variables that need it, and must print the same. (Found MU-24 and MU-25 too.)
Exits 1 if a program fails or prints something else.
"""
import argparse, os, random, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor


# `num`, `lam` and `block` give (text, run), `run(env)` with `env` a map from
# a name to a one-element list; env["#"] is what was printed.
class G:
    def __init__(s,r): s.r=r; s.n=0
    def nm(s,p): s.n+=1; return f'{p}{s.n}'
    # expr -> (text, eval(env)); env: dict name->[value]; functions are python callables
    def num(s,vs,fs,d,asg=True):
        r=s.r; x=r.random()
        if d<=0 or x<0.3:
            if vs and r.random()<0.75:
                v=r.choice(vs); return v,lambda e:e[v][0]
            k=r.randrange(10); return str(k),lambda e:k
        if x<0.55:
            o=r.choice('+-'); a,ea=s.num(vs,fs,d-1); b,eb=s.num(vs,fs,d-1)
            def ev(e): p=ea(e); q=eb(e); return p+q if o=='+' else p-q
            return f'({a} {o} {b})',ev
        if x<0.7 and fs:
            f=r.choice(fs); a,ea=s.num(vs,fs,d-1); return f'{f}({a})',lambda e:(lambda g,v:g(v))(e[f][0],ea(e))
        if x<0.8:
            c,ec=s.cond(vs,fs); a,ea=s.num(vs,fs,d-1); b,eb=s.num(vs,fs,d-1)
            return f'(if {c} then {a} else {b})',lambda e: ea(e) if ec(e) else eb(e)
        if x<0.9 and vs and fs is not None:
            v=r.choice(vs); a,ea=s.num(vs,fs,d-1)
            def ev(e): e[v][0]=ea(e); return e[v][0]
            return f'(do {v} := {a}; {v} end)',ev
        if x<0.95:
            a,ea=s.num(vs,fs,d-1); b,eb=s.num(vs,fs,d-1)
            def ev(e): ea(e); q=eb(e); return q
            p=s.nm('p')
            return f'(let val {p} = {a} in {b} end)',ev
        v,ev,_=s.lam(vs,fs,d-1); a,ea=s.num(vs,fs,d-1)
        g=s.nm('g')
        return f'(let val {g} = {v} in {g}({a}) end)',lambda e:(lambda f,x:f(x))(ev(e),ea(e))
    def cond(s,vs,fs):
        a,ea=s.num(vs,fs,1); k=s.r.randrange(-3,12); return f'{a} < {k}',lambda e:ea(e)<k
    def lam(s,vs,fs,d):
        p=s.nm('a')
        if s.r.random()<0.5: b,eb=s.num(vs+[p],fs,d)
        else: b,eb=s.block(vs+[p],list(fs),d-1);
        def ev(e):
            def call(v): e2=dict(e); e2[p]=[v]; return eb(e2)
            return call
        return f'fn ({p}) => {b}',ev,p
    def block(s,vs,fs,d,size=None):
        r=s.r; vs=list(vs); fs=list(fs); T=[]; E=[];
        for _ in range(size or r.randrange(1,5)):
            x=r.random()
            if x<0.25 or not vs:
                v=s.nm('v'); a,ea=s.num(vs,fs,d); T.append(f'var {v} = {a}');
                E.append(lambda e,v=v,ea=ea:e.__setitem__(v,[ea(e)])); vs.append(v)
            elif x<0.5:
                v=r.choice(vs); a,ea=s.num(vs,fs,d); T.append(f'{v} := {a}')
                E.append(lambda e,v=v,ea=ea:e[v].__setitem__(0,ea(e)))
            elif x<0.68:
                f=s.nm('f'); a,ea,_=s.lam(vs,fs,d); T.append(f'val {f} = {a}')
                E.append(lambda e,f=f,ea=ea:e.__setitem__(f,[ea(e)])); fs.append(f)
            elif x<0.82 and d>0:
                c,ec=s.cond(vs,fs); a,ea=s.block(vs,fs,d-1); b,eb=s.block(vs,fs,d-1)
                T.append(f'if {c} then {a} else {b}'); E.append(lambda e,ec=ec,ea=ea,eb=eb:ea(dict(e)) if ec(e) else eb(dict(e)))
            elif x<0.93 and d>0:
                i=s.nm('i'); k=r.randrange(1,4); b,eb=s.block(vs,fs,d-1)
                T.append(f'var {i} = 0'); T.append(f'while {i} < {k} do {b}; {i} := {i} + 1 end')
                def loop(e,i=i,k=k,eb=eb):
                    e[i]=[0]
                    while e[i][0]<k: eb(dict(e)); e[i][0]+=1
                E.append(loop)
            else:
                a,ea=s.num(vs,fs,d); T.append(f'println({a})'); E.append(lambda e,ea=ea:e['#'].append(ea(e)))
        a,ea=s.num(vs,fs,d)
        def ev(e):
            e=dict(e)
            for q in E: q(e)
            return ea(e)
        mode=r.random();
        names=[t.split(' ',2)[1] for t in T if t.startswith('val f')]
        if mode<0.35 and not any(re.search(r'\b'+n+r'\b',t.split('=',1)[1]) for n in names for t in T if t.startswith('var')) and not any(re.search(r'\b'+t.split(' ',2)[1]+r'\b',u) for k,t in enumerate(T) if t.startswith('val f') for u in T[:k]):
            def ev2(e):
                e=dict(e)
                for t in T:
                    if t.startswith('var'): e[t.split(' ',2)[1]]=[0]
                order=[k for k,t in enumerate(T) if t.startswith('var')]+[k for k,t in enumerate(T) if t.startswith('val f')]+[k for k,t in enumerate(T) if not t.startswith(('var','val f'))]
                for k in order: EE[k](e)
                return ea(e)
            EE=s.pair(T,E)
            return 'do '+'; '.join(T+[a])+' end',ev2
        return s.nest(T,a),ev
    def pair(s,T,E):
        out=[];k=0
        for t in T:
            if t.startswith('var i'): out.append(lambda e:None)
            else: out.append(E[k]); k+=1
        return out
    def nest(s,T,a):
        out='do ';end=' end'
        for t in T:
            if t.startswith('val') and s.r.random()<0.5: out+=f'let {t} in do '; end=' end end'+end
            elif t.startswith(('var','val')): out+=f'do {t}; '; end=' end'+end
            else: out+=t+'; '
        return out+a+end


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--programs", type=int, default=100)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--langwb", default="./langwb")
    ap.add_argument("--keep", help="write the programs that fail here")
    a = ap.parse_args()
    if a.keep: os.makedirs(a.keep, exist_ok=True)

    with tempfile.TemporaryDirectory() as tmp:
        def one(i):
            r, texts, want = random.Random(f"{a.seed}:{i}"), [], []
            for _ in range(6):
                text, run = G(r).block([], [], 2, r.randrange(3, 8))
                out = []
                v = run({"#": out})
                texts.append(f"println({text})"); want += out + [v]
            src = "#lang mlite\n" + ";\n".join(texts) + "\n"
            p = os.path.join(tmp, f"{i}.mlite")
            with open(p, "w") as f: f.write(src)
            try: q = subprocess.run([a.langwb, p], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
            except subprocess.TimeoutExpired: return i, "timed out", src
            if q.returncode != 0: return i, f"exit {q.returncode}: {q.stderr.strip()[-200:]}", src
            got = q.stdout.split()[:len(want)]
            bad = next((k for k, w in enumerate(want) if k >= len(got) or got[k] != str(w)), None)
            return i, None if bad is None else f"value {bad} is {got[bad] if bad < len(got) else 'missing'}, not {want[bad]}", src

        failed = 0
        with ThreadPoolExecutor(a.jobs) as ex:
            for i, why, src in ex.map(one, range(a.programs)):
                if why is None: continue
                failed += 1
                print(f"wrong: {a.seed}:{i}: {why}")
                if a.keep:
                    with open(os.path.join(a.keep, f"closure_{a.seed}_{i}.mlite"), "w") as f: f.write(src)
    print(f"right: {a.programs - failed}, wrong: {failed}")
    return 1 if failed else 0


if __name__ == "__main__": sys.exit(main())
