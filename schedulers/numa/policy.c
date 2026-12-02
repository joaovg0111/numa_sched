#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include "policy.h"

int pol_tier(const struct topo *t, int home, int m)
{
	int d, seen[MAX_NODES], ns = 0;

	if (m == home)
		return 0;
	d = t->node_dist[home][m];
	for (int i = 0; i < t->nr_nodes; i++) {
		int o = t->node_ids[i], od, dup = 0;

		if (o == home)
			continue;
		od = t->node_dist[home][o];
		if (od >= d)
			continue;
		for (int k = 0; k < ns; k++)
			if (seen[k] == od)
				dup = 1;
		if (!dup)
			seen[ns++] = od;
	}
	return ns + 1;
}

static int min_int(int a, int b) { return a < b ? a : b; }

void pol_split(const struct topo *t, int home, int nthreads, int max_tier, struct pol_split *out)
{
	int smt = t->smt_ways > 0 ? t->smt_ways : 1;
	int cand[POL_MAX_SPLIT], cnt[POL_MAX_SPLIT] = { 0 }, cpus[POL_MAX_SPLIT], cores[POL_MAX_SPLIT];
	int ncand = 0, left = nthreads;

	cand[ncand++] = home;
	for (int k = 1; k < t->nr_nodes && ncand < POL_MAX_SPLIT; k++) {
		int m = t->node_order[home][k];

		if (pol_tier(t, home, m) <= max_tier)
			cand[ncand++] = m;
	}
	for (int i = 0; i < ncand; i++) {
		cpus[i] = t->node_ncpus[cand[i]];
		cores[i] = cpus[i] / smt > 0 ? cpus[i] / smt : 1;
	}
	for (int i = 0; i < ncand && left > 0; i++) {		/* pass 1: physical cores */
		int take = min_int(left, cores[i]);

		cnt[i] += take;
		left -= take;
	}
	for (int i = 0; i < ncand && left > 0; i++) {		/* pass 2: SMT siblings */
		int cap = cpus[i] - cnt[i], take;

		take = min_int(left, cap > 0 ? cap : 0);
		cnt[i] += take;
		left -= take;
	}
	if (left > 0) {						/* oversubscribed: proportional to CPUs */
		int total = 0, given = 0;

		for (int i = 0; i < ncand; i++)
			total += cpus[i];
		for (int i = 0; i < ncand; i++) {
			int add = total > 0 ? (int)((long)left * cpus[i] / total) : 0;

			cnt[i] += add;
			given += add;
		}
		cnt[0] += left - given;
	}
	out->n = 0;
	for (int i = 0; i < ncand; i++) {
		if (cnt[i] <= 0)
			continue;
		out->node[out->n] = cand[i];
		out->count[out->n] = cnt[i];
		out->n++;
	}
	if (!out->n) {
		out->n = 1;
		out->node[0] = home;
		out->count[0] = nthreads;
	}
}

int pol_rules_add(struct pol_rules *rs, const char *spec)
{
	const char *eq = strchr(spec, '=');
	size_t len;
	int cls;

	if (!eq || eq == spec || rs->n >= (int)(sizeof(rs->r) / sizeof(rs->r[0])))
		return -1;
	len = (size_t)(eq - spec);
	if (len >= sizeof(rs->r[0].comm))
		len = sizeof(rs->r[0].comm) - 1;
	if (!strcmp(eq + 1, "flex"))
		cls = POL_FLEX;
	else if (!strcmp(eq + 1, "strict"))
		cls = POL_STRICT;
	else
		return -1;
	memset(&rs->r[rs->n], 0, sizeof(rs->r[0]));
	memcpy(rs->r[rs->n].comm, spec, len);
	rs->r[rs->n].cls = cls;
	rs->n++;
	return 0;
}

int pol_rules_lookup(const struct pol_rules *rs, const char *comm)
{
	for (int i = 0; i < rs->n; i++)
		if (!strncmp(rs->r[i].comm, comm, sizeof(rs->r[i].comm) - 1) &&
		    !strcmp(rs->r[i].comm, comm))
			return rs->r[i].cls;
	return -1;
}

int pol_classify(struct pol_cls *c, double mpki, double flex_below, double strict_above, int streak)
{
	int want = c->cls;

	if (mpki < 0)
		return c->cls;			/* no measurement: keep the class */
	if (c->cls == POL_STRICT && mpki < flex_below)
		want = POL_FLEX;
	else if (c->cls == POL_FLEX && mpki > strict_above)
		want = POL_STRICT;
	if (want == c->cls) {
		c->streak = 0;
		return c->cls;
	}
	if (++c->streak >= streak) {
		c->cls = want;
		c->streak = 0;
	}
	return c->cls;
}

void pol_init(struct policy *P, const struct topo *t)
{
	memset(P, 0, sizeof(*P));
	P->topo = t;
	P->procroot = "/proc";
	P->max_tier = 1;
	P->flex_below = 1.0;
	P->strict_above = 3.0;
	P->streak = 3;
}

static struct pol_proc *find_proc(struct policy *P, int pid, int create)
{
	for (int i = 0; i < P->np; i++)
		if (P->p[i].pid == pid)
			return &P->p[i];
	if (!create)
		return NULL;
	if (P->np == P->cap) {
		int cap = P->cap ? P->cap * 2 : 32;
		struct pol_proc *n = realloc(P->p, cap * sizeof(*n));

		if (!n)
			return NULL;
		P->p = n;
		P->cap = cap;
	}
	memset(&P->p[P->np], 0, sizeof(P->p[0]));
	P->p[P->np].pid = pid;
	return &P->p[P->np++];
}

