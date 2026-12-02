/*
 * Per-process LLC-misses-per-kilo-instruction (MPKI) from hardware counters. Counting mode, one
 * pair of counters (instructions, cache-misses) per thread, summed over the process; threads
 * that appear or vanish are tracked at every sample. Needs root (or perf_event_paranoid <= 0)
 * and a PMU (bare metal; many VMs have none). Everything degrades to "unavailable" (-1).
 */
#ifndef SCX_NUMA_PMU_H
#define SCX_NUMA_PMU_H

#include <stdint.h>

#define PMU_MIN_INSTR 10000000ULL	/* instructions needed in a window before the ratio is trusted */

/* 0 if counters can be opened on this host, -1 otherwise (prints the reason once). */
int pmu_init(void);

/* MPKI over the window since the previous call for @pid; -1 if unavailable or too little work. */
double pmu_sample(int pid);

/* Release the counters of a process that is gone. */
void pmu_forget(int pid);

void pmu_shutdown(void);

#endif
