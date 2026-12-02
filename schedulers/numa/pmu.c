#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <linux/perf_event.h>
#include "pmu.h"

struct thr { int tid, fd_ins, fd_miss; uint64_t last_ins, last_miss; int seen; };
struct proc { int pid; struct thr *t; int n, cap; };

static struct proc *procs;
static int nprocs, cprocs;
static int usable;

static int perf_open(uint64_t config, int tid)
{
	struct perf_event_attr a;

	memset(&a, 0, sizeof(a));
	a.type = PERF_TYPE_HARDWARE;
	a.size = sizeof(a);
	a.config = config;
	a.exclude_hv = 1;
	return (int)syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
}

static int read_counter(int fd, uint64_t *v)
{
	return read(fd, v, sizeof(*v)) == (ssize_t)sizeof(*v) ? 0 : -1;
}

int pmu_init(void)
{
	struct rlimit rl;
	int fd;

	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
		rl.rlim_cur = rl.rlim_max;		/* two fds per thread of every tracked process */
		setrlimit(RLIMIT_NOFILE, &rl);
	}
	fd = perf_open(PERF_COUNT_HW_INSTRUCTIONS, 0);
	if (fd < 0) {
		fprintf(stderr, "pmu: cannot open hardware counters (%s); MPKI unavailable\n", strerror(errno));
		return -1;
	}
	close(fd);
	usable = 1;
	return 0;
}

static struct proc *find(int pid, int create)
{
	for (int i = 0; i < nprocs; i++)
		if (procs[i].pid == pid)
			return &procs[i];
	if (!create)
		return NULL;
	if (nprocs == cprocs) {
		struct proc *n = realloc(procs, (cprocs = cprocs ? cprocs * 2 : 16) * sizeof(*n));

		if (!n)
			return NULL;
		procs = n;
	}
	memset(&procs[nprocs], 0, sizeof(procs[0]));
	procs[nprocs].pid = pid;
	return &procs[nprocs++];
}

static void drop_thr(struct proc *p, int i)
{
	close(p->t[i].fd_ins);
	close(p->t[i].fd_miss);
	p->t[i] = p->t[--p->n];
}

/* Open counters for new threads, close those of vanished ones. */
static void sync_threads(struct proc *p)
{
	char path[64];
	struct dirent *de;
	DIR *d;

	for (int i = 0; i < p->n; i++)
		p->t[i].seen = 0;
	snprintf(path, sizeof(path), "/proc/%d/task", p->pid);
	d = opendir(path);
	if (!d)
		return;
	while ((de = readdir(d))) {
		int tid, found = 0;
		struct thr nt;

		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		tid = atoi(de->d_name);
		for (int i = 0; i < p->n; i++)
			if (p->t[i].tid == tid) {
				p->t[i].seen = 1;
				found = 1;
				break;
			}
		if (found)
			continue;
		nt.tid = tid;
		nt.fd_ins = perf_open(PERF_COUNT_HW_INSTRUCTIONS, tid);
		if (nt.fd_ins < 0)
			continue;
		nt.fd_miss = perf_open(PERF_COUNT_HW_CACHE_MISSES, tid);
		if (nt.fd_miss < 0) {
			close(nt.fd_ins);
			continue;
		}
		/* baseline: this thread contributes only from the next window on */
		if (read_counter(nt.fd_ins, &nt.last_ins) || read_counter(nt.fd_miss, &nt.last_miss)) {
			close(nt.fd_ins);
			close(nt.fd_miss);
			continue;
		}
		nt.seen = 1;
		if (p->n == p->cap) {
			struct thr *n = realloc(p->t, (p->cap = p->cap ? p->cap * 2 : 16) * sizeof(*n));

			if (!n) {
				close(nt.fd_ins);
				close(nt.fd_miss);
				continue;
			}
			p->t = n;
		}
		p->t[p->n++] = nt;
	}
	closedir(d);
	for (int i = 0; i < p->n;)
		if (!p->t[i].seen)
			drop_thr(p, i);
		else
			i++;
}

double pmu_sample(int pid)
{
	uint64_t dins = 0, dmiss = 0;
	struct proc *p;

	if (!usable)
		return -1;
	p = find(pid, 1);
	if (!p)
		return -1;
	/* Deltas of the threads that existed at the previous call, then pick up new ones. */
	for (int i = 0; i < p->n; i++) {
		uint64_t ins, miss;

		if (read_counter(p->t[i].fd_ins, &ins) || read_counter(p->t[i].fd_miss, &miss))
			continue;
		if (ins >= p->t[i].last_ins && miss >= p->t[i].last_miss) {
			dins += ins - p->t[i].last_ins;
			dmiss += miss - p->t[i].last_miss;
		}
		p->t[i].last_ins = ins;
		p->t[i].last_miss = miss;
	}
	sync_threads(p);
	if (dins < PMU_MIN_INSTR)
		return -1;
	return 1000.0 * (double)dmiss / (double)dins;
}

void pmu_forget(int pid)
{
	struct proc *p = find(pid, 0);

	if (!p)
		return;
	for (int i = 0; i < p->n; i++) {
		close(p->t[i].fd_ins);
		close(p->t[i].fd_miss);
	}
	free(p->t);
	*p = procs[--nprocs];
}

void pmu_shutdown(void)
{
	while (nprocs)
		pmu_forget(procs[0].pid);
	free(procs);
	procs = NULL;
	cprocs = 0;
	usable = 0;
}