static void clear_assign(struct policy *P, struct pol_proc *pp)
{
	for (int i = 0; i < pp->nas; i++) {
		P->thread_del(P->sink_ctx, pp->as[i].tid);
		P->dels++;
	}
	pp->nas = 0;
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

/* Sorted TIDs of @pid; returns the count (0 if the process is gone). */
static int list_tids(const char *root, int pid, uint32_t **out)
{
	char path[256];
	struct dirent *de;
	uint32_t *v = NULL;
	int n = 0, cap = 0;
	DIR *d;

	snprintf(path, sizeof(path), "%s/%d/task", root, pid);
	d = opendir(path);
	if (!d)
		return 0;
	while ((de = readdir(d))) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		if (n == cap) {
			uint32_t *nv = realloc(v, (cap = cap ? cap * 2 : 64) * sizeof(*v));

			if (!nv)
				break;
			v = nv;
		}
		v[n++] = (uint32_t)atoi(de->d_name);
	}
	closedir(d);
	qsort(v, n, sizeof(*v), cmp_u32);
	*out = v;
	return n;
}

static void read_comm(const char *root, int pid, char *buf, size_t sz)
{
	char path[256];
	FILE *f;

	snprintf(buf, sz, "?");
	snprintf(path, sizeof(path), "%s/%d/comm", root, pid);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fgets(buf, (int)sz, f))
		buf[strcspn(buf, "\n")] = 0;
	fclose(f);
}

/* Publish @nn (sorted by tid) replacing pp->as, sending only the differences. */
static void publish(struct policy *P, struct pol_proc *pp, const struct pol_assign *nn, int n)
{
	struct pol_assign *old = pp->as;
	int i = 0, j = 0, nold = pp->nas;
	struct pol_assign *fresh = malloc((n ? n : 1) * sizeof(*fresh));

	if (!fresh)
		return;
	memcpy(fresh, nn, n * sizeof(*fresh));
	while (i < nold || j < n) {
		if (j >= n || (i < nold && old[i].tid < nn[j].tid)) {
			P->thread_del(P->sink_ctx, old[i].tid);
			P->dels++;
			i++;
		} else if (i >= nold || nn[j].tid < old[i].tid) {
			P->thread_set(P->sink_ctx, nn[j].tid, nn[j].node);
			P->sets++;
			j++;
		} else {
			if (old[i].node != nn[j].node) {
				P->thread_set(P->sink_ctx, nn[j].tid, nn[j].node);
				P->sets++;
			}
			i++;
			j++;
		}
	}
	free(old);
	pp->as = fresh;
	pp->nas = pp->cap = n;
}

void pol_tick(struct policy *P, int pid, const struct loc_state *st)
{
	struct pol_proc *pp = find_proc(P, pid, 1);
	struct pol_assign *as;
	struct pol_split sp;
	uint32_t *tids = NULL;
	char comm[32];
	double mpki = -1;
	int rule, nthr, k = 0;

	if (!pp)
		return;
	if (st->home < 0) {
		clear_assign(P, pp);
		return;
	}
	read_comm(P->procroot, pid, comm, sizeof(comm));
	rule = pol_rules_lookup(&P->rules, comm);
	if (P->mpki && (P->use_auto || P->profile))
		mpki = P->mpki(P->probe_ctx, pid);
	if (rule >= 0)
		pp->cls.cls = rule;
	else if (P->use_auto)
		pol_classify(&pp->cls, mpki, P->flex_below, P->strict_above, P->streak);

	nthr = list_tids(P->procroot, pid, &tids);
	if (P->profile) {
		struct timespec ts;

		clock_gettime(CLOCK_MONOTONIC, &ts);
		fprintf(P->profile, "%.2f,%d,%s,%d,%d,%.3f,%s\n", ts.tv_sec + ts.tv_nsec / 1e9, pid, comm,
			nthr, st->home, mpki, pp->cls.cls == POL_FLEX ? "flex" : "strict");
		fflush(P->profile);
	}
	if (pp->cls.cls != POL_FLEX || nthr == 0) {
		free(tids);
		clear_assign(P, pp);
		return;
	}
	pol_split(P->topo, st->home, nthr, P->max_tier, &sp);
	if (sp.n <= 1) {					/* nothing to spill: the home covers it */
		free(tids);
		clear_assign(P, pp);
		return;
	}
	as = malloc(nthr * sizeof(*as));
	if (!as) {
		free(tids);
		return;
	}
	for (int s = 0, j = 0; s < sp.n; s++)			/* lowest TIDs first on the home node */
		for (int c = 0; c < sp.count[s] && j < nthr; c++, j++, k++) {
			as[j].tid = tids[j];
			as[j].node = (uint32_t)sp.node[s];
		}
	publish(P, pp, as, k);
	free(as);
	free(tids);
}

void pol_gone(struct policy *P, int pid)
{
	struct pol_proc *pp = find_proc(P, pid, 0);

	if (P->forget)
		P->forget(P->probe_ctx, pid);
	if (!pp)
		return;
	clear_assign(P, pp);
	free(pp->as);
	*pp = P->p[--P->np];
}

void pol_destroy(struct policy *P)
{
	for (int i = 0; i < P->np; i++)
		free(P->p[i].as);
	free(P->p);
	P->p = NULL;
	P->np = P->cap = 0;
}
