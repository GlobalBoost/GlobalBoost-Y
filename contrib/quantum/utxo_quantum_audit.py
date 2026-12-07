#!/usr/bin/env python3
# Copyright (c) 2026 GlobalBoost Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Quantum-exposure audit of the UTXOs held by a GlobalBoost-Y (BSTY) node.

The auditor connects to a local `globalboostd` over JSON-RPC, lists unspent
outputs and sorts each one into an exposure class:

    HIGH     The public key is visible on-chain today. Shor's algorithm needs
             nothing else. This covers P2PK, bare multisig, Taproot (the output
             itself is a public key) and any hashed output whose key or script
             was already revealed by an earlier spend (address reuse).
    MEDIUM   Hash-protected today, but several UTXOs share the address. The
             first spend reveals the key for all the others, so they must be
             swept together.
    LOW      Hash-protected and single-use (P2PKH, P2WPKH, P2SH, P2WSH whose
             key or script has never appeared on-chain). Exposed only during
             the confirmation window of the spending transaction.
    UNKNOWN  Script type not recognised. Review manually.

It is read-only: it never signs, sends, imports, or changes wallet state.

Requires Python 3.9+ and simple_hashlock.py in the same directory (shared
hashing and encoding code). No third-party packages.

Research and educational software. Not audited. Use at your own risk.
"""

from __future__ import annotations

import argparse
import base64
import getpass
import http.client
import json
import os
import platform
import re
import socket
import sys
import textwrap
from dataclasses import dataclass, field
from datetime import datetime, timezone
from decimal import Decimal
from typing import Any, Dict, List, Optional, Sequence, Tuple

_HERE = os.path.dirname(os.path.abspath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
try:
    import simple_hashlock as sh
except ImportError:  # pragma: no cover - installation problem
    sys.stderr.write("error: utxo_quantum_audit.py needs simple_hashlock.py in the same directory\n")
    raise SystemExit(1)

__version__ = "0.1.0"

HIGH, MEDIUM, LOW, UNKNOWN = "HIGH", "MEDIUM", "LOW", "UNKNOWN"
LEVELS = (HIGH, MEDIUM, LOW, UNKNOWN)

LEVEL_SUMMARY = {
    HIGH: "public key visible on-chain today",
    MEDIUM: "hash-protected, but the address holds several UTXOs",
    LOW: "hash-protected, single-use",
    UNKNOWN: "unrecognised script, review manually",
}

SCRIPT_TYPE_LABELS = {
    "p2pk": "P2PK",
    "multisig": "bare multisig",
    "p2pkh": "P2PKH",
    "p2sh": "P2SH",
    "p2wpkh": "P2WPKH",
    "p2wsh": "P2WSH",
    "p2tr": "P2TR (Taproot)",
    "witness_unknown": "future witness version",
    "nulldata": "OP_RETURN",
    "nonstandard": "non-standard",
}

RPC_BATCH_SIZE = 50
REPORT_WIDTH = 100
_PUBKEY_IN_DESCRIPTOR = re.compile(r"(?<![0-9a-fA-F])(0[23][0-9a-fA-F]{64}|04[0-9a-fA-F]{128})(?![0-9a-fA-F])")


class AuditError(Exception):
    """A user-facing error: printed without a traceback."""


class RpcError(Exception):
    """An error object returned by the node."""

    def __init__(self, code: int, message: str) -> None:
        super().__init__(f"RPC error {code}: {message}")
        self.code = code
        self.message = message


# ---------------------------------------------------------------------------
# JSON-RPC client (standard library only)
# ---------------------------------------------------------------------------

class RpcClient:
    def __init__(self, host: str, port: int, user: str, password: str,
                 wallet: Optional[str] = None, timeout: float = 120.0) -> None:
        self.host = host
        self.port = port
        self.wallet = wallet
        self.timeout = timeout
        token = base64.b64encode(f"{user}:{password}".encode()).decode()
        self._headers = {"Authorization": "Basic " + token, "Content-Type": "application/json"}
        self._next_id = 0

    @property
    def endpoint(self) -> str:
        return f"{self.host}:{self.port}"

    def _path(self) -> str:
        if self.wallet is None:
            return "/"
        from urllib.parse import quote
        return "/wallet/" + quote(self.wallet, safe="")

    def _post(self, payload: Any) -> Any:
        body = json.dumps(payload)
        connection = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        try:
            connection.request("POST", self._path(), body=body, headers=self._headers)
            response = connection.getresponse()
            raw = response.read()
        except ConnectionRefusedError:
            raise AuditError(
                f"connection refused at {self.endpoint}. Is globalboostd running with server=1, "
                "and is this the right --network / --rpcport?") from None
        except socket.timeout:
            raise AuditError(f"timed out waiting for {self.endpoint} (raise --timeout for large wallets)") from None
        except (OSError, http.client.HTTPException) as exc:
            raise AuditError(f"cannot talk to the node at {self.endpoint}: {exc}") from None
        finally:
            connection.close()
        if response.status == 401:
            raise AuditError("the node rejected the RPC credentials (HTTP 401). Check --rpcuser/--rpcpassword, "
                             "the cookie file, or --datadir.")
        if response.status == 403:
            raise AuditError("the node refused this client (HTTP 403). Check rpcallowip in globalboost.conf.")
        try:
            return json.loads(raw.decode("utf-8"), parse_float=Decimal)
        except (ValueError, UnicodeDecodeError):
            raise AuditError(f"unexpected HTTP {response.status} response from {self.endpoint}") from None

    def call(self, method: str, *params: Any) -> Any:
        self._next_id += 1
        reply = self._post({"jsonrpc": "1.0", "id": self._next_id, "method": method, "params": list(params)})
        if not isinstance(reply, dict):
            raise AuditError("malformed JSON-RPC reply")
        if reply.get("error"):
            error = reply["error"]
            raise RpcError(int(error.get("code", 0)), str(error.get("message", "")))
        return reply.get("result")

    def batch(self, calls: Sequence[Tuple[str, Sequence[Any]]]) -> List[Any]:
        """Run several calls in one HTTP request. Failed calls yield an RpcError object."""
        if not calls:
            return []
        payload = [{"jsonrpc": "1.0", "id": index, "method": method, "params": list(params)}
                   for index, (method, params) in enumerate(calls)]
        reply = self._post(payload)
        if isinstance(reply, dict) and reply.get("error"):
            error = reply["error"]
            raise RpcError(int(error.get("code", 0)), str(error.get("message", "")))
        if not isinstance(reply, list):
            raise AuditError("malformed JSON-RPC batch reply")
        results: List[Any] = [None] * len(calls)
        for item in reply:
            index = item.get("id")
            if not isinstance(index, int) or not 0 <= index < len(calls):
                continue
            if item.get("error"):
                error = item["error"]
                results[index] = RpcError(int(error.get("code", 0)), str(error.get("message", "")))
            else:
                results[index] = item.get("result")
        return results


# ---------------------------------------------------------------------------
# Connection settings: command line, globalboost.conf, cookie file
# ---------------------------------------------------------------------------

def default_datadir() -> str:
    """Mirror GetDefaultDataDir() in src/util/system.cpp."""
    system = platform.system()
    if system == "Windows":
        return os.path.join(os.environ.get("APPDATA", os.path.expanduser("~")), "GlobalBoost")
    if system == "Darwin":
        return os.path.expanduser("~/Library/Application Support/GlobalBoost")
    return os.path.expanduser("~/.globalboost")


_CONF_SECTIONS = {"mainnet": "main", "testnet": "test", "signet": "signet", "regtest": "regtest"}
_MAINNET_ONLY_TOP_LEVEL = {"rpcport", "rpcbind", "port", "bind", "wallet"}


def read_conf(path: str, network: sh.Network) -> Dict[str, str]:
    """Read the settings that apply to `network` from a globalboost.conf file.

    Follows the node's rules: a `[section]` (or `section.key=value`) applies to
    one network, and a few top-level options apply to mainnet only.
    """
    settings: Dict[str, str] = {}
    wanted = _CONF_SECTIONS[network.name]
    try:
        with open(path, "r", encoding="utf-8") as handle:
            lines = handle.readlines()
    except OSError:
        return settings
    section = ""
    sectioned: Dict[str, str] = {}
    for line in lines:
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip()
            continue
        if "=" not in line:
            continue
        key, value = (part.strip() for part in line.split("=", 1))
        key_section = section
        if "." in key:
            key_section, key = key.split(".", 1)
        if key_section == wanted:
            sectioned.setdefault(key, value)
        elif key_section == "":
            if key in _MAINNET_ONLY_TOP_LEVEL and network.name != "mainnet":
                continue
            settings.setdefault(key, value)
    settings.update(sectioned)
    return settings


@dataclass
class Connection:
    host: str
    port: int
    user: str
    password: str
    auth_source: str


def resolve_connection(args: argparse.Namespace, network: sh.Network) -> Connection:
    datadir = os.path.expanduser(args.datadir) if args.datadir else default_datadir()
    conf_path = os.path.expanduser(args.conf) if args.conf else os.path.join(datadir, "globalboost.conf")
    conf = read_conf(conf_path, network)

    host = args.rpcconnect or conf.get("rpcconnect") or "127.0.0.1"
    port = args.rpcport or int(conf.get("rpcport") or network.rpc_port)

    user = args.rpcuser or os.environ.get("BSTY_RPC_USER")
    password = args.rpcpassword or os.environ.get("BSTY_RPC_PASSWORD")
    if user and not password:
        if not sys.stdin.isatty():
            raise AuditError("--rpcuser given without a password: set BSTY_RPC_PASSWORD or use --rpcpassword")
        password = getpass.getpass(f"RPC password for {user}@{host}:{port}: ")
    if user and password:
        return Connection(host, port, user, password, "command line / environment")

    if conf.get("rpcuser") and conf.get("rpcpassword"):
        return Connection(host, port, conf["rpcuser"], conf["rpcpassword"], conf_path)

    cookie_path = args.rpccookiefile or conf.get("rpccookiefile")
    if cookie_path:
        cookie_path = os.path.expanduser(cookie_path)
        if not os.path.isabs(cookie_path):
            cookie_path = os.path.join(datadir, network.datadir_subdir, cookie_path)
    else:
        cookie_path = os.path.join(datadir, network.datadir_subdir, ".cookie")
    try:
        with open(cookie_path, "r", encoding="utf-8") as handle:
            cookie = handle.read().strip()
    except OSError:
        raise AuditError(
            "no RPC credentials found. Tried --rpcuser/--rpcpassword, BSTY_RPC_USER/BSTY_RPC_PASSWORD, "
            f"rpcuser/rpcpassword in {conf_path}, and the cookie file {cookie_path}. "
            "Is the node running, and is --datadir / --network correct?") from None
    if ":" not in cookie:
        raise AuditError(f"cookie file {cookie_path} is malformed")
    user, password = cookie.split(":", 1)
    return Connection(host, port, user, password, cookie_path)


# ---------------------------------------------------------------------------
# Script classification
# ---------------------------------------------------------------------------

@dataclass
class ScriptInfo:
    script_type: str
    hash: Optional[bytes] = None                           # key hash or script hash, if any
    pubkeys: List[bytes] = field(default_factory=list)     # keys that are visible in the script itself


def script_data_items(script: bytes) -> List[bytes]:
    """All data pushes in a script (opcodes ignored). Empty list if the script does not parse."""
    try:
        return [data for _, data in sh.iter_script(script) if data is not None]
    except sh.HashlockError:
        return []


def classify_script(script_pubkey: bytes) -> ScriptInfo:
    """Identify the output type from the raw scriptPubKey."""
    size = len(script_pubkey)
    if size == 25 and script_pubkey[:3] == b"\x76\xa9\x14" and script_pubkey[23:] == b"\x88\xac":
        return ScriptInfo("p2pkh", script_pubkey[3:23])
    if size == 23 and script_pubkey[:2] == b"\xa9\x14" and script_pubkey[22] == sh.OP_EQUAL:
        return ScriptInfo("p2sh", script_pubkey[2:22])
    if size in (35, 67) and script_pubkey[0] == size - 2 and script_pubkey[-1] == sh.OP_CHECKSIG:
        key = script_pubkey[1:-1]
        if sh.looks_like_pubkey(key):
            return ScriptInfo("p2pk", pubkeys=[key])
    if 4 <= size <= 42 and script_pubkey[1] == size - 2 and (
            script_pubkey[0] == 0 or sh.OP_1 <= script_pubkey[0] <= sh.OP_16):
        version = 0 if script_pubkey[0] == 0 else script_pubkey[0] - sh.OP_1 + 1
        program = script_pubkey[2:]
        if version == 0 and len(program) == 20:
            return ScriptInfo("p2wpkh", program)
        if version == 0 and len(program) == 32:
            return ScriptInfo("p2wsh", program)
        if version == 1 and len(program) == 32:
            return ScriptInfo("p2tr", program)
        return ScriptInfo("witness_unknown", program)
    if size and script_pubkey[0] == sh.OP_RETURN:
        return ScriptInfo("nulldata")
    if size and script_pubkey[-1] == sh.OP_CHECKMULTISIG:
        try:
            ops = list(sh.iter_script(script_pubkey))
        except sh.HashlockError:
            ops = []
        if len(ops) >= 4:
            (m_op, m_data), (n_op, n_data) = ops[0], ops[-2]
            keys = [data for _, data in ops[1:-2]]
            if (m_data is None and n_data is None and sh.OP_1 <= m_op <= n_op <= sh.OP_16
                    and len(keys) == n_op - sh.OP_1 + 1
                    and all(key is not None and sh.looks_like_pubkey(key) for key in keys)):
                return ScriptInfo("multisig", pubkeys=[key for key in keys if key is not None])
    return ScriptInfo("nonstandard")


# ---------------------------------------------------------------------------
# What earlier spends have already revealed
# ---------------------------------------------------------------------------

@dataclass
class RevealIndex:
    """Public keys and scripts published by the inputs of known transactions."""

    pubkey_hashes: Dict[bytes, str] = field(default_factory=dict)    # HASH160(pubkey) -> revealing txid
    script_hash160: Dict[bytes, str] = field(default_factory=dict)   # HASH160(script) -> revealing txid
    script_sha256: Dict[bytes, str] = field(default_factory=dict)    # SHA256(script)  -> revealing txid
    transactions_scanned: int = 0
    transactions_failed: int = 0

    def _note_item(self, item: bytes, txid: str) -> None:
        if sh.looks_like_pubkey(item):
            self.pubkey_hashes.setdefault(sh.hash160(item), txid)
        elif len(item) > 33:
            # Possibly a redeem script or witness script: every key inside it is now public.
            for data in script_data_items(item):
                if sh.looks_like_pubkey(data):
                    self.pubkey_hashes.setdefault(sh.hash160(data), txid)

    def add_transaction(self, tx: sh.Tx, txid: str) -> None:
        self.transactions_scanned += 1
        for txin in tx.vin:
            if txin.is_coinbase:
                continue
            pushes = script_data_items(txin.script_sig)
            if pushes:
                # For a P2SH spend the last push is the redeem script.
                self.script_hash160.setdefault(sh.hash160(pushes[-1]), txid)
            # For P2WSH the last witness item is the script; for a Taproot
            # script-path spend it is the one before the control block.
            for item in txin.witness[-2:]:
                self.script_sha256.setdefault(sh.sha256(item), txid)
            for item in pushes + list(txin.witness):
                self._note_item(item, txid)


def build_reveal_index(rpc: RpcClient, max_transactions: int, show_progress: bool) -> RevealIndex:
    """Scan the inputs of every transaction the wallet knows about."""
    index = RevealIndex()
    try:
        listing = rpc.call("listsinceblock", "", 1, True)
    except RpcError:
        listing = rpc.call("listsinceblock")
    txids: List[str] = []
    seen = set()
    for entry in listing.get("transactions", []):
        txid = entry.get("txid")
        if txid and txid not in seen:
            seen.add(txid)
            txids.append(txid)
    if max_transactions and len(txids) > max_transactions:
        txids = txids[-max_transactions:]
    for start in range(0, len(txids), RPC_BATCH_SIZE):
        chunk = txids[start:start + RPC_BATCH_SIZE]
        replies = rpc.batch([("gettransaction", [txid, True]) for txid in chunk])
        for txid, reply in zip(chunk, replies):
            if isinstance(reply, RpcError) or not isinstance(reply, dict) or "hex" not in reply:
                index.transactions_failed += 1
                continue
            try:
                index.add_transaction(sh.parse_tx(bytes.fromhex(reply["hex"])), txid)
            except (sh.HashlockError, ValueError):
                index.transactions_failed += 1
        if show_progress:
            done = min(start + RPC_BATCH_SIZE, len(txids))
            sys.stderr.write(f"\rscanning wallet history for revealed public keys: {done}/{len(txids)}")
            sys.stderr.flush()
    if show_progress and txids:
        sys.stderr.write("\n")
    return index


# ---------------------------------------------------------------------------
# UTXOs and their assessment
# ---------------------------------------------------------------------------

@dataclass
class Utxo:
    txid: str
    vout: int
    amount: Decimal
    script_pubkey: bytes
    confirmations: Optional[int] = None
    address: str = ""
    label: str = ""
    desc: str = ""
    reused: bool = False
    inner_scripts: List[bytes] = field(default_factory=list)   # redeemScript / witnessScript if the wallet knows them
    info: ScriptInfo = field(default_factory=lambda: ScriptInfo("nonstandard"))
    level: str = UNKNOWN
    reasons: List[str] = field(default_factory=list)

    @property
    def outpoint(self) -> str:
        return f"{self.txid}:{self.vout}"

    @property
    def type_label(self) -> str:
        return SCRIPT_TYPE_LABELS.get(self.info.script_type, self.info.script_type)


def _short(txid: str) -> str:
    return txid[:12] + "..."


def assess_utxo(utxo: Utxo, reveals: Optional[RevealIndex], utxos_per_script: Dict[bytes, int]) -> None:
    """Fill in utxo.level and utxo.reasons."""
    info = utxo.info
    kind = info.script_type
    utxo.reasons = []

    if kind == "p2pk":
        utxo.level = HIGH
        utxo.reasons.append("P2PK: the public key is stored in the output script itself")
        return
    if kind == "multisig":
        utxo.level = HIGH
        utxo.reasons.append(f"bare multisig: all {len(info.pubkeys)} public keys are stored in the output script")
        return
    if kind == "p2tr":
        utxo.level = HIGH
        utxo.reasons.append("Taproot: the 32-byte output is itself a public key (key-path spendable)")
        return
    if kind in ("witness_unknown", "nulldata", "nonstandard"):
        utxo.level = UNKNOWN
        utxo.reasons.append("script type not recognised by this tool: review manually")
        return

    # Hashed output types: P2PKH, P2WPKH, P2SH, P2WSH.
    revealed_by: Optional[str] = None
    if reveals is not None and info.hash is not None:
        if kind in ("p2pkh", "p2wpkh"):
            txid = reveals.pubkey_hashes.get(info.hash)
            if txid:
                revealed_by = f"public key already revealed on-chain by an earlier spend (tx {_short(txid)})"
        elif kind == "p2sh":
            txid = reveals.script_hash160.get(info.hash)
            if txid:
                revealed_by = f"redeem script already revealed on-chain by an earlier spend (tx {_short(txid)})"
        elif kind == "p2wsh":
            txid = reveals.script_sha256.get(info.hash)
            if txid:
                revealed_by = f"witness script already revealed on-chain by an earlier spend (tx {_short(txid)})"
        if revealed_by is None and kind in ("p2sh", "p2wsh"):
            # The wallet may know the inner script or its keys. A key that was
            # revealed through a different address type exposes this output too.
            inner_keys: List[bytes] = []
            for script in utxo.inner_scripts:
                inner = classify_script(script)
                if inner.script_type == "p2wpkh" and inner.hash is not None:
                    txid = reveals.pubkey_hashes.get(inner.hash)
                    if txid:
                        revealed_by = (f"public key of the wrapped P2WPKH already revealed on-chain "
                                       f"(tx {_short(txid)})")
                inner_keys += [data for data in script_data_items(script) if sh.looks_like_pubkey(data)]
            inner_keys += [bytes.fromhex(match) for match in _PUBKEY_IN_DESCRIPTOR.findall(utxo.desc)]
            if revealed_by is None:
                for key in inner_keys:
                    txid = reveals.pubkey_hashes.get(sh.hash160(key))
                    if txid:
                        revealed_by = (f"a public key inside this script was already revealed on-chain "
                                       f"(tx {_short(txid)})")
                        break
    if revealed_by is None and utxo.reused:
        revealed_by = "wallet marks this address as reused (it was spent from before)"
    if revealed_by is not None:
        utxo.level = HIGH
        utxo.reasons.append(revealed_by)
        return

    siblings = utxos_per_script.get(utxo.script_pubkey, 1)
    hashed = "public key" if kind in ("p2pkh", "p2wpkh") else "script"
    if siblings > 1:
        utxo.level = MEDIUM
        utxo.reasons.append(
            f"{hashed} is still hidden behind a hash, but {siblings} UTXOs share this address: "
            "spending one reveals the key for the rest, so sweep them in a single transaction")
    else:
        utxo.level = LOW
        utxo.reasons.append(f"{hashed} is hidden behind a hash and has not been revealed")
    if reveals is None:
        utxo.reasons.append("wallet history was not checked, so an earlier reveal cannot be ruled out")


def utxo_from_listunspent(entry: Dict[str, Any]) -> Utxo:
    script = bytes.fromhex(entry["scriptPubKey"])
    inner = [bytes.fromhex(entry[key]) for key in ("redeemScript", "witnessScript") if entry.get(key)]
    return Utxo(
        txid=entry["txid"], vout=int(entry["vout"]), amount=Decimal(str(entry["amount"])),
        script_pubkey=script, confirmations=entry.get("confirmations"),
        address=entry.get("address", ""), label=entry.get("label", ""), desc=entry.get("desc", ""),
        reused=bool(entry.get("reused", False)), inner_scripts=inner, info=classify_script(script))


def utxo_from_scan(entry: Dict[str, Any], network: sh.Network, tip_height: Optional[int]) -> Utxo:
    script = bytes.fromhex(entry["scriptPubKey"])
    info = classify_script(script)
    confirmations = None
    if tip_height is not None and entry.get("height"):
        confirmations = tip_height - int(entry["height"]) + 1
    address = sh.script_to_address(script, network) if info.script_type not in ("p2pk", "multisig") else ""
    return Utxo(
        txid=entry["txid"], vout=int(entry["vout"]), amount=Decimal(str(entry["amount"])),
        script_pubkey=script, confirmations=confirmations, address=address,
        desc=entry.get("desc", ""), info=info)


# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------

@dataclass
class AuditResult:
    network: sh.Network
    chain: str
    height: Optional[int]
    endpoint: str
    wallet: Optional[str]
    mode: str                         # "wallet" or "scan"
    minconf: int
    utxos: List[Utxo]
    reveals: Optional[RevealIndex]
    generated_utc: str
    initial_block_download: bool = False

    def totals(self) -> Dict[str, Tuple[int, Decimal]]:
        result = {level: (0, Decimal(0)) for level in LEVELS}
        for utxo in self.utxos:
            count, amount = result[utxo.level]
            result[utxo.level] = (count + 1, amount + utxo.amount)
        return result

    @property
    def total_amount(self) -> Decimal:
        return sum((utxo.amount for utxo in self.utxos), Decimal(0))


def fmt_amount(amount: Decimal) -> str:
    return f"{amount:,.8f}"


def fmt_percent(part: Decimal, whole: Decimal) -> str:
    if not whole:
        return "  n/a"
    return f"{(part / whole * 100):5.1f}%"


def _section(title: str) -> List[str]:
    return ["", title, "-" * len(title)]


def _utxo_lines(position: int, utxo: Utxo) -> List[str]:
    where = utxo.address or "(no address form)"
    confirmations = "unknown" if utxo.confirmations is None else f"{utxo.confirmations:,}"
    lines = [f"  {position:>3}. {fmt_amount(utxo.amount):>20} BSTY   {utxo.type_label:<16} {where}",
             f"       outpoint: {utxo.outpoint}   confirmations: {confirmations}"]
    if utxo.label:
        lines.append(f"       label   : {utxo.label}")
    for reason in utxo.reasons:
        lines += textwrap.wrap(reason, width=REPORT_WIDTH, initial_indent="       reason  : ",
                               subsequent_indent="                 ")
    return lines


def render_text_report(result: AuditResult, limit: int, show_low: bool) -> str:
    totals = result.totals()
    total = result.total_amount
    high_amount = totals[HIGH][1]
    protected_amount = totals[MEDIUM][1] + totals[LOW][1]
    unknown_amount = totals[UNKNOWN][1]
    lines: List[str] = []
    title = "GlobalBoost-Y (BSTY) UTXO quantum-exposure audit"
    lines += [title, "=" * len(title)]
    height = "unknown" if result.height is None else f"{result.height:,}"
    lines.append(f"Node          : {result.endpoint}   chain: {result.chain}   height: {height}")
    if result.mode == "wallet":
        lines.append(f"Source        : wallet {result.wallet!r}" if result.wallet else "Source        : default wallet")
    else:
        lines.append("Source        : UTXO set scan of the addresses / descriptors given with --scan")
    lines.append(f"Generated     : {result.generated_utc}")
    lines.append(f"UTXOs audited : {len(result.utxos):,} (minimum confirmations: {result.minconf})")
    if result.reveals is not None:
        lines.append(f"History scan  : {result.reveals.transactions_scanned:,} wallet transactions inspected, "
                     f"{len(result.reveals.pubkey_hashes):,} revealed public keys indexed")
        if result.reveals.transactions_failed:
            lines.append(f"                ({result.reveals.transactions_failed:,} transactions could not be "
                         "fetched or parsed and were skipped)")
    else:
        lines.append("History scan  : NOT performed. Hashed outputs are rated on script type and address sharing only.")
    if result.initial_block_download:
        lines.append("WARNING       : the node is still syncing (initial block download). Results are incomplete.")

    lines += _section("Summary")
    lines.append(f"  {'Exposure':<9} {'UTXOs':>7} {'BSTY':>22} {'Share':>7}   Meaning")
    for level in LEVELS:
        count, amount = totals[level]
        if level == UNKNOWN and not count:
            continue
        lines.append(f"  {level:<9} {count:>7,} {fmt_amount(amount):>22} {fmt_percent(amount, total):>7}   "
                     f"{LEVEL_SUMMARY[level]}")
    lines.append(f"  {'TOTAL':<9} {len(result.utxos):>7,} {fmt_amount(total):>22}")
    lines.append("")
    lines.append(f"  Exposed at rest (HIGH)                : {fmt_amount(high_amount):>22} BSTY  "
                 f"{fmt_percent(high_amount, total)}")
    lines.append(f"  Hash-protected at rest (MEDIUM + LOW) : {fmt_amount(protected_amount):>22} BSTY  "
                 f"{fmt_percent(protected_amount, total)}")
    if unknown_amount:
        lines.append(f"  Needs manual review (UNKNOWN)         : {fmt_amount(unknown_amount):>22} BSTY  "
                     f"{fmt_percent(unknown_amount, total)}")

    by_type: Dict[str, Dict[str, Any]] = {}
    for utxo in result.utxos:
        row = by_type.setdefault(utxo.type_label, {"count": 0, "amount": Decimal(0), **{lv: 0 for lv in LEVELS}})
        row["count"] += 1
        row["amount"] += utxo.amount
        row[utxo.level] += 1
    if by_type:
        lines += _section("By script type")
        lines.append(f"  {'Type':<22} {'UTXOs':>7} {'BSTY':>22} {'HIGH':>6} {'MEDIUM':>7} {'LOW':>6}")
        for label, row in sorted(by_type.items(), key=lambda item: -item[1]["amount"]):
            lines.append(f"  {label:<22} {row['count']:>7,} {fmt_amount(row['amount']):>22} "
                         f"{row[HIGH]:>6,} {row[MEDIUM]:>7,} {row[LOW]:>6,}")

    def listing(level: str, heading: str) -> None:
        selected = sorted((u for u in result.utxos if u.level == level), key=lambda u: -u.amount)
        if not selected:
            return
        nonlocal lines
        lines += _section(f"{heading} ({len(selected):,})")
        shown = selected if not limit else selected[:limit]
        for position, utxo in enumerate(shown, start=1):
            lines += _utxo_lines(position, utxo)
        if len(shown) < len(selected):
            lines.append(f"  ... {len(selected) - len(shown):,} more not shown "
                         "(use --limit 0 for all, or --json for the full list)")

    listing(HIGH, "HIGH exposure UTXOs: public key visible on-chain today")
    listing(MEDIUM, "MEDIUM exposure UTXOs: hash-protected, shared address")
    listing(UNKNOWN, "UNKNOWN: unrecognised scripts")
    if show_low:
        listing(LOW, "LOW exposure UTXOs: hash-protected, single-use")

    lines += _section("Recommended actions")
    actions: List[str] = []
    if totals[HIGH][0]:
        actions.append(
            "Move HIGH-exposure coins first. Spending them reveals nothing that is not already public, and "
            "the destination can be hash-protected: a fresh address that has never been used, or a "
            "simple_hashlock.py lock.")
    if any(u.info.script_type == "p2tr" for u in result.utxos):
        actions.append(
            "Taproot (P2TR) addresses publish their key by design. For long-term holdings prefer hashed "
            "address types, for example: globalboost-cli getnewaddress \"\" bech32")
    if totals[MEDIUM][0]:
        actions.append(
            "Sweep every MEDIUM address in ONE transaction that spends all of its UTXOs together. "
            "A partial spend turns the remainder into HIGH exposure.")
    if totals[UNKNOWN][0]:
        actions.append("Review UNKNOWN outputs by hand: this tool could not classify their scripts.")
    actions.append("Never reuse addresses. Consider: globalboost-cli setwalletflag avoid_reuse true")
    actions.append(
        "Remember what LOW means: hash protection ends when you spend. Every current output type reveals "
        "its public key in the spending transaction, which is exposed until it confirms. See README.md.")
    for number, action in enumerate(actions, start=1):
        lines += textwrap.wrap(action, width=REPORT_WIDTH, initial_indent=f"  {number}. ", subsequent_indent="     ")

    lines += _section("Scope and limits")
    lines.append("  * Read-only report. No keys were touched and nothing was signed or sent.")
    lines.append("  * Reveal detection covers transactions known to this wallet. A key published elsewhere")
    lines.append("    (another wallet, another chain, a signed message, a shared xpub) cannot be seen from here.")
    lines.append("  * Immature coinbase outputs and outputs locked with lockunspent are not listed by the node.")
    lines.append("  * Research and educational software. Not audited.")
    return "\n".join(lines) + "\n"


def render_json_report(result: AuditResult) -> str:
    totals = result.totals()
    total = result.total_amount
    document = {
        "tool": "utxo_quantum_audit",
        "version": __version__,
        "generated_utc": result.generated_utc,
        "network": result.network.name,
        "chain": result.chain,
        "height": result.height,
        "node": result.endpoint,
        "wallet": result.wallet,
        "mode": result.mode,
        "minconf": result.minconf,
        "history": {
            "checked": result.reveals is not None,
            "transactions_scanned": result.reveals.transactions_scanned if result.reveals else 0,
            "transactions_failed": result.reveals.transactions_failed if result.reveals else 0,
            "revealed_pubkeys": len(result.reveals.pubkey_hashes) if result.reveals else 0,
        },
        "summary": {
            "utxo_count": len(result.utxos),
            "total_bsty": f"{total:.8f}",
            "by_level": {level: {"count": totals[level][0], "bsty": f"{totals[level][1]:.8f}"} for level in LEVELS},
            "exposed_at_rest_bsty": f"{totals[HIGH][1]:.8f}",
            "hash_protected_at_rest_bsty": f"{(totals[MEDIUM][1] + totals[LOW][1]):.8f}",
            "exposed_percent": float(round(totals[HIGH][1] / total * 100, 2)) if total else None,
        },
        "utxos": [{
            "txid": utxo.txid,
            "vout": utxo.vout,
            "amount_bsty": f"{utxo.amount:.8f}",
            "confirmations": utxo.confirmations,
            "address": utxo.address,
            "label": utxo.label,
            "script_type": utxo.info.script_type,
            "script_pubkey": utxo.script_pubkey.hex(),
            "exposure": utxo.level,
            "reasons": utxo.reasons,
        } for utxo in sorted(result.utxos, key=lambda u: (LEVELS.index(u.level), -u.amount))],
    }
    return json.dumps(document, indent=2) + "\n"


# ---------------------------------------------------------------------------
# Audit driver
# ---------------------------------------------------------------------------

def run_audit(rpc: RpcClient, network: sh.Network, minconf: int = 1, scan_targets: Optional[Sequence[str]] = None,
              check_history: bool = True, max_history: int = 0, show_progress: bool = False) -> AuditResult:
    try:
        chain_info = rpc.call("getblockchaininfo")
    except RpcError as exc:
        if exc.code == -28:
            raise AuditError(f"the node is still starting up: {exc.message}") from None
        raise
    chain = str(chain_info.get("chain", "?"))
    if chain != network.chain_name:
        actual = next((net for net in sh.NETWORKS.values() if net.chain_name == chain), None)
        sys.stderr.write(f"warning: the node reports chain {chain!r} but --network is {network.name}; "
                         f"continuing with the node's chain\n")
        if actual is not None:
            network = actual
    height = chain_info.get("blocks")

    utxos: List[Utxo] = []
    reveals: Optional[RevealIndex] = None
    if scan_targets:
        descriptors = [target if "(" in target else f"addr({target})" for target in scan_targets]
        try:
            scan = rpc.call("scantxoutset", "start", descriptors)
        except RpcError as exc:
            raise AuditError(f"scantxoutset failed: {exc.message}") from None
        if not scan or not scan.get("success", True):
            raise AuditError("scantxoutset did not complete (another scan may be in progress)")
        utxos = [utxo_from_scan(entry, network, scan.get("height", height)) for entry in scan.get("unspents", [])]
        if minconf > 0:
            utxos = [u for u in utxos if u.confirmations is None or u.confirmations >= minconf]
        mode = "scan"
    else:
        try:
            entries = rpc.call("listunspent", minconf, 9999999, [], True)
        except RpcError as exc:
            if exc.code == -19:
                names = ", ".join(rpc.call("listwallets") or []) or "(none)"
                raise AuditError(f"several wallets are loaded; choose one with --rpcwallet. Loaded: {names}") from None
            if exc.code == -18:
                raise AuditError(
                    f"wallet not found or not loaded: {exc.message}. Load it with `{network.cli} loadwallet "
                    "<name>`, pass --rpcwallet, or audit plain addresses with --scan.") from None
            if exc.code == -32601:
                raise AuditError("this node has no wallet support (or no wallet is loaded). "
                                 "Use --scan <address> ... to audit addresses from the UTXO set.") from None
            raise
        utxos = [utxo_from_listunspent(entry) for entry in entries]
        mode = "wallet"
        if check_history:
            reveals = build_reveal_index(rpc, max_history, show_progress)

    per_script: Dict[bytes, int] = {}
    for utxo in utxos:
        per_script[utxo.script_pubkey] = per_script.get(utxo.script_pubkey, 0) + 1
    for utxo in utxos:
        assess_utxo(utxo, reveals, per_script)

    return AuditResult(
        network=network, chain=chain, height=height, endpoint=rpc.endpoint, wallet=rpc.wallet, mode=mode,
        minconf=minconf, utxos=utxos, reveals=reveals,
        generated_utc=datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC"),
        initial_block_download=bool(chain_info.get("initialblockdownload", False)))


# ---------------------------------------------------------------------------
# Command line
# ---------------------------------------------------------------------------

_EPILOG = """\
examples:
  # Audit the default wallet of a local mainnet node (cookie authentication)
  utxo_quantum_audit.py

  # Testnet node, a named wallet, include unconfirmed outputs
  utxo_quantum_audit.py --testnet --rpcwallet savings --minconf 0

  # Explicit credentials (password taken from the environment)
  BSTY_RPC_PASSWORD=... utxo_quantum_audit.py --rpcuser alice --rpcport 8225

  # Audit addresses that are not in any wallet (no history check possible)
  utxo_quantum_audit.py --scan <address1> <address2>

  # Machine-readable report for monitoring; non-zero exit when HIGH exposure exists
  utxo_quantum_audit.py --json --output audit.json --fail-on-high

