#!/usr/bin/env python3
"""Random patterns and values against a simple matcher (Step 23, M4).

Each program has a few functions, each one `match` with random nested
patterns, called with values made to match, or nearly match, its arms. An arm
prints its number and what it named. The expected output comes from the
matcher below. minilang's also have lists and records. In Own, values hold items with a `drop`: some arms move parts
out, and every item must be dropped exactly once. With --leaks, Own's
programs are also built without the collector, and must free every record.

  tests/pattern_random.py [--seed N] [--programs N] [--jobs N]
                          [--langs minilang,mlite,own] [--leaks] [--keep DIR]
                          [--langwb ./langwb] [--lang own=FILE.lang]
"""
import argparse, collections, os, random, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

# Kinds: E an expression, I an item, N, S, B a number, a string, a boolean.
CTORS = {"Num": "N", "Str": "S", "Flag": "B", "Add": "EE", "Neg": "E", "Hold": "IE", "Leaf": ""}
# minilang's: L a list of numbers, R a record {x: N, y: E}.
MINI = dict(CTORS, Items="L", Rec="R")
TYPES = "type E = Num(n) | Str(s) | Flag(b) | Add(l, r) | Neg(e) | Hold(i, x) | Leaf; type I = Item(k);"
NUMS, STRS = [-2, -1, 0, 1, 2], ["a", "b", 'q"q']


class Gen:
    def __init__(self, rng, ctors):
        self.r, self.names, self.item, self.ctors = rng, 0, 0, ctors

    # A pattern: ("_",) ("name", x, kind) ("lit", v) ("ctor", C, [patterns])
    # ("list", [patterns], pattern of the rest or None) ("rec", {field: pattern}).
    def pattern(self, kind, depth, top=False):
        r = self.r
        if not top and r.random() < (0.35 if depth else 0.8):
            if r.random() < 0.35:
                return ("_",)
            self.names += 1
            return ("name", "x%d" % self.names, kind)
        if kind in "NSB":
            return ("lit", r.choice({"N": NUMS, "S": STRS, "B": [True, False]}[kind]))
        if kind == "I":
            return ("ctor", "Item", [self.pattern("N", 0)])
        if kind == "L":
            # (A literal of another type just doesn't match an element.)
            ps = [self.pattern(r.choice("NNNNSB"), 0) for _ in range(r.randint(0, 3))]
            ps = [p[:2] + ("N",) if p[0] == "name" else p for p in ps]
            return ("list", ps, self.pattern("L", 0) if ps and r.random() < 0.5 else None)
        if kind == "R":
            fields = r.choice(["x", "y", "xy"])
            return ("rec", {f: self.pattern("N" if f == "x" else "E", max(depth - 1, 0)) for f in fields})
        cs = self.ctors
        c = r.choice([c for c in cs if depth or not set("ER") & set(cs[c])])
        return ("ctor", c, [self.pattern(k, depth - 1 if depth else 0) for k in cs[c]])

    # A value: a literal, or (C, [values]). `like`: a pattern to match, mostly.
    def value(self, kind, depth, like=None):
        r = self.r
        if like and like[0] == "lit" and r.random() < 0.85:
            return like[1]
        if kind in "NSB":
            return r.choice({"N": NUMS, "S": STRS, "B": [True, False]}[kind])
        if kind == "I":
            self.item += 1
            return ("Item", [1000 + self.item])
        if kind == "L":
            if like and like[0] == "list" and r.random() < 0.8:
                ps, rest = like[1], like[2]
                v = [self.value("N", 0, p if p[0] != "lit" or type(p[1]) is int else None) for p in ps]
                return v + (self.value("L", 0, rest) if rest else [])
            return [r.choice(NUMS) for _ in range(r.randint(0, 3))]
        if kind == "R":
            ps = like[1] if like and like[0] == "rec" else {}
            return {"x": self.value("N", 0, ps.get("x")), "y": self.value("E", depth - 1, ps.get("y"))}
        cs = self.ctors
        if like and like[0] == "ctor" and r.random() < 0.9:
            return (like[1], [self.value(k, depth - 1, p) for k, p in zip(cs[like[1]], like[2])])
        c = r.choice([c for c in cs if depth > 0 or not set("ER") & set(cs[c])])
        return (c, [self.value(k, depth - 1) for k in cs[c]])


def match(p, v, env):
    if p[0] == "name":
        env[p[1]] = v
    elif p[0] == "lit":
        return type(p[1]) is type(v) and p[1] == v
    elif p[0] == "list":
        return (len(v) >= len(p[1]) if p[2] else len(v) == len(p[1])) and all(
            match(q, w, env) for q, w in zip(p[1], v)) and (not p[2] or match(p[2], v[len(p[1]):], env))
    elif p[0] == "rec":
        return all(match(q, v[f], env) for f, q in p[1].items())
    elif p[0] == "ctor":
        return p[1] == v[0] and all(match(q, w, env) for q, w in zip(p[2], v[1]))
    return True


