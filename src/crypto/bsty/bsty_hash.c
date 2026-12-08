/*
 * bsty_hash.c - implementation registry, runtime CPU dispatch, per-thread
 * memory (with huge page support) and the known-answer self-test for the
 * BSTY proof-of-work hash.
 *
 * Which SIMD variants exist is decided at build time with
 * BSTY_HAVE_<VARIANT> macros (the Makefile and CMakeLists set them);
 * which one runs is decided at run time from CPUID.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "bsty_hash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/mman.h>
#endif
#endif

#include "bsty_vectors.h"

/* ------------------------------------------------------------------ */
/* Variant declarations                                                */
/* ------------------------------------------------------------------ */

#define DECL_VARIANT(v) \
	void bsty_hash_##v(const bsty_mem_t *m, \
	    const uint8_t in[BSTY_HEADER_SIZE], uint8_t out[BSTY_HASH_SIZE]);

#ifdef BSTY_HAVE_NATIVE
DECL_VARIANT(native)
#endif
#ifdef BSTY_HAVE_XOP
DECL_VARIANT(xop)
#endif
#ifdef BSTY_HAVE_AVX512VL
DECL_VARIANT(avx512vl)
#endif
#ifdef BSTY_HAVE_AVX
DECL_VARIANT(avx)
#endif
#ifdef BSTY_HAVE_SSE2
DECL_VARIANT(sse2)
#endif
#ifdef BSTY_HAVE_NEON
DECL_VARIANT(neon)
#endif
#ifdef BSTY_HAVE_GENERIC
DECL_VARIANT(generic)
#endif

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64)
#define BSTY_X86 1
#endif

static int sup_always(void) { return 1; }

#if defined(BSTY_X86) && (defined(__GNUC__) || defined(__clang__))
static int sup_sse2(void) { __builtin_cpu_init(); return __builtin_cpu_supports("sse2"); }
static int sup_avx(void) { __builtin_cpu_init(); return __builtin_cpu_supports("avx"); }
static int sup_xop(void) { __builtin_cpu_init(); return __builtin_cpu_supports("xop") && __builtin_cpu_supports("avx"); }
static int sup_avx512vl(void)
{
	__builtin_cpu_init();
	return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vl");
}
#else
#define sup_sse2 sup_always
#define sup_avx sup_always
#define sup_xop sup_always
#define sup_avx512vl sup_always
#endif

static const bsty_impl_t impls[] = {
#ifdef BSTY_HAVE_NATIVE
	{ "native", "built with -march=native for the build machine", sup_always, bsty_hash_native, 100 },
#endif
#ifdef BSTY_HAVE_XOP
	{ "xop", "x86-64 AMD XOP (Bulldozer family)", sup_xop, bsty_hash_xop, 40 },
#endif
#ifdef BSTY_HAVE_AVX512VL
	{ "avx512vl", "x86-64 AVX-512VL rotates", sup_avx512vl, bsty_hash_avx512vl, 35 },
#endif
#ifdef BSTY_HAVE_AVX
	{ "avx", "x86-64 AVX (VEX encoded SSE2 path)", sup_avx, bsty_hash_avx, 30 },
#endif
#ifdef BSTY_HAVE_SSE2
	{ "sse2", "x86-64 SSE2 baseline", sup_sse2, bsty_hash_sse2, 10 },
#endif
#ifdef BSTY_HAVE_NEON
	{ "neon", "ARM64 NEON (yespower SSE2 path via sse2neon)", sup_always, bsty_hash_neon, 20 },
#endif
#ifdef BSTY_HAVE_GENERIC
	{ "generic", "portable C (64-bit scalar)", sup_always, bsty_hash_generic, 5 },
#endif
};

#define N_IMPLS ((int)(sizeof(impls) / sizeof(impls[0])))

const bsty_impl_t *bsty_impl_list(int *count)
{
	*count = N_IMPLS;
	return impls;
}

const bsty_impl_t *bsty_impl_best(void)
{
	const bsty_impl_t *best = NULL;
	int i;
	for (i = 0; i < N_IMPLS; i++) {
		if (!impls[i].supported())
			continue;
		if (!best || impls[i].priority > best->priority)
			best = &impls[i];
	}
	return best;
}

