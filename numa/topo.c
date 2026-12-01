#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include "topo.h"

static const char *root(void)
{
	const char *r = getenv("SCX_NUMA_SYSROOT");
	return r ? r : "";
}

static int read_file(char *buf, size_t sz, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

#include <stdarg.h>
static int read_file(char *buf, size_t sz, const char *fmt, ...)
{
	char rel[256], path[512];
	va_list ap;
	FILE *f;

	va_start(ap, fmt);
	vsnprintf(rel, sizeof(rel), fmt, ap);
	va_end(ap);
	snprintf(path, sizeof(path), "%s%s", root(), rel);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, sz, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

/* Parse "0-3,8,10-11" calling cb(cpu, arg) for each CPU. */
static void parse_list(char *s, void (*cb)(int, void *), void *arg)
{
	for (char *tok = strtok(s, ",\n"); tok; tok = strtok(NULL, ",\n")) {
		int lo, hi;

		if (sscanf(tok, "%d-%d", &lo, &hi) != 2) {
			if (sscanf(tok, "%d", &lo) != 1)
				continue;
			hi = lo;
		}
		for (int c = lo; c <= hi; c++)
			cb(c, arg);
	}
}

struct node_acc {
	struct topo *t;
	int node;
	int overflow;
};

static void add_cpu(int cpu, void *arg)
{
	struct node_acc *a = arg;
	struct topo *t = a->t;

	if (cpu < 0 || cpu >= MAX_CPUS) {
		a->overflow = 1;
		return;
	}
	t->cpu_node[cpu] = a->node;
	t->node_cpus[a->node][t->node_ncpus[a->node]++] = cpu;
	t->nr_cpus++;
}

struct sib_acc {
	int cpu, first, prev, next, n, seen_self;
};

static void sib_cb(int c, void *arg)
{
	struct sib_acc *s = arg;

	if (s->n == 0)
		s->first = c;
	s->n++;
	if (s->seen_self && s->next < 0)
		s->next = c;
	if (c == s->cpu)
		s->seen_self = 1;
}

static int cmp_ctx_node;
static const struct topo *cmp_ctx_topo;

static int cmp_nodes(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;
	int dx = x == cmp_ctx_node ? -1 : cmp_ctx_topo->node_dist[cmp_ctx_node][x];
	int dy = y == cmp_ctx_node ? -1 : cmp_ctx_topo->node_dist[cmp_ctx_node][y];

	if (dx != dy)
		return dx - dy;
	return x - y;
}

int topo_load(struct topo *t)
{
	char buf[4096];

	memset(t, 0, sizeof(*t));
	for (int c = 0; c < MAX_CPUS; c++)
		t->cpu_sibling[c] = -1;

	for (int n = 0; n < MAX_NODES; n++) {
		struct node_acc a = { t, n, 0 };

		if (read_file(buf, sizeof(buf), "/sys/devices/system/node/node%d/cpulist", n))
			continue;
		parse_list(buf, add_cpu, &a);
		if (a.overflow)
			fprintf(stderr, "warning: node %d has CPUs >= MAX_CPUS (%d), ignored\n",
				n, MAX_CPUS);
		if (t->node_ncpus[n])
			t->node_ids[t->nr_nodes++] = n;	/* memory-only nodes are skipped */
	}
	if (!t->nr_nodes) {
		fprintf(stderr, "no NUMA node with CPUs found under /sys/devices/system/node\n");
		return -1;
	}
	if (read_file(buf, sizeof(buf), "/sys/devices/system/node/node%d/cpulist", MAX_NODES) == 0)
		fprintf(stderr, "warning: more than %d NUMA nodes, extra nodes ignored\n", MAX_NODES);

	/* SMT siblings */
	t->smt_ways = 1;
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i];

		for (int j = 0; j < t->node_ncpus[n]; j++) {
			int c = t->node_cpus[n][j];
			struct sib_acc s = { c, -1, -1, -1, 0, 0 };

			if (read_file(buf, sizeof(buf),
				      "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", c))
				continue;
			parse_list(buf, sib_cb, &s);
			if (s.n > 1) {
				t->cpu_sibling[c] = s.next >= 0 ? s.next : s.first;
				if (s.n > t->smt_ways)
					t->smt_ways = s.n;
			}
		}
	}

	/* Distances */
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i];
		char *p;
		int idx = 0;

		if (read_file(buf, sizeof(buf), "/sys/devices/system/node/node%d/distance", n))
			continue;
		for (p = strtok(buf, " \n"); p; p = strtok(NULL, " \n"), idx++)
			if (idx < MAX_NODES)
				t->node_dist[n][idx] = atoi(p);
	}

	/* Nearest-first order, self first, populated nodes only */
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i];
		int ord[MAX_NODES];

		for (int j = 0; j < t->nr_nodes; j++)
			ord[j] = t->node_ids[j];
		cmp_ctx_node = n;
		cmp_ctx_topo = t;
		qsort(ord, t->nr_nodes, sizeof(int), cmp_nodes);
		for (int j = 0; j < t->nr_nodes; j++)
			t->node_order[n][j] = ord[j];
	}
	return 0;
}

