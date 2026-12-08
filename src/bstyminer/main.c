/*
 * bsty-miner - multi-threaded CPU miner for GlobalBoost-Y (BSTY),
 * yescrypt 0.5 PoW (N=2048, r=8, p=1, t=0, RW|PWXFORM, BSTY ClientKey).
 *
 * main.c: command line, mining threads, statistics, benchmark modes,
 * interactive console and verification utilities.
 */
#include "miner.h"
#include "net.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <getopt.h>
#include <math.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* globals                                                             */
/* ------------------------------------------------------------------ */

options_t opt;
cpu_topo_t g_topo;
_Atomic(const bsty_impl_t *) g_impl;
atomic_int g_quit;

pthread_mutex_t g_job_lock = PTHREAD_MUTEX_INITIALIZER;
job_t *g_job;
atomic_uint_least64_t g_job_gen;
atomic_uint_least64_t g_xn2_counter;
atomic_uint_least64_t g_last_clean_seq;

atomic_int g_active_threads;
atomic_int g_affinity_gen;
int g_cpu_of_thread[MAX_THREADS];

thr_stat_t *g_thr_stat;
atomic_uint_least64_t g_accepted, g_rejected, g_stale, g_blocks;
pthread_mutex_t g_stat_lock = PTHREAD_MUTEX_INITIALIZER;
double g_accepted_diff_sum;
double g_start_time;

static int n_threads_created;
static const bsty_impl_t *g_verify_impl;
static atomic_uint_least64_t g_hw_errors;
static atomic_int g_pages_count[4];
static atomic_int g_alloc_failures;
static const char *g_sha_hw_name;
static atomic_int g_threads_changed;   /* thread count changed from console */

/* ------------------------------------------------------------------ */
/* hashrate sampling                                                   */
/* ------------------------------------------------------------------ */

#define NSAMP 2048
static struct { double t; uint64_t h; } samp[NSAMP];
static int samp_n, samp_pos;
static pthread_mutex_t samp_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t total_hashes(void)
{
	uint64_t s = 0;
	int i;
	for (i = 0; i < n_threads_created; i++)
		s += atomic_load_explicit(&g_thr_stat[i].hashes, memory_order_relaxed);
	return s;
}

static void sample_now(void)
{
	pthread_mutex_lock(&samp_lock);
	samp[samp_pos].t = now_sec();
	samp[samp_pos].h = total_hashes();
	samp_pos = (samp_pos + 1) % NSAMP;
	if (samp_n < NSAMP)
		samp_n++;
	pthread_mutex_unlock(&samp_lock);
}

double stats_hashrate(double window_s)
{
	double r = 0;
	pthread_mutex_lock(&samp_lock);
	if (samp_n >= 2) {
		int last = (samp_pos - 1 + NSAMP) % NSAMP, k, idx = last;
		for (k = 1; k < samp_n; k++) {
			int j = (last - k + NSAMP) % NSAMP;
			idx = j;
			if (samp[last].t - samp[j].t >= window_s)
				break;
		}
		if (samp[last].t > samp[idx].t)
			r = (double)(samp[last].h - samp[idx].h) /
			    (samp[last].t - samp[idx].t);
	}
	pthread_mutex_unlock(&samp_lock);
	return r;
}

/* ------------------------------------------------------------------ */
/* placement                                                           */
/* ------------------------------------------------------------------ */

static int pin_enabled(void)
{
	if (opt.ncpu_list)
		return 1;
	if (opt.affinity == 1)
		return 1;
	if (opt.affinity == 0)
		return 0;
	return g_topo.topology_ok;
}

static void compute_placement(void)
{
	int i;
	for (i = 0; i < n_threads_created; i++) {
		if (opt.ncpu_list)
			g_cpu_of_thread[i] = opt.cpu_list[i % opt.ncpu_list];
		else if (pin_enabled())
			g_cpu_of_thread[i] = g_topo.order[i % g_topo.ncpus];
		else
			g_cpu_of_thread[i] = -1;
	}
	atomic_fetch_add(&g_affinity_gen, 1);
}

static void describe_placement(int nthreads, char *buf, size_t len)
{
	int i;
	size_t pos = 0;
	buf[0] = 0;
	if (!pin_enabled()) {
		snprintf(buf, len, "not pinned (OS scheduler)");
		return;
	}
	for (i = 0; i < nthreads && pos + 12 < len; i++)
		pos += (size_t)snprintf(buf + pos, len - pos, "%s%d", i ? "," : "",
		    g_cpu_of_thread[i]);
	if (i < nthreads)
		snprintf(buf + pos, len - pos, ",...");
}

/* ------------------------------------------------------------------ */
/* mining thread                                                       */
/* ------------------------------------------------------------------ */

static void bench_header(uint8_t hdr[80], int id, uint64_t round)
{
	int i;
	for (i = 0; i < 76; i++)
		hdr[i] = (uint8_t)(i * 29 + id * 7 + round * 13 + 1);
	hdr[76] = hdr[77] = hdr[78] = hdr[79] = 0;
}

static inline uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24;
}

