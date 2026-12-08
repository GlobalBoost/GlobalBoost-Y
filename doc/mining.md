Mining GlobalBoost (BSTY) from the wallet
==========================================

GlobalBoost Core 25.1.0 can mine BSTY with your computer's CPU, either
**solo** (the wallet finds whole blocks and keeps the full reward) or with a
**pool** (many miners share the work and the rewards).

Both use the optimized yescrypt core from
[bsty-miner](https://github.com/GlobalBoost/bsty-miner): openwall's yespower
code in yescrypt 0.5 mode with SSE2, AVX, XOP, AVX-512VL (x86-64) or NEON
(ARM64) code paths chosen at run time, hardware SHA-256 when the CPU has it,
and the 2 MB scratchpad on a huge page when the OS allows it. It computes
exactly the GlobalBoost-Y proof of work; the wallet still validates blocks
with the original consensus code, and every block the built-in miner finds is
re-checked with that code before it is submitted.

The Mining tab
--------------

| Setting | What it does |
|---|---|
| Solo / Pool | Solo mines blocks paying this wallet. Pool runs the bundled `bsty-miner` against a stratum pool. |
| CPU threads | How many threads to mine with. All logical CPUs is fastest; fewer keeps the computer cooler and more responsive. Mining threads run at low priority either way. |
| Payout address | Where solo block rewards go (and the default pool user name). **New address** creates one in this wallet, labelled "Mining". |
| Pool address, worker, password | From your pool's instructions, e.g. `stratum+tcp://host:port`, your BSTY address (often with `.workername`), and `x` or pool options. |
| Only mine when idle | Windows: mining pauses while you use the keyboard or mouse and resumes after the chosen number of idle minutes. |
| Start mining when the wallet opens | Remembers your choice and starts again next time. |

The status box shows your hashrate, the code path in use, network
difficulty and hashrate, and for solo mining the average time to find a
block at your current speed. Solo mining is random: with a small share of
the network you may wait a long time, then find several blocks close
together. Pool mining pays smaller amounts more regularly.

Block rewards show up as *immature* balance and become spendable after 100
confirmations.

Solo mining waits until the wallet has network connections and has caught
up with them. If the chain has had no block for a day or more, the wallet
still starts mining once it has every block its peers know about, so
miners can restart a stalled chain.

RPC and command line
--------------------

| Command | Description |
|---|---|
| `setgenerate true [threads] [address]` | Start (or restart) solo mining. `threads` -1 = one per logical CPU (default). Without an address it reuses the previous one, else `-miningaddress`. |
| `setgenerate false` | Stop. `setgenerate true 0` also stops. |
| `getgenerate` | `true` while mining. |
| `getmininginfo` | Network info plus an `internalminer` object: `generate`, `genproclimit`, `hashespersec`, `state`, `address`, `blocksfound`, `blocksstale`, `lastblockhash`/`height`/`time`, `totalhashes`, `codepath`, `sha256`, `uptime`. |

Daemon options: `-gen` (start mining at startup), `-genproclimit=<n>`,
`-miningaddress=<addr>`. Example `globalboost.conf`:

```
gen=1
genproclimit=4
miningaddress=gb1q...
```

`blocksstale` counts blocks the miner found that did not end up in the
active chain because another block at the same height arrived first. It
should stay near zero on mainnet.

Pool mining without the GUI
---------------------------

`bsty-miner` is installed next to the wallet and works on its own:

```sh
bsty-miner -a yescrypt -o stratum+tcp://POOL_HOST:PORT -u YOUR_BSTY_ADDRESS.rig1 -p x
bsty-miner --benchmark          # measure your hashrate
bsty-miner --bench-sweep        # find the best thread count
bsty-miner --selftest           # check all code paths against wallet test vectors
```

See the bsty-miner README for thread pinning, huge pages and tuning.

Getting more speed
------------------

- Run `bsty-miner --benchmark` and `--bench-sweep`; on CPUs whose speed drops
  after a minute (laptops, small coolers) fewer threads can give the same
  hashrate with less heat.
- Windows large pages: grant your account **Lock pages in memory**
  (`secpol.msc` > Local Policies > User Rights Assignment), sign out and in.
- Linux huge pages: `sudo sysctl -w vm.nr_hugepages=<threads + 2>`.
