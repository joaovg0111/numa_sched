/* scx_numa loader (M2). Run as root. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <stdarg.h>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>

#include "scx_numa.h"	/* also provides the u8..s64 typedefs the skeleton needs */
#include "topo.h"
#include "locator.h"
#include "scx_numa.bpf.skel.h"

static volatile sig_atomic_t exit_req;
static void sig_handler(int sig) { (void)sig; exit_req = 1; }

static int libbpf_print_fn(enum libbpf_print_level l, const char *f, va_list a)
{
	return l == LIBBPF_DEBUG ? 0 : vfprintf(stderr, f, a);
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int read_stats(struct scx_numa *skel, int ncpu, struct cpu_stats *sum)
{
	struct cpu_stats *v = calloc(ncpu, sizeof(*v));
	u32 key = 0;

	if (!v)
		return -1;
	if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.stats), &key, v)) {
		free(v);
		return -1;
	}
	memset(sum, 0, sizeof(*sum));
	for (int c = 0; c < ncpu; c++) {
		sum->runs += v[c].runs;
		sum->cpu_mig += v[c].cpu_mig;
		sum->node_mig += v[c].node_mig;
		sum->forced += v[c].forced;
		sum->homed += v[c].homed;
		sum->on_home += v[c].on_home;
		for (int n = 0; n < MAX_NODES; n++)
			sum->node_runs[n] += v[c].node_runs[n];
	}
	free(v);
	return 0;
}

static void print_stats(const char *prefix, const struct cpu_stats *s,
			const struct topo *t, int verbose)
{
	/* bench.py parses: [FINAL ]runs=N cpu_mig=N node_mig=N forced=N (extra fields may follow) */
	printf("%sruns=%llu cpu_mig=%llu node_mig=%llu forced=%llu homed=%llu on_home=%llu\n",
	       prefix, (unsigned long long)s->runs, (unsigned long long)s->cpu_mig,
	       (unsigned long long)s->node_mig, (unsigned long long)s->forced,
	       (unsigned long long)s->homed, (unsigned long long)s->on_home);
	if (verbose) {
		printf("%son_node:", prefix);
		for (int i = 0; i < t->nr_nodes; i++)
			printf(" n%d=%llu", t->node_ids[i],
			       (unsigned long long)s->node_runs[t->node_ids[i]]);
		printf("\n");
	}
	fflush(stdout);
}

static int home_set(void *ctx, uint32_t tgid, const struct home_info *h)
{
	return bpf_map_update_elem(*(int *)ctx, &tgid, h, BPF_ANY);
}

static int home_clear(void *ctx, uint32_t tgid)
{
	return bpf_map_delete_elem(*(int *)ctx, &tgid);
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-p <tgid>] [-a] [-s <slice_ms>] [-i <secs>] [-v] [-T]\n"
		"          [-N] [-D <ms>] [-R <MiB>] [-c <pct>]\n"
		"  -p tgid   collect stats only for this process (scheduling stays global)\n"
		"  -a        collect stats for all non-pinned tasks (small overhead)\n"
		"  -s ms     time slice in ms (default 5)\n"
		"  -i secs   print stats every N seconds (default: only at exit)\n"
		"  -v        also print per-node run counts and locator counters\n"
		"  -T        print the detected topology and exit (no BPF needed)\n"
		"  -N        no homing: behave like M1 (per-node queues, free stealing)\n"
		"  -D ms     memory locator scan interval (default 100)\n"
		"  -R MiB    only locate processes with at least this much resident memory (default 32)\n"
		"  -c pct    pages needed on one node to give a process a home (default 60)\n"
		"Without -p/-a no stats are collected and no 'runs=' line is printed.\n",
		p);
}

