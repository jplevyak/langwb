#!/usr/bin/env python3
"""Own's closures by one rule (docs/STEP25_COUNTS.md, M1): programs with OWN_COUNT=1.

    tests/own_count.py --langwb ./langwb [--jobs 8]

Runs the leak table of `tests/run_tests.sh` (`_own24_leaks`) and the programs below with the
switch on, and those of `BOTH` with it and without. `tests/own_model.py` says what each prints. Freed memory is overwritten
(`LANGWB_FREE_SCRIBBLE=1`), nothing may be freed twice, and nothing may leak but what
`LEAKS` names, in ten turns: cycles, and what M2 is for.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import own_model  # noqa: E402

# In ten turns. `cyc`, `mix_hd*`: as without the switch. `mix_hha1`: a field read from
# what a call gives (`mk(n).a.f`), which may be a record or a closure; none without the switch (M2).
LEAKS = {'cyc': 400, 'mix_hda1': 560, 'mix_hda7': 400, 'mix_hda9': 160, 'mix_hha1': 240}

# `b*`: a closure that assigns a variable (bt: a closure's; bu: with a drop, a string). `mx`, `ln`: a
# variable given closures that borrow. `fn`: local functions. `tk`: tasks. `ta`: an argument that
# changes the closure given before it. The others: closures that
# keep a record rule 8 shares (q, sg, de, ks, ku, mz, cp).
PROGRAMS = r"""
mz1|type Tx = Tx(id); type Box = Box(v, w); fn commit(t) { println(t.id); drop(t); } fn h(p) { commit(p); 0 } fn f1(b) { let v = Tx(b); let f = || { commit(v); 0 }; f(); let w = Box(Tx(b), Tx(b)); match w { Box(a, _) => { h(a); 0 } }; 0 } fn main() { f1(1); 0 }
mz3|type Tx = Tx(id); type Box = Box(v, w); fn commit(t) { println(t.id); drop(t); } fn h(p) { commit(p); 0 } fn f1(b) { let v = Tx(b); let f = || { commit(v); 0 }; f(); let w = Box(Tx(b), Tx(b)); match w { Box(a, _) => { commit(a); 0 } }; 0 } fn main() { f1(1); 0 }
cp1|type File = File(k); fn kp(x) { |i| x } fn main() { let r = kp(File(1))(2); println(r.k); 0 }
sg1|type Bx = Bx(id); fn mk(i) { let v = Bx(i + 8); let g = || { println(v.id); drop(v); 3 }; let h = g; println(v.id); h } fn main() { let h = mk(1); h(); 0 }
sg2|type Bx = Bx(id); fn mk(i) { let v = Bx(i + 8); let g = || { drop(v); 3 }; let w = || { drop(v); 6 }; println(v.id); g } fn main() { let h = mk(1); h(); h = mk(2); 0 }
sg4|type Bx = Bx(id); type K = K(f); fn two(i) { let v = Bx(i + 1); let g = || { println(v.id); drop(v); 16 }; println(v.id); let c = K(g); match c { K(q) => if i > 0 { q(); 0 } else { 0 } }; 0 } fn main() { two(0); two(1); 0 }
q1|type Bx = Bx(id); type H = H(f); type K = K(f); fn mk(i) { let v1 = Bx(i + 8); let v2 = Bx(i + 8); let v3 = H(v1); let g4 = || { println(v2.id); drop(v2); 5 };  let g8 = || { drop(v2); println(v3.f.id); drop(v3); 10 }; println(v2.id); if i > 0 { g8(); 0 } else { 0 }; g4 } fn main() { let h = mk(0); h(); let k = mk(1); 0 }
q2|type Bx = Bx(id); type H = H(f); type K = K(f); fn two(i) { let v11 = Bx(i + 1); let v12 = Bx(i + 5); let g14 = || { println(v11.id); drop(v11); println(v12.id); drop(v12); 16 }; println(v12.id); let c17 = K(g14); match c17 { K(q) => if i > 0 { q(); 0 } else { 0 } }; 0 } fn main() { two(0); two(1); 0 }
q3|type Bx = Bx(id); type H = H(f); type K = K(f); fn mk(i) { let v1 = Bx(i + 9); let g4 = || { drop(v1); 5 }; let g6 = if i > 1 { || { println(v1.id); let z7 = H(v1); 7 } } else { || { drop(v1); 8 } }; let h9 = g6; println(v1.id); h9(); g4 } fn main() { let h = mk(0); let k = mk(2); 0 }
q4|type Bx = Bx(id); type H = H(f); type K = K(f); fn two(i) { let v11 = Bx(i + 3); let g12 = || { drop(v11); 13 }; println(v11.id); let c14 = K(g12);  println(v11.id); 0 } fn main() { two(1); 0 }
q5|type Bx = Bx(id); type H = H(f); type K = K(f); fn mk(i) { let v1 = Bx(i + 3); let v2 = H(v1); let g3 = || { println(v2.f.id); let z4 = H(v2); 4 }; let g5 = || { println(v2.f.id); drop(v2); g3(); 6 }; if i > 0 { g5(); 0 } else { 0 }; 0 } fn main() { mk(0); mk(1); 0 }
q6|type Bx = Bx(id); type H = H(f); type K = K(f); fn ap(k, c) { if c > 0 { k(); 0 } else { 0 } } fn two(i) { let v7 = Bx(i + 1); let v8 = Bx(i + 3); let g14 = || { println(v7.id); drop(v7); println(v8.id); drop(v8); 16 }; let h17 = g14; println(v8.id); let g18 = || { println(v8.id); drop(v8); println(v7.id); drop(v7); h17(); 20 }; ap(g18, i);  0 } fn main() { two(0); two(1); 0 }
q7|type Bx = Bx(id); type H = H(f); type K = K(f); fn two(i) { let v7 = Bx(i + 1); let v8 = Bx(i + 3); let g9 = if i > 0 { || { println(v7.id); let z10 = H(v7); drop(v8); 11 } } else { || { println(v7.id); drop(v7); println(v8.id); drop(v8); 13 } }; println(v7.id); g9(); println(v8.id); 0 } fn main() { two(0); two(1); 0 }
q8|type Bx = Bx(id); type H = H(f); type K = K(f); fn two(i) { let v7 = Bx(i + 1); let g9 = || { println(v7.id); drop(v7); 11 }; let a = Bx(3); let g1 = || { g9(); drop(a); 0 }; println(v7.id); if i > 0 { g1(); 0 } else { 0 }; 0 } fn main() { two(0); two(1); 0 }
de1|type Bx = Bx(id); fn two(i) { let v10 = Bx(i); let v12 = Bx(i); let g = || { println(v12.id); drop(v12); drop(v10); 15 }; let k = || { println(v12.id); drop(v12); drop(g); 17 }; k(); println(v12.id); 0 } fn main() { two(1); 0 }
de2|type Bx = Bx(id); fn two(i) { let v12 = Bx(i); let g = || { drop(v12); 15 }; let k = || { drop(v12); drop(g); 17 }; k(); println(v12.id); 0 } fn main() { two(1); 0 }
de3|type Bx = Bx(id); fn two(i) { let v12 = Bx(i); let g = || { drop(v12); 15 }; let k = || { drop(v12); drop(g); 17 }; if i > 0 { k(); 0 } else { 0 }; println(v12.id); 0 } fn main() { two(1); two(0); 0 }
ln1|type File = File(k); drop File(k) { println(1000 + k) } type List = Nil | Cons(head, tail); fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn main() { let a = Nil; let r1 = |k| len(a) + k; println(r1(0)); { let l2 = Cons(File(2), Nil); r1 = |k| len(l2) + k; println(r1(0)); r1 = |k| len(a) + k; 0 }; 0 }
ln2|type File = File(k); drop File(k) { println(1000 + k) } type List = Nil | Cons(head, tail); fn len(l) { match l { Nil => 0, Cons(h, t) => 1 + len(t) } } fn main() { let b = Cons(File(1), Nil); let g3 = if str_len(int_to_str(1)) > 0 { |k| len(b) + k } else { let n4 = 0; |k| len(b) + k }; println(len(&b)); 0 }
mx1|type File = File(k); drop File(k) { println(1000 + k) } fn rd(f) { f.k } fn main() { let f = File(1); let g = || { rd(&f) }; let r = g; println(r()); r = || 5; println(r()); println(g()); 0 }
mx2|type File = File(k); drop File(k) { println(1000 + k) } fn rd(f) { f.k } fn main() { let f = File(1); let g = || { let q = rd(&f); drop(f); q }; let r = || 4; println(r()); r = g; r = || 5; println(r()); 0 }
mx3|type File = File(k); drop File(k) { println(1000 + k) } fn rd(f) { f.k } fn ap(h) { h() } fn main() { let f = File(1); let g = || { rd(&f) }; let n = 3; let r = || n; let i = 0; while i < 3 { println(ap(r)); r = || rd(&f) + i; println(ap(r)); r = g; println(ap(r)); i = i + 1; }; r = || n + 1; println(ap(r)); 0 }
mx4|type File = File(k); drop File(k) { println(1000 + k) } fn rd(f) { f.k } fn main() { let s = int_to_str(7); let f = File(1); let r = || str_len(s); println(r()); r = || rd(&f); println(r()); r = || str_len(s) + 1; println(r()); println(s); 0 }
ku4|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let s = st(c); let g = |k| { drop(s); k }; let r = g(5); r } fn main() { println(go(1)); println(go(0)); 0 }
ks1|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(Cons(1, Nil)) } else { kp(st(4)) }; g(5) } fn main() { println(go(1)); println(go(0)); 0 }
fn4|fn on(f) { fn ad(k) { f(k) + 1 } ad } fn mk(n) { |k| k + n } fn go(n) { let g = on(mk(n)); println(g(3)); println(on(g)(1)); 0 } fn main() { go(1); go(1); 0 }
fn8|fn mk(n) { |k| k + n } fn go(n) { let h = mk(n); fn lp(k) { if k > 0 { lp(k - 1) + h(k) } else { 0 } } let z = |k| lp(k); h = mk(5); println(z(3)); lp } fn main() { println(go(1)(2)); println(go(1)(2)); 0 }
tk1|fn mk(n) { |k| k + n } fn go(n) { let g = mk(n); scope { spawn { println(g(1)); } } println(g(2)); 0 } fn main() { go(1); go(1); 0 }
tk3|fn mk(n) { |k| k + n } fn on(f) { |k| f(k) + 1 } fn go(n) { let g = on(mk(n)); scope { spawn { println(on(g)(1)); } spawn { let h = g; h(3); } } println(g(2)); 0 } fn main() { go(1); go(1); 0 }
bf1|type File = File(k); drop File(k) { println(100 + k) } fn eat(x) { drop(x); 0 } fn main() { let l = File(9); fn g(k) { if k > 28 { l = File(k); 0 } 0 } g(22); g(23); eat(l); 0 }
bt1|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; let c3 = |k| { v1 = |j| j * 5 + n; k }; println(ap(c3, 9)); println(v1(3)); 0 } fn main() { go(1); 0 }
bt4|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; let c3 = |k| { v1 = |j| j * 5 + n; k }; println(ap(c3, 9)); scope { spawn { println(v1(1)); 0 } }; println(v1(3)); 0 } fn main() { go(1); go(2); 0 }
bt6|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; fn c3(k) { v1 = |j| j * 5 + n; k } println(ap(c3, 9)); println(v1(3)); 0 } fn main() { go(1); 0 }
bt7|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; let c3 = |k| { let c4 = |m| { v1 = |j| j * 5 + n; m }; c4(k) + n }; println(ap(c3, 9)); println(v1(3)); 0 } fn main() { go(1); 0 }
bt8|fn ap(f, k) { f(k) } fn go(n) { let s = int_to_str(n); let t = int_to_str(n + 1); let c3 = |k| { s = copy(t); k + str_len(s) }; println(ap(c3, 9)); println(s); println(t); 0 } fn main() { go(1); 0 }
bu1|fn ap(f, k) { f(k) } type File = File(k); drop File(k) { println(1000 + k) } fn go(n) { let v1 = File(n); let c3 = |k| { let c4 = |m| { v1 = File(m); m }; c4(k) + n }; println(ap(c3, 9)); println(v1.k); 0 } fn main() { go(1); 0 }
bu2|fn ap(f, k) { f(k) } type File = File(k); drop File(k) { println(1000 + k) } fn go(n) { let v1 = int_to_str(n); let c3 = |k| { let c4 = |m| { v1 = int_to_str(m); m }; c4(k) + n }; println(ap(c3, 9)); println(v1); 0 } fn main() { go(1); 0 }
bv1|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; let c3 = |k| { v1 = |j| j * 5 + n; k }; let c4 = |k| { v1 = |j| j * 6 + n; k }; println(c3(9)); println(c4(1)); println(v1(3)); 0 } fn main() { go(1); 0 }
bv2|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j + 1; let c3 = |k| { v1 = |j| j * 5 + n; k }; let c4 = |k| { let old = v1; v1 = |j| j * 6 + n; old(k) }; println(c3(9)); println(c4(1)); println(c4(1)); println(v1(3)); 0 } fn main() { go(1); go(2); 0 }
bv3|fn ap(f, k) { f(k) } fn go(n) { let v1 = |j| j * 9 + n; let c3 = |k| { v1 = |j| j * 5 + n; k }; let c4 = |k| { v1 = |j| j * 6 + n; k }; let w = v1; println(c3(9)); println(w(1)); println(c4(1)); v1 = w; println(v1(3)); 0 } fn main() { go(1); 0 }
ta1|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, k) { f(k) } fn go(n) { let g = mk(n); println(ap(g, { g = mk(n + 5); 1 })); println(g(1)); 0 } fn main() { go(1); go(2); 0 }
ta2|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, k) { f(k) } fn go(n) { let g = mk(n); let c = |k| { g = mk(k); k }; println(ap(g, c(7))); println(g(1)); 0 } fn main() { go(1); go(2); 0 }
ta3|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, k) { f(k) } fn st(r, n) { r.f = mk(n); n } fn go(n) { let r = R(mk(n), 1); println(ap(r.f, st(&mut r, 9) + 1)); println((r.f)(1)); 0 } fn main() { go(1); go(2); 0 }
ta4|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, k) { f(k) } fn st(r, n) { r.f = mk(n); n } fn two(f, r) { st(r, 8); f(1) } fn go(n) { let r = R(mk(n), 1); println(two(r.f, &mut r)); println((r.f)(1)); 0 } fn main() { go(1); go(2); 0 }
ta5|type R = R(f, n); fn mk(n) { |k| k + n } fn ap(f, k) { f(k) } fn go(n) { let g = mk(n); println(ap(g, { drop(g); 1 })); 0 } fn main() { go(1); go(2); 0 }
"""

# With the switch and without: what these got wrong in both, or without it.
# `v7`: a string read from a cell, for a function that sets the cell (FV-107). `k`, `s_`: a closure
# used up on one path, or that gives back one it holds (FV-108). `v9a`: a part `_` names (FV-109).
# The others: a part lent of what ends with its branch or block, in a call, a field's read or a
# store (FV-110), and a part of a counted part (FV-111).
BOTH = r"""
v7a|fn st(n) { str_concat("s", int_to_str(n)) } fn f(s, c) { set(c, st(2)); println(s); str_len(s) } fn main() { let c = shared(st(1)); println(f(get(c), c)); println(get(c)); 0 }
v7b|fn st(n) { str_concat("s", int_to_str(n)) } fn f(s, c) { set(c, shared(st(2))); println(get(s)); str_len(get(s)) } fn main() { let c = shared(shared(st(1))); println(f(get(c), c)); println(get(get(c))); 0 }
v7d|fn st(n) { str_concat("s", int_to_str(n)) } type R = R(s); fn f(s, c) { set(c, R(st(2))); println(s); str_len(s) } fn main() { let c = shared(R(st(1))); println(f(get(c).s, c)); println(get(c).s); 0 }
v9a|type Tx = Tx(id); type Box = Box(v, w); fn f(t) { println(t.id); drop(t); } fn main() { let v = Tx(1); f(v); println(v.id); let w = Box(Tx(2), Tx(3)); match w { Box(a, _) => { f(a); 0 } }; 0 }
k8|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(1)) } else { kp(st(4)) }; if c > 1 { g(5) } else { 3 } } fn main() { println(go(0)); println(go(2)); 0 }
ka|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(st(1)) } else { kp(st(2)) }; if c > 1 { g(5) } else { 3 } } fn main() { println(go(0)); println(go(2)); println(kp(File(3))(1)); 0 }
kd|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(1)) } else { kp(st(4)) }; if c > 1 { g(5) } else { 3 } } fn main() { let s = st(8); let h = if str_len(s) > 9 { kp(File(7)) } else { kp(s) }; println(s); println(go(0)); println(go(2)); println(h(1)); println(s); 0 }
ke|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn kq(a, n) { let h = |k| { drop(a); k }; if n > 1 { h } else { |k| k } } fn go(c) { let g = if c > 0 { kq(File(1), c) } else { kq(st(4), c) }; if c > 1 { g(5) } else { 3 } } fn main() { println(go(0)); println(go(2)); println(go(1)); 0 }
kf|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn kl(a) { let b = a; |k| { drop(b); k } } fn go(c) { let g = if c > 0 { kl(File(1)) } else { kl(st(4)) }; if c > 1 { g(5) } else { 3 } } fn main() { println(go(0)); println(go(2)); 0 }
ks2|type List = Nil | Cons(head, tail); type File = File(k); drop File(k) { println(100 + k) } fn st(n) { str_concat("s", int_to_str(n)) } fn kp(a) { |k| { drop(a); k } } fn go(c) { let g = if c > 0 { kp(File(1)) } else { kp(st(4)) }; if c > 1 { g(5) } else { 3 } } fn main() { println(go(1)); println(go(0)); println(go(2)); 0 }
s_given_back|fn pick(g) { g(0) } fn w(f) { |i| f } fn go(n) { let g = w(|k| k + n); let h = pick(g); let j = pick(g); h(3) + j(1) } fn main() { println(go(str_len("a"))); 0 }
s_held|fn pick(g) { g(0) } fn go(n) { let f = |k| k + n; let g = |i| f; let h = pick(g); let j = pick(g); h(3) + j(1) + f(1) } fn main() { println(go(str_len("a"))); 0 }
t0|type Pt = Pt(s, q); type Strs = End | Str(h, t); fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn main() { let x = st(2); println(slen(match &Pt("a6", Str("a9", Str(st(10), End))) { Pt(a, b) => b })); println(x); 0 }
t4|type Pt = Pt(s, q); type Strs = End | Str(h, t); fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn main() { let x = st(2); println(slen({ let p = Pt("a6", Str(st(10), End)); &p.q })); println(x); 0 }
t9|type Pt = Pt(s, q); type Strs = End | Str(h, t); fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn main() { let x = st(2); println(slen(if str_len(x) > 0 { match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b } } else { End })); println(x); 0 }
u3|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b }).h); println(x); 0 }
u4|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(match (match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b }) { End => 0, Str(h, t) => str_len(h) }); println(x); 0 }
u7|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let z = Pt(1, match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b }); println(slen(z.q)); println(x); 0 }
u9|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a6", Str(st(10), End)); println(slen(if str_len(x) > 1 { &p.q } else { match &Pt("a6", Str(st(11), End)) { Pt(a, b) => b } })); println(slen(p.q)); println(x); 0 }
v1|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let r = Pt(0, End); r.q = match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b }; println(slen(r.q)); println(x); 0 }
v2|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let i = 0; while i < 2 { println(slen({ let p = Pt("a6", Str(st(10), End)); let y = &p.q; y })); i = i + 1 }; println(x); 0 }
v3|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(slen({ let p = Pt("a6", Str(st(10), End)); id(&p.q) })); println(x); 0 }
v4|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let f = |w| slen(w); println(f(match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b })); println(x); 0 }
v5|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(slen(match &Pt("a6", Str(st(10), Str(st(3), End))) { Pt(a, b) => match b { End => b, Str(h, t) => t } })); println(x); 0 }
v6|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(slen({ let p = Pt("a6", Str(st(10), End)); match &p { Pt(a, b) => b } })); println(x); 0 }
v7|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn g(t) { println(slen(match &Pt("a6", Str(t, End)) { Pt(a, b) => b })); str_len(t) } fn main() { println(g(st(7))); 0 }
w0|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let r = Pt(0, End); r.q = { let p = Pt("a6", Str(st(10), End)); &p.q }; println(slen(r.q)); println(x); 0 }
w1|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a6", Str(st(10), End)); let z = p.q; println(slen(p.q)); println(slen(z)); println(slen(match &p { Pt(a, b) => b })); println(slen(if str_len(x) > 1 { &p.q } else { &z })); println(x); 0 }
w2|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a6", Str(st(10), End)); let r = Pt(0, End); r.q = match &p { Pt(a, b) => b }; println(slen(r.q)); println(slen(p.q)); println(x); 0 }
w6|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a6", Str(st(10), End)); let h = (match &p { Pt(a, b) => b }).h; println(h); println((if str_len(x) > 9 { p } else { match &p { Pt(a, b) => b } }).h); println(x); 0 }
w8|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((match &Pt("a6", Str(st(10), Str(st(4), End))) { Pt(a, b) => b }).t.h); println(x); 0 }
w9|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(((match &Pt(st(5), Str(st(10), End)) { Pt(a, b) => b }).h == "s10")); println(x); 0 }
x2|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(({ let p = Pt("a6", Str(st(10), End)); p.q }).h); println(x); 0 }
x3|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((if str_len(x) > 1 { match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b } } else { Str(st(7), End) }).h); println(x); 0 }
x4|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((if str_len(x) > 9 { match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b } } else { Str(st(7), End) }).h); println(x); 0 }
x5|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let r = Pt(0, End); let p = Pt("a6", Str(st(10), End)); r.q = if str_len(x) > 1 { p.q } else { Str(st(7), End) }; println(slen(r.q)); println(slen(p.q)); println(x); 0 }
x6|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((&({ let p = Pt("a6", Str(st(10), End)); &p.q })).h); println(x); 0 }
x7|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a6", Str(st(10), End)); println(slen(match &p { Pt(a, b) => match b { End => End, Str(h, t) => b } })); println((match &p { Pt(a, b) => b }).h); println(slen(p.q)); println(x); 0 }
x8|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let i = 0; while i < 3 { println((match &Pt("a6", Str(st(i), Str(st(4), End))) { Pt(a, b) => b }).t.h); i = i + 1 }; println(x); 0 }
x9|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a", Str(st(10), End)); let r = Pt("b", Str(st(11), End)); println((if str_len(x) > 9 { p.q } else { r.q }).h); println(slen(p.q) + slen(r.q)); println(({ println(1); p.q }).h); println(x); 0 }
xa|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Pt("a", Str(st(10), End)); println((if str_len(x) > 9 { p } else { match &p { Pt(a, b) => Pt(1, b) } }).q.h); println(slen(p.q)); println(x); 0 }
xb|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println((if str_len(x) > 1 { let p = Str(st(3), End); p } else { match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b } }).h); println((if str_len(x) > 9 { let p = Str(st(3), End); p } else { match &Pt("a6", Str(st(10), End)) { Pt(a, b) => b } }).h); println(x); 0 }
xc|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Str(st(3), End); println((if str_len(x) > 1 { p } else { End }).h); println(({ let y = p; y }).h); println(slen(p)); println(x); 0 }
xd|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(slen(({ let p = Pt("a6", Str(st(10), Str(st(5), End))); &p.q }).t)); println(x); 0 }
xf|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let p = Str(st(3), End); println((if str_len(x) > 1 { p } else { End }).h); println(slen(p)); println(x); 0 }
xg|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(({ let p = Pt("a6", Str(st(10), End)); id(&p.q) }).h); let p = Str(st(4), End); println((if str_len(x) > 1 { id(&p) } else { End }).h); println(slen(p)); println(x); 0 }
xh|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(slen((if str_len(x) > 1 { let p = Pt("a6", Str(st(10), Str(st(5), End))); &p.q } else { End }).t)); let z = (match &Pt("a6", Str(st(10), Str(st(5), End))) { Pt(a, b) => b }).t; println(slen(z)); println(x); 0 }
y2|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); println(({ let p = Pt("a", Str(st(10), End)); p }).q.h); println(x); 0 }
y5|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let k = Pt("b", Str(st(1), End)); let j = k.q; println(slen(k.q) + slen(j)); println((Pt("a", Str(st(10), Str(st(4), End)))).q.h); println(x); 0 }
y6|type Pt = Pt(s, q); type Strs = End | Str(h, t); type File = File(k); drop File(k) { println(100 + k) } fn st(k) { str_concat("s", int_to_str(k)) } fn slen(q) { match q { End => 0, Str(h, t) => str_len(h) + slen(t) } } fn sf(q) { match q { End => 0, Str(h, t) => h.k + sf(t) } } fn id(q) { &q } fn main() { let x = st(2); let k = Pt("b", Str(st(1), End)); let j = k.q; println(slen(k.q) + slen(j)); println((Pt("a", Str(st(10), Str(st(4), End)))).q.t.h); println(x); 0 }
"""
# What they leak without the switch (`s_*`), or with and without it (`ka`: a closure called where it
# is made).
BOTH_LEAKS = {'s_given_back': (16, 0), 's_held': (16, 0), 'ka': (16, 16)}


def programs():
    text = open(os.path.join(HERE, 'run_tests.sh')).read()
    for block in re.findall(r"_own24_leaks \"\$name\" \"\$want\" \"\$prog\"; done <<'OWN'\n(.*?)\nOWN\n", text, re.S):
        for row in block.split('\n'):
            name, _, prog = row.split('|', 2)
            yield name, (f'#lang own\n{prog}\nfn main() {{ let i = 0; let s = 0; '
                         'while i < 10 { i = i + 1; s = go(i); } println(s); 0 }\n'), '1', LEAKS.get(name, 0)
    for row in PROGRAMS.strip().split('\n'):
        name, prog = row.split('|', 1)
        yield name, '#lang own\n' + prog + '\n', '1', LEAKS.get(name, 0)
    for row in BOTH.strip().split('\n'):
        name, prog = row.split('|', 1)
        for on in '01':
            yield f'{name}-{on}', '#lang own\n' + prog + '\n', on, BOTH_LEAKS.get(name, (0, 0))[int(on)]


def check(langwb, d, name, src, on, leaks):
    f = os.path.join(d, name)
    with open(f + '.own', 'w') as o:
        o.write(src)
    env = {**os.environ, 'OWN_COUNT': on}
    b = subprocess.run([langwb, 'build', f + '.own', '-o', f], capture_output=True, text=True, env=env)
    if b.returncode:
        return 'not built: ' + b.stderr[-300:]
    r = subprocess.run([f], capture_output=True, text=True, timeout=120,
                       env={**env, 'LANGWB_ALLOC_STATS': '1', 'LANGWB_FREE_SCRIBBLE': '1'})
    if r.returncode:
        return f'exit {r.returncode}'
    wrong = own_model.check(src, r.stdout)
    if wrong:
        return wrong
    if 'freed_twice' in r.stderr:
        return 'freed twice'
    left = sum(int(x) for x in re.findall(r'^alloc (?:record|string|partial|other)\s.*not_freed=(\d+)', r.stderr, re.M))
    if left != leaks:
        return f'{left} bytes not freed, not {leaks}'
    return ''


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--langwb', default='./langwb')
    ap.add_argument('--jobs', type=int, default=8)
    a = ap.parse_args()
    todo = list(programs())
    with tempfile.TemporaryDirectory() as d, ThreadPoolExecutor(a.jobs) as pool:
        got = list(pool.map(lambda p: check(a.langwb, d, *p), todo))
    bad = [(p[0], g) for p, g in zip(todo, got) if g]
    for name, g in bad:
        print(f'BAD: {name}: {g}')
    print(f'right: {len(todo) - len(bad)} of {len(todo)}')
    return 1 if bad or len(todo) < 350 else 0


if __name__ == '__main__':
    sys.exit(main())
