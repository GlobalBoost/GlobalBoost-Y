/*
 * bsty_core.c - BSTY proof-of-work hash built on openwall's optimized
 * yespower (vendored unmodified in yespower/).
 *
 * This translation unit is compiled once per SIMD code path with
 * -DBSTY_VARIANT=<name> plus the matching instruction-set flags
 * (for example -DBSTY_VARIANT=avx -mavx). Each build exports a single
 * function, bsty_hash_<name>(), and keeps every upstream symbol private
 * to it, so several variants can live in one binary and be picked at
 * runtime.
 *
 * What gets computed (identical to the GlobalBoost-Y wallet's
 * yescrypt_hash(), see src/crypto/yescrypt in the wallet):
 *
 *   sha  = SHA256(header)
 *   B    = PBKDF2-HMAC-SHA256(key = sha, salt = header, c = 1, 1024 bytes)
 *   key2 = B[0..31]
 *   B    = SMix (yescrypt 0.5: pwxform, RW, t = 0, N = 2048, r = 8)
 *   out  = PBKDF2-HMAC-SHA256(key = key2, salt = B, c = 1, 32 bytes)
 *   out  = SHA256(HMAC-SHA256(key = out, msg = header))   <- BSTY ClientKey
 *
 * which is the YESPOWER_0_5 branch of upstream yespower() with
 * pers = header. The only thing done differently from calling upstream
 * yespower() is memory management: buffers come from bsty_mem_t (so the
 * 2 MiB V array can sit on a huge page and nothing is allocated or
 * checked per hash), and N and r are compile-time constants.
 */

#ifndef BSTY_VARIANT
#error "Define BSTY_VARIANT (e.g. -DBSTY_VARIANT=sse2)"
#endif

#ifdef BSTY_USE_SSE2NEON
/*
 * ARM64: run yespower's SSE2 code path on NEON through sse2neon.
 * The include path for this variant contains a small emmintrin.h shim
 * that pulls in sse2neon.h.
 */
#ifndef __SSE2__
#define __SSE2__ 1
#endif
#ifndef __SSE__
#define __SSE__ 1
#endif
#endif

#include "bsty_hash.h"

#define BSTY_CAT2(a, b) a##_##b
#define BSTY_CAT(a, b) BSTY_CAT2(a, b)
#define BSTY_FN(name) BSTY_CAT(name, BSTY_VARIANT)

/* Keep upstream's public symbols private to this variant. */
#define yespower            BSTY_FN(bsty_yp_yespower)
#define yespower_tls        BSTY_FN(bsty_yp_yespower_tls)
#define yespower_init_local BSTY_FN(bsty_yp_init_local)
#define yespower_free_local BSTY_FN(bsty_yp_free_local)

#include "yespower/yespower-opt.c"

/*
 * After the include, "smix" names upstream's yescrypt 0.5 (pass 1) SMix,
 * because the 1.0 pass is compiled as smix_1_0 and upstream #undefs smix.
 */

void BSTY_FN(bsty_hash)(const bsty_mem_t *m,
    const uint8_t in[BSTY_HEADER_SIZE], uint8_t out[BSTY_HASH_SIZE]);

void BSTY_FN(bsty_hash)(const bsty_mem_t *m,
    const uint8_t in[BSTY_HEADER_SIZE], uint8_t out[BSTY_HASH_SIZE])
{
	pwxform_ctx_t ctx;
	uint8_t sha256[32];
	uint8_t *B = m->B;

	memset(&ctx, 0, sizeof(ctx));
	ctx.Sbytes = 2 * Swidth_to_Sbytes1(Swidth_0_5);
	ctx.S0 = m->S;
	ctx.S1 = m->S + Swidth_to_Sbytes1(Swidth_0_5);

	SHA256_Buf(in, BSTY_HEADER_SIZE, sha256);
	PBKDF2_SHA256(sha256, sizeof(sha256), in, BSTY_HEADER_SIZE, 1,
	    B, BSTY_B_SIZE);
	memcpy(sha256, B, sizeof(sha256));
	smix(B, BSTY_R, BSTY_N, (salsa20_blk_t *)m->V,
	    (salsa20_blk_t *)m->XY, &ctx);
	PBKDF2_SHA256(sha256, sizeof(sha256), B, BSTY_B_SIZE, 1,
	    out, BSTY_HASH_SIZE);

	/* GlobalBoost-Y ClientKey: HMAC message is the header itself. */
	HMAC_SHA256_Buf(out, BSTY_HASH_SIZE, in, BSTY_HEADER_SIZE, sha256);
	SHA256_Buf(sha256, sizeof(sha256), out);
}
