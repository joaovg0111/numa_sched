#!/usr/bin/env bash
# Reproducible benchmark stages for the 4-node server. One stage = one or more bench.py
# runs, each in its own folder under $OUT. Existing non-empty folders are skipped, so an
# interrupted stage can simply be re-run.
#
#   scripts/run_matrix.sh baseline        # local/remote/remote_far/cfs, threads sweep (no root)
#   scripts/run_matrix.sh baseline-st     # single-thread chase/stream/stream_st
#   sudo scripts/run_matrix.sh m1-sched   # M1 gate: scx_numa vs scx_simple vs cfs (latency)
#   sudo scripts/run_matrix.sh m1-throughput
#   sudo scripts/run_matrix.sh m1         # both M1 stages
#   scripts/run_matrix.sh all             # baseline + baseline-st (+ m1 when root)
#
# Environment overrides: OUT REPEAT THREADS NUMA_BIN SIMPLE STATS(0/1) EXTRA (extra bench.py args)
set -euo pipefail
cd "$(dirname "$0")/.."

OUT=${OUT:-results/4n}
REPEAT=${REPEAT:-3}
THREADS=${THREADS:-"8 16 32 64"}   # node cores, node CPUs, two nodes, all CPUs (8/16/32/64 on E5-4620 x4)
NUMA_BIN=${NUMA_BIN:-./numa/scx_numa}
SIMPLE=${SIMPLE:-scx_simple}
STATS=${STATS:-1}
EXTRA=${EXTRA:-}
NUMA_BENCHES=stream_omp,gapbs_pr,gapbs_bfs,gapbs_cc,gapbs_sssp,xsbench,duckdb_tpch
ST_BENCHES=chase,stream,stream_st

die() { echo "error: $*" >&2; exit 1; }

need_root() { [[ $EUID -eq 0 ]] || die "stage '$1' loads a scheduler: run with sudo"; }

need_scheds() {
	[[ -x $NUMA_BIN ]] || die "$NUMA_BIN not built (make -C numa)"
	command -v "$SIMPLE" >/dev/null || die "$SIMPLE not in PATH (sudo's secure_path must include /usr/local/bin)"
}

manifest() {
	mkdir -p "$OUT"
	{
		echo "date     : $(date -Is)"
		echo "kernel   : $(uname -r)"
		echo "git      : $(git rev-parse --short HEAD 2>/dev/null || echo n/a)$(git diff --quiet 2>/dev/null || echo '+dirty')"
		echo "stage    : $1"
		echo "repeat   : $REPEAT  threads: $THREADS"
	} >> "$OUT/manifest.txt"
}

# run <subdir> <bench.py args...>
run() {
	local dir=$OUT/$1; shift
	if [[ -d $dir ]] && [[ -n $(ls -A "$dir") ]]; then
		echo "[skip] $dir exists (delete it to rerun)"; return 0
	fi
	echo "[run ] $dir"
	# shellcheck disable=SC2086
	./bench.py "$@" $EXTRA --outdir "$dir"
}

# Fills the SCHED array with the --sched arguments for the compared schedulers.
build_sched_args() {
	SCHED=(--sched "simple=$SIMPLE" --sched "numa=$NUMA_BIN")
	if [[ $STATS == 1 ]]; then SCHED+=(--sched "numa_stats=$NUMA_BIN -a"); fi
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

stage_m1_sched() {
	need_root m1-sched; need_scheds; manifest m1-sched
	build_sched_args
	run m1_sched --bench sched --repeat 10 -c cfs,custom "${SCHED[@]}"
	# Gate: our overhead vs scx_simple (same queueing model, no NUMA policy) within 5%.
	python3 scripts/compare.py "$OUT/m1_sched" --subject custom_numa \
		--vs cfs --vs custom_simple --gate custom_simple --tol 0.05
}

stage_m1_throughput() {
	need_root m1-throughput; need_scheds; manifest m1-throughput
	build_sched_args
	for t in $THREADS; do
		run "m1_t$t" --bench "$NUMA_BENCHES" --threads "$t" --repeat "$REPEAT" -c local,cfs,custom "${SCHED[@]}"
	done
	# Informational (no gate in M1): this is the baseline M2 has to beat.
	python3 scripts/compare.py "$OUT"/m1_t* --subject custom_numa --vs local --vs cfs --vs custom_simple
}

case ${1:-} in
	baseline)        stage_baseline ;;
	baseline-st)     stage_baseline_st ;;
	m1-sched)        stage_m1_sched ;;
	m1-throughput)   stage_m1_throughput ;;
	m1)              stage_m1_sched; stage_m1_throughput ;;
	all)             stage_baseline; stage_baseline_st
	                 if [[ $EUID -eq 0 ]]; then stage_m1_sched; stage_m1_throughput; fi ;;
	*) sed -n '2,15p' "$0"; exit 1 ;;
esac
