/*
 * bsty_sha_hw.c - hardware SHA-256 block compression (x86 SHA-NI and
 * ARMv8 SHA2), hooked into the vendored sha256.c through
 * bsty_sha256_hw_compress. SHA-256 is about 2% of a BSTY hash (one
 * SHA256 + two PBKDF2 + one HMAC per nonce, roughly 95 compressions),
 * so this is a small, output-neutral speedup. It is checked against
 * the scalar code at startup and switched off on any mismatch.
 *
 * x86: compiled with -msha -mssse3 -msse4.1 (only this file).
 * ARM64: compiled with -march=armv8-a+crypto (only this file).
 */
#include <stdint.h>
#include <string.h>

#include "bsty_hash.h"

extern void (*bsty_sha256_hw_compress)(uint32_t state[8], const uint8_t block[64]);

static const uint32_t K256[64] __attribute__((aligned(16))) = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
	0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#if defined(BSTY_SHA_NI)
#include <immintrin.h>

static void sha256_ni(uint32_t state[8], const uint8_t block[64])
{
	const __m128i MASK = _mm_set_epi64x(0x0c0d0e0f08090a0bULL,
	    0x0405060700010203ULL);
	__m128i STATE0, STATE1, MSG, TMP, ABEF_SAVE, CDGH_SAVE, W[4];
	int g;

	TMP = _mm_loadu_si128((const __m128i *)&state[0]);
	STATE1 = _mm_loadu_si128((const __m128i *)&state[4]);
	TMP = _mm_shuffle_epi32(TMP, 0xB1);            /* CDAB */
	STATE1 = _mm_shuffle_epi32(STATE1, 0x1B);      /* EFGH */
	STATE0 = _mm_alignr_epi8(TMP, STATE1, 8);      /* ABEF */
	STATE1 = _mm_blend_epi16(STATE1, TMP, 0xF0);   /* CDGH */
	ABEF_SAVE = STATE0;
	CDGH_SAVE = STATE1;

	for (g = 0; g < 4; g++)
		W[g] = _mm_shuffle_epi8(
		    _mm_loadu_si128((const __m128i *)(block + 16 * g)), MASK);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC unroll 16
#endif
	for (g = 0; g < 16; g++) {
		__m128i Wg;
		if (g < 4) {
			Wg = W[g];
		} else {
			/* W[t] = s1(W[t-2]) + W[t-7] + s0(W[t-15]) + W[t-16] */
			__m128i X = _mm_sha256msg1_epu32(W[g & 3], W[(g - 3) & 3]);
			X = _mm_add_epi32(X, _mm_alignr_epi8(W[(g - 1) & 3],
			    W[(g - 2) & 3], 4));
			Wg = _mm_sha256msg2_epu32(X, W[(g - 1) & 3]);
			W[g & 3] = Wg;
		}
		MSG = _mm_add_epi32(Wg, _mm_load_si128((const __m128i *)&K256[4 * g]));
		STATE1 = _mm_sha256rnds2_epu32(STATE1, STATE0, MSG);
		MSG = _mm_shuffle_epi32(MSG, 0x0E);
		STATE0 = _mm_sha256rnds2_epu32(STATE0, STATE1, MSG);
	}

	STATE0 = _mm_add_epi32(STATE0, ABEF_SAVE);
	STATE1 = _mm_add_epi32(STATE1, CDGH_SAVE);
	TMP = _mm_shuffle_epi32(STATE0, 0x1B);         /* FEBA */
	STATE1 = _mm_shuffle_epi32(STATE1, 0xB1);      /* DCHG */
	STATE0 = _mm_blend_epi16(TMP, STATE1, 0xF0);   /* DCBA */
	STATE1 = _mm_alignr_epi8(STATE1, TMP, 8);      /* ABEF */
	_mm_storeu_si128((__m128i *)&state[0], STATE0);
	_mm_storeu_si128((__m128i *)&state[4], STATE1);
}

