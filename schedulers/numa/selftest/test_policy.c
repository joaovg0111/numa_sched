/* Unit tests for policy.c: no root, no BPF, no NUMA hardware, no PMU. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "policy.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The 4-socket ring: 16 CPUs (8 cores x SMT2) per node, adjacent 20, opposite 30. */
static void ring4(struct topo *t)
{
	static const int d[4][4] = { { 10, 20, 30, 20 }, { 20, 10, 20, 30 }, { 30, 20, 10, 20 }, { 20, 30, 20, 10 } };
	static const int order[4][4] = { { 0, 1, 3, 2 }, { 1, 0, 2, 3 }, { 2, 1, 3, 0 }, { 3, 0, 2, 1 } };

	memset(t, 0, sizeof(*t));
	t->nr_nodes = 4;
	t->smt_ways = 2;
	for (int i = 0; i < 4; i++) {
		t->node_ids[i] = i;
		t->node_ncpus[i] = 16;
		for (int j = 0; j < 4; j++) {
			t->node_dist[i][j] = d[i][j];
			t->node_order[i][j] = order[i][j];
		}
	}
}

static void test_tier(void)
{
	struct topo t;

	ring4(&t);
	CHECK(pol_tier(&t, 0, 0) == 0, "home is tier 0");
	CHECK(pol_tier(&t, 0, 1) == 1 && pol_tier(&t, 0, 3) == 1, "adjacent nodes are tier 1");
	CHECK(pol_tier(&t, 0, 2) == 2, "the opposite node is tier 2");
	CHECK(pol_tier(&t, 1, 3) == 2, "1 -> 3 is also two hops");
}

static void check_split(const struct topo *t, int n, int tier, int exp_n, const int *nodes, const int *counts)
{
	struct pol_split s;
	int sum = 0;

	pol_split(t, 0, n, tier, &s);
	for (int i = 0; i < s.n; i++)
		sum += s.count[i];
	CHECK(sum == n, "split of %d threads sums to %d", n, sum);
	CHECK(s.n == exp_n, "split of %d threads (tier %d): %d nodes, want %d", n, tier, s.n, exp_n);
	for (int i = 0; i < s.n && i < exp_n; i++)
		CHECK(s.node[i] == nodes[i] && s.count[i] == counts[i], "split %d: slot %d is node %d x%d, want node %d x%d",
		      n, i, s.node[i], s.count[i], nodes[i], counts[i]);
}

static void test_split(void)
{
	struct topo t;

	ring4(&t);
	check_split(&t, 4, 1, 1, (int[]){ 0 }, (int[]){ 4 });			/* fits on the home cores */
	check_split(&t, 8, 1, 1, (int[]){ 0 }, (int[]){ 8 });
	check_split(&t, 16, 1, 2, (int[]){ 0, 1 }, (int[]){ 8, 8 });		/* 8 home cores + 8 on node 1 */
	check_split(&t, 12, 1, 2, (int[]){ 0, 1 }, (int[]){ 8, 4 });
	check_split(&t, 32, 1, 3, (int[]){ 0, 1, 3 }, (int[]){ 16, 8, 8 });	/* cores of 3 nodes, rest on home SMT */
	check_split(&t, 64, 1, 3, (int[]){ 0, 1, 3 }, (int[]){ 22, 21, 21 });	/* all 3 nodes full, rest proportional */
	check_split(&t, 24, 0, 1, (int[]){ 0 }, (int[]){ 24 });			/* tier 0: never leave home */
	check_split(&t, 32, 2, 4, (int[]){ 0, 1, 3, 2 }, (int[]){ 8, 8, 8, 8 });	/* far node allowed: 4 nodes x 8 cores */
}

static void test_rules_and_classifier(void)
{
	struct pol_rules rs = { .n = 0 };
	struct pol_cls c = { POL_STRICT, 0 };

	CHECK(pol_rules_add(&rs, "gapbs_pr=flex") == 0 && pol_rules_add(&rs, "stream_omp=strict") == 0, "valid rules");
	CHECK(pol_rules_add(&rs, "x=maybe") != 0 && pol_rules_add(&rs, "=flex") != 0 && pol_rules_add(&rs, "noequals") != 0,
	      "invalid rules rejected");
	CHECK(pol_rules_lookup(&rs, "gapbs_pr") == POL_FLEX, "flex rule");
	CHECK(pol_rules_lookup(&rs, "stream_omp") == POL_STRICT, "strict rule");
	CHECK(pol_rules_lookup(&rs, "gapbs") == -1 && pol_rules_lookup(&rs, "gapbs_pr2") == -1, "exact match only");

	CHECK(pol_classify(&c, -1, 1, 3, 3) == POL_STRICT, "no measurement keeps the class");
	CHECK(pol_classify(&c, 0.5, 1, 3, 3) == POL_STRICT && pol_classify(&c, 0.5, 1, 3, 3) == POL_STRICT, "streak 1, 2");
	CHECK(pol_classify(&c, 0.5, 1, 3, 3) == POL_FLEX, "flex after 3 low-MPKI windows");
	CHECK(pol_classify(&c, 2.0, 1, 3, 3) == POL_FLEX, "inside the hysteresis band: unchanged");
	CHECK(pol_classify(&c, 5.0, 1, 3, 3) == POL_FLEX && pol_classify(&c, 0.5, 1, 3, 3) == POL_FLEX, "a lone outlier is forgotten");
	pol_classify(&c, 5.0, 1, 3, 3);
	pol_classify(&c, 5.0, 1, 3, 3);
	CHECK(pol_classify(&c, 5.0, 1, 3, 3) == POL_STRICT, "back to strict after 3 high-MPKI windows");
}