exposure classes:
  HIGH     public key already visible on-chain: P2PK, bare multisig, Taproot,
           or a hashed address that was spent from before (address reuse)
  MEDIUM   key still hidden behind a hash, but the address holds several UTXOs
  LOW      key hidden behind a hash, single-use address
  UNKNOWN  unrecognised script

The tool is read-only. Research and educational software: not audited.
"""


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="utxo_quantum_audit.py",
        description="Classify the unspent outputs of a GlobalBoost-Y (BSTY) node by their exposure to a "
                    "quantum attacker, and report how much BSTY is exposed versus hash-protected.",
        epilog=_EPILOG, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--version", action="version", version=f"%(prog)s {__version__}")

    net = parser.add_argument_group("network")
    net.add_argument("--network", choices=list(sh.NETWORKS), default=None, help="chain to audit (default: mainnet)")
    net.add_argument("--testnet", action="store_const", const="testnet", dest="network_flag",
                     help="shortcut for --network testnet")
    net.add_argument("--signet", action="store_const", const="signet", dest="network_flag",
                     help="shortcut for --network signet")
    net.add_argument("--regtest", action="store_const", const="regtest", dest="network_flag",
                     help="shortcut for --network regtest")

    rpc = parser.add_argument_group(
        "RPC connection",
        "Credentials are looked up in this order: --rpcuser/--rpcpassword (or BSTY_RPC_USER / "
        "BSTY_RPC_PASSWORD), rpcuser/rpcpassword in globalboost.conf, then the .cookie file in the data directory.")
    rpc.add_argument("--rpcconnect", metavar="HOST", help="node host (default: 127.0.0.1)")
    rpc.add_argument("--rpcport", metavar="PORT", type=int,
                     help="node RPC port (default: 8225 mainnet, 18225 testnet, 38225 signet, 18443 regtest)")
    rpc.add_argument("--rpcuser", metavar="USER", help="RPC user name")
    rpc.add_argument("--rpcpassword", metavar="PASS",
                     help="RPC password (prefer the BSTY_RPC_PASSWORD environment variable)")
    rpc.add_argument("--rpccookiefile", metavar="FILE", help="path of the RPC cookie file")
    rpc.add_argument("--datadir", metavar="DIR", help=f"node data directory (default: {default_datadir()})")
    rpc.add_argument("--conf", metavar="FILE", help="configuration file (default: <datadir>/globalboost.conf)")
    rpc.add_argument("--rpcwallet", metavar="NAME", help="wallet to audit when several are loaded")
    rpc.add_argument("--timeout", metavar="SECONDS", type=float, default=120.0, help="RPC timeout (default: 120)")

    what = parser.add_argument_group("what to audit")
    what.add_argument("--minconf", type=int, default=1, metavar="N",
                      help="minimum confirmations of the outputs to include (default: 1; 0 includes unconfirmed)")
    what.add_argument("--scan", nargs="+", metavar="ADDR_OR_DESC",
                      help="audit these addresses or output descriptors with scantxoutset instead of a wallet")
    what.add_argument("--no-history", action="store_true",
                      help="skip the scan of wallet history for already-revealed public keys (faster, less precise)")
    what.add_argument("--max-history", type=int, default=0, metavar="N",
                      help="inspect at most the N most recent wallet transactions (default: all)")

    out = parser.add_argument_group("output")
    out.add_argument("--json", action="store_true", help="write a JSON report instead of text")
    out.add_argument("-o", "--output", metavar="FILE", help="write the report to FILE instead of stdout")
    out.add_argument("--limit", type=int, default=50, metavar="N",
                     help="list at most N UTXOs per exposure class in the text report (default: 50; 0 for all)")
    out.add_argument("--show-low", action="store_true", help="also list LOW exposure UTXOs in the text report")
    out.add_argument("--fail-on-high", action="store_true",
                     help="exit with status 3 if any HIGH exposure UTXO is found (for monitoring)")
    out.add_argument("--quiet", action="store_true", help="no progress output on stderr")
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.network and args.network_flag and args.network != args.network_flag:
        parser.error("conflicting network options")
    network = sh.NETWORKS[args.network or args.network_flag or "mainnet"]
    if args.minconf < 0 or args.limit < 0 or args.max_history < 0:
        parser.error("--minconf, --limit and --max-history must not be negative")
    try:
        connection = resolve_connection(args, network)
        rpc = RpcClient(connection.host, connection.port, connection.user, connection.password,
                        wallet=args.rpcwallet, timeout=args.timeout)
        result = run_audit(
            rpc, network, minconf=args.minconf, scan_targets=args.scan,
            check_history=not args.no_history, max_history=args.max_history,
            show_progress=not args.quiet and sys.stderr.isatty())
        report = render_json_report(result) if args.json else render_text_report(result, args.limit, args.show_low)
        if args.output:
            try:
                with open(args.output, "w", encoding="utf-8") as handle:
                    handle.write(report)
            except OSError as exc:
                raise AuditError(f"cannot write {args.output}: {exc}") from None
            if not args.quiet:
                sys.stderr.write(f"report written to {args.output}\n")
        else:
            sys.stdout.write(report)
    except AuditError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 1
    except RpcError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 1
    except KeyboardInterrupt:
        sys.stderr.write("interrupted\n")
        return 130
    except BrokenPipeError:
        return 1
    if args.fail_on_high and result.totals()[HIGH][0]:
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
