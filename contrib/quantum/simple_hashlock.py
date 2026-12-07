#!/usr/bin/env python3
# Copyright (c) 2026 GlobalBoost Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Hash-gated P2PKH ("simple hashlock") outputs for GlobalBoost-Y (BSTY).

This tool locks BSTY in a pay-to-script-hash output whose redeem script is:

    OP_HASH160 <commitment_1> OP_EQUALVERIFY
    ...
    OP_HASH160 <commitment_N> OP_EQUALVERIFY
    OP_DUP OP_HASH160 <pubkey_hash> OP_EQUALVERIFY OP_CHECKSIG

Spending requires N random 32-byte secrets (hash preimages) AND an ordinary
ECDSA signature. It uses consensus and relay rules that are live on the
GlobalBoost network today: no soft fork, no non-standard transactions.

What this gives you
    At rest, the coins are protected by hash preimages in addition to ECDSA.
    Even if the public key becomes known (xpub leak, key reuse, a signed
    message), a quantum attacker who derives the private key still cannot
    spend without the secrets, which only Grover's algorithm applies to.

What this does NOT give you
    The secrets and the public key are revealed together in the spending
    transaction. While that transaction waits in the mempool, an attacker who
    can derive the private key fast enough can re-sign a conflicting
    transaction using the same secrets. The secrets are not bound to the
    transaction. Closing that gap needs a transaction-bound hash-based
    signature such as Fireblocks PQB or StarkWare QSB: see pqb_adapter_notes.md.

Dependencies
    Python 3.9+ standard library only. If `coincurve` (libsecp256k1 bindings)
    is installed it is used for constant-time signing; otherwise a pure-Python
    secp256k1 implementation is used. The pure-Python signer is correct but
    not constant-time: run it on a machine you trust.

