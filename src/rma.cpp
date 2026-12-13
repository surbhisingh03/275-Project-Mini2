// F3 puts and gets, F4 atomics, F5 quiet/fence/wait_until.
//
// Every remote operation gets a request id (seq) and is kept until answered,
// so it can be sent again after rpc_timeout_ms or to a new primary after a
// failover. The owner remembers the last id it applied from each writer and
// drops repeats (F11), so a resent fetch_add is never counted twice.
#include "internal.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

// the checks every call makes (F3/F12 errors)
static int check(const void *ptr, size_t len, int pe, uint64_t *off, const char *what) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "%s: pgas_init has not been called", what);
    if (pe < 0 || pe >= g.n)
        return fail(PGAS_ERR_PE, "%s to PE %d: the config has %d PEs, numbered 0..%d", what, pe, g.n, g.n - 1);
    const char *p = (const char *)ptr;
    if (!p || p < g.heap || p >= g.heap + g.heap_size)
        return fail(PGAS_ERR_NOT_SYMMETRIC,
                    "%s: address %p is not in the symmetric heap; only memory from pgas_malloc exists on every PE",
                    what, ptr);
    *off = p - g.heap;
    if (len > g.heap_size - *off)
        return fail(PGAS_ERR_OUT_OF_BOUNDS, "%s: offset %llu + %zu bytes runs past the end of the %zu MB heap", what,
                    (unsigned long long)*off, len, g.heap_size >> 20);
    return PGAS_OK;
}

// Which PE serves partition lpe now. Waits while a failover is being handled,
// so new writes can't overtake resent ones. g.mu held.
static int route(std::unique_lock<std::mutex> &lk, int lpe, int *host) {
    int64_t start = now_ms(), deadline = start + g.c.op_timeout_ms;
    while (true) {
        if (g.fenced) return PGAS_ERR_STALE_EPOCH;
        if (g.no_quorum) return PGAS_ERR_NO_QUORUM;
        if (g.routed_epoch == g.epoch && lease_ok()) break;
        if (now_ms() > deadline) return PGAS_ERR_TIMEOUT;
        g.cv.wait_for(lk, std::chrono::milliseconds(5));
    }
    if (tracing() && now_ms() - start > 20)
        trace("waited %lld ms (view change / lease check) before sending", (long long)(now_ms() - start));
    if (!g.c.replication) {
        if (!(g.live & bit(lpe))) return PGAS_ERR_PEER_DOWN;
        *host = lpe;
        return PGAS_OK;
    }
    *host = host_of(lpe, g.routed_live);
    return PGAS_OK;
}

static std::string via(int lpe, int host) {
    if (host == lpe) return "";
    return " (PE " + std::to_string(lpe) + "'s partition is served by PE " + std::to_string(host) + " now)";
}

// wait for the answer to request seq
static int wait_request(uint64_t seq, int64_t *value, int64_t *value2) {
    std::unique_lock<std::mutex> lk(g.mu);
    int64_t deadline = now_ms() + g.c.op_timeout_ms;
    while (true) {
        auto it = g.requests.find(seq);
        if (it == g.requests.end()) return PGAS_ERR_TIMEOUT;
        Request &r = it->second;
        int err = -1;
        if (r.done) {
            err = r.err;
            if (value) *value = r.value;
            if (value2) *value2 = r.value2;
        } else if (g.fenced) {
            err = PGAS_ERR_STALE_EPOCH;
        } else if (g.no_quorum) {
            err = PGAS_ERR_NO_QUORUM;
        } else if (now_ms() > deadline) {
            err = PGAS_ERR_TIMEOUT;
        }
        if (err >= 0) {
            g.requests.erase(it);
            return err;
        }
        g.cv.wait_for(lk, std::chrono::milliseconds(20));
    }
}

