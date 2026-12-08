// Copyright (c) 2026 The GlobalBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/internal_miner.h>

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/merkle.h>
#include <logging.h>
#include <net.h>
#include <node/context.h>
#include <node/miner.h>
#include <pow.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <streams.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <util/threadnames.h>
#include <util/time.h>
#include <validation.h>
#include <version.h>

#include <crypto/bsty/bsty_hash.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>

#ifdef WIN32
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace node {

namespace {

//! Text placed in the coinbase scriptSig of blocks found by the wallet.
const std::vector<unsigned char> COINBASE_TAG{'/', 'B', 'S', 'T', 'Y', '-', 'w', 'a', 'l', 'l', 'e', 't', '/'};

//! Re-check the tip and the template after this many hashes (~0.1-0.3 s).
constexpr uint32_t CHECK_EVERY = 128;
//! Rebuild the template after this long if the mempool changed.
constexpr auto TEMPLATE_MAX_AGE = std::chrono::seconds{30};
//! Always rebuild the template after this long (fresh nTime).
constexpr auto TEMPLATE_REFRESH = std::chrono::seconds{120};

const char* g_sha_path = nullptr;
std::once_flag g_sha_once;

void LowerThreadPriority()
{
#ifdef WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 19);
#endif
}

inline uint32_t ReadLE32(const unsigned char* p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

const bsty_impl_t* Impl(const void* p) { return static_cast<const bsty_impl_t*>(p); }

} // namespace

InternalMiner::InternalMiner(NodeContext& node) : m_node(node) {}

InternalMiner::~InternalMiner()
{
    Stop();
}

int InternalMiner::HardwareThreads()
{
    const unsigned n = std::thread::hardware_concurrency();
    return n ? static_cast<int>(n) : 1;
}

void InternalMiner::SetState(const std::string& s)
{
    LOCK(m_mutex);
    m_state = s;
}

bool InternalMiner::Start(int threads, const CScript& coinbase_script, const std::string& address, std::string& error)
{
    LOCK(m_control);
    StopLocked();
    if (!m_node.chainman || !m_node.mempool) {
        error = "node is not ready";
        return false;
    }
    if (coinbase_script.empty()) {
        error = "no payout address";
        return false;
    }

    // Hardware SHA must be switched on before any hashing thread exists.
    std::call_once(g_sha_once, [] { g_sha_path = bsty_sha_hw_enable(1); });

    const bsty_impl_t* impl = bsty_impl_best();
    if (!impl) {
        error = "no usable hash implementation for this CPU";
        return false;
    }
    {
        // Known-answer self-test against vectors made with the consensus code.
        bsty_mem_t mem;
        if (bsty_mem_alloc(&mem, BSTY_HUGEPAGES_OFF)) {
            error = "out of memory";
            return false;
        }
        const int fails = bsty_selftest(impl, &mem);
        bsty_mem_free(&mem);
        if (fails) {
            error = strprintf("self-test failed for the %s code path; refusing to mine", impl->name);
            return false;
        }
    }

    if (threads <= 0) threads = HardwareThreads();
    threads = std::min(threads, 256);

    m_impl = impl;
    m_code_path = impl->name;
    m_sha_path = g_sha_path ? g_sha_path : "portable";
    m_script = coinbase_script;
    m_address = address;
    m_num_threads = threads;
    m_hashes = std::make_unique<std::atomic<uint64_t>[]>(threads);
    for (int i = 0; i < threads; ++i) m_hashes[i] = 0;
    m_started = GetTime<std::chrono::seconds>().count();
    {
        LOCK(m_mutex);
        m_state = "starting";
        m_hashrate = 0;
        m_blocks_found = 0;
        m_blocks_stale = 0;
        m_error.clear();
    }
    m_stop = false;
    m_running = true;
    m_stats_thread = std::thread([this] { StatsThread(); });
    for (int i = 0; i < threads; ++i) {
        m_threads.emplace_back([this, i] { MinerThread(i); });
    }
    LogPrintf("InternalMiner: started %d thread%s (%s code path, SHA-256 %s), paying to %s\n",
              threads, threads == 1 ? "" : "s", m_code_path, m_sha_path, address);
    return true;
}

void InternalMiner::Stop()
{
    LOCK(m_control);
    StopLocked();
}

void InternalMiner::StopLocked()
{
    if (!m_running && m_threads.empty() && !m_stats_thread.joinable()) return;
    m_stop = true;
    for (auto& t : m_threads) {
        if (t.joinable()) t.join();
    }
    m_threads.clear();
    if (m_stats_thread.joinable()) m_stats_thread.join();
    if (m_running) LogPrintf("InternalMiner: stopped\n");
    m_running = false;
    LOCK(m_mutex);
    m_hashrate = 0;
    if (m_error.empty()) m_state = "stopped";
}

InternalMinerStatus InternalMiner::GetStatus() const
{
    InternalMinerStatus st;
    st.running = m_running;
    st.threads = m_running ? m_num_threads : 0;
    if (m_hashes) {
        for (int i = 0; i < m_num_threads; ++i) st.total_hashes += m_hashes[i].load(std::memory_order_relaxed);
    }
    st.address = m_address;
    st.code_path = m_code_path;
    st.sha_path = m_sha_path;
    st.started = m_running ? m_started : 0;
    LOCK(m_mutex);
    st.hashrate = m_hashrate;
    st.blocks_found = m_blocks_found;
    st.blocks_stale = m_blocks_stale;
    st.last_block_hash = m_last_block_hash;
    st.last_block_time = m_last_block_time;
    st.last_block_height = m_last_block_height;
    st.state = m_error.empty() ? m_state : "error: " + m_error;
    return st;
}

bool InternalMiner::ReadyToMine(std::string& why) const
{
    ChainstateManager& chainman = *m_node.chainman;
    // Like getblocktemplate: test chains may mine alone, mainnet needs peers.
    if (chainman.GetParams().IsTestChain()) return true;

    if (!m_node.connman || m_node.connman->GetNodeCount(ConnectionDirection::Both) == 0) {
        why = "waiting for peers";
        return false;
    }
    int tip_height, best_header_height;
    bool ibd;
    {
        LOCK(cs_main);
        ibd = chainman.ActiveChainstate().IsInitialBlockDownload();
        tip_height = chainman.ActiveChain().Height();
        best_header_height = chainman.m_best_header ? chainman.m_best_header->nHeight : tip_height;
    }
    if (!ibd) return true;

    // The tip is old (no block for a day or more). Mining is still allowed if
    // we already have everything our peers know, so a stalled chain can be
    // restarted from the wallet.
    if (best_header_height > tip_height) {
        why = "waiting for chain sync";
        return false;
    }
    std::vector<CNodeStats> stats;
    m_node.connman->GetNodeStats(stats);
    int peers_height = 0;
    for (const auto& s : stats) peers_height = std::max(peers_height, s.m_starting_height);
    if (peers_height > tip_height) {
        why = "waiting for chain sync";
        return false;
    }
    return true;
}

void InternalMiner::StatsThread()
{
    util::ThreadRename("bstyminer-stats");
    using clock = std::chrono::steady_clock;
    std::deque<std::pair<clock::time_point, uint64_t>> samples;
    while (!m_stop) {
        uint64_t total = 0;
        for (int i = 0; i < m_num_threads; ++i) total += m_hashes[i].load(std::memory_order_relaxed);
        const auto now = clock::now();
        samples.emplace_back(now, total);
        while (samples.size() > 2 && now - samples.front().first > std::chrono::seconds{10}) samples.pop_front();
        if (samples.size() >= 2) {
            const double dt = std::chrono::duration<double>(samples.back().first - samples.front().first).count();
            if (dt > 0) {
                LOCK(m_mutex);
                m_hashrate = static_cast<double>(samples.back().second - samples.front().second) / dt;
            }
        }
        for (int i = 0; i < 10 && !m_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
}

void InternalMiner::MinerThread(int id)
{
    util::ThreadRename(strprintf("bstyminer.%d", id));
    LowerThreadPriority();

    const bsty_impl_t* impl = Impl(m_impl);
    bsty_mem_t mem;
    if (bsty_mem_alloc(&mem, BSTY_HUGEPAGES_AUTO)) {
        LOCK(m_mutex);
        m_error = "out of memory for mining scratchpad";
        return;
    }

    ChainstateManager& chainman = *m_node.chainman;
    const Consensus::Params& consensus = chainman.GetConsensus();
    uint32_t extranonce = 0;
    std::string last_state;

    while (!m_stop) {
        std::string why;
        if (!ReadyToMine(why)) {
            if (id == 0 && why != last_state) {
                SetState(why);
                last_state = why;
            }
            for (int i = 0; i < 10 && !m_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds{100});
            continue;
        }
        if (id == 0 && last_state != "mining") {
            SetState("mining");
            last_state = "mining";
        }

        std::unique_ptr<CBlockTemplate> tmpl;
        try {
            tmpl = BlockAssembler{chainman.ActiveChainstate(), m_node.mempool.get()}.CreateNewBlock(m_script);
        } catch (const std::exception& e) {
            LogPrintf("InternalMiner: could not create block template: %s\n", e.what());
        }
        if (!tmpl) {
            for (int i = 0; i < 20 && !m_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds{100});
            continue;
        }
        CBlock& block = tmpl->block;
        const unsigned int mempool_updates = m_node.mempool->GetTransactionsUpdated();
        const auto template_time = std::chrono::steady_clock::now();

        int height;
        {
            LOCK(cs_main);
            const CBlockIndex* prev = chainman.m_blockman.LookupBlockIndex(block.hashPrevBlock);
            if (!prev) continue;
            height = prev->nHeight + 1;
        }

        // Unique coinbase per thread and template: BIP34 height, extranonce, tag.
        ++extranonce;
        CMutableTransaction coinbase{*block.vtx[0]};
        coinbase.vin[0].scriptSig = CScript() << height
                                              << CScriptNum(static_cast<int64_t>((uint32_t(id) << 24) | (extranonce & 0xffffff)))
                                              << COINBASE_TAG;
        block.vtx[0] = MakeTransactionRef(std::move(coinbase));
        block.hashMerkleRoot = BlockMerkleRoot(block);

        unsigned char header[BSTY_HEADER_SIZE];
        {
            CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
            ss << block.GetBlockHeader();
            if (ss.size() != BSTY_HEADER_SIZE) {
                LOCK(m_mutex);
                m_error = "unexpected block header size";
                break;
            }
            std::memcpy(header, ss.data(), BSTY_HEADER_SIZE);
        }
        unsigned char target[32];
        {
            bool negative, overflow;
            arith_uint256 t;
            t.SetCompact(block.nBits, &negative, &overflow);
            if (negative || overflow || t == 0) continue;
            const uint256 tu = ArithToUint256(t);
            std::memcpy(target, tu.begin(), 32);
        }
        const uint32_t target_hi = ReadLE32(target + 28);

        unsigned char hash[BSTY_HASH_SIZE];
        uint32_t nonce = 0;
        bool rebuild = false;
        while (!m_stop && !rebuild) {
            header[76] = uint8_t(nonce);
            header[77] = uint8_t(nonce >> 8);
            header[78] = uint8_t(nonce >> 16);
            header[79] = uint8_t(nonce >> 24);
            impl->hash(&mem, header, hash);
            m_hashes[id].fetch_add(1, std::memory_order_relaxed);

            if (ReadLE32(hash + 28) <= target_hi && bsty_hash_le_target(hash, target)) {
                block.nNonce = nonce;
                // Never trust the optimized code alone: re-check with consensus code.
                if (!CheckProofOfWork(block.GetPoWHash(), block.nBits, consensus)) {
                    LogPrintf("InternalMiner: optimized hash disagrees with the consensus hash (nonce %u, %s code path); stopping\n",
                              nonce, impl->name);
                    LOCK(m_mutex);
                    m_error = "hash mismatch with consensus code (CPU instability?)";
                    m_stop = true;
                    break;
                }
                auto shared_block = std::make_shared<const CBlock>(block);
                bool new_block{false};
                const bool accepted = chainman.ProcessNewBlock(shared_block, /*force_processing=*/true, /*min_pow_checked=*/true, &new_block);
                bool in_chain;
                {
                    // Count it as found if it made it into the active chain
                    // (a later block may already have been built on top).
                    LOCK(cs_main);
                    const CBlockIndex* index = chainman.m_blockman.LookupBlockIndex(shared_block->GetHash());
                    in_chain = index && chainman.ActiveChain().Contains(index);
                }
                {
                    LOCK(m_mutex);
                    if (accepted && new_block && in_chain) {
                        ++m_blocks_found;
                        m_last_block_hash = shared_block->GetHash().GetHex();
                        m_last_block_time = GetTime<std::chrono::seconds>().count();
                        m_last_block_height = height;
                    } else {
                        ++m_blocks_stale;
                    }
                }
                if (accepted && new_block && in_chain) {
                    LogPrintf("InternalMiner: found block %d %s\n", height, shared_block->GetHash().GetHex());
                } else {
                    LogPrintf("InternalMiner: found block %d %s but it is not in the active chain (another block won the race)\n",
                              height, shared_block->GetHash().GetHex());
                }
                rebuild = true;
                break;
            }

            if (++nonce == 0) break;   // nonce space exhausted: new template
            if ((nonce % CHECK_EVERY) == 0) {
                const bool tip_changed = WITH_LOCK(cs_main, return chainman.ActiveChain().Tip()->GetBlockHash() != block.hashPrevBlock);
                if (tip_changed) {
                    rebuild = true;
                } else {
                    const auto age = std::chrono::steady_clock::now() - template_time;
                    if ((age > TEMPLATE_MAX_AGE && m_node.mempool->GetTransactionsUpdated() != mempool_updates) ||
                        age > TEMPLATE_REFRESH) {
                        rebuild = true;   // include new transactions / keep nTime fresh
                    } else if ((nonce % (CHECK_EVERY * 16)) == 0 && !ReadyToMine(why)) {
                        rebuild = true;
                    }
                }
            }
        }
    }
    bsty_mem_free(&mem);
}

} // namespace node