Research and educational software. Not audited. Use at your own risk.
"""

from __future__ import annotations

import argparse
import getpass
import hashlib
import hmac
import json
import os
import secrets
import sys
from dataclasses import dataclass, field
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
from typing import Any, Callable, Dict, Iterator, List, Optional, Sequence, Tuple

__version__ = "0.1.0"

LOCK_FILE_FORMAT = "bsty-simple-hashlock"
LOCK_FILE_VERSION = 1

COIN = 100_000_000
SECRET_SIZE = 32
DEFAULT_NUM_SECRETS = 4

# Consensus and relay limits (src/script/script.h, src/policy/policy.h).
MAX_SCRIPT_ELEMENT_SIZE = 520      # also the maximum P2SH redeem script size
MAX_STANDARD_SCRIPTSIG_SIZE = 1650
HASHLOCK_CLAUSE_SIZE = 23          # OP_HASH160 <20 bytes> OP_EQUALVERIFY
P2PKH_TAIL_SIZE = 25               # OP_DUP OP_HASH160 <20 bytes> OP_EQUALVERIFY OP_CHECKSIG
MAX_NUM_SECRETS = (MAX_SCRIPT_ELEMENT_SIZE - P2PKH_TAIL_SIZE) // HASHLOCK_CLAUSE_SIZE  # 21

SIGHASH_ALL = 0x01
MAX_BIP125_RBF_SEQUENCE = 0xFFFFFFFD   # an input sequence at or below this signals opt-in RBF

OP_0 = 0x00
OP_PUSHDATA1 = 0x4C
OP_PUSHDATA2 = 0x4D
OP_PUSHDATA4 = 0x4E
OP_1NEGATE = 0x4F
OP_1 = 0x51
OP_16 = 0x60
OP_RETURN = 0x6A
OP_DUP = 0x76
OP_EQUAL = 0x87
OP_EQUALVERIFY = 0x88
OP_HASH160 = 0xA9
OP_CODESEPARATOR = 0xAB
OP_CHECKSIG = 0xAC
OP_CHECKMULTISIG = 0xAE

_OPCODE_NAMES = {
    OP_0: "0",
    OP_1NEGATE: "OP_1NEGATE",
    OP_RETURN: "OP_RETURN",
    OP_DUP: "OP_DUP",
    OP_EQUAL: "OP_EQUAL",
    OP_EQUALVERIFY: "OP_EQUALVERIFY",
    OP_HASH160: "OP_HASH160",
    OP_CODESEPARATOR: "OP_CODESEPARATOR",
    OP_CHECKSIG: "OP_CHECKSIG",
    0xAD: "OP_CHECKSIGVERIFY",
    OP_CHECKMULTISIG: "OP_CHECKMULTISIG",
    0xAF: "OP_CHECKMULTISIGVERIFY",
    0xA6: "OP_RIPEMD160",
    0xA7: "OP_SHA1",
    0xA8: "OP_SHA256",
    0xAA: "OP_HASH256",
    0x75: "OP_DROP",
    0xB1: "OP_CHECKLOCKTIMEVERIFY",
    0xB2: "OP_CHECKSEQUENCEVERIFY",
}


class HashlockError(Exception):
    """A user-facing error: printed without a traceback."""


# ---------------------------------------------------------------------------
# Network parameters (src/kernel/chainparams.cpp, src/chainparamsbase.cpp)
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class Network:
    name: str
    p2pkh_version: int      # base58Prefixes[PUBKEY_ADDRESS]
    p2sh_version: int       # base58Prefixes[SCRIPT_ADDRESS]
    wif_version: int        # base58Prefixes[SECRET_KEY]
    bech32_hrp: str
    rpc_port: int
    datadir_subdir: str     # sub-directory of the data directory
    cli_flag: str           # flag that selects this network in globalboost-cli
    chain_name: str         # "chain" field of getblockchaininfo

    @property
    def cli(self) -> str:
        return "globalboost-cli" + (" " + self.cli_flag if self.cli_flag else "")


NETWORKS: Dict[str, Network] = {
    "mainnet": Network("mainnet", 77, 139, 128, "gb", 8225, "", "", "main"),
    "testnet": Network("testnet", 65, 196, 193, "tb", 18225, "testnet3", "-testnet", "test"),
    "signet": Network("signet", 111, 196, 239, "tb", 38225, "signet", "-signet", "signet"),
    "regtest": Network("regtest", 111, 196, 239, "gbrt", 18443, "regtest", "-regtest", "regtest"),
}


# ---------------------------------------------------------------------------
# Hash functions
# ---------------------------------------------------------------------------

def sha256(data: bytes) -> bytes:
    return hashlib.sha256(data).digest()


def hash256(data: bytes) -> bytes:
    """Double SHA-256."""
    return sha256(sha256(data))


def _rol32(value: int, count: int) -> int:
    return ((value << count) | (value >> (32 - count))) & 0xFFFFFFFF


_RMD_RL = (
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    7, 4, 13, 1, 10, 6, 15, 3, 12, 0, 9, 5, 2, 14, 11, 8,
    3, 10, 14, 4, 9, 15, 8, 1, 2, 7, 0, 6, 13, 11, 5, 12,
    1, 9, 11, 10, 0, 8, 12, 4, 13, 3, 7, 15, 14, 5, 6, 2,
    4, 0, 5, 9, 7, 12, 2, 10, 14, 1, 3, 8, 11, 6, 15, 13,
)
_RMD_RR = (
    5, 14, 7, 0, 9, 2, 11, 4, 13, 6, 15, 8, 1, 10, 3, 12,
    6, 11, 3, 7, 0, 13, 5, 10, 14, 15, 8, 12, 4, 9, 1, 2,
    15, 5, 1, 3, 7, 14, 6, 9, 11, 8, 12, 2, 10, 0, 4, 13,
    8, 6, 4, 1, 3, 11, 15, 0, 5, 12, 2, 13, 9, 7, 10, 14,
    12, 15, 10, 4, 1, 5, 8, 7, 6, 2, 13, 14, 0, 3, 9, 11,
)
_RMD_SL = (
    11, 14, 15, 12, 5, 8, 7, 9, 11, 13, 14, 15, 6, 7, 9, 8,
    7, 6, 8, 13, 11, 9, 7, 15, 7, 12, 15, 9, 11, 7, 13, 12,
    11, 13, 6, 7, 14, 9, 13, 15, 14, 8, 13, 6, 5, 12, 7, 5,
    11, 12, 14, 15, 14, 15, 9, 8, 9, 14, 5, 6, 8, 6, 5, 12,
    9, 15, 5, 11, 6, 8, 13, 12, 5, 12, 13, 14, 11, 8, 5, 6,
)
_RMD_SR = (
    8, 9, 9, 11, 13, 15, 15, 5, 7, 7, 8, 11, 14, 14, 12, 6,
    9, 13, 15, 7, 12, 8, 9, 11, 7, 7, 12, 7, 6, 15, 13, 11,
    9, 7, 15, 11, 8, 6, 6, 14, 12, 13, 5, 14, 13, 13, 7, 5,
    15, 5, 8, 11, 14, 14, 6, 14, 6, 9, 12, 9, 12, 5, 15, 8,
    8, 5, 12, 9, 12, 5, 14, 6, 8, 13, 6, 5, 15, 13, 11, 11,
)
_RMD_KL = (0x00000000, 0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC, 0xA953FD4E)
_RMD_KR = (0x50A28BE6, 0x5C4DD124, 0x6D703EF3, 0x7A6D76E9, 0x00000000)


def _rmd_f(round_index: int, x: int, y: int, z: int) -> int:
    if round_index == 0:
        return x ^ y ^ z
    if round_index == 1:
        return (x & y) | (~x & 0xFFFFFFFF & z)
    if round_index == 2:
        return (x | (~y & 0xFFFFFFFF)) ^ z
    if round_index == 3:
        return (x & z) | (y & (~z & 0xFFFFFFFF))
    return x ^ (y | (~z & 0xFFFFFFFF))


def ripemd160_pure(data: bytes) -> bytes:
    """Pure-Python RIPEMD-160.

    Used when the local OpenSSL build does not expose RIPEMD-160 through
    hashlib (common with OpenSSL 3 and the legacy provider disabled).
    """
    state = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0]
    bit_length = (len(data) * 8) & 0xFFFFFFFFFFFFFFFF
    padded = data + b"\x80" + b"\x00" * ((55 - len(data)) % 64) + bit_length.to_bytes(8, "little")
    for offset in range(0, len(padded), 64):
        words = [int.from_bytes(padded[offset + 4 * i: offset + 4 * i + 4], "little") for i in range(16)]
        al, bl, cl, dl, el = state
        ar, br, cr, dr, er = state
        for j in range(80):
            rnd = j >> 4
            t = (_rol32((al + _rmd_f(rnd, bl, cl, dl) + words[_RMD_RL[j]] + _RMD_KL[rnd]) & 0xFFFFFFFF,
                        _RMD_SL[j]) + el) & 0xFFFFFFFF
            al, el, dl, cl, bl = el, dl, _rol32(cl, 10), bl, t
            t = (_rol32((ar + _rmd_f(4 - rnd, br, cr, dr) + words[_RMD_RR[j]] + _RMD_KR[rnd]) & 0xFFFFFFFF,
                        _RMD_SR[j]) + er) & 0xFFFFFFFF
            ar, er, dr, cr, br = er, dr, _rol32(cr, 10), br, t
        t = (state[1] + cl + dr) & 0xFFFFFFFF
        state[1] = (state[2] + dl + er) & 0xFFFFFFFF
        state[2] = (state[3] + el + ar) & 0xFFFFFFFF
        state[3] = (state[4] + al + br) & 0xFFFFFFFF
        state[4] = (state[0] + bl + cr) & 0xFFFFFFFF
        state[0] = t
    return b"".join(word.to_bytes(4, "little") for word in state)


def _hashlib_has_ripemd160() -> bool:
    try:
        hashlib.new("ripemd160", b"")
        return True
    except (ValueError, TypeError):
        return False


_HAVE_HASHLIB_RIPEMD160 = _hashlib_has_ripemd160()


def ripemd160(data: bytes) -> bytes:
    if _HAVE_HASHLIB_RIPEMD160:
        return hashlib.new("ripemd160", data).digest()
    return ripemd160_pure(data)


def hash160(data: bytes) -> bytes:
    """RIPEMD160(SHA256(data)): the hash behind OP_HASH160 and legacy addresses."""
    return ripemd160(sha256(data))


# ---------------------------------------------------------------------------
# Base58Check and Bech32 / Bech32m
# ---------------------------------------------------------------------------

_B58_ALPHABET = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def b58encode(data: bytes) -> str:
    number = int.from_bytes(data, "big")
    encoded = ""
    while number:
        number, remainder = divmod(number, 58)
        encoded = _B58_ALPHABET[remainder] + encoded
    leading_zeros = len(data) - len(data.lstrip(b"\x00"))
    return "1" * leading_zeros + encoded


def b58decode(text: str) -> bytes:
    number = 0
    for char in text:
        index = _B58_ALPHABET.find(char)
        if index < 0:
            raise HashlockError(f"invalid base58 character {char!r}")
        number = number * 58 + index
    body = number.to_bytes((number.bit_length() + 7) // 8, "big")
    leading_ones = len(text) - len(text.lstrip("1"))
    return b"\x00" * leading_ones + body


def b58check_encode(version: int, payload: bytes) -> str:
    data = bytes([version]) + payload
    return b58encode(data + hash256(data)[:4])


def b58check_decode(text: str) -> Tuple[int, bytes]:
    raw = b58decode(text.strip())
    if len(raw) < 5 or hash256(raw[:-4])[:4] != raw[-4:]:
        raise HashlockError("base58check checksum mismatch (typo or wrong format?)")
    return raw[0], raw[1:-4]


_BECH32_CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"
_BECH32_CONST = 1
_BECH32M_CONST = 0x2BC830A3


def _bech32_polymod(values: Sequence[int]) -> int:
    generator = (0x3B6A57B2, 0x26508E6D, 0x1EA119FA, 0x3D4233DD, 0x2A1462B3)
    checksum = 1
    for value in values:
        top = checksum >> 25
        checksum = ((checksum & 0x1FFFFFF) << 5) ^ value
        for i in range(5):
            if (top >> i) & 1:
                checksum ^= generator[i]
    return checksum


def _bech32_hrp_expand(hrp: str) -> List[int]:
    return [ord(c) >> 5 for c in hrp] + [0] + [ord(c) & 31 for c in hrp]


def _convert_bits(data: Sequence[int], from_bits: int, to_bits: int, pad: bool) -> Optional[List[int]]:
    accumulator = 0
    bits = 0
    result: List[int] = []
    max_value = (1 << to_bits) - 1
    for value in data:
        if value < 0 or value >> from_bits:
            return None
        accumulator = (accumulator << from_bits) | value
        bits += from_bits
        while bits >= to_bits:
            bits -= to_bits
            result.append((accumulator >> bits) & max_value)
    if pad:
        if bits:
            result.append((accumulator << (to_bits - bits)) & max_value)
    elif bits >= from_bits or ((accumulator << (to_bits - bits)) & max_value):
        return None
    return result


def segwit_encode(hrp: str, witness_version: int, program: bytes) -> str:
    """Encode a segwit address (BIP 173 for v0, BIP 350 for v1+)."""
    const = _BECH32_CONST if witness_version == 0 else _BECH32M_CONST
    data = [witness_version] + (_convert_bits(program, 8, 5, True) or [])
    polymod = _bech32_polymod(_bech32_hrp_expand(hrp) + data + [0] * 6) ^ const
    checksum = [(polymod >> (5 * (5 - i))) & 31 for i in range(6)]
    return hrp + "1" + "".join(_BECH32_CHARSET[d] for d in data + checksum)


def segwit_decode(address: str) -> Tuple[str, int, bytes]:
    """Decode a segwit address into (hrp, witness_version, program)."""
    if address.lower() != address and address.upper() != address:
        raise HashlockError("mixed-case bech32 address")
    address = address.lower()
    separator = address.rfind("1")
    if separator < 1 or separator + 7 > len(address):
        raise HashlockError("not a bech32 address")
    hrp, data_part = address[:separator], address[separator + 1:]
    if any(c not in _BECH32_CHARSET for c in data_part):
        raise HashlockError("invalid bech32 character")
    data = [_BECH32_CHARSET.find(c) for c in data_part]
    const = _bech32_polymod(_bech32_hrp_expand(hrp) + data)
    witness_version = data[0]
    expected = _BECH32_CONST if witness_version == 0 else _BECH32M_CONST
    if const != expected:
        raise HashlockError("bech32 checksum mismatch (typo?)")
    program = _convert_bits(data[1:-6], 5, 8, False)
    if program is None or not 2 <= len(program) <= 40 or witness_version > 16:
        raise HashlockError("invalid segwit program")
    return hrp, witness_version, bytes(program)


# ---------------------------------------------------------------------------
# secp256k1 (pure Python; used for key generation, signing fallback and
# always for local verification)
# ---------------------------------------------------------------------------

_P = 2**256 - 2**32 - 977
_N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
_GX = 0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798
_GY = 0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8

_JacobianPoint = Optional[Tuple[int, int, int]]
_AffinePoint = Tuple[int, int]

_coincurve: Any = None
try:  # Optional constant-time backend (libsecp256k1).
    import coincurve as _coincurve_module  # type: ignore
    _coincurve = _coincurve_module
except Exception:  # pragma: no cover - depends on the environment
    pass


def _jac_double(point: _JacobianPoint) -> _JacobianPoint:
    if point is None:
        return None
    x, y, z = point
    if y == 0:
        return None
    yy = y * y % _P
    s = 4 * x * yy % _P
    m = 3 * x * x % _P
    nx = (m * m - 2 * s) % _P
    ny = (m * (s - nx) - 8 * yy * yy) % _P
    nz = 2 * y * z % _P
    return nx, ny, nz


def _jac_add(p: _JacobianPoint, q: _JacobianPoint) -> _JacobianPoint:
    if p is None:
        return q
    if q is None:
        return p
    x1, y1, z1 = p
    x2, y2, z2 = q
    z1z1 = z1 * z1 % _P
    z2z2 = z2 * z2 % _P
    u1 = x1 * z2z2 % _P
    u2 = x2 * z1z1 % _P
    s1 = y1 * z2 * z2z2 % _P
    s2 = y2 * z1 * z1z1 % _P
    if u1 == u2:
        return _jac_double(p) if s1 == s2 else None
    h = (u2 - u1) % _P
    r = (s2 - s1) % _P
    hh = h * h % _P
    hhh = h * hh % _P
    v = u1 * hh % _P
    nx = (r * r - hhh - 2 * v) % _P
    ny = (r * (v - nx) - s1 * hhh) % _P
    nz = h * z1 * z2 % _P
    return nx, ny, nz


def _jac_mul(point: _JacobianPoint, scalar: int) -> _JacobianPoint:
    result: _JacobianPoint = None
    addend = point
    while scalar:
        if scalar & 1:
            result = _jac_add(result, addend)
        addend = _jac_double(addend)
        scalar >>= 1
    return result


def _to_affine(point: _JacobianPoint) -> Optional[_AffinePoint]:
    if point is None:
        return None
    x, y, z = point
    z_inv = pow(z, -1, _P)
    z_inv2 = z_inv * z_inv % _P
    return x * z_inv2 % _P, y * z_inv2 * z_inv % _P


_G: _JacobianPoint = (_GX, _GY, 1)


def seckey_is_valid(seckey: bytes) -> bool:
    return len(seckey) == 32 and 0 < int.from_bytes(seckey, "big") < _N


def generate_seckey() -> bytes:
    while True:
        candidate = secrets.token_bytes(32)
        if seckey_is_valid(candidate):
            return candidate


def pubkey_from_seckey(seckey: bytes, compressed: bool = True) -> bytes:
    if not seckey_is_valid(seckey):
        raise HashlockError("private key out of range")
    if _coincurve is not None:
        return _coincurve.PrivateKey(seckey).public_key.format(compressed=compressed)
    point = _to_affine(_jac_mul(_G, int.from_bytes(seckey, "big")))
    assert point is not None
    return serialize_pubkey(point, compressed)


def serialize_pubkey(point: _AffinePoint, compressed: bool = True) -> bytes:
    x, y = point
    if compressed:
        return bytes([2 + (y & 1)]) + x.to_bytes(32, "big")
    return b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")


def parse_pubkey(pubkey: bytes) -> _AffinePoint:
    """Parse a compressed or uncompressed secp256k1 public key."""
    if len(pubkey) == 33 and pubkey[0] in (2, 3):
        x = int.from_bytes(pubkey[1:], "big")
        if x >= _P:
            raise HashlockError("invalid public key: x out of range")
        y_squared = (pow(x, 3, _P) + 7) % _P
        y = pow(y_squared, (_P + 1) // 4, _P)
        if y * y % _P != y_squared:
            raise HashlockError("invalid public key: not on the secp256k1 curve")
        if (y & 1) != (pubkey[0] & 1):
            y = _P - y
        return x, y
    if len(pubkey) == 65 and pubkey[0] == 4:
        x = int.from_bytes(pubkey[1:33], "big")
        y = int.from_bytes(pubkey[33:], "big")
        if x >= _P or y >= _P or (y * y - pow(x, 3, _P) - 7) % _P != 0:
            raise HashlockError("invalid public key: not on the secp256k1 curve")
        return x, y
    raise HashlockError("public key must be 33 bytes (02/03 prefix) or 65 bytes (04 prefix)")


def looks_like_pubkey(data: bytes) -> bool:
    """Cheap structural test used by the UTXO auditor."""
    return (len(data) == 33 and data[0] in (2, 3)) or (len(data) == 65 and data[0] == 4)


def _rfc6979_nonces(seckey: int, digest: bytes) -> Iterator[int]:
    """Deterministic ECDSA nonces (RFC 6979, HMAC-SHA256)."""
    key_bytes = seckey.to_bytes(32, "big")
    msg_bytes = (int.from_bytes(digest, "big") % _N).to_bytes(32, "big")
    v = b"\x01" * 32
    k = b"\x00" * 32
    k = hmac.new(k, v + b"\x00" + key_bytes + msg_bytes, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    k = hmac.new(k, v + b"\x01" + key_bytes + msg_bytes, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    while True:
        v = hmac.new(k, v, hashlib.sha256).digest()
        candidate = int.from_bytes(v, "big")
        if 0 < candidate < _N:
            yield candidate
        k = hmac.new(k, v + b"\x00", hashlib.sha256).digest()
        v = hmac.new(k, v, hashlib.sha256).digest()


def der_encode_signature(r: int, s: int) -> bytes:
    def encode_int(value: int) -> bytes:
        raw = value.to_bytes((value.bit_length() + 7) // 8 or 1, "big")
        if raw[0] & 0x80:
            raw = b"\x00" + raw
        return b"\x02" + bytes([len(raw)]) + raw

    body = encode_int(r) + encode_int(s)
    return b"\x30" + bytes([len(body)]) + body


def der_decode_signature(der: bytes) -> Tuple[int, int]:
    """Strict DER (BIP 66) signature parser, without the sighash byte."""
    def fail() -> HashlockError:
        return HashlockError("signature is not strict DER (BIP 66)")

    if len(der) < 8 or len(der) > 72 or der[0] != 0x30 or der[1] != len(der) - 2:
        raise fail()
    if der[2] != 0x02:
        raise fail()
    r_len = der[3]
    if r_len == 0 or 5 + r_len >= len(der):
        raise fail()
    r_bytes = der[4:4 + r_len]
    if der[4 + r_len] != 0x02:
        raise fail()
    s_len = der[5 + r_len]
    if s_len == 0 or 6 + r_len + s_len != len(der):
        raise fail()
    s_bytes = der[6 + r_len:]
    for part in (r_bytes, s_bytes):
        if part[0] & 0x80:
            raise fail()
        if len(part) > 1 and part[0] == 0 and not part[1] & 0x80:
            raise fail()
    return int.from_bytes(r_bytes, "big"), int.from_bytes(s_bytes, "big")


def ecdsa_verify(pubkey: bytes, digest: bytes, r: int, s: int) -> bool:
    if not (0 < r < _N and 0 < s < _N):
        return False
    try:
        x, y = parse_pubkey(pubkey)
    except HashlockError:
        return False
    z = int.from_bytes(digest, "big")
    w = pow(s, -1, _N)
    point = _to_affine(_jac_add(_jac_mul(_G, z * w % _N), _jac_mul((x, y, 1), r * w % _N)))
    return point is not None and point[0] % _N == r


def ecdsa_sign(seckey: bytes, digest: bytes, force_pure_python: bool = False) -> bytes:
    """Sign a 32-byte digest. Returns a DER signature with low S (BIP 62 / BIP 146)."""
    if not seckey_is_valid(seckey):
        raise HashlockError("private key out of range")
    if len(digest) != 32:
        raise HashlockError("digest must be 32 bytes")
    if _coincurve is not None and not force_pure_python:
        # libsecp256k1: constant-time, RFC 6979 nonces, low S by construction.
        return _coincurve.PrivateKey(seckey).sign(digest, hasher=None)
    d = int.from_bytes(seckey, "big")
    z = int.from_bytes(digest, "big")
    for k in _rfc6979_nonces(d, digest):
        point = _to_affine(_jac_mul(_G, k))
        assert point is not None
        r = point[0] % _N
        if r == 0:
            continue
        s = pow(k, -1, _N) * (z + r * d) % _N
        if s == 0:
            continue
        if s > _N // 2:
            s = _N - s
        return der_encode_signature(r, s)
    raise AssertionError("unreachable")  # pragma: no cover


def signing_backend() -> str:
    return "coincurve (libsecp256k1)" if _coincurve is not None else "pure Python (not constant-time)"


# ---------------------------------------------------------------------------
# Keys and addresses
# ---------------------------------------------------------------------------

def wif_encode(network: Network, seckey: bytes, compressed: bool = True) -> str:
    return b58check_encode(network.wif_version, seckey + (b"\x01" if compressed else b""))


def wif_decode(wif: str) -> Tuple[int, bytes, bool]:
    """Return (version byte, 32-byte private key, compressed flag)."""
    version, payload = b58check_decode(wif)
    if len(payload) == 33 and payload[-1] == 1:
        seckey, compressed = payload[:32], True
    elif len(payload) == 32:
        seckey, compressed = payload, False
    else:
        raise HashlockError("not a WIF private key")
    if not seckey_is_valid(seckey):
        raise HashlockError("WIF private key out of range")
    return version, seckey, compressed


def p2pkh_address(network: Network, pubkey_hash: bytes) -> str:
    return b58check_encode(network.p2pkh_version, pubkey_hash)


def p2sh_address(network: Network, script_hash: bytes) -> str:
    return b58check_encode(network.p2sh_version, script_hash)


def pubkey_hash_from_address(network: Network, address: str) -> bytes:
    """Extract HASH160(pubkey) from a P2PKH (base58) or P2WPKH (bech32) address."""
    address = address.strip()
    if address.lower().startswith(network.bech32_hrp + "1"):
        hrp, version, program = segwit_decode(address)
        if hrp != network.bech32_hrp:
            raise HashlockError(f"address is for a different network (hrp {hrp!r})")
        if version != 0 or len(program) != 20:
            raise HashlockError("only P2WPKH (witness v0, 20-byte) bech32 addresses carry a public key hash")
        return program
    version, payload = b58check_decode(address)
    if len(payload) != 20:
        raise HashlockError("not a valid base58 address")
    if version == network.p2sh_version and version != network.p2pkh_version:
        raise HashlockError("this is a P2SH (script) address; a P2PKH or P2WPKH address is required")
    if version != network.p2pkh_version:
        raise HashlockError(
            f"address version byte {version} does not match {network.name} P2PKH ({network.p2pkh_version})")
    return payload


# ---------------------------------------------------------------------------
# Script helpers
# ---------------------------------------------------------------------------

def push_data(data: bytes) -> bytes:
    """Minimal push of raw bytes (the tool never needs OP_1..OP_16 style pushes)."""
    length = len(data)
    if length < OP_PUSHDATA1:
        return bytes([length]) + data
    if length <= 0xFF:
        return bytes([OP_PUSHDATA1, length]) + data
    if length <= 0xFFFF:
        return bytes([OP_PUSHDATA2]) + length.to_bytes(2, "little") + data
    return bytes([OP_PUSHDATA4]) + length.to_bytes(4, "little") + data


def iter_script(script: bytes) -> Iterator[Tuple[int, Optional[bytes]]]:
    """Yield (opcode, pushed data or None). Raises HashlockError on truncation."""
    position = 0
    size = len(script)
    while position < size:
        opcode = script[position]
        position += 1
        if opcode > OP_PUSHDATA4:
            yield opcode, None
            continue
        if opcode < OP_PUSHDATA1:
            length = opcode
        else:
            width = {OP_PUSHDATA1: 1, OP_PUSHDATA2: 2, OP_PUSHDATA4: 4}[opcode]
            if position + width > size:
                raise HashlockError("truncated script (push length)")
            length = int.from_bytes(script[position:position + width], "little")
            position += width
        if position + length > size:
            raise HashlockError("truncated script (push data)")
        yield opcode, script[position:position + length]
        position += length


def script_pushes(script: bytes) -> Optional[List[bytes]]:
    """Return the pushed items of a push-only script, or None if it is not push-only."""
    items: List[bytes] = []
    try:
        for opcode, data in iter_script(script):
            if data is None:
                return None
            items.append(data)
    except HashlockError:
        return None
    return items


def script_asm(script: bytes) -> str:
    """Human-readable script, in the style of `decodescript`."""
    parts: List[str] = []
    try:
        for opcode, data in iter_script(script):
            if data is not None:
                parts.append(data.hex() if data else "0")
            elif OP_1 <= opcode <= OP_16:
                parts.append(str(opcode - OP_1 + 1))
            else:
                parts.append(_OPCODE_NAMES.get(opcode, f"OP_UNKNOWN_{opcode:02x}"))
    except HashlockError:
        parts.append("[error]")
    return " ".join(parts)


def build_redeem_script(commitments: Sequence[bytes], pubkey_hash: bytes) -> bytes:
    """N hashlock clauses followed by a standard P2PKH tail."""
    if not 1 <= len(commitments) <= MAX_NUM_SECRETS:
        raise HashlockError(f"number of secrets must be between 1 and {MAX_NUM_SECRETS}")
    if any(len(c) != 20 for c in commitments) or len(pubkey_hash) != 20:
        raise HashlockError("commitments and public key hash must be 20 bytes each")
    script = b""
    for commitment in commitments:
        script += bytes([OP_HASH160]) + push_data(commitment) + bytes([OP_EQUALVERIFY])
    script += bytes([OP_DUP, OP_HASH160]) + push_data(pubkey_hash) + bytes([OP_EQUALVERIFY, OP_CHECKSIG])
    assert len(script) <= MAX_SCRIPT_ELEMENT_SIZE
    return script


def parse_redeem_script(script: bytes) -> Tuple[List[bytes], bytes]:
    """Strictly match the hashlock template. Returns (commitments, pubkey_hash)."""
    error = HashlockError("script does not match the simple hashlock template")
    if len(script) < HASHLOCK_CLAUSE_SIZE + P2PKH_TAIL_SIZE or len(script) > MAX_SCRIPT_ELEMENT_SIZE:
        raise error
    if (len(script) - P2PKH_TAIL_SIZE) % HASHLOCK_CLAUSE_SIZE:
        raise error
    count = (len(script) - P2PKH_TAIL_SIZE) // HASHLOCK_CLAUSE_SIZE
    commitments: List[bytes] = []
    for i in range(count):
        clause = script[i * HASHLOCK_CLAUSE_SIZE:(i + 1) * HASHLOCK_CLAUSE_SIZE]
        if clause[0] != OP_HASH160 or clause[1] != 20 or clause[22] != OP_EQUALVERIFY:
            raise error
        commitments.append(clause[2:22])
    tail = script[count * HASHLOCK_CLAUSE_SIZE:]
    if (tail[0] != OP_DUP or tail[1] != OP_HASH160 or tail[2] != 20
            or tail[23] != OP_EQUALVERIFY or tail[24] != OP_CHECKSIG):
        raise error
    return commitments, tail[3:23]


def p2sh_script_pubkey(script_hash: bytes) -> bytes:
    return bytes([OP_HASH160]) + push_data(script_hash) + bytes([OP_EQUAL])


def script_to_address(script_pubkey: bytes, network: Network) -> str:
    """Best-effort address for display purposes."""
    size = len(script_pubkey)
    if size == 25 and script_pubkey[:3] == b"\x76\xa9\x14" and script_pubkey[23:] == b"\x88\xac":
        return p2pkh_address(network, script_pubkey[3:23])
    if size == 23 and script_pubkey[:2] == b"\xa9\x14" and script_pubkey[22] == OP_EQUAL:
        return p2sh_address(network, script_pubkey[2:22])
    if 4 <= size <= 42 and script_pubkey[1] == size - 2 and (
            script_pubkey[0] == 0 or OP_1 <= script_pubkey[0] <= OP_16):
        version = 0 if script_pubkey[0] == 0 else script_pubkey[0] - OP_1 + 1
        return segwit_encode(network.bech32_hrp, version, script_pubkey[2:])
    if size and script_pubkey[0] == OP_RETURN:
        return "(OP_RETURN data output)"
    return "(no address: non-standard script)"


def estimate_script_sig_size(num_secrets: int, pubkey_size: int = 33) -> int:
    """Upper bound for the P2SH scriptSig of a hashlock spend."""
    redeem_size = num_secrets * HASHLOCK_CLAUSE_SIZE + P2PKH_TAIL_SIZE
    signature_push = 1 + 73          # worst-case DER signature plus sighash byte
    pubkey_push = 1 + pubkey_size
    secret_pushes = num_secrets * (1 + SECRET_SIZE)
    return signature_push + pubkey_push + secret_pushes + len(push_data(b"\x00" * redeem_size))


# ---------------------------------------------------------------------------
# Transactions
# ---------------------------------------------------------------------------

@dataclass
class TxIn:
    prev_txid: bytes            # internal byte order (as serialized)
    prev_index: int
    script_sig: bytes
    sequence: int
    witness: List[bytes] = field(default_factory=list)

    @property
    def outpoint(self) -> str:
        return f"{self.prev_txid[::-1].hex()}:{self.prev_index}"

    @property
    def is_coinbase(self) -> bool:
        return self.prev_txid == b"\x00" * 32 and self.prev_index == 0xFFFFFFFF


@dataclass
class TxOut:
    value: int
    script_pubkey: bytes


@dataclass
class Tx:
    version: int
    vin: List[TxIn]
    vout: List[TxOut]
    locktime: int

    def has_witness(self) -> bool:
        return any(txin.witness for txin in self.vin)

    def serialize(self, include_witness: bool = True) -> bytes:
        use_witness = include_witness and self.has_witness()
        out = self.version.to_bytes(4, "little")
        if use_witness:
            out += b"\x00\x01"
        out += _ser_compact_size(len(self.vin))
        for txin in self.vin:
            out += txin.prev_txid + txin.prev_index.to_bytes(4, "little")
            out += _ser_compact_size(len(txin.script_sig)) + txin.script_sig
            out += txin.sequence.to_bytes(4, "little")
        out += _ser_compact_size(len(self.vout))
        for txout in self.vout:
            out += txout.value.to_bytes(8, "little")
            out += _ser_compact_size(len(txout.script_pubkey)) + txout.script_pubkey
        if use_witness:
            for txin in self.vin:
                out += _ser_compact_size(len(txin.witness))
                for item in txin.witness:
                    out += _ser_compact_size(len(item)) + item
        out += self.locktime.to_bytes(4, "little")
        return out

    def txid(self) -> str:
        return hash256(self.serialize(include_witness=False))[::-1].hex()

    def vsize(self) -> int:
        base = len(self.serialize(include_witness=False))
        total = len(self.serialize(include_witness=True))
        return (base * 3 + total + 3) // 4


def _ser_compact_size(value: int) -> bytes:
    if value < 0xFD:
        return bytes([value])
    if value <= 0xFFFF:
        return b"\xfd" + value.to_bytes(2, "little")
    if value <= 0xFFFFFFFF:
        return b"\xfe" + value.to_bytes(4, "little")
    return b"\xff" + value.to_bytes(8, "little")


class _Reader:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.position = 0

    def read(self, count: int) -> bytes:
        if count < 0 or self.position + count > len(self.data):
            raise HashlockError("transaction is truncated or malformed")
        chunk = self.data[self.position:self.position + count]
        self.position += count
        return chunk

    def uint(self, width: int) -> int:
        return int.from_bytes(self.read(width), "little")

    def compact_size(self) -> int:
        first = self.uint(1)
        if first < 0xFD:
            return first
        return self.uint({0xFD: 2, 0xFE: 4, 0xFF: 8}[first])

    def var_bytes(self) -> bytes:
        return self.read(self.compact_size())

    def remaining(self) -> int:
        return len(self.data) - self.position


def parse_tx(raw: bytes) -> Tx:
    """Parse a transaction in legacy or BIP 144 (segwit) serialization."""
    reader = _Reader(raw)
    version = reader.uint(4)
    segwit = False
    count = reader.compact_size()
    if count == 0:
        if reader.uint(1) != 1:
            raise HashlockError("transaction has no inputs (or an unknown serialization flag)")
        segwit = True
        count = reader.compact_size()
    vin = []
    for _ in range(count):
        prev_txid = reader.read(32)
        prev_index = reader.uint(4)
        script_sig = reader.var_bytes()
        sequence = reader.uint(4)
        vin.append(TxIn(prev_txid, prev_index, script_sig, sequence))
    vout = []
    for _ in range(reader.compact_size()):
        value = reader.uint(8)
        vout.append(TxOut(value, reader.var_bytes()))
    if segwit:
        for txin in vin:
            txin.witness = [reader.var_bytes() for _ in range(reader.compact_size())]
    locktime = reader.uint(4)
    if reader.remaining():
        raise HashlockError("unexpected trailing bytes after the transaction")
    if not vin:
        raise HashlockError("transaction has no inputs")
    return Tx(version, vin, vout, locktime)


def legacy_sighash_all(tx: Tx, input_index: int, script_code: bytes) -> bytes:
    """Legacy (pre-segwit) signature hash for SIGHASH_ALL.

    `script_code` is the script being executed: the redeem script for P2SH,
    or the scriptPubKey for a bare output. The hashlock template contains no
    OP_CODESEPARATOR and no signature push, so nothing needs to be removed.
    """
    if not 0 <= input_index < len(tx.vin):
        raise HashlockError(f"input index {input_index} out of range (transaction has {len(tx.vin)} inputs)")
    if OP_CODESEPARATOR in [op for op, data in iter_script(script_code) if data is None]:
        raise HashlockError("script_code contains OP_CODESEPARATOR, which this tool does not support")
    out = tx.version.to_bytes(4, "little")
    out += _ser_compact_size(len(tx.vin))
    for index, txin in enumerate(tx.vin):
        script = script_code if index == input_index else b""
        out += txin.prev_txid + txin.prev_index.to_bytes(4, "little")
        out += _ser_compact_size(len(script)) + script
        out += txin.sequence.to_bytes(4, "little")
    out += _ser_compact_size(len(tx.vout))
    for txout in tx.vout:
        out += txout.value.to_bytes(8, "little")
        out += _ser_compact_size(len(txout.script_pubkey)) + txout.script_pubkey
    out += tx.locktime.to_bytes(4, "little")
    out += SIGHASH_ALL.to_bytes(4, "little")
    return hash256(out)


# ---------------------------------------------------------------------------
# The hashlock itself
# ---------------------------------------------------------------------------

@dataclass
class Hashlock:
    network: Network
    commitments: List[bytes]
    pubkey_hash: bytes
    secrets: List[bytes] = field(default_factory=list)   # SENSITIVE
    seckey: Optional[bytes] = None                        # SENSITIVE
    seckey_compressed: bool = True
    pubkey: Optional[bytes] = None                        # keep private until spend
    created_utc: str = ""

    @property
    def redeem_script(self) -> bytes:
        return build_redeem_script(self.commitments, self.pubkey_hash)

    @property
    def script_hash(self) -> bytes:
        return hash160(self.redeem_script)

    @property
    def address(self) -> str:
        return p2sh_address(self.network, self.script_hash)

    @property
    def script_pubkey(self) -> bytes:
        return p2sh_script_pubkey(self.script_hash)

    def check_consistency(self) -> None:
        """Raise if stored secrets or keys do not match the public commitments."""
        if self.secrets:
            if len(self.secrets) != len(self.commitments):
                raise HashlockError("lock data is inconsistent: secret count does not match commitment count")
            for index, (secret, commitment) in enumerate(zip(self.secrets, self.commitments), start=1):
                if hash160(secret) != commitment:
                    raise HashlockError(f"lock data is inconsistent: secret {index} does not match its commitment")
        if self.seckey is not None:
            derived = pubkey_from_seckey(self.seckey, self.seckey_compressed)
            if self.pubkey is not None and self.pubkey != derived:
                raise HashlockError("lock data is inconsistent: stored public key does not match the private key")
            self.pubkey = derived
        if self.pubkey is not None and hash160(self.pubkey) != self.pubkey_hash:
            raise HashlockError("lock data is inconsistent: public key does not match the public key hash")

    def to_json(self) -> Dict[str, Any]:
        sensitive: Dict[str, Any] = {
            "WARNING": "Anyone holding these secrets AND the private key can spend. Keep offline. Never reuse.",
            "secrets": [s.hex() for s in self.secrets],
        }
        if self.seckey is not None:
            sensitive["private_key_wif"] = wif_encode(self.network, self.seckey, self.seckey_compressed)
        if self.pubkey is not None:
            sensitive["public_key"] = self.pubkey.hex()
        redeem = self.redeem_script
        return {
            "format": LOCK_FILE_FORMAT,
            "version": LOCK_FILE_VERSION,
            "tool_version": __version__,
            "network": self.network.name,
            "created_utc": self.created_utc,
            "num_secrets": len(self.commitments),
            "commitments": [c.hex() for c in self.commitments],
            "pubkey_hash": self.pubkey_hash.hex(),
            "redeem_script_hex": redeem.hex(),
            "redeem_script_asm": script_asm(redeem),
            "p2sh_address": self.address,
            "p2sh_script_pubkey_hex": self.script_pubkey.hex(),
            "bare_script_pubkey_hex": redeem.hex(),
            "SENSITIVE": sensitive,
        }

    @classmethod
    def from_json(cls, data: Dict[str, Any]) -> "Hashlock":
        try:
            if data.get("format") != LOCK_FILE_FORMAT:
                raise HashlockError("not a simple hashlock lock file (unexpected 'format')")
            if int(data.get("version", 0)) != LOCK_FILE_VERSION:
                raise HashlockError(f"unsupported lock file version {data.get('version')!r}")
            network = get_network(str(data["network"]))
            commitments = [bytes.fromhex(str(c)) for c in data["commitments"]]
            pubkey_hash = bytes.fromhex(str(data["pubkey_hash"]))
            sensitive = data.get("SENSITIVE") or {}
            lock = cls(network, commitments, pubkey_hash, created_utc=str(data.get("created_utc", "")))
            lock.secrets = [bytes.fromhex(str(s)) for s in sensitive.get("secrets", [])]
            wif = sensitive.get("private_key_wif")
            if wif:
                lock.seckey, lock.seckey_compressed = decode_wif_for_network(str(wif), network)
            pubkey_hex = sensitive.get("public_key")
            if pubkey_hex:
                lock.pubkey = bytes.fromhex(str(pubkey_hex))
            redeem = lock.redeem_script
        except (KeyError, ValueError, TypeError, AttributeError) as exc:
            raise HashlockError(f"malformed lock file: {exc}") from None
        stored_script = data.get("redeem_script_hex")
        if stored_script and str(stored_script).lower() != redeem.hex():
            raise HashlockError("lock file is inconsistent: redeem_script_hex does not match the commitments")
        stored_address = data.get("p2sh_address")
        if stored_address and stored_address != lock.address:
            raise HashlockError("lock file is inconsistent: p2sh_address does not match the redeem script")
        lock.check_consistency()
        return lock


def get_network(name: str) -> Network:
    try:
        return NETWORKS[name]
    except KeyError:
        raise HashlockError(f"unknown network {name!r} (choose from {', '.join(NETWORKS)})") from None


def decode_wif_for_network(wif: str, network: Network) -> Tuple[bytes, bool]:
    version, seckey, compressed = wif_decode(wif)
    if version != network.wif_version:
        raise HashlockError(
            f"WIF version byte {version} does not match {network.name} ({network.wif_version}): wrong network?")
    return seckey, compressed


def create_hashlock(network: Network, num_secrets: int, pubkey_hash: Optional[bytes] = None,
                    pubkey: Optional[bytes] = None) -> Hashlock:
    """Generate fresh secrets (and a fresh key unless a key hash or key is supplied)."""
    if not 1 <= num_secrets <= MAX_NUM_SECRETS:
        raise HashlockError(
            f"--num-secrets must be between 1 and {MAX_NUM_SECRETS} "
            f"(a P2SH redeem script is limited to {MAX_SCRIPT_ELEMENT_SIZE} bytes)")
    lock_secrets = [secrets.token_bytes(SECRET_SIZE) for _ in range(num_secrets)]
    if len(set(lock_secrets)) != num_secrets:  # pragma: no cover - would indicate a broken RNG
        raise HashlockError("random number generator returned duplicate secrets; aborting")
    seckey = None
    if pubkey is not None:
        parse_pubkey(pubkey)
        pubkey_hash = hash160(pubkey)
    elif pubkey_hash is None:
        seckey = generate_seckey()
        pubkey = pubkey_from_seckey(seckey, compressed=True)
        pubkey_hash = hash160(pubkey)
    lock = Hashlock(
        network=network,
        commitments=[hash160(s) for s in lock_secrets],
        pubkey_hash=pubkey_hash,
        secrets=lock_secrets,
        seckey=seckey,
        pubkey=pubkey,
        created_utc=datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    )
    lock.check_consistency()
    return lock


def build_script_sig(lock: Hashlock, signature: bytes, pubkey: bytes, bare: bool = False) -> bytes:
    """scriptSig = <sig> <pubkey> <secret_N> ... <secret_1> [<redeemScript>].

    Secrets are pushed in reverse order so that secret_1 is on top of the
    stack when the first OP_HASH160 clause executes.
    """
    script = push_data(signature) + push_data(pubkey)
    for secret in reversed(lock.secrets):
        script += push_data(secret)
    if not bare:
        script += push_data(lock.redeem_script)
    return script


class VerifyError(Exception):
    """Local script verification failed."""


def _run_template_script(script: bytes, stack: List[bytes], checksig: Callable[[bytes, bytes], bool]) -> None:
    """Minimal Script interpreter covering exactly the opcodes of the template."""
    for opcode, data in iter_script(script):
        if data is not None:
            stack.append(data)
        elif opcode == OP_DUP:
            if not stack:
                raise VerifyError("OP_DUP on an empty stack")
            stack.append(stack[-1])
        elif opcode == OP_HASH160:
            if not stack:
                raise VerifyError("OP_HASH160 on an empty stack")
            stack.append(hash160(stack.pop()))
        elif opcode == OP_EQUALVERIFY:
            if len(stack) < 2:
                raise VerifyError("OP_EQUALVERIFY needs two stack items")
            if stack.pop() != stack.pop():
                raise VerifyError("OP_EQUALVERIFY failed (wrong secret, wrong order, or wrong public key)")
        elif opcode == OP_CHECKSIG:
            if len(stack) < 2:
                raise VerifyError("OP_CHECKSIG needs two stack items")
            pubkey = stack.pop()
            signature = stack.pop()
            stack.append(b"\x01" if checksig(signature, pubkey) else b"")
        else:
            raise VerifyError(f"opcode 0x{opcode:02x} is not part of the hashlock template")


def verify_hashlock_input(tx: Tx, input_index: int, lock: Hashlock, bare: bool = False) -> None:
    """Evaluate scriptSig + redeem script locally. Raises VerifyError on failure.

    This mirrors what a node checks for this specific template, including the
    relay-policy rules that matter here (push-only scriptSig, strict DER,
    low S, SIGHASH_ALL, clean stack).
    """
    redeem = lock.redeem_script
    script_sig = tx.vin[input_index].script_sig
    if len(script_sig) > MAX_STANDARD_SCRIPTSIG_SIZE:
        raise VerifyError("scriptSig exceeds the standard relay limit of 1650 bytes")
    stack = script_pushes(script_sig)
    if stack is None:
        raise VerifyError("scriptSig is not push-only")
    if not bare:
        if not stack or stack.pop() != redeem:
            raise VerifyError("last scriptSig item is not the expected redeem script")
        if hash160(redeem) != lock.script_hash:
            raise VerifyError("redeem script does not hash to the locked script hash")

    def checksig(signature: bytes, pubkey: bytes) -> bool:
        if not signature or signature[-1] != SIGHASH_ALL:
            raise VerifyError("signature does not use SIGHASH_ALL")
        try:
            r, s = der_decode_signature(signature[:-1])
        except HashlockError as exc:
            raise VerifyError(str(exc)) from None
        if s > _N // 2:
            raise VerifyError("signature has a high S value (non-standard)")
        digest = legacy_sighash_all(tx, input_index, redeem)
        return ecdsa_verify(pubkey, digest, r, s)

    _run_template_script(redeem, stack, checksig)
    if stack != [b"\x01"]:
        raise VerifyError("script did not finish with a single TRUE on the stack (bad signature?)")


# ---------------------------------------------------------------------------
# CLI helpers
# ---------------------------------------------------------------------------

WARNING_LOCK = """\
IMPORTANT: READ BEFORE FUNDING THIS ADDRESS
  1. ONE-TIME USE. Fund this address once and spend it once, sweeping the whole
     balance in a single transaction. The spend reveals every secret and the
     public key. Anything left on this address, or sent to it later, is then
     protected by nothing but an already-exposed ECDSA key.
  2. MEMPOOL VISIBILITY. From broadcast until confirmation, the secrets and the
     public key are visible to the entire network. An attacker who can derive
     the private key inside that window (an "on-spend" quantum attack) can
     re-sign a competing transaction with the same secrets. This tool does NOT
     prevent that. For large amounts, hand the signed transaction directly to
     a miner you trust instead of broadcasting it.
  3. HYBRID, NOT A POST-QUANTUM SIGNATURE. At rest the coins are guarded by
     hash preimages (HASH160) AND ECDSA. This is not a NIST-level post-quantum
     scheme like Fireblocks PQB or StarkWare QSB. See pqb_adapter_notes.md.
  4. BACK UP THE LOCK FILE OFFLINE. Losing any single secret or the private
     key makes the coins permanently unspendable. Extra secrets add custody
     separation, not extra bits of security.