// sync replication: our own writes count as done once the backup confirmed
static int wait_local_backup() {
    std::unique_lock<std::mutex> lk(g.mu);
    bool ok = wait_ms(lk, g.c.op_timeout_ms, [] { return g.rep_local == 0 || g.no_quorum || g.fenced; });
    if (g.fenced) return PGAS_ERR_STALE_EPOCH;
    if (g.no_quorum) return PGAS_ERR_NO_QUORUM;
    return ok ? PGAS_OK : PGAS_ERR_TIMEOUT;
}

void finish_request(int src, const Msg &m, const char *data) {
    std::lock_guard<std::mutex> lk(g.mu);
    auto it = g.requests.find(m.seq);
    if (it == g.requests.end() || it->second.done) return;     // late or duplicate answer
    Request &r = it->second;
    r.err = m.code;
    r.value = m.a;
    r.value2 = m.b;
    if (m.op == OP_GET_REPLY && !m.code) {
        if ((int64_t)m.len == r.msg.a) memcpy(r.dest, data, m.len);
        else r.err = PGAS_ERR_OUT_OF_BOUNDS;
    }
    if (m.code == PGAS_ERR_STALE_EPOCH && !g.fenced) {
        g.fenced = true;
        note("PE %d refused our request: the group removed us while we were unreachable. We are a zombie now and "
             "stop (PGAS_ERR_STALE_EPOCH)", src);
    }
    if (tracing()) {
        if (m.code) trace("<- reply from PE %d to request #%llu: %s", src, (unsigned long long)m.seq,
                          pgas_errname(m.code));
        else if (m.op == OP_PUT_ACK)
            trace("<- ACK from PE %d: put #%llu (offset %llu) is in its memory%s", src, (unsigned long long)m.seq,
                  (unsigned long long)r.msg.offset,
                  g.c.replication && g.c.sync ? " and in its backup's" : "");
        else if (m.op == OP_GET_REPLY)
            trace("<- GET reply from PE %d: %llu bytes %s", src, (unsigned long long)m.len, preview(data, m.len).c_str());
        else trace("<- reply from PE %d: old value %lld", src, (long long)m.a);
    }
    r.done = true;
    if (r.nbi) {
        if (r.err && !g.nbi_error) g.nbi_error = r.err;
        if (g.inflight[r.host] > 0) g.inflight[r.host]--;
        g.requests.erase(it);
    }
    g.cv.notify_all();
}

// ---- puts and gets ----

