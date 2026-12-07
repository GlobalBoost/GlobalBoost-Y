# GlobalBoost-Y Quantum-Resistance Toolkit

Tools and research notes for reducing the exposure of BSTY to quantum attacks **today**, using
only consensus rules that are already live on the GlobalBoost network. Nothing in this directory
changes consensus, and every transaction these tools produce is valid on existing nodes.

> **Status:** research and educational software. Not audited. Read
> [Security considerations](#security-considerations-and-disclaimers) before using real funds.

| File | What it is |
|---|---|
| [`utxo_quantum_audit.py`](utxo_quantum_audit.py) | Read-only auditor. Connects to your node and reports how much of your BSTY sits behind public keys that are already visible on-chain. |
| [`simple_hashlock.py`](simple_hashlock.py) | CLI that locks BSTY in a hash-gated P2PKH output (N hash preimages plus an ECDSA signature) and builds the spending `scriptSig`. Standard, relayable transactions. |
| [`pqb_adapter_notes.md`](pqb_adapter_notes.md) | Technical note: how Fireblocks PQB and StarkWare QSB achieve Shor resistance under current Script rules, and what it takes to run them on BSTY. |
| [`examples/`](examples/) | A full lock-and-spend walkthrough and real sample output from both tools. |
| [`tests/`](tests/) | Unit and integration tests, plus a mock node so the auditor can be tried without `globalboostd`. |
| [`requirements.txt`](requirements.txt) | Optional packages. The tools run on the Python 3.9+ standard library alone. |

## Contents

1. [The quantum threat to a Bitcoin-like chain](#the-quantum-threat-to-a-bitcoin-like-chain)
2. [What this toolkit does, and what it does not do](#what-this-toolkit-does-and-what-it-does-not-do)
3. [Installation](#installation)
4. [Quickstart: audit your wallet](#quickstart-audit-your-wallet)
5. [Quickstart: the simple hashlock](#quickstart-the-simple-hashlock)
6. [How the hashlock works](#how-the-hashlock-works)
7. [Security considerations and disclaimers](#security-considerations-and-disclaimers)
8. [Where GlobalBoost stands, and what comes next](#where-globalboost-stands-and-what-comes-next)
9. [Testing](#testing)
10. [Chain parameters used by the tools](#chain-parameters-used-by-the-tools)
11. [References](#references)

## The quantum threat to a Bitcoin-like chain

GlobalBoost-Y is built on the Bitcoin Core code base (version 25.0) and uses the same
cryptography for ownership: ECDSA and Schnorr signatures over the secp256k1 curve, and SHA-256
and RIPEMD-160 for hashing. A large quantum computer treats those two families very differently.

| Primitive | Used for | Best known quantum attack | Effect |
|---|---|---|---|
| ECDSA / Schnorr on secp256k1 | Authorizing every spend | Shor's algorithm | **Broken.** A visible public key yields its private key. |
| SHA-256, RIPEMD-160, HASH160 | Addresses, script hashes, proof of work inputs | Grover's algorithm | **Weakened, not broken.** The exponent is halved: a 160-bit preimage search drops from about 2^160 to about 2^80 sequential quantum steps. |

So the question for any coin is simple: **can the attacker see the public key?** There are two
moments when they can.

**At rest (long-range attack).** Some outputs publish their key the moment they are created.
Others hide it behind a hash until they are spent. The attacker has unlimited time against any
key that is already on the chain.

| Output type | Key visible at rest? | Notes |
|---|---|---|
| P2PK (pay to public key) | **Yes** | The script is the key. Typical of block rewards mined with the built-in miner of older Bitcoin-derived clients. |
| Bare multisig | **Yes** | All keys are in the output script. |
| P2TR (Taproot, `gb1p...`) | **Yes** | The 32-byte output is itself a public key. |
| P2PKH (`X...`/`Y...`), P2WPKH (`gb1q...`) | No, until first spend | Only `HASH160(pubkey)` is on-chain. |
| P2SH (`x...`/`y...`), P2WSH | No, until first spend | Only the script hash is on-chain. |
| Any hashed type, **after the address has been spent from** | **Yes** | Address reuse. The spend published the key; every coin still on that address is exposed. |

**In flight (on-spend attack).** Every output type in use today reveals a secp256k1 public key
in the transaction that spends it. Between broadcast and confirmation, an attacker who can
derive the private key fast enough can sign a competing transaction. BSTY targets 10-minute
blocks, the same window as Bitcoin.

How close is this? Nobody can give a date, and no machine able to do it exists today. The
engineering estimates keep falling, though. In March 2026 a Google Quantum AI team and
co-authors published circuits for the 256-bit elliptic-curve discrete logarithm on secp256k1
that need fewer than 1,200 logical qubits and 90 million Toffoli gates, which they translate to
fewer than 500,000 physical qubits and a runtime of minutes on a superconducting architecture
[[1]](#references). NIST finalized its first post-quantum signature standards in August 2024.
Bitcoin's own post-quantum output proposals (BIP 360, BIP 361) are still drafts
[[7]](#references). A chain that wants to be ready has to start before the machine exists,
because protecting coins means **moving** them, and moving them requires a classical signature
that is still trustworthy.

How much is exposed? On Bitcoin, a 2025 Chaincode Labs report (as cited in the PQB whitepaper)
puts about 6.26 million BTC, roughly 30% of the supply, behind keys that are already visible
[[5]](#references). The equivalent figure for BSTY has not been measured yet. The auditor in
this directory answers the question for one wallet; a chain-wide census is on the roadmap.

## What this toolkit does, and what it does not do

**It does:**

- **Measure exposure.** `utxo_quantum_audit.py` classifies every UTXO in a wallet as HIGH,
  MEDIUM or LOW exposure and totals the BSTY in each class. It detects address reuse by
  scanning the wallet's own history for public keys and scripts that earlier spends revealed.
- **Add a hash-based second factor at rest.** `simple_hashlock.py` creates outputs that need
  N random 32-byte secrets in addition to a signature. If the public key ever leaks without a
  spend (a shared xpub, a reused key, a signed message), a plain P2PKH output falls to Shor,
  while the hashlock output still needs preimages that only Grover applies to.
- **Stay fully compatible.** The hashlock is an ordinary P2SH output with a push-only
  `scriptSig`. It relays and confirms like any other transaction: no soft fork, no special
  miner, no non-standard flag.
- **Map the road to real Shor resistance.** `pqb_adapter_notes.md` documents the two published
  constructions that are quantum-safe in flight under today's Script rules, checks each of
  their requirements against the BSTY source, and lists the concrete integration steps.

**It does not:**

- **Make a spend quantum-safe in flight.** The hashlock reveals its secrets and its public key
  together in the spending transaction, and the secrets are not bound to that transaction. An
  attacker who can run Shor inside the confirmation window can reuse them. Closing that gap
  takes a transaction-bound hash-based signature (PQB or QSB), not a simple hashlock.
- **Beat a fresh address whose key is truly secret.** If a P2PKH or P2WPKH address is used once
  and its public key has never left your wallet, the hashlock adds defense in depth, not a
  higher security level.
- **Add bits with more secrets.** Every secret is hidden behind the same 160-bit script hash.
  Using several secrets lets you split custody (each holder is required); it does not multiply
  cryptographic strength.
- **Protect coins in place.** No script can be attached to an output that already exists.
  Exposed coins must be moved.
- **Provide a NIST-level post-quantum signature scheme.** This is a hybrid improvement on
  what Script already offers.

### How the options compare

| | Fresh P2PKH / P2WPKH | Simple hashlock (this tool) | PQB / QSB (see adapter notes) |
|---|---|---|---|
| At rest, public key never disclosed | Protected by a hash | Protected by hashes | Protected by hashes |
| At rest, public key leaked off-chain | **Exposed to Shor** | Protected: secrets still required | Protected |
| In flight, attacker derives the key before confirmation | **Exposed** | **Exposed** (secrets are public and unbound) | Protected: secrets are bound to the transaction by hash puzzles |
| Classical attacker | ECDSA (about 2^128) | ECDSA plus hash preimages | PQB: ECDSA co-signature plus the hash-based signature. QSB: hash-based signature only |
| Relay | Standard | Standard | Non-standard: must reach a miner directly |
| Extra cost per spend | None | About 56 bytes per secret, plus about 28 bytes fixed | GPU search (about $3 for PQB, $60 to $150 for QSB) and several kilobytes on-chain |

## Installation

No installation is required beyond Python 3.9 or newer. On Windows the command may be `python`
or `py -3` instead of `python3`.

```console
$ cd contrib/quantum
$ python3 simple_hashlock.py selftest      # known-answer tests on this machine
$ python3 utxo_quantum_audit.py --help
```

Optional packages (recommended for signing real funds):

```console
$ python3 -m pip install -r requirements.txt
```

- `coincurve` (libsecp256k1 bindings): used automatically for constant-time signing. Without
  it, `simple_hashlock.py` signs with a built-in pure-Python secp256k1 implementation, which is
  correct and RFC 6979 deterministic but **not constant-time**.
- `python-bitcoinlib`: gives `selftest` and the test suite an independent Script interpreter to
  check against.

`utxo_quantum_audit.py` imports its hashing and encoding helpers from `simple_hashlock.py`, so
keep the two files in the same directory.

## Quickstart: audit your wallet

The auditor is read-only. It never signs, sends, imports keys or changes wallet state.

```console
$ python3 utxo_quantum_audit.py                    # local mainnet node, cookie authentication
$ python3 utxo_quantum_audit.py --testnet --rpcwallet savings --minconf 0
$ BSTY_RPC_PASSWORD=... python3 utxo_quantum_audit.py --rpcuser alice
$ python3 utxo_quantum_audit.py --scan <address> <address>     # addresses outside any wallet
$ python3 utxo_quantum_audit.py --json --output audit.json --fail-on-high
```

Credentials are resolved in this order: `--rpcuser`/`--rpcpassword` (or the environment
variables `BSTY_RPC_USER`/`BSTY_RPC_PASSWORD`), then `rpcuser`/`rpcpassword` in
`globalboost.conf`, then the `.cookie` file in the data directory. Default ports are 8225
(mainnet), 18225 (testnet), 38225 (signet) and 18443 (regtest).

Sample report (abridged from
[`examples/sample_outputs/audit_report.txt`](examples/sample_outputs/audit_report.txt), produced
against the bundled mock node):

```text
GlobalBoost-Y (BSTY) UTXO quantum-exposure audit
================================================
Node          : 127.0.0.1:18443   chain: regtest   height: 512,000
Source        : default wallet
UTXOs audited : 10 (minimum confirmations: 1)
History scan  : 14 wallet transactions inspected, 14 revealed public keys indexed

Summary
-------
  Exposure    UTXOs                   BSTY   Share   Meaning
  HIGH            5         6,635.50000000   47.8%   public key visible on-chain today
  MEDIUM          2           250.00000000    1.8%   hash-protected, but the address holds several UTXOs
  LOW             3         7,000.00000000   50.4%   hash-protected, single-use
  TOTAL          10        13,885.50000000

  Exposed at rest (HIGH)                :         6,635.50000000 BSTY   47.8%
  Hash-protected at rest (MEDIUM + LOW) :         7,250.00000000 BSTY   52.2%

HIGH exposure UTXOs: public key visible on-chain today (5)
----------------------------------------------------------
    1.       5,000.00000000 BSTY   P2PK             (no address form)
       outpoint: 767992575ce2ccec2ad379a9a884f0fcb914a583f6ed3dcaed5f11621e15c683:0   confirmations: 310,112
       label   : early mining reward
       reason  : P2PK: the public key is stored in the output script itself
    2.       1,250.50000000 BSTY   P2PKH            mqjKSoac5UhiVmEsvarjRVW5xHWotoGEXy
       outpoint: a45f37528bd61501a4efb253b006e46621c81d066e5485345fbd62d73c44e1f8:0   confirmations: 8,412
       label   : donations
       reason  : public key already revealed on-chain by an earlier spend (tx a8e2c57aa7a4...)
```

### Exposure classes

| Class | Meaning | What to do |
|---|---|---|
| **HIGH** | The public key is on-chain now: P2PK, bare multisig, Taproot, or a hashed address that was already spent from. | Move these first. Spending them reveals nothing new, and the destination can be hash-protected. |
| **MEDIUM** | The key is still hidden, but several UTXOs share the address. The first spend exposes the rest. | Sweep the whole address in one transaction. |
| **LOW** | Hashed output on a single-use address whose key or script has never appeared on-chain. | Nothing urgent. Remember it is exposed in flight when you eventually spend it. |
| **UNKNOWN** | A script the tool does not recognise. | Review by hand. |

Notes on scope:

- Reuse detection looks at transactions known to the audited wallet (`listsinceblock` plus
  `gettransaction`). A key published somewhere else (another wallet, another chain, a signed
  message, an xpub given to a service) is invisible from here.
- `--scan` uses `scantxoutset` and has no history to inspect, so hashed outputs are rated on
  script type and address sharing only. The report says so.
- `--fail-on-high` exits with status 3 when HIGH exposure exists, which makes the tool usable
  from cron or monitoring. Status 1 means an error; 0 means the report was produced.
- Taproot is rated HIGH on purpose. A P2TR output is a public key, so it is exposed at rest in
  the same way as P2PK, even when it has never been spent.

## Quickstart: the simple hashlock

The complete walkthrough, with real tool output, is in
[`examples/example_lock_and_spend.md`](examples/example_lock_and_spend.md). In short:

**1. Create the lock.** This generates 4 secrets (configurable with `-n`, up to 21) and a fresh
key, and writes them to a lock file. On Unix-like systems the file is created owner-only
(mode 0600). Windows does not apply those permission bits, so restrict access to it yourself.

```console
$ python3 simple_hashlock.py lock --output my_lock.json
```

```text
Redeem script
  hex  : a9143be452e0...88a914c112af34...88a9149f5d9dcc...88a91445cbea5d...8876a91422cacd3a...88ac
  asm  : OP_HASH160 3be452e0... OP_EQUALVERIFY OP_HASH160 c112af34... OP_EQUALVERIFY
         OP_HASH160 9f5d9dcc... OP_EQUALVERIFY OP_HASH160 45cbea5d... OP_EQUALVERIFY
         OP_DUP OP_HASH160 22cacd3a... OP_EQUALVERIFY OP_CHECKSIG
  size : 117 bytes (P2SH limit 520)

Funding details
  P2SH address       : 2NDP99hWRhZWscrK4Ps698q6AjU8MMGBk2F
  scriptPubKey (hex) : a914dce1ce1a41a9078851b0123cde89aca68d250be687

##############################################################################
#  SENSITIVE: SECRETS BELOW. KEEP OFFLINE. DO NOT SHARE, PASTE, OR SCREENSHOT.
##############################################################################
  secret  1          : f7f1d857dc703505fd5c896bac1fbbccfd64bfb2c476fe1c34e8e6f9b3342292
  ...
```

(Output shortened; the example is a regtest lock, so the address starts with `2`. Mainnet
hashlock addresses start with `x` or `y`.)

**2. Fund it once.**

```console
$ globalboost-cli sendtoaddress <p2sh-address> 25
```

**3. Build an unsigned, non-replaceable sweep with the node**, then let the tool add the
`scriptSig`:

```console
$ globalboost-cli createrawtransaction '[{"txid":"<txid>","vout":<n>}]' '{"<fresh-address>":24.9999}' 0 false
$ python3 simple_hashlock.py spend --lock-file my_lock.json --tx <unsigned-hex> --input-amount 25
```

The tool prints the `scriptSig` (hex and ASM), the signed transaction and its txid, and verifies
the result locally before printing anything.

**4. Dry-run, then broadcast.**

```console
$ globalboost-cli testmempoolaccept '["<signed-hex>"]'
$ globalboost-cli sendrawtransaction <signed-hex>
```

Other commands: `inspect` decodes and validates a lock file or redeem script, `selftest` runs
known-answer tests, and `spend --sighash-only` prints the digest so the ECDSA signature can be
produced on another device and supplied with `--signature`/`--pubkey`. Run any command with
`--help` for the full option list.

## How the hashlock works

The redeem script is N hashlock clauses followed by a standard P2PKH tail:

```text
OP_HASH160 <commitment_1> OP_EQUALVERIFY
...
OP_HASH160 <commitment_N> OP_EQUALVERIFY
OP_DUP OP_HASH160 <pubkey_hash> OP_EQUALVERIFY OP_CHECKSIG
```

Each commitment is `HASH160(secret) = RIPEMD160(SHA256(secret))` of a 32-byte value drawn from
the operating system's CSPRNG. The output is paid to the script hash:

```text
scriptPubKey:  OP_HASH160 <HASH160(redeemScript)> OP_EQUAL
scriptSig:     <signature> <pubkey> <secret_N> ... <secret_1> <redeemScript>
```

Secrets are pushed in reverse order so that `secret_1` is on top of the stack when the first
clause runs. After the last clause only `<signature> <pubkey>` remain, and the script finishes
exactly like P2PKH. The signature uses `SIGHASH_ALL`, low S and RFC 6979 nonces.

| Property | Value |
|---|---|
| Redeem script size | `23 * N + 25` bytes (117 bytes for N = 4) |
| Maximum N | 21 (the P2SH redeem script limit is 520 bytes) |
| `scriptSig` size | up to 359 bytes for N = 4, 1,312 for N = 21 (relay limit 1,650) |
| Sweep transaction, 1 input, 1 output, N = 4 | about 445 bytes |
| Relay policy | Standard: any redeem script with 15 or fewer signature operations is relayed inside P2SH |

What an observer learns, and when:

| Stage | On-chain or in the mempool | Protection |
|---|---|---|
| Funded, unspent | A 20-byte script hash | Preimage resistance of HASH160. The commitments, the key hash and the key are all hidden. |
| Spend broadcast, unconfirmed | Every secret, the public key, the signature | ECDSA only. This is the on-spend window. |
| Spend confirmed | Same, permanently | The coins have moved. The lock is finished and must never be funded again. |

The tool also prints the bare form (the redeem script used directly as a `scriptPubKey`). It is
valid under consensus but non-standard, so it needs a cooperating miner; `spend --bare` builds
the matching `scriptSig`. It exists for experiments with miner-direct submission, which is the
path the PQB-class constructions require.

## Security considerations and disclaimers

- **Research and educational software.** This code has not been audited. It handles private
  keys. Rehearse on regtest or testnet, start with small amounts, and review the code.
- **One-time use.** Fund a lock once and spend it once, sweeping the entire balance. After the
  spend, the secrets are public forever. The tool refuses to build a spend that sends change
  back to the same lock, and it leaves a `SPENT-DO-NOT-REUSE` marker next to the lock file.
- **Mempool visibility.** The spend is exposed between broadcast and confirmation. To narrow
  the window: build the transaction as non-replaceable (the tool warns when it signals BIP 125
  replace-by-fee), pay a fee that confirms in the next block, and for large amounts hand the
  signed transaction directly to a miner you trust instead of broadcasting it.
- **Hybrid, not post-quantum.** At rest the output rests on hash preimages and ECDSA. In flight
  it rests on ECDSA alone. It is not a NIST-level post-quantum signature scheme.
- **160-bit hashes.** HASH160 offers about 2^160 classical and about 2^80 Grover preimage work.
  Its collision resistance is lower (about 2^80 classical), which matters only if someone else
  helps choose the script. Do not use this template for multi-party contracts.
- **Losing data loses coins.** All N secrets and the private key are required. There is no
  recovery path. Back up the lock file offline, in more than one place.
- **Treat the public key as confidential.** In a quantum setting the public key is sensitive
  until the day you spend. Do not derive it from an xpub you have shared, and do not publish it.
- **Pure-Python signing is not constant-time.** Install `coincurve`, or sign on a machine you
  trust and control.
- **Moving coins exposes them briefly.** Migrating a HIGH-exposure UTXO reveals nothing new.
  Migrating a LOW-exposure UTXO starts its on-spend window. Neither is a reason to wait: the
  window is far safer while no cryptographically relevant quantum computer exists.
- **No warranty.** Distributed under the MIT license, as is. You are responsible for your keys
  and your coins.

## Where GlobalBoost stands, and what comes next

GlobalBoost-Y shares Bitcoin's Script engine, limits and consensus/policy split. That is an
asset: every no-fork technique proven on Bitcoin can be brought to BSTY, and this directory is
where that work lands. The position today:

- **Fully compatible.** Nothing here needs a fork, a flag day or a new node version.
- **Measurable.** Any holder can quantify their exposure in one command and act on it.
- **Actionable.** Holders can move exposed coins behind hashes, with an optional hash-based
  second factor, using standard transactions.
- **Researched.** The script-level requirements of the strongest published no-fork constructions
  have been checked against the BSTY source (see `pqb_adapter_notes.md`). They all hold. What is
  missing is operational: a miner-direct submission path.

We are working on the rest. The working plan, in order:

| Stage | Item | Status |
|---|---|---|
| 1 | Exposure auditor, hash-gated outputs, adapter analysis, tests | **In this directory** |
| 2 | PQB-format outputs on BSTY regtest and testnet: network profile, node backend, consensus-library verification | Next |
| 3 | Miner-direct submission path with BSTY mining pools for non-standard post-quantum spends | Next |
| 4 | Chain-wide exposure census (BSTY held in P2PK, reused and Taproot outputs) from a UTXO set snapshot | Planned |
| 5 | Wallet ergonomics: address-reuse avoidance by default, exposure indicators, a P2WSH hashlock with a 256-bit script hash | Planned |
| 6 | Consensus-level post-quantum signatures: track BIP 360 / BIP 361 and the NIST standards, and evaluate a soft-fork path for BSTY once upstream designs stabilise | Research |

Contributions and review are welcome, especially adversarial review of the scripts and the
signing code.

## Testing

```console
$ cd contrib/quantum
$ python3 simple_hashlock.py selftest
$ python3 -m unittest discover -s tests -v
```

The suite needs no node. It covers known-answer vectors (RIPEMD-160, secp256k1, RFC 6979,
Base58Check, Bech32), lock and spend round trips for 1 to 21 secrets, tamper rejection, the
external-signer flow, every auditor classification, configuration-file parsing, and the full
auditor CLI against a mock JSON-RPC node. When `python-bitcoinlib` is installed, every spend is
also verified by its independent Script interpreter.

To try the auditor without `globalboostd`:

```console
$ python3 tests/mock_node.py --port 18443 &
$ python3 utxo_quantum_audit.py --regtest --rpcuser audit --rpcpassword audit
```

What has and has not been verified is stated plainly in
[`examples/sample_outputs/README.md`](examples/sample_outputs/README.md).

## Chain parameters used by the tools

Taken from `src/kernel/chainparams.cpp` and `src/chainparamsbase.cpp`.

| | Mainnet | Testnet | Signet | Regtest |
|---|---|---|---|---|
| P2PKH version byte | 77 (`X`/`Y`) | 65 (`T`) | 111 | 111 |
| P2SH version byte | 139 (`x`/`y`) | 196 (`2`) | 196 | 196 |
| WIF version byte | 128 | 193 | 239 | 239 |
| Bech32 prefix | `gb` | `tb` | `tb` | `gbrt` |
| Default RPC port | 8225 | 18225 | 38225 | 18443 |
| Data sub-directory | (none) | `testnet3` | `signet` | `regtest` |

Default data directory: `~/.globalboost` (Linux), `~/Library/Application Support/GlobalBoost`
(macOS), `%APPDATA%\GlobalBoost` (Windows). Configuration file: `globalboost.conf`.

## References

1. R. Babbush et al., "Securing Elliptic Curve Cryptocurrencies against Quantum
   Vulnerabilities: Resource Estimates and Mitigations", 2026.
   <https://eprint.iacr.org/2026/625>
2. O. Yomtov (Fireblocks), "PQB: Post-Quantum Bitcoin Outputs under Today's Consensus Rules",
   2026. <https://github.com/fireblocks-labs/pqb>
3. A. M. Levy (StarkWare), "Quantum-Safe Bitcoin Transactions Without Softforks", 2026.
   <https://github.com/avihu28/Quantum-Safe-Bitcoin-Transactions>
4. R. Linus, "Binohash: Transaction Introspection Without Softforks", 2026.
   <https://robinlinus.com/binohash.pdf>
5. A. Milton and C. Shikhelman (Chaincode Labs), "Bitcoin and Quantum Computing: Current Status
   and Future Directions", 2025. <https://chaincode.com/bitcoin-post-quantum.pdf>
6. NIST, FIPS 204 (ML-DSA) and FIPS 205 (SLH-DSA), 2024.
   <https://csrc.nist.gov/projects/post-quantum-cryptography>
7. BIP 360, "Pay to Merkle Root (P2MR)", draft.
   <https://github.com/bitcoin/bips/blob/master/bip-0360.mediawiki>

## License

MIT. See [COPYING](../../COPYING) in the repository root.