static void *miner_thread(void *arg)
{
	int id = (int)(intptr_t)arg;
	bsty_mem_t mem;
	int have_mem = 0, my_aff_gen = -1;
	uint8_t hdr[80], hash[32], xn2[16];
	job_t *job = (job_t *)malloc(sizeof(job_t));
	uint64_t round = 0;

	if (!job) {
		applog(L_ERR, "thread %d: out of memory", id);
		return NULL;
	}
	if (cpu_set_priority_self(opt.priority) && opt.priority > 2)
		applog(L_DEBUG, "thread %d: could not raise priority", id);

	while (!atomic_load(&g_quit)) {
		const bsty_impl_t *impl;
		uint64_t gen;
		uint32_t nonce, tgt_hi;
		int ag;

		if (id >= atomic_load(&g_active_threads)) {
			sleep_ms(100);
			continue;
		}
		ag = atomic_load(&g_affinity_gen);
		if (ag != my_aff_gen) {
			int cpu = g_cpu_of_thread[id];
			my_aff_gen = ag;
			if (cpu >= 0) {
				if (cpu_pin_self(cpu))
					applog(L_WARN, "thread %d: could not pin to CPU %d", id, cpu);
				else
					applog(L_DEBUG, "thread %d pinned to CPU %d", id, cpu);
			} else {
				cpu_unpin_self(&g_topo);
			}
		}
		if (!have_mem) {
			/* allocate after pinning so the memory is local (NUMA) */
			if (bsty_mem_alloc(&mem, opt.hugepages ? BSTY_HUGEPAGES_AUTO :
			    BSTY_HUGEPAGES_OFF)) {
				applog(L_ERR, "thread %d: cannot allocate hash memory", id);
				atomic_fetch_add(&g_alloc_failures, 1);
				break;
			}
			have_mem = 1;
			atomic_fetch_add(&g_pages_count[mem.pages], 1);
		}

		impl = atomic_load(&g_impl);
		if (opt.benchmark) {
			gen = atomic_load(&g_job_gen);
			bench_header(hdr, id, round++);
			memset(job->share_target, 0, 32);   /* never "finds" anything */
			memset(job->block_target, 0, 32);
		} else {
			pthread_mutex_lock(&g_job_lock);
			if (!g_job) {
				pthread_mutex_unlock(&g_job_lock);
				sleep_ms(100);
				continue;
			}
			memcpy(job, g_job, sizeof(*job));
			gen = atomic_load(&g_job_gen);
			pthread_mutex_unlock(&g_job_lock);
			job_build_header(job,
			    atomic_fetch_add(&g_xn2_counter, 1), hdr, xn2);
		}
		tgt_hi = le32(job->share_target + 28);

		nonce = 0;
		for (;;) {
			hdr[76] = (uint8_t)nonce;
			hdr[77] = (uint8_t)(nonce >> 8);
			hdr[78] = (uint8_t)(nonce >> 16);
			hdr[79] = (uint8_t)(nonce >> 24);
			impl->hash(&mem, hdr, hash);
			atomic_fetch_add_explicit(&g_thr_stat[id].hashes, 1,
			    memory_order_relaxed);

			if (le32(hash + 28) <= tgt_hi && !opt.benchmark &&
			    bsty_hash_le_target(hash, job->share_target)) {
				int ok = 1;
				if (g_verify_impl && g_verify_impl != impl) {
					uint8_t h2[32];
					g_verify_impl->hash(&mem, hdr, h2);
					if (memcmp(h2, hash, 32)) {
						ok = 0;
						atomic_fetch_add(&g_hw_errors, 1);
						applog(L_ERR, "thread %d: hash mismatch between %s and %s "
						    "code paths; share discarded (CPU instability "
						    "or overclock?)", id, impl->name, g_verify_impl->name);
					}
				}
				if (ok) {
					share_t sh;
					memset(&sh, 0, sizeof(sh));
					snprintf(sh.job_id, sizeof(sh.job_id), "%s", job->job_id);
					memcpy(sh.xn2, xn2, (size_t)job->xn2_len);
					sh.xn2_len = job->xn2_len;
					snprintf(sh.ntime_hex, sizeof(sh.ntime_hex), "%s", job->ntime_hex);
					sh.nonce = nonce;
					memcpy(sh.hash, hash, 32);
					sh.share_diff = hash_to_pool_diff(hash, opt.diff_factor);
					sh.job_diff = job->diff;
					sh.job_seq = job->seq;
					sh.thr_id = id;
					sh.is_block = bsty_hash_le_target(hash, job->block_target);
					if (sh.is_block) {
						atomic_fetch_add(&g_blocks, 1);
						applog(L_GOOD, "thread %d: hash meets the network target "
						    "(block candidate) for job %s", id, job->job_id);
					}
					atomic_fetch_add(&g_thr_stat[id].shares, 1);
					stratum_queue_share(&sh);
				}
			}

			if (++nonce == 0)
				break;  /* nonce space done: new extranonce2 */
			if (atomic_load_explicit(&g_job_gen, memory_order_relaxed) != gen ||
			    atomic_load_explicit(&g_quit, memory_order_relaxed) ||
			    id >= atomic_load_explicit(&g_active_threads, memory_order_relaxed) ||
			    atomic_load_explicit(&g_affinity_gen, memory_order_relaxed) != my_aff_gen)
				break;
		}
	}
	if (have_mem)
		bsty_mem_free(&mem);
	free(job);
	return NULL;
}

/* ------------------------------------------------------------------ */
/* status output                                                       */
/* ------------------------------------------------------------------ */

static void fmt_uptime(char *buf, size_t n, double s)
{
	long t = (long)s;
	if (t >= 86400)
		snprintf(buf, n, "%ldd%02ldh%02ldm", t / 86400, t / 3600 % 24, t / 60 % 60);
	else if (t >= 3600)
		snprintf(buf, n, "%ldh%02ldm", t / 3600, t / 60 % 60);
	else
		snprintf(buf, n, "%ldm%02lds", t / 60, t % 60);
}

static uint64_t last_thr_hashes[MAX_THREADS];
static double last_thr_time;

