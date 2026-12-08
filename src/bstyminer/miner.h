/* miner.h - shared state between the stratum, mining and stats threads. */
#ifndef BSTY_MINER_MINER_H
#define BSTY_MINER_MINER_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <pthread.h>

#include "bsty_hash.h"
#include "cpu.h"

#define MAX_POOLS 8
#define MAX_COINB 16384
#define MAX_MERKLE 32
#define MAX_THREADS CPU_MAX

typedef struct {
	char url[512];
	char host[256];
	int port;
	int tls;
	char user[512];
	char pass[256];
} pool_t;

/* A stratum job, immutable once published. */
typedef struct {
	char job_id[128];
	uint8_t prevhash[32];          /* hex2bin of the notify field */
	uint8_t coinb1[MAX_COINB];
	size_t coinb1_len;
	uint8_t coinb2[MAX_COINB];
	size_t coinb2_len;
	uint8_t merkle[MAX_MERKLE][32];
	int merkle_count;
	uint32_t version, nbits, ntime;
	char ntime_hex[16];
	int clean;
	double diff;                   /* pool difficulty for this job */
	uint8_t xn1[32];
	int xn1_len;
	int xn2_len;
	uint64_t seq;                  /* local job sequence number */
	long height;                   /* from coinbase (BIP34), -1 unknown */
	uint8_t share_target[32];      /* little-endian */
	uint8_t block_target[32];      /* little-endian, from nbits */
} job_t;

typedef struct {
	char job_id[128];
	uint8_t xn2[16];
	int xn2_len;
	char ntime_hex[16];
	uint32_t nonce;
	uint8_t hash[32];
	double share_diff;
	double job_diff;
	uint64_t job_seq;
	int thr_id;
	int is_block;
} share_t;

typedef struct {
	pool_t pools[MAX_POOLS];
	int npools;
	int threads;                   /* 0 = one per logical CPU */
	int cpu_list[CPU_MAX];         /* explicit placement (--cpu-list) */
	int ncpu_list;
	int affinity;                  /* -1 auto (pin if topology known), 0 off, 1 on */
	int cores_only;                /* one thread per physical core */
	int priority;                  /* 0..5 */
	int hugepages;                 /* 1 = try huge pages */
	const char *impl_name;         /* NULL = auto */
	double diff_factor;
	int benchmark;
	double bench_time;             /* seconds, 0 = run until stopped */
	int bench_sweep;
	int bench_all_impls;
	int print_interval;
	int timeout;
	int retry_pause;
	int tls_verify;
	double suggest_diff;
	int console;                   /* interactive keys on a TTY */
	int show_threads;
	int no_selftest;
	int sha_hw;                    /* use SHA-NI / ARMv8 SHA2 */
	int verify_shares;             /* re-check found shares with a 2nd code path */
} options_t;

extern options_t opt;
extern cpu_topo_t g_topo;
extern _Atomic(const bsty_impl_t *) g_impl;
extern atomic_int g_quit;

/* current job */
extern pthread_mutex_t g_job_lock;
extern job_t *g_job;                   /* NULL if none */
extern atomic_uint_least64_t g_job_gen; /* bumps on every job change */
extern atomic_uint_least64_t g_xn2_counter;
extern atomic_uint_least64_t g_last_clean_seq;

/* runtime-adjustable placement */
extern atomic_int g_active_threads;
extern atomic_int g_affinity_gen;
extern int g_cpu_of_thread[MAX_THREADS]; /* -1 = unpinned; guarded by gen */

/* stats */
typedef struct {
	atomic_uint_least64_t hashes;
	atomic_uint_least64_t shares;
	char pad[64 - 2 * sizeof(atomic_uint_least64_t)];
} thr_stat_t;

extern thr_stat_t *g_thr_stat;
extern atomic_uint_least64_t g_accepted, g_rejected, g_stale, g_blocks;
extern pthread_mutex_t g_stat_lock;
extern double g_accepted_diff_sum;     /* guarded by g_stat_lock */
extern double g_start_time;

/* stratum.c */
int pool_parse_url(pool_t *p, const char *url);
void *stratum_thread(void *arg);
void stratum_queue_share(const share_t *s);
void job_build_header(const job_t *j, uint64_t xn2_counter,
    uint8_t hdr[80], uint8_t *xn2_out);

/* main.c */
double stats_hashrate(double window_s);

#endif
