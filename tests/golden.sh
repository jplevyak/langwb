#!/usr/bin/env bash
# Whole-pipeline goldens (Step 13 M0, docs/STEP13_EXPLORER.md): for every
# example, the CST, the expanded tree, IFA's attributes and the result, and
# the LLVM IR `build --emit-llvm` writes. Step 13's refactorings (R1-R3) must
# leave all of them byte for byte unchanged.
#
# Each example also runs with each recorder: LANGWB_RECORD_TRACE (its trace,
# `<example>.trace`, is pinned too) and `explore --record` (the SQLite
# record). Its output must equal the unrecorded one: recording changes nothing.
#
#   tests/golden.sh [./langwb]           check against tests/golden/
#   tests/golden.sh --update [./langwb]  rewrite tests/golden/
set -uo pipefail
UPDATE=0
if [[ "${1:-}" == "--update" ]]; then UPDATE=1; shift; fi
LANGWB="${1:-./langwb}"
GOLDEN="tests/golden"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

produce() {  # <name> <command...>: stdout, stderr and the exit status
  local name="$1"; shift
  "$@" </dev/null >"$TMP/$name" 2>&1
  echo "exit $?" >>"$TMP/$name"
}

mkdir -p "$TMP/recorded" "$TMP/sqlite" "$TMP/db"
for f in examples/minilang/*.ml examples/mlite/*.mlite; do
  n="$(basename "$f")"
  produce "$n.dump" "$LANGWB" "$f" --dump-cst --dump-expanded --dump-attrs
  LANGWB_RECORD_TRACE="$TMP/$n.trace" "$LANGWB" "$f" --dump-cst --dump-expanded --dump-attrs \
    </dev/null >"$TMP/recorded/$n.dump" 2>&1
  echo "exit $?" >>"$TMP/recorded/$n.dump"
  "$LANGWB" explore --record "$TMP/db/$n.db" "$f" --dump-cst --dump-expanded --dump-attrs \
    </dev/null >"$TMP/sqlite/$n.dump" 2>&1
  echo "exit $?" >>"$TMP/sqlite/$n.dump"
done
for f in examples/minilang/hello.ml examples/mlite/aot_cli.mlite; do
  "$LANGWB" build "$f" --emit-llvm -o "$TMP/$(basename "$f").ll" </dev/null >/dev/null 2>&1 ||
    echo "build failed" >"$TMP/$(basename "$f").ll"
done

if [[ "$UPDATE" -eq 1 ]]; then
  rm -rf "$GOLDEN" && mkdir -p "$GOLDEN" && cp "$TMP"/*.* "$GOLDEN"/
  echo "tests/golden.sh: wrote $(ls "$GOLDEN" | wc -l) goldens to $GOLDEN"
  exit 0
fi
fail=0
for r in "$TMP"/recorded/* "$TMP"/sqlite/*; do
  n="$(basename "$r")"
  if ! cmp -s "$TMP/$n" "$r"; then
    echo "FAIL [recording ($(basename "$(dirname "$r")")) changed the output of ${n%.dump}]:" >&2
    diff -u "$TMP/$n" "$r" | head -20 >&2
    fail=$((fail + 1))
  fi
done
for g in "$GOLDEN"/*; do
  n="$(basename "$g")"
  if ! cmp -s "$g" "$TMP/$n"; then
    echo "FAIL [golden $n]:" >&2
    diff -u "$g" "$TMP/$n" | head -20 >&2
    fail=$((fail + 1))
  fi
done
for t in "$TMP"/*; do
  [[ -d "$t" ]] && continue
  [[ -e "$GOLDEN/$(basename "$t")" ]] || { echo "FAIL [golden $(basename "$t")]: no golden" >&2; fail=$((fail + 1)); }
done
if [[ "$fail" -ne 0 ]]; then
  echo "tests/golden.sh: $fail differ (tests/golden.sh --update rewrites them)" >&2
  exit 1
fi
echo "tests/golden.sh: $(ls "$GOLDEN" | wc -l) goldens unchanged"
