#!/usr/bin/env bash
# Reproducible benchmark stages. Every stage is one or more bench.py runs, each in its own
# folder:   results/<N>n/<stage>/      (N = NUMA nodes of this host: 2n, 4n, ...)
# Long stages detach automatically (survive an ssh disconnect); output goes to
# results/<N>n/logs/<stage>_<timestamp>.log.  Existing non-empty folders are skipped, so an
# interrupted stage can simply be started again.
#
#   tools/run_matrix.sh baseline        local/remote/remote_far/cfs over the thread sweep (no root)
#   tools/run_matrix.sh baseline-st     single-thread chase/stream/stream_st
#   sudo tools/run_matrix.sh mN         milestone N: scheduler regression + throughput stages
#   sudo tools/run_matrix.sh mN-sched   only the regression stage   (folder mN_sched)
#   sudo tools/run_matrix.sh mN-throughput   only the throughput stage (folders mN_t<threads>)
#   tools/run_matrix.sh all             baseline + baseline-st (+ m1 when root)
#   tools/run_matrix.sh status | stop   inspect / stop background stages
#
# Minimal M2 run (about 40 min on the 4-node box):
#   QUICK=1 PREV_BIN=schedulers/numa/bin/scx_numa-m1 AA=1 sudo -E tools/run_matrix.sh m2
#
# Environment:
#   QUICK=1          fewest runs that still answer the milestone question: threads "8 16", benches
#                    stream_omp/bfs/sssp/xsbench/pr, cases local+custom (scx_numa runs with -a, no
#                    scx_simple in the throughput stage), 3 repeats (5 for the regression stage,
#                    which then runs only the custom schedulers, no cfs)
#   OUT REPEAT SCHED_REPEAT THREADS CASES NUMA_BENCHES NUMA_BIN SIMPLE STATS(0/1) EXTRA
#   PREV_BIN         previous milestone binary (make -C schedulers/numa snapshot TAG=mN-1): adds a
#                    paired 'custom_prev' case, so every run shows improvement/degradation vs it
#   AA=1             also run scx_simple twice: the A/A pair measures the noise floor of the gate
#   GOVERNOR         cpufreq governor while running (default performance; 'keep' = leave as is);
#                    restored on exit. The frequency governor is a major noise source.
#   GATE_SCHED TOL_SCHED GATE_THROUGHPUT TOL_THROUGHPUT ONMEM_MIN   override the gates
#   RUN_MATRIX_FOREGROUND=1   do not detach
#
# Default gates: regression stage = within 5% of scx_simple (M1 also flags a confident
# *speedup* as DIFFERS, since M1 must behave like it); throughput stage = M1 none, M2 within 3%
# of local and >= 95% on-memory-node time, M3+ within 3% of best(local, cfs).
# compare.py exit codes: 0 pass, 1 fail, 3 inconclusive (noise > tolerance: rerun), 2 no data.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

nodes_count() {
	local n=0 d
	for d in /sys/devices/system/node/node[0-9]*; do
		[[ -n $(tr -d '[:space:]' < "$d/cpulist" 2>/dev/null) ]] && n=$((n + 1))
	done
	echo $(( n > 0 ? n : 1 ))
}

QUICK=${QUICK:-0}
QUICK_BENCHES=stream_omp,gapbs_bfs,gapbs_sssp,xsbench,gapbs_pr
if [[ $QUICK == 1 ]]; then
	THREADS=${THREADS:-"8 16"}
	NUMA_BENCHES=${NUMA_BENCHES:-$QUICK_BENCHES}
	CASES=${CASES:-local,custom}
	SCHED_REPEAT=${SCHED_REPEAT:-5}
fi
OUT=${OUT:-results/$(nodes_count)n}
REPEAT=${REPEAT:-3}
SCHED_REPEAT=${SCHED_REPEAT:-10}
CASES=${CASES:-local,cfs,custom}
THREADS=${THREADS:-$(python3 tools/host_threads.py)}
NUMA_BIN=${NUMA_BIN:-./schedulers/numa/scx_numa}
SIMPLE=${SIMPLE:-scx_simple}
PREV_BIN=${PREV_BIN:-}
STATS=${STATS:-1}
AA=${AA:-0}
EXTRA=${EXTRA:-}
GOVERNOR=${GOVERNOR:-performance}
ST_BENCHES=chase,stream,stream_st
STAGE=${1:-}
GATE_RC=0
GOV_SAVED=()

die() { echo "error: $*" >&2; exit 1; }
usage() { awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; }

is_milestone() { [[ $STAGE =~ ^m[0-9]+(-sched|-throughput)?$ ]]; }

need_root() {
	[[ $EUID -eq 0 || ${RUN_MATRIX_NO_ROOT_CHECK:-0} == 1 ]] || die "stage '$STAGE' loads a scheduler: run with sudo"
}

