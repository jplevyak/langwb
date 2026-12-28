#!/usr/bin/env python3
"""Random programs against Own's rule 13 (must-use values, Step 22 M3).

usage: tests/own_must_random.py [--seed N] [--programs N] [--jobs N]
                                [--langwb PATH] [--lang OWN.LANG] [--keep DIR] [-v]

Each program has a few random functions that make, move, hold and finish
`Tx` values, sometimes forgetting one. Nothing here decides which are right:
a value prints a line when it is made and another when it is finished, and
the program is run WITHOUT its `must` line, each function on every
combination of its conditions. A function is right if each value made was
finished exactly once, every time. That is compared with rule 13's errors
for the same program with the line (an error's line says which function).

  missed    accepted, and a value was forgotten (or finished twice): a bug
  oracle    accepted, and the oracle stops it or its output differs: a bug
  false     rejected, and no run forgot one: the rule is stricter than needed
  false, impossible branch
            the same, but accepted once the branches that can't run are cut:
            `if c1 > 0 { if c1 > 0 { .. } else { this } }`. The rule doesn't
            try to see that one condition repeats another
  false, loop that always runs
            the same, but accepted once each loop is written out as its two
            turns. The rule never assumes a loop runs, so a value that only a
            loop finishes may still be there after it
  broken    the compiler or the program failed in some other way: a bug

Exits 1 if anything is missed, broken or stopped by the oracle.
"""
import argparse, collections, os, random, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """#lang own
type Tx = Tx(id);
type Box = Box(v, w);
type List = Nil | Cons(head, tail);
type Opt = None | Some(x);
type Num = Num(id);
%s
fn commit(t) { println(t.id); drop(t); }
fn rollback(t) { println(0 - t.id); drop(t); }
fn mk(i) { println(1000000 + i); Tx(i) }
fn peek(t) { t.id }
fn id(t) { t }
"""
MUST = "must Tx by commit, rollback;"
MADE, READ, FN = 1000000, 5000000, 9000000