static int put(void *dest, const void *source, size_t nbytes, int pe, bool nbi) {
    const char *what = nbi ? "put_nbi" : "put";
    uint64_t off;
    int err = check(dest, nbytes, pe, &off, what);
    if (err) return err;
    if (nbytes && !source) return fail(PGAS_ERR_ARG, "%s: the source buffer is NULL", what);
    const char *src = (const char *)source;
    std::vector<uint64_t> seqs;
    bool local_write = false;

    for (size_t done = 0; done < nbytes && !err; done += g.c.chunk) {
        size_t len = std::min(g.c.chunk, nbytes - done);
        Msg m = new_msg(OP_PUT);
        m.lpe = pe;
        m.offset = off + done;
        int host = -1;
        {
            std::unique_lock<std::mutex> lk(g.mu);
            err = route(lk, pe, &host);
            if (err) break;
            if (host != g.me && nbi && g.inflight[host] >= g.c.max_inflight) {
                if (tracing())
                    trace("put_nbi: already %d unconfirmed puts to PE %d (max_inflight): waiting for one to finish",
                          g.inflight[host], host);
                if (!wait_ms(lk, g.c.op_timeout_ms, [&] {
                        return g.inflight[host] < g.c.max_inflight || g.no_quorum || g.fenced;
                    }))
                    err = PGAS_ERR_TIMEOUT;
                if (g.no_quorum) err = PGAS_ERR_NO_QUORUM;
                if (g.fenced) err = PGAS_ERR_STALE_EPOCH;
                if (err) break;
            }
            m.seq = g.next_seq++;
            if (host != g.me) {
                Request &r = g.requests[m.seq];
                r.lpe = pe;
                r.host = host;
                r.msg = m;
                r.msg.len = len;
                r.data.assign(src + done, src + done + len);
                r.nbi = nbi;
                r.sent_ms = now_ms();
                if (nbi) g.inflight[host]++;
            }
        }
        if (host == g.me) {
            if (tracing())
                trace("%s %zu bytes into PE %d's partition at offset %llu %s: that is us, plain memory copy%s", what,
                      len, pe, (unsigned long long)m.offset, preview(src + done, len).c_str(),
                      g.c.replication ? ", then copied to our backup" : "");
            m.len = len;
            int64_t v, v2;
            err = memory_local(pe, m, src + done, &v, &v2, nullptr);
            local_write = true;
            continue;
        }
        if (tracing()) {
            if (nbi)
                trace("put_nbi %zu bytes -> PE %d at offset %llu %s%s. Returns now: no guarantee until quiet", len, host,
                      (unsigned long long)m.offset, preview(src + done, len).c_str(), via(pe, host).c_str());
            else
                trace("put %zu bytes -> PE %d at offset %llu %s%s. Waiting for the ACK; PE %d's program is not involved",
                      len, host, (unsigned long long)m.offset, preview(src + done, len).c_str(), via(pe, host).c_str(),
                      host);
        }
        send_msg(host, m, src + done, len);
        if (!nbi) seqs.push_back(m.seq);
    }
    for (uint64_t seq : seqs) {
        if (!err) {
            err = wait_request(seq, nullptr, nullptr);
        } else {
            std::lock_guard<std::mutex> lk(g.mu);
            g.requests.erase(seq);
        }
    }
    if (!err && !nbi && local_write && g.c.replication && g.c.sync) err = wait_local_backup();
    if (err) return fail(err, "%s to PE %d failed", what, pe);
    return set_error(PGAS_OK);
}

extern "C" int pgas_put(void *dest, const void *src, size_t nbytes, int pe) {
    return put(dest, src, nbytes, pe, false);
}

extern "C" int pgas_put_nbi(void *dest, const void *src, size_t nbytes, int pe) {
    return put(dest, src, nbytes, pe, true);
}

extern "C" int pgas_get(void *dest, const void *source, size_t nbytes, int pe) {
    uint64_t off;
    int err = check(source, nbytes, pe, &off, "get");
    if (err) return err;
    if (nbytes && !dest) return fail(PGAS_ERR_ARG, "get: the destination buffer is NULL");
    std::vector<uint64_t> seqs;
    for (size_t done = 0; done < nbytes && !err; done += g.c.chunk) {
        size_t len = std::min(g.c.chunk, nbytes - done);
        Msg m = new_msg(OP_GET);
        m.lpe = pe;
        m.offset = off + done;
        m.a = len;
        int host = -1;
        {
            std::unique_lock<std::mutex> lk(g.mu);
            err = route(lk, pe, &host);
            if (err) break;
            m.seq = g.next_seq++;
            if (host != g.me) {
                Request &r = g.requests[m.seq];
                r.lpe = pe;
                r.host = host;
                r.msg = m;
                r.dest = (char *)dest + done;
                r.sent_ms = now_ms();
            }
        }
        if (host == g.me) {
            int64_t v, v2;
            err = memory_local(pe, m, nullptr, &v, &v2, (char *)dest + done);
            if (tracing())
                trace("get %zu bytes from PE %d's partition at offset %llu: that is us, plain copy: %s", len, pe,
                      (unsigned long long)m.offset, preview((char *)dest + done, len).c_str());
            continue;
        }
        if (tracing())
            trace("get %zu bytes from PE %d at offset %llu%s -> request #%llu sent, waiting for the data", len, host,
                  (unsigned long long)m.offset, via(pe, host).c_str(), (unsigned long long)m.seq);
        send_msg(host, m);
        seqs.push_back(m.seq);
    }
    for (uint64_t seq : seqs) {
        if (!err) {
            err = wait_request(seq, nullptr, nullptr);
        } else {
            std::lock_guard<std::mutex> lk(g.mu);
            g.requests.erase(seq);
        }
    }
    if (err) return fail(err, "get from PE %d failed", pe);
    return set_error(PGAS_OK);
}

