#!/usr/bin/env python3
# Copyright (c) 2026 The GlobalBoost developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""
Refresh the mainnet chain parameters in src/kernel/chainparams.cpp from a
fully synced GlobalBoost node, the way Bitcoin Core does before each release:

  - defaultAssumeValid   a recent block hash (default: about 1 week behind tip)
  - nMinimumChainWork    the chainwork of that same block
  - chainTxData          getchaintxstats over the last ~30 days, ending there
  - checkpointData       optionally adds that block as a new checkpoint
  - m_assumed_blockchain_size / m_assumed_chain_state_size (GB, rounded up)

It also checks which DNS seeds still resolve and can write the node's good
peers to contrib/seeds/nodes_main.txt for contrib/seeds/generate-seeds.py.

Nothing consensus-related is guessed: every value comes from your own node.
Run it on a machine whose node is fully synced and has been up for a while.

Usage:
  contrib/devtools/chainparams_refresh.py                  # print values
  contrib/devtools/chainparams_refresh.py --apply          # edit chainparams.cpp
  contrib/devtools/chainparams_refresh.py --apply --checkpoint --seeds
  contrib/devtools/chainparams_refresh.py --cli "globalboost-cli -datadir=/data/bsty"
"""
import argparse
import json
import math
import os
import re
import shlex
import socket
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CHAINPARAMS = os.environ.get("CHAINPARAMS_PATH", os.path.join(ROOT, "src", "kernel", "chainparams.cpp"))
DNS_SEEDS = ["seeder.globalboost.info", "seeder2.globalboost.info",
             "seeder3.globalboost.info", "dnsseed.globalboost.cc"]


class Cli:
    def __init__(self, cmd):
        self.cmd = shlex.split(cmd)

    def __call__(self, *args):
        out = subprocess.run(self.cmd + [str(a) for a in args], capture_output=True, text=True)
        if out.returncode != 0:
            sys.exit(f"error: {' '.join(self.cmd + [str(a) for a in args])}\n{out.stderr.strip()}")
        text = out.stdout.strip()
        try:
            return json.loads(text)
        except json.JSONDecodeError:
            return text


def find_height_at_time(cli, target_time, hi):
    """Lowest height whose block time is >= target_time (binary search)."""
    lo = 0
    while lo < hi:
        mid = (lo + hi) // 2
        t = cli("getblockheader", cli("getblockhash", mid))["time"]
        if t < target_time:
            lo = mid + 1
        else:
            hi = mid
    return lo


def gather(cli, back_days, tx_days, any_chain=False):
    info = cli("getblockchaininfo")
    if info["chain"] != "main" and not any_chain:
        sys.exit(f"error: node is on '{info['chain']}', not mainnet")
    if info.get("initialblockdownload") or info["headers"] > info["blocks"]:
        sys.exit("error: node is not fully synced yet (initialblockdownload or headers ahead of blocks)")
    tip = info["blocks"]
    tip_time = cli("getblockheader", cli("getblockhash", tip))["time"]

    # assumevalid / minimum chain work: a block about back_days behind the tip
    av_height = find_height_at_time(cli, tip_time - back_days * 86400, tip)
    av_height = min(av_height, tip - 2)
    av_hash = cli("getblockhash", av_height)
    av_header = cli("getblockheader", av_hash)

    # chainTxData over tx_days ending at the assumevalid block
    start = find_height_at_time(cli, av_header["time"] - tx_days * 86400, av_height)
    window = max(1, av_height - start)
    stats = cli("getchaintxstats", window, av_hash)

    size_gb = math.ceil(info["size_on_disk"] / 1e9 * 1.2) or 1
    try:
        utxo = cli("gettxoutsetinfo", "none")
        state_gb = math.ceil(utxo.get("disk_size", 0) / 1e9 * 1.2) or 1
    except SystemExit:
        state_gb = None

    return {
        "tip": tip,
        "assumevalid_height": av_height,
        "assumevalid_hash": av_hash,
        "chainwork": av_header["chainwork"],
        "tx_time": stats["time"],
        "tx_count": stats["txcount"],
        "tx_rate": stats.get("txrate", 0.0),
        "window": window,
        "blockchain_gb": size_gb,
        "state_gb": state_gb,
    }


def check_seeds():
    print("\nDNS seeds:")
    for seed in DNS_SEEDS:
        try:
            addrs = sorted({ai[4][0] for ai in socket.getaddrinfo(seed, None)})
            print(f"  OK    {seed}: {len(addrs)} address(es)")
        except OSError as e:
            print(f"  FAIL  {seed}: {e}  (consider removing it from vSeeds)")


def write_nodes(cli, path):
    """Outbound peers we are connected to, plus addresses seen in the last 3 days."""
    import time
    good = {p["addr"] for p in cli("getpeerinfo") if not p.get("inbound")}
    recent = time.time() - 3 * 86400
    for a in cli("getnodeaddresses", 0):
        if a.get("time", 0) >= recent and a.get("services", 0) & 1 and a["port"] == 8226:
            host = f"[{a['address']}]" if a.get("network") == "ipv6" else a["address"]
            good.add(f"{host}:{a['port']}")
    good = sorted(good)
    with open(path, "w", encoding="utf8") as f:
        f.write("\n".join(good) + "\n")
    print(f"\nWrote {len(good)} peer address(es) to {os.path.relpath(path, ROOT)}.")
    print("Review it, then regenerate src/chainparamsseeds.h with:")
    print("  python3 contrib/seeds/generate-seeds.py contrib/seeds > src/chainparamsseeds.h")


def snippet(v, checkpoint):
    out = []
    out.append(f'        consensus.nMinimumChainWork = uint256S("0x{v["chainwork"]}");')
    out.append(f'        consensus.defaultAssumeValid = uint256S("0x{v["assumevalid_hash"]}"); // {v["assumevalid_height"]}')
    out.append(f'        m_assumed_blockchain_size = {v["blockchain_gb"]};')
    if v["state_gb"] is not None:
        out.append(f'        m_assumed_chain_state_size = {v["state_gb"]};')
    if checkpoint:
        out.append(f'        // checkpointData: add {{{v["assumevalid_height"]}, uint256S("0x{v["assumevalid_hash"]}")}},')
    out.append("        chainTxData = ChainTxData{")
    out.append(f'            // Data from RPC: getchaintxstats {v["window"]} {v["assumevalid_hash"]}')
    out.append(f'            .nTime    = {v["tx_time"]},')
    out.append(f'            .nTxCount = {v["tx_count"]},')
    out.append(f'            .dTxRate  = {v["tx_rate"]},')
    out.append("        };")
    return "\n".join(out)


def apply(v, checkpoint):
    src = open(CHAINPARAMS, encoding="utf8").read()
    start = src.index("class CMainParams")
    end = src.index("class CTestNetParams")
    main = src[start:end]
    orig = main
    main, n1 = re.subn(r'consensus\.nMinimumChainWork = uint256S\("[^"]*"\);',
                       f'consensus.nMinimumChainWork = uint256S("0x{v["chainwork"]}");', main)
    main, n2 = re.subn(r'consensus\.defaultAssumeValid = uint256S\("[^"]*"\);[^\n]*',
                       f'consensus.defaultAssumeValid = uint256S("0x{v["assumevalid_hash"]}"); // {v["assumevalid_height"]}', main)
    main, n3 = re.subn(r'm_assumed_blockchain_size = \d+;', f'm_assumed_blockchain_size = {v["blockchain_gb"]};', main)
    if v["state_gb"] is not None:
        main = re.sub(r'm_assumed_chain_state_size = \d+;', f'm_assumed_chain_state_size = {v["state_gb"]};', main)
    main, n4 = re.subn(r'chainTxData = ChainTxData\{.*?\};',
                       "chainTxData = ChainTxData{\n"
                       f'            // Data from RPC: getchaintxstats {v["window"]} {v["assumevalid_hash"]}\n'
                       f'            .nTime    = {v["tx_time"]},\n'
                       f'            .nTxCount = {v["tx_count"]},\n'
                       f'            .dTxRate  = {v["tx_rate"]},\n'
                       "        };", main, flags=re.S)
    if (n1, n2, n3, n4) != (1, 1, 1, 1):
        sys.exit(f"error: could not find every mainnet field to replace ({n1},{n2},{n3},{n4}); edit by hand")
    if checkpoint:
        m = re.search(r'(checkpointData = \{\s*\{(.*?)\n(\s*)\}\s*\};)', main, re.S)
        if not m:
            sys.exit("error: checkpointData block not found; add the checkpoint by hand")
        heights = [int(h) for h in re.findall(r'\{\s*(\d+),\s*uint256S', m.group(2))]
        if v["assumevalid_height"] > max(heights):
            line = f'                {{{v["assumevalid_height"]}, uint256S("0x{v["assumevalid_hash"]}")}},'
            last = list(re.finditer(r'\n[ \t]*\{\s*\d+,\s*uint256S\("[^"]*"\)\},?', main))[-1]
            entry = last.group(0)
            fixed = entry if entry.rstrip().endswith(",") else entry.rstrip() + ","
            main = main[:last.start()] + fixed + "\n" + line + main[last.end():]
        else:
            print(f"\nCheckpoint not added: block {v['assumevalid_height']} is not above the newest "
                  f"existing checkpoint ({max(heights)}).")
    if main == orig:
        print("chainparams.cpp already up to date")
        return
    open(CHAINPARAMS, "w", encoding="utf8").write(src[:start] + main + src[end:])
    shown = os.path.relpath(CHAINPARAMS, ROOT)
    if shown.startswith(".."):
        shown = CHAINPARAMS
    print(f"\nUpdated {shown} (review with: git diff -- {shown})")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cli", default=os.environ.get("CLI", "globalboost-cli"), help="node CLI command (default: globalboost-cli)")
    ap.add_argument("--back-days", type=float, default=7, help="assumevalid block age in days (default 7)")
    ap.add_argument("--tx-days", type=float, default=30, help="chainTxData window in days (default 30)")
    ap.add_argument("--apply", action="store_true", help="write the values into src/kernel/chainparams.cpp")
    ap.add_argument("--checkpoint", action="store_true", help="also add the assumevalid block as a checkpoint")
    ap.add_argument("--seeds", action="store_true", help="check DNS seeds and write contrib/seeds/nodes_main.txt")
    ap.add_argument("--any-chain", action="store_true", help=argparse.SUPPRESS)  # testing only
    a = ap.parse_args()

    cli = Cli(a.cli)
    v = gather(cli, a.back_days, a.tx_days, a.any_chain)
    print(f"Tip {v['tip']}; using block {v['assumevalid_height']} ({a.back_days:g} days back) for assumevalid.\n")
    print(snippet(v, a.checkpoint))
    if a.apply:
        apply(v, a.checkpoint)
    if a.seeds:
        check_seeds()
        write_nodes(cli, os.path.join(ROOT, "contrib", "seeds", "nodes_main.txt"))


if __name__ == "__main__":
    main()
