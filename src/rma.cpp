// put, get, atomics, locks
#include "internal.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

// checks every remote call has to pass
static int check(const void *ptr, size_t len, int pe) {
    if (!g.ready) return PGAS_ERR_STATE;
    if (pe < 0 || pe >= g.n) return PGAS_ERR_PE;
    if (!pgas_addr_is_symmetric(ptr, len)) return PGAS_ERR_RANGE;
    std::lock_guard<std::mutex> lk(g.mu);
    if (g.isolated) return PGAS_ERR_ISOLATED;
    // with replication a dead PE's memory is still served by its buddy
    uint64_t gone = g.rep_mode ? g.left : (g.dead | g.left);
    if (gone & bit(pe)) return PGAS_ERR_PEER_DEAD;
    return PGAS_OK;
}

// ---- replication: everything goes to whoever serves the logical PE now ----

// Wait until a failover in progress has been handled (backups promoted, old
// writes resent), so new writes can't overtake resent ones. Then return the
// process serving pe, or -1 with an error code in *err. g.mu held.
static int route(std::unique_lock<std::mutex> &lk, int pe, int *err) {
    bool ok = wait_for(lk, [] { return g.isolated || g.dead == g.routed_dead; });
    *err = g.isolated ? PGAS_ERR_ISOLATED : ok ? PGAS_OK : PGAS_ERR_TIMEOUT;
    return *err ? -1 : host_of(pe, g.routed_dead);
}

static int rep_put(uint64_t off, const char *src, size_t nbytes, int pe) {
    for (size_t done = 0; done < nbytes; done += CHUNK) {
        size_t len = std::min(CHUNK, nbytes - done);
        Msg m = new_msg(OP_PUT);
        m.target = pe;
        m.offset = off + done;
        int host, err;
        {
            std::unique_lock<std::mutex> lk(g.mu);
            host = route(lk, pe, &err);
            if (host < 0) return err;
            m.seq = g.next_seq++;
            if (host != g.me) {
                PendingPut &p = g.pending[m.seq];
                p.pe = host;
                p.lpe = pe;
                p.offset = m.offset;
                p.data.assign(src + done, src + done + len);
                g.inflight[host]++;
            }
        }
        if (tracing()) {
            char via[48] = "";
            if (host != pe) snprintf(via, sizeof via, " (served by PE %d now)", host);
            if (host == g.me)
                trace("put %zu bytes into PE %d's memory at offset %llu %s, which we serve: written here, copy goes to our buddy",
                      len, pe, (unsigned long long)m.offset, preview(src + done, len).c_str());
            else
                trace("put %zu bytes -> PE %d%s at offset %llu %s. Returns now, the ACK comes later", len, pe, via,
                      (unsigned long long)m.offset, preview(src + done, len).c_str());
        }
        if (host == g.me) {
            m.len = len;
            int64_t unused;
            err = replica_local_write(pe, m, src + done, &unused);
            if (err) return err;
        } else {
            send_msg(host, m, src + done, len);
        }
    }
    return PGAS_OK;
}

extern "C" int pgas_put(void *dest, const void *source, size_t nbytes, int pe) {
    int err = check(dest, nbytes, pe);
    if (!err && nbytes && !source) err = PGAS_ERR_ARG;
    if (err) return set_error(err);

    uint64_t off = pgas_local_offset(dest);
    const char *src = (const char *)source;
    g.puts++;
    g.put_bytes += nbytes;

    if (g.rep_mode) return set_error(rep_put(off, src, nbytes, pe));
    if (pe == g.me) {
        if (nbytes) heap_write(off, src, nbytes);
        if (tracing()) trace("put %zu bytes into our own heap at offset %llu %s (plain copy, no message)", nbytes,
                             (unsigned long long)off, preview(src, nbytes).c_str());
        return set_error(PGAS_OK);
    }
    for (size_t done = 0; done < nbytes; done += CHUNK) {
        if (tracing())
            trace("put %zu bytes -> PE %d at offset %llu %s. Returns now; PE %d's program won't see a message",
                  std::min(CHUNK, nbytes - done), pe, (unsigned long long)(off + done),
                  preview(src + done, std::min(CHUNK, nbytes - done)).c_str(), pe);
        {
            std::lock_guard<std::mutex> lk(g.mu);
            if (g.dead & bit(pe)) return set_error(PGAS_ERR_PEER_DEAD);
            g.inflight[pe]++;
        }
        Msg m = new_msg(OP_PUT);
        m.offset = off + done;
        send_msg(pe, m, src + done, std::min(CHUNK, nbytes - done));
    }
    return set_error(PGAS_OK);
}