static void print_status(int with_threads)
{
	char r1[32], r2[32], r3[32], up[32];
	double el = now_sec() - g_start_time;
	int active = atomic_load(&g_active_threads);

	fmt_rate(r1, sizeof(r1), stats_hashrate(60));
	fmt_rate(r2, sizeof(r2), stats_hashrate(900));
	fmt_uptime(up, sizeof(up), el);
	if (opt.benchmark) {
		applog(L_NOTICE, "Hashrate %s (1m avg), %s (15m avg), %d thread%s, %s, up %s",
		    r1, r2, active, active == 1 ? "" : "s", atomic_load(&g_impl)->name, up);
	} else {
		uint64_t a = atomic_load(&g_accepted), r = atomic_load(&g_rejected);
		uint64_t st = atomic_load(&g_stale);
		double eff = (a + r + st) ? 100.0 * (double)a / (double)(a + r + st) : 0;
		double pool_rate;
		pthread_mutex_lock(&g_stat_lock);
		/* expected hashes per share at diff d: d * 2^32 / (65535 * f) */
		pool_rate = el > 0 ? g_accepted_diff_sum * 4294967296.0 /
		    (65535.0 * opt.diff_factor) / el : 0;
		pthread_mutex_unlock(&g_stat_lock);
		fmt_rate(r3, sizeof(r3), pool_rate);
		applog(L_NOTICE, "Hashrate %s (1m), %s (15m) | shares %llu/%llu accepted, "
		    "%llu stale | efficiency %.1f%% | pool-side est. %s | up %s",
		    r1, r2, (unsigned long long)a, (unsigned long long)(a + r),
		    (unsigned long long)st, eff, r3, up);
	}
	if (with_threads) {
		double t = now_sec(), dt;
		int i;
		if (last_thr_time <= 0)
			last_thr_time = g_start_time;   /* first report: since start */
		dt = t - last_thr_time;
		for (i = 0; i < active && i < n_threads_created; i++) {
			uint64_t h = atomic_load(&g_thr_stat[i].hashes);
			char rb[32];
			fmt_rate(rb, sizeof(rb), dt > 0 ?
			    (double)(h - last_thr_hashes[i]) / dt : 0);
			applog(L_INFO, "  thread %2d  cpu %3d  %s", i, g_cpu_of_thread[i], rb);
		}
		for (i = 0; i < n_threads_created; i++)
			last_thr_hashes[i] = atomic_load(&g_thr_stat[i].hashes);
		last_thr_time = t;
	}
	if (atomic_load(&g_hw_errors))
		applog(L_WARN, "%llu hash mismatches detected (shares discarded)",
		    (unsigned long long)atomic_load(&g_hw_errors));
}

/* ------------------------------------------------------------------ */
/* signals and console                                                 */
/* ------------------------------------------------------------------ */

static void on_signal(int sig)
{
	(void)sig;
	if (atomic_load(&g_quit))
		_exit(1);
	atomic_store(&g_quit, 1);
}

#ifdef _WIN32
static BOOL WINAPI on_console_ctrl(DWORD t)
{
	(void)t;
	if (atomic_load(&g_quit))
		ExitProcess(1);
	atomic_store(&g_quit, 1);
	return TRUE;
}
#endif

static void console_help(void)
{
	printf("Commands (type and press Enter):\n"
	    "  h          hashrate and shares now\n"
	    "  s          per-thread hashrate\n"
	    "  t N        run N threads (1..%d)\n"
	    "  p LIST     pin threads to CPUs, e.g. p 0-7,16-23\n"
	    "  p auto     default placement (one per core first, spread over L3)\n"
	    "  p off      no pinning\n"
	    "  q          quit\n", n_threads_created);
	fflush(stdout);
}

