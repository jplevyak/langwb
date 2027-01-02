#!/usr/bin/env python3
"""Prototype: Own's closures counted by one rule, with a drop function in each.

    tests/own_count_proto.py prog.own > out.ml     (needs count.lang: --lang DIR writes it)

Translates an Own program to the core language, to measure the rule; it checks nothing.
The rule (docs/STEP25_COUNTS.md): an expression gives its value with one
count. A variable, a field and a capture each own one, and let go of it at their end. A
parameter is lent. Nothing asks whether a closure is safe to free, or which one it is:
each has a drop function, set where it is written, that lets go of what it captured.
The one shortcut needs no analysis: a variable nothing assigns is lent as it is.
Records are counted the same way here (Own moves them). Not translated: tasks, locks,
`try`, `drop` declarations, local functions that call themselves.
With `--lend`, a field no assignment in the program names is lent, as the variable is.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from own_model import Parser, Unsupported  # noqa: E402

LEND = '--lend' in sys.argv  # elide the counts of what no assignment can reach
LANG = '''no collector;
prim rt_retain c_call "_CG_wb_retain";
prim rt_release c_call "_CG_wb_release";
prim rt_unref c_call "_CG_wb_unref";
prim rt_free c_call "_CG_wb_free";
'''
OPS = {'and': '&&', 'or': '||'}
BUILT = {'str_concat': 'string_concat', 'int_to_str': 'int64_to_string', 'str_len': 'string_length', 'str_eq': 'string_equal', 'str_slice': 'string_slice'}


def quote(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n').replace('\t', '\\t') + '"'


class Var:
    def __init__(self, name, kind):
        self.name, self.kind = name, kind  # 'let' (never assigned), 'mut', 'cell' (assigned, and captured)


def walk(e, f):
    f(e)
    for x in e[1:] if isinstance(e, tuple) else e:
        if isinstance(x, (tuple, list)):
            walk(x, f)


class Trans:
    def __init__(self, src):
        self.types, drops, self.fns = Parser(src).program()
        self.groups = [re.findall(r'(\w+)\s*(?:\([^)]*\))?', t) for t in re.findall(r'\btype\s+\w+\s*=([^;]*);', src)]
        if drops:
            raise Unsupported('drop declarations')
        self.n = 0
        # The fields the program never assigns (by name), for `--lend`.
        self.stay = set()
        if LEND:
            put = set()
            for _, b in self.fns.values():
                walk(b, lambda x: put.add(x[2]) if isinstance(x, tuple) and len(x) > 2 and x[0] in ('setf', 'field') and (x[0] == 'setf' or self.replaced(b, x)) else None)
            self.stay = {f for fs in self.types.values() for f in fs} - put

    def replaced(self, b, x):
        at = []
        walk(b, lambda y: at.append(1) if isinstance(y, tuple) and len(y) > 2 and y[0] == 'call' and y[1] == ('v', 'replace') and y[2][0] is x else None)
        return bool(at)

    def tmp(self, p='t'):
        self.n += 1
        return f'{p}{self.n}'

    # Whether `name` is assigned in `body`, and captured there. (By name: another variable
    # of the name counts too, which is only slower.)
    def kind(self, name, body):
        sets, caps = [], []

        def look(e):
            if isinstance(e, tuple) and e and e[0] == 'set' and e[1] == name:
                sets.append(1)
            if isinstance(e, tuple) and e and e[0] == 'call' and e[1] == ('v', 'replace') and e[2][0] == ('v', name):
                sets.append(1)
            if isinstance(e, tuple) and e and e[0] in ('fn_', 'fn'):
                walk(e[-1], lambda x: caps.append(1) if isinstance(x, tuple) and len(x) > 1 and x[0] in ('v', 'set') and x[1] == name else None)
        walk(body, look)
        return 'let' if not sets else 'cell' if caps else 'mut'

    def free(self, ps, body, env):
        seen = []

        def go(e, bound):
            if isinstance(e, list):
                for x in e:
                    go(x, bound)
                return
            if not isinstance(e, tuple) or not e:
                return
            k = e[0]
            if k == 'v' or k == 'set':
                if e[1] not in bound and e[1] in env and e[1] not in seen:
                    seen.append(e[1])
                if k == 'set':
                    go(e[2], bound)
            elif k == 'fn_':
                go(e[2], bound | set(e[1]))
            elif k == 'block':
                b = set(bound)
                for s in e[1]:
                    if s[0] == 'let':
                        go(s[2], b)
                        b |= {s[1]}
                    elif s[0] == 'fn':
                        b |= {s[1]}
                        go(s[3], b | set(s[2]))
                    else:
                        go(s, b)
            elif k == 'match':
                go(e[1], bound)
                for p, a in e[2]:
                    ns = set()
                    walk(p, lambda x: ns.add(x[1]) if isinstance(x, tuple) and x[0] == 'v' else None)
                    go(a, bound | ns)
            elif k == 'k':
                pass
            else:
                for x in e[1:]:
                    go(x, bound)
        go(body, set(ps))
        return seen

    # A lambda's text: its value has one count, and it holds one of each capture.
    def lam(self, ps, body, env):
        caps = self.free(ps, body, env)
        f = self.fun(ps, body, env)
        if not caps:
            return f
        keep = ''.join(f'__k(v_{env[c].name}); ' for c in caps)
        c = self.tmp('c')
        drop = ''.join(f'__g(closure_capture({c}, {i})); ' for i in range(len(caps)))
        return f'{{ {keep}object_set_drop_fn({f}, fn({c}) => {{ {drop}0 }}) }}'

    def fun(self, ps, body, env):
        e = dict(env)
        head, ends = [], []
        for p in ps:
            k = self.kind(p, body)
            n = self.tmp(p + '_')
            e[p] = Var(n, k)
            if k != 'let':
                head.append((n, f'__k(a_{n})' if k == 'mut' else f'Cell(__k(a_{n}))'))
                ends.append(n)
        args = ', '.join(('v_' if e[p].kind == 'let' else 'a_') + e[p].name for p in ps)
        t = self.ends(self.val(body, e), ends)
        for n, v in reversed(head):
            t = f'let v_{n} = {v} in {t}'
        return f'fn({args}) => {{ {t} }}'

    def ends(self, t, names):
        if not names:
            return t
        r = self.tmp('r')
        return f'let {r} = {t} in {{ {"".join(f"__g(v_{n}); " for n in names)}{r} }}'

    # `e`, lent: (text, whether it has a count to let go of after).
    def lend(self, e, env):
        while e[0] == 'paren':
            e = e[1]
        if e[0] == 'v' and e[1] in env and env[e[1]].kind == 'let':
            return f'v_{env[e[1]].name}', False
        if e[0] == 'field' and e[2] in self.stay:
            t, own = self.lend(e[1], env)
            if not own:
                return f'{t}.f_{e[2]}', False
        if e[0] == 'k' or e[0] in ('op', 'not') or e[0] == 'v' and e[1] not in env:
            return self.val(e, env), False
        return self.val(e, env), True

    # `use(names)`, with each of `es` lent to it.
    def lent(self, es, env, use):
        names, lets, ends = [], [], []
        for e in es:
            t, own = self.lend(e, env)
            if own or len(es) > 1 and e[0] not in ('k', 'v'):
                n = self.tmp()
                lets.append((n, t))
                names.append(n)
                if own:
                    ends.append(n)
            else:
                names.append(t)
        t = use(names)
        if ends:
            r = self.tmp('r')
            t = f'let {r} = {t} in {{ {"".join(f"__g({n}); " for n in ends)}{r} }}'
        for n, x in reversed(lets):
            t = f'let {n} = {x} in {t}'
        return f'({t})' if lets else t

    # `e`, its value with one count.
    def val(self, e, env):
        k = e[0]
        if k == 'paren':
            return self.val(e[1], env)
        if k == 'k':
            return quote(e[1]) if isinstance(e[1], str) else str(e[1])
        if k == 'v':
            x = e[1]
            if x in env:
                v = env[x]
                return f'__k(v_{v.name}{".__v" if v.kind == "cell" else ""})'
            if x in self.types:
                return x + '()' if self.types[x] else x
            if x in ('true', 'false'):
                return x
            if x in self.fns:
                return f'u_{x}'
            raise Unsupported(f'name {x}')
        if k == 'block':
            return self.block(e[1], env)
        if k == 'fn_':
            return self.lam(e[1], e[2], env)
        if k == 'set':
            v, n, o = env[e[1]], self.tmp(), self.tmp('o')
            at = f'v_{v.name}' + ('.__v' if v.kind == 'cell' else '')
            return f'(let {n} = {self.val(e[2], env)} in let {o} = {at} in {{ {at} = {n}; __g({o}); 0 }})'
        if k == 'setf':
            n, o = self.tmp(), self.tmp('o')
            return self.lent([e[1]], env, lambda a: f'(let {n} = {self.val(e[3], env)} in let {o} = {a[0]}.f_{e[2]} in {{ {a[0]}.f_{e[2]} = {n}; __g({o}); 0 }})')
        if k == 'field':
            return self.lent([e[1]], env, lambda a: f'__k({a[0]}.f_{e[2]})')
        if k == 'call':
            return self.call(e, env)
        if k == 'op':
            a, b = self.val(e[2], env), self.val(e[3], env)
            return f'({a} {OPS.get(e[1], e[1])} {b})'
        if k == 'not':
            return f'(if {self.val(e[1], env)} then false else true)'
        if k == 'if':
            return f'(if {self.val(e[1], env)} then {self.val(e[2], env)} else {self.val(e[3], env)})'
        if k == 'while':
            return f'{{ while {self.val(e[1], env)} do {{ __g({self.val(e[2], env)}); 0 }}; 0 }}'
        if k == 'match':
            return self.lent([e[1]], env, lambda a: self.match(a[0], e[2], env))  # (What is lent stays so in the arms.)
        raise Unsupported(k)

    def match(self, x, arms, env):
        n = self.tmp('m')
        out = 'match_failure()'
        for p, b in reversed(arms):
            tests, binds = [], []
            self.pat(p, n, tests, binds)
            e, ends, lets = dict(env), [], []
            for v, path, stay in binds:
                if v == '_':
                    continue
                w, k = self.tmp(v + '_'), self.kind(v, b)
                e[v] = Var(w, k)
                if stay and k == 'let' and LEND:
                    lets.append((w, path))
                    continue
                # (What is matched may be changed in the arm: each part has a count.)
                lets.append((w, f'__k({path})' if k != 'cell' else f'Cell(__k({path}))'))
                ends.append(w)
            t = self.ends(self.val(b, e), ends)
            for w, v in reversed(lets):
                t = f'let v_{w} = {v} in {t}'
            for c in reversed(tests):
                t = f'if {c} then ({t}) else __FAIL__'
            # (A later arm's text is written once for each test.)
            out = t.replace('__FAIL__', f'({out})')
        return f'(let {n} = {x} in {out})'

    def pat(self, p, at, tests, binds, stay=True):
        if p[0] == 'v':
            binds.append((p[1], at, stay))
        elif p[0] == 'k':
            if isinstance(p[1], str):
                tests.append(f'string_equal({at}, {quote(p[1])})')
            else:
                tests.append(f'{at} == {str(p[1]).lower() if isinstance(p[1], bool) else p[1]}')
        else:
            tests.append(f'variant_matches({at}, "{p[1]}", {len(p[2])})')
            for i, q in enumerate(p[2]):
                self.pat(q, f'variant_field({at}, "{p[1]}", {i})', tests, binds, stay and self.types[p[1]][i] in self.stay)

    def call(self, e, env):
        f, args = e[1], e[2]
        if f[0] == 'v' and f[1] not in env:
            x = f[1]
            if x in self.types:
                return f'{x}({", ".join(self.val(a, env) for a in args)})'
            if x in self.fns:
                return self.lent(args, env, lambda a: f'u_{x}({", ".join(a)})')
            if x == 'println':
                return self.lent(args, env, lambda a: f'{{ println({a[0]}); 0 }}')
            if x in BUILT:
                return self.lent(args, env, lambda a: f'{BUILT[x]}({", ".join(a)})')
            if x == 'drop':
                return self.lent(args, env, lambda a: f'{{ {a[0]}; 0 }}')
            if x == 'copy':
                return self.lent(args, env, lambda a: f'__c({a[0]})')
            if x == 'shared':
                return f'Cell({self.val(args[0], env)})'
            if x == 'get':
                return self.lent(args, env, lambda a: f'__c({a[0]}.__v)')
            if x == 'set':
                n, o = self.tmp(), self.tmp('o')
                return self.lent(args[:1], env, lambda a: f'(let {n} = {self.val(args[1], env)} in let {o} = {a[0]}.__v in {{ {a[0]}.__v = {n}; __g({o}); 0 }})')
            raise Unsupported(f'call of {x}')
        return self.lent([f] + args, env, lambda a: f'({a[0]})({", ".join(a[1:])})')

    def block(self, l, env):
        if not l:
            return '0'
        s, rest = l[0], l[1:]
        if s[0] == 'let':
            k, n = self.kind(s[1], rest), self.tmp(s[1] + '_')
            v = self.val(s[2], env)
            if s[1] == '_':
                return f'{{ __g({v}); {self.block(rest, env)} }}'
            e = {**env, s[1]: Var(n, k)}
            return f'(let v_{n} = {v if k != "cell" else f"Cell({v})"} in {self.ends(self.block(rest, e), [n])})'
        if s[0] == 'fn':
            if s[1] in self.free(s[2], s[3], {s[1]: 1}):
                raise Unsupported('a local function that calls itself')
            n = self.tmp(s[1] + '_')
            e = {**env, s[1]: Var(n, 'let')}
            return f'(let v_{n} = {self.lam(s[2], s[3], env)} in {self.ends(self.block(rest, e), [n])})'
        if s[0] == 'zero':
            return '0'
        if s[0] != 'do':
            raise Unsupported(s[0])
        if not rest:
            return self.val(s[1], env)
        return f'{{ __g({self.val(s[1], env)}); {self.block(rest, env)} }}'

    def program(self):
        types = dict(self.types)
        defs = [f'def u_{f} = {self.fun(ps, b, {})}' for f, (ps, b) in self.fns.items()]
        go = copy = keep = ''
        for c, fs in [*types.items(), ('Cell', ['__v'])]:
            if not fs:
                continue
            parts = ''.join(f'__g(variant_field(v, "{c}", {i})); ' for i in range(len(fs)))
            go += f'if variant_matches(v, "{c}") then (if rt_release(v) != 0 then {{ {parts}rt_free(v); 0 }} else 0) else '
            keep += f'if variant_matches(v, "{c}") then {{ rt_retain(v); v }} else '
            if c != 'Cell':
                copy += f'if variant_matches(v, "{c}") then {c}({", ".join(f"__c(variant_field(v, {quote(c)}, {i}))" for i in range(len(fs)))}) else '
        text = 'if value_is_string(v) then '
        h = ['type __T_Cell = Cell(__v)']
        one = lambda c: c + (f'({", ".join("f_" + f for f in types[c])})' if types[c] else '')
        h += [f'type __T_{g[0]} = ' + ' | '.join(one(c) for c in g if c in types) for g in self.groups]
        d = [f'def __k = fn(v) => if closure_is(v, 0) then {{ rt_retain(v); v }} else {text}{{ rt_retain(v); v }} else {keep}v',
             f'def __g = fn(v) => if closure_is(v, 0) then {{ object_drop(v); 0 }} else {text}{{ rt_unref(v); 0 }} else {go}0',
             f'def __c = fn(v) => {copy}__k(v)']
        return '#lang count\n' + ';\n'.join(h) + ';\n{\n  ' + ';\n  '.join(d + defs) + ';\n  u_main()\n}\n'


sys.setrecursionlimit(20000)
if __name__ == '__main__':
    if sys.argv[1] == '--lang':
        with open(os.path.join(sys.argv[2], 'count.lang'), 'w') as h:
            h.write(LANG)
    else:
        with open(sys.argv[1]) as h:
            print(Trans(h.read()).program(), end='')
