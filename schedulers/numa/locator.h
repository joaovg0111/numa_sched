/*
 * Memory locator: decides each large process's home NUMA node from where its pages are.
 *
 * Pages are sampled with move_pages(pid, ..., nodes=NULL, ...) (a query, nothing moves), the
 * majority node becomes the process's home, and a hysteresis keeps it from flapping. Results
 * are published through callbacks (the loader writes the BPF map; tests record the calls).
 */
#ifndef SCX_NUMA_LOCATOR_H
#define SCX_NUMA_LOCATOR_H

#include <stdio.h>
#include <stdint.h>
#include "scx_numa.h"

#define LOC_MAX_REGIONS 4096
#define LOC_SAMPLES     256	/* pages sampled per round */
#define LOC_MAX_ROUNDS  4	/* rounds, stops early once enough pages were present */

struct loc_region { unsigned long start; unsigned long pages; };
struct loc_regions {
	struct loc_region r[LOC_MAX_REGIONS];
	int n;
	unsigned long total_pages;
};

/* Parse /proc/PID/maps: keeps anonymous private writable mappings (and [heap]). Returns count. */
int loc_parse_maps(FILE *f, unsigned long page_size, struct loc_regions *out);

/* Pick @count page addresses uniformly over the regions. Returns count (0 if no regions). */
int loc_pick_pages(const struct loc_regions *rg, unsigned long page_size,
		   void **pages, int count, uint64_t *rng);

struct loc_params {
	unsigned min_valid;	/* sampled pages that must be present before deciding */
	int min_conf;		/* % of pages on the majority node needed to have a home */
	int streak;		/* consecutive scans before a home change / removal */
};

struct loc_state {
	int home;		/* published home node, -1 = none */
	int conf;
	int cand;		/* node that wants to become the new home, -1 = none */
	int cand_streak;
	int spread_streak;	/* consecutive scans without a majority */
};

enum loc_action { LOC_NONE = 0, LOC_SET = 1, LOC_CLEAR = 2 };

#define LOC_STATE_INIT { -1, 0, -1, 0, 0 }

/* Fold one sample (@counts per node) into @st; LOC_SET fills @out, LOC_CLEAR removes the home. */
enum loc_action loc_decide(struct loc_state *st, const unsigned counts[MAX_NODES],
			   const struct loc_params *p, struct home_info *out);

struct loc_ent { int pid; int seen; struct loc_state st; };

struct locator {
	const char *procroot;			/* "/proc" (tests use a fake tree) */
	struct loc_params params;
	unsigned min_rss_mb;			/* ignore processes smaller than this */
	uint64_t rng;
	/* sampler: counts per node, returns pages present (>= 0) or -1 on error */
	int (*sample)(struct locator *L, int pid, unsigned counts[MAX_NODES]);
	int (*set)(void *ctx, uint32_t tgid, const struct home_info *h);
	int (*clear)(void *ctx, uint32_t tgid);
	void *ctx;
	/* optional hooks (policy layer): tick runs for every tracked process on every scan, with
	 * st->home == -1 if it has no home; gone runs when a process disappears or shrinks */
	void (*tick)(void *hook_ctx, int pid, const struct loc_state *st);
	void (*gone)(void *hook_ctx, int pid);
	void *hook_ctx;
	struct loc_ent *ents;
	int nents, cap;
	unsigned long scans, sampled, sets, clears;
};

void loc_init(struct locator *L);	/* defaults + real move_pages sampler */
void loc_scan(struct locator *L);	/* one pass over all processes */
void loc_destroy(struct locator *L);	/* un-publishes every home, frees memory */

/* The real sampler (public so it can be tested on the current process). */
int loc_real_sample(struct locator *L, int pid, unsigned counts[MAX_NODES]);

#endif
