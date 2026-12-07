#!/usr/bin/env python3
# Copyright (c) 2026 GlobalBoost Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""A tiny mock of the globalboostd JSON-RPC interface, for tests and demos.

It serves a fixed, synthetic wallet that contains one UTXO of every kind the
auditor distinguishes, so `utxo_quantum_audit.py` can be exercised without a
running node:

    python3 tests/mock_node.py --port 18443 &
    python3 utxo_quantum_audit.py --regtest --rpcuser audit --rpcpassword audit

Everything here is fake: the keys are derived from fixed strings, the
transactions were never mined, and the signatures are placeholders. Never
send coins to any address produced by this file.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import threading
from decimal import Decimal
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import simple_hashlock as sh  # noqa: E402

RPC_USER = "audit"
RPC_PASSWORD = "audit"
FAKE_SIGNATURE = bytes.fromhex("30440220" + "11" * 32 + "0220" + "22" * 32 + "01")


class MockRpcError(Exception):
    def __init__(self, code: int, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


def fixture_seckey(label: str) -> bytes:
    """Deterministic throwaway key. Public knowledge: never use for real funds."""
    return sh.sha256(b"bsty-quantum-fixture/" + label.encode())


def fixture_pubkey(label: str) -> bytes:
    return sh.pubkey_from_seckey(fixture_seckey(label))


def p2pkh_script(pubkey_hash: bytes) -> bytes:
    return bytes([sh.OP_DUP, sh.OP_HASH160]) + sh.push_data(pubkey_hash) + bytes([sh.OP_EQUALVERIFY, sh.OP_CHECKSIG])


def p2wpkh_script(pubkey_hash: bytes) -> bytes:
    return b"\x00\x14" + pubkey_hash


def fixture_hashlock(network: sh.Network) -> sh.Hashlock:
    secret_values = [sh.sha256(b"bsty-quantum-fixture/secret/%d" % i) for i in range(4)]
    pubkey = fixture_pubkey("hashlock")
    return sh.Hashlock(network, [sh.hash160(s) for s in secret_values], sh.hash160(pubkey),
                       secrets=secret_values, seckey=fixture_seckey("hashlock"), pubkey=pubkey)


class MockNode:
    """Synthetic chain state plus a one-wallet view of it."""

    def __init__(self, network_name: str = "regtest") -> None:
        self.network = sh.NETWORKS[network_name]
        self.height = 512_000
        self.unspent: List[Dict[str, Any]] = []
        self.transactions: Dict[str, str] = {}      # txid -> raw hex, wallet history
        self._build()

    # -- fixture construction ------------------------------------------------

    def _funding_tx(self, tag: str, outputs: List[Tuple[int, bytes]]) -> sh.Tx:
        """A transaction paying into the wallet. Its input belongs to an unrelated party."""
        outsider = fixture_pubkey("outsider/" + tag)
        script_sig = sh.push_data(FAKE_SIGNATURE) + sh.push_data(outsider)
        txin = sh.TxIn(sh.hash256(b"prev/" + tag.encode()), 0, script_sig, 0xFFFFFFFD)
        tx = sh.Tx(2, [txin], [sh.TxOut(value, script) for value, script in outputs], 0)
        self.transactions[tx.txid()] = tx.serialize().hex()
        return tx

    def _add_utxo(self, tx: sh.Tx, vout: int, confirmations: int, label: str = "",
                  address: Optional[str] = None, extra: Optional[Dict[str, Any]] = None) -> None:
        txout = tx.vout[vout]
        entry: Dict[str, Any] = {
            "txid": tx.txid(), "vout": vout,
            "scriptPubKey": txout.script_pubkey.hex(),
            "amount": float(Decimal(txout.value) / sh.COIN),
            "confirmations": confirmations, "spendable": True, "solvable": True, "safe": True,
        }
        if address is None:
            address = sh.script_to_address(txout.script_pubkey, self.network)
        if address and not address.startswith("("):
            entry["address"] = address
        if label:
            entry["label"] = label
        entry.update(extra or {})
        self.unspent.append(entry)

    def _build(self) -> None:
        coin = sh.COIN
        net = self.network

        # HIGH: pay-to-public-key, the form old block rewards were paid in.
        mined_key = fixture_pubkey("mined")
        tx = self._funding_tx("p2pk", [(5000 * coin, sh.push_data(mined_key) + bytes([sh.OP_CHECKSIG]))])
        self._add_utxo(tx, 0, 310_112, label="early mining reward", address="")

        # HIGH: a P2PKH address that was spent from before (address reuse).
        reused_key = fixture_pubkey("reused")
        reused_script = p2pkh_script(sh.hash160(reused_key))
        first = self._funding_tx("reused-first", [(40 * coin, reused_script)])
        spend = sh.Tx(2, [sh.TxIn(bytes.fromhex(first.txid())[::-1], 0,
                                  sh.push_data(FAKE_SIGNATURE) + sh.push_data(reused_key), 0xFFFFFFFD)],
                      [sh.TxOut(40 * coin - 1000, p2pkh_script(sh.hash160(fixture_pubkey("merchant"))))], 0)
        self.transactions[spend.txid()] = spend.serialize().hex()
        tx = self._funding_tx("reused-second", [(125_050_000_000, reused_script)])
        self._add_utxo(tx, 0, 8_412, label="donations")

        # HIGH: Taproot. The output is the (tweaked) public key.
        taproot_key = fixture_pubkey("taproot")[1:]
        tx = self._funding_tx("taproot", [(300 * coin, b"\x51\x20" + taproot_key)])
        self._add_utxo(tx, 0, 1_204)

        # HIGH: bare 1-of-2 multisig.
        multisig = (bytes([sh.OP_1]) + sh.push_data(fixture_pubkey("ms-a")) + sh.push_data(fixture_pubkey("ms-b"))
                    + bytes([sh.OP_1 + 1, sh.OP_CHECKMULTISIG]))
        tx = self._funding_tx("multisig", [(10 * coin, multisig)])
        self._add_utxo(tx, 0, 77_001, address="")

        # HIGH: P2SH-P2WPKH whose key was revealed by a native P2WPKH spend of the same key.
        shared_key = fixture_pubkey("shared")
        shared_program = p2wpkh_script(sh.hash160(shared_key))
        native = self._funding_tx("shared-native", [(5 * coin, shared_program)])
        native_spend = sh.Tx(2, [sh.TxIn(bytes.fromhex(native.txid())[::-1], 0, b"", 0xFFFFFFFD,
                                         witness=[FAKE_SIGNATURE, shared_key])],
                             [sh.TxOut(5 * coin - 500, p2pkh_script(sh.hash160(fixture_pubkey("merchant2"))))], 0)
        self.transactions[native_spend.txid()] = native_spend.serialize().hex()
        tx = self._funding_tx("shared-wrapped", [(75 * coin, sh.p2sh_script_pubkey(sh.hash160(shared_program)))])
        self._add_utxo(tx, 0, 950, extra={"redeemScript": shared_program.hex()})

        # MEDIUM: two UTXOs on one never-spent P2WPKH address.
        savings = p2wpkh_script(sh.hash160(fixture_pubkey("savings")))
        tx = self._funding_tx("savings-1", [(100 * coin, savings)])
        self._add_utxo(tx, 0, 4_001, label="savings")
        tx = self._funding_tx("savings-2", [(150 * coin, savings)])
        self._add_utxo(tx, 0, 3_870, label="savings")

        # LOW: fresh P2PKH, a simple_hashlock.py P2SH, and a P2WSH 2-of-3.
        tx = self._funding_tx("fresh", [(2000 * coin, p2pkh_script(sh.hash160(fixture_pubkey("fresh"))))])
        self._add_utxo(tx, 0, 12)
        lock = fixture_hashlock(net)
        tx = self._funding_tx("hashlock", [(4200 * coin, lock.script_pubkey)])
        self._add_utxo(tx, 0, 64, label="cold reserve (hashlock)")
        witness_script = (bytes([sh.OP_1 + 1]) + b"".join(sh.push_data(fixture_pubkey(f"wsh-{i}")) for i in range(3))
                          + bytes([sh.OP_1 + 2, sh.OP_CHECKMULTISIG]))
        tx = self._funding_tx("wsh", [(800 * coin, b"\x00\x20" + sh.sha256(witness_script))])
        self._add_utxo(tx, 0, 2_230, label="treasury 2-of-3", extra={"witnessScript": witness_script.hex()})

    # -- RPC methods -----------------------------------------------------------

    def handle(self, method: str, params: List[Any]) -> Any:
        if method == "getblockchaininfo":
            return {"chain": self.network.chain_name, "blocks": self.height, "headers": self.height,
                    "initialblockdownload": False}
        if method == "listwallets":
            return [""]
        if method == "listunspent":
            minconf = int(params[0]) if params else 1
            return [entry for entry in self.unspent if entry["confirmations"] >= minconf]
        if method == "listsinceblock":
            return {"transactions": [{"txid": txid, "category": "receive"} for txid in self.transactions],
                    "removed": [], "lastblock": "00" * 32}
        if method == "gettransaction":
            txid = params[0] if params else ""
            if txid not in self.transactions:
                raise MockRpcError(-5, "Invalid or non-wallet transaction id")
            return {"txid": txid, "confirmations": 1, "hex": self.transactions[txid]}
        if method == "scantxoutset":
            wanted = set()
            for descriptor in params[1] if len(params) > 1 else []:
                text = descriptor.split("#")[0]
                if text.startswith("addr(") and text.endswith(")"):
                    wanted.add(text[5:-1])
            unspents = [{"txid": e["txid"], "vout": e["vout"], "scriptPubKey": e["scriptPubKey"],
                         "desc": f"addr({e['address']})", "amount": e["amount"],
                         "height": self.height - e["confirmations"] + 1}
                        for e in self.unspent if e.get("address") in wanted]
            return {"success": True, "height": self.height, "unspents": unspents,
                    "total_amount": sum(u["amount"] for u in unspents)}
        raise MockRpcError(-32601, "Method not found")


class _Handler(BaseHTTPRequestHandler):
    node: MockNode

    def log_message(self, *_: Any) -> None:  # silence request logging
        return

    def _reply(self, status: int, payload: Any) -> None:
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _one(self, request: Dict[str, Any]) -> Dict[str, Any]:
        try:
            result = self.node.handle(request.get("method", ""), request.get("params") or [])
            return {"result": result, "error": None, "id": request.get("id")}
        except MockRpcError as exc:
            return {"result": None, "error": {"code": exc.code, "message": exc.message}, "id": request.get("id")}

    def do_POST(self) -> None:  # noqa: N802 - name required by http.server
        expected = "Basic " + base64.b64encode(f"{RPC_USER}:{RPC_PASSWORD}".encode()).decode()
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        if self.headers.get("Authorization") != expected:
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        request = json.loads(raw)
        if isinstance(request, list):
            self._reply(200, [self._one(item) for item in request])
        else:
            reply = self._one(request)
            self._reply(200 if reply["error"] is None else 500, reply)


def start_server(node: MockNode, host: str = "127.0.0.1", port: int = 0) -> ThreadingHTTPServer:
    """Start the mock node in a background thread. Use server.server_address[1] for the port."""
    handler = type("BoundHandler", (_Handler,), {"node": node})
    server = ThreadingHTTPServer((host, port), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def main() -> int:
    parser = argparse.ArgumentParser(description="Mock globalboostd JSON-RPC server with a synthetic wallet.")
    parser.add_argument("--network", choices=list(sh.NETWORKS), default="regtest")
    parser.add_argument("--port", type=int, default=None, help="port to listen on (default: the network's RPC port)")
    args = parser.parse_args()
    node = MockNode(args.network)
    port = args.port or node.network.rpc_port
    server = start_server(node, port=port)
    print(f"mock {args.network} node listening on 127.0.0.1:{server.server_address[1]} "
          f"(rpcuser={RPC_USER} rpcpassword={RPC_PASSWORD}). Ctrl-C to stop.")
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        server.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
