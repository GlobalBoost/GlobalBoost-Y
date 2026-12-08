#!/usr/bin/env python3
# Copyright (c) 2026 The GlobalBoost developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the built-in CPU miner (setgenerate, getgenerate, getmininginfo, -gen).

- start mining to an address, wait for blocks, check they pay that address
  and carry the wallet's coinbase tag
- status fields in setgenerate / getmininginfo
- stop, restart with the previous address, genproclimit=0 stops
- invalid / missing address errors
- -gen/-miningaddress at startup, and a clean shutdown while mining
"""

from test_framework.test_framework import GlobalBoostTestFramework
from test_framework.util import (
    assert_equal,
    assert_greater_than,
    assert_raises_rpc_error,
)

COINBASE_TAG = b"/BSTY-wallet/".hex()


class InternalMinerTest(GlobalBoostTestFramework):
    def add_options(self, parser):
        self.add_wallet_options(parser)

    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def wait_for_blocks(self, node, height, timeout=60):
        self.wait_until(lambda: node.getblockcount() >= height, timeout=timeout)

    def run_test(self):
        node = self.nodes[0]
        address = node.getnewaddress()

        self.log.info("Miner is idle at startup")
        assert_equal(node.getgenerate(), False)
        info = node.getmininginfo()["internalminer"]
        assert_equal(info["generate"], False)
        assert_equal(info["state"], "stopped")

        self.log.info("Errors: no address, invalid address")
        assert_raises_rpc_error(-8, "No payout address", node.setgenerate, True, 1)
        assert_raises_rpc_error(-5, "Invalid payout address", node.setgenerate, True, 1, "notanaddress")

        self.log.info("Start mining with 1 thread and wait for 10 blocks")
        status = node.setgenerate(True, 1, address)
        assert_equal(status["generate"], True)
        assert_equal(status["genproclimit"], 1)
        assert_equal(status["address"], address)
        assert status["codepath"] != ""
        self.wait_for_blocks(node, 10)
        assert_equal(node.getgenerate(), True)

        self.log.info("Stop mining")
        status = node.setgenerate(False)
        assert_equal(status["generate"], False)
        assert_equal(status["state"], "stopped")
        assert_equal(node.getgenerate(), False)
        height = node.getblockcount()

        self.log.info("Blocks pay the address and carry the coinbase tag")
        for h in range(1, height + 1):
            block = node.getblock(node.getblockhash(h), 2)
            coinbase = block["tx"][0]
            assert coinbase["vin"][0]["coinbase"].endswith(COINBASE_TAG)
            assert_equal(coinbase["vout"][0]["scriptPubKey"]["address"], address)
        assert_greater_than(node.getbalances()["mine"]["immature"], 0)
        node.verifychain(4, 0)

        self.log.info("Status after stopping keeps the totals")
        info = node.getmininginfo()["internalminer"]
        assert_greater_than(info["blocksfound"] + info["blocksstale"], 0)
        assert_equal(info["lastblockheight"] <= height, True)

        self.log.info("Restart without an address reuses the previous one; genproclimit 0 stops")
        status = node.setgenerate(True, 2)
        assert_equal(status["address"], address)
        assert_equal(status["genproclimit"], 2)
        self.wait_for_blocks(node, height + 5)
        status = node.setgenerate(True, 0)
        assert_equal(status["generate"], False)

        self.log.info("The other node follows the mined chain")
        self.sync_blocks()

        self.log.info("-gen and -miningaddress start the miner at startup")
        address1 = self.nodes[1].getnewaddress()
        self.restart_node(1, extra_args=["-gen=1", "-genproclimit=1", f"-miningaddress={address1}"])
        assert_equal(self.nodes[1].getgenerate(), True)
        start = self.nodes[1].getblockcount()
        self.wait_for_blocks(self.nodes[1], start + 3)

        self.log.info("Shutting down while mining is clean")
        self.stop_node(1)


if __name__ == '__main__':
    InternalMinerTest().main()
