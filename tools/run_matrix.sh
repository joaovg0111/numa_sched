#!/usr/bin/env bash
# Reproducible benchmark stages. Every stage is one or more bench.py runs, each in its own
# folder:   results/<N>n/<stage>/      (N = NUMA nodes of this host: 2n, 4n, ...)
# Several stages can be given in one command and run one after another. The job detaches
# (survives an ssh disconnect) and logs to results/<N>n/logs/<first-stage>_<timestamp>.log.
# Starting a job first STOPS every other benchmark job (earlier run_matrix.sh jobs and any
# stray bench.py): two runs at the same time would ruin both. Existing non-empty stage folders
# are skipped, so an interrupted job can simply be started again.
#
#   tools/run_matrix.sh baseline        local/remote/remote_far/cfs over the thread sweep (no root)
#   tools/run_matrix.sh baseline-st     single-thread chase/stream/stream_st
#   sudo tools/run_matrix.sh mN         milestone N: scheduler regression + throughput stages
#   sudo tools/run_matrix.sh mN-sched   only the regression stage   (folder mN_sched)
#   sudo tools/run_matrix.sh mN-throughput   only the throughput stage (folders mN_t<threads>)
#   sudo tools/run_matrix.sh profile    MPKI of the quick benches under scx_numa (folder profile_t16,
#                                       CSV in profile/mpki.csv): calibrates the M3 classifier
#   tools/run_matrix.sh all             baseline + baseline-st (+ m1 when root)
#   tools/run_matrix.sh m2 baseline     several stages in order, in one job
#   tools/run_matrix.sh status | stop | report
#
# Minimal M2 run (about 40 min on the 4-node box):
#   sudo env QUICK=1 PREV_BIN=schedulers/numa/bin/scx_numa-m1 AA=1 tools/run_matrix.sh m2
#
# Environment (sudo does not keep it with -E here: use `sudo env VAR=... tools/run_matrix.sh`):
#   QUICK=1          fewest runs that still answer the milestone question (milestone stages only):
#                    threads "8 16" ("16 32" from M3), benches stream_omp/bfs/sssp/xsbench/pr, cases
#                    local+custom (local+cfs+custom from M3), scx_numa runs with -a, 3 repeats
#                    (5 for the regression stage, which then runs only the custom schedulers)
#   OUT REPEAT SCHED_REPEAT THREADS CASES NUMA_BENCHES NUMA_BIN SIMPLE STATS(0/1) EXTRA
#   NUMA_OPTS        extra scx_numa options for the compared 'numa' case (M3 spill policy; empty =
#                    strict-only): "-A -m auto" (thresholds from the profile stage), "-A -m 1.5,4"
#                    (explicit), "-C pr=flex" (force a class). Validated before the run starts.
#   PREV_BIN         previous milestone binary (make -C schedulers/numa snapshot TAG=mN-1): adds a
#                    paired 'custom_prev' case, so every run shows improvement/degradation vs it
#   AA=1             also run scx_simple twice: the A/A pair measures the noise floor of the gate
#   GOVERNOR         cpufreq governor while running (default performance; 'keep' = leave as is);
#                    restored on exit. The frequency governor is a major noise source.
#   GATE_SCHED TOL_SCHED GATE_THROUGHPUT TOL_THROUGHPUT ONMEM_MIN   override the gates
#   RUN_MATRIX_FOREGROUND=1   do not detach (and do not stop other jobs)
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
OUT=${OUT:-results/$(nodes_count)n}
REPEAT=${REPEAT:-3}
NUMA_BIN=${NUMA_BIN:-./schedulers/numa/scx_numa}
NUMA_OPTS=${NUMA_OPTS:-}
SIMPLE=${SIMPLE:-scx_simple}
PREV_BIN=${PREV_BIN:-}
STATS=${STATS:-1}
AA=${AA:-0}
EXTRA=${EXTRA:-}
GOVERNOR=${GOVERNOR:-performance}
ST_BENCHES=chase,stream,stream_st
# explicit user choices win over any per-stage default
U_THREADS=${THREADS:-}; U_BENCHES=${NUMA_BENCHES:-}; U_CASES=${CASES:-}; U_SCHED_REPEAT=${SCHED_REPEAT:-}
THREADS=; NUMA_BENCHES=; CASES=; SCHED_REPEAT=
STAGE=
GATE_RC=0
GOV_SAVED=()

die() { echo "error: $*" >&2; exit 1; }
usage() { awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; }

is_milestone() { [[ $1 =~ ^m[0-9]+(-sched|-throughput)?$ ]]; }
valid_stage() { [[ $1 =~ ^(baseline|baseline-st|all|profile)$ ]] || is_milestone "$1"; }

need_root() {
	[[ $EUID -eq 0 || ${RUN_MATRIX_NO_ROOT_CHECK:-0} == 1 ]] || die "stage '$1' loads a scheduler: run with sudo"
}

