/*
 * scx_numa (milestone M3: M2 + spill).
 *
 * M1 gave: one vtime-ordered DSQ per NUMA node, nearest-first stealing, stats.
 * M2 adds a "home node" per process (written by the userspace locator from where the
 * process's pages actually are) and makes placement strict:
 *
 *   - a task whose process has a home runs ONLY on home-node CPUs: select_cpu() picks an
 *     idle home CPU (fully idle core first, SMT sibling second); if none is idle the task
 *     waits in strict[home]. Other nodes never steal from strict[].
 *   - a task already running off-home is moved the next time it is enqueued. With
 *     SCX_OPS_ENQ_LAST that also happens to a lone busy thread (slice expiry, <= slice_ns).
 *   - tasks without a home (small, or memory spread over nodes) behave exactly as in M1:
 *     queued on free[node], stealable nearest-first.
 *
 * M3 adds thread_home: tid -> node, written by the userspace spill policy for "flex" processes
 * whose threads are spread over the physical cores of nearby nodes. A thread listed there is
 * treated exactly like a thread homed on that node (strict placement, same code path); all
 * other threads of the process keep the process home. With an empty thread_home this is M2.
 *
 * Self-contained like numa_migr: needs only vmlinux.h and libbpf headers.
 */



#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "scx_numa.h"

char _license[] SEC("license") = "GPL";

#define BPF_STRUCT_OPS(name, args...) \
	SEC("struct_ops/"#name) BPF_PROG(name, ##args)
#define BPF_STRUCT_OPS_SLEEPABLE(name, args...) \
	SEC("struct_ops.s/"#name) BPF_PROG(name, ##args)

/*
 * sched_ext constants (include/linux/sched/ext.h). `make check-kfuncs` compares them with
 * the kernel BTF; fix them here if it reports a mismatch.
 */
#define SN_DSQ_BUILTIN	(1ULL << 63)
#define SN_DSQ_LOCAL	(SN_DSQ_BUILTIN | 2)
#define SN_DSQ_LOCAL_ON	(SN_DSQ_BUILTIN | (1ULL << 62))
#define SN_ENQ_LAST	(1ULL << 41)	/* SCX_ENQ_LAST */
#define SN_OPS_ENQ_LAST	(1ULL << 1)	/* SCX_OPS_ENQ_LAST */

/* Per node: free[n] holds stealable tasks, strict[n] holds tasks homed on n (never stolen). */
#define SN_FREE_DSQ(n)		((u64)(n))
#define SN_STRICT_DSQ(n)	((u64)(MAX_NODES + (n)))

/*
 * kfuncs. Verify against the running kernel with `make check-kfuncs`; if a name or
 * signature differs, fix it here (load errors name the kfunc).
 */
s32  scx_bpf_select_cpu_dfl(struct task_struct *p, s32 prev_cpu,
			    u64 wake_flags, bool *is_idle) __ksym;
void scx_bpf_dsq_insert(struct task_struct *p, u64 dsq_id, u64 slice,
			u64 enq_flags) __ksym;
void scx_bpf_dsq_insert_vtime(struct task_struct *p, u64 dsq_id, u64 slice,
			      u64 vtime, u64 enq_flags) __ksym;
bool scx_bpf_dsq_move_to_local(u64 dsq_id) __ksym;
s32  scx_bpf_create_dsq(u64 dsq_id, s32 node) __ksym;
s32  scx_bpf_task_cpu(const struct task_struct *p) __ksym;
const struct cpumask *scx_bpf_get_idle_cpumask(void) __ksym;
const struct cpumask *scx_bpf_get_idle_smtmask(void) __ksym;
void scx_bpf_put_idle_cpumask(const struct cpumask *cpumask) __ksym;
bool scx_bpf_test_and_clear_cpu_idle(s32 cpu) __ksym;
bool bpf_cpumask_test_cpu(u32 cpu, const struct cpumask *cpumask) __ksym;

/* ---- configuration, filled by userspace before load ---- */
const volatile u32 target_tgid;		/* track stats only for this tgid (0 = none) */
const volatile bool track_all;		/* track stats for every non-pinned task */
const volatile bool use_home;		/* false: ignore proc_home (behaves like M1) */
const volatile u64 slice_ns = 5ULL * 1000 * 1000;
const volatile u32 nr_nodes = 1;	/* populated nodes */
const volatile u16 cpu_node[MAX_CPUS];
const volatile s16 cpu_sibling[MAX_CPUS];
const volatile u16 node_ncpus[MAX_NODES];	/* clamped to MAX_NODE_CPUS */
const volatile u16 node_cpus[MAX_NODES][MAX_NODE_CPUS];
const volatile u16 node_dist[MAX_NODES][MAX_NODES];
const volatile u16 node_order[MAX_NODES][MAX_NODES];

/* ---- exit info, read by userspace ---- */
u64 exited;
s64 exit_kind;
s64 exit_code;
char exit_reason[128];
char exit_msg[256];

/* per-node vtime clock (racy by design, as in scx_simple) */
u64 vtime_now[MAX_NODES];
/* per-CPU dispatch counter: every 4th dispatch looks at free[] first (starvation guard) */
u32 dispatch_ctr[MAX_CPUS];

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct cpu_stats);
} stats SEC(".maps");

