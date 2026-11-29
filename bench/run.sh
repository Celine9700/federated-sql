#!/usr/bin/env bash
# Prepare the data before timing, then calibrate, run the benchmark and write the report.
#   bench/run.sh bench | demo | freeze
# BENCH_SCALE divides the trade and instrument counts. Use 1 for full size or 10 for a quick run.
# BENCH_REPS / BENCH_WARMUPS default to 10 / 2 at full scale and 3 / 1 otherwise.
set -euo pipefail
cd "$(dirname "$0")/.."
export FEDSQL_ROOT=$PWD
mode=${1:?bench, demo or freeze}
scale=${BENCH_SCALE:-1}
[[ $scale =~ ^[1-9][0-9]*$ ]] || { echo "BENCH_SCALE must be a positive integer" >&2; exit 1; }
if [ "$scale" = 1 ]; then reps=${BENCH_REPS:-10} warm=${BENCH_WARMUPS:-2}; else reps=${BENCH_REPS:-3} warm=${BENCH_WARMUPS:-1}; fi
bin=${FEDSQL_BIN:-$PWD/build/release}
state=${BENCH_STATE:-$PWD/build/bench}
data=$state/data-$scale pg=$state/pg-$scale
stamp=$(date -u +%Y%m%dT%H%M%SZ)
out=${BENCH_OUT:-$PWD/results/$stamp-$mode-scale$scale}
window=(2026-11-01T00:00:00Z 2026-12-01T00:00:00Z target)

prepare_one() {
  local name=$1 rows=$2 sel=$3 skew=$4 shape=$5 seed=$6 inst=$7 d=$data/$1
  if [ ! -f "$d/reference.csv" ]; then
    "$bin/generate" "$name" $((rows / scale)) "$sel" "$skew" "$shape" "$seed" $((inst / scale)) "$d"
    "$bin/reference" "$d" "${window[@]}" > "$d/reference.tmp"
    mv "$d/reference.tmp" "$d/reference.csv"
  fi
  if [ "$scale" = 1 ] && [ "$mode" != freeze ]; then
    cmp "$d/manifest" "fixtures/frozen/$name.manifest"
    cmp "$d/reference.csv" "fixtures/frozen/$name.reference.csv"
  fi
}
export -f prepare_one; export data scale bin mode; export WINDOW="${window[*]}"

mkdir -p "$data"
tail -n +2 fixtures/datasets.csv | tr ',' ' ' | while read -r name _ rest; do echo "$name $rest"; done |
  xargs -P4 -L1 bash -c 'set -euo pipefail; read -ra window <<<"$WINDOW"; prepare_one "$@"' _

if [ "$mode" = freeze ]; then
  mkdir -p fixtures/frozen
  for d in "$data"/*/; do n=$(basename "$d"); cp "$d/manifest" "fixtures/frozen/$n.manifest"; cp "$d/reference.csv" "fixtures/frozen/$n.reference.csv"; done
  exit
fi

trap 'infra/pg.sh stop "$pg"' EXIT
infra/pg.sh start "$pg"
tail -n +2 fixtures/datasets.csv | cut -d, -f1 | while read -r n; do infra/pg.sh load "$pg" "$data/$n" "$n"; done
mkdir -p "$out"
"$bin/fedsql_bench" calibrate "$pg" "$data" "$out"
if [ "$mode" = bench ]; then
  "$bin/fedsql_bench" run "$pg" "$data" "$out" "$reps" "$warm"
  "$bin/fedsql_bench" report "$out"
  cat "$out/report.md"
else
  infra/pg.sh load "$pg" fixtures/starter starter
  echo; echo "== Starter fixture: why averaging rates is wrong =="
  "$bin/fedsql" --pg "$pg" --data fixtures/starter --db starter --plan C --intervals 1 --naive 1
  w=h_1m_90_skew_density; f=c_100k_90
  echo; echo "== Changing workload $w (synthetic, 1/$scale size, SIMULATED high delay) =="
  echo "The planner is deliberately given stale statistics from a table ten times smaller."
  echo "Trades are sparse in the first half of the window and dense in the second. Adaptive:"
  "$bin/fedsql" --pg "$pg" --data "$data/$w" --db "$w" --plan adaptive --model "$out/model" --family "$f" --delay high | grep -v "^ \{6\}"  # run fedsql directly to see estimates for each alternative
  echo; echo "== Same query and statistics, static plan =="
  "$bin/fedsql" --pg "$pg" --data "$data/$w" --db "$w" --plan static --model "$out/model" --family "$f" --delay high | grep -vE 'predicted|bps'
  echo; echo "== The switch does not change the exact ranking =="
  "$bin/fedsql" --pg "$pg" --data "$data/$w" --db "$w" --plan adaptive --model "$out/model" --family "$f" --delay high --csv 1 |
    cmp - "$data/$w/reference.csv" && echo "adaptive totals are byte-identical to the independent reference"
fi
echo "results in $out"
