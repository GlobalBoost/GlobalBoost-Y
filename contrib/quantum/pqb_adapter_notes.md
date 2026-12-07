# Adapting Fireblocks PQB and StarkWare QSB to GlobalBoost-Y (BSTY)

**Technical note. Status: analysis, not an implementation.**

| | |
|---|---|
| Scope | What PQB and QSB are, why they resist Shor's algorithm under current Script rules, and what it takes to run them on BSTY |
| Upstream versions read | PQB commit `e99da3d` (1 December 2026) and whitepaper of the same date; QSB commit `b22f81c` (7 October 2026) |
| BSTY source read | GlobalBoost-Y commit `1c6376c` (GlobalBoost Core 25.0 code base) |
| Verified here | Script limits, consensus flags and policy flags, by reading the BSTY source |
| Not done here | No PQB or QSB transaction has been built, mined or spent on any BSTY network as part of this note |

## 1. Summary

Two published constructions let a user lock coins so that spending them stays hard for an
attacker with a large quantum computer, **using only the consensus rules Bitcoin already
enforces**: StarkWare's Quantum Safe Bitcoin (QSB, April 2026) and Fireblocks' Post-Quantum
Bitcoin (PQB, December 2026). Both have been spent on Bitcoin mainnet.

GlobalBoost-Y runs the same legacy Script interpreter as Bitcoin, with the same size limits and
the same split between consensus rules and relay policy. Every script-level requirement of both
constructions holds on BSTY (section 5). A PQB or QSB locking script is therefore valid under
BSTY consensus as written, byte for byte.

What does not carry over automatically is operational:

1. **Network parameters.** Address prefixes, ports and network labels differ.
2. **Chain access.** The reference tools talk to Bitcoin back ends; BSTY needs its node RPC.
3. **A way into a block.** Both transactions of a vault break relay policy, so they must be
   handed to a miner. Bitcoin has MARA Slipstream for that. BSTY has no equivalent yet.

No consensus change, soft fork or new opcode is needed for any of it.

## 2. Background: where these constructions come from

| Date | Work | Contribution |
|---|---|---|
| 1979, 2002 | Lamport; Reyzin and Reyzin (HORS) | One-time signatures built from hash functions alone |
| April 2024 | Heilman, Lamport signatures in Script | Use the size of an ECDSA signature as a value that depends on the transaction. The size puzzle falls to a discrete-log solver. |
| February 2026 | Linus, Binohash | Selection of dummy signatures through `FindAndDelete` as a transaction-dependent nonce, with a HORS-style signature on the selection. Built for transaction introspection, not for quantum resistance. |
| March 2026 | Linus, sha2-ecdsa | A hash output that is itself a valid DER-encoded ECDSA signature, demonstrated on mainnet |
| April 2026 | Levy (StarkWare), QSB | Replaces Binohash's size puzzle with a hash-to-signature puzzle, removing the dependence on elliptic-curve hardness |
| August 2026 | QSB on Bitcoin mainnet | First spend of this kind mined (block 964,199) |
| December 2026 | Yomtov (Fireblocks), PQB | Same skeleton, roughly half the script and about one twentieth of the search cost, plus an ECDSA co-signature (hybrid) |

## 3. How the family works

All of the constructions below live in **legacy (pre-SegWit) bare scripts**, because they depend
on behaviour that exists only there.

### 3.1 The transaction derives its own key

`OP_CHECKSIG` normally takes a key from the script and a signature from the spender. These
schemes invert that: a fixed signature `(r, s)` is hard-coded in the locking script and the
spender must supply the **public key**. ECDSA key recovery gives the only keys that verify:

```text
P = r^-1 * (s*R - z*G)      with R the curve point whose x coordinate is r
```

`r` and `s` are constants and `z` is the signature hash of the spending transaction, so `P` is
a function of the transaction. The spender does not choose it. Change one output and `P`
changes.

### 3.2 The hash-to-signature puzzle

The script then hashes that recovered key and feeds the hash to another signature check **as if
it were a signature**. BIP 66 (strict DER) is a consensus rule, so the check hard-fails unless
the hash happens to be shaped like a DER signature. For a random hash that happens about once in
2^46 tries.

This is a proof of work that depends only on the preimage resistance of the hash function. No
elliptic-curve assumption is involved, so Shor's algorithm does not help. Only Grover's
quadratic speedup applies. QSB hashes with `OP_RIPEMD160`; PQB hashes with `OP_SHA256` and
checks only the DER shape (`<key> OP_SHA256 OP_0 OP_CHECKSIG OP_DROP`).

