/*
 * Spill policy (M3). Decides, per homed process, whether it stays strict (all threads on the
 * home node) or is flex (threads spread over the physical cores of nearby nodes), and publishes
 * the per-thread node as tid -> node through callbacks (the loader writes the BPF map thread_home).
 *
 * Why spreading can pay: a node has few physical cores (8 here) and its SMT siblings give much
 * less than a core. A workload that tolerates remote memory (low LLC miss rate) gets more from an
 * idle remote core than from a busy home sibling; a memory/latency-bound one gets less.
 */
#ifndef SCX_NUMA_POLICY_H
#define SCX_NUMA_POLICY_H

#include <stdio.h>
#include <stdint.h>
#include "scx_numa.h"
#include "topo.h"
#include "locator.h"

#define POL_MAX_SPLIT 4

enum pol_class { POL_STRICT = 0, POL_FLEX = 1 };

struct pol_split {
	int n;				/* nodes used, node[0] is the home unless it got no thread */
	int node[POL_MAX_SPLIT];
	int count[POL_MAX_SPLIT];	/* threads on each */
};

/* Distance tier of @m seen from @home: 0 = home, 1 = nearest other nodes (equal distance share
 * a tier), 2 = next distance, ... */
int pol_tier(const struct topo *t, int home, int m);

/*
 * Spread @nthreads of a process homed on @home: first the physical cores of the home node, then
 * those of spill nodes (tier <= max_tier, nearest first), then the SMT siblings in the same
 * order, and any oversubscription proportionally to the CPUs of the nodes used.
 */
void pol_split(const struct topo *t, int home, int nthreads, int max_tier, struct pol_split *out);

/* Explicit overrides: process name (comm) -> class. */
struct pol_rule { char comm[16]; int cls; };
struct pol_rules { struct pol_rule r[64]; int n; };
int pol_rules_add(struct pol_rules *rs, const char *spec);		/* "gapbs_pr=flex"; 0 = ok */
int pol_rules_lookup(const struct pol_rules *rs, const char *comm);	/* class or -1 */

/* Class from the LLC misses per kilo-instruction, with hysteresis. */
struct pol_cls { int cls; int streak; };
int pol_classify(struct pol_cls *c, double mpki, double flex_below, double strict_above, int streak);

struct pol_assign { uint32_t tid; uint32_t node; };

struct pol_proc {
	int pid;
	struct pol_cls cls;
	struct pol_assign *as;		/* published thread assignments, sorted by tid */
	int nas, cap;
};

struct policy {
	const struct topo *topo;
	const char *procroot;
	int max_tier;			/* farthest tier threads may spill to (default 1) */
	int use_auto;			/* classify with mpki() (otherwise only rules can make a process flex) */
	double flex_below, strict_above;
	int streak;
	struct pol_rules rules;
	/* sinks and probes */
	int (*thread_set)(void *sink_ctx, uint32_t tid, uint32_t node);
	int (*thread_del)(void *sink_ctx, uint32_t tid);
	void *sink_ctx;
	double (*mpki)(void *ctx, int pid);		/* < 0: unavailable */
	void (*forget)(void *ctx, int pid);
	void *probe_ctx;
	FILE *profile;				/* optional CSV: time_s,pid,comm,threads,home,mpki,class */
	struct pol_proc *p;
	int np, cap;
	unsigned long sets, dels;
};

void pol_init(struct policy *P, const struct topo *t);
void pol_tick(struct policy *P, int pid, const struct loc_state *st);	/* locator tick hook */
void pol_gone(struct policy *P, int pid);				/* locator gone hook */
void pol_destroy(struct policy *P);

#endif
