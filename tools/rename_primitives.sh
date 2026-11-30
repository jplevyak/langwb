#!/usr/bin/env bash
# Step 15: rewrites the workbench's old (retired) primitive names to the full-word
# ones (docs/STEP15_LANGUAGE_INTERFACE.md §5.4), in place.
#
#   bash tools/rename_primitives.sh [--kinds meta,predicate,runtime,internal,grammar] FILE...
#
# The table is read from kRenames in src/workbench/workbench.cc, so the
# script and the aliases can't disagree. A predicate (`stx_text_eq`, which
# returns int64) becomes its bool-returning name only where it is compared
# with a constant:
#
#   stx_text_eq(n, "x") == 1   ->  syntax_text_is(n, "x")
#   stx_text_eq(n, "x") == 0   ->  syntax_text_is(n, "x") == false
#
# A predicate used any other way keeps its old name, which no longer exists:
# its "unbound identifier" error names the replacement, to fix by hand.
# `grammar` rewrites DParser's priority modifiers in `grammar` rules
# (§5.2.3): `$left 10` -> `left(10)`, `$binary_op_left 20` ->
# `op_left(20)`. Default kinds: all five. MLite programs
# keep the run-time names (`str_concat`), which MLite renames in `provide`
# (§2.1): pass `--kinds meta,predicate,internal` for files mixing them.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
exec python3 -I - "$here/src/workbench/workbench.cc" "$@" <<'PY'
import re
import sys

table_src, args = sys.argv[1], sys.argv[2:]
kinds = {"meta", "predicate", "runtime", "internal", "grammar"}
if args[:1] == ["--kinds"]:
    kinds = set(args[1].split(","))
    args = args[2:]
if not args:
    sys.exit("usage: bash tools/rename_primitives.sh [--kinds meta,predicate,runtime,internal,grammar] FILE...")

kind_of = {"Meta": "meta", "Predicate": "predicate", "RunTime": "runtime", "Internal": "internal"}
renames = []
for old, new, kind in re.findall(r'\{"(\w+)", "(\w+)", RenameKind::(\w+)\}', open(table_src).read()):
    if kind_of[kind] in kinds:
        renames.append((old, new, kind_of[kind]))
if not renames and kinds != {"grammar"}:
    sys.exit("no renames found in " + table_src)
if "meta" in kinds:
    # stx_binding_eq is a duplicate of stx_free_id_eq (a predicate).
    renames.append(("stx_binding_eq", "syntax_free_identifiers_equal", "predicate"))

IDENT = r"[A-Za-z0-9_$]"


def call_end(text, open_paren):
    """Index just past the `)` matching text[open_paren] == '(' (or -1)."""
    depth, i, quote = 0, open_paren, None
    while i < len(text):
        c = text[i]
        if quote:
            if c == "\\":
                i += 1
            elif c == quote:
                quote = None
        elif c == '"':
            quote = c
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return -1


def rewrite_predicate(text, old, new):
    out, pos = [], 0
    pat = re.compile(r"(?<!%s)%s(?=\s*\()" % (IDENT, re.escape(old)))
    while True:
        m = pat.search(text, pos)
        if not m:
            break
        paren = text.index("(", m.end())
        end = call_end(text, paren)
        if end < 0:
            break
        cmp = re.match(r"\s*(==|!=)\s*([01])(?![0-9A-Za-z_])", text[end:])
        out.append(text[pos:m.start()])
        if cmp:
            truthy = (cmp.group(1) == "==") == (cmp.group(2) == "1")
            call = new + text[m.end():end]
            out.append(call if truthy else call + " == false")
            pos = end + cmp.end()
        else:
            out.append(text[m.start():end])
            pos = end
    out.append(text[pos:])
    return "".join(out)


# An escaped `\$left 10` (in a shell string) loses its backslash too.
MODIFIER = re.compile(r"\\?\$(left|right|binary_left|binary_right|unary_left|unary_right|"
                      r"binary_op_left|binary_op_right|unary_op_left|unary_op_right)[ \t]+(-?[0-9]+)")


def rewrite_modifiers(text):
    # Outside '...' and "..." (grammar literals and regexes).
    out, i = [], 0
    while i < len(text):
        c = text[i]
        if c in "'\"":
            j = i + 1
            while j < len(text) and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
            continue
        m = MODIFIER.match(text, i)
        if m:
            name = m.group(1)
            if name.startswith("binary_op_"):
                name = "op_" + name[len("binary_op_"):]
            out.append("%s(%s)" % (name, m.group(2)))
            i = m.end()
            continue
        out.append(c)
        i += 1
    return "".join(out)


changed = 0
for path in args:
    src = open(path).read()
    text = src
    for old, new, kind in renames:
        if kind == "predicate":
            text = rewrite_predicate(text, old, new)
        else:
            text = re.sub(r"(?<!%s)%s(?![A-Za-z0-9_])" % (IDENT, re.escape(old)), new, text)
    if "grammar" in kinds:
        text = rewrite_modifiers(text)
    if text != src:
        open(path, "w").write(text)
        changed += 1
        print("rewrote " + path)
print("%d file(s) changed" % changed)
PY