"""

WARNING_SPEND = """\
BEFORE YOU BROADCAST
  * Check every output above. SIGHASH_ALL commits to all of them.
  * Broadcasting publishes all secrets and the public key. This lock is now
    single-use: never fund {address} again.
  * Until the transaction confirms, an attacker able to derive the private key
    from the revealed public key could race it. Keep it non-replaceable, use a
    fee that confirms in the next block, or give the raw transaction directly
    to a trusted miner.
  * Send the proceeds to a fresh, never-used address (or a new hashlock).
"""


def _read_text_argument(value: Optional[str], path: Optional[str], what: str) -> str:
    if value == "-":
        return sys.stdin.read().strip()
    if value:
        return value.strip()
    if path:
        try:
            with open(path, "r", encoding="utf-8") as handle:
                return handle.read().strip()
        except OSError as exc:
            raise HashlockError(f"cannot read {what} file: {exc}") from None
    raise HashlockError(f"no {what} supplied")


def _parse_hex(text: str, what: str, length: Optional[int] = None) -> bytes:
    try:
        data = bytes.fromhex(text.strip())
    except ValueError:
        raise HashlockError(f"{what} is not valid hex") from None
    if length is not None and len(data) != length:
        raise HashlockError(f"{what} must be {length} bytes ({length * 2} hex characters), got {len(data)}")
    return data


def format_bsty(sats: int) -> str:
    sign = "-" if sats < 0 else ""
    sats = abs(sats)
    return f"{sign}{sats // COIN}.{sats % COIN:08d}"


def parse_bsty(text: str) -> int:
    try:
        sats = Decimal(text) * COIN
    except InvalidOperation:
        raise HashlockError(f"invalid amount {text!r}") from None
    if sats != sats.to_integral_value() or sats < 0:
        raise HashlockError(f"invalid amount {text!r}: use at most 8 decimal places, not negative")
    return int(sats)


# POSIX permission bits are not enforced on Windows, so say so instead of claiming "mode 0600".
FILE_PROTECTION_NOTE = ("mode 0600" if os.name == "posix"
                        else "NOT access-restricted on this platform: protect the file yourself")


def write_private_file(path: str, content: str) -> None:
    """Create a new file readable only by the owner (on POSIX systems). Never overwrites."""
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    try:
        descriptor = os.open(path, flags, 0o600)
    except FileExistsError:
        raise HashlockError(f"{path} already exists; refusing to overwrite (it may hold secrets)") from None
    except OSError as exc:
        raise HashlockError(f"cannot create {path}: {exc}") from None
    with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
        handle.write(content)


def load_lock_file(path: str) -> Hashlock:
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except OSError as exc:
        raise HashlockError(f"cannot read lock file: {exc}") from None
    except json.JSONDecodeError as exc:
        raise HashlockError(f"lock file is not valid JSON: {exc}") from None
    if not isinstance(data, dict):
        raise HashlockError("lock file is not a JSON object")
    return Hashlock.from_json(data)


def _spent_marker_path(lock_file: str) -> str:
    return lock_file + ".SPENT-DO-NOT-REUSE"


def _rule(char: str = "=", width: int = 78) -> str:
    return char * width


# ---------------------------------------------------------------------------
# Command: lock
# ---------------------------------------------------------------------------

def cmd_lock(args: argparse.Namespace) -> int:
    network = get_network(args.network)
    pubkey_hash: Optional[bytes] = None
    pubkey: Optional[bytes] = None
    key_source = "new key generated by this tool"
    if args.pubkey:
        pubkey = _parse_hex(args.pubkey, "--pubkey")
        key_source = "public key supplied with --pubkey"
    elif args.pubkey_hash:
        pubkey_hash = _parse_hex(args.pubkey_hash, "--pubkey-hash", 20)
        key_source = "public key hash supplied with --pubkey-hash"
    elif args.address:
        pubkey_hash = pubkey_hash_from_address(network, args.address)
        key_source = f"key of existing address {args.address.strip()}"
    if args.hide_secrets and not args.output:
        raise HashlockError("--hide-secrets requires --output, otherwise the secrets would be lost")

    lock = create_hashlock(network, args.num_secrets, pubkey_hash=pubkey_hash, pubkey=pubkey)
    document = json.dumps(lock.to_json(), indent=2) + "\n"

    if args.output:
        write_private_file(args.output, document)
    if args.json:
        sys.stdout.write(document)
        if args.output:
            print(f"lock file written to {args.output} ({FILE_PROTECTION_NOTE})", file=sys.stderr)
        return 0

    redeem = lock.redeem_script
    num = len(lock.commitments)
    sig_size = estimate_script_sig_size(num)
    spend_size = 4 + 1 + (32 + 4 + 3 + sig_size + 4) + 1 + 34 + 4
    print(_rule())
    print(f"GlobalBoost-Y (BSTY) simple hashlock    network: {network.name}    secrets: {num}")
    print(_rule())
    print()
    print("Redeem script")
    print(f"  hex  : {redeem.hex()}")
    print(f"  asm  : {script_asm(redeem)}")
    print(f"  size : {len(redeem)} bytes (P2SH limit {MAX_SCRIPT_ELEMENT_SIZE})")
    print()
    print("Funding details")
    print(f"  P2SH address       : {lock.address}")
    print(f"  scriptPubKey (hex) : {lock.script_pubkey.hex()}")
    print(f"  scriptPubKey (asm) : {script_asm(lock.script_pubkey)}")
    print(f"  bare script (hex)  : {redeem.hex()}")
    print("                       (the redeem script used directly as a scriptPubKey: valid under")
    print("                        consensus but non-standard, so it needs a cooperating miner)")
    print()
    print("Commitments (HASH160 of each secret; they appear on-chain only when you spend)")
    for index, commitment in enumerate(lock.commitments, start=1):
        print(f"  commitment {index:>2} : {commitment.hex()}")
    print(f"  pubkey hash   : {lock.pubkey_hash.hex()}   ({key_source})")
    print()
    print(f"Estimated spend: scriptSig up to {sig_size} bytes; a 1-input, 1-output sweep is about "
          f"{spend_size} bytes.")
    print()
    if args.hide_secrets:
        print(f"Secrets were NOT printed (--hide-secrets). They are stored in {args.output}.")
    else:
        print(_rule("#"))
        print("#  SENSITIVE: SECRETS BELOW. KEEP OFFLINE. DO NOT SHARE, PASTE, OR SCREENSHOT.")
        print(_rule("#"))
        for index, secret in enumerate(lock.secrets, start=1):
            print(f"  secret {index:>2}          : {secret.hex()}")
        if lock.seckey is not None:
            print(f"  private key (WIF)  : {wif_encode(network, lock.seckey, lock.seckey_compressed)}")
        if lock.pubkey is not None:
            print(f"  public key         : {lock.pubkey.hex()}")
            print("                       (keep the public key private too, until the day you spend)")
        if lock.seckey is None:
            print("  private key        : not held by this tool; you will need its WIF to spend")
        print(_rule("#"))
    print()
    if args.output:
        print(f"Lock file written to {args.output} ({FILE_PROTECTION_NOTE}). Back it up offline before funding.")
    else:
        print("No lock file was written (use --output FILE). Record everything above before funding.")
    print()
    print(WARNING_LOCK, end="")
    print()
    print("Next steps")
    print(f"  1. Fund it ONCE:   {network.cli} sendtoaddress {lock.address} <amount>")
    print("  2. Later, spend:   see `simple_hashlock.py spend --help`")
    return 0


# ---------------------------------------------------------------------------
# Command: spend
# ---------------------------------------------------------------------------

def _resolve_lock_for_spend(args: argparse.Namespace) -> Hashlock:
    if args.lock_file:
        lock = load_lock_file(args.lock_file)
        if args.secret:
            raise HashlockError("use either --lock-file or --redeem-script/--secret, not both")
    else:
        if not args.redeem_script:
            raise HashlockError("supply --lock-file, or --redeem-script together with --secret values")
        network = get_network(args.network or "mainnet")
        commitments, pubkey_hash = parse_redeem_script(_parse_hex(args.redeem_script, "--redeem-script"))
        lock = Hashlock(network, commitments, pubkey_hash)
        lock.secrets = [_parse_hex(s, "--secret", SECRET_SIZE) for s in (args.secret or [])]
    if args.network and args.network != lock.network.name:
        raise HashlockError(f"--network {args.network} does not match the lock file network ({lock.network.name})")
    if len(lock.secrets) != len(lock.commitments):
        raise HashlockError(
            f"the lock needs {len(lock.commitments)} secrets but {len(lock.secrets)} were supplied")
    lock.check_consistency()
    return lock


def _resolve_wif(args: argparse.Namespace, lock: Hashlock) -> Optional[Tuple[bytes, bool]]:
    """Find the private key: lock file, --wif-file, --wif-env, --wif, or a prompt."""
    wif: Optional[str] = None
    if args.wif_file:
        wif = _read_text_argument(None, args.wif_file, "WIF")
    elif args.wif_env:
        wif = os.environ.get(args.wif_env)
        if not wif:
            raise HashlockError(f"environment variable {args.wif_env} is not set")
    elif args.wif:
        print("warning: --wif exposes the private key in your shell history and process list; "
              "prefer --wif-file or --wif-env", file=sys.stderr)
        wif = args.wif
    elif lock.seckey is not None:
        return lock.seckey, lock.seckey_compressed
    elif sys.stdin.isatty():
        wif = getpass.getpass("Private key (WIF) for the P2PKH part of the lock: ")
    if not wif:
        return None
    return decode_wif_for_network(wif.strip(), lock.network)


def cmd_spend(args: argparse.Namespace) -> int:
    lock = _resolve_lock_for_spend(args)
    network = lock.network
    raw_hex = _read_text_argument(args.tx, args.tx_file, "transaction")
    tx = parse_tx(_parse_hex(raw_hex, "transaction"))

    if args.input_index:
        indexes = sorted(set(args.input_index))
    elif len(tx.vin) == 1:
        indexes = [0]
    else:
        raise HashlockError(
            f"the transaction has {len(tx.vin)} inputs; say which ones spend this hashlock with --input-index")
    for index in indexes:
        if not 0 <= index < len(tx.vin):
            raise HashlockError(f"--input-index {index} out of range (transaction has {len(tx.vin)} inputs)")
    if not tx.vout:
        raise HashlockError("the transaction has no outputs")

    redeem = lock.redeem_script
    if not args.allow_reuse:
        for position, txout in enumerate(tx.vout):
            if txout.script_pubkey in (lock.script_pubkey, redeem):
                raise HashlockError(
                    f"output {position} pays back to this same hashlock. Its secrets become public with this "
                    "spend, so that output would have no hash protection. Create a new lock for change "
                    "(or pass --allow-reuse if you really mean it).")

    digests = {index: legacy_sighash_all(tx, index, redeem) for index in indexes}

    if args.sighash_only:
        if args.json:
            print(json.dumps({"sighash_type": "ALL",
                              "digests": {str(i): d.hex() for i, d in digests.items()}}, indent=2))
        else:
            print("Legacy SIGHASH_ALL digests to sign externally (32 bytes, hex):")
            for index, digest in digests.items():
                print(f"  input {index}: {digest.hex()}")
            print("Sign each digest with the key behind the lock's public key hash, then re-run with")
            print("--signature <DER hex, without sighash byte> and --pubkey <hex>.")
        return 0

    signatures: Dict[int, bytes] = {}
    if args.signature:
        if not args.pubkey:
            raise HashlockError("--signature requires --pubkey")
        if len(args.signature) != len(indexes):
            raise HashlockError(
                f"{len(indexes)} input(s) to sign but {len(args.signature)} --signature value(s) given "
                "(one per --input-index, in ascending input order)")
        pubkey = _parse_hex(args.pubkey, "--pubkey")
        parse_pubkey(pubkey)
        for index, sig_hex in zip(indexes, args.signature):
            der = _parse_hex(sig_hex, "--signature")
            if len(der) > 8 and der[-1] == SIGHASH_ALL and der[1] == len(der) - 3:
                der = der[:-1]      # tolerate a signature that already carries the sighash byte
            r, s = der_decode_signature(der)
            if s > _N // 2:
                s = _N - s          # normalise to low S; the signature stays valid
            signatures[index] = der_encode_signature(r, s)
    else:
        key = _resolve_wif(args, lock)
        if key is None:
            raise HashlockError(
                "no private key available: the lock file holds none, and no --wif-file, --wif-env, --wif, "
                "or --signature/--pubkey was given")
        seckey, compressed = key
        pubkey = pubkey_from_seckey(seckey, compressed)
        for index in indexes:
            signatures[index] = ecdsa_sign(seckey, digests[index], force_pure_python=args.pure_python)

    if hash160(pubkey) != lock.pubkey_hash:
        raise HashlockError(
            "the supplied key does not match this lock: HASH160(pubkey) differs from the public key hash "
            "in the redeem script")

    results = []
    for index in indexes:
        if tx.vin[index].script_sig and not args.json:
            print(f"note: input {index} already had a scriptSig; it is being replaced", file=sys.stderr)
        tx.vin[index].script_sig = build_script_sig(
            lock, signatures[index] + bytes([SIGHASH_ALL]), pubkey, bare=args.bare)
    for index in indexes:
        try:
            verify_hashlock_input(tx, index, lock, bare=args.bare)
        except VerifyError as exc:
            raise HashlockError(f"local verification of input {index} FAILED: {exc}") from None
        script_sig = tx.vin[index].script_sig
        results.append({"index": index, "outpoint": tx.vin[index].outpoint,
                        "script_sig_hex": script_sig.hex(), "script_sig_asm": script_asm(script_sig),
                        "script_sig_size": len(script_sig)})

    signed_hex = tx.serialize().hex()
    size = len(tx.serialize())
    vsize = tx.vsize()
    total_out = sum(txout.value for txout in tx.vout)
    fee: Optional[int] = None
    if args.input_amount is not None:
        fee = parse_bsty(args.input_amount) - total_out
        if fee < 0:
            raise HashlockError(
                f"outputs ({format_bsty(total_out)} BSTY) exceed --input-amount; the transaction is invalid")
    unsigned_other = [i for i, txin in enumerate(tx.vin) if not txin.script_sig and not txin.witness]
    signals_rbf = any(txin.sequence <= MAX_BIP125_RBF_SEQUENCE for txin in tx.vin)

    if args.output:
        write_private_file(args.output, signed_hex + "\n")
    if args.lock_file:
        if os.path.exists(_spent_marker_path(args.lock_file)):
            print("note: a spend was already prepared from this lock. If that transaction was ever broadcast, "
                  "the secrets are public and only the ECDSA key still protects these coins.", file=sys.stderr)
        try:
            with open(_spent_marker_path(args.lock_file), "a", encoding="utf-8") as handle:
                handle.write(f"{datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')} "
                             f"spend prepared, txid {tx.txid()}\n")
        except OSError:
            pass    # the marker is a convenience, never a reason to fail a spend

    if args.json:
        print(json.dumps({
            "txid": tx.txid(), "hex": signed_hex, "size": size, "vsize": vsize,
            "inputs": results, "verified": True, "signing_backend": signing_backend(),
            "fee_sats": fee, "feerate_sat_per_vb": (round(fee / vsize, 2) if fee is not None else None),
            "unsigned_inputs": unsigned_other, "signals_rbf": signals_rbf,
        }, indent=2))
        return 0

    print(_rule())
    print(f"GlobalBoost-Y (BSTY) simple hashlock spend    network: {network.name}")
    print(_rule())
    print()
    print("Transaction")
    print(f"  txid     : {tx.txid()}")
    print(f"  version  : {tx.version}    locktime: {tx.locktime}    size: {size} bytes ({vsize} vB)")
    for index, txin in enumerate(tx.vin):
        tag = "hashlock input, signed by this tool" if index in indexes else "other input"
        print(f"  input  {index} : {txin.outpoint}  sequence=0x{txin.sequence:08x}  ({tag})")
    for position, txout in enumerate(tx.vout):
        print(f"  output {position} : {format_bsty(txout.value):>18} BSTY  ->  "
              f"{script_to_address(txout.script_pubkey, network)}")
    print(f"  total out: {format_bsty(total_out)} BSTY")
    if fee is not None:
        rate = fee / vsize
        print(f"  fee      : {format_bsty(fee)} BSTY ({rate:.1f} sat/vB)")
        if rate > 1000:
            print("  WARNING  : this fee rate is extremely high. Double-check the output amounts.")
        elif rate < 1:
            print("  WARNING  : below the default minimum relay fee of 1 sat/vB; nodes will reject it.")
    else:
        print("  fee      : unknown (pass --input-amount <total BSTY of all inputs> to check it)")
    if signals_rbf:
        print("  WARNING  : this transaction signals opt-in replace-by-fee (BIP 125). Anyone who obtains")
        print("             the private key can replace it through ordinary relay with a higher fee.")
        print("             Rebuild it as non-replaceable: createrawtransaction <inputs> <outputs> 0 false")
    print()
    count = len(lock.secrets)
    if count <= 4:
        middle = " ".join(f"<secret_{i}>" for i in range(count, 0, -1))
    else:
        middle = f"<secret_{count}> ... <secret_1>"
    layout = f"<signature> <pubkey> {middle}" + ("" if args.bare else " <redeemScript>")
    for result in results:
        print(f"scriptSig for input {result['index']} ({result['script_sig_size']} bytes)")
        print(f"  layout : {layout}")
        print(f"  hex    : {result['script_sig_hex']}")
        print(f"  asm    : {result['script_sig_asm']}")
        print()
    print(f"Local verification : PASSED for input(s) {', '.join(str(i) for i in indexes)}")
    print("                     (secrets match commitments, key matches hash, ECDSA signature valid,")
    print("                      push-only scriptSig, strict DER, low S, SIGHASH_ALL, clean stack)")
    print(f"Signing backend    : {signing_backend() if not args.signature else 'external signature'}")
    if unsigned_other:
        print(f"Unsigned inputs    : {', '.join(str(i) for i in unsigned_other)} still need signatures "
              f"(for wallet inputs: {network.cli} signrawtransactionwithwallet <hex>)")
    print()
    print("Signed transaction (hex)")
    print(f"  {signed_hex}")
    if args.output:
        print(f"  (also written to {args.output})")
    print()
    print(WARNING_SPEND.format(address=lock.address), end="")
    print()
    print("Next steps")
    print(f"  1. Dry run  : {network.cli} testmempoolaccept '[\"<signed hex>\"]'")
    print(f"  2. Broadcast: {network.cli} sendrawtransaction <signed hex>")
    return 0


# ---------------------------------------------------------------------------
# Command: inspect
# ---------------------------------------------------------------------------

def cmd_inspect(args: argparse.Namespace) -> int:
    if args.lock_file:
        lock = load_lock_file(args.lock_file)
    elif args.redeem_script:
        commitments, pubkey_hash = parse_redeem_script(_parse_hex(args.redeem_script, "--redeem-script"))
        lock = Hashlock(get_network(args.network or "mainnet"), commitments, pubkey_hash)
    else:
        raise HashlockError("supply --lock-file or --redeem-script")
    network = lock.network
    redeem = lock.redeem_script
    if args.json:
        document = lock.to_json()
        if not args.show_secrets:
            document.pop("SENSITIVE", None)
        print(json.dumps(document, indent=2))
        return 0
    print(f"network            : {network.name}")
    if lock.created_utc:
        print(f"created            : {lock.created_utc}")
    print(f"secrets required   : {len(lock.commitments)}")
    print(f"redeem script hex  : {redeem.hex()}")
    print(f"redeem script asm  : {script_asm(redeem)}")
    print(f"redeem script size : {len(redeem)} bytes")
    print(f"P2SH address       : {lock.address}")
    print(f"scriptPubKey (hex) : {lock.script_pubkey.hex()}")
    for index, commitment in enumerate(lock.commitments, start=1):
        print(f"commitment {index:>2}      : {commitment.hex()}")
    print(f"pubkey hash        : {lock.pubkey_hash.hex()}  (as P2PKH: {p2pkh_address(network, lock.pubkey_hash)})")
    if args.lock_file:
        have_secrets = len(lock.secrets) == len(lock.commitments)
        print(f"secrets in file    : {'yes, all match their commitments' if have_secrets else 'NO'}")
        print(f"private key in file: {'yes, matches the public key hash' if lock.seckey is not None else 'no'}")
        if os.path.exists(_spent_marker_path(args.lock_file)):
            print("status             : A SPEND WAS PREPARED FROM THIS LOCK. Treat its secrets as public; "
                  "do not fund it again.")
        if args.show_secrets:
            print(_rule("#"))
            print("#  SENSITIVE")
            for index, secret in enumerate(lock.secrets, start=1):
                print(f"  secret {index:>2} : {secret.hex()}")
            if lock.seckey is not None:
                print(f"  private key (WIF) : {wif_encode(network, lock.seckey, lock.seckey_compressed)}")
            print(_rule("#"))
    return 0


# ---------------------------------------------------------------------------
# Command: selftest
# ---------------------------------------------------------------------------

def run_selftest(verbose: bool = True) -> List[str]:
    """Known-answer tests plus a full lock/spend round trip. Returns failure messages."""
    failures: List[str] = []

    def check(name: str, condition: bool) -> None:
        if verbose:
            print(f"  [{'ok' if condition else 'FAIL'}] {name}")
        if not condition:
            failures.append(name)

    check("RIPEMD-160 pure Python, empty string",
          ripemd160_pure(b"").hex() == "9c1185a5c5e9fc54612808977ee8f548b2258d31")
    check("RIPEMD-160 pure Python, 'abc'",
          ripemd160_pure(b"abc").hex() == "8eb208f7e05d987a9b044a8e98c6b087f15a0bfc")
    check("RIPEMD-160 pure Python, 80 digits (multi-block)",
          ripemd160_pure(b"1234567890" * 8).hex() == "9b752e45573d4b39f4dbd3323cab82bf63326bfb")
    check("RIPEMD-160 active backend agrees with pure Python",
          all(ripemd160(bytes(range(n))) == ripemd160_pure(bytes(range(n))) for n in (0, 1, 55, 56, 64, 119, 200)))
    generator_pubkey = "0279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
    one = (1).to_bytes(32, "big")
    check("secp256k1 generator", pubkey_from_seckey(one).hex() == generator_pubkey)
    check("HASH160 of generator pubkey",
          hash160(bytes.fromhex(generator_pubkey)).hex() == "751e76e8199196d454941c45d1b3a323f1433bd6")
    check("Base58Check round trip (Bitcoin vector)",
          b58check_encode(0, bytes.fromhex("751e76e8199196d454941c45d1b3a323f1433bd6"))
          == "1BgGZ9tcN4rm9KBzDn7KprQz87SZ26SAMH")
    check("Bech32 encode (BIP 173 vector)",
          segwit_encode("bc", 0, bytes.fromhex("751e76e8199196d454941c45d1b3a323f1433bd6"))
          == "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4")
    check("Bech32 decode round trip",
          segwit_decode(segwit_encode("gb", 0, b"\x11" * 20)) == ("gb", 0, b"\x11" * 20))
    digest = sha256(b"Satoshi Nakamoto")
    expected_sig = ("3045022100934b1ea10a4b3c1757e2b0c017d0b6143ce3c9a7e6a4a49860d7a6ab210ee3d8"
                    "02202442ce9d2b916064108014783e923ec36b49743e2ffa1c4496f01a512aafd9e5")
    check("RFC 6979 deterministic signature (pure Python)",
          ecdsa_sign(one, digest, force_pure_python=True).hex() == expected_sig)
    check("RFC 6979 deterministic signature (active backend)", ecdsa_sign(one, digest).hex() == expected_sig)
    r, s = der_decode_signature(bytes.fromhex(expected_sig))
    check("ECDSA verify accepts a valid signature", ecdsa_verify(bytes.fromhex(generator_pubkey), digest, r, s))
    check("ECDSA verify rejects a wrong digest",
          not ecdsa_verify(bytes.fromhex(generator_pubkey), sha256(b"x"), r, s))

    # Full round trip on regtest parameters with throwaway secrets.
    lock = create_hashlock(NETWORKS["regtest"], DEFAULT_NUM_SECRETS)
    reloaded = Hashlock.from_json(json.loads(json.dumps(lock.to_json())))
    check("lock file JSON round trip", reloaded.redeem_script == lock.redeem_script
          and reloaded.secrets == lock.secrets and reloaded.seckey == lock.seckey)
    check("redeem script template parses back",
          parse_redeem_script(lock.redeem_script) == (lock.commitments, lock.pubkey_hash))
    funding_txid = hash256(b"selftest funding transaction")
    destination = bytes([OP_DUP, OP_HASH160]) + push_data(b"\x22" * 20) + bytes([OP_EQUALVERIFY, OP_CHECKSIG])
    tx = Tx(2, [TxIn(funding_txid, 0, b"", 0xFFFFFFFD)], [TxOut(5 * COIN - 1000, destination)], 0)
    assert lock.seckey is not None and lock.pubkey is not None
    signature = ecdsa_sign(lock.seckey, legacy_sighash_all(tx, 0, lock.redeem_script)) + bytes([SIGHASH_ALL])
    tx.vin[0].script_sig = build_script_sig(lock, signature, lock.pubkey)
    try:
        verify_hashlock_input(tx, 0, lock)
        check("spend verifies locally", True)
    except VerifyError as exc:
        check(f"spend verifies locally ({exc})", False)
    check("transaction serialization round trip", parse_tx(tx.serialize()).serialize() == tx.serialize())

    def expect_failure(name: str, mutate: Callable[[Tx, Hashlock], None]) -> None:
        tampered_tx = parse_tx(tx.serialize())
        tampered_lock = Hashlock.from_json(json.loads(json.dumps(lock.to_json())))
        mutate(tampered_tx, tampered_lock)
        try:
            verify_hashlock_input(tampered_tx, 0, tampered_lock)
            check(name, False)
        except VerifyError:
            check(name, True)

    def change_output(t: Tx, _: Hashlock) -> None:
        t.vout[0].value -= 1

    def wrong_secret(t: Tx, copy: Hashlock) -> None:
        bad = Hashlock(copy.network, copy.commitments, copy.pubkey_hash,
                       secrets=[b"\x00" * 32] + copy.secrets[1:])
        t.vin[0].script_sig = build_script_sig(bad, signature, lock.pubkey)  # type: ignore[arg-type]

    def wrong_order(t: Tx, copy: Hashlock) -> None:
        bad = Hashlock(copy.network, copy.commitments, copy.pubkey_hash, secrets=list(reversed(copy.secrets)))
        t.vin[0].script_sig = build_script_sig(bad, signature, lock.pubkey)  # type: ignore[arg-type]

    def wrong_key(t: Tx, copy: Hashlock) -> None:
        other = generate_seckey()
        other_sig = ecdsa_sign(other, legacy_sighash_all(t, 0, copy.redeem_script)) + bytes([SIGHASH_ALL])
        t.vin[0].script_sig = build_script_sig(copy, other_sig, pubkey_from_seckey(other))

    expect_failure("tampered output is rejected", change_output)
    expect_failure("wrong secret is rejected", wrong_secret)
    expect_failure("secrets in the wrong order are rejected", wrong_order)
    expect_failure("signature from a different key is rejected", wrong_key)

    # Optional independent check with python-bitcoinlib's consensus script interpreter.
    try:
        from bitcoin.core import CTransaction, x as _x                # type: ignore
        from bitcoin.core.script import CScript                       # type: ignore
        from bitcoin.core.scripteval import SCRIPT_VERIFY_P2SH, VerifyScript  # type: ignore
        flags = {SCRIPT_VERIFY_P2SH}
        try:
            from bitcoin.core.scripteval import (                     # type: ignore
                SCRIPT_VERIFY_CLEANSTACK, SCRIPT_VERIFY_DERSIG, SCRIPT_VERIFY_LOW_S,
                SCRIPT_VERIFY_SIGPUSHONLY, SCRIPT_VERIFY_STRICTENC)
            flags |= {SCRIPT_VERIFY_DERSIG, SCRIPT_VERIFY_STRICTENC, SCRIPT_VERIFY_LOW_S,
                      SCRIPT_VERIFY_SIGPUSHONLY, SCRIPT_VERIFY_CLEANSTACK}
        except ImportError:
            pass
        ctx = CTransaction.deserialize(_x(tx.serialize().hex()))
        try:
            VerifyScript(ctx.vin[0].scriptSig, CScript(lock.script_pubkey), ctx, 0, flags=flags)
            check("python-bitcoinlib VerifyScript accepts the spend (independent interpreter)", True)
        except Exception as exc:  # noqa: BLE001 - any failure is a test failure
            check(f"python-bitcoinlib VerifyScript accepts the spend ({exc})", False)
    except ImportError:
        if verbose:
            print("  [skip] python-bitcoinlib not installed: independent interpreter check skipped")
    return failures


def cmd_selftest(args: argparse.Namespace) -> int:
    print(f"simple_hashlock.py {__version__} self-test")
    print(f"  signing backend : {signing_backend()}")
    print(f"  RIPEMD-160      : {'hashlib (OpenSSL)' if _HAVE_HASHLIB_RIPEMD160 else 'pure Python fallback'}")
    failures = run_selftest(verbose=True)
    if failures:
        print(f"\nSELF-TEST FAILED ({len(failures)} failure(s)). Do not use this tool on this machine.")
        return 1
    print("\nAll self-tests passed.")
    return 0


# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

_EPILOG = """\
examples:
  # 1. Create a lock with the default 4 secrets and a fresh key (mainnet)
  simple_hashlock.py lock --output my_lock.json

  # 2. Fund the printed P2SH address once
  globalboost-cli sendtoaddress <p2sh-address> 25

  # 3. Build an unsigned sweep with the node, then add the hashlock scriptSig
  globalboost-cli createrawtransaction '[{"txid":"<txid>","vout":<n>}]' '{"<fresh-address>":24.9999}' 0 false
  simple_hashlock.py spend --lock-file my_lock.json --tx <unsigned-hex> --input-amount 25

  # 4. Dry-run and broadcast
  globalboost-cli testmempoolaccept '["<signed-hex>"]'
  globalboost-cli sendrawtransaction <signed-hex>

