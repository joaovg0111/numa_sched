#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "locator.h"

static uint64_t xorshift(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

int loc_parse_maps(FILE *f, unsigned long ps, struct loc_regions *out)
{
	char *line = NULL;
	size_t cap = 0;

	out->n = 0;
	out->total_pages = 0;
	while (getline(&line, &cap, f) > 0) {
		unsigned long s, e, off, ino, pages;
		char perms[8], dev[16];
		int nread = -1;
		const char *name;

		if (sscanf(line, "%lx-%lx %7s %lx %15s %lu %n", &s, &e, perms, &off, dev,
			   &ino, &nread) < 6)
			continue;
		if (strcmp(perms, "rw-p") != 0 || ino != 0)
			continue;
		name = nread > 0 ? line + nread : "";
		if (name[0] == '[' && strncmp(name, "[heap]", 6) != 0)
			continue;			/* [stack], [vvar], ... */
		if (e <= s || !ps)
			continue;
		pages = (e - s) / ps;
		if (!pages || out->n >= LOC_MAX_REGIONS)
			continue;
		out->r[out->n].start = s;
		out->r[out->n].pages = pages;
		out->n++;
		out->total_pages += pages;
	}
	free(line);
	return out->n;
}

int loc_pick_pages(const struct loc_regions *rg, unsigned long ps, void **pages,
		   int count, uint64_t *rng)
{
	if (!rg->n || !rg->total_pages)
		return 0;
	for (int i = 0; i < count; i++) {
		unsigned long r = xorshift(rng) % rg->total_pages;
		int k = 0;

		while (k < rg->n - 1 && r >= rg->r[k].pages) {
			r -= rg->r[k].pages;
			k++;
		}
		pages[i] = (void *)(rg->r[k].start + r * ps);
	}
	return count;
}

enum loc_action loc_decide(struct loc_state *st, const unsigned counts[MAX_NODES],
			   const struct loc_params *p, struct home_info *out)
{
	unsigned valid = 0, best = 0;
	int m = -1, conf;

	for (int n = 0; n < MAX_NODES; n++) {
		valid += counts[n];
		if (counts[n] > best) {
			best = counts[n];
			m = n;
		}
	}
	if (valid < p->min_valid || m < 0)
		return LOC_NONE;
	conf = (int)(100ULL * best / valid);

	if (conf < p->min_conf) {			/* memory is spread: no home */
		st->cand = -1;
		st->cand_streak = 0;
		if (st->home < 0) {
			st->spread_streak = 0;
			return LOC_NONE;
		}
		if (++st->spread_streak < p->streak)
			return LOC_NONE;
		st->home = -1;
		st->conf = 0;
		st->spread_streak = 0;
		return LOC_CLEAR;
	}
	st->spread_streak = 0;

	if (st->home == m) {				/* stable: refresh confidence if it moved */
		st->cand = -1;
		st->cand_streak = 0;
		if (abs(conf - st->conf) < 5)
			return LOC_NONE;
		st->conf = conf;
		out->node = m;
		out->conf = conf;
		return LOC_SET;
	}
	if (st->home >= 0) {				/* wants to move: demand persistence */
		if (st->cand != m) {
			st->cand = m;
			st->cand_streak = 0;
		}
		if (++st->cand_streak < p->streak)
			return LOC_NONE;
	}
	st->home = m;					/* first home is accepted immediately */
	st->conf = conf;
	st->cand = -1;
	st->cand_streak = 0;
	out->node = m;
	out->conf = conf;
	return LOC_SET;
}

int loc_real_sample(struct locator *L, int pid, unsigned counts[MAX_NODES])
{
	static struct loc_regions rg;		/* ~64 KiB, single-threaded use */
	unsigned long ps = sysconf(_SC_PAGESIZE);
	void *pages[LOC_SAMPLES];
	int status[LOC_SAMPLES];
	unsigned valid = 0;
	char path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%d/maps", L->procroot, pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	loc_parse_maps(f, ps, &rg);
	fclose(f);

	for (int round = 0; round < LOC_MAX_ROUNDS && valid < 64; round++) {
		int n = loc_pick_pages(&rg, ps, pages, LOC_SAMPLES, &L->rng);
		long rc;

		if (!n)
			break;
		/* nodes == NULL: only query, status[i] gets the node (or -errno) of page i */
		rc = syscall(SYS_move_pages, (long)pid, (unsigned long)n, pages, NULL, status, 0L);
		if (rc < 0)
			return -1;
		for (int i = 0; i < n; i++) {
			if (status[i] >= 0 && status[i] < MAX_NODES) {
				counts[status[i]]++;
				valid++;
			}
		}
	}
	return (int)valid;
}

static unsigned long read_rss_pages(const struct locator *L, int pid)
{
	char path[256];
	unsigned long size = 0, rss = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%d/statm", L->procroot, pid);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (fscanf(f, "%lu %lu", &size, &rss) != 2)
		rss = 0;
	fclose(f);
	return rss;
}

static struct loc_ent *find_ent(struct locator *L, int pid)
{
	for (int i = 0; i < L->nents; i++)
		if (L->ents[i].pid == pid)
			return &L->ents[i];
	return NULL;
}

static struct loc_ent *add_ent(struct locator *L, int pid)
{
	struct loc_ent init = { pid, 1, LOC_STATE_INIT };

	if (L->nents == L->cap) {
		int cap = L->cap ? L->cap * 2 : 64;
		struct loc_ent *n = realloc(L->ents, cap * sizeof(*n));

		if (!n)
			return NULL;
		L->ents = n;
		L->cap = cap;
	}
	L->ents[L->nents] = init;
	return &L->ents[L->nents++];
}

void loc_init(struct locator *L)
{
	memset(L, 0, sizeof(*L));
	L->procroot = "/proc";
	L->params.min_valid = 32;
	L->params.min_conf = 60;
	L->params.streak = 3;
	L->min_rss_mb = 32;
	L->rng = 0x9e3779b97f4a7c15ULL;
	L->sample = loc_real_sample;
}

void loc_scan(struct locator *L)
{
	unsigned long ps = sysconf(_SC_PAGESIZE);
	DIR *d = opendir(L->procroot);
	struct dirent *de;

	if (!d)
		return;
	for (int i = 0; i < L->nents; i++)
		L->ents[i].seen = 0;

	while ((de = readdir(d))) {
		unsigned counts[MAX_NODES] = { 0 };
		struct home_info hi = { 0, 0 };
		struct loc_ent *e;
		int pid, valid;

		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		pid = atoi(de->d_name);
		if ((read_rss_pages(L, pid) * ps >> 20) < L->min_rss_mb)
			continue;			/* small or gone: ignored (and dropped below) */
		e = find_ent(L, pid);
		if (!e)
			e = add_ent(L, pid);
		if (!e)
			continue;
		e->seen = 1;

		valid = L->sample(L, pid, counts);
		L->sampled++;
		if (valid < 0)
			continue;
		switch (loc_decide(&e->st, counts, &L->params, &hi)) {
		case LOC_SET:
			L->set(L->ctx, (uint32_t)pid, &hi);
			L->sets++;
			break;
		case LOC_CLEAR:
			L->clear(L->ctx, (uint32_t)pid);
			L->clears++;
			break;
		default:
			break;
		}
		if (L->tick)
			L->tick(L->hook_ctx, pid, &e->st);
	}
	closedir(d);

	/* processes that exited or shrank below the threshold */
	for (int i = 0; i < L->nents;) {
		if (L->ents[i].seen) {
			i++;
			continue;
		}
		if (L->ents[i].st.home >= 0) {
			L->clear(L->ctx, (uint32_t)L->ents[i].pid);
			L->clears++;
		}
		if (L->gone)
			L->gone(L->hook_ctx, L->ents[i].pid);
		L->ents[i] = L->ents[--L->nents];
	}
	L->scans++;
}

void loc_destroy(struct locator *L)
{
	for (int i = 0; i < L->nents; i++)
		if (L->ents[i].st.home >= 0)
			L->clear(L->ctx, (uint32_t)L->ents[i].pid);
	free(L->ents);
	L->ents = NULL;
	L->nents = L->cap = 0;
}
