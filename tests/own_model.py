#!/usr/bin/env python3
"""A small interpreter of Own, to check what compiled programs print.

    tests/own_model.py prog.own               what it prints, then what its drops do
    tests/own_model.py prog.own "1 2 0"       is that right? (main's value is last)

It shares nothing with the compiler. It knows values only: not who owns what,
so not when a value is dropped, only that each one is, once. What the drops
print is therefore counted, and not looked for in any order.
"""
import re
import sys

TOK = re.compile(r'\s+|#[^\n]*|(&mut\b|=>|==|!=|<=|>=|"(?:[^"\\]|\\.)*"|\d+|[A-Za-z_]\w*|[-+*/<>=(){},;.|&?])', re.S)
BLOCKY = {'try', 'if', 'while', 'scope', 'lock', 'match', '{'}
LEVEL = {'or': 2, 'and': 3, '==': 4, '!=': 4, '<': 5, '<=': 5, '>': 5, '>=': 5, '+': 6, '-': 6, '*': 7, '/': 7}


class Unsupported(Exception):
    pass


class Fail(Exception):
    pass


class Parser:
    def __init__(self, s):
        self.t, i = [], 0
        while i < len(s):
            m = TOK.match(s, i)
            if not m:
                raise Unsupported(f'token at {s[i:i+20]!r}')
            if m.group(1):
                self.t.append(m.group(1))
            i = m.end()
        self.t.append('')
        self.i = 0

    @property
    def cur(self):
        return self.t[self.i]

    def take(self, want=None):
        x = self.cur
        if want is not None and x != want:
            raise Unsupported(f'expected {want!r}, got {" ".join(self.t[self.i:self.i+6])!r}')
        self.i += 1
        return x

    def opt(self, x):
        if self.cur == x:
            self.i += 1
            return True
        return False

    def names(self, end):
        r = []
        while not self.opt(end):
            r.append(self.take())
            self.opt(',')
        return r

    def program(self):
        types, drops, fns = {}, {}, {}
        while self.cur:
            x = self.take()
            if x == 'type':
                self.take()
                self.take('=')
                while True:
                    c = self.take()
                    types[c] = self.names(')') if self.opt('(') else []
                    if not self.opt('|'):
                        break
                self.opt(';')
            elif x == 'drop':
                c = self.take()
                ps = self.names(')') if self.opt('(') else None
                drops[c] = (ps, self.block())
            elif x == 'fn':
                f = self.take()
                self.take('(')
                fns[f] = (self.names(')'), self.block())
            elif x == 'must':
                while self.cur != ';' and self.cur not in ('type', 'drop', 'fn', 'must'):
                    self.take()
            elif x != ';':
                raise Unsupported(f'item {x}')
        return types, drops, fns

    def block(self):
        self.take('{')
        r = []
        while not self.opt('}'):
            x = self.cur
            if x == ';':
                self.take()
                continue
            if x == 'let':
                self.take()
                n = self.take()
                self.take('=')
                r.append(('let', n, self.expr()))
                self.take(';')
            elif x == 'fn':
                self.take()
                n = self.take()
                self.take('(')
                r.append(('fn', n, self.names(')'), self.block()))
            elif x == 'spawn':
                self.take()
                r.append(('spawn', self.block()))
            else:
                e = self.expr(stmt=x in BLOCKY)
                if self.opt(';'):
                    r += [('do', e)] + ([('zero',)] if self.cur == '}' else [])
                else:
                    r.append(('do', e))
                    if x not in BLOCKY and self.cur != '}':
                        self.take('}')
        return ('block', r)

    def expr(self, level=0, stmt=False):
        x = self.cur
        if x == '|':
            self.take()
            ps = self.names('|')
            return ('fn_', ps, self.expr())
        if re.match(r'[A-Za-z_]', x) and self.t[self.i + 1] == '=':
            self.take()
            self.take()
            return ('set', x, self.expr())
        e = self.prefix(stmt)
        if self.cur == '=' and e[0] == 'field':
            self.take()
            return ('setf', e[1], e[2], self.expr())
        while self.cur in LEVEL and LEVEL[self.cur] > level:
            o = self.take()
            e = ('op', o, e, self.expr(LEVEL[o]))
        return e

    def prefix(self, stmt):
        x = self.cur
        if x in ('&', '&mut'):
            self.take()
            return self.prefix(False)
        if x == 'not':
            self.take()
            return ('not', self.prefix(False))
        e = self.atom()
        while True:
            if self.cur == '(' and not stmt:
                self.take()
                a = []
                while not self.opt(')'):
                    a.append(self.expr())
                    self.opt(',')
                e = ('call', e, a)
            elif self.cur == '.':
                self.take()
                e = ('field', e, self.take())
            elif self.cur == '?':
                self.take()
            else:
                return e

    def atom(self):
        x = self.cur
        if x == '{':
            return self.block()
        self.take()
        if x == '(':
            e = self.expr()
            self.take(')')
            return ('paren', e)
        if x.isdigit():
            return ('k', int(x))
        if x[:1] == '"':
            return ('k', re.sub(r'\\(.)', lambda m: {'n': '\n', 't': '\t'}.get(m.group(1), m.group(1)), x[1:-1], flags=re.S))
        if x == 'if':
            c, a = self.expr(), self.block()
            return ('if', c, a, self.atom() if self.opt('else') else ('k', 0))
        if x == 'while':
            return ('while', self.expr(), self.block())
        if x == 'scope':
            return ('scope', self.block()[1])
        if x == 'lock':
            m = self.expr()
            self.take('as')
            return ('lock', m, self.take(), self.block())
        if x == 'fail':
            return ('fail',)
        if x == 'try':
            b = self.block()
            t = self.block() if self.opt('then') else None
            return ('try', b, t, self.block() if self.opt('else') else None)
        if x == 'match':
            e, arms = self.expr(), []
            self.take('{')
            while not self.opt('}'):
                p = self.pat()
                self.take('=>')
                arms.append((p, self.expr(stmt=self.cur in BLOCKY)))
                self.opt(',')
            return ('match', e, arms)
        if re.match(r'[A-Za-z_]', x):
            return ('v', x)
        raise Unsupported(f'expression at {" ".join(self.t[self.i-1:self.i+5])!r}')

    def pat(self):
        x = self.take()
        if x == '-':
            return ('k', -int(self.take()))
        if x.isdigit():
            return ('k', int(x))
        if x[0] == '"':
            return ('k', x[1:-1])
        if x in ('true', 'false'):
            return ('k', x == 'true')
        if not x[0].isupper():
            return ('v', x)
        ps = []
        if self.opt('('):
            while not self.opt(')'):
                ps.append(self.pat())
                self.opt(',')
        return ('c', x, ps)