// our put already copies the data into the send queue and returns
extern "C" int pgas_put_nbi(void *dest, const void *source, size_t nbytes, int pe) {
    return pgas_put(dest, source, nbytes, pe);
}

// Register a request and send it. Returns its seq, or 0 with *err set. With
// replication, r.lpe says whose memory it's for and the request goes to the
// process serving it. If that is us, *local is set and nothing is sent: the
// caller does it here, with *seq_out as its number.
static uint64_t start_request(const Msg &msg, Request r, int *err, bool *local = nullptr,
                              uint64_t *seq_out = nullptr) {
    Msg m = msg;
    *err = PGAS_OK;
    if (local) *local = false;
    {
        std::unique_lock<std::mutex> lk(g.mu);
        if (g.rep_mode) {
            r.pe = route(lk, r.lpe, err);
            if (r.pe < 0) return 0;
            m.target = r.lpe;
        } else if (g.dead & bit(r.pe)) {
            *err = PGAS_ERR_PEER_DEAD;
            return 0;
        }
        m.seq = g.next_seq++;
        if (r.pe == g.me && local) {
            *local = true;
            *seq_out = m.seq;
            return 0;
        }
        r.msg = m;
        g.requests[m.seq] = r;
        if (r.nbi) g.inflight[r.pe]++;
    }
    send_msg(r.pe, m);
    return m.seq;
}

static int wait_request(uint64_t seq, int64_t *value) {
    std::unique_lock<std::mutex> lk(g.mu);
    Request &r = g.requests[seq];
    bool ok = wait_for(lk, [&] { return r.done; });
    int err = ok ? r.err : PGAS_ERR_TIMEOUT;
    if (value) *value = r.value;
    g.requests.erase(seq);
    return err;
}

static int get(void *dest, const void *source, size_t nbytes, int pe, bool nbi) {
    int err = check(source, nbytes, pe);
    if (!err && nbytes && !dest) err = PGAS_ERR_ARG;
    if (err) return set_error(err);
    g.gets++;
    g.get_bytes += nbytes;

    if (pe == g.me && !g.rep_mode) {
        if (nbytes) memmove(dest, source, nbytes);
        if (tracing()) trace("get %zu bytes from our own heap at offset %llu: %s (plain copy, no message)", nbytes,
                             (unsigned long long)pgas_local_offset(source), preview(dest, nbytes).c_str());
        return set_error(PGAS_OK);
    }
    uint64_t off = pgas_local_offset(source);
    std::vector<uint64_t> seqs;
    for (size_t done = 0; done < nbytes; done += CHUNK) {
        Request r;
        r.pe = pe;
        r.lpe = pe;
        r.dest = (char *)dest + done;
        r.len = std::min(CHUNK, nbytes - done);
        r.nbi = nbi;
        Msg m = new_msg(OP_GET);
        m.offset = off + done;
        m.a = r.len;
        bool local;
        uint64_t unused;
        if (tracing() && !g.rep_mode)     // before sending, so it prints before the reply
            trace("get %llu bytes from PE %d at offset %llu -> request sent, %s", (unsigned long long)r.len, pe,
                  (unsigned long long)m.offset, nbi ? "not waiting (nbi)" : "waiting for the reply");
        uint64_t seq = start_request(m, r, &err, &local, &unused);
        if (local) {        // replication: we serve this memory ourselves
            err = replica_local_read(pe, m.offset, r.dest, r.len);
            if (tracing()) trace("get %llu bytes from PE %d's memory at offset %llu: we serve it, read here: %s",
                                 (unsigned long long)r.len, pe, (unsigned long long)m.offset,
                                 preview(r.dest, r.len).c_str());
            if (err) break;
            continue;
        }
        if (seq == 0) break;
        if (tracing() && g.rep_mode)
            trace("get %llu bytes from PE %d at offset %llu -> request sent, %s", (unsigned long long)r.len, pe,
                  (unsigned long long)m.offset, nbi ? "not waiting (nbi)" : "waiting for the reply");
        seqs.push_back(seq);
    }
    if (nbi) return set_error(err);

    for (uint64_t seq : seqs) {
        if (!err) {
            err = wait_request(seq, NULL);
        } else {    // already failed, drop the rest
            std::lock_guard<std::mutex> lk(g.mu);
            g.requests.erase(seq);
        }
    }
    return set_error(err);
}