struct sink { int sets, dels; uint32_t node_of[64]; int has[64]; };
static int sink_set(void *c, uint32_t tid, uint32_t node)
{
	struct sink *s = c;

	s->sets++;
	s->node_of[tid % 64] = node;
	s->has[tid % 64] = 1;
	return 0;
}
static int sink_del(void *c, uint32_t tid)
{
	struct sink *s = c;

	s->dels++;
	s->has[tid % 64] = 0;
	return 0;
}

static void make_proc(const char *root, int pid, const char *comm, int first_tid, int nthreads)
{
	char p[600];
	FILE *f;

	snprintf(p, sizeof(p), "%s/%d", root, pid);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/%d/comm", root, pid);
	f = fopen(p, "w");
	fprintf(f, "%s\n", comm);
	fclose(f);
	snprintf(p, sizeof(p), "%s/%d/task", root, pid);
	mkdir(p, 0755);
	for (int i = 0; i < nthreads; i++) {
		snprintf(p, sizeof(p), "%s/%d/task/%d", root, pid, first_tid + i);
		mkdir(p, 0755);
	}
}

static void test_tick(void)
{
	char root[] = "/tmp/pol_test_XXXXXX", cmd[600];
	struct loc_state st = LOC_STATE_INIT, none = LOC_STATE_INIT;
	struct policy P;
	struct topo t;
	struct sink sk;
	int at0 = 0, at1 = 0;

	memset(&sk, 0, sizeof(sk));
	ring4(&t);
	if (!mkdtemp(root)) { failures++; printf("FAIL mkdtemp\n"); return; }
	make_proc(root, 100, "gapbs_pr", 100, 16);	/* tids 100..115 */
	make_proc(root, 200, "stream_omp", 200, 16);

	pol_init(&P, &t);
	P.procroot = root;
	P.thread_set = sink_set;
	P.thread_del = sink_del;
	P.sink_ctx = &sk;
	pol_rules_add(&P.rules, "gapbs_pr=flex");

	st.home = 0;
	pol_tick(&P, 200, &st);
	CHECK(sk.sets == 0, "strict process (no rule, no -A): nothing published");

	pol_tick(&P, 100, &st);
	CHECK(sk.sets == 16, "flex process: all 16 threads published, got %d", sk.sets);
	for (int tid = 100; tid < 116; tid++) {
		CHECK(sk.has[tid % 64], "tid %d published", tid);
		if (sk.node_of[tid % 64] == 0) at0++; else if (sk.node_of[tid % 64] == 1) at1++;
	}
	CHECK(at0 == 8 && at1 == 8, "8 threads on node 0 and 8 on node 1, got %d/%d", at0, at1);
	CHECK(sk.node_of[100 % 64] == 0 && sk.node_of[115 % 64] == 1, "lowest tids stay home, highest spill");

	pol_tick(&P, 100, &st);
	CHECK(sk.sets == 16 && sk.dels == 0, "an unchanged tick publishes nothing (sets=%d dels=%d)", sk.sets, sk.dels);

	snprintf(cmd, sizeof(cmd), "rmdir %s/100/task/114 %s/100/task/115", root, root);
	if (system(cmd)) failures++;
	pol_tick(&P, 100, &st);
	CHECK(sk.dels == 2 && sk.sets == 16, "the 2 exited threads are withdrawn, nothing else changes (sets=%d dels=%d)", sk.sets, sk.dels);

	snprintf(cmd, sizeof(cmd), "for i in 114 115; do mkdir -p %s/100/task/$i; done", root);
	if (system(cmd)) failures++;
	pol_tick(&P, 100, &none);			/* home lost: everything is withdrawn */
	CHECK(!sk.has[100 % 64] && !sk.has[110 % 64], "home lost -> thread assignments withdrawn");

	st.home = 0;
	pol_tick(&P, 100, &st);
	pol_gone(&P, 100);
	CHECK(!sk.has[100 % 64] && !sk.has[115 % 64], "process gone -> assignments withdrawn");

	pol_destroy(&P);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	if (system(cmd)) failures++;
}

int main(void)
{
	test_tier();
	test_split();
	test_rules_and_classifier();
	test_tick();
	if (failures)
		printf("%d policy test(s) FAILED\n", failures);
	else
		printf("ok   policy\n");
	return failures ? 1 : 0;
}
