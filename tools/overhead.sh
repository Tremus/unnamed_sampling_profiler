#!/bin/sh
# T5b: overhead of the profiler on a real-time callback (plan 5.5). PERSON RUN, needs sudo for the helper.
#
# What to run, from the repo root, after `cmake --build build`:
#
#     tools/overhead.sh
#
# It asks for your password once (sudo, to start the helper). It runs three ~12 s steps, each under a 30 s
# alarm, one after the other (about 40 s in all):
#   1. alone:       build/overhead_target 10
#   2. at 1 kHz:    helper + prof-dump -r 1000  -s 10 -- build/overhead_target 12
#   3. at 10 kHz:   helper + prof-dump -r 10000 -s 10 -- build/overhead_target 12
# The profiled target is asked for 12 s but the capture ends at 10 s; the helper then sends it SIGTERM and it
# prints what it has. Each step starts its own helper (--once) and leaves nothing running.
#
# Paste back the whole output (everything between the "=== " lines, plus the final ps line). Each report has
# one "lateness" and one "duration" line with p50, p90, p99, p99.9 and max in microseconds. Compare the three
# sets; the ones that matter are lateness p99.9 and max, and the count of wakes later than 1 ms.
# Environment: RATES="1000 10000" changes the profiled rates; SECS=10 changes the run length.
cd "$(dirname "$0")/.." || exit 1
SECS=${SECS:-10}
RATES=${RATES:-"1000 10000"}
BIN=build/overhead_target
LONG=$((SECS + 2))
for f in $BIN build/profiler-helper build/prof-dump; do
    [ -x "$f" ] || { echo "missing $f; build first"; exit 1; }
done
sudo -v || exit 1
alarm() { perl -e 'alarm 30; exec @ARGV' "$@"; }

echo "=== alone, $SECS s"
alarm $BIN "$SECS"

for hz in $RATES; do
    out=/tmp/overhead_$hz.txt
    rm -f "$out"
    echo "=== profiled at $hz Hz, capture $SECS s"
    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --once >/tmp/overhead_helper.log 2>&1 &
    helper=$!
    sleep 2
    alarm build/prof-dump -s "$SECS" -r "$hz" -- $BIN "$LONG" "$out" >/tmp/overhead_dump_$hz.txt 2>&1
    echo "prof-dump exit=$?"
    wait $helper 2>/dev/null
    if [ -f "$out" ]; then cat "$out"; else echo "no report at $out; see /tmp/overhead_dump_$hz.txt and /tmp/overhead_helper.log"; fi
    grep -E 'samples|lost|stop reason' /tmp/overhead_dump_$hz.txt | head -5
    sed -n '/^== threads/,/^total on-cpu/p' /tmp/overhead_dump_$hz.txt | head -30
done

echo "=== leftovers (expect none)"
ps -axo pid,comm | grep -E 'overhead_target|profiler-helper|prof-dump' | grep -v grep
exit 0
