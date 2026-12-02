/* Unit tests for locator.c: no root, no BPF, no NUMA hardware. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "locator.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_parse_maps(void)
{
	static const char maps[] =
		"55d0a0000000-55d0a0021000 r--p 00000000 08:01 1234   /usr/bin/prog\n"
		"55d0a0400000-55d0a0500000 rw-p 00000000 00:00 0      [heap]\n"
		"7f0000000000-7f0000400000 rw-p 00000000 00:00 0 \n"
		"7f0000400000-7f0000401000 rw-p 00000000 08:01 99     /lib/libc.so\n"
		"7f0000500000-7f0000501000 r-xp 00000000 00:00 0 \n"
		"7ffd00000000-7ffd00021000 rw-p 00000000 00:00 0      [stack]\n"
		"7f0000600000-7f0000700000 rw-p 00000000 00:00 0\n";
	static struct loc_regions rg;
	FILE *f = fmemopen((void *)maps, sizeof(maps) - 1, "r");

	CHECK(f != NULL, "fmemopen");
	loc_parse_maps(f, 4096, &rg);
	fclose(f);
	CHECK(rg.n == 3, "expected 3 regions (heap + 2 anonymous), got %d", rg.n);
	CHECK(rg.total_pages == 256 + 1024 + 256, "total pages %lu", rg.total_pages);
	CHECK(rg.r[0].start == 0x55d0a0400000UL, "first region is the heap");
}

static void test_pick_pages(void)
{
	static struct loc_regions rg = { .n = 2, .total_pages = 400,
		.r = { { 0x10000000, 100 }, { 0x20000000, 300 } } };
	void *pages[LOC_SAMPLES];
	uint64_t rng = 12345;
	int in_a = 0, total = 0;

	CHECK(loc_pick_pages(&(struct loc_regions){ 0 }, 4096, pages, 4, &rng) == 0, "empty -> 0");
	for (int round = 0; round < 16; round++) {
		loc_pick_pages(&rg, 4096, pages, LOC_SAMPLES, &rng);
		for (int i = 0; i < LOC_SAMPLES; i++) {
			unsigned long a = (unsigned long)pages[i];

			CHECK(a % 4096 == 0, "page aligned");
			if (a >= 0x10000000 && a < 0x10000000 + 100 * 4096UL)
				in_a++;
			else
				CHECK(a >= 0x20000000 && a < 0x20000000 + 300 * 4096UL, "inside a region");
			total++;
		}
	}
	/* region A holds 25% of the pages */
	CHECK(in_a > total * 20 / 100 && in_a < total * 30 / 100, "A share %d/%d", in_a, total);
}

static void test_decide(void)
{
	struct loc_params p = { .min_valid = 32, .min_conf = 60, .streak = 3 };
	struct loc_state st = LOC_STATE_INIT;
	struct home_info hi = { 0, 0 };
	unsigned n0[MAX_NODES] = { 200, 5, 0, 0 }, n2[MAX_NODES] = { 5, 0, 200, 0 };
	unsigned spread[MAX_NODES] = { 50, 50, 50, 50 }, few[MAX_NODES] = { 10, 0, 0, 0 };

	CHECK(loc_decide(&st, few, &p, &hi) == LOC_NONE, "too few pages -> no decision");
	CHECK(loc_decide(&st, n0, &p, &hi) == LOC_SET && hi.node == 0 && hi.conf == 97, "first home at once");
	CHECK(loc_decide(&st, n0, &p, &hi) == LOC_NONE, "stable -> nothing to publish");
	CHECK(loc_decide(&st, n2, &p, &hi) == LOC_NONE, "move needs persistence (1)");
	CHECK(loc_decide(&st, n0, &p, &hi) == LOC_NONE, "a single outlier is forgotten");
	CHECK(loc_decide(&st, n2, &p, &hi) == LOC_NONE && loc_decide(&st, n2, &p, &hi) == LOC_NONE, "streak 1,2");
	CHECK(loc_decide(&st, n2, &p, &hi) == LOC_SET && hi.node == 2, "moves after 3 consecutive scans");
	CHECK(loc_decide(&st, spread, &p, &hi) == LOC_NONE && loc_decide(&st, spread, &p, &hi) == LOC_NONE, "spread 1,2");
	CHECK(loc_decide(&st, spread, &p, &hi) == LOC_CLEAR && st.home == -1, "home removed after 3 spread scans");
	CHECK(loc_decide(&st, spread, &p, &hi) == LOC_NONE, "spread and no home: nothing");
}