### 3.3 Secrets bound to the transaction through FindAndDelete

A hashlock by itself is not enough: whoever sees the spend can copy the secret into a
transaction of their own. (This is exactly the limitation of `simple_hashlock.py`.) The secret
has to be tied to the transaction.

Script cannot slice bits out of a hash, so it cannot compute "which secrets does this
transaction select". The constructions turn the logic around:

- The locking script holds a table of `n` hash commitments, each paired with a dummy signature.
- The spender picks `t` entries and reveals their preimages (a HORS-style one-time signature).
- In legacy scripts, the signature hash is computed over a copy of the script from which the
  signature being checked has been removed. This is `FindAndDelete`. Checking the `t` chosen
  dummy signatures therefore deletes them from the hashed script, so **each choice of entries
  yields a different signature hash**, a different recovered key, and a different puzzle.

The honest spender searches over choices until the puzzle passes. A forger who copied the
revealed preimages holds no others, so he cannot change the choice. He can only change the
transaction, and every change redraws the puzzles.

### 3.4 Three puzzles that must pass together

A spend has three stages: a **pinning** stage that searches over `nLockTime` and `nSequence`
until a first puzzle passes, then **two rounds** of the selection search above. The owner solves
them one after another, each about 2^46 work. A forger who wants a different transaction must
find one for which all three pass at once with the secrets already revealed. That gap is the
security level.

### 3.5 Hybrid ECDSA co-signature (PQB)

PQB opens its script with an ordinary P2PKH check (`OP_DUP OP_HASH160 <hash> OP_EQUALVERIFY
OP_CHECKSIGVERIFY`). A spend then needs a normal ECDSA signature **and** the hash-based witness.
Against a quantum attacker the co-signature adds nothing once its key is revealed. Against a
classical attacker it means that a mistake in the hash-based half (a second witness, a leaked
preimage, a flaw in the construction) does not hand over the coins. That is the usual
post-quantum migration posture: no weaker than either part.

## 4. Why this gives real Shor resistance

Standard outputs rest on the hardness of the elliptic-curve discrete logarithm, which Shor's
algorithm removes entirely. In this family ECDSA is used only as a **verification vehicle**:
`OP_CHECKSIG` is the one opcode that makes Script look at the transaction, and the schemes
exploit that without relying on any key being hard to recover. The quantum attacker of the
security model is given a free discrete-log oracle and still has to do hash work.

Reported security levels (figures from the upstream papers, not re-derived here):

| | QSB (Config A) | PQB |
|---|---|---|
| Forgery cost after one observed spend | about 2^118 hash-type operations | about 2^128 |
| Under Grover | about 59 bits | 64.05 bits |
| NIST Category 1 (taken as Grover of at least 64) | No | Yes, by a narrow margin |
| After a second witness from the same lock | not stated in the sources read | Grover 44.94 (far below the target) |
| Classical attacker | the hash-based scheme alone | ECDSA co-signature, about 2^128, regardless of leaks |

Side-by-side engineering figures, as published by PQB (its authors did not re-measure QSB's
search):

| | QSB (Config A) | PQB |
|---|---|---|
| Locking script | 9,923 bytes, 201 of 201 opcodes | 4,696 bytes, 199 of 201 opcodes |
| Commitment tables | 2 tables of 150, plus bonus keys | 1 table of 109, shared by both rounds |
| Spending transaction | about 1.4 kB | about 1.5 kB |
| Off-chain search | $75 to $150 as published; about $60 today | about $3 (roughly 8 RTX 4090-hours, 10 to 30 minutes on rented GPUs) |
| Passes NULLFAIL | Yes | No (DER-only puzzle) |
| Relayable through the public mempool | No | No |

PQB's documentation also reports a script-level weakness in how a QSB round terminates (a
non-VERIFY multisig check whose result is not consumed). We have not verified that claim
independently. For new work on BSTY, PQB is the better starting point on cost, size and
security margin; QSB remains the reference for the underlying idea.

## 5. Compatibility check against the BSTY source

Each requirement was checked in the GlobalBoost-Y tree. File names are given instead of line
numbers, which drift.

