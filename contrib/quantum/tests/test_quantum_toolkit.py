#!/usr/bin/env python3
# Copyright (c) 2026 GlobalBoost Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Tests for contrib/quantum. No node required.

Run from contrib/quantum:

    python3 -m unittest discover -s tests -v

The hashlock tests cross-check against python-bitcoinlib's consensus script
interpreter when that package is installed, and are skipped otherwise.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import stat
import sys
import tempfile
import unittest
from decimal import Decimal
from typing import List, Optional, Tuple
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))

import mock_node  # noqa: E402
import simple_hashlock as sh  # noqa: E402
import utxo_quantum_audit as audit  # noqa: E402

try:
    from bitcoin.core import CTransaction  # type: ignore
    from bitcoin.core.script import CScript  # type: ignore
    from bitcoin.core import scripteval  # type: ignore
    HAVE_BITCOINLIB = True
except ImportError:  # pragma: no cover
    HAVE_BITCOINLIB = False

DESTINATION = mock_node.p2pkh_script(b"\x33" * 20)


def run_cli(module, argv: List[str], stdin: Optional[str] = None) -> Tuple[int, str, str]:
    """Run a tool's main() in-process and capture its output."""
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        with mock.patch.object(sys, "stdin", io.StringIO(stdin or "")):
            try:
                code = module.main(argv)
            except SystemExit as exc:      # argparse errors
                code = int(exc.code or 0)
    return code, out.getvalue(), err.getvalue()


def unsigned_tx(n_inputs: int = 1, outputs: Optional[List[sh.TxOut]] = None, sequence: int = 0xFFFFFFFF) -> sh.Tx:
    vin = [sh.TxIn(sh.hash256(b"funding-%d" % i), i, b"", sequence) for i in range(n_inputs)]
    return sh.Tx(2, vin, outputs or [sh.TxOut(9 * sh.COIN, DESTINATION)], 0)


def bitcoinlib_verify(signed_hex: str, script_pubkey: bytes, index: int = 0) -> None:
    """Independent check with python-bitcoinlib's script interpreter (raises on failure)."""
    flags = {scripteval.SCRIPT_VERIFY_P2SH}
    for name in ("SCRIPT_VERIFY_DERSIG", "SCRIPT_VERIFY_STRICTENC", "SCRIPT_VERIFY_LOW_S",
                 "SCRIPT_VERIFY_SIGPUSHONLY", "SCRIPT_VERIFY_CLEANSTACK", "SCRIPT_VERIFY_NULLDUMMY"):
        if hasattr(scripteval, name):
            flags.add(getattr(scripteval, name))
    tx = CTransaction.deserialize(bytes.fromhex(signed_hex))
    scripteval.VerifyScript(tx.vin[index].scriptSig, CScript(script_pubkey), tx, index, flags=flags)


