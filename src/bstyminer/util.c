/* util.c - logging, hex, time, targets and small helpers for bsty-miner. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <pthread.h>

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

#include "yespower/sha256.h"

int g_log_color = 1;
int g_log_debug = 0;
int g_log_quiet = 0;

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

void log_init(void)
{
	if (!isatty(fileno(stdout)))
		g_log_color = 0;
#ifdef _WIN32
	if (g_log_color) {
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		DWORD mode = 0;
		if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode) ||
		    !SetConsoleMode(h, mode | 0x0004 /* VT processing */))
			g_log_color = 0;
	}
#endif
}

void applog(int level, const char *fmt, ...)
{
	static const char *col[] = {
		"\x1b[1;31m", "\x1b[33m", "\x1b[1;37m", "", "\x1b[1;32m", "\x1b[90m"
	};
	char tbuf[32];
	time_t t;
	struct tm tm;
	va_list ap;

	if (level == L_DEBUG && !g_log_debug)
		return;
	if (g_log_quiet && level > L_WARN && level != L_GOOD)
		return;

	t = time(NULL);
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm);

	pthread_mutex_lock(&log_lock);
	if (g_log_color)
		printf("[%s] %s", tbuf, col[level]);
	else
		printf("[%s] ", tbuf);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	if (g_log_color && col[level][0])
		printf("\x1b[0m");
	printf("\n");
	fflush(stdout);
	pthread_mutex_unlock(&log_lock);
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

int hex2bin(uint8_t *out, const char *hex, size_t outlen)
{
	size_t i;
	if (!hex || strlen(hex) < outlen * 2)
		return -1;
	for (i = 0; i < outlen; i++) {
		int hi = hexval((unsigned char)hex[2 * i]);
		int lo = hexval((unsigned char)hex[2 * i + 1]);
		if (hi < 0 || lo < 0)
			return -1;
		out[i] = (uint8_t)(hi << 4 | lo);
	}
	return 0;
}

void bin2hex(char *out, const uint8_t *in, size_t len)
{
	static const char d[] = "0123456789abcdef";
	size_t i;
	for (i = 0; i < len; i++) {
		out[2 * i] = d[in[i] >> 4];
		out[2 * i + 1] = d[in[i] & 15];
	}
	out[2 * len] = 0;
}

char *bin2hex_alloc(const uint8_t *in, size_t len)
{
	char *s = (char *)malloc(2 * len + 1);
	if (s)
		bin2hex(s, in, len);
	return s;
}

double now_sec(void)
{
#ifdef _WIN32
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart / (double)f.QuadPart;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

void sleep_ms(unsigned ms)
{
#ifdef _WIN32
	Sleep(ms);
#else
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
#endif
}

void sha256d(uint8_t out[32], const void *data, size_t len)
{
	uint8_t h[32];
	SHA256_Buf(data, len, h);
	SHA256_Buf(h, 32, out);
}

/* cpuminer's diff_to_target(), on 32-bit little-endian words. */
static void diff_to_target_words(uint32_t *target, double diff)
{
	uint64_t m;
	int k;
	for (k = 6; k > 0 && diff > 1.0; k--)
		diff /= 4294967296.0;
	m = (uint64_t)(4294901760.0 / diff);
	if (m == 0 && k == 6) {
		memset(target, 0xff, 32);
	} else {
		memset(target, 0, 32);
		target[k] = (uint32_t)m;
		target[k + 1] = (uint32_t)(m >> 32);
	}
}

void diff_to_target_le(uint8_t target[32], double pool_diff, double diff_factor)
{
	uint32_t w[8];
	int i;
	if (pool_diff <= 0)
		pool_diff = 1;
	if (diff_factor <= 0)
		diff_factor = 1;
	diff_to_target_words(w, pool_diff / (65536.0 * diff_factor));
	for (i = 0; i < 8; i++) {
		target[4 * i] = (uint8_t)w[i];
		target[4 * i + 1] = (uint8_t)(w[i] >> 8);
		target[4 * i + 2] = (uint8_t)(w[i] >> 16);
		target[4 * i + 3] = (uint8_t)(w[i] >> 24);
	}
}

void nbits_to_target_le(uint8_t target[32], uint32_t nbits)
{
	int exp = (int)(nbits >> 24);
	uint32_t mant = nbits & 0x007fffff;
	int i;
	memset(target, 0, 32);
	if (exp <= 3) {
		mant >>= 8 * (3 - exp);
		target[0] = (uint8_t)mant;
		target[1] = (uint8_t)(mant >> 8);
		target[2] = (uint8_t)(mant >> 16);
		return;
	}
	for (i = 0; i < 3; i++) {
		int pos = exp - 3 + i;
		if (pos < 32)
			target[pos] = (uint8_t)(mant >> (8 * i));
	}
}

double hash_to_pool_diff(const uint8_t hash[32], double diff_factor)
{
	double h = 0, diff1;
	int i;
	for (i = 31; i >= 0; i--)
		h = h * 256.0 + hash[i];
	if (h <= 0)
		return 1e300;
	if (diff_factor <= 0)
		diff_factor = 1;
	diff1 = 65535.0 * ldexp(1.0, 224) * diff_factor;
	return diff1 / h;
}

const char *fmt_rate(char *buf, size_t n, double hps)
{
	if (hps >= 1e9) snprintf(buf, n, "%.2f GH/s", hps / 1e9);
	else if (hps >= 1e6) snprintf(buf, n, "%.2f MH/s", hps / 1e6);
	else if (hps >= 1e3) snprintf(buf, n, "%.2f kH/s", hps / 1e3);
	else snprintf(buf, n, "%.1f H/s", hps);
	return buf;
}