/* tgid -> home node; maintained by the userspace locator */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 8192);
	__type(key, u32);
	__type(value, struct home_info);
} proc_home SEC(".maps");

/* tid -> node for threads of flex processes placed away from the process home (M3) */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 65536);
	__type(key, u32);
	__type(value, u32);
} thread_home SEC(".maps");

struct task_ctx {
	s32  last_cpu;
	u32  last_node;
	u32  enq_node;
	bool seen;
	bool enq_valid;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctxs SEC(".maps");

static __always_inline bool vtime_before(u64 a, u64 b)
{
	return (s64)(a - b) < 0;
}

static __always_inline u32 node_of(s32 cpu)
{
	if (cpu < 0 || cpu >= MAX_CPUS)
		return 0;
	return cpu_node[cpu] & (MAX_NODES - 1);
}

static __always_inline bool tracked(struct task_struct *p)
{
	if (target_tgid)
		return p->tgid == target_tgid;
	return track_all && p->nr_cpus_allowed > 1;
}

/*
 * Effective home node of @p: its per-thread node if the spill policy assigned one, else the home
 * of its process; -1 if it has none (or homing is off).
 */
static __always_inline s32 home_of(const struct task_struct *p)
{
	struct home_info *h;
	u32 tgid, tid, *tn;

	if (!use_home)
		return -1;
	tid = p->pid;
	tn = bpf_map_lookup_elem(&thread_home, &tid);
	if (tn && *tn < MAX_NODES && node_ncpus[*tn])
		return *tn;
	tgid = p->tgid;
	h = bpf_map_lookup_elem(&proc_home, &tgid);
	if (!h || h->node >= MAX_NODES || !node_ncpus[h->node])
		return -1;
	return h->node;
}

/* True if @p may run on at least one CPU of @node. */
static __always_inline bool home_allowed(const struct task_struct *p, u32 node)
{
	u32 nd = node & (MAX_NODES - 1);
	int i, n = node_ncpus[nd];
	bool ok = false;

	if (n > MAX_NODE_CPUS)
		n = MAX_NODE_CPUS;

	bpf_for(i, 0, n) {
		u32 idx = (u32)i & (MAX_NODE_CPUS - 1);

		if (bpf_cpumask_test_cpu(node_cpus[nd][idx], p->cpus_ptr)) {
			ok = true;
			break;
		}
	}
	return ok;
}

/*
 * Claim an idle CPU on @node that @p may use. Order: prev_cpu if its whole core is idle,
 * any fully idle core, prev_cpu if idle, any idle CPU. Returns -1 if @node has none.
 */
static __always_inline s32 pick_home_idle(const struct task_struct *p, u32 node,
					  s32 prev_cpu)
{
	const struct cpumask *smt, *idle;
	u32 nd = node & (MAX_NODES - 1);
	int i, n = node_ncpus[nd];
	bool prev_ok;
	s32 cpu = -1;

	if (n > MAX_NODE_CPUS)
		n = MAX_NODE_CPUS;

	smt = scx_bpf_get_idle_smtmask();
	idle = scx_bpf_get_idle_cpumask();

	prev_ok = prev_cpu >= 0 && node_of(prev_cpu) == nd &&
		  bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr);

	if (prev_ok && bpf_cpumask_test_cpu(prev_cpu, smt) &&
	    scx_bpf_test_and_clear_cpu_idle(prev_cpu))
		cpu = prev_cpu;

	if (cpu < 0) {
		bpf_for(i, 0, n) {
			u32 idx = (u32)i & (MAX_NODE_CPUS - 1);
			s32 c = node_cpus[nd][idx];

			if (bpf_cpumask_test_cpu(c, p->cpus_ptr) &&
			    bpf_cpumask_test_cpu(c, smt) &&
			    scx_bpf_test_and_clear_cpu_idle(c)) {
				cpu = c;
				break;
			}
		}
	}