class PrimitivesTest(unittest.TestCase):
    def test_builtin_selftest(self) -> None:
        self.assertEqual(sh.run_selftest(verbose=False), [])

    def test_chain_parameters_match_chainparams_cpp(self) -> None:
        main = sh.NETWORKS["mainnet"]
        self.assertEqual((main.p2pkh_version, main.p2sh_version, main.wif_version), (77, 139, 128))
        self.assertEqual((main.bech32_hrp, main.rpc_port), ("gb", 8225))
        test = sh.NETWORKS["testnet"]
        self.assertEqual((test.p2pkh_version, test.p2sh_version, test.wif_version), (65, 196, 193))
        self.assertEqual((test.bech32_hrp, test.rpc_port, test.datadir_subdir), ("tb", 18225, "testnet3"))
        regtest = sh.NETWORKS["regtest"]
        self.assertEqual((regtest.p2pkh_version, regtest.p2sh_version, regtest.wif_version), (111, 196, 239))
        self.assertEqual((regtest.bech32_hrp, regtest.rpc_port), ("gbrt", 18443))
        # Version byte 139 always encodes a 20-byte hash to an address starting with x or y.
        for payload in (b"\x00" * 20, b"\xff" * 20, b"\x5a" * 20):
            self.assertIn(sh.p2sh_address(main, payload)[0], "xy")

    def test_ripemd160_fallback_is_used_and_correct(self) -> None:
        data = b"GlobalBoost-Y"
        expected = sh.hash160(data)
        with mock.patch.object(sh, "_HAVE_HASHLIB_RIPEMD160", False):
            self.assertEqual(sh.hash160(data), expected)

    def test_pure_python_signer_matches_active_backend(self) -> None:
        seckey = sh.sha256(b"test key")
        for message in (b"a", b"b", b"c"):
            digest = sh.sha256(message)
            pure = sh.ecdsa_sign(seckey, digest, force_pure_python=True)
            self.assertEqual(pure, sh.ecdsa_sign(seckey, digest))
            r, s = sh.der_decode_signature(pure)
            self.assertLessEqual(s, sh._N // 2)
            self.assertTrue(sh.ecdsa_verify(sh.pubkey_from_seckey(seckey), digest, r, s))

    def test_pure_python_pubkey_derivation(self) -> None:
        seckey = sh.sha256(b"another key")
        with mock.patch.object(sh, "_coincurve", None):
            pure = sh.pubkey_from_seckey(seckey)
        self.assertEqual(pure, sh.pubkey_from_seckey(seckey))
        uncompressed = sh.pubkey_from_seckey(seckey, compressed=False)
        self.assertEqual(sh.serialize_pubkey(sh.parse_pubkey(uncompressed)), pure)

    def test_redeem_script_layout(self) -> None:
        commitments = [bytes([i]) * 20 for i in (1, 2)]
        script = sh.build_redeem_script(commitments, b"\x09" * 20)
        expected = ("a914" + "01" * 20 + "88" + "a914" + "02" * 20 + "88" + "76a914" + "09" * 20 + "88ac")
        self.assertEqual(script.hex(), expected)
        self.assertEqual(sh.parse_redeem_script(script), (commitments, b"\x09" * 20))
        self.assertEqual(sh.script_asm(script).split()[0], "OP_HASH160")
        with self.assertRaises(sh.HashlockError):
            sh.parse_redeem_script(script[:-1] + b"\xad")

    def test_size_limits(self) -> None:
        self.assertEqual(sh.MAX_NUM_SECRETS, 21)
        lock = sh.create_hashlock(sh.NETWORKS["regtest"], 21)
        self.assertEqual(len(lock.redeem_script), 508)
        self.assertLessEqual(sh.estimate_script_sig_size(21, pubkey_size=65), sh.MAX_STANDARD_SCRIPTSIG_SIZE)
        with self.assertRaises(sh.HashlockError):
            sh.create_hashlock(sh.NETWORKS["regtest"], 22)

    def test_segwit_serialization_round_trip(self) -> None:
        tx = unsigned_tx(2)
        tx.vin[1].witness = [b"\x01" * 71, b"\x02" * 33]
        raw = tx.serialize()
        parsed = sh.parse_tx(raw)
        self.assertEqual(parsed.serialize(), raw)
        self.assertEqual(parsed.txid(), tx.txid())
        self.assertLess(parsed.vsize(), len(raw))
        with self.assertRaises(sh.HashlockError):
            sh.parse_tx(raw + b"\x00")


class HashlockCliTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.lock_path = os.path.join(self.tmp.name, "lock.json")

    def make_lock(self, *extra: str) -> sh.Hashlock:
        code, _, err = run_cli(sh, ["lock", "--network", "regtest", "--output", self.lock_path, "--json", *extra])
        self.assertEqual(code, 0, err)
        return sh.load_lock_file(self.lock_path)

    def test_lock_and_spend_round_trip(self) -> None:
        lock = self.make_lock()
        self.assertEqual(len(lock.secrets), 4)
        if os.name == "posix":      # Windows does not apply Unix permission bits
            self.assertEqual(stat.S_IMODE(os.stat(self.lock_path).st_mode), 0o600)
        tx = unsigned_tx()
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx.serialize().hex(),
                                      "--input-amount", "9.0001", "--json"])
        self.assertEqual(code, 0, err)
        result = json.loads(out)
        self.assertTrue(result["verified"])
        self.assertEqual(result["fee_sats"], 10_000)
        signed = sh.parse_tx(bytes.fromhex(result["hex"]))
        sh.verify_hashlock_input(signed, 0, lock)
        items = sh.script_pushes(signed.vin[0].script_sig)
        assert items is not None
        self.assertEqual(items[2:6], list(reversed(lock.secrets)))
        self.assertEqual(items[-1], lock.redeem_script)
        self.assertLessEqual(len(signed.vin[0].script_sig), sh.estimate_script_sig_size(4))
        self.assertTrue(os.path.exists(self.lock_path + ".SPENT-DO-NOT-REUSE"))
        if HAVE_BITCOINLIB:
            bitcoinlib_verify(result["hex"], lock.script_pubkey)
        # A second spend from the same lock still works (fee change before broadcast) but is flagged.
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx.serialize().hex(), "--json"])
        self.assertEqual(code, 0, err)
        self.assertIn("already prepared", err)
        self.assertEqual(json.loads(out)["hex"], result["hex"])      # RFC 6979: same bytes, same txid
        code, out, _ = run_cli(sh, ["inspect", "--lock-file", self.lock_path])
        self.assertIn("A SPEND WAS PREPARED", out)

    def test_text_output_marks_secrets_as_sensitive(self) -> None:
        code, out, _ = run_cli(sh, ["lock", "--network", "regtest"])
        self.assertEqual(code, 0)
        self.assertIn("SENSITIVE", out)
        self.assertIn("ONE-TIME USE", out)
        self.assertIn("MEMPOOL VISIBILITY", out)
        self.assertIn("NOT A POST-QUANTUM SIGNATURE", out)
        self.assertNotIn(chr(0x2014), out)   # house style: no em dashes in output

    def test_every_secret_count_verifies(self) -> None:
        for count in (1, 2, 10, 11, 21):
            lock = sh.create_hashlock(sh.NETWORKS["regtest"], count)
            tx = unsigned_tx()
            assert lock.seckey is not None and lock.pubkey is not None
            sig = sh.ecdsa_sign(lock.seckey, sh.legacy_sighash_all(tx, 0, lock.redeem_script)) + b"\x01"
            tx.vin[0].script_sig = sh.build_script_sig(lock, sig, lock.pubkey)
            sh.verify_hashlock_input(tx, 0, lock)
            self.assertLessEqual(len(tx.vin[0].script_sig), sh.estimate_script_sig_size(count))
            if HAVE_BITCOINLIB:
                bitcoinlib_verify(tx.serialize().hex(), lock.script_pubkey)

    def test_spend_two_inputs_of_the_same_lock(self) -> None:
        lock = self.make_lock("-n", "2")
        tx = unsigned_tx(3)
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx.serialize().hex(),
                                      "-i", "0", "-i", "2", "--json"])
        self.assertEqual(code, 0, err)
        result = json.loads(out)
        self.assertEqual([entry["index"] for entry in result["inputs"]], [0, 2])
        self.assertEqual(result["unsigned_inputs"], [1])
        if HAVE_BITCOINLIB:
            for index in (0, 2):
                bitcoinlib_verify(result["hex"], lock.script_pubkey, index)

    def test_multi_input_requires_explicit_index(self) -> None:
        self.make_lock()
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", unsigned_tx(2).serialize().hex()])
        self.assertEqual(code, 1)
        self.assertIn("--input-index", err)

    def test_bare_spend(self) -> None:
        lock = self.make_lock()
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--bare", "--json",
                                      "--tx", unsigned_tx().serialize().hex()])
        self.assertEqual(code, 0, err)
        result = json.loads(out)
        if HAVE_BITCOINLIB:
            bitcoinlib_verify(result["hex"], lock.redeem_script)

    def test_external_signature_flow(self) -> None:
        seckey = sh.sha256(b"external signer")
        pubkey = sh.pubkey_from_seckey(seckey)
        lock = self.make_lock("--pubkey-hash", sh.hash160(pubkey).hex())
        self.assertIsNone(lock.seckey)
        tx_hex = unsigned_tx().serialize().hex()
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex,
                                      "--sighash-only", "--json"])
        self.assertEqual(code, 0, err)
        digest = bytes.fromhex(json.loads(out)["digests"]["0"])
        signature = sh.ecdsa_sign(seckey, digest)
        code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex, "--json",
                                      "--signature", signature.hex(), "--pubkey", pubkey.hex()])
        self.assertEqual(code, 0, err)
        if HAVE_BITCOINLIB:
            bitcoinlib_verify(json.loads(out)["hex"], lock.script_pubkey)
        # Without any key the tool must refuse rather than emit an unsigned scriptSig.
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex])
        self.assertEqual(code, 1)
        self.assertIn("no private key", err)

    def test_wif_sources_and_mismatches(self) -> None:
        seckey = sh.sha256(b"wallet key")
        regtest = sh.NETWORKS["regtest"]
        address = sh.p2pkh_address(regtest, sh.hash160(sh.pubkey_from_seckey(seckey)))
        self.make_lock("--address", address)
        tx_hex = unsigned_tx().serialize().hex()
        wif_path = os.path.join(self.tmp.name, "key.wif")
        with open(wif_path, "w", encoding="utf-8") as handle:
            handle.write(sh.wif_encode(regtest, seckey) + "\n")
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex, "--wif-file", wif_path])
        self.assertEqual(code, 0, err)
        from_env = ["spend", "--lock-file", self.lock_path, "--tx", tx_hex, "--wif-env", "TEST_WIF"]
        with mock.patch.dict(os.environ, {"TEST_WIF": sh.wif_encode(sh.NETWORKS["mainnet"], seckey)}):
            code, _, err = run_cli(sh, from_env)
        self.assertEqual(code, 1)
        self.assertIn("wrong network", err)
        with mock.patch.dict(os.environ, {"TEST_WIF": sh.wif_encode(regtest, sh.sha256(b"someone else"))}):
            code, _, err = run_cli(sh, from_env)
        self.assertEqual(code, 1)
        self.assertIn("does not match this lock", err)

    def test_lock_from_bech32_address(self) -> None:
        regtest = sh.NETWORKS["regtest"]
        pubkey_hash = b"\x42" * 20
        lock = self.make_lock("--address", sh.segwit_encode(regtest.bech32_hrp, 0, pubkey_hash))
        self.assertEqual(lock.pubkey_hash, pubkey_hash)
        code, _, err = run_cli(sh, ["lock", "--network", "regtest", "--address", lock.address])
        self.assertEqual(code, 1)
        self.assertIn("P2SH", err)

    def test_refuses_change_back_to_the_same_lock(self) -> None:
        lock = self.make_lock()
        tx = unsigned_tx(outputs=[sh.TxOut(sh.COIN, DESTINATION), sh.TxOut(sh.COIN, lock.script_pubkey)])
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx.serialize().hex()])
        self.assertEqual(code, 1)
        self.assertIn("pays back to this same hashlock", err)
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx.serialize().hex(),
                                    "--allow-reuse", "--json"])
        self.assertEqual(code, 0, err)

    def test_warns_when_transaction_signals_rbf(self) -> None:
        self.make_lock()
        for sequence, expected in ((0xFFFFFFFD, True), (0xFFFFFFFE, False), (0xFFFFFFFF, False)):
            tx_hex = unsigned_tx(sequence=sequence).serialize().hex()
            code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex, "--json"])
            self.assertEqual(code, 0, err)
            self.assertEqual(json.loads(out)["signals_rbf"], expected)
            code, out, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", tx_hex])
            self.assertEqual("replace-by-fee" in out, expected)

    def test_platform_without_posix_permissions_is_reported(self) -> None:
        with mock.patch.object(sh, "FILE_PROTECTION_NOTE", "NOT access-restricted on this platform"):
            code, out, err = run_cli(sh, ["lock", "--network", "regtest", "--output", self.lock_path])
        self.assertEqual(code, 0, err)
        self.assertIn("NOT access-restricted", out)
        self.assertNotIn("mode 0600", out)

    def test_lock_file_is_never_overwritten(self) -> None:
        self.make_lock()
        code, _, err = run_cli(sh, ["lock", "--network", "regtest", "--output", self.lock_path])
        self.assertEqual(code, 1)
        self.assertIn("refusing to overwrite", err)

    def test_corrupted_lock_file_is_detected(self) -> None:
        self.make_lock()
        with open(self.lock_path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
        data["SENSITIVE"]["secrets"][0] = "00" * 32
        with open(self.lock_path, "w", encoding="utf-8") as handle:
            json.dump(data, handle)
        code, _, err = run_cli(sh, ["inspect", "--lock-file", self.lock_path])
        self.assertEqual(code, 1)
        self.assertIn("does not match its commitment", err)

    def test_inspect_hides_secrets_by_default(self) -> None:
        lock = self.make_lock()
        code, out, _ = run_cli(sh, ["inspect", "--lock-file", self.lock_path])
        self.assertEqual(code, 0)
        self.assertIn(lock.address, out)
        self.assertNotIn(lock.secrets[0].hex(), out)

    def test_fee_guard_rejects_outputs_larger_than_inputs(self) -> None:
        self.make_lock()
        code, _, err = run_cli(sh, ["spend", "--lock-file", self.lock_path, "--tx", unsigned_tx().serialize().hex(),
                                    "--input-amount", "1"])
        self.assertEqual(code, 1)
        self.assertIn("exceed", err)


class AuditorUnitTest(unittest.TestCase):
    def test_classify_script(self) -> None:
        key = mock_node.fixture_pubkey("classify")
        cases = {
            "p2pkh": mock_node.p2pkh_script(b"\x01" * 20),
            "p2sh": sh.p2sh_script_pubkey(b"\x02" * 20),
            "p2wpkh": b"\x00\x14" + b"\x03" * 20,
            "p2wsh": b"\x00\x20" + b"\x04" * 32,
            "p2tr": b"\x51\x20" + b"\x05" * 32,
            "p2pk": sh.push_data(key) + bytes([sh.OP_CHECKSIG]),
            "multisig": bytes([sh.OP_1]) + sh.push_data(key) + bytes([sh.OP_1, sh.OP_CHECKMULTISIG]),
            "nulldata": bytes([sh.OP_RETURN]) + sh.push_data(b"hello"),
            "witness_unknown": b"\x52\x02\xab\xcd",
            "nonstandard": bytes([sh.OP_DUP, sh.OP_DUP]),
        }
        for expected, script in cases.items():
            self.assertEqual(audit.classify_script(script).script_type, expected, expected)
        uncompressed = sh.pubkey_from_seckey(mock_node.fixture_seckey("classify"), compressed=False)
        self.assertEqual(audit.classify_script(sh.push_data(uncompressed) + b"\xac").script_type, "p2pk")
        # 33 bytes that are not a public key must not be mistaken for P2PK.
        self.assertEqual(audit.classify_script(sh.push_data(b"\x07" * 33) + b"\xac").script_type, "nonstandard")

    def test_reveal_index_collects_keys_and_scripts(self) -> None:
        key = mock_node.fixture_pubkey("reveal")
        redeem = bytes([sh.OP_1]) + sh.push_data(key) + bytes([sh.OP_1, sh.OP_CHECKMULTISIG])
        witness_script = sh.push_data(mock_node.fixture_pubkey("reveal-2")) + bytes([sh.OP_CHECKSIG])
        tx = sh.Tx(2, [
            sh.TxIn(b"\x01" * 32, 0, sh.push_data(b"") + sh.push_data(mock_node.FAKE_SIGNATURE) + sh.push_data(redeem),
                    0xFFFFFFFF),
            sh.TxIn(b"\x02" * 32, 1, b"", 0xFFFFFFFF, witness=[mock_node.FAKE_SIGNATURE, witness_script]),
            sh.TxIn(b"\x00" * 32, 0xFFFFFFFF, b"\x03\x01\x02\x03", 0xFFFFFFFF),   # coinbase: ignored
        ], [sh.TxOut(1, DESTINATION)], 0)
        index = audit.RevealIndex()
        index.add_transaction(tx, "ab" * 32)
        self.assertIn(sh.hash160(redeem), index.script_hash160)
        self.assertIn(sh.sha256(witness_script), index.script_sha256)
        self.assertIn(sh.hash160(key), index.pubkey_hashes)
        self.assertIn(sh.hash160(mock_node.fixture_pubkey("reveal-2")), index.pubkey_hashes)
        self.assertEqual(index.transactions_scanned, 1)

    def test_conf_sections_follow_node_rules(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "globalboost.conf")
            with open(path, "w", encoding="utf-8") as handle:
                handle.write("rpcuser=alice  # comment\nrpcpassword=top\nrpcport=9999\n"
                             "[test]\nrpcport=19999\nrpcpassword=testpw\n"
                             "[regtest]\nrpcuser=bob\n"
                             "signet.rpcport=39999\n")
            main = audit.read_conf(path, sh.NETWORKS["mainnet"])
            self.assertEqual((main["rpcuser"], main["rpcpassword"], main["rpcport"]), ("alice", "top", "9999"))
            test = audit.read_conf(path, sh.NETWORKS["testnet"])
            self.assertEqual((test["rpcuser"], test["rpcpassword"], test["rpcport"]), ("alice", "testpw", "19999"))
            regtest = audit.read_conf(path, sh.NETWORKS["regtest"])
            self.assertEqual(regtest["rpcuser"], "bob")
            self.assertNotIn("rpcport", regtest)       # top-level rpcport applies to mainnet only
            self.assertEqual(audit.read_conf(path, sh.NETWORKS["signet"])["rpcport"], "39999")
            self.assertEqual(audit.read_conf(os.path.join(tmp, "missing.conf"), sh.NETWORKS["mainnet"]), {})

    def test_reused_flag_from_wallet_is_high(self) -> None:
        utxo = audit.utxo_from_listunspent({
            "txid": "11" * 32, "vout": 0, "amount": Decimal("1"), "reused": True,
            "scriptPubKey": (b"\x00\x14" + b"\x09" * 20).hex()})
        audit.assess_utxo(utxo, audit.RevealIndex(), {})
        self.assertEqual(utxo.level, audit.HIGH)


class AuditorIntegrationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.node = mock_node.MockNode("regtest")
        cls.server = mock_node.start_server(cls.node)
        cls.port = cls.server.server_address[1]
        cls.auth = ["--regtest", "--rpcport", str(cls.port), "--rpcuser", mock_node.RPC_USER,
                    "--rpcpassword", mock_node.RPC_PASSWORD, "--quiet"]

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()

    def client(self) -> audit.RpcClient:
        return audit.RpcClient("127.0.0.1", self.port, mock_node.RPC_USER, mock_node.RPC_PASSWORD)

    def test_wallet_audit_classification(self) -> None:
        result = audit.run_audit(self.client(), sh.NETWORKS["regtest"])
        by_type = {}
        for utxo in result.utxos:
            by_type.setdefault((utxo.info.script_type, utxo.level), []).append(utxo)
        self.assertEqual(len(result.utxos), 10)
        self.assertEqual(len(by_type[("p2pk", audit.HIGH)]), 1)
        self.assertEqual(len(by_type[("multisig", audit.HIGH)]), 1)
        self.assertEqual(len(by_type[("p2tr", audit.HIGH)]), 1)
        self.assertEqual(len(by_type[("p2pkh", audit.HIGH)]), 1)      # address reuse
        self.assertEqual(len(by_type[("p2sh", audit.HIGH)]), 1)       # wrapped key revealed elsewhere
        self.assertEqual(len(by_type[("p2wpkh", audit.MEDIUM)]), 2)   # shared address
        self.assertEqual(len(by_type[("p2pkh", audit.LOW)]), 1)
        self.assertEqual(len(by_type[("p2sh", audit.LOW)]), 1)        # the hashlock
        self.assertEqual(len(by_type[("p2wsh", audit.LOW)]), 1)
        totals = result.totals()
        self.assertEqual(totals[audit.HIGH][1], Decimal("6635.5"))
        self.assertEqual(totals[audit.MEDIUM][1], Decimal("250"))
        self.assertEqual(totals[audit.LOW][1], Decimal("7000"))
        self.assertEqual(result.total_amount, Decimal("13885.5"))
        self.assertEqual(result.reveals.transactions_scanned, len(self.node.transactions))

    def test_without_history_reuse_is_not_detected(self) -> None:
        result = audit.run_audit(self.client(), sh.NETWORKS["regtest"], check_history=False)
        levels = {utxo.info.script_type: utxo.level for utxo in result.utxos if utxo.info.script_type == "p2pkh"}
        self.assertEqual(levels["p2pkh"], audit.LOW)
        self.assertTrue(all("not checked" in " ".join(u.reasons) for u in result.utxos if u.level == audit.LOW))
        self.assertEqual(result.totals()[audit.HIGH][0], 3)           # P2PK, multisig, Taproot only

    def test_cli_text_report(self) -> None:
        code, out, err = run_cli(audit, self.auth)
        self.assertEqual(code, 0, err)
        self.assertIn("Exposed at rest (HIGH)", out)
        self.assertIn("6,635.50000000", out)
        self.assertIn("7,250.00000000", out)
        self.assertIn("Taproot", out)
        self.assertNotIn(chr(0x2014), out)   # house style: no em dashes in output
        self.assertLessEqual(max(len(line) for line in out.splitlines()), 124)

    def test_cli_json_report_and_exit_status(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "audit.json")
            code, _, err = run_cli(audit, self.auth + ["--json", "--output", path, "--fail-on-high"])
            self.assertEqual(code, 3, err)
            with open(path, "r", encoding="utf-8") as handle:
                report = json.load(handle)
        self.assertEqual(report["summary"]["by_level"]["HIGH"]["count"], 5)
        self.assertEqual(report["summary"]["exposed_at_rest_bsty"], "6635.50000000")
        self.assertEqual(report["summary"]["hash_protected_at_rest_bsty"], "7250.00000000")
        self.assertEqual(report["utxos"][0]["exposure"], "HIGH")
        self.assertTrue(report["history"]["checked"])

    def test_scan_mode(self) -> None:
        addresses = [entry["address"] for entry in self.node.unspent if entry.get("label") == "savings"]
        code, out, err = run_cli(audit, self.auth + ["--json", "--scan", addresses[0]])
        self.assertEqual(code, 0, err)
        report = json.loads(out)
        self.assertEqual(report["mode"], "scan")
        self.assertFalse(report["history"]["checked"])
        self.assertEqual(report["summary"]["by_level"]["MEDIUM"]["count"], 2)
        self.assertEqual(report["utxos"][0]["address"], addresses[0])

    def test_minconf_filter(self) -> None:
        result = audit.run_audit(self.client(), sh.NETWORKS["regtest"], minconf=100)
        self.assertEqual(len(result.utxos), 8)

    def test_bad_credentials(self) -> None:
        code, _, err = run_cli(audit, ["--regtest", "--rpcport", str(self.port), "--rpcuser", "x",
                                       "--rpcpassword", "y", "--quiet"])
        self.assertEqual(code, 1)
        self.assertIn("401", err)

    def test_connection_refused(self) -> None:
        import socket
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            free_port = probe.getsockname()[1]
        code, _, err = run_cli(audit, ["--regtest", "--rpcport", str(free_port), "--rpcuser", "x",
                                       "--rpcpassword", "y", "--quiet"])
        self.assertEqual(code, 1)
        self.assertIn("connection refused", err)

    def test_cookie_and_conf_authentication(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "regtest"))
            with open(os.path.join(tmp, "regtest", ".cookie"), "w", encoding="utf-8") as handle:
                handle.write(f"{mock_node.RPC_USER}:{mock_node.RPC_PASSWORD}")
            with open(os.path.join(tmp, "globalboost.conf"), "w", encoding="utf-8") as handle:
                handle.write(f"[regtest]\nrpcport={self.port}\n")
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("BSTY_RPC_USER", None)
                os.environ.pop("BSTY_RPC_PASSWORD", None)
                code, out, err = run_cli(audit, ["--regtest", "--datadir", tmp, "--quiet", "--no-history"])
        self.assertEqual(code, 0, err)
        self.assertIn("NOT performed", out)

    def test_chain_mismatch_warns_and_follows_the_node(self) -> None:
        code, out, err = run_cli(audit, ["--network", "mainnet"] + self.auth[1:] + ["--json"])
        self.assertEqual(code, 0, err)
        self.assertIn("reports chain 'regtest'", err)
        self.assertEqual(json.loads(out)["network"], "regtest")


if __name__ == "__main__":
    unittest.main(verbosity=2)
