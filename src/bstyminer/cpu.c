/* cpu.c - CPU topology, thread placement, affinity and priority. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "cpu.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

/*
 * Small local number parsers. cpu.c needs _GNU_SOURCE (affinity API), and
 * under _GNU_SOURCE glibc 2.38+ redirects strtol/fscanf to new C23 symbols,
 * which would make the binary require glibc 2.38. These keep it at 2.34.
 */
static long parse_dec(const char *s, const char **end)
{
	long v = 0;
	int neg = 0;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	if (end)
		*end = s;
	return neg ? -v : v;
}

static unsigned long long parse_hex(const char *s, const char **end)
{
	unsigned long long v = 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	for (;; s++) {
		int d;
		if (*s >= '0' && *s <= '9') d = *s - '0';
		else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
		else break;
		v = v << 4 | (unsigned)d;
	}
	if (end)
		*end = s;
	return v;
}

/* ------------------------------------------------------------------ */
/* placement order                                                     */
/* ------------------------------------------------------------------ */

static void build_order(cpu_topo_t *t)
{
	/* cores_in[d * CPU_MAX + k] = k-th core of domain d (first appearance) */
	int *dom_n = calloc(CPU_MAX, sizeof(int));        /* cores per domain */
	int *seen = calloc(CPU_MAX, sizeof(int));
	int *cores_in = malloc((size_t)CPU_MAX * CPU_MAX / 8 * sizeof(int));
	int maxsmt = 0, maxcores = 0, pos = 0, s, k, d, i, c;
	const int per_dom = CPU_MAX / 8;                   /* 128 cores/domain */

	if (!dom_n || !seen || !cores_in)
		goto fallback;
	for (i = 0; i < t->ncpus; i++) {
		if (t->smt[i] + 1 > maxsmt)
			maxsmt = t->smt[i] + 1;
		c = t->core[i];
		d = t->domain[i];
		if (d < 0 || d >= CPU_MAX || seen[c])
			continue;
		seen[c] = 1;
		if (dom_n[d] >= per_dom)
			goto fallback;
		cores_in[d * per_dom + dom_n[d]++] = c;
		if (dom_n[d] > maxcores)
			maxcores = dom_n[d];
	}
	for (s = 0; s < maxsmt; s++)
		for (k = 0; k < maxcores; k++)
			for (d = 0; d < t->ndomains; d++) {
				if (k >= dom_n[d])
					continue;
				c = cores_in[d * per_dom + k];
				for (i = 0; i < t->ncpus; i++)
					if (t->core[i] == c && t->smt[i] == s)
						t->order[pos++] = t->cpu[i];
			}
	if (pos != t->ncpus)
		goto fallback;
	free(dom_n); free(seen); free(cores_in);
	return;
fallback:
	for (i = 0; i < t->ncpus; i++)
		t->order[i] = t->cpu[i];
	free(dom_n); free(seen); free(cores_in);
}

static void finish_topology(cpu_topo_t *t)
{
	int i, j;
	/* SMT index: position among same-core CPUs, by ascending CPU id. */
	for (i = 0; i < t->ncpus; i++) {
		t->smt[i] = 0;
		for (j = 0; j < i; j++)
			if (t->core[j] == t->core[i])
				t->smt[i]++;
	}
	build_order(t);
}

static void fallback_topology(cpu_topo_t *t, int n)
{
	int i;
	if (n < 1) n = 1;
	if (n > CPU_MAX) n = CPU_MAX;
	t->ncpus = n;
	t->ncores = n;
	t->ndomains = 1;
	t->topology_ok = 0;
	for (i = 0; i < n; i++) {
		t->cpu[i] = i;
		t->core[i] = i;
		t->domain[i] = 0;
	}
	finish_topology(t);
}

/* ------------------------------------------------------------------ */
/* Linux                                                               */
/* ------------------------------------------------------------------ */
#if defined(__linux__)

static int read_int(const char *path, int *v)
{
	FILE *f = fopen(path, "r");
	char buf[64];
	const char *end;
	int ok;
	if (!f)
		return -1;
	ok = fgets(buf, sizeof(buf), f) != NULL;
	fclose(f);
	if (!ok)
		return -1;
	*v = (int)parse_dec(buf, &end);
	return end == buf || (buf[0] == '-' && end == buf + 1) ? -1 : 0;
}