static void *console_thread(void *arg)
{
	char line[512];
	(void)arg;
	while (!atomic_load(&g_quit) && fgets(line, sizeof(line), stdin)) {
		char *s = line;
		line[strcspn(line, "\r\n")] = 0;
		while (*s == ' ')
			s++;
		if (!*s || !strcmp(s, "h")) {
			print_status(0);
		} else if (!strcmp(s, "s")) {
			print_status(1);
		} else if (!strcmp(s, "q")) {
			atomic_store(&g_quit, 1);
		} else if (s[0] == 't' && (s[1] == ' ' || !s[1])) {
			int n = atoi(s + 1);
			if (n < 1 || n > n_threads_created) {
				applog(L_WARN, "thread count must be 1..%d", n_threads_created);
			} else {
				char pl[256];
				atomic_store(&g_active_threads, n);
				atomic_store(&g_threads_changed, 1);
				describe_placement(n, pl, sizeof(pl));
				applog(L_INFO, "Running %d thread%s, CPUs: %s", n,
				    n == 1 ? "" : "s", pl);
			}
		} else if (s[0] == 'p' && s[1] == ' ') {
			char *a = s + 2;
			char pl[256];
			while (*a == ' ')
				a++;
			if (!strcmp(a, "off")) {
				opt.ncpu_list = 0;
				opt.affinity = 0;
			} else if (!strcmp(a, "auto")) {
				opt.ncpu_list = 0;
				opt.affinity = -1;
			} else {
				int tmp[CPU_MAX], n = cpu_parse_list(a, tmp, CPU_MAX);
				if (n <= 0) {
					applog(L_WARN, "bad CPU list: %s", a);
					continue;
				}
				memcpy(opt.cpu_list, tmp, sizeof(int) * (size_t)n);
				opt.ncpu_list = n;
			}
			compute_placement();
			describe_placement(atomic_load(&g_active_threads), pl, sizeof(pl));
			applog(L_INFO, "Thread placement: %s", pl);
		} else if (!strcmp(s, "?") || !strcmp(s, "help")) {
			console_help();
		} else {
			applog(L_WARN, "unknown command '%s' (? for help)", s);
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* benchmark                                                           */
/* ------------------------------------------------------------------ */

static double bench_run(int nthreads, const bsty_impl_t *impl, double secs,
    double warmup)
{
	uint64_t h0, h1;
	double t0, t1, end;
	atomic_store(&g_impl, impl);
	atomic_store(&g_active_threads, nthreads);
	atomic_fetch_add(&g_job_gen, 1);
	end = now_sec() + warmup;
	while (now_sec() < end && !atomic_load(&g_quit))
		sleep_ms(50);
	h0 = total_hashes();
	t0 = now_sec();
	end = t0 + secs;
	while (now_sec() < end && !atomic_load(&g_quit))
		sleep_ms(50);
	h1 = total_hashes();
	t1 = now_sec();
	return (double)(h1 - h0) / (t1 - t0);
}

static int run_benchmark(void)
{
	char rb[32], pl[512];
	int nthreads = atomic_load(&g_active_threads);

	if (opt.bench_all_impls) {
		int n, i, best = -1;
		double bestr = 0, secs = opt.bench_time > 0 ? opt.bench_time : 20;
		const bsty_impl_t *L = bsty_impl_list(&n);
		applog(L_INFO, "Benchmarking every supported code path, %d threads, %.0f s each",
		    nthreads, secs);
		for (i = 0; i < n && !atomic_load(&g_quit); i++) {
			double r;
			if (!L[i].supported())
				continue;
			r = bench_run(nthreads, &L[i], secs, 3);
			applog(L_NOTICE, "  %-9s %s", L[i].name, fmt_rate(rb, sizeof(rb), r));
			if (r > bestr) {
				bestr = r;
				best = i;
			}
		}
		if (best >= 0)
			applog(L_GOOD, "Fastest here: --impl %s (%s)", L[best].name,
			    fmt_rate(rb, sizeof(rb), bestr));
		return 0;
	}

	if (opt.bench_sweep) {
		int cand[8], nc = 0, i, j, best = 0;
		double bestr = 0, secs = opt.bench_time > 0 ? opt.bench_time : 15;
		int nc_ = g_topo.ncores, nl = g_topo.ncpus;
		int raw[6] = { 1, nc_ / 2, nc_, nc_ + (nl - nc_) / 2, nl, 0 };
		for (i = 0; i < 5; i++) {
			int v = raw[i];
			if (v < 1 || v > n_threads_created)
				continue;
			for (j = 0; j < nc && cand[j] != v; j++)
				;
			if (j == nc)
				cand[nc++] = v;
		}
		applog(L_INFO, "Thread-count sweep with %s, %.0f s per step",
		    atomic_load(&g_impl)->name, secs);
		for (i = 0; i < nc && !atomic_load(&g_quit); i++) {
			double r = bench_run(cand[i], atomic_load(&g_impl), secs, 3);
			describe_placement(cand[i], pl, sizeof(pl));
			{
				char pt[32];
				applog(L_NOTICE, "  %3d thread(s): %s (%s per thread)  CPUs %s",
				    cand[i], fmt_rate(rb, sizeof(rb), r),
				    fmt_rate(pt, sizeof(pt), r / cand[i]), pl);
			}
			if (r > bestr) {
				bestr = r;
				best = cand[i];
			}
		}
		if (best)
			applog(L_GOOD, "Best: -t %d (%s)", best, fmt_rate(rb, sizeof(rb), bestr));
		return 0;
	}

	/* plain benchmark */
	{
		double t0 = now_sec(), next = t0 + opt.print_interval;
		uint64_t h0 = 0;
		double tw = t0 + 5;    /* warm-up excluded from the final average */
		int warmed = 0;
		atomic_store(&g_job_gen, 1);
		while (!atomic_load(&g_quit)) {
			double t = now_sec();
			sleep_ms(1000);
			sample_now();
			if (!warmed && t >= tw) {
				h0 = total_hashes();
				tw = now_sec();
				warmed = 1;
			}
			if (t >= next) {
				print_status(opt.show_threads);
				next += opt.print_interval;
			}
			if (opt.bench_time > 0 && t - t0 >= opt.bench_time)
				break;
		}
		if (warmed) {
			double dt = now_sec() - tw;
			double r = dt > 0 ? (double)(total_hashes() - h0) / dt : 0;
			if (atomic_load(&g_threads_changed))
				applog(L_GOOD, "Benchmark result: %s total, averaged over a run "
				    "with changing thread counts (%s)", fmt_rate(rb, sizeof(rb), r),
				    atomic_load(&g_impl)->name);
			else
				applog(L_GOOD, "Benchmark result: %s total, %s per thread "
				    "(%d thread%s, %s)", fmt_rate(rb, sizeof(rb), r),
				    fmt_rate(pl, 32, r / nthreads), nthreads,
				    nthreads == 1 ? "" : "s", atomic_load(&g_impl)->name);
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* utilities: --hash, --check-header, --selftest                       */
/* ------------------------------------------------------------------ */

static void print_hash_both(const uint8_t h[32])
{
	char raw[65], disp[65];
	uint8_t r[32];
	int i;
	for (i = 0; i < 32; i++)
		r[i] = h[31 - i];
	bin2hex(raw, h, 32);
	bin2hex(disp, r, 32);
	printf("pow hash (uint256 display order): %s\n", disp);
	printf("pow hash (raw bytes):             %s\n", raw);
}

static int util_hash(const char *hex, int check)
{
	bsty_mem_t m;
	uint8_t hdr[80], h[32];
	const bsty_impl_t *impl = atomic_load(&g_impl);
	char line[1024];
	int fails = 0, lines = 0;
	FILE *in = NULL;

	if (bsty_mem_alloc(&m, BSTY_HUGEPAGES_OFF)) {
		fprintf(stderr, "out of memory\n");
		return 2;
	}
	if (!strcmp(hex, "-"))
		in = stdin;
	for (;;) {
		const char *cur = hex;
		if (in) {
			if (!fgets(line, sizeof(line), in))
				break;
			line[strcspn(line, "\r\n \t")] = 0;
			if (!line[0] || line[0] == '#')
				continue;
			cur = line;
		}
		if (strlen(cur) != 160 || hex2bin(hdr, cur, 80)) {
			fprintf(stderr, "header must be exactly 160 hex characters (80 bytes): %.40s...\n", cur);
			fails++;
		} else {
			impl->hash(&m, hdr, h);
			if (!check) {
				print_hash_both(h);
			} else {
				uint8_t tgt[32], r[32];
				char d1[65], d2[65];
				uint32_t nbits = le32(hdr + 72);
				int i, ok;
				nbits_to_target_le(tgt, nbits);
				ok = bsty_hash_le_target(h, tgt);
				for (i = 0; i < 32; i++) r[i] = h[31 - i];
				bin2hex(d1, r, 32);
				for (i = 0; i < 32; i++) r[i] = tgt[31 - i];
				bin2hex(d2, r, 32);
				printf("%s  pow %s  target %s (bits %08x)  nonce %u\n",
				    ok ? "OK  " : "FAIL", d1, d2, nbits, le32(hdr + 76));
				fflush(stdout);   /* line-by-line use from scripts and tests */
				fails += !ok;
			}
			lines++;
		}
		if (!in)
			break;
	}
	bsty_mem_free(&m);
	if (check && in)
		printf("%d header(s) checked, %d failed\n", lines, fails);
	return fails ? 1 : 0;
}

static int util_selftest(void)
{
	int n, i, fails = 0, pass;
	const bsty_impl_t *L = bsty_impl_list(&n);
	bsty_mem_t m;
	if (bsty_mem_alloc(&m, BSTY_HUGEPAGES_AUTO)) {
		fprintf(stderr, "out of memory\n");
		return 2;
	}
	printf("CPU features: %s\n", bsty_cpu_features());
	for (pass = 0; pass < 2; pass++) {
		const char *hw = bsty_sha_hw_enable(pass == 1);
		if (pass == 1 && !hw)
			break;
		printf("SHA-256: %s\n", hw ? hw : "portable C");
		for (i = 0; i < n; i++) {
			int f;
			if (!L[i].supported()) {
				printf("  %-9s skipped (CPU lacks it)\n", L[i].name);
				continue;
			}
			f = bsty_selftest(&L[i], &m);
			printf("  %-9s %s\n", L[i].name, f ? "FAILED" : "ok");
			fails += f;
		}
	}
	bsty_mem_free(&m);
	printf("%s\n", fails ? "SELF-TEST FAILED" : "all known-answer tests passed");
	return fails ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* options                                                             */
/* ------------------------------------------------------------------ */

enum {
	O_CPU_LIST = 1000, O_CPU_AFFINITY, O_AFFINITY, O_NO_AFFINITY, O_CORES_ONLY,
	O_PRIORITY, O_NO_HUGE, O_IMPL, O_NO_SHA_HW, O_NO_VERIFY, O_SUGGEST,
	O_TLS_VERIFY, O_BENCH, O_BENCH_TIME, O_BENCH_SWEEP, O_PRINT_INT,
	O_SHOW_THREADS, O_NO_CONSOLE, O_NO_COLOR, O_HASH, O_CHECK, O_SELFTEST,
	O_TOPO
};

static const struct option long_opts[] = {
	{ "algo", 1, NULL, 'a' },
	{ "url", 1, NULL, 'o' },
	{ "user", 1, NULL, 'u' },
	{ "pass", 1, NULL, 'p' },
	{ "userpass", 1, NULL, 'O' },
	{ "threads", 1, NULL, 't' },
	{ "cpu-list", 1, NULL, O_CPU_LIST },
	{ "cpu-affinity", 1, NULL, O_CPU_AFFINITY },
	{ "affinity", 0, NULL, O_AFFINITY },
	{ "no-affinity", 0, NULL, O_NO_AFFINITY },
	{ "cores-only", 0, NULL, O_CORES_ONLY },
	{ "cpu-priority", 1, NULL, O_PRIORITY },
	{ "no-hugepages", 0, NULL, O_NO_HUGE },
	{ "impl", 1, NULL, O_IMPL },
	{ "no-sha-hw", 0, NULL, O_NO_SHA_HW },
	{ "no-verify-shares", 0, NULL, O_NO_VERIFY },
	{ "diff-factor", 1, NULL, 'f' },
	{ "suggest-diff", 1, NULL, O_SUGGEST },
	{ "timeout", 1, NULL, 'T' },
	{ "retry-pause", 1, NULL, 'R' },
	{ "tls-verify", 0, NULL, O_TLS_VERIFY },
	{ "benchmark", 0, NULL, O_BENCH },
	{ "bench-time", 1, NULL, O_BENCH_TIME },
	{ "bench-sweep", 0, NULL, O_BENCH_SWEEP },
	{ "print-interval", 1, NULL, O_PRINT_INT },
	{ "show-threads", 0, NULL, O_SHOW_THREADS },
	{ "no-console", 0, NULL, O_NO_CONSOLE },
	{ "no-color", 0, NULL, O_NO_COLOR },
	{ "quiet", 0, NULL, 'q' },
	{ "debug", 0, NULL, 'D' },
	{ "protocol-dump", 0, NULL, 'P' },
	{ "hash", 1, NULL, O_HASH },
	{ "check-header", 1, NULL, O_CHECK },
	{ "selftest", 0, NULL, O_SELFTEST },
	{ "show-topology", 0, NULL, O_TOPO },
	{ "version", 0, NULL, 'V' },
	{ "help", 0, NULL, 'h' },
	{ NULL, 0, NULL, 0 }
};

static void usage(void)
{
	printf(
"Usage: " BSTY_MINER_NAME " [OPTIONS]\n"
"CPU miner for GlobalBoost-Y (BSTY), yescrypt N=2048 r=8 (wallet-exact).\n"
"\n"
"Pool:\n"
"  -o, --url=URL            stratum+tcp://host:port (or stratum+ssl:// with a\n"
"                           TLS build). Repeat -o for failover pools.\n"
"  -u, --user=USER          pool user (usually WALLET_ADDRESS.WORKER)\n"
"  -p, --pass=PASS          pool password (often x, or pool options like d=0.5)\n"
"  -O, --userpass=U:P       user and password together\n"
"  -a, --algo=yescrypt      accepted for cpuminer compatibility (only yescrypt)\n"
"  -f, --diff-factor=F      share target = diff_to_target(pool diff/(65536*F));\n"
"                           default 1 matches cpuminer -a yescrypt. Only change\n"
"                           it if the pool documents a different scale\n"
"      --suggest-diff=D     send mining.suggest_difficulty after login\n"
"  -T, --timeout=S          reconnect after S seconds without data (300)\n"
"  -R, --retry-pause=S      wait between reconnects (10)\n"
"      --tls-verify         verify the pool's TLS certificate\n"
"\n"
"Threads and CPUs:\n"
"  -t, --threads=N          mining threads (default: one per logical CPU)\n"
"      --cores-only         default to one thread per physical core\n"
"      --cpu-list=LIST      pin thread i to the i-th CPU of LIST (0-7,16-23)\n"
"      --cpu-affinity=MASK  cpuminer-style hex mask, e.g. 0xff (<= 64 CPUs)\n"
"      --affinity           force pinning even if topology is unknown\n"
"      --no-affinity        never pin threads\n"
"      --cpu-priority=N     0 idle (default) .. 2 normal .. 5 highest\n"
"\n"
"Hashing:\n"
"      --impl=NAME          code path: list, all (benchmark each), or a name\n"
"                           from --impl list (default: best for this CPU)\n"
"      --no-hugepages       do not use 2 MB pages for the 2 MB scratchpad\n"
"      --no-sha-hw          do not use SHA-NI / ARMv8 SHA2\n"
"      --no-verify-shares   do not re-check found shares with a 2nd code path\n"
"\n"
"Benchmark and verification:\n"
"      --benchmark          hash offline and report speed\n"
"      --bench-time=S       stop the benchmark after S seconds\n"
"      --bench-sweep        try several thread counts, report the best\n"
"      --hash=HEX           print the PoW hash of an 80-byte header\n"
"      --check-header=HEX   hash a header and check it against its own nBits\n"
"                           (use - to read headers from stdin, one per line)\n"
"      --selftest           run all code paths against wallet test vectors\n"
"      --show-topology      print detected cores, L3 domains and placement\n"
"\n"
"Output:\n"
"      --print-interval=S   status line interval (60, benchmark 10)\n"
"      --show-threads       include per-thread rates in status output\n"
"      --no-console         ignore keyboard commands\n"
"      --no-color           plain output\n"
"  -q, --quiet              only errors, warnings and share results\n"
"  -D, --debug              verbose output (includes stratum traffic)\n"
"  -V, --version            version and build info\n"
"\n"
"While mining, type ? and Enter for commands (change threads or pinning live).\n");
}

static int parse_args(int argc, char **argv, const char **hash_hex,
    const char **check_hex, int *selftest, int *show_topo)
{
	int c, i;
	char default_user[512] = "", default_pass[256] = "x";
	int pool_has_user[MAX_POOLS] = { 0 }, pool_has_pass[MAX_POOLS] = { 0 };

	while ((c = getopt_long(argc, argv, "a:o:u:p:O:t:f:T:R:qDPVh", long_opts,
	    NULL)) != -1) {
		switch (c) {
		case 'a':
			if (strcmp(optarg, "yescrypt") && strcmp(optarg, "bsty") &&
			    strcmp(optarg, "yescrypt-bsty") && strcmp(optarg, "globalboost")) {
				fprintf(stderr, "Only -a yescrypt (GlobalBoost-Y) is supported\n");
				return -1;
			}
			break;
		case 'o':
			if (opt.npools >= MAX_POOLS) {
				fprintf(stderr, "too many pools (max %d)\n", MAX_POOLS);
				return -1;
			}
			if (pool_parse_url(&opt.pools[opt.npools], optarg)) {
				fprintf(stderr, "bad pool URL: %s (expected stratum+tcp://host:port)\n",
				    optarg);
				return -1;
			}
			opt.npools++;
			break;
		case 'u':
			snprintf(default_user, sizeof(default_user), "%s", optarg);
			if (opt.npools && !pool_has_user[opt.npools - 1]) {
				snprintf(opt.pools[opt.npools - 1].user,
				    sizeof(opt.pools[0].user), "%s", optarg);
				pool_has_user[opt.npools - 1] = 1;
			}
			break;
		case 'p':
			snprintf(default_pass, sizeof(default_pass), "%s", optarg);
			if (opt.npools && !pool_has_pass[opt.npools - 1]) {
				snprintf(opt.pools[opt.npools - 1].pass,
				    sizeof(opt.pools[0].pass), "%s", optarg);
				pool_has_pass[opt.npools - 1] = 1;
			}
			break;
		case 'O': {
			const char *colon = strchr(optarg, ':');
			if (!colon) {
				fprintf(stderr, "--userpass needs USER:PASS\n");
				return -1;
			}
			snprintf(default_user, sizeof(default_user), "%.*s",
			    (int)(colon - optarg), optarg);
			snprintf(default_pass, sizeof(default_pass), "%s", colon + 1);
			if (opt.npools) {
				snprintf(opt.pools[opt.npools - 1].user,
				    sizeof(opt.pools[0].user), "%s", default_user);
				snprintf(opt.pools[opt.npools - 1].pass,
				    sizeof(opt.pools[0].pass), "%s", default_pass);
				pool_has_user[opt.npools - 1] = pool_has_pass[opt.npools - 1] = 1;
			}
			break;
		}
		case 't':
			opt.threads = atoi(optarg);
			if (opt.threads < 1 || opt.threads > MAX_THREADS) {
				fprintf(stderr, "threads must be 1..%d\n", MAX_THREADS);
				return -1;
			}
			break;
		case O_CPU_LIST:
			opt.ncpu_list = cpu_parse_list(optarg, opt.cpu_list, CPU_MAX);
			if (opt.ncpu_list <= 0) {
				fprintf(stderr, "bad --cpu-list: %s\n", optarg);
				return -1;
			}
			break;
		case O_CPU_AFFINITY:
			opt.ncpu_list = cpu_parse_mask(optarg, opt.cpu_list, CPU_MAX);
			if (opt.ncpu_list <= 0) {
				fprintf(stderr, "bad --cpu-affinity mask: %s\n", optarg);
				return -1;
			}
			break;
		case O_AFFINITY: opt.affinity = 1; break;
		case O_NO_AFFINITY: opt.affinity = 0; opt.ncpu_list = 0; break;
		case O_CORES_ONLY: opt.cores_only = 1; break;
		case O_PRIORITY:
			opt.priority = atoi(optarg);
			if (opt.priority < 0 || opt.priority > 5) {
				fprintf(stderr, "--cpu-priority must be 0..5\n");
				return -1;
			}
			break;
		case O_NO_HUGE: opt.hugepages = 0; break;
		case O_IMPL: opt.impl_name = optarg; break;
		case O_NO_SHA_HW: opt.sha_hw = 0; break;
		case O_NO_VERIFY: opt.verify_shares = 0; break;
		case 'f':
			opt.diff_factor = atof(optarg);
			if (!(opt.diff_factor > 0)) {
				fprintf(stderr, "--diff-factor must be > 0\n");
				return -1;
			}
			break;
		case O_SUGGEST: opt.suggest_diff = atof(optarg); break;
		case 'T': opt.timeout = atoi(optarg); if (opt.timeout < 10) opt.timeout = 10; break;
		case 'R': opt.retry_pause = atoi(optarg); if (opt.retry_pause < 1) opt.retry_pause = 1; break;
		case O_TLS_VERIFY: opt.tls_verify = 1; break;
		case O_BENCH: opt.benchmark = 1; break;
		case O_BENCH_TIME: opt.bench_time = atof(optarg); break;
		case O_BENCH_SWEEP: opt.benchmark = 1; opt.bench_sweep = 1; break;
		case O_PRINT_INT: opt.print_interval = atoi(optarg); break;
		case O_SHOW_THREADS: opt.show_threads = 1; break;
		case O_NO_CONSOLE: opt.console = 0; break;
		case O_NO_COLOR: g_log_color = 0; break;
		case 'q': g_log_quiet = 1; break;
		case 'D': case 'P': g_log_debug = 1; break;
		case O_HASH: *hash_hex = optarg; break;
		case O_CHECK: *check_hex = optarg; break;
		case O_SELFTEST: *selftest = 1; break;
		case O_TOPO: *show_topo = 1; break;
		case 'V':
			printf(BSTY_MINER_NAME " " BSTY_MINER_VERSION "\n");
			printf("PoW core: openwall yespower (YESPOWER_0_5, pers = header), "
			    "verified against the GlobalBoost-Y wallet's yescrypt\n");
			{
				int n;
				const bsty_impl_t *L = bsty_impl_list(&n);
				printf("Code paths:");
				for (i = 0; i < n; i++)
					printf(" %s", L[i].name);
				printf("\nTLS: %s\n", net_tls_available() ? "yes" : "no");
			}
			exit(0);
		case 'h':
			usage();
			exit(0);
		default:
			fprintf(stderr, "Try --help\n");
			return -1;
		}
	}
	if (optind < argc) {
		fprintf(stderr, "unexpected argument: %s\n", argv[optind]);
		return -1;
	}
	for (i = 0; i < opt.npools; i++) {
		if (!pool_has_user[i])
			snprintf(opt.pools[i].user, sizeof(opt.pools[i].user), "%s", default_user);
		if (!pool_has_pass[i])
			snprintf(opt.pools[i].pass, sizeof(opt.pools[i].pass), "%s", default_pass);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	const char *hash_hex = NULL, *check_hex = NULL, *sel;
	int selftest = 0, show_topo = 0, i, nthreads, nimpl;
	pthread_t *th, st, ct;
	char pl[512];
	const bsty_impl_t *L;

	memset(&opt, 0, sizeof(opt));
	opt.affinity = -1;
	opt.priority = 0;
	opt.hugepages = 1;
	opt.diff_factor = 1.0;
	opt.timeout = 300;
	opt.retry_pause = 10;
	opt.console = 1;
	opt.sha_hw = 1;
	opt.verify_shares = 1;

	if (parse_args(argc, argv, &hash_hex, &check_hex, &selftest, &show_topo))
		return 1;
	log_init();
	if (!opt.print_interval)
		opt.print_interval = opt.benchmark ? 10 : 60;

	L = bsty_impl_list(&nimpl);
	if (opt.impl_name && !strcmp(opt.impl_name, "list")) {
		printf("CPU features: %s\n", bsty_cpu_features());
		for (i = 0; i < nimpl; i++)
			printf("  %-9s %-14s %s\n", L[i].name,
			    L[i].supported() ? "supported" : "not supported", L[i].description);
		printf("Default here: %s\n", bsty_impl_best() ? bsty_impl_best()->name : "none");
		return 0;
	}
	if (opt.impl_name && !strcmp(opt.impl_name, "all")) {
		opt.bench_all_impls = 1;
		opt.benchmark = 1;
		opt.impl_name = NULL;
	}
	if (opt.impl_name) {
		atomic_store(&g_impl, bsty_impl_by_name(opt.impl_name));
		if (!atomic_load(&g_impl)) {
			fprintf(stderr, "code path '%s' is unknown or not supported by this CPU "
			    "(see --impl list)\n", opt.impl_name);
			return 1;
		}
	} else {
		atomic_store(&g_impl, bsty_impl_best());
	}
	if (!atomic_load(&g_impl)) {
		fprintf(stderr, "no usable hash implementation for this CPU\n");
		return 1;
	}
	g_sha_hw_name = bsty_sha_hw_enable(opt.sha_hw);

	if (selftest)
		return util_selftest();
	if (hash_hex)
		return util_hash(hash_hex, 0);
	if (check_hex)
		return util_hash(check_hex, 1);

	printf("%s %s - GlobalBoost-Y (BSTY) yescrypt CPU miner\n",
	    BSTY_MINER_NAME, BSTY_MINER_VERSION);
	cpu_topology_detect(&g_topo);
	cpu_topology_print(&g_topo);
	if (show_topo) {
		size_t pos = 0;
		for (i = 0; i < g_topo.ncpus && pos + 40 < sizeof(pl); i++)
			pos += (size_t)snprintf(pl + pos, sizeof(pl) - pos, "%s%d", i ? "," : "",
			    g_topo.order[i]);
		printf("Placement order (thread 0 first): %s\n", pl);
		for (i = 0; i < g_topo.ncpus; i++)
			printf("  cpu %3d  core %3d  L3 domain %2d  smt %d\n", g_topo.cpu[i],
			    g_topo.core[i], g_topo.domain[i], g_topo.smt[i]);
		return 0;
	}

	/* independent code path to double-check every share before submitting */
	if (opt.verify_shares) {
		const bsty_impl_t *cur = atomic_load(&g_impl);
		const char *pref[] = { "generic", "sse2", "neon", NULL };
		for (i = 0; pref[i]; i++) {
			const bsty_impl_t *v = bsty_impl_by_name(pref[i]);
			if (v && v != cur) {
				g_verify_impl = v;
				break;
			}
		}
	}

	/* known-answer self-test before touching a pool */
	{
		bsty_mem_t m;
		int f;
		if (bsty_mem_alloc(&m, BSTY_HUGEPAGES_OFF)) {
			applog(L_ERR, "out of memory");
			return 1;
		}
		f = bsty_selftest(atomic_load(&g_impl), &m);
		if (!f && g_verify_impl)
			f = bsty_selftest(g_verify_impl, &m);
		bsty_mem_free(&m);
		if (f) {
			applog(L_ERR, "Self-test FAILED: this build does not reproduce the "
			    "wallet's hashes. Refusing to mine.");
			return 1;
		}
	}
	sel = atomic_load(&g_impl)->name;
	applog(L_INFO, "Hash code path: %s (%s), SHA-256: %s, self-test passed",
	    sel, atomic_load(&g_impl)->description, g_sha_hw_name ? g_sha_hw_name : "portable C");
	applog(L_DEBUG, "CPU features: %s", bsty_cpu_features());
	if (g_verify_impl)
		applog(L_DEBUG, "Shares are double-checked with the %s code path",
		    g_verify_impl->name);

	/* thread count and placement */
	if (opt.threads)
		nthreads = opt.threads;
	else if (opt.ncpu_list)
		nthreads = opt.ncpu_list;
	else if (opt.cores_only)
		nthreads = g_topo.ncores;
	else
		nthreads = g_topo.ncpus;
	n_threads_created = nthreads > g_topo.ncpus ? nthreads : g_topo.ncpus;
	if (n_threads_created > MAX_THREADS)
		n_threads_created = MAX_THREADS;
	if (nthreads > g_topo.ncpus)
		applog(L_WARN, "%d threads on %d logical CPUs: oversubscribed, expect "
		    "lower total hashrate", nthreads, g_topo.ncpus);
	g_thr_stat = (thr_stat_t *)calloc((size_t)n_threads_created, sizeof(thr_stat_t));
	th = (pthread_t *)calloc((size_t)n_threads_created, sizeof(pthread_t));
	if (!g_thr_stat || !th) {
		applog(L_ERR, "out of memory");
		return 1;
	}
	compute_placement();
	atomic_store(&g_active_threads, nthreads);
	describe_placement(nthreads, pl, sizeof(pl));
	applog(L_INFO, "%d mining threads, CPUs: %s, priority %d", nthreads, pl,
	    opt.priority);
	if (!opt.benchmark && !opt.npools) {
		applog(L_ERR, "no pool given: use -o stratum+tcp://host:port -u USER -p PASS "
		    "(or --benchmark)");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
#ifdef _WIN32
	SetConsoleCtrlHandler(on_console_ctrl, TRUE);
#endif
	bsty_mem_prepare(opt.hugepages ? BSTY_HUGEPAGES_AUTO : BSTY_HUGEPAGES_OFF);
	g_start_time = now_sec();
	sample_now();                       /* baseline for hashrate windows */

	for (i = 0; i < n_threads_created; i++)
		if (pthread_create(&th[i], NULL, miner_thread, (void *)(intptr_t)i)) {
			applog(L_ERR, "cannot start thread %d", i);
			return 1;
		}

	/* report how the scratchpads got backed once threads have allocated */
	{
		double until = now_sec() + 5;
		while (now_sec() < until && !atomic_load(&g_quit)) {
			int got = 0, k;
			for (k = 0; k < 4; k++)
				got += atomic_load(&g_pages_count[k]);
			if (got + atomic_load(&g_alloc_failures) >= nthreads)
				break;
			sleep_ms(20);
		}
		applog(L_INFO, "Scratchpad memory (2 MB per thread): %d hugetlb, %d THP, "
		    "%d large-page, %d regular 4 KB%s",
		    atomic_load(&g_pages_count[BSTY_PAGES_HUGETLB]),
		    atomic_load(&g_pages_count[BSTY_PAGES_THP]),
		    atomic_load(&g_pages_count[BSTY_PAGES_LARGE]),
		    atomic_load(&g_pages_count[BSTY_PAGES_NORMAL]),
		    opt.hugepages ? "" : " (huge pages disabled)");
		if (atomic_load(&g_alloc_failures)) {
			applog(L_ERR, "Some threads could not allocate memory");
		}
	}

	if (opt.benchmark) {
		int rc;
		if (opt.console && !opt.bench_sweep && !opt.bench_all_impls &&
		    isatty(fileno(stdin))) {
			if (!pthread_create(&ct, NULL, console_thread, NULL))
				pthread_detach(ct);
			applog(L_INFO, "Type ? and Enter for commands (threads, pinning, stats)");
		}
		rc = run_benchmark();
		atomic_store(&g_quit, 1);
		for (i = 0; i < n_threads_created; i++)
			pthread_join(th[i], NULL);
		return rc;
	}

	if (net_global_init()) {
		applog(L_ERR, "network init failed");
		return 1;
	}
	if (pthread_create(&st, NULL, stratum_thread, NULL)) {
		applog(L_ERR, "cannot start stratum thread");
		return 1;
	}
	pthread_detach(st);
	if (opt.console && isatty(fileno(stdin))) {
		if (!pthread_create(&ct, NULL, console_thread, NULL))
			pthread_detach(ct);
		applog(L_INFO, "Type ? and Enter for commands (threads, pinning, stats)");
	}

	{
		double next = now_sec() + opt.print_interval;
		while (!atomic_load(&g_quit)) {
			sleep_ms(1000);
			sample_now();
			if (now_sec() >= next) {
				print_status(opt.show_threads);
				next += opt.print_interval;
			}
		}
	}
	applog(L_INFO, "Shutting down...");
	for (i = 0; i < n_threads_created; i++)
		pthread_join(th[i], NULL);
	print_status(0);
	return 0;
}
