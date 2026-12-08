25.1.0 Release Notes
====================

GlobalBoost Core version 25.1.0 is available from:

  <https://github.com/GlobalBoost/GlobalBoost-Y/releases>

This release adds mining to the wallet, refreshes the GlobalBoost branding,
and includes the bug and security fixes from Bitcoin Core 25.1 and 25.2.

Please report bugs using the issue tracker at GitHub:

  <https://github.com/GlobalBoost/GlobalBoost-Y/issues>

How to Upgrade
==============

Shut down the old version completely (this can take a few minutes), then
run the installer on Windows, or replace the binaries on Linux and macOS.
Existing wallets and block data are used as they are; no reindex is needed.

New features
============

Mining in the wallet
--------------------

- New **Mining** tab (Alt+5): solo mine to this wallet or mine with a pool,
  choose CPU threads, create a payout address, optionally mine only while
  the computer is idle (Windows) and start automatically when the wallet
  opens. Shows hashrate, code path, network difficulty and hashrate,
  expected time to find a block, blocks found or pool shares, and a log.
  See `doc/mining.md`.
- The built-in solo miner uses the optimized GlobalBoost yescrypt core from
  bsty-miner 1.0.0 (openwall yespower, yescrypt 0.5 mode) with run-time
  selection of SSE2, AVX, XOP, AVX-512VL or NEON code paths, hardware
  SHA-256 (SHA-NI, ARMv8 SHA2) and huge pages. It refuses to start if its
  known-answer self-test fails, re-checks every solution with the consensus
  hash before submitting it, runs at low thread priority and waits until the
  node is connected and synced.
- Pool mining runs the bundled `bsty-miner` program, which is now built
  with the wallet and included in the Windows installer.

New RPCs and options
--------------------

- `setgenerate generate ( genproclimit "address" )`: start or stop the
  built-in miner.
- `getgenerate`: whether the built-in miner is running.
- `getmininginfo` has a new `internalminer` object with the miner's state,
  hashrate, thread count, payout address and blocks found.
- `-gen`, `-genproclimit=<n>`, `-miningaddress=<addr>`: mine from startup.

Branding
--------

- New GlobalBoost logo and icon for the application, Windows installer,
  macOS bundle and Linux pixmaps; GlobalBoost colors on the splash screen
  and Mining tab; links point to https://globalboost.ai.
- The About dialog and splash screen again credit the Bitcoin Core
  developers alongside the GlobalBoost Core developers.

Fixes from Bitcoin Core 25.1 and 25.2
=====================================

- P2P and validation: blocks with a mutated merkle tree or witness
  commitment are rejected before they can interfere with block download
  (`IsBlockMutated`); merkle and witness checks are cached; only the peer
  a block was requested from is asked for the full block; up to 3 parallel
  compact block transaction fetches.
- RPC: fixed a crash in `getrawtransaction` when querying a mempool
  transaction with verbosity 2 on a pruned node; fixed handling of
  invalid bech32 addresses.
- REST: fixed a crash in `/deploymentinfo`.
- HTTP: closed connections are tracked correctly, fixing shutdown hangs.
- Wallet: fixed a use-after-free in `WalletBatch::EraseRecords`; failed
  `getnewaddress`/`getrawchangeaddress` no longer change keypool sizes;
  `MarkConflicted` checks block heights; several descriptor migration fixes.
- Fee estimation: estimates are flushed periodically and stale estimate
  files are no longer read.
- GUI: fixed a crash when selecting "Mask values" in the transaction view;
  macOS menu bar and dock fixes.

Build and maintenance
=====================

- Restored the executable bit on `autogen.sh`, `share/genbuild.sh`, the
  functional tests and the contrib scripts (lost in the 25.0 import), so the
  documented build steps work again.
- depends: the fallback download mirror pointed to a domain that does not
  exist, and Boost's and Qt 5.15.5's primary download locations had moved;
  all three now point to working locations. Includes the upstream 25.x
  depends fixes (xcb-proto 1.15.2, Qt build fixes for newer macOS tools).
- New GitHub Actions workflow builds the Windows installer, a Windows zip
  and a Linux tarball for every push, and publishes them to a GitHub
  Release when a `v*` tag is pushed.
- New `contrib/devtools/chainparams_refresh.py` updates the mainnet
  assumed-valid block, minimum chain work, transaction statistics and
  (optionally) checkpoints from a synced node, checks the DNS seeds and
  collects good peers for the fixed seed list.
- New functional test `mining_internal_miner.py`.
- `SECURITY.md` now points to GitHub private vulnerability reporting.

Credits
=======

Thanks to everyone who contributed to this release, to the Bitcoin Core
developers whose 25.x fixes are included, and to Alexander Peslyak
(openwall) for yespower.
