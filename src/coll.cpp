// F5 barrier: quiet, then a dissemination barrier (Hensgen, Finkel & Manber
// 1988). In round k every PE signals the PE 2^k to its right and waits for the
// one 2^k to its left; after ceil(log2 N) rounds everyone has heard from
// everyone, with no coordinator. The signals also carry the smallest and
// largest malloc/free hash seen so far, so a heap mismatch reaches every PE.
#include "internal.h"

#include <algorithm>
#include <string.h>

// Start a collective: its number and the members taking part. After a view
// change the first collective returns PGAS_ERR_VIEW_CHANGED on every survivor
// and numbering restarts, so all survivors line up again. g.mu held.
static int coll_begin(std::unique_lock<std::mutex> &lk, uint64_t &seq, std::vector<int> &live) {
    (void)lk;
    if (g.fenced) return PGAS_ERR_STALE_EPOCH;
    if (g.no_quorum) return PGAS_ERR_NO_QUORUM;
    if (g.coll_epoch != g.epoch) {
        g.coll_epoch = g.epoch;
        g.coll_seq = 0;
        g.inbox.erase(g.inbox.begin(), g.inbox.lower_bound(CollKey(g.coll_epoch, 0, 0, 0)));
        return PGAS_ERR_VIEW_CHANGED;
    }
    seq = g.coll_seq++;
    for (int pe = 0; pe < g.n; pe++)
        if (g.live & bit(pe)) live.push_back(pe);
    return PGAS_OK;
}

static void coll_send(int pe, uint64_t seq, int round, const void *data, size_t len) {
    Msg m = new_msg(OP_COLL);
    m.epoch = g.coll_epoch;
    m.seq = seq;
    m.offset = round;
    send_msg(pe, m, data, len);
}

static int coll_recv(int pe, uint64_t seq, int round, std::vector<char> &out) {
    std::unique_lock<std::mutex> lk(g.mu);
    CollKey key(g.coll_epoch, seq, round, pe);
    bool ok = wait_ms(lk, g.c.op_timeout_ms, [&] {
        return g.inbox.count(key) || g.no_quorum || g.fenced || g.epoch != g.coll_epoch || (g.left & bit(pe));
    });
    auto it = g.inbox.find(key);
    if (it != g.inbox.end()) {
        out.swap(it->second);
        g.inbox.erase(it);
        return PGAS_OK;
    }
    if (g.fenced) return PGAS_ERR_STALE_EPOCH;
    if (g.no_quorum) return PGAS_ERR_NO_QUORUM;
    if (g.epoch != g.coll_epoch) return PGAS_ERR_VIEW_CHANGED;
    if (g.left & bit(pe)) return PGAS_ERR_ARG;      // it finalized and we didn't
    (void)ok;
    return PGAS_ERR_TIMEOUT;
}

extern "C" int pgas_barrier_all(void) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "barrier: pgas_init has not been called");
    int err = wait_quiet();
    if (err) return fail(err, "barrier: our outstanding puts did not complete");

    uint64_t seq, hash;
    std::vector<int> live;
    {
        std::unique_lock<std::mutex> lk(g.mu);
        uint32_t before = g.coll_epoch;
        err = coll_begin(lk, seq, live);
        if (err == PGAS_ERR_VIEW_CHANGED)
            return fail(err, "barrier: the group changed since our last collective (view %u -> %u, members now %s). "
                             "Telling the program once; call the barrier again",
                        before, g.epoch, pe_set(g.live).c_str());
        if (err) return fail(err, "barrier refused");
        hash = g.heap_hash;
    }
    int n = live.size();
    int i = std::find(live.begin(), live.end(), g.me) - live.begin();
    int rounds = n > 1 ? 64 - __builtin_clzll(n - 1) : 0;
    unsigned long long num = g.barriers + 1;
    double t = pgas_wtime();
    if (tracing())
        trace("barrier %llu: %d PEs %s, our puts are all confirmed. No coordinator: %d round(s) of signals", num, n,
              pe_set(g.live).c_str(), rounds);

    uint64_t lo = hash, hi = hash;
    std::vector<char> in;
    int round = 0;
    for (int d = 1; d < n; d *= 2, round++) {
        int to = live[(i + d) % n], from = live[(i - d + n) % n];
        if (tracing()) trace("barrier %llu round %d: tell PE %d we're here, wait for PE %d", num, round, to, from);
        uint64_t mine[2] = {lo, hi};
        coll_send(to, seq, round, mine, sizeof mine);
        err = coll_recv(from, seq, round, in);
        if (err) return fail(err, "barrier %llu round %d: waiting for PE %d", num, round, from);
        if (in.size() == sizeof mine) {
            uint64_t theirs[2];
            memcpy(theirs, in.data(), sizeof theirs);
            lo = std::min(lo, theirs[0]);
            hi = std::max(hi, theirs[1]);
        }
    }
    g.barriers++;
    if (lo != hi)
        return fail(PGAS_ERR_HEAP_MISMATCH,
                    "barrier %llu: the PEs made different pgas_malloc/pgas_free calls (sizes or order differ), so "
                    "their heap offsets no longer match", num);
    if (tracing()) trace("barrier %llu: everyone arrived (%.3f ms), heaps match", num, (pgas_wtime() - t) * 1000);
    return set_error(PGAS_OK);
}

// every member sends its data to every member (used by pgas_check_replicas)
int exchange(const void *mine, size_t len, std::vector<std::vector<char>> &all) {
    uint64_t seq;
    std::vector<int> live;
    {
        std::unique_lock<std::mutex> lk(g.mu);
        int err = coll_begin(lk, seq, live);
        if (err) return err;
    }
    for (int pe : live)
        if (pe != g.me) coll_send(pe, seq, 0, mine, len);
    for (int pe : live) {
        std::vector<char> buf((const char *)mine, (const char *)mine + len);
        if (pe != g.me) {
            int err = coll_recv(pe, seq, 0, buf);
            if (err) return err;
        }
        all.push_back(buf);
    }
    return PGAS_OK;
}
