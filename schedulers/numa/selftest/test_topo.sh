#!/usr/bin/env bash
# Topology parser tests against fake sysfs trees. No root, no BPF toolchain.
set -u
cd "$(dirname "$0")/.."
make -s topo_tool >/dev/null || { echo "build failed"; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail=0

check() {   # check <fixture> <expected line fragment>...
	local fx=$1; shift
	python3 selftest/mkfake.py "$fx" "$tmp/$fx" || { echo "FAIL $fx: fixture"; fail=1; return; }
	local out; out=$(SCX_NUMA_SYSROOT="$tmp/$fx" ./topo_tool 2>&1)
	for want in "$@"; do
		if ! grep -qF -- "$want" <<<"$out"; then
			echo "FAIL $fx: missing '$want'"; echo "$out" | sed 's/^/    /'; fail=1; return
		fi
	done
	echo "ok   $fx"
}

check ring4 "nodes=4 cpus=64 smt_ways=2" "node 0: 16 cpus (8 cores) : 0,4,8" \
	"home 0: 0 | 1 3 | 2" "home 1: 1 | 0 2 | 3" "home 3: 3 | 0 2 | 1" "0<->32"
check haswell2 "nodes=2 cpus=32 smt_ways=2" "0-7,16-23" "home 0: 0 | 1" "0<->16"
check memonly "nodes=2 cpus=4 smt_ways=1" "home 0: 0 | 1" "node 1: 2 cpus"
check nosmt "nodes=2 cpus=8 smt_ways=1" "0<->-1"
check sparse "nodes=2 cpus=4" "home 0: 0 | 2" "home 2: 2 | 0"

# a machine without NUMA sysfs must fail cleanly, not crash
if SCX_NUMA_SYSROOT="$tmp/none" ./topo_tool >/dev/null 2>&1; then
	echo "FAIL empty: expected failure"; fail=1
else
	echo "ok   empty"
fi
exit $fail