extern "C" int pgas_get(void *dest, const void *source, size_t nbytes, int pe) {
    return get(dest, source, nbytes, pe, false);
}

extern "C" int pgas_get_nbi(void *dest, const void *source, size_t nbytes, int pe) {
    return get(dest, source, nbytes, pe, true);
}

int wait_inflight() {
    std::unique_lock<std::mutex> lk(g.mu);
    bool ok = wait_for(lk, [] {
        if (g.rep_local) return false;      // our own writes the buddy hasn't confirmed
        for (int i = 0; i < g.n; i++)
            if (g.inflight[i]) return false;
        return true;
    });
    return ok ? PGAS_OK : PGAS_ERR_TIMEOUT;
}

extern "C" int pgas_quiet(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    if (tracing()) {
        long n = 0;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            for (int i = 0; i < g.n; i++) n += g.inflight[i];
            n += g.rep_local;
        }
        if (n) trace("quiet: waiting until our %ld unconfirmed put(s) are ACKed", n);
        else trace("quiet: every put is already confirmed, nothing to wait for");
    }
    long before = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        for (int i = 0; i < g.n; i++) before += g.inflight[i];
        before += g.rep_local;
    }
    int err = wait_inflight();
    if (tracing() && before) trace("quiet: done, every earlier put is now in the target's memory");
    std::lock_guard<std::mutex> lk(g.mu);
    if (!err) err = g.put_error;
    g.put_error = 0;
    return set_error(err);
}

// Everything to one PE goes through one FIFO queue and one connection and is
// applied in that order, so there is nothing to send here.
extern "C" int pgas_fence(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    if (tracing())
        trace("fence: nothing to send. Messages to one PE share one TCP connection, so they arrive in order");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return set_error(PGAS_OK);
}

// ---- atomics ----

static int64_t atomic_op(const int64_t *dest, int kind, int64_t a, int64_t b, int pe) {
    int err = check(dest, 8, pe);
    if (!err && pgas_local_offset(dest) % 8) err = PGAS_ERR_ALIGN;
    set_error(err);
    if (err) return 0;
    g.atomics++;

    if (pe == g.me && !g.rep_mode) {
        int64_t old = do_atomic((int64_t *)dest, kind, a, b);
        if (tracing())
            trace("%s on our own heap at offset %llu: %lld -> %lld (local, no message)", atomic_name(kind, a, b).c_str(),
                  (unsigned long long)pgas_local_offset(dest), (long long)old, (long long)pgas_int64_load(dest));
        return old;
    }

    Msg m = new_msg(OP_ATOMIC);
    m.offset = pgas_local_offset(dest);
    m.code = kind;
    m.a = a;
    m.b = b;
    Request r;
    r.pe = pe;
    r.lpe = pe;
    int64_t old = 0;
    bool local;
    if (tracing() && !g.rep_mode)
        trace("%s on PE %d at offset %llu -> request sent, waiting for the old value", atomic_name(kind, a, b).c_str(),
              pe, (unsigned long long)m.offset);
    uint64_t seq = start_request(m, r, &err, &local, &m.seq);
    if (local) {            // replication: we serve this memory, apply and copy it here
        set_error(replica_local_write(pe, m, nullptr, &old));
        if (tracing())
            trace("%s on PE %d's memory at offset %llu: we serve it, done here, old value %lld",
                  atomic_name(kind, a, b).c_str(), pe, (unsigned long long)m.offset, (long long)old);
        return old;
    }
    if (tracing() && seq && g.rep_mode)
        trace("%s on PE %d at offset %llu -> request sent, waiting for the old value", atomic_name(kind, a, b).c_str(),
              pe, (unsigned long long)m.offset);
    set_error(seq ? wait_request(seq, &old) : err);
    return old;
}

extern "C" int64_t pgas_int64_fetch(const int64_t *dest, int pe) {
    return atomic_op(dest, A_FETCH, 0, 0, pe);
}
extern "C" void pgas_int64_set(int64_t *dest, int64_t value, int pe) {
    atomic_op(dest, A_SET, value, 0, pe);
}
extern "C" int64_t pgas_int64_swap(int64_t *dest, int64_t value, int pe) {
    return atomic_op(dest, A_SET, value, 0, pe);
}
extern "C" int64_t pgas_int64_fetch_add(int64_t *dest, int64_t value, int pe) {
    return atomic_op(dest, A_ADD, value, 0, pe);
}
extern "C" int64_t pgas_int64_cswap(int64_t *dest, int64_t cond, int64_t value, int pe) {
    return atomic_op(dest, A_CSWAP, value, cond, pe);
}