	if (cpu < 0 && prev_ok && bpf_cpumask_test_cpu(prev_cpu, idle) &&
	    scx_bpf_test_and_clear_cpu_idle(prev_cpu))
		cpu = prev_cpu;

	if (cpu < 0) {
		bpf_for(i, 0, n) {
			u32 idx = (u32)i & (MAX_NODE_CPUS - 1);
			s32 c = node_cpus[nd][idx];

			if (bpf_cpumask_test_cpu(c, p->cpus_ptr) &&
			    bpf_cpumask_test_cpu(c, idle) &&
			    scx_bpf_test_and_clear_cpu_idle(c)) {
				cpu = c;
				break;
			}
		}
	}

	scx_bpf_put_idle_cpumask(idle);
	scx_bpf_put_idle_cpumask(smt);
	return cpu;
}

/* Any allowed CPU of @node (prev_cpu if it qualifies), busy or not; -1 if none. */
static __always_inline s32 home_any_cpu(const struct task_struct *p, u32 node,
					s32 prev_cpu)
{
	u32 nd = node & (MAX_NODES - 1);
	int i, n = node_ncpus[nd];
	s32 cpu = -1;

	if (prev_cpu >= 0 && node_of(prev_cpu) == nd &&
	    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr))
		return prev_cpu;

	if (n > MAX_NODE_CPUS)
		n = MAX_NODE_CPUS;

	bpf_for(i, 0, n) {
		u32 idx = (u32)i & (MAX_NODE_CPUS - 1);
		s32 c = node_cpus[nd][idx];

		if (bpf_cpumask_test_cpu(c, p->cpus_ptr)) {
			cpu = c;
			break;
		}
	}
	return cpu;
}

static __always_inline u64 task_vtime(const struct task_struct *p, u32 node)
{
	u64 v = p->scx.dsq_vtime;
	u64 now = vtime_now[node & (MAX_NODES - 1)];

	/* Cap the credit an idle task can accumulate. */
	if (vtime_before(v, now - slice_ns))
		v = now - slice_ns;
	return v;
}

/* Remember which node's queue @p was put on (for the "forced" statistic). */
static __always_inline void note_enqueue(struct task_struct *p, u32 qnode)
{
	struct task_ctx *tc;

	if (!tracked(p))
		return;
	tc = bpf_task_storage_get(&task_ctxs, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (tc) {
		tc->enq_node = qnode;
		tc->enq_valid = true;
	}
}

s32 BPF_STRUCT_OPS(sn_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	s32 home = home_of(p);
	bool idle = false;
	s32 cpu;

	if (home >= 0 && p->nr_cpus_allowed > 1) {
		cpu = pick_home_idle(p, home, prev_cpu);
		if (cpu >= 0) {
			scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, 0);
			return cpu;
		}
		/* No idle home CPU: stay on the home node, enqueue() queues it on strict[home]. */
		cpu = home_any_cpu(p, home, prev_cpu);
		if (cpu >= 0)
			return cpu;
	}

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &idle);
	if (idle)
		scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, 0);
	return cpu;
}

void BPF_STRUCT_OPS(sn_enqueue, struct task_struct *p, u64 enq_flags)
{
	s32 cpu = scx_bpf_task_cpu(p);
	bool last = (enq_flags & SN_ENQ_LAST) != 0;
	u32 node = node_of(cpu);
	s32 home, c;

	/* Per-CPU tasks (kthreads, taskset to one CPU) stay on their CPU. */
	if (p->nr_cpus_allowed == 1) {
		scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, enq_flags);
		return;
	}

	home = home_of(p);
	if (home >= 0 && home_allowed(p, home)) {
		note_enqueue(p, home);

		/* Lone task already on its home node: keep running (kernel default behavior). */
		if (last && node == (u32)home) {
			scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, enq_flags);
			return;
		}
		/* Off-home, or home node busy: go straight to an idle home CPU if there is one
		 * (inserting into its local DSQ also wakes it), else wait on the strict queue. */
		c = pick_home_idle(p, home, cpu);
		if (c >= 0) {
			scx_bpf_dsq_insert(p, SN_DSQ_LOCAL_ON | c, slice_ns, enq_flags);
			return;
		}
		scx_bpf_dsq_insert_vtime(p, SN_STRICT_DSQ(home), slice_ns,
					 task_vtime(p, home), enq_flags);
		return;
	}

	/* No home: M1 behavior. */
	if (last) {
		scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, enq_flags);
		return;
	}
	note_enqueue(p, node);
	scx_bpf_dsq_insert_vtime(p, SN_FREE_DSQ(node), slice_ns,
				 task_vtime(p, node), enq_flags);
}