const bsty_impl_t *bsty_impl_by_name(const char *name)
{
	int i;
	for (i = 0; i < N_IMPLS; i++)
		if (!strcmp(impls[i].name, name))
			return impls[i].supported() ? &impls[i] : NULL;
	return NULL;
}

const char *bsty_cpu_features(void)
{
	static char buf[160];
	buf[0] = 0;
#if defined(BSTY_X86) && (defined(__GNUC__) || defined(__clang__))
	__builtin_cpu_init();
	if (__builtin_cpu_supports("sse2")) strcat(buf, "sse2 ");
	if (__builtin_cpu_supports("sse4.1")) strcat(buf, "sse4.1 ");
	if (__builtin_cpu_supports("avx")) strcat(buf, "avx ");
	if (__builtin_cpu_supports("avx2")) strcat(buf, "avx2 ");
	if (__builtin_cpu_supports("xop")) strcat(buf, "xop ");
	if (__builtin_cpu_supports("avx512f")) strcat(buf, "avx512f ");
	if (__builtin_cpu_supports("avx512vl")) strcat(buf, "avx512vl ");
	{
		unsigned a, b, c, d;
		__asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
		    : "a"(7), "c"(0));
		if (b & (1u << 29)) strcat(buf, "sha ");
	}
#elif defined(__aarch64__)
	strcat(buf, "aarch64 neon ");
#else
	strcat(buf, "unknown ");
#endif
	if (buf[0])
		buf[strlen(buf) - 1] = 0;
	return buf;
}

#ifndef BSTY_HAVE_SHA_HW
/* No hardware SHA path compiled in for this target. */
const char *bsty_sha_hw_enable(int enable)
{
	(void)enable;
	return NULL;
}
#endif

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */

#define HUGE_2M ((size_t)2 * 1024 * 1024)
#define SMALL_SIZE (BSTY_B_SIZE + BSTY_XY_SIZE + BSTY_S_SIZE)

const char *bsty_pages_name(bsty_pages_t p)
{
	switch (p) {
	case BSTY_PAGES_HUGETLB: return "hugetlb 2MB";
	case BSTY_PAGES_THP: return "THP 2MB";
	case BSTY_PAGES_LARGE: return "large page";
	default: return "4KB pages";
	}
}

static void *aligned_small(size_t size, void **base)
{
	uint8_t *p = (uint8_t *)malloc(size + 127);
	uintptr_t a;
	*base = p;
	if (!p)
		return NULL;
	a = ((uintptr_t)p + 63) & ~(uintptr_t)63;
	return (void *)a;
}

#ifdef _WIN32

static int win_large_ok = -1;

void bsty_mem_prepare(bsty_hugepages_t policy)
{
	HANDLE tok;
	TOKEN_PRIVILEGES tp;
	if (policy == BSTY_HUGEPAGES_OFF || win_large_ok >= 0)
		return;
	win_large_ok = 0;
	if (!OpenProcessToken(GetCurrentProcess(),
	    TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
		return;
	if (LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege",
	    &tp.Privileges[0].Luid)) {
		tp.PrivilegeCount = 1;
		tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		if (AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL) &&
		    GetLastError() == ERROR_SUCCESS)
			win_large_ok = 1;
	}
	CloseHandle(tok);
}

static void *alloc_v(bsty_mem_t *m, bsty_hugepages_t policy)
{
	void *p = NULL;
	if (policy != BSTY_HUGEPAGES_OFF) {
		SIZE_T lp;
		bsty_mem_prepare(policy);
		lp = GetLargePageMinimum();
		if (win_large_ok == 1 && lp && lp <= HUGE_2M) {
			SIZE_T sz = (BSTY_V_SIZE + lp - 1) & ~(lp - 1);
			p = VirtualAlloc(NULL, sz,
			    MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES,
			    PAGE_READWRITE);
			if (p) {
				m->pages = BSTY_PAGES_LARGE;
				m->v_base_size = sz;
			}
		}
	}
	if (!p) {
		p = VirtualAlloc(NULL, BSTY_V_SIZE, MEM_RESERVE | MEM_COMMIT,
		    PAGE_READWRITE);
		m->pages = BSTY_PAGES_NORMAL;
		m->v_base_size = BSTY_V_SIZE;
	}
	m->v_base = p;
	return p;
}

static void free_v(bsty_mem_t *m)
{
	if (m->v_base)
		VirtualFree(m->v_base, 0, MEM_RELEASE);
}

