/* util.h - logging, hex, time, targets and small helpers for bsty-miner. */
#ifndef BSTY_MINER_UTIL_H
#define BSTY_MINER_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#define BSTY_MINER_VERSION "1.0.0"
#define BSTY_MINER_NAME "bsty-miner"

enum { L_ERR = 0, L_WARN, L_NOTICE, L_INFO, L_GOOD, L_DEBUG };

extern int g_log_color;
extern int g_log_debug;
extern int g_log_quiet;

void log_init(void);
void applog(int level, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Hex helpers. hex2bin returns 0 on success. */
int hex2bin(uint8_t *out, const char *hex, size_t outlen);
void bin2hex(char *out, const uint8_t *in, size_t len);
char *bin2hex_alloc(const uint8_t *in, size_t len);

/* Monotonic time in seconds (double) and milliseconds sleep. */
double now_sec(void);
void sleep_ms(unsigned ms);

/* SHA-256d (uses the vendored yespower sha256.c). */
void sha256d(uint8_t out[32], const void *data, size_t len);

/*
 * Stratum difficulty -> 256-bit little-endian share target, matching
 * cpuminer-multi / cpuminer-opt for yescrypt pools:
 *   target = diff_to_target(pool_diff / (65536 * diff_factor))
 */
void diff_to_target_le(uint8_t target[32], double pool_diff, double diff_factor);
/* Compact nBits -> 256-bit little-endian target. */
void nbits_to_target_le(uint8_t target[32], uint32_t nbits);
/* Pool difficulty achieved by a hash (same scale as stratum difficulty). */
double hash_to_pool_diff(const uint8_t hash[32], double diff_factor);

/* Pretty-print a hashrate into buf ("12.34 kH/s"). */
const char *fmt_rate(char *buf, size_t n, double hps);

#endif