def size(v):
    return 1 + sum(size(w) for w in v[1]) if isinstance(v, tuple) else 0


def items(v):
    if not isinstance(v, tuple):
        return []
    return [v[1][0]] if v[0] == "Item" else [i for w in v[1] for i in items(w)]


def names(p):
    if p[0] in ("list", "rec"):
        ps = p[1] + ([p[2]] if p[2] else []) if p[0] == "list" else p[1].values()
        return [n for q in ps for n in names(q)]
    return [p] if p[0] == "name" else [n for q in p[2] for n in names(q)] if p[0] == "ctor" else []


def lit(v, pattern=False):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, str):
        return '"' + v.replace('"', '\\"') + '"'
    return str(v) if v >= 0 or pattern else "(0 - %d)" % -v


def show_value(v):
    if isinstance(v, list):
        return "[" + ", ".join(map(lit, v)) + "]"
    if isinstance(v, dict):
        return "{" + ", ".join("%s: %s" % (f, show_value(w)) for f, w in v.items()) + "}"
    return lit(v) if not isinstance(v, tuple) else v[0] + ("(" + ", ".join(map(show_value, v[1])) + ")" if v[1] else "")


def show_pattern(p):
    if p[0] == "list":
        return "[" + ", ".join(map(show_pattern, p[1])) + (" | " + show_pattern(p[2]) if p[2] else "") + "]"
    if p[0] == "rec":
        return "{" + ", ".join("%s: %s" % (f, show_pattern(q)) for f, q in p[1].items()) + "}"
    if p[0] == "ctor":
        return p[1] + ("(" + ", ".join(map(show_pattern, p[2])) + ")" if p[2] else "")
    return p[1] if p[0] == "name" else lit(p[1], True) if p[0] == "lit" else "_"


