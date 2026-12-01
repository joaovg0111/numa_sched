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
# Environment: OUT REPEAT THREADS NUMA_BIN SIMPLE STATS(0/1) EXTRA(extra bench.py args)
#   PREV_BIN         previous milestone binary (make -C schedulers/numa snapshot TAG=mN-1); adds a
#                    paired 'custom_prev' case so each run shows improvement/degradation vs it
#   GATE_SCHED TOL_SCHED GATE_THROUGHPUT TOL_THROUGHPUT   override the gates (see below)
#   RUN_MATRIX_FOREGROUND=1   do not detach
#
# Default gates: regression stage = within 5% of scx_simple (all milestones);
# throughput stage = none before M3, from M3 on within 3% of best(local, cfs).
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

OUT=${OUT:-results/$(nodes_count)n}
REPEAT=${REPEAT:-3}
THREADS=${THREADS:-$(python3 tools/host_threads.py)}
NUMA_BIN=${NUMA_BIN:-./schedulers/numa/scx_numa}
SIMPLE=${SIMPLE:-scx_simple}
PREV_BIN=${PREV_BIN:-}
STATS=${STATS:-1}
EXTRA=${EXTRA:-}
NUMA_BENCHES=stream_omp,gapbs_pr,gapbs_bfs,gapbs_cc,gapbs_sssp,xsbench,duckdb_tpch
ST_BENCHES=chase,stream,stream_st
STAGE=${1:-}
GATE_RC=0

die() { echo "error: $*" >&2; exit 1; }
usage() { sed -n '2,24p' "$0"; }

is_milestone() { [[ $STAGE =~ ^m[0-9]+(-sched|-throughput)?$ ]]; }

need_root() {
	[[ $EUID -eq 0 || ${RUN_MATRIX_NO_ROOT_CHECK:-0} == 1 ]] || die "stage '$STAGE' loads a scheduler: run with sudo"
}

need_scheds() {
	[[ -x $NUMA_BIN ]] || die "$NUMA_BIN not built (make -C schedulers/numa)"
	command -v "$SIMPLE" >/dev/null || die "$SIMPLE not in PATH (sudo's secure_path must include /usr/local/bin)"
	[[ -z $PREV_BIN || -x $PREV_BIN ]] || die "PREV_BIN=$PREV_BIN is not executable"
}

manifest() {
	mkdir -p "$OUT"
	{
		echo "date     : $(date -Is)"
		echo "kernel   : $(uname -r)"
		echo "git      : $(git rev-parse --short HEAD 2>/dev/null || echo n/a)$(git diff --quiet 2>/dev/null || echo '+dirty')"
		echo "stage    : $1"
		echo "repeat   : $REPEAT  threads: $THREADS  prev: ${PREV_BIN:-none}"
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
	SCHED=(--sched "simple=$SIMPLE" --sched "numa=$NUMA_BIN")
	if [[ -n $PREV_BIN ]]; then SCHED+=(--sched "prev=$PREV_BIN"); fi
	if [[ $STATS == 1 ]]; then SCHED+=(--sched "numa_stats=$NUMA_BIN -a"); fi
}

compare() { python3 tools/compare.py "$@" || GATE_RC=$?; }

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
	local ms=$1 vs=(--vs cfs --vs custom_simple)
	manifest "$ms-sched"; build_sched_args
	run "${ms}_sched" --bench sched --repeat 10 -c cfs,custom "${SCHED[@]}"
	if [[ -n $PREV_BIN ]]; then vs+=(--vs custom_prev); fi
	compare "$OUT/${ms}_sched" --subject custom_numa "${vs[@]}" \
		--gate "${GATE_SCHED:-custom_simple}" --tol "${TOL_SCHED:-0.05}"
}

stage_throughput() {   # $1 = milestone
	local ms=$1 vs=(--vs local --vs cfs --vs custom_simple) gate=()
	manifest "$ms-throughput"; build_sched_args
	for t in $THREADS; do
		run "${ms}_t$t" --bench "$NUMA_BENCHES" --threads "$t" --repeat "$REPEAT" -c local,cfs,custom "${SCHED[@]}"
	done
	if [[ -n $PREV_BIN ]]; then vs+=(--vs custom_prev); fi
	if [[ -n ${GATE_THROUGHPUT:-} ]]; then
		gate=(--gate "$GATE_THROUGHPUT" --tol "${TOL_THROUGHPUT:-0.03}")
	elif (( ${ms#m} >= 3 )); then
		gate=(--gate local,cfs --tol "${TOL_THROUGHPUT:-0.03}")
	fi
	compare "$OUT/${ms}_t"* --subject custom_numa "${vs[@]}" "${gate[@]}"
}

# true if the process exists and is not a zombie
alive() { [[ -r /proc/$1/stat ]] && [[ $(awk '{print $3}' "/proc/$1/stat") != Z ]]; }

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

# Fail fast (before detaching) when the stage cannot work.
if is_milestone; then need_root; need_scheds; fi

# Detach unless already detached: a dropped ssh session must not kill a multi-hour run.
if [[ ${RUN_MATRIX_FOREGROUND:-0} != 1 ]]; then
	mkdir -p "$OUT/logs"
	exec tools/detach.sh -p "$OUT/logs/$STAGE.pid" "$OUT/logs/${STAGE}_$(date +%Y%m%d_%H%M%S).log" \
		env RUN_MATRIX_FOREGROUND=1 "$ROOT/tools/run_matrix.sh" "$@"
fi

case $STAGE in
	baseline)    stage_baseline ;;
	baseline-st) stage_baseline_st ;;
	all)         stage_baseline; stage_baseline_st
	             if [[ $EUID -eq 0 ]]; then need_scheds; stage_sched m1; stage_throughput m1; fi ;;
	*)           ms=${STAGE%%-*}; part=${STAGE#"$ms"}
	             [[ $part == -throughput ]] || stage_sched "$ms"
	             [[ $part == -sched ]] || stage_throughput "$ms" ;;
esac
echo "done: $STAGE (gate status $GATE_RC)"
exit "$GATE_RC"
