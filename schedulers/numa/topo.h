#ifndef SCX_NUMA_TOPO_H
#define SCX_NUMA_TOPO_H

#include <stdio.h>
#include "scx_numa.h"

struct topo {
	int nr_nodes;				/* populated nodes (have >= 1 CPU) */
	int nr_cpus;				/* CPUs assigned to a node */
	int smt_ways;				/* hardware threads per core (1 = no SMT) */
	int node_ids[MAX_NODES];		/* populated node ids, ascending */
	u16 cpu_node[MAX_CPUS];
	s16 cpu_sibling[MAX_CPUS];		/* next SMT sibling, -1 if none */
	u16 node_ncpus[MAX_NODES];
	u16 node_cpus[MAX_NODES][MAX_CPUS];
	u16 node_dist[MAX_NODES][MAX_NODES];	/* SLIT distance, 0 if unknown */
	u16 node_order[MAX_NODES][MAX_NODES];	/* populated nodes, nearest first, self first */
};

/*
 * Read the topology from sysfs. If $SCX_NUMA_SYSROOT is set it is prepended
 * to /sys/... (used for testing against a fake tree).
 * Returns 0 on success, -1 on failure (message on stderr).
 */
int topo_load(struct topo *t);

/* Human-readable dump: nodes, cores, distance matrix, spill tiers. */
void topo_print(const struct topo *t, FILE *out);

#endif
