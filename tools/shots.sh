#!/bin/sh
# Render every view (plan 3.3 and k_views in src/ui/app.c) on synthetic data to build/shots/.
# usage: tools/shots.sh        (PROFILER=<path> overrides build/profiler)
# Each command is limited to 30 s. Refuses to start or finish with a profiler-helper running.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${PROFILER:-$root/build/profiler}
out=$root/build/shots
[ -x "$bin" ] || { echo "shots: $bin not built" >&2; exit 1; }

helper_running() { pgrep -x profiler-helper >/dev/null 2>&1; }
if helper_running; then
    echo "shots: a profiler-helper is already running; stop it first" >&2
    exit 1
fi
mkdir -p "$out"
fail=0

shot() {  # name, args...
    name=$1; shift
    rm -f "$out/$name.png"
    env ${SHOT_ENV:-X=} perl -e 'alarm 30; exec @ARGV' "$bin" --fake --screenshot "$out/$name.png" "$@" >"$out/$name.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ] || [ ! -s "$out/$name.png" ]; then
        echo "shots: $name FAILED (rc=$rc), see $out/$name.log" >&2
        fail=1
    else
        echo "shots: $name"
    fi
}

shot full
shot timeline     --view timeline
shot call-tree    --view call-tree
shot call-tree-hide-system --view call-tree --filter hide-system
shot functions    --view functions
shot caller-callee --view caller-callee
shot flame-graph  --view flame --flame-mode graph
shot flame-chart  --view flame --flame-mode chart
shot waits        --view waits
SHOT_ENV=PROFILER_SOURCE_FIXTURE=1 shot source --view source
SHOT_ENV= shot source-nodebug --view source
shot launch       --view launch
shot attach       --view attach --attach-filter ""
shot symbols      --view symbols

if helper_running; then
    echo "shots: a profiler-helper is still running; killing it" >&2
    pkill -x profiler-helper
    fail=1
fi
exit $fail
