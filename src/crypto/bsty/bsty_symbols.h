/*
 * bsty_symbols.h - force-included (-include) into every core translation
 * unit. Gives the vendored SHA-256 code bsty_-prefixed link names, so the
 * core can be linked into other miners (cpuminer-multi, cpuminer-opt, ...)
 * that ship their own SHA256/PBKDF2 symbols, without clashes.
 */
#ifndef BSTY_SYMBOLS_H
#define BSTY_SYMBOLS_H
#define libcperciva_SHA256_Init     bsty_SHA256_Init
#define libcperciva_SHA256_Update   bsty_SHA256_Update
#define libcperciva_SHA256_Final    bsty_SHA256_Final
#define libcperciva_SHA256_Buf      bsty_SHA256_Buf
#define libcperciva_SHA256_CTX      bsty_SHA256_CTX
#define libcperciva_HMAC_SHA256_Init   bsty_HMAC_SHA256_Init
#define libcperciva_HMAC_SHA256_Update bsty_HMAC_SHA256_Update
#define libcperciva_HMAC_SHA256_Final  bsty_HMAC_SHA256_Final
#define libcperciva_HMAC_SHA256_Buf    bsty_HMAC_SHA256_Buf
#define libcperciva_HMAC_SHA256_CTX    bsty_HMAC_SHA256_CTX
#define PBKDF2_SHA256               bsty_PBKDF2_SHA256
#endif