class Gen:
    """One random function `f<k>(b, c1, c2, c3)`, with helpers of its own."""

    def __init__(self, rng, k, forget, only=None):
        self.r, self.k, self.forget, self.only = rng, k, forget, only
        self.n = 0
        self.site = 0
        self.helpers = []
        self.loops = []
        self.kinds = set()

    def name(self, p):
        self.n += 1
        return f"{p}{self.k}_{self.n}"

    def slip(self, kind):
        if self.only:          # one mistake of this kind, and no other
            if kind != self.only or self.kinds or self.r.random() < 0.3: return False
            self.kinds.add(kind)
            return True
        if self.r.random() < self.forget:
            self.kinds.add(kind)
            return True
        return False

    # Types: 'T' (a Tx), 'I' (a number), ('B', a, b), ('O', a), ('L', a).
    def type(self, depth=2):
        x = self.r.random()
        if depth == 0 or x < 0.5: return "T"
        if x < 0.75:
            a, b = self.type(depth - 1), self.r.choice(["I", self.type(depth - 1)])
            return ("B", a, b) if self.r.random() < 0.6 else ("B", b, a)
        return (self.r.choice("OL"), self.type(depth - 1))

    def tx(self):
        self.site += 1
        i = " + ".join(["b", str(self.site)] + [f"{l} * 200" for l in self.loops])
        return f"mk({i})" if self.r.random() < 0.7 else f"id(mk({i}))"

    def make(self, t):
        if t == "T": return self.tx()
        if t == "I": return str(self.r.randrange(9))
        if t[0] == "B": return f"Box({self.make(t[1])}, {self.make(t[2])})"
        if t[0] == "O": return "None" if self.r.random() < 0.15 else f"Some({self.make(t[1])})"
        out = "Nil"
        for _ in range(self.r.randrange(3)): out = f"Cons({self.make(t[1])}, {out})"
        return out

    # Statements that finish `v`; now and then a part is forgotten.
    def finish(self, v, t, depth=0):
        r = self.r
        if t == "I": return [f"println({READ + 1} + {v});"] if r.random() < 0.3 else []
        if self.slip("forgotten"): return []
        if self.slip("drop") if self.only else r.random() < 0.03:
            self.kinds.add("drop")
            return [f"drop({v});"]
        if depth < 2 and r.random() < 0.2:
            h, p = self.name("h"), self.name("p")
            saved, self.loops = self.loops, []
            body = " ".join(self.finish(p, t, depth + 1)) if not self.slip("helper") else ""
            self.loops = saved
            self.helpers.append(f"fn {h}({p}) {{ {body} 0 }}")
            return [f"{h}({v});"]
        if t == "T": return [f"{r.choice(['commit', 'rollback'])}({v});"]
        if t[0] == "B":
            a, b = self.name("a"), self.name("a")
            body = self.finish(a, t[1], depth + 1) + self.finish(b, t[2], depth + 1)
            body = " ".join(body)
            pa = a if a in body or r.random() < 0.5 else "_"
            pb = b if b in body or r.random() < 0.5 else "_"
            return [f"match {v} {{ Box({pa}, {pb}) => {{ {body} 0 }} }};"]
        if t[0] == "O":
            a = self.name("a")
            body = " ".join(self.finish(a, t[1], depth + 1))
            return [f"match {v} {{ Some({a}) => {{ {body} 0 }}, None => 0 }};"]
        h, l, a, s = self.name("all"), self.name("l"), self.name("a"), self.name("s")
        body = " ".join(self.finish(a, t[1], depth + 1))
        rest = f"{h}({s})" if not self.slip("tail") else "0"
        self.helpers.append(f"fn {h}({l}) {{ match {l} {{ Nil => 0, Cons({a}, {s}) => {{ {body} {rest} }} }} }}")
        return [f"{h}({v});"]

    def cond(self): return f"c{self.r.randrange(1, 4)} > 0"

    # A block's statements. `env`: the live variables, name -> type; those
    # of `outer` are finished by whoever made them.
    def block(self, env, size, depth):
        r, out, mine = self.r, [], {}
        for _ in range(size):
            live = {**env, **mine}
            pick = lambda f=lambda t: True: (lambda c: r.choice(c) if c else None)([v for v, t in live.items() if f(t)])
            def gone(v): (mine if v in mine else env).pop(v)
            def new(t, e):
                v = self.name("v"); out.append(f"let {v} = {e};"); mine[v] = t; return v
            x, v = r.random(), pick()
            if v is None or x < 0.2:
                t = self.type(); new(t, self.make(t))
            elif x < 0.30:
                out += self.finish(v, live[v]); gone(v)
            elif x < 0.36:                                     # overwritten
                t = live[v]
                if not self.slip("overwritten"): out += self.finish(v, t)
                out.append(f"{v} = {self.make(t)};")
            elif x < 0.42: new(live[v], r.choice([v, f"id({v})"])); gone(v)
            elif x < 0.48:                                     # put in a box, an option
                t = live[v]; gone(v)
                if r.random() < 0.5: new(("B", t, "I"), f"Box({v}, 4)")
                else: new(("O", t), f"Some({v})")
            elif x < 0.66 and depth < 2:                       # a branch
                a, b = dict(live), dict(live)
                sa = self.block(a, r.randrange(1, 3), depth + 1)
                sb = self.block(b, r.randrange(0, 3), depth + 1)
                for w, t in live.items():
                    if w in a and w not in b and not self.slip("path"): sa += self.finish(w, t); a.pop(w)
                    if w in b and w not in a and not self.slip("path"): sb += self.finish(w, t); b.pop(w)
                    if w not in a or w not in b: gone(w)
                out.append(f"if {self.cond()} {{ {' '.join(sa)} 0 }} else {{ {' '.join(sb)} 0 }};")
            elif x < 0.70 and depth < 2:                       # a value from a branch
                t = live[v]; gone(v)
                other = " ".join(self.finish(v, t)); e = self.make(t)
                new(t, f"if {self.cond()} {{ {v} }} else {{ {other} {e} }}")
            elif x < 0.76 and depth < 2:                       # a loop
                i = self.name("i"); self.loops.append(i)
                body = self.block({}, r.randrange(1, 3), depth + 1)
                if r.random() < 0.5: body += self.finish(v, live[v]) + [f"{v} = {self.make(live[v])};"]
                self.loops.pop()
                out.append(f"let {i} = 0; while {i} < 2 {{ {' '.join(body)} {i} = {i} + 1; }};")
            elif x < 0.83:                                     # a closure
                f = self.name("f"); body = " ".join(self.finish(v, live[v], 1)); gone(v)
                read = ""                                      # what it also borrows (MU-30)
                if r.random() < 0.5:
                    w = pick(lambda t: t == "T")
                    if w and r.random() < 0.6: read = f"println({READ + 1} + peek({w}));"
                    else:
                        z = self.name("z"); out.append(f'let {z} = "{READ + 1}";')
                        read = f"println({z});"
                out.append(f"let {f} = || {{ {read} {body} 0 }};")
                if read == "" and r.random() < 0.4:                           # passed on (a parameter named as its capture: MU-28)
                    h, k, c = self.name("h"), self.name("k"), self.name("c")
                    use = f"if {c} > 0 {{ {k}(); 0 }} else {{ {r.choice(['0', f'drop({k}); 0'])} }};" if self.slip("closure") else f"{k}();"
                    self.helpers.append(f"fn {h}({k}, {v}, {c}) {{ {use} println({READ + 1} + peek({v})); 0 }}")
                    out.append(f"{h}({f}, Num(5), {r.choice(['c1', 'c2', 'c3'])});")
                elif r.random() < 0.3:                         # by another name
                    h = self.name("f"); out.append(f"let {h} = {f};"); f = h
                    out.append(f"if {self.cond()} {{ {f}(); 0 }} else {{ 0 }};" if self.slip("closure") else f"{f}();")
                elif self.slip("closure"): out.append(r.choice(["", f"if {self.cond()} {{ {f}(); 0 }} else {{ 0 }};"]))
                else: out.append(f"{f}();")
            elif x < 0.86:                                     # a task
                body = " ".join(self.finish(v, live[v], 1)); gone(v)
                out.append(f"scope {{ spawn {{ {body} }} }};")
            elif x < 0.93:                                     # a field
                w = pick(lambda t: t[0] == "B" and t[1] == "T")
                if w is None: continue
                if self.slip("field"): out.append(f"{w}.v = {self.tx()};")
                else: out.append(f"commit(replace({w}.v, {self.tx()}));")
            elif x < 0.95:
                if self.slip("thrown"): out.append(r.choice([f"id({self.tx()});", f"println({READ + 1} + peek({self.tx()}));"]))
                else: out.append(f"let {self.name('n')} = Box(1, 2);")
            elif x < 0.96:
                w = pick(lambda t: t == "T")
                if w and self.slip("copy"): new("T", f"copy(&{w})")
                elif self.slip("cell"): out.append(f"let {self.name('v')} = shared({self.tx()});")
            else:
                w = pick(lambda t: t == "T")
                if w: out.append(f"println({READ + 1} + peek({w}));")
        for v, t in list(mine.items()): out += self.finish(v, t)
        return out

    def function(self):
        body = self.block({}, self.r.randrange(2, 7), 0)
        # (Rare on their own: a value made and thrown away, or only read.)
        if self.only == "thrown" and self.slip("thrown"): body.append(f"id({self.tx()});")
        if self.only == "read" and self.slip("read"): body.append(f"println({READ + 1} + peek({self.tx()}));")
        return self.helpers + [f"fn f{self.k}(b, c1, c2, c3) {{ {' '.join(body)} 0 }}"]


