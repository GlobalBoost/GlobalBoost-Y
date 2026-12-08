# BSTY optimized proof-of-work core

This is the hash core of [bsty-miner](https://github.com/GlobalBoost/bsty-miner):
openwall's optimized yespower code in yespower 0.5 mode, which computes the
GlobalBoost-Y proof of work (yescrypt 0.5, N=2048, r=8, with the BSTY
ClientKey step) with SSE2, AVX, XOP, AVX-512VL or NEON code paths picked at
run time, plus hardware SHA-256 (SHA-NI / ARMv8 SHA2).

It is used **only for mining** (the built-in miner in `node/internal_miner.cpp`
and the `bsty-miner` pool client in `src/bsty-miner/`). Block validation
keeps using the consensus implementation in `src/crypto/yescrypt/`, and every
block the built-in miner finds is re-checked with that consensus code before
it is submitted.

`bsty_vectors.h` holds known-answer vectors produced with the consensus code;
the miner refuses to start if the selected code path does not reproduce them.
See `yespower/LOCAL_CHANGES` for the two-line hook added to upstream sha256.c.
