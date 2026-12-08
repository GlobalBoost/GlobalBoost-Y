/* cpu.h - CPU topology, thread placement, affinity and priority. */
#ifndef BSTY_MINER_CPU_H
#define BSTY_MINER_CPU_H

#include <stddef.h>

#define CPU_MAX 1024

typedef struct {
	int ncpus;              /* logical CPUs this process may use */
	int ncores;             /* physical cores among them */
	int ndomains;           /* L3 cache domains (CCX/CCD on Ryzen) */
	int topology_ok;        /* 1 if core/L3 info was read from the OS */
	int cpu[CPU_MAX];       /* logical CPU ids, ascending */
	int core[CPU_MAX];      /* core index (0..ncores-1) per entry */
	int domain[CPU_MAX];    /* L3 domain index per entry */
	int smt[CPU_MAX];       /* sibling index within its core (0 = first) */
	/*
	 * Recommended placement: one thread per physical core first, spread
	 * round-robin across L3 domains (so 8 threads on a 2-CCD Ryzen get 4
	 * per CCD), then the SMT siblings in the same order.
	 */
	int order[CPU_MAX];
} cpu_topo_t;

int cpu_topology_detect(cpu_topo_t *t);
void cpu_topology_print(const cpu_topo_t *t);

/* "0-3,8,10-11" -> list of CPU ids. Returns count or -1 on error. */
int cpu_parse_list(const char *s, int *out, int max);
/* "0xff00" (cpuminer style affinity mask, up to 64 CPUs). */
int cpu_parse_mask(const char *s, int *out, int max);
/* Format a list as "0-3,8". */
void cpu_format_list(const int *cpus, int n, char *buf, size_t len);

/* Pin the calling thread to one logical CPU. 0 on success. */
int cpu_pin_self(int cpu);
/* Remove pinning (allow all CPUs of the process). */
int cpu_unpin_self(const cpu_topo_t *t);
/*
 * Priority for the calling thread: 0 idle, 1 low, 2 normal, 3 above normal,
 * 4 high, 5 highest. Levels above 2 may need admin/root.
 */
int cpu_set_priority_self(int level);

#endif