#else /* POSIX */

void bsty_mem_prepare(bsty_hugepages_t policy)
{
	(void)policy;
}

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static void *alloc_v(bsty_mem_t *m, bsty_hugepages_t policy)
{
	uint8_t *p;
	(void)policy;
#if defined(MAP_HUGETLB)
	if (policy != BSTY_HUGEPAGES_OFF) {
		int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB;
#ifdef MAP_HUGE_2MB
		fl |= MAP_HUGE_2MB;
#endif
		p = mmap(NULL, HUGE_2M, PROT_READ | PROT_WRITE, fl, -1, 0);
		if (p != MAP_FAILED) {
			m->v_base = p;
			m->v_base_size = HUGE_2M;
			m->pages = BSTY_PAGES_HUGETLB;
			return p;
		}
	}
#endif
	if (policy != BSTY_HUGEPAGES_OFF) {
		/* Map 4 MiB, keep the 2 MiB-aligned middle, ask for THP. */
		size_t sz = 2 * HUGE_2M;
		uint8_t *raw = mmap(NULL, sz, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (raw != MAP_FAILED) {
			uint8_t *al = (uint8_t *)(((uintptr_t)raw + HUGE_2M - 1) &
			    ~(uintptr_t)(HUGE_2M - 1));
			size_t head = (size_t)(al - raw);
			size_t tail = sz - head - HUGE_2M;
			if (head)
				munmap(raw, head);
			if (tail)
				munmap(al + HUGE_2M, tail);
			m->v_base = al;
			m->v_base_size = HUGE_2M;
			m->pages = BSTY_PAGES_NORMAL;
#ifdef MADV_HUGEPAGE
			if (!madvise(al, HUGE_2M, MADV_HUGEPAGE))
				m->pages = BSTY_PAGES_THP;
#endif
			return al;
		}
	}
	p = mmap(NULL, BSTY_V_SIZE, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
#ifdef MADV_NOHUGEPAGE
	if (policy == BSTY_HUGEPAGES_OFF)
		madvise(p, BSTY_V_SIZE, MADV_NOHUGEPAGE);
#endif
	m->v_base = p;
	m->v_base_size = BSTY_V_SIZE;
	m->pages = BSTY_PAGES_NORMAL;
	return p;
}

static void free_v(bsty_mem_t *m)
{
	if (m->v_base)
		munmap(m->v_base, m->v_base_size);
}

#endif

int bsty_mem_alloc(bsty_mem_t *m, bsty_hugepages_t policy)
{
	uint8_t *small;
	memset(m, 0, sizeof(*m));
	if (!alloc_v(m, policy))
		return -1;
	small = (uint8_t *)aligned_small(SMALL_SIZE, &m->small_base);
	if (!small) {
		free_v(m);
		memset(m, 0, sizeof(*m));
		return -1;
	}
	m->V = m->v_base;
	m->S = small;                       /* hottest: S-boxes first */
	m->XY = small + BSTY_S_SIZE;
	m->B = small + BSTY_S_SIZE + BSTY_XY_SIZE;
	/* Touch everything once so page faults happen now, not mid-hash. */
	memset(m->V, 0, BSTY_V_SIZE);
	memset(small, 0, SMALL_SIZE);
	return 0;
}

void bsty_mem_free(bsty_mem_t *m)
{
	free_v(m);
	free(m->small_base);
	memset(m, 0, sizeof(*m));
}

/* ------------------------------------------------------------------ */
/* Self-test                                                           */
/* ------------------------------------------------------------------ */

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static void unhex(const char *s, uint8_t *out, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++)
		out[i] = (uint8_t)(hexval(s[2 * i]) << 4 | hexval(s[2 * i + 1]));
}

int bsty_selftest(const bsty_impl_t *impl, const bsty_mem_t *m)
{
	size_t i;
	int fails = 0;
	for (i = 0; i < sizeof(bsty_vectors) / sizeof(bsty_vectors[0]); i++) {
		uint8_t hdr[80], want[32], got[32];
		unhex(bsty_vectors[i].header, hdr, 80);
		unhex(bsty_vectors[i].hash, want, 32);
		impl->hash(m, hdr, got);
		if (memcmp(got, want, 32))
			fails++;
	}
	return fails;
}