int main(int argc, char **argv)
{
	static struct topo t;
	static struct locator loc;
	struct scx_numa *skel;
	struct bpf_link *link;
	unsigned long pid = 0, interval = 0, scan_ms = 100, rss_mb = 32, conf = 60;
	double slice_ms = 5;
	int opt, err, all = 0, verbose = 0, topo_only = 0, use_home = 1;

	while ((opt = getopt(argc, argv, "p:as:i:vTNhD:R:c:")) != -1) {
		switch (opt) {
		case 'p': pid = strtoul(optarg, NULL, 0); break;
		case 'a': all = 1; break;
		case 's': slice_ms = atof(optarg); break;
		case 'i': interval = strtoul(optarg, NULL, 0); break;
		case 'v': verbose = 1; break;
		case 'T': topo_only = 1; break;
		case 'N': use_home = 0; break;
		case 'D': scan_ms = strtoul(optarg, NULL, 0); break;
		case 'R': rss_mb = strtoul(optarg, NULL, 0); break;
		case 'c': conf = strtoul(optarg, NULL, 0); break;
		default: usage(argv[0]); return opt == 'h' ? 0 : 1;
		}
	}
	if (slice_ms <= 0 || scan_ms == 0 || conf < 1 || conf > 100) {
		fprintf(stderr, "bad option value\n");
		return 1;
	}

	if (topo_load(&t))
		return 1;
	if (topo_only) {
		topo_print(&t, stdout);
		return 0;
	}

	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);
	libbpf_set_print(libbpf_print_fn);

	skel = scx_numa__open();
	if (!skel) { fprintf(stderr, "failed to open skeleton\n"); return 1; }

	skel->rodata->nr_nodes = t.nr_nodes;
	skel->rodata->target_tgid = pid;
	skel->rodata->track_all = all;
	skel->rodata->use_home = use_home;
	skel->rodata->slice_ns = (u64)(slice_ms * 1e6);
	{
		/* BPF side keeps at most MAX_NODE_CPUS CPUs per node */
		static u16 ncpus[MAX_NODES], cpus[MAX_NODES][MAX_NODE_CPUS];

		for (int n = 0; n < MAX_NODES; n++) {
			int cnt = t.node_ncpus[n];

			if (cnt > MAX_NODE_CPUS) {
				fprintf(stderr, "warning: node %d has %d CPUs, only %d used for homing\n",
					n, cnt, MAX_NODE_CPUS);
				cnt = MAX_NODE_CPUS;
			}
			ncpus[n] = cnt;
			memcpy(cpus[n], t.node_cpus[n], cnt * sizeof(u16));
		}
		memcpy((void *)skel->rodata->node_ncpus, ncpus, sizeof(ncpus));
		memcpy((void *)skel->rodata->node_cpus, cpus, sizeof(cpus));
	}
	memcpy((void *)skel->rodata->cpu_node, t.cpu_node, sizeof(t.cpu_node));
	memcpy((void *)skel->rodata->cpu_sibling, t.cpu_sibling, sizeof(t.cpu_sibling));
	memcpy((void *)skel->rodata->node_dist, t.node_dist, sizeof(t.node_dist));
	memcpy((void *)skel->rodata->node_order, t.node_order, sizeof(t.node_order));

	err = scx_numa__load(skel);
	if (err) {
		fprintf(stderr, "failed to load: %d (try `make check-kfuncs`)\n", err);
		scx_numa__destroy(skel);
		return 1;
	}
	link = bpf_map__attach_struct_ops(skel->maps.sn_ops);
	if (!link) {
		fprintf(stderr, "failed to attach struct_ops (root? sched_ext enabled?)\n");
		scx_numa__destroy(skel);
		return 1;
	}

	int ncpu = libbpf_num_possible_cpus();
	int collect = pid || all;
	int home_fd = bpf_map__fd(skel->maps.proc_home);

	loc_init(&loc);
	loc.min_rss_mb = rss_mb;
	loc.params.min_conf = (int)conf;
	loc.ctx = &home_fd;
	loc.set = home_set;
	loc.clear = home_clear;

	printf("scx_numa: nodes=%d cpus=%d smt=%d slice=%.2fms homing=%s stats=%s\n", t.nr_nodes,
	       t.nr_cpus, t.smt_ways, slice_ms, use_home ? "on" : "off",
	       pid ? "tgid" : all ? "all" : "off");
	fflush(stdout);

	long next_scan = now_ms();
	long next_stats = now_ms() + (long)interval * 1000;
	while (!exit_req && !skel->bss->exited) {
		struct timespec ts = { 0, 10 * 1000 * 1000 };
		long now = now_ms();

		if (use_home && now >= next_scan) {
			loc_scan(&loc);
			next_scan = now_ms() + (long)scan_ms;
		}
		if (collect && interval && now >= next_stats) {
			struct cpu_stats s;

			next_stats = now + (long)interval * 1000;
			if (!read_stats(skel, ncpu, &s))
				print_stats("", &s, &t, verbose);
		}
		nanosleep(&ts, NULL);
	}

	if (collect) {
		struct cpu_stats s;

		if (!read_stats(skel, ncpu, &s))
			print_stats("FINAL ", &s, &t, verbose);
	}
	if (verbose && use_home)
		printf("locator: scans=%lu sampled=%lu sets=%lu clears=%lu\n", loc.scans,
		       loc.sampled, loc.sets, loc.clears);
	loc_destroy(&loc);
	bpf_link__destroy(link);
	if (skel->bss->exited)
		fprintf(stderr, "scheduler exited: kind=%lld code=%lld reason=%s msg=%s\n",
			(long long)skel->bss->exit_kind, (long long)skel->bss->exit_code,
			skel->bss->exit_reason, skel->bss->exit_msg);
	scx_numa__destroy(skel);
	return 0;
}