// ---- atomics ----

int64_t atomic_op(const void *dest, int kind, int64_t a, int64_t b, int pe, int64_t *value2) {
    std::string what = atomic_name(kind, a, b);
    bool lock_op = kind == A_TICKET || kind == A_TRYLOCK || kind == A_UNLOCK;
    uint64_t off;
    int err = check(dest, lock_op ? sizeof(pgas_lock_t) : 8, pe, &off, what.c_str());
    if (err) return 0;
    if (off % 8) {
        fail(PGAS_ERR_MISALIGNED, "%s: offset %llu is not a multiple of 8", what.c_str(), (unsigned long long)off);
        return 0;
    }
    Msg m = new_msg(OP_ATOMIC);
    m.lpe = pe;
    m.offset = off;
    m.code = kind;
    m.a = a;
    m.b = b;
    int host = -1;
    {
        std::unique_lock<std::mutex> lk(g.mu);
        err = route(lk, pe, &host);
        if (!err) {
            m.seq = g.next_seq++;
            if (host != g.me) {
                Request &r = g.requests[m.seq];
                r.lpe = pe;
                r.host = host;
                r.msg = m;
                r.sent_ms = now_ms();
            }
        }
    }
    int64_t old = 0, v2 = 0;
    if (!err && host == g.me) {
        err = memory_local(pe, m, nullptr, &old, &v2, nullptr);
        if (tracing() && !err && !lock_op)
            trace("%s on PE %d's partition at offset %llu: that is us, done here under the partition lock: %lld -> "
                  "%lld",
                  what.c_str(), pe, (unsigned long long)off, (long long)old,
                  (long long)(kind == A_ADD ? old + a : kind == A_SWAP ? a : kind == A_CSWAP && old == b ? a : old));
        if (!err && kind != A_FETCH && g.c.replication && g.c.sync) err = wait_local_backup();
    } else if (!err) {
        if (tracing() && !lock_op)
            trace("%s on PE %d at offset %llu%s -> request #%llu sent, waiting for the old value", what.c_str(), host,
                  (unsigned long long)off, via(pe, host).c_str(), (unsigned long long)m.seq);
        send_msg(host, m);
        err = wait_request(m.seq, &old, &v2);
    }
    if (value2) *value2 = v2;
    if (err) {
        fail(err, "%s on PE %d failed", what.c_str(), pe);
        return 0;
    }
    set_error(PGAS_OK);
    return old;
}

extern "C" int64_t pgas_fetch_add(int64_t *dest, int64_t value, int pe) {
    return atomic_op(dest, A_ADD, value, 0, pe, nullptr);
}
extern "C" int pgas_add(int64_t *dest, int64_t value, int pe) {
    atomic_op(dest, A_ADD, value, 0, pe, nullptr);
    return pgas_last_error();
}
extern "C" int64_t pgas_compare_swap(int64_t *dest, int64_t cond, int64_t value, int pe) {
    return atomic_op(dest, A_CSWAP, value, cond, pe, nullptr);
}
extern "C" int64_t pgas_swap(int64_t *dest, int64_t value, int pe) {
    return atomic_op(dest, A_SWAP, value, 0, pe, nullptr);
}
extern "C" int64_t pgas_atomic_fetch(const int64_t *dest, int pe) {
    return atomic_op(dest, A_FETCH, 0, 0, pe, nullptr);
}

// ---- quiet, fence, wait_until ----

