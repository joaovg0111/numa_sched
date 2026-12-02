#!/usr/bin/env bash
# tools/run_matrix.sh against stub bench.py/compare.py: argument construction, results layout,
# gates, detaching and status. No root, no hardware, no BPF toolchain.
set -u
here=$(cd "$(dirname "$0")/.." && pwd)        # tools/
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/tools" "$tmp/schedulers/numa" "$tmp/bin"
cp "$here"/run_matrix.sh "$here"/detach.sh "$here"/host_threads.py "$tmp/tools/"
printf '#!/bin/bash\necho "BENCH $*"\nsleep "${STUB_SLEEP:-0}"\n' > "$tmp/bench.py"
printf 'import sys\nprint("COMPARE", *sys.argv[1:])\n' > "$tmp/tools/compare.py"
printf '#!/bin/bash\n' | tee "$tmp/schedulers/numa/scx_numa" "$tmp/bin/scx_simple" "$tmp/prev_bin" >/dev/null
printf 'import sys\nprint("1.50,4.00" if "--suggest-m" in sys.argv else "REPORT " + " ".join(sys.argv[1:]))\n' > "$tmp/tools/report.py"
# the scheduler stub rejects options containing "badopt" when asked to validate them (-T)
printf '#!/bin/bash\nif [[ "$*" == *badopt* && "$*" == *-T* ]]; then echo "bad option badopt" >&2; exit 1; fi\n' > "$tmp/schedulers/numa/scx_numa"
chmod +x "$tmp"/bench.py "$tmp"/tools/compare.py "$tmp"/schedulers/numa/scx_numa "$tmp"/bin/scx_simple "$tmp"/prev_bin
fail=0

rm_() { # rm_ <env assignments...> -- <stage>   (foreground, root check off)
	local envs=()
	while [[ $1 != -- ]]; do envs+=("$1"); shift; done; shift
	env PATH="$tmp/bin:$PATH" RUN_MATRIX_FOREGROUND=1 RUN_MATRIX_NO_ROOT_CHECK=1 THREADS="8 16" \
		OUT="$tmp/out$RANDOM" "${envs[@]}" "$tmp/tools/run_matrix.sh" "$@" 2>&1
}
expect() { # expect <name> <output> <fragment>...
	local name=$1 out=$2; shift 2
	for want in "$@"; do
		grep -qF -- "$want" <<<"$out" || { echo "FAIL $name: missing '$want'"; sed 's/^/    /' <<<"$out"; fail=1; return; }
	done
	echo "ok   $name"
}

out=$(rm_ -- m1-sched)
expect m1-sched "$out" "--bench sched --repeat 10 -c cfs,custom --sched simple=scx_simple" \
	"numa=./schedulers/numa/scx_numa" "numa_stats=./schedulers/numa/scx_numa -a" \
	"--gate custom_simple --tol 0.05" "m1_sched"
out=$(rm_ -- m1-throughput)
expect m1-throughput "$out" "--threads 8" "--threads 16" "-c local,cfs,custom" "m1_t8" "m1_t16"
grep -qF -- "--gate" <<<"$out" && { echo "FAIL m1-throughput: unexpected gate"; fail=1; }
out=$(rm_ PREV_BIN="$tmp/prev_bin" -- m2)
expect m2-prev "$out" "prev=$tmp/prev_bin" "--vs custom_prev" "m2_sched" "m2_t16"
out=$(rm_ -- m3-throughput)
expect m3-gate "$out" "--gate local,cfs --tol 0.03"
out=$(rm_ PREV_BIN="$tmp/prev_bin" -- m2-throughput)
expect m2-gates "$out" "--gate local --tol 0.03" "--min-onmem 95"
out=$(rm_ QUICK=1 PREV_BIN="$tmp/prev_bin" -- m2-throughput)
expect quick-throughput "$out" "--threads 8" "-c local,custom" "--bench stream_omp,gapbs_bfs,gapbs_sssp,xsbench,gapbs_pr" \
	"numa=./schedulers/numa/scx_numa -a" "prev=$tmp/prev_bin" "--gate local --tol 0.03"
grep -qF -- "simple=" <<<"$(grep BENCH <<<"$out")" && { echo "FAIL quick-throughput: scx_simple should be skipped"; fail=1; }
out=$(rm_ QUICK=1 AA=1 -- m2-sched)
expect quick-sched "$out" "-c custom" "--sched simple_aa=scx_simple" "--repeat 5" "noise floor" "--subject custom_simple --vs custom_simple_aa"
grep -qF -- "two-sided" <<<"$out" && { echo "FAIL m2-sched: --two-sided is for M1 only"; fail=1; }
out=$(rm_ -- m1-sched); expect m1-two-sided "$out" "--two-sided"
out=$(rm_ STATS=0 -- baseline)
expect baseline "$out" "-c local,remote,remote_far,cfs" "baseline_t8"
out=$(env PATH="$tmp/bin:$PATH" RUN_MATRIX_FOREGROUND=1 THREADS=8 "$tmp/tools/run_matrix.sh" baseline-st 2>&1)
expect default-layout "$out" "results/" "n/baseline_st"
rm -rf "$tmp/results"
out=$(rm_ -- m1-sched); sec=$(rm_ OUT=/nonexistent/x -- bogus); expect bad-stage "$sec" "tools/run_matrix.sh"

