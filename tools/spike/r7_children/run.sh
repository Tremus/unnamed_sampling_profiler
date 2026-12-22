#!/bin/sh
# Root probes for stacks of followed children (kperf pid filter -1). Run as your own user from the repo root:  tools/spike/r7_children/run.sh
# It asks for your password once (sudo -v), builds /tmp/r7/r7_probe, runs 13 probes of 4-6 s each, each under
# perl alarm 30 (about 80 s in all), resets kperf and kdebug at the end, and prints the results.
# Paste everything from "BEGIN" to "END" back. Stop early with Ctrl-C: the trap resets and kills strays.
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=/tmp/r7
mkdir -p "$out" || exit 1
cc -O1 -g -Wall -o "$out/r7_probe" "$here/r7_probe.c" || { echo "build failed"; exit 1; }
sudo -v || exit 1
if ps -axo pid,user,command | grep -E 'profiler-helper' | grep -v grep; then
    echo "WARNING: a profiler-helper is running (above). Stop it first if a probe reports EBUSY or a session in use."
fi
echo "kperf.action.count now: $(sysctl -n kperf.action.count 2>&1) (grows only, until reboot)"
P="$out/r7_probe"
run() { # label args...
    echo "--- $*"
    sudo perl -e 'alarm 30; exec @ARGV' "$P" "$@" 2>&1
    echo "exit=$?"
    sleep 0.5
}
cleanup() {
    sudo perl -e 'alarm 10; exec @ARGV' "$P" reset 2>&1
    sudo pkill -KILL -x r7_probe 2>/dev/null
}
trap 'cleanup; exit 130' INT TERM
{
echo "BEGIN $(date '+%F %T') $(sw_vers -productVersion) $(sw_vers -buildVersion) ncpu=$(sysctl -n hw.ncpu) uptime:$(uptime | sed 's/.*load/load/')"
run limits
run off 1000 4 4
run single 1000 4 4
run single 10000 4 4
run task 1000 4 4
run all 1000 4 4
run all 10000 4 4
run all 1000 4 4 nowait
run multi 1000 4 4
run multi 10000 4 4
run rotate 1000 4 4
run single 10000 4 8
run all 10000 4 8
echo "END"
} 2>&1 | tee "$out/results.txt"
cleanup >/dev/null 2>&1
echo "--- strays (expect none):"
ps -axo pid,comm | grep -E 'r7_probe|spike_target|kperf_spike|profiler-helper|prof_tests|prof-dump' | grep -v grep
echo "results also in $out/results.txt"