Run `simple_hashlock.py <command> --help` for the options of each command.
Research and educational software: not audited. Read README.md first.
"""


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="simple_hashlock.py",
        description="Lock and spend GlobalBoost-Y (BSTY) in a hash-gated P2PKH output: N hash preimages "
                    "plus an ECDSA signature, using only consensus rules that are live today.",
        epilog=_EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    commands = parser.add_subparsers(dest="command", metavar="<command>")

    network_choices = list(NETWORKS)

    lock = commands.add_parser(
        "lock", aliases=["generate"],
        help="generate secrets, commitments, the redeem script and the P2SH address",
        description="Generate N cryptographically secure 32-byte secrets, their HASH160 commitments, the "
                    "hybrid redeem script and the P2SH address to fund.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    lock.add_argument("--network", choices=network_choices, default="mainnet",
                      help="chain to generate addresses for (default: mainnet)")
    lock.add_argument("-n", "--num-secrets", type=int, default=DEFAULT_NUM_SECRETS, metavar="N",
                      help=f"number of hash preimages required to spend, 1 to {MAX_NUM_SECRETS} "
                           f"(default: {DEFAULT_NUM_SECRETS})")
    key = lock.add_argument_group(
        "ECDSA key for the P2PKH part",
        "By default a fresh key is generated and stored with the secrets. Alternatively, reuse a key "
        "you already control (you must be able to export its private key in WIF form to spend).")
    key_choice = key.add_mutually_exclusive_group()
    key_choice.add_argument("--new-key", action="store_true", help="generate a fresh key (the default)")
    key_choice.add_argument("--address", metavar="ADDR",
                            help="use the key behind an existing P2PKH or P2WPKH address")
    key_choice.add_argument("--pubkey", metavar="HEX", help="use this public key (33 or 65 bytes, hex)")
    key_choice.add_argument("--pubkey-hash", metavar="HEX", help="use this HASH160(pubkey) (20 bytes, hex)")
    lock.add_argument("-o", "--output", metavar="FILE",
                      help="write the lock file (JSON, includes the secrets) to FILE, owner-only (mode 0600) "
                           "on Unix-like systems; never overwrites")
    lock.add_argument("--hide-secrets", action="store_true",
                      help="do not print secrets to the terminal (requires --output)")
    lock.add_argument("--json", action="store_true", help="print the lock file JSON to stdout instead of text")
    lock.set_defaults(func=cmd_lock)

    spend = commands.add_parser(
        "spend",
        help="produce the scriptSig and the signed transaction that spends a hashlock",
        description="Take an unsigned (or partially signed) raw transaction that spends a hashlock output "
                    "and fill in the scriptSig: <sig> <pubkey> <secret_N> ... <secret_1> <redeemScript>. "
                    "The result is verified locally before it is printed.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    source = spend.add_argument_group("lock data")
    source.add_argument("--lock-file", metavar="FILE", help="lock file written by the `lock` command")
    source.add_argument("--redeem-script", metavar="HEX", help="redeem script (if no lock file is used)")
    source.add_argument("--secret", action="append", metavar="HEX",
                        help="a 32-byte secret; repeat in commitment order (if no lock file is used)")
    source.add_argument("--network", choices=network_choices, help="network (default: taken from the lock file)")
    txgroup = spend.add_argument_group("transaction")
    txgroup.add_argument("--tx", metavar="HEX", help="raw transaction hex, or '-' to read it from stdin")
    txgroup.add_argument("--tx-file", metavar="FILE", help="file containing the raw transaction hex")
    txgroup.add_argument("-i", "--input-index", type=int, action="append", metavar="N",
                         help="index of an input that spends this hashlock; repeat to sign several "
                              "(default: 0 when the transaction has a single input)")
    txgroup.add_argument("--input-amount", metavar="BSTY",
                         help="total value of ALL inputs, to display and sanity-check the fee")
    txgroup.add_argument("--bare", action="store_true",
                         help="the output being spent is the bare (non-P2SH) form of the script")
    txgroup.add_argument("--allow-reuse", action="store_true",
                         help="allow an output that pays back to the same hashlock (not recommended)")
    keygroup = spend.add_argument_group(
        "signing key",
        "Order of precedence: --signature, --wif-file, --wif-env, --wif, the key stored in the lock file, "
        "then an interactive prompt.")
    keygroup.add_argument("--wif-file", metavar="FILE", help="file containing the private key in WIF form")
    keygroup.add_argument("--wif-env", metavar="VAR", help="environment variable holding the WIF private key")
    keygroup.add_argument("--wif", metavar="WIF", help="WIF private key on the command line (discouraged)")
    keygroup.add_argument("--signature", action="append", metavar="HEX",
                          help="externally produced DER signature over the digest from --sighash-only; "
                               "one per --input-index")
    keygroup.add_argument("--pubkey", metavar="HEX", help="public key matching --signature")
    keygroup.add_argument("--sighash-only", action="store_true",
                          help="print the digest(s) to sign and exit; no private key needed")
    keygroup.add_argument("--pure-python", action="store_true",
                          help="force the pure-Python signer even if coincurve is installed")
    spend.add_argument("-o", "--output", metavar="FILE", help="also write the signed transaction hex to FILE")
    spend.add_argument("--json", action="store_true", help="machine-readable output")
    spend.set_defaults(func=cmd_spend)

    inspect = commands.add_parser(
        "inspect", help="decode and validate a lock file or a redeem script",
        description="Show the public details of a hashlock and check that the stored secrets and key match.")
    inspect.add_argument("--lock-file", metavar="FILE", help="lock file to inspect")
    inspect.add_argument("--redeem-script", metavar="HEX", help="redeem script to decode")
    inspect.add_argument("--network", choices=network_choices, help="network for a bare --redeem-script")
    inspect.add_argument("--show-secrets", action="store_true", help="also print the secrets and private key")
    inspect.add_argument("--json", action="store_true", help="machine-readable output")
    inspect.set_defaults(func=cmd_inspect)

    selftest = commands.add_parser(
        "selftest", help="run built-in known-answer tests and a lock/spend round trip",
        description="Verify that hashing, key handling, signing and script evaluation work on this machine.")
    selftest.set_defaults(func=cmd_selftest)
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not getattr(args, "func", None):
        parser.print_help()
        return 2
    try:
        return args.func(args)
    except HashlockError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("interrupted", file=sys.stderr)
        return 130
    except BrokenPipeError:
        return 1


if __name__ == "__main__":
    sys.exit(main())
