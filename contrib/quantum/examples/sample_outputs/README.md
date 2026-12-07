# Sample outputs

Real output from the tools in this directory, captured so the documentation can be checked
against something concrete.

> **Everything here is public example data.** The secrets and the private key in
> `demo_lock.json` are published on purpose. Never send coins to any address that appears in
> these files.

| File | Produced by |
|---|---|
| `selftest_output.txt` | `python3 simple_hashlock.py selftest` |
| `lock_output.txt` | `python3 simple_hashlock.py lock --network regtest --output demo_lock.json` |
| `demo_lock.json` | The lock file written by the command above (an `EXAMPLE_ONLY` note was added by hand) |
| `inspect_output.txt` | `python3 simple_hashlock.py inspect --lock-file demo_lock.json` |
| `unsigned_tx.hex` | The unsigned sweep: what `createrawtransaction ... 0 false` returns for the example outpoint and destination |
| `spend_output.txt` | `python3 simple_hashlock.py spend --lock-file demo_lock.json --tx-file unsigned_tx.hex --input-amount 10 --output signed_tx.hex` |
| `signed_tx.hex` | The signed transaction written by the command above |
| `demo_lock.json.SPENT-DO-NOT-REUSE` | Marker left by `spend` next to the lock file |
| `audit_report.txt` | `python3 utxo_quantum_audit.py --regtest --rpcuser audit --rpcpassword audit` against `tests/mock_node.py` |
| `audit_report.json` | The same audit with `--json` |

## How these were produced, and what that does and does not show

- **Hashlock files.** The tool output is unedited. The funding transaction
  (`f0a5b0a4...e13c`, output 0, 10 BSTY) is a synthetic stand-in constructed offline, because
  the samples were prepared without a running BSTY node. The signed transaction was verified
  two ways: by the tool's built-in interpreter, and by the independent Script interpreter in
  `python-bitcoinlib` with the P2SH, DERSIG, STRICTENC, LOW_S, SIGPUSHONLY, CLEANSTACK and
  NULLDUMMY flags. It has **not** been submitted to a `globalboostd` mempool.
- **Audit reports.** Produced against the mock JSON-RPC node in `tests/mock_node.py`, which
  serves a synthetic wallet holding one output of every kind the auditor distinguishes. The
  amounts, labels and block height are invented. The report format and the classification
  logic are exactly what a real node would get.

To reproduce the audit report:

```console
$ python3 tests/mock_node.py --port 18443 &
$ python3 utxo_quantum_audit.py --regtest --rpcuser audit --rpcpassword audit
```

To confirm the sample spend yourself (requires `python-bitcoinlib`):

```console
$ python3 - <<'EOF'
from bitcoin.core import CTransaction
from bitcoin.core.script import CScript
from bitcoin.core.scripteval import VerifyScript, SCRIPT_VERIFY_P2SH
tx = CTransaction.deserialize(bytes.fromhex(open("examples/sample_outputs/signed_tx.hex").read().strip()))
script_pubkey = CScript(bytes.fromhex("a914dce1ce1a41a9078851b0123cde89aca68d250be687"))
VerifyScript(tx.vin[0].scriptSig, script_pubkey, tx, 0, flags={SCRIPT_VERIFY_P2SH})
print("valid")
EOF
```