| Requirement | Why the constructions need it | BSTY | Where |
|---|---|---|---|
| Legacy script interpreter with `FindAndDelete` in `OP_CHECKSIG` and `OP_CHECKMULTISIG` | Selection mechanism (3.3) | Present | `src/script/interpreter.cpp` |
| Script size limit of 10,000 bytes | 4,696-byte (PQB) and 9,923-byte (QSB) bare scripts | `MAX_SCRIPT_SIZE = 10000` | `src/script/script.h` |
| 201 non-push opcodes per script | Both scripts are opcode-bound | `MAX_OPS_PER_SCRIPT = 201` | `src/script/script.h` |
| 520-byte stack elements, 1,000-item stack | Table and witness layout | `MAX_SCRIPT_ELEMENT_SIZE = 520`, `MAX_STACK_SIZE = 1000` | `src/script/script.h` |
| Strict DER signatures (BIP 66) as a **consensus** rule | The hash-to-signature puzzle (3.2) | Active on mainnet from height 240,000 | `src/kernel/chainparams.cpp`, `GetBlockScriptFlags` in `src/validation.cpp` |
| `NULLFAIL`, `STRICTENC`, `CLEANSTACK`, `CONST_SCRIPTCODE` are relay policy only | PQB's DER-only puzzle discards a failed check; both leave items on the stack and use undefined hashtype bytes; `CONST_SCRIPTCODE` forbids `FindAndDelete` matches | Policy only. Block validation applies P2SH, WITNESS, TAPROOT, DERSIG, CLTV, CSV and NULLDUMMY | `src/policy/policy.h`, `src/validation.cpp` |
| Unmodified legacy signature hash and transaction serialization | The GPU search hashes the legacy sighash preimage | Unmodified. No fork id, no extra transaction fields | `src/script/interpreter.cpp`, `src/primitives/transaction.h` |
| `nLockTime` and `nSequence` freely choosable | Pinning nonce (3.4) | Same semantics; BIP 65, 68, 112 and 113 active from heights 239,904 to 240,000 | `src/kernel/chainparams.cpp` |
| Bare scripts are consensus-valid | The locking output is a multi-kilobyte bare script | Valid under consensus; non-standard for relay on mainnet | `src/policy/policy.cpp` |
| Block capacity for a 5 kB locking transaction | Both vault transactions must fit in a block | 4,000,000 weight units | `src/consensus/consensus.h` |

**Result: no script-level blocker.** The locking scripts, witnesses and security arguments
transfer to BSTY unchanged.

Differences that matter for integration:

| Topic | Bitcoin | BSTY |
|---|---|---|
| Base58 prefixes | P2PKH 0, P2SH 5 | P2PKH 77, P2SH 139 |
| Bech32 prefix | `bc` | `gb` (regtest `gbrt`) |
| Node binaries, RPC port, data directory | `bitcoind`, 8332, `~/.bitcoin` | `globalboostd`, 8225, `~/.globalboost` |
| Proof of work | SHA-256d | Yescrypt (irrelevant to Script; relevant to pool tooling) |
| Miner-direct service | MARA Slipstream | None yet |
| Public test network for non-standard spends | testnet4 through Slipstream | None yet; regtest works today |
| Block interval | 10 minutes | 10 minutes |

Two policy details in the BSTY tree are worth knowing before testing:

- Testnet has `fRequireStandard = false`, so a node there will relay the **locking**
  transaction (a non-standard output).
- The **spending** transaction is rejected by every mempool on every BSTY chain, including
  testnet and regtest, even with `-acceptnonstdtxn`. Mempool acceptance verifies scripts with
  the full standard flag set, which no option relaxes. It must be placed in a block directly.

## 6. Concrete adaptation steps

The work is small where it touches cryptography and larger where it touches operations.

**Step 0. Reproduce upstream first.** Run PQB end to end on Bitcoin regtest, exactly as
published, before changing anything. This gives a known-good baseline and familiarity with the
tooling.

**Step 1. Add a BSTY network profile.** PQB keeps its network table in
`pqb/src/pqb/address.py` (`NETWORKS`, `HRP`, `B58_P2PKH`). Add entries for BSTY mainnet and
regtest using the parameters in the table above. The locking script itself has no address, so
this only affects deposit addresses, destinations and display. PQB binds a vault's seed to its
network label, so BSTY vaults are distinct from Bitcoin vaults derived from the same seed. Keep
that property.

**Step 2. Point the chain back end at `globalboostd`.** PQB can use a node as its chain back
end. GlobalBoost Core 25.0 follows the RPC interface of Bitcoin Core 25.0, so this should be
configuration: host, port 8225, and credentials. The locking transaction has to be assembled by
the tool (PQB builds it itself, or through a PSBT), because `createrawtransaction` cannot pay to
a bare script.

**Step 3. Keep the script generator untouched, and verify with BSTY's own consensus code.**
Script bytes are chain-independent. Do not edit the generator. Build `libglobalboostconsensus`
(`./configure --with-libs`) and use `globalboostconsensus_verify_script` as the oracle that
accepts or rejects a witness before anything is published, with the block-validation flag set.
PQB does the same with Bitcoin Core's `VerifyScript`. Add negative controls (flip a byte,
retarget an output, wrong hashtype on the co-signature) and require that the BSTY library
rejects each one.