extern "C" int64_t pgas_int64_load(const int64_t *addr) {
    return __atomic_load_n(addr, __ATOMIC_ACQUIRE);
}
extern "C" void pgas_int64_store(int64_t *addr, int64_t value) {
    __atomic_store_n(addr, value, __ATOMIC_RELEASE);
}

static bool compare(int64_t x, int cmp, int64_t y) {
    switch (cmp) {
    case PGAS_EQ: return x == y;
    case PGAS_NE: return x != y;
    case PGAS_GT: return x > y;
    case PGAS_GE: return x >= y;
    case PGAS_LT: return x < y;
    case PGAS_LE: return x <= y;
    }
    return false;
}

static void sleep_us(int us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }

extern "C" int pgas_int64_wait_until(int64_t *addr, int cmp, int64_t value) {
    int err = check(addr, 8, g.me);
    if (!err && pgas_local_offset(addr) % 8) err = PGAS_ERR_ALIGN;
    if (!err && (cmp < PGAS_EQ || cmp > PGAS_LE)) err = PGAS_ERR_ARG;
    if (err) return set_error(err);

    static const char *cmp_name[] = {"==", "!=", ">", ">=", "<", "<="};
    if (tracing()) {
        int64_t now = pgas_int64_load(addr);
        if (compare(now, cmp, value))
            trace("wait_until: our offset %llu is already %lld (%s %lld): another PE's put landed before we looked",
                  (unsigned long long)pgas_local_offset(addr), (long long)now, cmp_name[cmp], (long long)value);
        else
            trace("wait_until: watching our own offset %llu until it is %s %lld (now %lld). Another PE has to write it",
                  (unsigned long long)pgas_local_offset(addr), cmp_name[cmp], (long long)value, (long long)now);
    }
    bool already = compare(pgas_int64_load(addr), cmp, value);
    double t_start = pgas_wtime();
    uint64_t dead_before;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        dead_before = g.dead;
    }
    double deadline = pgas_wtime() + g.timeout;
    for (int spins = 0; !compare(pgas_int64_load(addr), cmp, value); spins++) {
        if (spins < 2000) {
            std::this_thread::yield();
            continue;
        }
        sleep_us(50);
        // we don't know who was going to write it, so any death stops the wait
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.dead != dead_before) return set_error(PGAS_ERR_PEER_DEAD);
        if (pgas_wtime() > deadline) return set_error(PGAS_ERR_TIMEOUT);
    }
    if (tracing() && !already)
        trace("wait_until: offset %llu is now %lld after %.3f ms; the write came from another PE's put",
              (unsigned long long)pgas_local_offset(addr), (long long)pgas_int64_load(addr),
              (pgas_wtime() - t_start) * 1000);
    return set_error(PGAS_OK);
}

// ---- locks ----
// The lock word holds owner PE + 1, or 0 when it's free.

// spread the locks over the PEs, skipping dead ones
static int lock_home(int64_t *lock) {
    int pe = (pgas_local_offset(lock) / 64) % g.n;
    // with replication the lock word survives on the buddy, so keep the home
    while (!g.rep_mode && !pgas_is_alive(pe)) pe = (pe + 1) % g.n;
    return pe;
}

extern "C" int pgas_test_lock(int64_t *lock) {
    int err = check(lock, 8, g.me);
    if (err) {
        set_error(err);
        return -1;
    }
    int home = lock_home(lock);
    int64_t old = pgas_int64_cswap(lock, 0, g.me + 1, home);
    if (pgas_last_error()) return -1;
    if (tracing()) {
        if (old == 0) trace("lock at offset %llu (kept on PE %d): was free, now ours", (unsigned long long)pgas_local_offset(lock), home);
        else trace("lock at offset %llu (kept on PE %d): busy, held by PE %lld", (unsigned long long)pgas_local_offset(lock), home, (long long)old - 1);
    }
    if (old == 0) return 0;

    // the owner died while holding it, so take it over
    if (!pgas_is_alive(old - 1)) {
        int64_t seen = pgas_int64_cswap(lock, old, g.me + 1, home);
        if (pgas_last_error()) return -1;
        if (seen == old) return 0;
    }
    return 1;
}