def cut(text, known=None):
    """`text` without the branches of an `if cN > 0` inside a branch of
    another on the same `cN` (a parameter, which nothing assigns)."""
    known, out, i = known or {}, [], 0
    def block(j):                      # the `{ .. }` at j: its inside, and its end
        assert text[j] == "{", text[j:j + 40]
        d = 0
        for e in range(j, len(text)):
            d += (text[e] == "{") - (text[e] == "}")
            if d == 0: return text[j + 1:e], e + 1
    for m in re.finditer(r"\bif (c[123]) > 0 (?={)", text):
        if m.start() < i: continue     # (in a branch already done)
        a, e = block(m.end())
        assert text.startswith(" else {", e), text[e:e + 40]
        b, e = block(e + 6)
        c = m[1]
        out.append(text[i:m.start()])
        if c in known: out.append(f"{{{cut(a if known[c] else b, known)}}}")
        else: out.append(f"if {c} > 0 {{{cut(a, {**known, c: True})}}} else {{{cut(b, {**known, c: False})}}}")
        i = e
    return "".join(out) + text[i:]


def unroll(text):
    """`text` with each loop (they all run twice) as two blocks."""
    m = re.search(r"\bwhile (\w+) < 2 (?={)", text)
    if not m: return text
    d = 0
    for e in range(m.end(), len(text)):
        d += (text[e] == "{") - (text[e] == "}")
        if d == 0: break
    turn = f"{{ {unroll(text[m.end() + 1:e])} 0 }}"
    return text[:m.start()] + f"{turn}; {turn}" + unroll(text[e + 1:])