**Step 4. Reuse the GPU grinder as is.** The search computes legacy signature hashes
(double SHA-256), secp256k1 key recovery, and SHA-256 or RIPEMD-160. None of these differ on
BSTY. The cost is paid in GPU time and does not depend on the BSTY price, which leads to the
economics in section 7.

**Step 5. Build a miner-direct path.** This is the real work. Options, from simplest:

1. *Regtest:* `generateblock <address> '["<raw locking tx>"]'`, then the same for the spend.
   The RPC accepts raw transactions and bypasses the mempool.
2. *A cooperating pool or solo miner:* extend the block-template step so that a vetted raw
   transaction is added to the template returned by `getblocktemplate` before hashing, then
   `submitblock` as usual. The transaction's fee is collected in the coinbase like any other.
3. *A small submission service* run by one or more BSTY pools, modelled on Slipstream: an
   authenticated endpoint that (a) verifies the transaction under consensus flags with
   `libglobalboostconsensus`, (b) matches it against an allow-list of known script skeletons,
   (c) enforces a fee floor, and (d) queues it for the pool's next template. PQB ships a
   standard-library allow-list matcher for exactly this purpose
   (`integrations/mara/pqb_match.py`), which identifies PQB locking scripts and spends from raw
   bytes without executing them and lists the four policy flags to relax.

Both the locking and the spending transaction go through this path.

**Step 6. Carry over the operating rules.** They are part of the security argument, not advice:

- One witness per lock, ever. Never replace-by-fee, never re-sign. A second witness is fatal
  against a quantum attacker.
- The fee is fixed before the search, because it is part of what the puzzles commit to.
- Never chain a transaction off the spend before it confirms. Its txid is malleable.
- After a reorganization, resubmit the identical bytes. BSTY has less hash rate than Bitcoin,
  so wait for more confirmations before treating a vault as closed, and keep vault state until
  then.
- A lock protects new outputs only. Coins must be moved into it with an ordinary signature
  while ECDSA is still sound.

**Step 7. Test plan.** (1) Regtest end to end with `generateblock`. (2) Testnet with a
cooperating miner. (3) A small mainnet lock and spend with a partner pool, with both txids
published. (4) Only then, documentation for holders.

## 7. Current limitations

General, inherited from the constructions:

- **Script size.** 4,696 bytes (PQB) or 9,923 bytes (QSB) in a bare output, at 199 to 201 of the
  201-opcode limit. There is no room for extra conditions such as timelocks or multisig.
- **Non-standard relay.** The locking transaction is a non-standard output. The spending
  transaction fails four relay-policy flags (`STRICTENC`, `NULLFAIL`, `CLEANSTACK`,
  `CONST_SCRIPTCODE`). Neither propagates through ordinary nodes. PQB's authors report that the
  only policy-conforming design they found costs on the order of $269,000 per spend.
- **GPU grinding.** Every spend needs about 3 x 2^46 puzzle attempts: around $3 and 10 to 30
  minutes of rented GPUs for PQB, tens of dollars for QSB. The one-time secrets stay on the
  owner's machine, although PQB notes that its outsourced work packets must be kept away from a
  quantum adversary to retain the full margin. It is a real per-spend cost and delay.
- **Miner submission.** Inclusion depends on a miner willing to take the transaction directly.
- **Strictly one-time.** One spend per lock; a single payment into each lock; one input.
- **Fee fixed in advance, no RBF, no CPFP.**
- **Dependence on policy staying policy.** If `NULLFAIL` or `CONST_SCRIPTCODE` ever became
  consensus rules, existing locks could become unspendable. On BSTY that is a decision this
  project controls, and one it must now weigh in any future consensus cleanup.
- **Research code.** Upstream describes PQB as unaudited research code that is not intended to
  custody mainnet assets. QSB is labelled a work in progress. The same caution applies to any
  port.

Specific to BSTY:

- **No miner-direct service exists yet** (step 5).
- **Economics.** The search cost is fixed in dollars. It only makes sense for holdings worth
  far more than the grind, such as long-term cold storage and treasury outputs.
- **Hash rate.** On a smaller proof-of-work network, reorganization risk deserves at least as
  much attention as quantum risk. A lock-and-spend flow that cannot re-sign must be operated
  with deeper confirmation targets.