# NUMA_OPTS: resolve "-m auto" from the profile stage, refuse placeholders, and let scx_numa itself
# validate the options (-T parses them and exits without loading anything) before any run starts.
resolve_numa_opts() {
	local pair err
	if [[ $NUMA_OPTS == *"-m auto"* ]]; then
		pair=$(python3 tools/report.py "$OUT" --suggest-m) ||
			die "-m auto needs a clean profile: run 'sudo tools/run_matrix.sh profile' first (see 'tools/run_matrix.sh report')"
		NUMA_OPTS=${NUMA_OPTS//-m auto/-m $pair}
		echo "[opts] -m auto -> -m $pair"
	fi
	[[ $NUMA_OPTS != *LOW* && $NUMA_OPTS != *HIGH* ]] ||
		die "NUMA_OPTS='$NUMA_OPTS' contains a placeholder: use -m auto, or real numbers from the report"
	if ! err=$("$NUMA_BIN" $NUMA_OPTS -T 2>&1 >/dev/null); then
		die "scx_numa rejects NUMA_OPTS='$NUMA_OPTS': $err"
	fi
}

need_scheds() {
	[[ -x $NUMA_BIN ]] || die "$NUMA_BIN not built (make -C schedulers/numa)"
	command -v "$SIMPLE" >/dev/null || die "$SIMPLE not in PATH (sudo's secure_path must include /usr/local/bin)"
	[[ -z $PREV_BIN || -x $PREV_BIN ]] || die "PREV_BIN=$PREV_BIN is not executable"
}

# The prebuilt DuckDB CLI needs AVX2 and dies on older Xeons (Sandy/Ivy Bridge).
default_numa_benches() {
	local b=stream_omp,gapbs_pr,gapbs_bfs,gapbs_cc,gapbs_sssp,xsbench
	if ./benchmark/ext/duckdb/duckdb -c "select 1" >/dev/null 2>&1; then b+=,duckdb_tpch
	else echo "[warn] DuckDB cannot run here (needs AVX2): duckdb_tpch left out of the default bench list" >&2; fi
	echo "$b"
}

# configure <baseline|milestone> [N]: THREADS, NUMA_BENCHES, CASES, SCHED_REPEAT for the next stage
configure() {
	THREADS=$U_THREADS; NUMA_BENCHES=$U_BENCHES; CASES=$U_CASES; SCHED_REPEAT=$U_SCHED_REPEAT
	if [[ $1 == milestone && $QUICK == 1 ]]; then
		local n=$2
		if (( n >= 3 )); then
			: "${THREADS:=16 32}"; : "${CASES:=local,cfs,custom}"
		else
			: "${THREADS:=8 16}"; : "${CASES:=local,custom}"
		fi
		: "${NUMA_BENCHES:=$QUICK_BENCHES}"; : "${SCHED_REPEAT:=5}"
	fi
	: "${THREADS:=$(python3 tools/host_threads.py)}"
	: "${NUMA_BENCHES:=$(default_numa_benches)}"
	: "${CASES:=local,cfs,custom}"
	: "${SCHED_REPEAT:=10}"
}

# true if the process exists and is not a zombie
alive() { [[ -r /proc/$1/stat ]] && [[ $(awk '{print $3}' "/proc/$1/stat") != Z ]]; }

# Stop every other benchmark job: process groups running bench.py or run_matrix.sh, except our own
# group and the groups of our ancestors (sudo, the shell). Their schedulers die with the group.
kill_others() {
	local mypgid pid pgid args w0 w1 w2 a p g
	local -a ancestors=() apgids=() victims=()
	mypgid=$(ps -o pgid= -p $$ | tr -d ' ')
	p=$$
	while (( p > 1 )); do
		ancestors+=("$p"); apgids+=("$(ps -o pgid= -p "$p" | tr -d ' ')")
		p=$(ps -o ppid= -p "$p" | tr -d ' '); [[ -n $p ]] || break
	done
	while read -r pid pgid args; do
		[[ $pid == "$$" || $pgid == "$mypgid" ]] && continue
		for a in "${ancestors[@]}"; do [[ $pid == "$a" ]] && continue 2; done
		for g in "${apgids[@]}"; do [[ $pgid == "$g" ]] && continue 2; done
		read -r w0 w1 w2 _ <<<"$args"
		case ${w0##*/} in tail|grep|less|vim|vi|nano|cat|sed|awk|ps|pgrep|man) continue ;; esac
		if [[ ${w0##*/} == bench.py || ${w1##*/} == bench.py || ${w2##*/} == bench.py ||
		      ${w0##*/} == run_matrix.sh || ${w1##*/} == run_matrix.sh || ${w2##*/} == run_matrix.sh ]]; then
			victims+=("$pgid")
		fi
	done < <(ps -eo pid=,pgid=,args=)
	(( ${#victims[@]} )) || return 0
	for g in $(printf '%s\n' "${victims[@]}" | sort -u); do
		echo "[kill] stopping the benchmark job in process group $g"
		kill -TERM -- "-$g" 2>/dev/null || true
	done
	for _ in $(seq 1 50); do
		local left=0
		for g in $(printf '%s\n' "${victims[@]}" | sort -u); do
			kill -0 -- "-$g" 2>/dev/null && left=1
		done
		(( left )) || return 0
		sleep 0.2
	done
	for g in $(printf '%s\n' "${victims[@]}" | sort -u); do kill -KILL -- "-$g" 2>/dev/null || true; done
}

restore_governor() {
	local e
	for e in "${GOV_SAVED[@]:-}"; do
		[[ -n $e ]] && echo "${e#*=}" > "${e%%=*}" 2>/dev/null || true
	done
}

# Pin the cpufreq governor for the duration of the run (restored on exit, also on TERM/INT/HUP).
pin_governor() {
	local f
	[[ $GOVERNOR != keep && $EUID -eq 0 ]] || return 0
	for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
		[[ -w $f ]] || continue
		GOV_SAVED+=("$f=$(<"$f")")
		echo "$GOVERNOR" > "$f" 2>/dev/null || true
	done
	if (( ${#GOV_SAVED[@]} )); then
		trap 'exit 143' TERM INT HUP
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
		echo "repeat   : $REPEAT  threads: $THREADS  cases: $CASES  quick: $QUICK  prev: ${PREV_BIN:-none}  governor: $GOVERNOR  numa_opts: ${NUMA_OPTS:-none}"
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
		SCHED+=(--sched "numa=$NUMA_BIN -a $NUMA_OPTS")	# one run gives both timing and placement stats
	else
		SCHED+=(--sched "numa=$NUMA_BIN $NUMA_OPTS")
		if [[ $STATS == 1 ]]; then SCHED+=(--sched "numa_stats=$NUMA_BIN -a $NUMA_OPTS"); fi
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
	configure baseline; manifest baseline
	for t in $THREADS; do
		run "baseline_t$t" --bench "$NUMA_BENCHES" --threads "$t" --repeat "$REPEAT" -c local,remote,remote_far,cfs
	done
}

stage_baseline_st() {
	configure baseline; manifest baseline-st
	run baseline_st --bench "$ST_BENCHES" --repeat 10 -c local,remote,remote_far,cfs
}

stage_profile() {
	local csv=$OUT/profile/mpki.csv
	configure baseline; manifest profile
	mkdir -p "$OUT/profile"
	run profile_t16 --bench "$QUICK_BENCHES" --threads 16 --repeat 1 -c custom \
		--sched "prof=$NUMA_BIN -a -P $csv $NUMA_OPTS"
	python3 tools/report.py "$OUT" --profile-only || true
}

stage_sched() {   # $1 = milestone, e.g. m1
	local ms=$1 vs=(--vs cfs --vs custom_simple) flags=() cases=cfs,custom
	configure milestone "${ms#m}"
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
	configure milestone "$n"
	if [[ $CASES == *cfs* ]]; then vs+=(--vs cfs); fi
	if [[ $QUICK != 1 ]]; then vs+=(--vs custom_simple); fi
	if (( n >= 3 )) && [[ -z $NUMA_OPTS ]]; then
		echo "[warn] NUMA_OPTS is empty: scx_numa runs strict-only (no spill). After the profile stage use NUMA_OPTS='-A -m auto'" >&2
	fi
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
	kill_others
}

run_stage() {
	STAGE=$1
	case $STAGE in
		baseline)    stage_baseline ;;
		baseline-st) stage_baseline_st ;;
		profile)     stage_profile ;;
		all)         stage_baseline; stage_baseline_st
		             if [[ $EUID -eq 0 ]]; then need_scheds; stage_sched m1; stage_throughput m1; fi ;;
		*)           local ms=${STAGE%%-*} part=${STAGE#${STAGE%%-*}}
		             [[ $part == -throughput ]] || stage_sched "$ms"
		             [[ $part == -sched ]] || stage_throughput "$ms" ;;
	esac
}

case ${1:-} in
	status) status; exit 0 ;;
	stop)   stop; exit 0 ;;
	report) shift; exec python3 tools/report.py "$OUT" "$@" ;;
esac
(( $# )) || { usage; exit 1; }
for s in "$@"; do valid_stage "$s" || { echo "unknown stage '$s'" >&2; usage; exit 1; }; done

# Fail fast (before stopping anything or detaching) when a stage cannot work.
checked=0
for s in "$@"; do
	if is_milestone "$s" || [[ $s == profile ]]; then
		need_root "$s"; need_scheds
		if (( ! checked )); then resolve_numa_opts; checked=1; fi
	fi
done

if [[ ${RUN_MATRIX_FOREGROUND:-0} != 1 ]]; then
	kill_others
	mkdir -p "$OUT/logs"
	exec tools/detach.sh -p "$OUT/logs/$1.pid" "$OUT/logs/${1}_$(date +%Y%m%d_%H%M%S).log" \
		env RUN_MATRIX_FOREGROUND=1 "$ROOT/tools/run_matrix.sh" "$@"
fi

pin_governor
for s in "$@"; do run_stage "$s"; done
case $GATE_RC in
	0) verdict=pass ;; 1) verdict="FAIL" ;; 3) verdict="INCONCLUSIVE (noise above tolerance: rerun the noisy cells with more repeats)" ;;
	*) verdict="no data (status $GATE_RC)" ;;
esac
echo "done: $*, gate $verdict"
exit "$GATE_RC"