int wait_quiet() {
    std::unique_lock<std::mutex> lk(g.mu);
    bool ok = wait_ms(lk, g.c.op_timeout_ms, [] {
        if (g.no_quorum || g.fenced) return true;
        if (g.rep_local) return false;
        for (int i = 0; i < g.n; i++)
            if (g.inflight[i]) return false;
        return true;
    });
    int err = g.fenced ? PGAS_ERR_STALE_EPOCH : g.no_quorum ? PGAS_ERR_NO_QUORUM : ok ? g.nbi_error : PGAS_ERR_TIMEOUT;
    g.nbi_error = 0;
    return err;
}

extern "C" int pgas_quiet(void) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "quiet: pgas_init has not been called");
    long n = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        for (int i = 0; i < g.n; i++) n += g.inflight[i];
        n += g.rep_local;
    }
    if (tracing()) {
        if (n) trace("quiet: waiting until our %ld unconfirmed put(s) are ACKed", n);
        else trace("quiet: nothing outstanding, every put is already confirmed");
    }
    double t = pgas_wtime();
    int err = wait_quiet();
    if (tracing() && n && !err)
        trace("quiet: done after %.3f ms; every earlier put is now in its target's memory", (pgas_wtime() - t) * 1000);
    if (err) return fail(err, "quiet failed");
    return set_error(PGAS_OK);
}

// F5 simple version: fence = quiet, stronger than OpenSHMEM requires
extern "C" int pgas_fence(void) {
    if (tracing()) trace("fence: implemented as quiet (wait for every earlier put), so later puts can't overtake them");
    return pgas_quiet();
}

static bool compare(int64_t x, int cmp, int64_t y) {
    switch (cmp) {
    case PGAS_CMP_EQ: return x == y;
    case PGAS_CMP_NE: return x != y;
    case PGAS_CMP_GT: return x > y;
    case PGAS_CMP_GE: return x >= y;
    case PGAS_CMP_LT: return x < y;
    case PGAS_CMP_LE: return x <= y;
    }
    return false;
}

extern "C" int pgas_wait_until(int64_t *ivar, int cmp, int64_t value) {
    uint64_t off;
    int err = check(ivar, 8, g.me, &off, "wait_until");
    if (err) return err;
    if (off % 8) return fail(PGAS_ERR_MISALIGNED, "wait_until: offset %llu is not a multiple of 8", (unsigned long long)off);
    if (cmp < PGAS_CMP_EQ || cmp > PGAS_CMP_LE) return fail(PGAS_ERR_ARG, "wait_until: unknown comparison %d", cmp);
    static const char *names[] = {"==", "!=", ">", ">=", "<", "<="};
    int64_t now = __atomic_load_n(ivar, __ATOMIC_ACQUIRE);
    bool already = compare(now, cmp, value);
    if (tracing()) {
        if (already) trace("wait_until: our offset %llu is already %lld (%s %lld)", (unsigned long long)off,
                           (long long)now, names[cmp], (long long)value);
        else trace("wait_until: watching our own offset %llu until it is %s %lld (now %lld); another PE has to put it",
                   (unsigned long long)off, names[cmp], (long long)value, (long long)now);
    }
    double t = pgas_wtime();
    int64_t deadline = now_ms() + g.c.op_timeout_ms;
    for (int spins = 0; !compare(__atomic_load_n(ivar, __ATOMIC_ACQUIRE), cmp, value); spins++) {
        if (spins < 1000) {
            std::this_thread::yield();
            continue;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.fenced) return fail(PGAS_ERR_STALE_EPOCH, "wait_until stopped");
        if (g.no_quorum) return fail(PGAS_ERR_NO_QUORUM, "wait_until stopped");
        if (now_ms() > deadline)
            return fail(PGAS_ERR_TIMEOUT, "wait_until: offset %llu never became %s %lld", (unsigned long long)off,
                        names[cmp], (long long)value);
    }
    if (tracing() && !already)
        trace("wait_until: offset %llu is now %lld after %.3f ms; another PE's put changed our memory",
              (unsigned long long)off, (long long)__atomic_load_n(ivar, __ATOMIC_ACQUIRE), (pgas_wtime() - t) * 1000);
    return set_error(PGAS_OK);
}

