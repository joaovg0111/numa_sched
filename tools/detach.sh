#!/usr/bin/env bash
# Run a long command so that it survives an ssh disconnect (new session + nohup, stdin closed).
#
#   tools/detach.sh [-p PIDFILE] LOGFILE COMMAND [ARGS...]
#
# Example: tools/detach.sh results/adhoc.log sudo ./bench.py --bench gapbs_pr --outdir results/x
# Returns immediately; follow the output with `tail -f LOGFILE`.
# Stop it with `kill -- -PID` (the PID is a process-group id, so this also stops children).
set -euo pipefail
pidfile=
if [[ ${1:-} == -p ]]; then pidfile=${2:?missing PIDFILE}; shift 2; fi
if [[ $# -lt 2 ]]; then sed -n '2,9p' "$0"; exit 2; fi
log=$1; shift
mkdir -p "$(dirname "$log")"
setsid nohup "$@" >"$log" 2>&1 </dev/null &
pid=$!
if [[ -n $pidfile ]]; then echo "$pid" > "$pidfile"; fi
echo "started in background: pid $pid (survives ssh disconnect)"
echo "  log    : $log"
echo "  follow : tail -f $log"
echo "  stop   : kill -- -$pid"
