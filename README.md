<p align="center">
  <img src="doc/images/globalboost-logo.png" alt="GlobalBoost" width="420">
</p>

GlobalBoost Core (BSTY)
=======================

GlobalBoost Core is the full-node wallet for **GlobalBoost-Y (BSTY)**, a
proof-of-work cryptocurrency running since 2014 with yescrypt mining,
SegWit and Taproot. It downloads and fully validates every block and
transaction, keeps your keys on your own computer, and, starting with
25.1.0, **lets you mine BSTY straight from the wallet**.

- Website: https://globalboost.ai and https://Globalboo.ST
- Downloads: [GitHub Releases](https://github.com/GlobalBoost/GlobalBoost-Y/releases)
- Standalone CPU miner: [bsty-miner](https://github.com/GlobalBoost/bsty-miner)

What's new in 25.1.0
--------------------

- **Mining tab in the wallet.** Solo mine whole blocks to your own wallet,
  or join a pool, with your CPU. Choose the number of threads, mine only
  while the computer is idle (Windows), and start automatically when the
  wallet opens. See [doc/mining.md](doc/mining.md).
- **Optimized miner built in.** The wallet uses the same optimized
  yescrypt core as bsty-miner (SSE2/AVX/AVX-512/NEON, hardware SHA-256,
  huge pages), about 10% faster than the classic yescrypt code. Every block
  it finds is re-checked with the consensus code before it is submitted.
- **New RPCs:** `setgenerate`, `getgenerate`, and miner status in
  `getmininginfo`; daemon options `-gen`, `-genproclimit`, `-miningaddress`.
- **New GlobalBoost branding** across the app, installer and icons.
- **Bitcoin Core 25.1 and 25.2 fixes**, including protection against
  mutated blocks, an RPC crash fix, a wallet use-after-free fix and a
  GUI crash fix. See [doc/release-notes.md](doc/release-notes.md).
- **Build fixes:** the source builds again out of the box (script
  permissions, dependency download mirrors), and GitHub Actions now builds
  the Windows installer and Linux binaries for every release.

Mining from the wallet
----------------------

1. Open the **Mining** tab.
2. Pick **Solo** (block rewards go straight to this wallet) or **Pool**
   (enter the pool address from your pool's "getting started" page).
3. Choose how many CPU threads to use and click **New address** for the
   payout address.
4. Click **Start mining**.

From the command line or `globalboost-cli`:

```sh
globalboost-cli setgenerate true 4 "$(globalboost-cli getnewaddress)"   # 4 threads
globalboost-cli getmininginfo                                            # status
globalboost-cli setgenerate false                                        # stop
globalboostd -gen -genproclimit=4 -miningaddress=<your address>          # mine from startup
```

Solo mining waits until the node is connected and synced. Mined coins can
be spent after 100 confirmations.

Network
-------

| | Mainnet |
|---|---|
| P2P port | 8226 |
| RPC port | 8225 |
| Target block time | 10 minutes |
| Block reward halving | every 240,000 blocks |
| Proof of work | yescrypt (N=2048, r=8, GlobalBoost personalization) |
| Addresses | `gb1...` (SegWit and Taproot), `X...` or `Y...` (legacy) |

Building
--------

- Linux: see [doc/build-unix.md](doc/build-unix.md). In short:

  ```sh
  ./autogen.sh
  ./configure --with-gui=qt5
  make -j"$(nproc)"
  ```

- Windows: download the installer from Releases (built by
  [GitHub Actions](.github/workflows/build.yml)), or cross-compile from
  Linux as in [doc/build-windows.md](doc/build-windows.md).
- macOS: see [doc/build-osx.md](doc/build-osx.md).

`make` also builds `bsty-miner`, the pool mining client used by the
Mining tab; `--disable-bsty-miner` skips it.

Testing
-------

```sh
./src/bsty-miner --selftest                  # optimized PoW core vs consensus test vectors
test/functional/mining_internal_miner.py     # built-in miner test

# Unit tests, skipping the inherited cases that still check Bitcoin values
# (listed with reasons in test/unit-known-failures.txt), as CI does:
./src/test/test_globalboost $(grep -v '^#' test/unit-known-failures.txt | grep . | sed 's|^|--run_test=!|')

test/functional/test_runner.py               # all functional tests (needs a build with wallet)
```

Some inherited unit and functional tests still expect Bitcoin's values
(for example a 50 coin block reward) and fail on GlobalBoost until they are
updated.

Maintainers
-----------

Before a release, refresh the mainnet chain parameters (assumed-valid
block, minimum chain work, transaction statistics, optional checkpoint)
from a fully synced node:

```sh
contrib/devtools/chainparams_refresh.py --apply --checkpoint --seeds
```

License
-------

GlobalBoost Core is released under the terms of the MIT license. See
[COPYING](COPYING) or https://opensource.org/licenses/MIT. It is based on
Bitcoin Core; the optimized mining core uses openwall's yespower code
(see `src/crypto/bsty/`).