out=$(rm_ QUICK=1 THREADS= NUMA_BENCHES= -- m2-throughput baseline)
expect quick-does-not-leak "$out" "--bench stream_omp,gapbs_bfs,gapbs_sssp,xsbench,gapbs_pr" "m2_t8" "baseline_t" "gapbs_cc"
out=$(rm_ QUICK=1 THREADS= NUMA_OPTS="-C pr=flex" -- m3-throughput)
expect m3-quick "$out" "--threads 16" "--threads 32" "-c local,cfs,custom" "numa=./schedulers/numa/scx_numa -a -C pr=flex" \
	"--gate local,cfs --tol 0.03"
out=$(rm_ QUICK=1 THREADS= -- m3-throughput)
expect m3-warns-without-options "$out" "NUMA_OPTS is empty"
out=$(rm_ -- profile)
expect profile "$out" "--bench stream_omp,gapbs_bfs,gapbs_sssp,xsbench,gapbs_pr" "--threads 16" "-P" "mpki.csv" "REPORT" "--profile-only"
out=$(rm_ -- m1-sched m1-throughput)
expect multi-stage "$out" "m1_sched" "m1_t8" "done: m1-sched m1-throughput"
out=$(env PATH="$tmp/bin:$PATH" OUT="$tmp/outrep" "$tmp/tools/run_matrix.sh" report --brief 2>&1)
expect report-subcommand "$out" "REPORT $tmp/outrep --brief"
out=$(rm_ -- m1-sched bogus-stage); expect bad-stage-in-list "$out" "unknown stage 'bogus-stage'"

out=$(rm_ NUMA_OPTS="-A -m auto" -- m3-throughput)
expect m-auto "$out" "[opts] -m auto -> -m 1.50,4.00" "numa=./schedulers/numa/scx_numa -A -m 1.50,4.00"
out=$(rm_ NUMA_OPTS="-A -m LOW,HIGH" -- m3-throughput)
expect placeholder-guard "$out" "contains a placeholder"
grep -q "BENCH" <<<"$out" && { echo "FAIL placeholder-guard: a benchmark started"; fail=1; }
out=$(rm_ NUMA_OPTS="-A badopt" -- m3-throughput)
expect option-validation "$out" "scx_numa rejects NUMA_OPTS" "bad option badopt"
grep -q "BENCH" <<<"$out" && { echo "FAIL option-validation: a benchmark started"; fail=1; }

# detaching: returns immediately, keeps running, status sees it, log gets the output
o="$tmp/outd"
res=$(env PATH="$tmp/bin:$PATH" RUN_MATRIX_NO_ROOT_CHECK=1 THREADS=8 OUT="$o" STUB_SLEEP=2 "$tmp/tools/run_matrix.sh" baseline-st 2>&1)
expect detach-start "$res" "started in background" "survives ssh disconnect"
st=$(env OUT="$o" "$tmp/tools/run_matrix.sh" status 2>&1); expect detach-status "$st" "running   baseline-st"
sleep 3.5
st=$(env OUT="$o" "$tmp/tools/run_matrix.sh" status 2>&1); expect detach-finished "$st" "finished  baseline-st" "done: baseline-st"
log=$(ls "$o"/logs/*.log | head -1); expect detach-log "$(cat "$log")" "BENCH --bench chase,stream,stream_st"

# starting a job stops the previous one (two runs at once would ruin both)
o2="$tmp/outk"
env PATH="$tmp/bin:$PATH" RUN_MATRIX_NO_ROOT_CHECK=1 THREADS=8 OUT="$o2" STUB_SLEEP=30 "$tmp/tools/run_matrix.sh" baseline-st >/dev/null 2>&1
sleep 1; p1=$(cat "$o2/logs/baseline-st.pid")
if kill -0 -- "-$p1" 2>/dev/null; then echo "ok   first-job-running"; else echo "FAIL first-job-running"; fail=1; fi
res=$(env PATH="$tmp/bin:$PATH" RUN_MATRIX_NO_ROOT_CHECK=1 THREADS=8 OUT="$o2" STUB_SLEEP=1 "$tmp/tools/run_matrix.sh" baseline-st 2>&1)
expect kill-others "$res" "[kill] stopping" "started in background"
sleep 1
if kill -0 -- "-$p1" 2>/dev/null; then echo "FAIL kill-others: first job still alive"; fail=1; else echo "ok   first-job-stopped"; fi
sleep 3

# a stage that needs root must refuse before detaching
out=$(env PATH="$tmp/bin:$PATH" OUT="$tmp/outr" "$tmp/tools/run_matrix.sh" m1-sched 2>&1)
if [[ $EUID -ne 0 ]]; then expect needs-root "$out" "run with sudo"; else echo "skip needs-root (running as root)"; fi
exit $fail