static void print_ranges(const struct topo *t, int n, FILE *out)
{
	int first = -1, prev = -1;
	const char *sep = "";
	u16 sorted[MAX_CPUS];
	int cnt = t->node_ncpus[n];

	memcpy(sorted, t->node_cpus[n], cnt * sizeof(u16));
	for (int i = 0; i < cnt; i++)		/* insertion sort, small */
		for (int j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) {
			u16 x = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = x;
		}
	for (int i = 0; i <= cnt; i++) {
		int c = i < cnt ? sorted[i] : -2;

		if (first >= 0 && c != prev + 1) {
			if (first == prev)
				fprintf(out, "%s%d", sep, first);
			else
				fprintf(out, "%s%d-%d", sep, first, prev);
			sep = ",";
			first = -1;
		}
		if (c >= 0 && first < 0)
			first = c;
		prev = c;
	}
}

void topo_print(const struct topo *t, FILE *out)
{
	fprintf(out, "nodes=%d cpus=%d smt_ways=%d\n", t->nr_nodes, t->nr_cpus, t->smt_ways);
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i];

		fprintf(out, "node %d: %d cpus (%d cores) : ", n, t->node_ncpus[n],
			t->node_ncpus[n] / t->smt_ways);
		print_ranges(t, n, out);
		fprintf(out, "\n");
	}
	fprintf(out, "distances:\n      ");
	for (int i = 0; i < t->nr_nodes; i++)
		fprintf(out, "%4d", t->node_ids[i]);
	fprintf(out, "\n");
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i];

		fprintf(out, "  %3d:", n);
		for (int j = 0; j < t->nr_nodes; j++)
			fprintf(out, "%4d", t->node_dist[n][t->node_ids[j]]);
		fprintf(out, "\n");
	}
	fprintf(out, "spill tiers (nearest first; nodes at equal distance share a tier):\n");
	for (int i = 0; i < t->nr_nodes; i++) {
		int n = t->node_ids[i], last = -1;

		fprintf(out, "  home %d:", n);
		for (int j = 0; j < t->nr_nodes; j++) {
			int m = t->node_order[n][j];
			int d = t->node_dist[n][m];

			if (j && d != last)
				fprintf(out, " |");
			fprintf(out, " %d", m);
			last = d;
		}
		fprintf(out, "\n");
	}
	fprintf(out, "smt siblings (first 8 cpus of node %d):", t->node_ids[0]);
	for (int j = 0; j < 8 && j < t->node_ncpus[t->node_ids[0]]; j++) {
		int c = t->node_cpus[t->node_ids[0]][j];

		fprintf(out, " %d<->%d", c, t->cpu_sibling[c]);
	}
	fprintf(out, "\n");
}