static int hw_supported(void)
{
	__builtin_cpu_init();
	/* GCC 11+ knows "sha"; check CPUID leaf 7 directly to be safe. */
	{
		unsigned a, b, c, d;
		__asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
		    : "a"(7), "c"(0));
		if (!(b & (1u << 29)))                 /* SHA */
			return 0;
	}
	return __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("ssse3");
}
#define HW_FN sha256_ni
#define HW_NAME "SHA-NI"

#elif defined(BSTY_SHA_ARM)
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#include <asm/hwcap.h>
#endif

static void sha256_armv8(uint32_t state[8], const uint8_t block[64])
{
	uint32x4_t S0 = vld1q_u32(&state[0]), S1 = vld1q_u32(&state[4]);
	uint32x4_t A0 = S0, A1 = S1, W[4], T, P;
	int g;

	for (g = 0; g < 4; g++)
		W[g] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16 * g)));
	for (g = 0; g < 16; g++) {
		if (g >= 4)
			W[g & 3] = vsha256su1q_u32(
			    vsha256su0q_u32(W[g & 3], W[(g - 3) & 3]),
			    W[(g - 2) & 3], W[(g - 1) & 3]);
		T = vaddq_u32(W[g & 3], vld1q_u32(&K256[4 * g]));
		P = S0;
		S0 = vsha256hq_u32(S0, S1, T);
		S1 = vsha256h2q_u32(S1, P, T);
	}
	vst1q_u32(&state[0], vaddq_u32(S0, A0));
	vst1q_u32(&state[4], vaddq_u32(S1, A1));
}

static int hw_supported(void)
{
#if defined(__linux__) && defined(HWCAP_SHA2)
	return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#else
	return 0;
#endif
}
#define HW_FN sha256_armv8
#define HW_NAME "ARMv8 SHA2"
#endif

/* ------------------------------------------------------------------ */

#ifdef HW_FN
/* Scalar reference compression for the startup cross-check. */
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_scalar(uint32_t st[8], const uint8_t blk[64])
{
	uint32_t w[64], a, b, c, d, e, f, g, h;
	int i;
	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)blk[4 * i] << 24 | (uint32_t)blk[4 * i + 1] << 16 |
		    (uint32_t)blk[4 * i + 2] << 8 | blk[4 * i + 3];
	for (i = 16; i < 64; i++)
		w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10)) +
		    w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^
		    (w[i - 15] >> 3)) + w[i - 16];
	a = st[0]; b = st[1]; c = st[2]; d = st[3];
	e = st[4]; f = st[5]; g = st[6]; h = st[7];
	for (i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) +
		    ((e & f) ^ (~e & g)) + K256[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) +
		    ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += d;
	st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static int hw_selfcheck(void)
{
	uint64_t x = 0x0123456789abcdefull;
	int n, i;
	for (n = 0; n < 256; n++) {
		uint32_t s1[8], s2[8];
		uint8_t blk[64];
		for (i = 0; i < 8; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			s1[i] = s2[i] = (uint32_t)x;
		}
		for (i = 0; i < 64; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			blk[i] = (uint8_t)(x >> 24);
		}
		HW_FN(s1, blk);
		sha256_scalar(s2, blk);
		if (memcmp(s1, s2, sizeof(s1)))
			return 0;
	}
	return 1;
}
#endif

/*
 * Enable (1) or disable (0) hardware SHA. Returns the name of the
 * hardware path in use, or NULL if it is off/unavailable.
 * Must be called before hashing threads start.
 */
const char *bsty_sha_hw_enable(int enable)
{
	bsty_sha256_hw_compress = NULL;
#ifdef HW_FN
	if (enable && hw_supported() && hw_selfcheck()) {
		bsty_sha256_hw_compress = HW_FN;
		return HW_NAME;
	}
#else
	(void)enable;
#endif
	return NULL;
}
