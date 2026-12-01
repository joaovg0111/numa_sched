/*
 * scx_numa (milestone M1: skeleton).
 *
 * No NUMA policy yet. What this version provides:
 *   - one dispatch queue (DSQ) per populated NUMA node, ordered by weighted
 *     vtime (same fairness model as scx_simple, kept per node);
 *   - a CPU drains its own node first, then steals from the other nodes in
 *     nearest-first order (work conserving);
 *   - topology maps (cpu->node, SMT sibling, distance matrix, node order)
 *     that later milestones build on;
 *   - statistics in the format bench.py parses (runs/cpu_mig/node_mig/forced).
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

/* sched_ext constants (include/linux/sched/ext.h) */
#define SN_DSQ_BUILTIN	(1ULL << 63)
#define SN_DSQ_LOCAL	(SN_DSQ_BUILTIN | 2)

/*
 * kfuncs. Verify against the running kernel with `make check-kfuncs`; if a
 * name or signature differs, fix it here (load errors name the kfunc).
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

/* ---- configuration, filled by userspace before load ---- */
const volatile u32 target_tgid;		/* track stats only for this tgid (0 = none) */
const volatile bool track_all;		/* track stats for every non-pinned task */
const volatile u64 slice_ns = 5ULL * 1000 * 1000;
const volatile u32 nr_nodes = 1;	/* populated nodes */
const volatile u16 cpu_node[MAX_CPUS];
const volatile s16 cpu_sibling[MAX_CPUS];
const volatile u16 node_ncpus[MAX_NODES];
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

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct cpu_stats);
} stats SEC(".maps");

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

s32 BPF_STRUCT_OPS(sn_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	bool idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &idle);
	if (idle)
		scx_bpf_dsq_insert(p, SN_DSQ_LOCAL, slice_ns, 0);
	return cpu;
}

void BPF_STRUCT_OPS(sn_enqueue, struct task_struct *p, u64 enq_flags)
{
	u32 node = node_of(scx_bpf_task_cpu(p));
	u64 vtime = p->scx.dsq_vtime;

	/* Cap the credit an idle task can accumulate. */
	if (vtime_before(vtime, vtime_now[node] - slice_ns))
		vtime = vtime_now[node] - slice_ns;

	if (tracked(p)) {
		struct task_ctx *tc = bpf_task_storage_get(&task_ctxs, p, 0,
					BPF_LOCAL_STORAGE_GET_F_CREATE);
		if (tc) {
			tc->enq_node = node;
			tc->enq_valid = true;
		}
	}
	scx_bpf_dsq_insert_vtime(p, node, slice_ns, vtime, enq_flags);
}

void BPF_STRUCT_OPS(sn_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 own = node_of(cpu), k;

	if (scx_bpf_dsq_move_to_local(own))
		return;

	/* Own node empty: steal, nearest node first. node_order[] holds only
	 * populated nodes, so every id below has a DSQ. */
	for (k = 1; k < MAX_NODES; k++) {
		u32 n;

		if (k >= nr_nodes)
			break;
		n = node_order[own][k] & (MAX_NODES - 1);
		if (scx_bpf_dsq_move_to_local(n))
			return;
	}
}

void BPF_STRUCT_OPS(sn_running, struct task_struct *p)
{
	u32 cpu = bpf_get_smp_processor_id(), node = node_of(cpu), zero = 0;
	struct task_ctx *tc;
	struct cpu_stats *s;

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
		ret = scx_bpf_create_dsq(n, n);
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
	.name       = "scx_numa",
};