struct rec { int sets, clears; int node[8]; int pid[8]; int cpid[8]; };
static int rec_set(void *c, uint32_t tgid, const struct home_info *h)
{
	struct rec *r = c;

	r->pid[r->sets] = (int)tgid;
	r->node[r->sets++] = (int)h->node;
	return 0;
}
static int rec_clear(void *c, uint32_t tgid)
{
	struct rec *r = c;

	r->cpid[r->clears++] = (int)tgid;
	return 0;
}
static int fake_sample(struct locator *L, int pid, unsigned counts[MAX_NODES])
{
	(void)L;
	if (pid == 111) { counts[2] = 250; counts[0] = 6; }
	else if (pid == 333) { counts[0] = 256; }
	else return -1;
	return 256;
}

static void write_statm(const char *root, int pid, unsigned long rss_pages)
{
	char d[512], f[600];
	FILE *fp;

	snprintf(d, sizeof(d), "%s/%d", root, pid);
	mkdir(d, 0755);
	snprintf(f, sizeof(f), "%s/statm", d);
	fp = fopen(f, "w");
	fprintf(fp, "%lu %lu 0 0 0 0 0\n", rss_pages * 2, rss_pages);
	fclose(fp);
}

struct hooks { int ticks, gones, gone_pid; };
static void hook_tick(void *c, int pid, const struct loc_state *st)
{
	struct hooks *h = c;

	(void)pid; (void)st;
	h->ticks++;
}
static void hook_gone(void *c, int pid)
{
	struct hooks *h = c;

	h->gones++;
	h->gone_pid = pid;
}

static void test_scan(void)
{
	struct hooks hooks = { 0, 0, 0 };
	char root[] = "/tmp/loc_test_XXXXXX";
	struct locator L;
	struct rec r;
	char cmd[600];

	memset(&r, 0, sizeof(r));
	if (!mkdtemp(root)) { failures++; printf("FAIL mkdtemp\n"); return; }
	write_statm(root, 111, 20000);	/* ~78 MiB */
	write_statm(root, 222, 100);	/* tiny: ignored */
	write_statm(root, 333, 20000);
	mkdir(strcat(strcpy(cmd, root), "/self"), 0755);	/* non-numeric entry */

	loc_init(&L);
	L.procroot = root;
	L.sample = fake_sample;
	L.set = rec_set;
	L.clear = rec_clear;
	L.ctx = &r;
	L.hook_ctx = &hooks;
	L.tick = hook_tick;
	L.gone = hook_gone;

	loc_scan(&L);
	CHECK(hooks.ticks == 2, "tick runs for each tracked process, got %d", hooks.ticks);
	CHECK(r.sets == 2, "two homes published, got %d", r.sets);
	for (int i = 0; i < r.sets; i++) {
		CHECK(r.pid[i] == 111 || r.pid[i] == 333, "only big processes (pid %d)", r.pid[i]);
		CHECK(r.node[i] == (r.pid[i] == 111 ? 2 : 0), "pid %d -> node %d", r.pid[i], r.node[i]);
	}
	loc_scan(&L);
	CHECK(r.sets == 2 && r.clears == 0, "second scan publishes nothing new");

	snprintf(cmd, sizeof(cmd), "rm -rf %s/333", root);
	if (system(cmd)) { failures++; printf("FAIL rm\n"); }
	loc_scan(&L);
	CHECK(r.clears == 1 && r.cpid[0] == 333, "exited process is un-published");
	CHECK(hooks.gones == 1 && hooks.gone_pid == 333, "gone hook fired for the exited process");

	loc_destroy(&L);
	CHECK(r.clears == 2 && r.cpid[1] == 111, "destroy un-publishes the rest");
	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	if (system(cmd)) { failures++; }
}

static void test_real_sample(void)
{
	struct locator L;
	unsigned counts[MAX_NODES] = { 0 };
	size_t len = 64UL << 20;
	char *buf = malloc(len);
	unsigned sum = 0;
	int valid;

	loc_init(&L);
	memset(buf, 1, len);			/* make the pages present */
	valid = loc_real_sample(&L, (int)getpid(), counts);
	if (valid < 0) {
		printf("skip real move_pages sampling (syscall unavailable here)\n");
		free(buf);
		return;
	}
	for (int n = 0; n < MAX_NODES; n++)
		sum += counts[n];
	CHECK((int)sum == valid && valid >= 64, "sampled %d pages (sum %u)", valid, sum);
	buf[0] = 2;				/* keep the buffer alive */
	free(buf);
}

int main(void)
{
	test_parse_maps();
	test_pick_pages();
	test_decide();
	test_scan();
	test_real_sample();
	if (failures)
		printf("%d locator test(s) FAILED\n", failures);
	else
		printf("ok   locator\n");
	return failures ? 1 : 0;
}