extern "C" int pgas_set_lock(int64_t *lock) {
    double deadline = pgas_wtime() + g.timeout;
    int wait = 20;
    while (true) {                          // Try
        int r = pgas_test_lock(lock);
        if (r == 0) return PGAS_OK;         // -> Critical
        if (r < 0) return pgas_last_error();
        if (pgas_wtime() > deadline) return set_error(PGAS_ERR_TIMEOUT);
        sleep_us(wait);
        wait = std::min(wait * 2, 1000);
    }
}

extern "C" int pgas_clear_lock(int64_t *lock) {     // Exit
    int err = check(lock, 8, g.me);
    if (err) return set_error(err);
    // writes made under the lock have to land before the next owner gets in
    int qerr = pgas_quiet();
    int64_t old = pgas_int64_cswap(lock, g.me + 1, 0, lock_home(lock));
    if (pgas_last_error()) return pgas_last_error();
    if (tracing()) trace("unlock offset %llu: released (our writes were confirmed first)", (unsigned long long)pgas_local_offset(lock));
    if (old != g.me + 1) return set_error(PGAS_ERR_ARG);    // wasn't ours
    return set_error(qerr);
}

// ---- failover (replication) ----

// The survivors agreed that the PEs in `dead` are gone, and their buddies now
// serve their memory. Resend every put, get and atomic the dead never answered,
// with the same seq, so the new host can drop the ones the backup already had.
// Oldest first, before any new request is routed (see route).
void resend_after_failover(uint64_t dead) {
    struct Resend {
        uint64_t seq;
        int pe, lpe;
        bool put;
        Msg m;
        std::vector<char> data;
    };
    std::vector<Resend> out;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        for (auto &kv : g.pending) {
            PendingPut &p = kv.second;
            if (!(dead & bit(p.pe))) continue;
            g.inflight[p.pe]--;
            p.pe = host_of(p.lpe, dead);
            if (p.pe != g.me) g.inflight[p.pe]++;
            Msg m = new_msg(OP_PUT);
            m.seq = kv.first;
            m.target = p.lpe;
            m.offset = p.offset;
            out.push_back(Resend{kv.first, p.pe, p.lpe, true, m, p.data});
        }
        for (auto &kv : g.requests) {
            Request &r = kv.second;
            if (r.done || !(dead & bit(r.pe))) continue;
            if (r.nbi) g.inflight[r.pe]--;
            r.pe = host_of(r.lpe, dead);
            if (r.nbi && r.pe != g.me) g.inflight[r.pe]++;
            out.push_back(Resend{kv.first, r.pe, r.lpe, false, r.msg, {}});
        }
    }
    std::sort(out.begin(), out.end(), [](const Resend &x, const Resend &y) { return x.seq < y.seq; });
    if (!out.empty())
        note("resending %zu unacknowledged request(s) to the new host",  out.size());

    for (auto &o : out) {
        if (o.pe != g.me) {
            send_msg(o.pe, o.m, o.data.data(), o.data.size());
            continue;
        }
        // we are the new host: do it here
        int err;
        int64_t value = 0;
        if (o.put) {
            o.m.len = o.data.size();
            err = replica_local_write(o.lpe, o.m, o.data.data(), &value);
            std::lock_guard<std::mutex> lk(g.mu);
            g.pending.erase(o.seq);
            if (err) g.put_error = err;
            g.cv.notify_all();
            continue;
        }
        char *dest = nullptr;
        uint64_t len = 0;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            auto it = g.requests.find(o.seq);
            if (it == g.requests.end()) continue;
            dest = it->second.dest;
            len = it->second.len;
        }
        if (o.m.op == OP_GET) err = replica_local_read(o.lpe, o.m.offset, dest, len);
        else err = replica_local_write(o.lpe, o.m, nullptr, &value);
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.requests.find(o.seq);
        if (it == g.requests.end()) continue;
        Request &r = it->second;
        r.done = true;
        r.err = err;
        r.value = value;
        if (r.nbi) {
            if (err) g.put_error = err;
            g.requests.erase(it);
        }
        g.cv.notify_all();
    }

    std::lock_guard<std::mutex> lk(g.mu);
    g.routed_dead = dead;
    g.cv.notify_all();
}