need_scheds() {
	[[ -x $NUMA_BIN ]] || die "$NUMA_BIN not built (make -C schedulers/numa)"
	command -v "$SIMPLE" >/dev/null || die "$SIMPLE not in PATH (sudo's secure_path must include /usr/local/bin)"
	[[ -z $PREV_BIN || -x $PREV_BIN ]] || die "PREV_BIN=$PREV_BIN is not executable"
}

restore_governor() {
	local e
	for e in "${GOV_SAVED[@]:-}"; do
		[[ -n $e ]] && echo "${e#*=}" > "${e%%=*}" 2>/dev/null || true
	done
}

# Pin the cpufreq governor for the duration of the run (restored on exit).
pin_governor() {
	local f
	[[ $GOVERNOR != keep && $EUID -eq 0 ]] || return 0
	for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
		[[ -w $f ]] || continue
		GOV_SAVED+=("$f=$(<"$f")")
		echo "$GOVERNOR" > "$f" 2>/dev/null || true
	done
	if (( ${#GOV_SAVED[@]} )); then
		trap restore_governor EXIT
		echo "[gov ] $GOVERNOR on ${#GOV_SAVED[@]} CPUs (restored on exit)"
	fi
}

manifest() {
	mkdir -p "$OUT"
	{
		echo "date     : $(date -Is)"
		echo "kernel   : $(uname -r)"
		echo "git      : $(git rev-parse --short HEAD 2>/dev/null || echo n/a)$(git diff --quiet 2>/dev/null || echo '+dirty')"
		echo "stage    : $1"
		echo "repeat   : $REPEAT  threads: $THREADS  cases: $CASES  quick: $QUICK  prev: ${PREV_BIN:-none}  governor: $GOVERNOR"
	} >> "$OUT/manifest.txt"
}

# run <subdir> <bench.py args...>
run() {
	local dir=$OUT/$1; shift
	if [[ -d $dir && -n $(ls -A "$dir") ]]; then
		echo "[skip] $dir exists (delete it to rerun)"; return 0
	fi
	echo "[run ] $dir"
	# shellcheck disable=SC2086
	./bench.py "$@" $EXTRA --outdir "$dir"
}

# Fills SCHED with the --sched arguments of the compared schedulers.
build_sched_args() {
	SCHED=()
	if [[ $QUICK != 1 || ${1:-} == sched ]]; then SCHED+=(--sched "simple=$SIMPLE"); fi
	if [[ $AA == 1 && ${1:-} == sched ]]; then SCHED+=(--sched "simple_aa=$SIMPLE"); fi
	if [[ $QUICK == 1 ]]; then
		SCHED+=(--sched "numa=$NUMA_BIN -a")		# one run gives both timing and placement stats
	else
		SCHED+=(--sched "numa=$NUMA_BIN")
		if [[ $STATS == 1 ]]; then SCHED+=(--sched "numa_stats=$NUMA_BIN -a"); fi
	fi
	if [[ -n $PREV_BIN ]]; then SCHED+=(--sched "prev=$PREV_BIN"); fi
}

# compare.py exit codes: 1 fail > 2 no data > 3 inconclusive > 0 pass
compare() {
	local rc=0
	python3 tools/compare.py "$@" || rc=$?
	if (( rc == 1 || (rc != 0 && GATE_RC == 0) || (rc == 2 && GATE_RC == 3) )); then GATE_RC=$rc; fi
}

stage_baseline() {
	manifest baseline
	for t in $THREADS; do
		run "baseline_t$t" --bench "$NUMA_BENCHES" --threads "$t" --repeat "$REPEAT" -c local,remote,remote_far,cfs
	done
}

stage_baseline_st() {
	manifest baseline-st
	run baseline_st --bench "$ST_BENCHES" --repeat 10 -c local,remote,remote_far,cfs
}

stage_sched() {   # $1 = milestone, e.g. m1
	local ms=$1 vs=(--vs cfs --vs custom_simple) flags=() cases=cfs,custom
	if [[ $QUICK == 1 ]]; then vs=(--vs custom_simple); cases=custom; fi
	manifest "$ms-sched"; build_sched_args sched
	run "${ms}_sched" --bench sched --repeat "$SCHED_REPEAT" -c "$cases" "${SCHED[@]}"
	if [[ -n $PREV_BIN ]]; then vs+=(--vs custom_prev); fi
	if [[ $ms == m1 ]]; then flags+=(--two-sided); fi
	compare "$OUT/${ms}_sched" --subject custom_numa "${vs[@]}" \
		--gate "${GATE_SCHED:-custom_simple}" --tol "${TOL_SCHED:-0.05}" "${flags[@]}"
	if [[ $AA == 1 ]]; then
		echo "--- noise floor: scx_simple vs scx_simple (a gate tolerance below this spread cannot be resolved)"
		compare "$OUT/${ms}_sched" --subject custom_simple --vs custom_simple_aa
	fi
}

stage_throughput() {   # $1 = milestone
	local ms=$1 vs=(--vs local) gate=() n=${1#m}
	if [[ $CASES == *cfs* ]]; then vs+=(--vs cfs); fi
	if [[ $QUICK != 1 ]]; then vs+=(--vs custom_simple); fi
	manifest "$ms-throughput"; build_sched_args throughput
	for t in $THREADS; do
		run "${ms}_t$t" --bench "$NUMA_BENCHES" --threads "$t" --repeat "$REPEAT" -c "$CASES" "${SCHED[@]}"
	done
	if [[ -n $PREV_BIN ]]; then vs+=(--vs custom_prev); fi
	if [[ -n ${GATE_THROUGHPUT:-} ]]; then
		gate=(--gate "$GATE_THROUGHPUT" --tol "${TOL_THROUGHPUT:-0.03}")
	elif (( n == 2 )); then
		gate=(--gate local --tol "${TOL_THROUGHPUT:-0.03}")
	elif (( n >= 3 )); then
		gate=(--gate local,cfs --tol "${TOL_THROUGHPUT:-0.03}")
	fi
	if [[ -n ${ONMEM_MIN:-} ]]; then gate+=(--min-onmem "$ONMEM_MIN")
	elif (( n == 2 )); then gate+=(--min-onmem 95); fi
	compare "$OUT/${ms}_t"* --subject custom_numa "${vs[@]}" "${gate[@]}"
}

status() {
	shopt -s nullglob
	local f pid any=0
	for f in "$OUT"/logs/*.pid; do
		pid=$(<"$f"); any=1
		if alive "$pid"; then echo "running   $(basename "$f" .pid) (pid $pid)"
		else echo "finished  $(basename "$f" .pid)"; fi
	done
	if [[ $any == 0 ]]; then echo "no background stages under $OUT/logs"; fi
	local latest; latest=$(ls -t "$OUT"/logs/*.log 2>/dev/null | head -1 || true)
	if [[ -n $latest ]]; then echo "--- tail of $latest"; tail -n 8 "$latest"; fi
	echo "--- sched_ext: $(cat /sys/kernel/sched_ext/state 2>/dev/null || echo n/a) $(cat /sys/kernel/sched_ext/root/ops 2>/dev/null || true)"
}

# true if the process exists and is not a zombie
alive() { [[ -r /proc/$1/stat ]] && [[ $(awk '{print $3}' "/proc/$1/stat") != Z ]]; }

stop() {
	shopt -s nullglob
	local f pid
	for f in "$OUT"/logs/*.pid; do
		pid=$(<"$f")
		if alive "$pid"; then
			kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
			echo "stopped $(basename "$f" .pid) (pid $pid)"
		fi
	done
}

case $STAGE in
	status) status; exit 0 ;;
	stop)   stop; exit 0 ;;
	baseline|baseline-st|all) ;;
	*) is_milestone || { usage; exit 1; } ;;
esac

# Default bench list; the prebuilt DuckDB CLI needs AVX2 and dies on older Xeons (Sandy/Ivy Bridge).
if [[ -z ${NUMA_BENCHES:-} ]]; then
	NUMA_BENCHES=stream_omp,gapbs_pr,gapbs_bfs,gapbs_cc,gapbs_sssp,xsbench
	if ./benchmark/ext/duckdb/duckdb -c "select 1" >/dev/null 2>&1; then
		NUMA_BENCHES+=,duckdb_tpch
	else
		echo "[warn] DuckDB cannot run here (needs AVX2): duckdb_tpch left out of the default bench list" >&2
	fi
fi

# Fail fast (before detaching) when the stage cannot work.
if is_milestone; then need_root; need_scheds; fi

# Detach unless already detached: a dropped ssh session must not kill a multi-hour run.
if [[ ${RUN_MATRIX_FOREGROUND:-0} != 1 ]]; then
	mkdir -p "$OUT/logs"
	exec tools/detach.sh -p "$OUT/logs/$STAGE.pid" "$OUT/logs/${STAGE}_$(date +%Y%m%d_%H%M%S).log" \
		env RUN_MATRIX_FOREGROUND=1 "$ROOT/tools/run_matrix.sh" "$@"
fi

pin_governor
case $STAGE in
	baseline)    stage_baseline ;;
	baseline-st) stage_baseline_st ;;
	all)         stage_baseline; stage_baseline_st
	             if [[ $EUID -eq 0 ]]; then need_scheds; stage_sched m1; stage_throughput m1; fi ;;
	*)           ms=${STAGE%%-*}; part=${STAGE#"$ms"}
	             [[ $part == -throughput ]] || stage_sched "$ms"
	             [[ $part == -sched ]] || stage_throughput "$ms" ;;
esac
case $GATE_RC in
	0) verdict=pass ;; 1) verdict="FAIL" ;; 3) verdict="INCONCLUSIVE (noise above tolerance: rerun the noisy cells with more repeats)" ;;
	*) verdict="no data (status $GATE_RC)" ;;
esac
echo "done: $STAGE, gate $verdict"
exit "$GATE_RC"