- **Tooling.** Explorers and wallets do not recognise these outputs. The PQB explorer indexes
  Bitcoin only.

## 8. Relation to `simple_hashlock.py`

PQB's whitepaper builds its construction in layers. Layer 0 is a plain hash lock, with the
observation that anyone who sees the spend can copy the secret. Layer 7 is the ECDSA
co-signature. `simple_hashlock.py` is those two layers and nothing in between:

| | `simple_hashlock.py` | PQB |
|---|---|---|
| Hash commitments | N, all revealed on spend | 109 table entries, of which 17 are opened |
| ECDSA co-signature | Yes (P2PKH tail) | Yes (P2PKH head) |
| Secrets bound to the transaction | **No** | Yes (FindAndDelete selection and three puzzles) |
| Protection at rest if the key leaks | Yes | Yes |
| Protection in flight against Shor | **No** | Yes |
| Relay | Standard P2SH | Non-standard, miner-direct |
| Cost | A few hundred bytes | GPU search plus about 6.3 kvB |

The simple hashlock is the part that works today with ordinary relay. PQB-class outputs are the
part that closes the in-flight gap, at the price of the miner-direct path.

## 9. Suggested next steps toward full integration

1. Reproduce PQB on Bitcoin regtest and record the procedure (step 0).
2. Prototype a BSTY network profile and node back end in a fork of the PQB tooling, and run
   lock and spend on BSTY regtest with `generateblock` (steps 1 to 4).
3. Wrap `libglobalboostconsensus` as the verification oracle and add negative controls.
4. Agree a submission interface with at least one BSTY pool, starting on testnet (step 5).
5. Port the allow-list matcher and publish the exact policy relaxations a pool must apply.
6. Run a public, small-value mainnet demonstration and publish the transactions.
7. Write holder-facing documentation and an operations checklist.
8. Record a policy decision: `NULLFAIL` and `CONST_SCRIPTCODE` stay relay policy on BSTY for as
   long as such locks may exist.
9. In parallel, follow the consensus track (BIP 360, BIP 361, NIST ML-DSA and SLH-DSA). The
   no-fork constructions are a bridge for high-value outputs, not the destination.

## 10. References

Official repositories and papers:

- **PQB.** Repository: <https://github.com/fireblocks-labs/pqb>.
  Whitepaper: <https://github.com/fireblocks-labs/pqb/blob/main/whitepaper/PQB.pdf>.
  Announcement: <https://www.fireblocks.com/blog/post-quantum-bitcoin-pqb-launch>.
  Explorer: <https://pqbexplorer.com>.
- **QSB.** Repository: <https://github.com/avihu28/Quantum-Safe-Bitcoin-Transactions>.
  Paper: <https://github.com/avihu28/Quantum-Safe-Bitcoin-Transactions/blob/main/paper/QSB.pdf>.
  Announcement: <https://starkware.co/blog/quantum-safe-bitcoin-transactions-without-softforks/>.
  First mainnet transaction:
  <https://starkware.co/blog/the-first-quantum-safe-bitcoin-transaction-has-been-mined/>.
  Web application and SDK: <https://github.com/starknet-innovation/qsb-app>.
- **Binohash.** R. Linus, "Binohash: Transaction Introspection Without Softforks", 2026.
  <https://robinlinus.com/binohash.pdf>
- **sha2-ecdsa.** R. Linus, 2026. <https://github.com/RobinLinus/sha2-ecdsa>
- **Lamport signatures in Script.** E. Heilman, Bitcoin Development Mailing List, 2024.
  <https://groups.google.com/g/bitcoindev/c/mR53go5gHIk>

Context:

- R. Babbush et al., "Securing Elliptic Curve Cryptocurrencies against Quantum
  Vulnerabilities: Resource Estimates and Mitigations", 2026. <https://eprint.iacr.org/2026/625>
- NIST, call for proposals with the security strength categories, 2016.
  <https://csrc.nist.gov/CSRC/media/Projects/Post-Quantum-Cryptography/documents/call-for-proposals-final-dec-2016.pdf>
- BIP 66, Strict DER signatures. <https://github.com/bitcoin/bips/blob/master/bip-0066.mediawiki>
- BIP 360, Pay to Merkle Root (draft). <https://github.com/bitcoin/bips/blob/master/bip-0360.mediawiki>
- BIP 361, Post Quantum Migration and Legacy Signature Sunset (draft).
  <https://github.com/bitcoin/bips/blob/master/bip-0361.mediawiki>
- MARA Slipstream allow-list matcher for PQB:
  <https://github.com/fireblocks-labs/pqb/tree/main/integrations/mara>