static int l3_id_of(int cpu)
{
	char p[256];
	int idx, lvl, id;
	for (idx = 0; idx < 10; idx++) {
		snprintf(p, sizeof(p),
		    "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
		if (read_int(p, &lvl))
			break;
		if (lvl != 3)
			continue;
		snprintf(p, sizeof(p),
		    "/sys/devices/system/cpu/cpu%d/cache/index%d/id", cpu, idx);
		if (!read_int(p, &id))
			return id;
		/* older kernels: use first CPU of shared_cpu_list */
		snprintf(p, sizeof(p),
		    "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list",
		    cpu, idx);
		if (!read_int(p, &id))
			return 100000 + id;
	}
	return -1;
}

int cpu_topology_detect(cpu_topo_t *t)
{
	cpu_set_t set;
	int i, n = 0;
	int pkg_of[CPU_MAX], coreid_of[CPU_MAX], l3_of[CPU_MAX];
	int core_key_pkg[CPU_MAX], core_key_id[CPU_MAX], ncorekeys = 0;
	int dom_key_pkg[CPU_MAX], dom_key_id[CPU_MAX], ndomkeys = 0;
	int ok = 1;

	memset(t, 0, sizeof(*t));
	CPU_ZERO(&set);
	if (sched_getaffinity(0, sizeof(set), &set)) {
		long c = sysconf(_SC_NPROCESSORS_ONLN);
		fallback_topology(t, (int)c);
		return 0;
	}
	for (i = 0; i < CPU_SETSIZE && n < CPU_MAX; i++) {
		char p[256];
		if (!CPU_ISSET(i, &set))
			continue;
		t->cpu[n] = i;
		snprintf(p, sizeof(p),
		    "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", i);
		if (read_int(p, &pkg_of[n]))
			pkg_of[n] = 0;
		snprintf(p, sizeof(p),
		    "/sys/devices/system/cpu/cpu%d/topology/core_id", i);
		if (read_int(p, &coreid_of[n])) {
			coreid_of[n] = i;
			ok = 0;
		}
		l3_of[n] = l3_id_of(i);
		n++;
	}
	t->ncpus = n;
	for (i = 0; i < n; i++) {
		int k, dk = l3_of[i] >= 0 ? l3_of[i] : -1 - pkg_of[i];
		for (k = 0; k < ncorekeys; k++)
			if (core_key_pkg[k] == pkg_of[i] && core_key_id[k] == coreid_of[i])
				break;
		if (k == ncorekeys) {
			core_key_pkg[k] = pkg_of[i];
			core_key_id[k] = coreid_of[i];
			ncorekeys++;
		}
		t->core[i] = k;
		for (k = 0; k < ndomkeys; k++)
			if (dom_key_pkg[k] == pkg_of[i] && dom_key_id[k] == dk)
				break;
		if (k == ndomkeys) {
			dom_key_pkg[k] = pkg_of[i];
			dom_key_id[k] = dk;
			ndomkeys++;
		}
		t->domain[i] = k;
	}
	t->ncores = ncorekeys;
	t->ndomains = ndomkeys ? ndomkeys : 1;
	t->topology_ok = ok;
	finish_topology(t);
	return 0;
}

int cpu_pin_self(int cpu)
{
	cpu_set_t set;
	if (cpu < 0 || cpu >= CPU_SETSIZE)
		return -1;
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) ? -1 : 0;
}

int cpu_unpin_self(const cpu_topo_t *t)
{
	cpu_set_t set;
	int i;
	CPU_ZERO(&set);
	for (i = 0; i < t->ncpus; i++)
		CPU_SET(t->cpu[i], &set);
	return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) ? -1 : 0;
}

int cpu_set_priority_self(int level)
{
	static const int nice_of[6] = { 19, 10, 0, -5, -10, -15 };
	pid_t tid = (pid_t)syscall(SYS_gettid);
	if (level < 0) level = 0;
	if (level > 5) level = 5;
	return setpriority(PRIO_PROCESS, (id_t)tid, nice_of[level]);
}

