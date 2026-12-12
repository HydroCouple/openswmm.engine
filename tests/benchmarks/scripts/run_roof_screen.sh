#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# One timing screen for the roof sewershed round 3 (roofs2d_* decks from
# gen_load_bench.py). Runs a CLI on a deck REPS times with OPENSWMM_PERF=1
# and /usr/bin/time -l, keeps every log, and prints one line per run:
#
#   label deck threads rep wall_s peak_MB 2d_window_s 1d_step_s runoff_s outfall_s outfall_pre_s interp_s outfall_depths_s
#
# The [PERF-HYD], [PERF-2D] and [PERF-PROCESS-COUNTS] lines stay in the log
# for the finer breakdown. Usage:
#   run_roof_screen.sh <cli> <deck.inp> <outdir> <label> [threads] [reps] [first_rep]
# first_rep numbers the reps (and their logs) from that value, so an outer
# loop that alternates binaries can call this once per rep without
# overwriting the earlier reps' logs.
set -euo pipefail

cli=$1 deck=$2 outdir=$3 label=$4 threads=${5:-1} reps=${6:-3} first=${7:-1}
mkdir -p "$outdir"
base=$(basename "$deck" .inp)
stem="$outdir/${base}_${label}_t${threads}"
run_deck="$stem.inp"
awk -v t="$threads" '{print} /^\[OPTIONS\]/{print "THREADS              " t}' "$deck" > "$run_deck"

# field <log> <group> <key>: the key=value of one [PERF-<group>] line.
field() { grep -m1 "^\[PERF-$2\]" "$1" | sed -n "s/.*[[:space:]]$3=\([0-9.eE+-]*\).*/\1/p"; }

for rep in $(seq "$first" $((first + reps - 1))); do
    log="$stem.r$rep.log"
    OPENSWMM_PERF=1 /usr/bin/time -l "$cli" "$run_deck" "$stem.rpt" "$stem.out" > "$log" 2>&1 || {
        echo "$label $base $threads $rep FAILED (see $log)"; continue; }
    wall=$(awk '/ real /{print $1; exit}' "$log")
    foot=$(awk '/peak memory footprint/{printf "%.0f", $1/1048576; exit}' "$log")
    w2d=$(sed -n 's/.*2D-window=\([0-9.]*\)s.*/\1/p' "$log" | head -1)
    s1d=$(sed -n 's/.*1D-step=\([0-9.]*\)s.*/\1/p' "$log" | head -1)
    runoff=$(field "$log" HYD runoff)
    outfall=$(field "$log" HYD outfall)
    pre=$(field "$log" HYD outfall_pre)
    interp=$(field "$log" HYD step_runoff_interp)
    depths=$(field "$log" HYD step_outfall_depths)
    echo "$label $base $threads $rep ${wall:--} ${foot:--} ${w2d:--} ${s1d:--} ${runoff:--} ${outfall:--} ${pre:--} ${interp:--} ${depths:--}"
done
rm -f "$run_deck" "$stem.out"