void BPF_STRUCT_OPS(sn_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 own = node_of(cpu), k;
	u64 strict_id = SN_STRICT_DSQ(own);
	u64 free_id = SN_FREE_DSQ(own);
	bool free_first = !(dispatch_ctr[(u32)cpu & (MAX_CPUS - 1)]++ & 3);

	if (free_first) {
		if (scx_bpf_dsq_move_to_local(free_id))
			return;
		if (scx_bpf_dsq_move_to_local(strict_id))
			return;
	} else {
		if (scx_bpf_dsq_move_to_local(strict_id))
			return;
		if (scx_bpf_dsq_move_to_local(free_id))
			return;
	}

	/* Own node idle: steal unhomed work, nearest node first. Never touch strict[]. */
	for (k = 1; k < MAX_NODES; k++) {
		u32 n;

		if (k >= nr_nodes)
			break;
		n = node_order[own][k] & (MAX_NODES - 1);
		if (scx_bpf_dsq_move_to_local(SN_FREE_DSQ(n)))
			return;
	}
}

void BPF_STRUCT_OPS(sn_running, struct task_struct *p)
{
	u32 cpu = bpf_get_smp_processor_id(), node = node_of(cpu), zero = 0;
	struct task_ctx *tc;
	struct cpu_stats *s;
	s32 home;

	if (vtime_before(vtime_now[node], p->scx.dsq_vtime))
		vtime_now[node] = p->scx.dsq_vtime;

	if (!tracked(p))
		return;
	tc = bpf_task_storage_get(&task_ctxs, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	s = bpf_map_lookup_elem(&stats, &zero);
	if (!tc || !s)
		return;

	s->runs++;
	s->node_runs[node]++;
	if (tc->seen) {
		if ((s32)cpu != tc->last_cpu)
			s->cpu_mig++;
		if (node != tc->last_node)
			s->node_mig++;
	}
	if (tc->enq_valid) {
		if (tc->enq_node != node)
			s->forced++;
		tc->enq_valid = false;
	}
	home = home_of(p);
	if (home >= 0) {
		s->homed++;
		if (node == (u32)home)
			s->on_home++;
	}
	tc->seen = true;
	tc->last_cpu = cpu;
	tc->last_node = node;
}

void BPF_STRUCT_OPS(sn_stopping, struct task_struct *p, bool runnable)
{
	/* Charge used time, scaled inversely by weight. */
	p->scx.dsq_vtime += (slice_ns - p->scx.slice) * 100 / p->scx.weight;
}

void BPF_STRUCT_OPS(sn_enable, struct task_struct *p)
{
	p->scx.dsq_vtime = vtime_now[node_of(scx_bpf_task_cpu(p))];
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sn_init)
{
	u32 n;
	s32 ret;

	for (n = 0; n < MAX_NODES; n++) {
		if (!node_ncpus[n])
			continue;
		ret = scx_bpf_create_dsq(SN_FREE_DSQ(n), n);
		if (ret)
			return ret;
		ret = scx_bpf_create_dsq(SN_STRICT_DSQ(n), n);
		if (ret)
			return ret;
	}
	return 0;
}

void BPF_STRUCT_OPS(sn_exit, struct scx_exit_info *ei)
{
	exit_kind = BPF_CORE_READ(ei, kind);
	exit_code = BPF_CORE_READ(ei, exit_code);
	bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason),
				  BPF_CORE_READ(ei, reason));
	bpf_probe_read_kernel_str(exit_msg, sizeof(exit_msg),
				  BPF_CORE_READ(ei, msg));
	exited = 1;
}

SEC(".struct_ops.link")
struct sched_ext_ops sn_ops = {
	.select_cpu = (void *)sn_select_cpu,
	.enqueue    = (void *)sn_enqueue,
	.dispatch   = (void *)sn_dispatch,
	.running    = (void *)sn_running,
	.stopping   = (void *)sn_stopping,
	.enable     = (void *)sn_enable,
	.init       = (void *)sn_init,
	.exit       = (void *)sn_exit,
	.flags      = SN_OPS_ENQ_LAST,
	.name       = "scx_numa",
};
