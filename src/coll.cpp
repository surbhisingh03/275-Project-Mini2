// Collectives. There is no root process, all PEs do the same thing.
#include "internal.h"

#include <algorithm>
#include <string.h>

// Somebody died. Wait until the survivors agree on who, then restart the
// collective numbering so we all start from 0 again. Needs g.mu.
static int switch_epoch(std::unique_lock<std::mutex> &lk) {
    bool ok = wait_for(lk, [] { return g.isolated || g.epoch == (uint32_t)count_bits(g.dead); });
    if (g.isolated) return PGAS_ERR_ISOLATED;
    if (!ok) return PGAS_ERR_TIMEOUT;
    g.coll_epoch = g.epoch;
    g.coll_seq = 0;
    g.inbox.erase(g.inbox.begin(), g.inbox.lower_bound(CollKey(g.coll_epoch, 0, 0, 0)));
    return PGAS_ERR_PEER_DEAD;
}

// get a number for this collective and the list of PEs taking part
static int coll_begin(uint64_t &seq, std::vector<int> &live) {
    if (!g.ready) return PGAS_ERR_STATE;
    std::unique_lock<std::mutex> lk(g.mu);
    if (g.isolated) return PGAS_ERR_ISOLATED;
    if (g.coll_epoch != (uint32_t)count_bits(g.dead)) return switch_epoch(lk);
    seq = g.coll_seq++;
    for (int pe = 0; pe < g.n; pe++)
        if (!(g.dead & bit(pe))) live.push_back(pe);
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
    wait_for(lk, [&] {
        return g.inbox.count(key) || g.isolated || (g.left & bit(pe)) ||
               g.coll_epoch != (uint32_t)count_bits(g.dead);
    });
    auto it = g.inbox.find(key);
    if (it != g.inbox.end()) {
        out.swap(it->second);
        g.inbox.erase(it);
        return PGAS_OK;
    }
    if (g.isolated) return PGAS_ERR_ISOLATED;
    if (g.coll_epoch != (uint32_t)count_bits(g.dead)) return switch_epoch(lk);
    if (g.left & bit(pe)) return PGAS_ERR_MISMATCH;     // it finalized, we didn't
    return PGAS_ERR_TIMEOUT;
}

// Dissemination barrier: in round k send to the PE 2^k to the right and wait
// for the one 2^k to the left. Takes ceil(log2 n) rounds.
extern "C" int pgas_barrier_all(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    int err = wait_inflight();
    if (err) return set_error(err);

    uint64_t seq;
    std::vector<int> live;
    err = coll_begin(seq, live);
    if (err) return set_error(err);

    int n = live.size();
    int i = std::find(live.begin(), live.end(), g.me) - live.begin();
    std::vector<char> tmp;
    int round = 0;
    double t = pgas_wtime();
    unsigned long long num = g.barriers + 1;    // the same on every PE
    if (tracing())
        trace("barrier %llu: %d PEs, our puts are all confirmed. No leader: %d round(s) of signals", num, n,
              n > 1 ? 64 - __builtin_clzll(n - 1) : 0);
    for (int d = 1; d < n; d *= 2) {
        if (tracing())
            trace("barrier %llu round %d: tell PE %d we're here, wait for PE %d", num, round,
                  live[(i + d) % n], live[(i - d + n) % n]);
        coll_send(live[(i + d) % n], seq, round, NULL, 0);
        err = coll_recv(live[(i - d + n) % n], seq, round, tmp);
        if (err) {
            if (tracing()) trace("barrier %llu: %s", num, pgas_errmsg(err));
            return set_error(err);
        }
        round++;
    }
    if (tracing())
        trace("barrier %llu: everyone arrived (%.3f ms)", num, (pgas_wtime() - t) * 1000);
    g.barriers++;
    return set_error(PGAS_OK);
}

// everybody sends their data to everybody
int exchange(const void *mine, size_t len, std::vector<std::vector<char>> &all) {
    uint64_t seq;
    std::vector<int> live;
    int err = coll_begin(seq, live);
    if (err) return err;
    for (int pe : live)
        if (pe != g.me) coll_send(pe, seq, 0, mine, len);
    for (int pe : live) {
        std::vector<char> buf((const char *)mine, (const char *)mine + len);
        if (pe != g.me) {
            err = coll_recv(pe, seq, 0, buf);
            if (err) return err;
            if (buf.size() != len) return PGAS_ERR_MISMATCH;
        }
        all.push_back(buf);
    }
    return PGAS_OK;
}

extern "C" int pgas_broadcast(void *dest, const void *src, size_t nbytes, int root) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    if (root < 0 || root >= g.n) return set_error(PGAS_ERR_PE);
    if (nbytes > MAX_MSG || (nbytes && (!dest || (root == g.me && !src))))
        return set_error(PGAS_ERR_ARG);
    uint64_t seq;
    std::vector<int> live;
    int err = coll_begin(seq, live);
    if (err) return set_error(err);
    if (!pgas_is_alive(root)) return set_error(PGAS_ERR_PEER_DEAD);

    if (g.me == root) {
        if (tracing())
            trace("broadcast: sending %zu bytes %s to the other %zu PE(s)", nbytes, preview(src, nbytes).c_str(),
                  live.size() - 1);
        for (int pe : live)
            if (pe != root) coll_send(pe, seq, 0, src, nbytes);
        if (nbytes) memmove(dest, src, nbytes);
        return set_error(PGAS_OK);
    }
    std::vector<char> buf;
    err = coll_recv(root, seq, 0, buf);
    if (!err && buf.size() != nbytes) err = PGAS_ERR_MISMATCH;
    if (!err && nbytes) memcpy(dest, buf.data(), nbytes);
    if (tracing() && !err)
        trace("broadcast: got %zu bytes %s from PE %d", nbytes, preview(dest, nbytes).c_str(), root);
    return set_error(err);
}

// All PEs combine the values in the same order, so doubles come out identical.
template <class T, class F>
static int reduce(const char *name, T *dest, const T *src, int nelems, F combine) {
    if (nelems < 0 || !dest || !src || nelems * sizeof(T) > MAX_MSG) return set_error(PGAS_ERR_ARG);
    std::vector<std::vector<char>> all;
    if (tracing()) trace("%s: sending our %d value(s) to every PE, each PE combines them itself", name, nelems);
    int err = exchange(src, nelems * sizeof(T), all);
    if (err) return set_error(err);
    for (size_t p = 0; p < all.size(); p++) {
        const T *v = (const T *)all[p].data();
        for (int i = 0; i < nelems; i++) dest[i] = p == 0 ? v[i] : combine(dest[i], v[i]);
    }
    if (tracing() && nelems > 0)
        trace("%s: combined %zu PEs' values, first result %s", name, all.size(), std::to_string(dest[0]).c_str());
    return set_error(PGAS_OK);
}

extern "C" int pgas_int64_sum_to_all(int64_t *dest, const int64_t *src, int n) {
    return reduce("sum_to_all", dest, src, n, [](int64_t a, int64_t b) { return a + b; });
}
extern "C" int pgas_int64_min_to_all(int64_t *dest, const int64_t *src, int n) {
    return reduce("min_to_all", dest, src, n, [](int64_t a, int64_t b) { return a < b ? a : b; });
}
extern "C" int pgas_int64_max_to_all(int64_t *dest, const int64_t *src, int n) {
    return reduce("max_to_all", dest, src, n, [](int64_t a, int64_t b) { return a > b ? a : b; });
}
extern "C" int pgas_double_sum_to_all(double *dest, const double *src, int n) {
    return reduce("double_sum_to_all", dest, src, n, [](double a, double b) { return a + b; });
}