class Obj:
    def __init__(self, c, f):
        self.c, self.f = c, f


class Env:
    def __init__(self, up, /, **v):
        self.up, self.v = up, v

    def find(self, n):
        e = self
        while e is not None:
            if n in e.v:
                return e
            e = e.up
        return None


class Own:
    def __init__(self, src):
        self.types, self.drops, self.fns = Parser(src).program()
        self.out, self.hooked, self.log, self.steps = [], [], [], 0
        self.top = Env(None, **{f: self.closure(p, b, None) for f, (p, b) in self.fns.items()})
        self.top.v.update({'true': True, 'false': False})
        self.built = {
            'println': self.println, 'str_concat': lambda a, b: a + b, 'int_to_str': str, 'str_len': len, 'str_eq': lambda a, b: a == b,
            'str_slice': lambda s, a, b: s[a:b], 'copy': self.copy, 'drop': lambda x: 0, 'shared': lambda v: Obj('cell', {'v': v}),
            'mutex': lambda v: Obj('cell', {'v': v}), 'get': lambda c: self.copy(c.f['v']), 'set': lambda c, v: self.put(c.f, 'v', v)}

    def println(self, x):
        self.out.append(('true' if x else 'false') if isinstance(x, bool) else str(x))
        return 0

    def copy(self, v):
        if isinstance(v, Obj) and v.c != 'cell':
            return self.make(v.c, [self.copy(x) for x in v.f.values()])
        return v

    def make(self, c, args):
        if len(args) != len(self.types[c]):
            raise Unsupported(f'{c} of {len(args)}')
        o = Obj(c, dict(zip(self.types[c], args)))
        if c in self.drops:
            self.hooked.append(o)
        return o

    def put(self, d, k, v):
        old = d[k]
        self.log.append(lambda: d.__setitem__(k, old))
        d[k] = v
        return 0

    def closure(self, ps, body, env):
        def call(*a):
            if len(a) != len(ps):
                raise Unsupported('number of arguments')
            return self.ev(body, Env(env if env is not None else self.top, **dict(zip(ps, a))))
        return call

    def run(self):
        """What it prints, main's value last; and what its drops print."""
        r = self.ev(self.fns['main'][1], Env(self.top))
        out, self.out = self.out, []
        for o in self.hooked:
            ps, b = self.drops[o.c]
            self.ev(b, Env(self.top, **(dict(zip(ps, o.f.values())) if ps is not None else {'self': o})))
        return out + [str(r)], self.out

    def items(self, l, env, tasks=None):
        r = 0
        for s in l:
            k = s[0]
            if k == 'let':
                v = self.ev(s[2], env)
                env = Env(env, **{s[1]: v})
                r = 0
            elif k == 'fn':
                env = Env(env)
                env.v[s[1]] = self.closure(s[2], s[3], env)
            elif k == 'spawn':
                tasks.append((s[1], env))
                r = 0
            elif k == 'zero':
                r = 0
            else:
                r = self.ev(s[1], env)
        return r, env

    def ev(self, e, env):
        self.steps += 1
        if self.steps > 3000000:
            raise Unsupported('too long')
        k = e[0]
        if k == 'k':
            return e[1]
        if k == 'paren':
            return self.ev(e[1], env)
        if k == 'v':
            at = env.find(e[1])
            if at:
                return at.v[e[1]]
            if e[1] in self.types:
                return self.make(e[1], [])
            if e[1] in self.built:
                return self.built[e[1]]
            raise Unsupported(f'name {e[1]}')
        if k == 'block':
            return self.items(e[1], env)[0]
        if k == 'fn_':
            return self.closure(e[1], e[2], env)
        if k == 'set':
            v = self.ev(e[2], env)
            return self.put(env.find(e[1]).v, e[1], v)
        if k == 'setf':
            v = self.ev(e[3], env)
            return self.put(self.ev(e[1], env).f, e[2], v)
        if k == 'field':
            o = self.ev(e[1], env)
            return o.f[e[2]]
        if k == 'call':
            f = e[1]
            if f[0] == 'v' and env.find(f[1]) is None:
                if f[1] in self.types:
                    return self.make(f[1], [self.ev(a, env) for a in e[2]])
                if f[1] == 'replace':
                    p, q = e[2]
                    v = self.ev(q, env)
                    d, n = (env.find(p[1]).v, p[1]) if p[0] == 'v' else (self.ev(p[1], env).f, p[2])
                    old = d[n]
                    self.put(d, n, v)
                    return old
            f = self.ev(f, env)
            return f(*[self.ev(a, env) for a in e[2]])
        if k == 'op':
            o = e[1]
            a = self.ev(e[2], env)
            if o == 'and':
                return self.ev(e[3], env) if a else False
            if o == 'or':
                return True if a else self.ev(e[3], env)
            b = self.ev(e[3], env)
            if o == '/':
                return abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
            return {'+': lambda: a + b, '-': lambda: a - b, '*': lambda: a * b, '==': lambda: a == b, '!=': lambda: a != b,
                    '<': lambda: a < b, '<=': lambda: a <= b, '>': lambda: a > b, '>=': lambda: a >= b}[o]()
        if k == 'not':
            return not self.ev(e[1], env)
        if k == 'if':
            return self.ev(e[2] if self.ev(e[1], env) else e[3], env)
        if k == 'while':
            while self.ev(e[1], env):
                self.ev(e[2], env)
            return 0
        if k == 'match':
            v = self.ev(e[1], env)
            for p, b in e[2]:
                n = {}
                if self.fits(p, v, n):
                    return self.ev(b, Env(env, **n))
            raise Unsupported('no arm fits')
        if k == 'scope':
            tasks = []
            r, _ = self.items(e[1], env, tasks)
            for b, at in reversed(tasks):
                self.ev(b, at)
            return r
        if k == 'lock':
            m = self.ev(e[1], env)
            x = Env(env, **{e[2]: m.f['v']})
            r = self.ev(e[3], x)
            self.put(m.f, 'v', x.v[e[2]])
            return r
        if k == 'fail':
            raise Fail()
        if k == 'try':
            at = len(self.log)
            try:
                _, inner = self.items(e[1][1], env)
            except Fail:
                while len(self.log) > at:
                    self.log.pop()()
                r = self.ev(e[3], env) if e[3] else 0
            else:
                r = self.ev(e[2], inner) if e[2] else 0
            return r if e[2] and e[3] else 0
        raise Unsupported(k)

    def fits(self, p, v, n):
        if p[0] == 'v':
            n[p[1]] = v
            return True
        if p[0] == 'k':
            return v == p[1]
        return isinstance(v, Obj) and v.c == p[1] and all(self.fits(q, x, n) for q, x in zip(p[2], v.f.values()))


def check(src, got):
    """'' if `got`, what the program printed, is right; or what is wrong."""
    got = got.split()
    try:
        plain, drops = Own(src).run()
    except Unsupported as e:
        return f"the model can't run it: {e}"
    except (Fail, AttributeError, KeyError, IndexError, TypeError, RecursionError, ZeroDivisionError) as e:
        return f'the model failed: {type(e).__name__}: {e}'
    plain, drops = ' '.join(plain).split(), ' '.join(drops).split()
    i = 0
    for w in got:
        if i < len(plain) and w == plain[i]:
            i += 1
    if i == len(plain) and sorted(got) == sorted(plain + drops):
        return ''
    return f"printed '{' '.join(got)}', should print '{' '.join(plain)}'" + (f", and its drops, somewhere, '{' '.join(drops)}'" if drops else '')


sys.setrecursionlimit(20000)

if __name__ == '__main__':
    with open(sys.argv[1]) as h:
        text = h.read()
    if len(sys.argv) < 3:
        o = Own(text)
        for part in o.run():
            print('\n'.join(part))
    else:
        wrong = check(text, sys.argv[2])
        if wrong:
            print(wrong)
        raise SystemExit(bool(wrong))