// ---- after a view change, and timeouts ----

struct Resend {
    uint64_t seq;
    int host, lpe;
    Msg m;
    std::vector<char> data;
};

// The view changed: requests to removed PEs go to the new primary (same id,
// so the new primary drops any the backup already had), or fail without
// replication. Oldest first, and before new operations may be routed.
void after_view_requests(uint64_t removed, uint64_t live, uint32_t epoch) {
    std::vector<Resend> out;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        for (auto it = g.requests.begin(); it != g.requests.end();) {
            Request &r = it->second;
            if (r.done || !(removed & bit(r.host))) {
                ++it;
                continue;
            }
            if (r.nbi && g.inflight[r.host] > 0) g.inflight[r.host]--;
            if (!g.c.replication) {
                r.err = PGAS_ERR_PEER_DOWN;
                r.done = true;
                if (r.nbi) {
                    if (!g.nbi_error) g.nbi_error = PGAS_ERR_PEER_DOWN;
                    it = g.requests.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            r.host = host_of(r.lpe, live);
            r.sent_ms = now_ms();
            if (r.nbi && r.host != g.me) g.inflight[r.host]++;
            out.push_back(Resend{it->first, r.host, r.lpe, r.msg, r.data});
            ++it;
        }
    }
    std::sort(out.begin(), out.end(), [](const Resend &x, const Resend &y) { return x.seq < y.seq; });
    if (!out.empty())
        note("resending %zu request(s) that the removed PE(s) never answered, to the new primary (same request ids, so "
             "nothing is applied twice)", out.size());
    for (auto &o : out) {
        if (o.host != g.me) {
            send_msg(o.host, o.m, o.data.data(), o.data.size());
            continue;
        }
        // we are the new primary: do it here
        char *dest = nullptr;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            auto it = g.requests.find(o.seq);
            if (it == g.requests.end()) continue;
            dest = it->second.dest;
        }
        int64_t v = 0, v2 = 0;
        int err = memory_local(o.lpe, o.m, o.data.data(), &v, &v2, dest);
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.requests.find(o.seq);
        if (it == g.requests.end()) continue;
        Request &r = it->second;
        r.done = true;
        r.err = err;
        r.value = v;
        r.value2 = v2;
        if (r.nbi) {
            if (err && !g.nbi_error) g.nbi_error = err;
            g.requests.erase(it);
        }
    }
    std::lock_guard<std::mutex> lk(g.mu);
    if (epoch > g.routed_epoch) {
        g.routed_epoch = epoch;
        g.routed_live = live;
    }
    g.cv.notify_all();
}

// rpc_timeout_ms passed without an answer: send it again
void resend_slow_requests(int64_t now) {
    std::vector<Resend> out;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.routed_epoch != g.epoch || g.no_quorum || g.fenced) return;
        for (auto &kv : g.requests) {
            Request &r = kv.second;
            if (r.done || now - r.sent_ms < g.c.rpc_timeout_ms || !(g.live & bit(r.host))) continue;
            r.sent_ms = now;
            g.resends++;
            out.push_back(Resend{kv.first, r.host, r.lpe, r.msg, r.data});
        }
    }
    for (auto &o : out) {
        if (tracing())
            trace("no answer from PE %d to request #%llu after %d ms (rpc_timeout_ms): sending it again; the owner drops "
                  "it if it is a duplicate",
                  o.host, (unsigned long long)o.seq, g.c.rpc_timeout_ms);
        send_msg(o.host, o.m, o.data.data(), o.data.size());
    }
}