def program(lang, seed):
    rng = random.Random(seed)
    g = Gen(rng, MINI if lang == "minilang" else CTORS)
    funs, calls, want, all_items = [], [], [], []
    for f in range(3):
        arms = []
        for _ in range(rng.randint(2, 5)):
            p = g.pattern("E", rng.randint(1, 3), top=True)
            if len({show_pattern(p)} | {show_pattern(a[0]) for a in arms}) <= len(arms):
                continue
            moves = {n[1] for n in names(p) if n[2] in "EI" and rng.random() < 0.4} if lang == "own" else set()
            arms.append((p, moves))
        arms.append((rng.choice([("_",), ("name", "whole", "E")]), set()))
        # `&v`: the arms borrow, so none may move a part out.
        borrow = lang == "own" and rng.random() < 0.3
        if borrow:
            arms = [(p, set()) for p, _ in arms]
        funs.append((arms, borrow))
        for _ in range(4):
            v = g.value("E", 3, rng.choice(arms)[0])
            all_items += items(v)
            calls.append((f, v))
            for k, (p, moves) in enumerate(arms):
                env = {}
                if match(p, v, env):
                    want.append(str(100 + k))
                    for _, x, kind in names(p):
                        w = env[x]
                        want.append(w if kind == "S" else lit(w) if kind == "B" else str(w) if kind == "N" else str(len(w)) if kind == "L"
                                    else str(w["x"]) if kind == "R" else str(size(w)))
                    break
    src = []
    for f, (arms, borrow) in enumerate(funs):
        shown = []
        for k, (p, moves) in enumerate(arms):
            say = ["println(%d)" % (100 + k)]
            for _, x, kind in names(p):
                amp = "&" if lang == "own" else ""
                say.append("println(%s)" % (x if kind in "NSB" else x + ".x" if kind == "R" else "%s(%s%s)" % ({"E": "size", "I": "isize", "L": "llen"}[kind], amp, x)))
            say += ["drop(%s)" % x for x in sorted(moves)] + ["0"]
            body = "; ".join(say)
            shown.append("%s => %s" % (show_pattern(p), "do " + body + " end" if lang == "mlite" else "{ " + body + " }"))
        if lang == "mlite":
            src.append("fun f%d(v) = case v of\n    %s\n  end;" % (f, "\n  | ".join(shown)))
        elif lang == "own":
            src.append("fn f%d(v) {\n  match %sv {\n    %s\n  }\n}" % (f, "&" if borrow else "", ",\n    ".join(shown)))
        else:
            src.append("def f%d = fn(v) => match v {\n    %s\n  };" % (f, ",\n    ".join(shown)))
    run = ["f%d(%s)" % (f, show_value(v)) for f, v in calls]
    if lang == "own":
        head = ["#lang own", TYPES.replace("; ", ";\n"), 'drop Item(k) { println(0 - k); }',
                "fn isize(i) { if i.k == 0 - 9 { 0 } else { 1 } }",
                "fn size(e) { match &e { Num(_) => 1, Str(_) => 1, Flag(_) => 1, Add(a, b) => 1 + size(&a) + size(&b),"
                " Neg(a) => 1 + size(&a), Hold(i, a) => 1 + isize(&i) + size(&a), Leaf => 1 } }"]
        tail = ["fn main() {\n  %s;\n  0\n}" % ";\n  ".join(run)]
    elif lang == "mlite":
        head = ["#lang mlite", TYPES, "fun isize(i) = 1;",
                "fun size(e) = case e of Num(_) => 1 | Str(_) => 1 | Flag(_) => 1 | Add(a, b) => 1 + size(a) + size(b)"
                " | Neg(a) => 1 + size(a) | Hold(i, a) => 2 + size(a) | Leaf => 1 end;"]
        tail = [";\n".join(run)]
    else:
        head = [TYPES.replace("| Leaf", "| Leaf | Items(l) | Rec(r)"), "def isize = fn(i) => 1;",
                "def llen = fn(l) => if is_nil(l) == 1 then 0 else 1 + llen(tail(l));",
                "def size = fn(e) => match e { Num(_) => 1, Str(_) => 1, Flag(_) => 1, Add(a, b) => 1 + size(a) + size(b),"
                " Neg(a) => 1 + size(a), Hold(i, a) => 2 + size(a), Leaf => 1,"
                " Items(_) => 1, Rec(_) => 1 };"]
        tail = ["{ " + ";\n".join(run) + " }"]
    return "\n".join(head + src + tail) + "\n", want + ["0"], all_items


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--programs", type=int, default=30)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--langs", default="minilang,mlite,own")
    ap.add_argument("--langwb", default="./langwb")
    ap.add_argument("--lang", action="append", default=[], metavar="NAME=FILE",
                    help="a .lang to use in place of own's or mlite's")
    ap.add_argument("--leaks", action="store_true")
    ap.add_argument("--keep", help="keep the wrong programs here")
    a = ap.parse_args()
    langwb = os.path.abspath(a.langwb)
    langs = a.langs.split(",")
    with tempfile.TemporaryDirectory() as tmp:
        here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../examples/langs/")
        files = {"own": here + "own.lang", "mlite": here + "mlite.lang"}
        files.update(f.split("=", 1) for f in a.lang)
        own, mlite = open(files["own"]).read(), open(files["mlite"]).read()
        open(tmp + "/ownr.lang", "w").write(own)
        open(tmp + "/ownnc.lang", "w").write("no collector;\n" + own)
        open(tmp + "/mliter.lang", "w").write(mlite)

        def one(k):
            lang = langs[k % len(langs)]
            src, want, its = program(lang, "%d/%d" % (a.seed, k))
            path = "%s/p%d.%s" % (tmp, k, lang)
            env = dict(os.environ, LANGWB_LANG_PATH=tmp)
            bad = None
            for mode in (["", "OWN_ORACLE"] if lang == "own" else [""]):
                open(path, "w").write(src.replace("#lang own\n", "#lang ownr\n").replace("#lang mlite\n", "#lang mliter\n"))
                r = subprocess.run([langwb, path], capture_output=True, text=True, timeout=300,
                                   env=dict(env, OWN_ORACLE="1") if mode else env)
                lines = r.stdout.split("\n")[:-1]
                drops = [l for l in lines if re.fullmatch(r"-1\d\d\d", l)]
                rest = [l for l in lines if l not in drops]
                if r.returncode or rest != want:
                    bad = "%s output: want %s\ngot %s\n%s" % (mode, " ".join(want), " ".join(rest), r.stderr[:600])
                elif collections.Counter(drops) != collections.Counter("-%d" % i for i in its):
                    if lang == "own":
                        bad = "%s drops: want %s\ngot %s" % (mode, sorted(its), drops)
                if bad:
                    break
            if not bad and a.leaks and lang == "own":
                open(path, "w").write(src.replace("#lang own\n", "#lang ownnc\n"))
                b = subprocess.run([langwb, "build", path, "-o", path + ".bin"], capture_output=True, text=True, env=env)
                r = subprocess.run([path + ".bin"], capture_output=True, text=True, env=dict(env, LANGWB_ALLOC_STATS="1"))
                left = [l for l in (r.stdout + r.stderr).split("\n") if re.match(r"alloc (?!global)[a-z]+ ", l) and not l.endswith("not_freed=0")]
                if b.returncode or left:
                    bad = "leak: " + (b.stderr[:300] if b.returncode else " ".join(left))
            if bad and a.keep:
                os.makedirs(a.keep, exist_ok=True)
                open("%s/%d_%d.%s" % (a.keep, a.seed, k, lang), "w").write(src)
            return lang, bad

        right, wrong = collections.Counter(), []
        with ThreadPoolExecutor(a.jobs) as ex:
            for k, (lang, bad) in enumerate(ex.map(one, range(a.programs))):
                if bad:
                    wrong.append("program %d (%s) %s" % (k, lang, bad))
                else:
                    right[lang] += 1
        for w in wrong[:5]:
            print(w)
        print("right: %d (%s), wrong: %d" % (sum(right.values()), ", ".join("%s %d" % x for x in sorted(right.items())), len(wrong)))
        sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
