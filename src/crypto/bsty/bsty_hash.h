/*
 * bsty_hash.h - GlobalBoost-Y (BSTY) proof-of-work hash, public API.
 *
 * BSTY PoW = yescrypt 0.5 with N=2048, r=8, p=1, t=0,
 *            flags = YESCRYPT_RW | YESCRYPT_PWXFORM,
 *            passwd = salt = the 80-byte serialized block header,
 *            and the BSTY-specific "ClientKey" step:
 *                ClientKey = HMAC-SHA256(key = yescrypt_output, msg = header)
 *                result    = SHA256(ClientKey)
 *            (stock yescrypt 0.5 uses the string "Client Key" as the
 *            HMAC message instead of the header).
 *
 * This is exactly yespower 0.5 with N=2048, r=8 and the personalization
 * string set to the header itself, which is what this core computes using
 * openwall's optimized yespower implementation (vendored unmodified in
 * src/core/yespower/).
 *
 * The output is the 32-byte hash in the same byte order the wallet uses
 * for uint256 (little-endian when read as a 256-bit number).
 *
 * This module has no dependencies on the miner. It can be dropped into
 * another miner framework: compile bsty_hash.c, bsty_core.c (once per
 * SIMD variant you want) and src/core/yespower/sha256.c.
 */
#ifndef BSTY_HASH_H
#define BSTY_HASH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BSTY_HEADER_SIZE 80
#define BSTY_HASH_SIZE   32

/* Fixed consensus parameters (do not change: they define the coin). */
#define BSTY_N 2048
#define BSTY_R 8

/* Working-set sizes in bytes. */
#define BSTY_B_SIZE   (128 * BSTY_R)             /* 1 KiB */
#define BSTY_V_SIZE   (128 * BSTY_R * BSTY_N)    /* 2 MiB */
#define BSTY_XY_SIZE  (256 * BSTY_R)             /* 2 KiB */
#define BSTY_S_SIZE   (2 * 256 * 2 * 8)          /* 8 KiB pwxform S-boxes */

/* How the 2 MiB V array ended up being backed. */
typedef enum {
	BSTY_PAGES_NORMAL = 0,      /* regular 4 KiB pages */
	BSTY_PAGES_THP = 1,         /* 2 MiB-aligned, transparent huge pages advised */
	BSTY_PAGES_HUGETLB = 2,     /* explicit 2 MiB huge page (Linux hugetlbfs) */
	BSTY_PAGES_LARGE = 3        /* Windows large page (MEM_LARGE_PAGES) */
} bsty_pages_t;

/* Per-thread working memory. Allocate once per thread, reuse forever. */
typedef struct {
	uint8_t *B;       /* BSTY_B_SIZE bytes, 64-byte aligned */
	void *V;          /* BSTY_V_SIZE bytes, 64-byte aligned (2 MiB when huge) */
	void *XY;         /* BSTY_XY_SIZE bytes, 64-byte aligned */
	uint8_t *S;       /* BSTY_S_SIZE bytes, 64-byte aligned */
	/* bookkeeping, do not touch */
	void *v_base;
	size_t v_base_size;
	void *small_base;
	bsty_pages_t pages;
} bsty_mem_t;

/* Memory allocation policy. */
typedef enum {
	BSTY_HUGEPAGES_OFF = 0,     /* plain allocation */
	BSTY_HUGEPAGES_AUTO = 1     /* try explicit huge pages, then THP, then plain */
} bsty_hugepages_t;

int bsty_mem_alloc(bsty_mem_t *m, bsty_hugepages_t policy);
/* Optional: call once before starting threads (enables the Windows
 * large-page privilege). bsty_mem_alloc() calls it lazily otherwise. */
void bsty_mem_prepare(bsty_hugepages_t policy);
void bsty_mem_free(bsty_mem_t *m);
const char *bsty_pages_name(bsty_pages_t p);

/* Hash implementation (one per SIMD code path). */
typedef void (*bsty_hash_fn)(const bsty_mem_t *m,
    const uint8_t in[BSTY_HEADER_SIZE], uint8_t out[BSTY_HASH_SIZE]);

typedef struct {
	const char *name;        /* "avx512vl", "avx", "xop", "sse2", "neon", "generic", "native" */
	const char *description;
	int (*supported)(void);  /* 1 if this CPU can run it */
	bsty_hash_fn hash;
	int priority;            /* higher = preferred by default */
} bsty_impl_t;

/* All implementations compiled into this binary. */
const bsty_impl_t *bsty_impl_list(int *count);
/* Best supported implementation for this CPU (highest priority). */
const bsty_impl_t *bsty_impl_best(void);
/* Look up by name; returns NULL if unknown or not supported on this CPU. */
const bsty_impl_t *bsty_impl_by_name(const char *name);

/* Convenience wrapper: hash with the given (or best, if NULL) impl. */
static inline void bsty_hash(const bsty_impl_t *impl, const bsty_mem_t *m,
    const uint8_t in[BSTY_HEADER_SIZE], uint8_t out[BSTY_HASH_SIZE])
{
	impl->hash(m, in, out);
}

/*
 * Known-answer self-test against vectors produced by the original
 * GlobalBoost-Y wallet code (src/crypto/yescrypt). Returns the number of
 * failing vectors (0 = pass). Uses the supplied memory.
 */
int bsty_selftest(const bsty_impl_t *impl, const bsty_mem_t *m);

/*
 * Hardware SHA-256 (SHA-NI on x86, SHA2 extensions on ARM64) for the
 * SHA-256/PBKDF2/HMAC steps around SMix. Output-neutral; checked against
 * scalar code before use. Call before hashing threads start.
 * Returns the hardware path name, or NULL if off or unavailable.
 */
const char *bsty_sha_hw_enable(int enable);

/* CPU feature string for logs, e.g. "sse2 avx avx2 avx512vl sha". */
const char *bsty_cpu_features(void);

/* Utilities shared with the miner and tools. */
/* Compare hash (little-endian 256-bit) <= target (little-endian 256-bit). */
static inline int bsty_hash_le_target(const uint8_t hash[32], const uint8_t target[32])
{
	int i;
	for (i = 31; i >= 0; i--) {
		if (hash[i] < target[i]) return 1;
		if (hash[i] > target[i]) return 0;
	}
	return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* BSTY_HASH_H */
