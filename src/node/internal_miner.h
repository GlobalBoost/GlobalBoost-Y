// Copyright (c) 2026 The GlobalBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef GLOBALBOOST_NODE_INTERNAL_MINER_H
#define GLOBALBOOST_NODE_INTERNAL_MINER_H

#include <script/script.h>
#include <sync.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace node {
struct NodeContext;

/** Snapshot of the built-in miner, for RPC and the GUI. */
struct InternalMinerStatus {
    bool running{false};
    int threads{0};
    double hashrate{0};          //!< hashes per second, last ~10 seconds
    uint64_t total_hashes{0};
    uint64_t blocks_found{0};    //!< blocks found that joined the active chain
    uint64_t blocks_stale{0};    //!< found but not in the active chain (lost a race)
    std::string last_block_hash;
    int64_t last_block_time{0};
    int last_block_height{-1};
    std::string state;           //!< "stopped", "mining", "waiting for peers", ...
    std::string address;         //!< payout address (as given)
    std::string code_path;       //!< SIMD code path, e.g. "avx512vl"
    std::string sha_path;        //!< "SHA-NI", "ARMv8 SHA2" or "portable"
    int64_t started{0};          //!< unix time the miner was started
};

/**
 * Built-in solo miner. Builds block templates paying @p coinbase_script,
 * hashes them with the optimized BSTY PoW core (crypto/bsty) on N
 * low-priority threads, re-checks every solution with the consensus
 * GetPoWHash() and submits it through ChainstateManager::ProcessNewBlock().
 */
class InternalMiner
{
public:
    explicit InternalMiner(NodeContext& node);
    ~InternalMiner();

    /** Start (or restart) mining with @p threads threads (<= 0: all logical CPUs). */
    bool Start(int threads, const CScript& coinbase_script, const std::string& address, std::string& error) EXCLUSIVE_LOCKS_REQUIRED(!m_control);
    void Stop() EXCLUSIVE_LOCKS_REQUIRED(!m_control);
    bool IsRunning() const { return m_running.load(); }
    InternalMinerStatus GetStatus() const;

    /** Number of logical CPUs reported by the OS (at least 1). */
    static int HardwareThreads();

private:
    void StopLocked() EXCLUSIVE_LOCKS_REQUIRED(m_control);
    void MinerThread(int id);
    void StatsThread();
    bool ReadyToMine(std::string& why) const;
    void SetState(const std::string& s);

    NodeContext& m_node;
    Mutex m_control;                 //!< serializes Start()/Stop()
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stop{false};
    std::vector<std::thread> m_threads;
    std::thread m_stats_thread;
    std::unique_ptr<std::atomic<uint64_t>[]> m_hashes;
    int m_num_threads{0};

    CScript m_script;
    std::string m_address;
    int64_t m_started{0};

    mutable Mutex m_mutex;
    std::string m_state GUARDED_BY(m_mutex){"stopped"};
    double m_hashrate GUARDED_BY(m_mutex){0};
    uint64_t m_blocks_found GUARDED_BY(m_mutex){0};
    uint64_t m_blocks_stale GUARDED_BY(m_mutex){0};
    std::string m_last_block_hash GUARDED_BY(m_mutex);
    int64_t m_last_block_time GUARDED_BY(m_mutex){0};
    int m_last_block_height GUARDED_BY(m_mutex){-1};
    std::string m_error GUARDED_BY(m_mutex);

    const void* m_impl{nullptr};  //!< const bsty_impl_t*
    std::string m_code_path;
    std::string m_sha_path;
};
} // namespace node

#endif // GLOBALBOOST_NODE_INTERNAL_MINER_H
