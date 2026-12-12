#!/bin/sh
# Diagnostics end to end (docs/engine-kernel.md 6.9): a runtime runs the boot test application in
# its "wait" mode; phxctl finds it by its pid, reads modules, threads, counters and events, then
# captures a profile and exports it (headless: no graphics anywhere), then shuts it down remotely;
# the runtime must exit 0.
#   tests/Diagnostics.sh <build dir>
set -u
B=$1
"$B/phxboot" --phx-app phx_boot_test_app wait >/dev/null 2>&1 &
PID=$!
T=${TMPDIR:-/tmp}
i=0
while [ ! -f "$T/phx-$PID.port" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
fail=0
check() { if "$B/phxctl" --pid $PID $1 | grep -q "$2"; then echo "ok   $1 shows $2"; else echo "FAIL $1 does not show $2"; fail=1; fi; }
sleep 0.3
check modules phx.boot-test
check threads supervisor
check threads phx-worker
check counters boot.test.waiting
check events "waiting for shutdown"
check sched critical
check json '"runtime"'
"$B/phxctl" --pid $PID inspect 0200000100000001 | grep -q "Module" && echo "ok   inspect names the module type" || { echo "FAIL inspect"; fail=1; }
# the profiler, headless: trace mode, a timed capture, a valid export with the kernel's samples
check "profile mode trace" "mode trace"
"$B/phxctl" --pid $PID profile capture --duration 300ms >/dev/null
sleep 0.6
check "profile status" "complete"
OUT="$T/phx-diag-trace-$PID.json"
"$B/phxctl" --pid $PID profile export "$OUT" | grep -q "complete" && echo "ok   profile export wrote a complete capture" || { echo "FAIL profile export"; fail=1; }
grep -q '"traceEvents"' "$OUT" && grep -q '"mem\.' "$OUT" && grep -q '"sched.queued"' "$OUT" && echo "ok   the trace holds the kernel's counter samples" || { echo "FAIL trace content"; fail=1; }
rm -f "$OUT"
check "profile top" "FUNCTION"
"$B/phxctl" --pid $PID shutdown | grep -q ok || { echo "FAIL shutdown not accepted"; fail=1; }
wait $PID
code=$?
[ $code -eq 0 ] && echo "ok   the runtime shut down (exit 0)" || { echo "FAIL exit $code"; fail=1; }
[ ! -f "$T/phx-$PID.port" ] && echo "ok   its port file is gone" || { echo "FAIL port file left"; fail=1; }
exit $fail
