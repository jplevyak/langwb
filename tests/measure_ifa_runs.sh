#!/usr/bin/env bash
# Step 13 M0 (docs/STEP13_EXPLORER.md): measure, for every example, the IFA
# runs one evaluation makes, the time they and the garbage collector take,
# and the size and cost of recording IFA's explorer data for each run.
# Prints a Markdown table. Usage: tests/measure_ifa_runs.sh [./langwb]
set -euo pipefail
LANGWB="${1:-./langwb}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

wall() {  # seconds for one run, best of 3 (portable across macOS and Linux)
  local best="" t
  for _ in 1 2 3; do
    t="$(python3 -c 'import subprocess, sys, time
t0 = time.monotonic()
subprocess.run(sys.argv[1:], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
print(f"{time.monotonic() - t0:.2f}")' "$@")"
    if [[ -z "$best" ]] || awk -v a="$t" -v b="$best" 'BEGIN { exit !(a < b) }'; then best="$t"; fi
  done
  echo "$best"
}

echo "| Example | Wall s | IFA runs (labels) | IFA ms | Max passes | GC collections / ms / heap MB / allocated MB | Wall s, 1 GB initial heap | Wall s, recording | JSON total / largest KB | JSON write ms |"
echo "|---|---|---|---|---|---|---|---|---|---|"
for f in examples/minilang/*.ml examples/mlite/*.mlite \
         examples/calc/newton.calc examples/calc/kinematics.calc \
         examples/own/files.own examples/own/counter.own; do
  w=$(wall "$LANGWB" "$f")
  LANGWB_IFA_RUNS=1 "$LANGWB" "$f" </dev/null 2>"$TMP/runs" >/dev/null || true
  runs=$(grep -c '^ifa-run ' "$TMP/runs" || true)
  labels=$(grep '^ifa-run ' "$TMP/runs" | awk '{ sub(/^<langwb-?/, "", $3); sub(/>$/, "", $3); if ($3 == "") $3 = "jit"; n[$3]++ }
    END { s = ""; for (k in n) s = s (s ? ", " : "") k " " n[k]; print s }')
  ifa_ms=$(grep '^ifa-run ' "$TMP/runs" | sed 's/.* ms=\([0-9.]*\).*/\1/' | awk '{ s += $1 } END { printf "%.0f", s }')
  passes=$(grep '^ifa-run ' "$TMP/runs" | sed 's/.* passes=\([0-9]*\).*/\1/' | sort -n | tail -1)
  failed=$(grep -c '^ifa-run .* failed ' "$TMP/runs" || true)
  [[ "$failed" -gt 0 ]] && labels="$labels; $failed failed"
  gc=$(grep '^gc ' "$TMP/runs" | sed 's/gc collections=\([0-9]*\) ms=\([0-9]*\) heap_mb=\([0-9]*\) allocated_mb=\([0-9]*\)/\1 \/ \2 \/ \3 \/ \4/')
  big=$(wall env GC_INITIAL_HEAP_SIZE=1G "$LANGWB" "$f")
  mkdir -p "$TMP/json" && rm -f "$TMP/json"/*
  wr=$(wall env LANGWB_IFA_RUNS_JSON="$TMP/json" "$LANGWB" "$f")
  LANGWB_IFA_RUNS_JSON="$TMP/json" "$LANGWB" "$f" </dev/null 2>"$TMP/jruns" >/dev/null || true
  json=$(grep '^ifa-run ' "$TMP/jruns" | sed 's/.* json_bytes=\([0-9-]*\).*/\1/' |
    awk '{ s += $1; if ($1 > m) m = $1 } END { printf "%.0f / %.0f", s / 1024, m / 1024 }')
  json_ms=$(grep '^ifa-run ' "$TMP/jruns" | sed 's/.* json_ms=\([0-9.]*\).*/\1/' | awk '{ s += $1 } END { printf "%.0f", s }')
  echo "| \`$(basename "$f")\` | $w | $runs ($labels) | $ifa_ms | $passes | $gc | $big | $wr | $json | $json_ms |"
done
