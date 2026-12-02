/* Shared between the BPF program, the loader and the topology code. */
#ifndef SCX_NUMA_H
#define SCX_NUMA_H

#ifndef __VMLINUX_H__
#include <stdint.h>
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;
#endif

#define MAX_NODES 8		/* must stay a power of two (BPF index masking) */
#define MAX_CPUS  256		/* must stay a power of two */
#define MAX_NODE_CPUS 64	/* CPUs per node the BPF side can place on */

/* Home node of a process (written by the userspace locator, read by BPF). */
struct home_info {
	u32 node;
	u32 conf;		/* % of sampled pages that live on @node */
};

/* Per-CPU statistics (BPF_MAP_TYPE_PERCPU_ARRAY, one entry). */
struct cpu_stats {
	u64 runs;		/* times a tracked task started running */
	u64 cpu_mig;		/* ran on a different CPU than last time */
	u64 node_mig;		/* ran on a different node than last time */
	u64 forced;		/* ran on a node other than the one it was queued on (cross-node steal) */
	u64 homed;		/* runs of tasks whose process has a home node */
	u64 on_home;		/* ... of which on the home node */
	u64 node_runs[MAX_NODES];
};

#endif