/* ------------------------------------------------------------------ */
/* Windows                                                             */
/* ------------------------------------------------------------------ */
#elif defined(_WIN32)

int cpu_topology_detect(cpu_topo_t *t)
{
	DWORD len = 0;
	uint8_t *buf, *p;
	int core = 0, dom = 0, i;
	int dom_of_cpu[CPU_MAX];

	memset(t, 0, sizeof(*t));
	for (i = 0; i < CPU_MAX; i++)
		dom_of_cpu[i] = -1;
	GetLogicalProcessorInformationEx(RelationAll, NULL, &len);
	if (!len || !(buf = malloc(len))) {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		fallback_topology(t, (int)si.dwNumberOfProcessors);
		return 0;
	}
	if (!GetLogicalProcessorInformationEx(RelationAll,
	    (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
		SYSTEM_INFO si;
		free(buf);
		GetSystemInfo(&si);
		fallback_topology(t, (int)si.dwNumberOfProcessors);
		return 0;
	}
	/* pass 1: L3 domains */
	for (p = buf; p < buf + len;) {
		PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e =
		    (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
		if (e->Relationship == RelationCache && e->Cache.Level == 3) {
			GROUP_AFFINITY ga = e->Cache.GroupMask;
			int b;
			for (b = 0; b < 64; b++)
				if (ga.Mask & ((KAFFINITY)1 << b)) {
					int id = ga.Group * 64 + b;
					if (id < CPU_MAX)
						dom_of_cpu[id] = dom;
				}
			dom++;
		}
		p += e->Size;
	}
	/* pass 2: cores and their logical processors */
	for (p = buf; p < buf + len;) {
		PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e =
		    (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)p;
		if (e->Relationship == RelationProcessorCore) {
			WORD g;
			for (g = 0; g < e->Processor.GroupCount; g++) {
				GROUP_AFFINITY ga = e->Processor.GroupMask[g];
				int b;
				for (b = 0; b < 64; b++)
					if (ga.Mask & ((KAFFINITY)1 << b)) {
						int id = ga.Group * 64 + b;
						if (t->ncpus >= CPU_MAX || id >= CPU_MAX)
							continue;
						t->cpu[t->ncpus] = id;
						t->core[t->ncpus] = core;
						t->domain[t->ncpus] =
						    dom_of_cpu[id] >= 0 ? dom_of_cpu[id] : 0;
						t->ncpus++;
					}
			}
			core++;
		}
		p += e->Size;
	}
	free(buf);
	if (!t->ncpus) {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		fallback_topology(t, (int)si.dwNumberOfProcessors);
		return 0;
	}
	/* sort entries by cpu id (keeps SMT numbering deterministic) */
	{
		int a, b2;
		for (a = 1; a < t->ncpus; a++)
			for (b2 = a; b2 > 0 && t->cpu[b2 - 1] > t->cpu[b2]; b2--) {
				int tc = t->cpu[b2], tk = t->core[b2], td = t->domain[b2];
				t->cpu[b2] = t->cpu[b2 - 1]; t->core[b2] = t->core[b2 - 1];
				t->domain[b2] = t->domain[b2 - 1];
				t->cpu[b2 - 1] = tc; t->core[b2 - 1] = tk; t->domain[b2 - 1] = td;
			}
	}
	t->ncores = core;
	t->ndomains = dom ? dom : 1;
	t->topology_ok = 1;
	finish_topology(t);
	return 0;
}

int cpu_pin_self(int cpu)
{
	GROUP_AFFINITY ga;
	if (cpu < 0)
		return -1;
	memset(&ga, 0, sizeof(ga));
	ga.Group = (WORD)(cpu / 64);
	ga.Mask = (KAFFINITY)1 << (cpu % 64);
	return SetThreadGroupAffinity(GetCurrentThread(), &ga, NULL) ? 0 : -1;
}

int cpu_unpin_self(const cpu_topo_t *t)
{
	GROUP_AFFINITY ga;
	int i;
	memset(&ga, 0, sizeof(ga));
	ga.Group = 0;
	for (i = 0; i < t->ncpus; i++)
		if (t->cpu[i] < 64)
			ga.Mask |= (KAFFINITY)1 << t->cpu[i];
	if (!ga.Mask)
		return -1;
	return SetThreadGroupAffinity(GetCurrentThread(), &ga, NULL) ? 0 : -1;
}

int cpu_set_priority_self(int level)
{
	static const int prio[6] = {
		THREAD_PRIORITY_IDLE, THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_NORMAL,
		THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_HIGHEST,
		THREAD_PRIORITY_HIGHEST
	};
	if (level < 0) level = 0;
	if (level > 5) level = 5;
	return SetThreadPriority(GetCurrentThread(), prio[level]) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Other platforms: no affinity                                        */
/* ------------------------------------------------------------------ */
#else

#include <unistd.h>
int cpu_topology_detect(cpu_topo_t *t)
{
	long c = sysconf(_SC_NPROCESSORS_ONLN);
	memset(t, 0, sizeof(*t));
	fallback_topology(t, (int)c);
	return 0;
}
int cpu_pin_self(int cpu) { (void)cpu; return -1; }
int cpu_unpin_self(const cpu_topo_t *t) { (void)t; return -1; }
int cpu_set_priority_self(int level)
{
	static const int nice_of[6] = { 19, 10, 0, -5, -10, -15 };
	if (level < 0) level = 0;
	if (level > 5) level = 5;
	return setpriority(PRIO_PROCESS, 0, nice_of[level]);
}
#endif

/* ------------------------------------------------------------------ */
/* parsing / printing                                                  */
/* ------------------------------------------------------------------ */

int cpu_parse_list(const char *s, int *out, int max)
{
	int n = 0;
	while (s && *s) {
		const char *end;
		long a, b;
		while (*s == ' ' || *s == ',')
			s++;
		if (!*s)
			break;
		if (!isdigit((unsigned char)*s))
			return -1;
		a = parse_dec(s, &end);
		b = a;
		s = end;
		if (*s == '-') {
			s++;
			if (!isdigit((unsigned char)*s))
				return -1;
			b = parse_dec(s, &end);
			s = end;
		}
		if (a < 0 || b < a || b >= CPU_MAX)
			return -1;
		for (; a <= b; a++) {
			if (n >= max)
				return -1;
			out[n++] = (int)a;
		}
		if (*s && *s != ',' && *s != ' ')
			return -1;
	}
	return n;
}

int cpu_parse_mask(const char *s, int *out, int max)
{
	unsigned long long m;
	const char *end;
	int i, n = 0;
	m = parse_hex(s, &end);
	if (*end || !m)
		return -1;
	for (i = 0; i < 64 && n < max; i++)
		if (m & (1ull << i))
			out[n++] = i;
	return n;
}

void cpu_format_list(const int *cpus, int n, char *buf, size_t len)
{
	int i = 0;
	size_t pos = 0;
	buf[0] = 0;
	while (i < n && pos + 16 < len) {
		int j = i;
		while (j + 1 < n && cpus[j + 1] == cpus[j] + 1)
			j++;
		if (j > i)
			pos += (size_t)snprintf(buf + pos, len - pos, "%s%d-%d",
			    pos ? "," : "", cpus[i], cpus[j]);
		else
			pos += (size_t)snprintf(buf + pos, len - pos, "%s%d",
			    pos ? "," : "", cpus[i]);
		i = j + 1;
	}
}

void cpu_topology_print(const cpu_topo_t *t)
{
	char buf[512];
	cpu_format_list(t->order, t->ncpus < 64 ? t->ncpus : 64, buf, sizeof(buf));
	applog(L_INFO, "CPU: %d logical, %d physical cores, %d L3 domain%s%s",
	    t->ncpus, t->ncores, t->ndomains, t->ndomains == 1 ? "" : "s",
	    t->topology_ok ? "" : " (topology unknown)");
	{
		/* show the placement order unformatted: it is not sorted */
		int i;
		size_t pos = 0;
		buf[0] = 0;
		for (i = 0; i < t->ncpus && pos + 8 < sizeof(buf); i++)
			pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "%s%d",
			    i ? "," : "", t->order[i]);
		applog(L_DEBUG, "Thread placement order: %s", buf);
	}
}