def program(funs, must):
    """The text, and each line's function (0-based lines after the head)."""
    head = HEAD % (MUST if must else "")
    lines, owner = [], {}
    first = head.count("\n") + 1
    for k, ls in funs.items():
        for l in ls: owner[first + len(lines)] = k; lines.append(l)
    calls = []
    for k in funs:
        for c in range(8):
            calls.append(f"println({FN + k * 10 + c}); f{k}({c * 1000}, {c & 1}, {c >> 1 & 1}, {c >> 2 & 1});")
    calls.append(f"println({READ});")
    lines.append(f"fn main() {{ {' '.join(calls)} 0 }}")
    return head + "\n".join(lines) + "\n", owner


def truth(out):
    """{function: 'ok' or what went wrong}, from the values made and finished."""
    res, cur, made, done = {}, None, None, None
    def close():
        if cur is None: return
        k = cur // 10
        if made != done and res.get(k, "ok") == "ok":
            res[k] = f"run {cur % 10}: never finished {sorted((made - done).elements())}, finished too often {sorted((done - made).elements())}"
        res.setdefault(k, "ok")
    for l in out.split("\n"):
        if not re.fullmatch(r"-?\d+", l): continue
        v = int(l)
        if v >= FN: close(); cur, made, done = v - FN, collections.Counter(), collections.Counter()
        elif v == READ: close(); cur = None
        elif cur is None or v > READ: continue
        elif v >= MADE: made[v - MADE] += 1
        else: done[abs(v)] += 1
    close()
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--programs", type=int, default=40)
    ap.add_argument("--functions", type=int, default=1)
    ap.add_argument("--forget", type=float, help="how often a value is forgotten (default: 0 to 0.15)")
    ap.add_argument("--only", help="one mistake of this kind a function: forgotten, helper, drop, overwritten, "
                                   "path, tail, closure, field, thrown, read, copy, cell")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--langwb", default="./langwb")
    ap.add_argument("--lang", help="another own.lang to test")
    ap.add_argument("--keep", help="write the programs found here")
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    langwb = os.path.abspath(a.langwb)
    lang = os.path.abspath(a.lang or os.path.join(os.path.dirname(__file__), "../examples/langs/own.lang"))
    if a.keep: os.makedirs(a.keep, exist_ok=True)
    count, found = collections.Counter(), []

    with tempfile.TemporaryDirectory() as tmp:
        with open(lang) as f, open(os.path.join(tmp, "own.lang"), "w") as g: g.write(f.read())

        def run(tag, text, oracle=False):
            p = os.path.join(tmp, tag + ".own")
            with open(p, "w") as f: f.write(text)
            env = {k: v for k, v in os.environ.items() if k != "OWN_ORACLE"}
            if oracle: env["OWN_ORACLE"] = "1"
            try: q = subprocess.run([langwb, p], capture_output=True, text=True, timeout=120, env=env, stdin=subprocess.DEVNULL)
            except subprocess.TimeoutExpired: return 124, "", "timed out"
            return q.returncode, q.stdout, q.stderr

        def one(i):
            rng = random.Random(f"{a.seed}:{i}")
            funs, kinds = {}, {}
            for k in range(1, a.functions + 1):
                g = Gen(rng, k, rng.choice([0, 0, 0.05, 0.15]) if a.forget is None else a.forget, a.only); funs[k] = g.function(); kinds[k] = g.kinds
            res = []
            def note(what, ks, why, text): res.append((what, i, ks, why, text))
            # Without `must`: other rules' errors take their functions out.
            for _ in range(a.functions + 1):
                if not funs: return res
                text, owner = program(funs, False)
                rc, out, err = run(f"p{i}", text)
                if rc == 0: break
                bad = {owner.get(int(l), next(iter(funs)) if len(funs) == 1 else None)
                       for l in re.findall(r"\.own:(\d+):\d+: error", err)} - {None}
                if not bad: note("broken", list(funs), f"without must: exit {rc}: {err.strip()[-300:]}", text); return res
                for k in bad:
                    e = next(l for l in err.split("\n") if re.search(r"\.own:\d+:\d+: error", l)
                             and owner.get(int(re.search(r"\.own:(\d+):", l)[1]), k) == k)
                    note("other", [k], e.split("error: ", 1)[1], program({k: funs[k]}, False)[0]); funs.pop(k)
            real = truth(out)
            text, owner = program(funs, True)
            rc, mout, err = run(f"m{i}", text)
            errs = collections.defaultdict(list)
            for l in err.split("\n"):
                m = re.search(r"\.own:(\d+):\d+: error: (.*)", l)
                if m: errs[owner.get(int(m[1]), next(iter(funs)) if len(funs) == 1 else None)].append(l.split(".own:", 1)[1])
            # (Two kinds of value in one place: the analysis's limit, not the rule's.)
            if rc != 0 and "which has no representation" in err:
                note("other", list(funs), "with must: a number and an object in one place", text); return res
            if None in errs or (rc != 0 and not errs) or any("rule 13" not in e for es in errs.values() for e in es):
                note("broken", list(funs), f"with must: exit {rc}: {err.strip()[-300:]}", text); return res
            for k in funs:
                if real.get(k) is None: note("broken", [k], "did not run", text)
                elif errs[k] and real[k] == "ok":
                    alone, what = {k: funs[k]}, "false"
                    f, plain = funs[k][-1], None
                    for why, g in (("impossible branch", cut(f)), ("loop that always runs", unroll(cut(f)))):
                        less = {k: funs[k][:-1] + [g]}
                        if less == alone: continue
                        plain = plain or run(f"c{i}", program(alone, False)[0])
                        if run(f"c{i}", program(less, False)[0])[:2] != plain[:2]:
                            note("broken", [k], f"rewritten for '{why}', it does something else", program(less, False)[0]); break
                        if run(f"c{i}", program(less, True)[0])[:2] == plain[:2]: what = f"false, {why}"; break
                    note(what, [k], errs[k][0], program(alone, True)[0])
                elif not errs[k] and real[k] != "ok": note("missed", [k], real[k], program({k: funs[k]}, True)[0])
                else: note("right, accepted" if real[k] == "ok" else "right, rejected", [k], "", "")
            good = {k: v for k, v in funs.items() if not errs[k] and real.get(k) == "ok"}
            if good:
                want = run(f"g{i}", program(good, False)[0])[1] if len(good) < len(funs) else out
                text = program(good, True)[0]
                for oracle in (False, True):
                    if not oracle and len(good) == len(funs): o = mout     # (run above)
                    else: rc, o, err = run(f"o{i}", text, oracle)
                    if rc != 0 or o != want:
                        note("oracle" if oracle else "broken", list(good), f"accepted ones alone: exit {rc}: {err.strip()[-300:]}", text)
            return res

        with ThreadPoolExecutor(a.jobs) as ex:
            for rs in ex.map(one, range(a.programs)):
                for what, i, ks, why, text in rs:
                    count[what] += 1
                    if what in ("right, accepted", "right, rejected"): continue
                    if what in ("missed", "broken", "oracle") or a.v: print(f"{what}: {a.seed}:{i} f{ks}: {why}")
                    if a.keep and text:
                        with open(os.path.join(a.keep, f"{what.replace(', ', '_').replace(' ', '_')}_{a.seed}_{i}_{ks[0]}.own"), "w") as f: f.write(text)
    print(", ".join(f"{k}: {count[k]}" for k in sorted(count)))
    return 1 if count["missed"] + count["broken"] + count["oracle"] else 0


if __name__ == "__main__": sys.exit(main())
