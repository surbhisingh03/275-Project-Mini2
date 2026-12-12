// put, get, atomics, locks
#include "internal.h"

#include <algorithm>
#include <string.h>

// checks every remote call has to pass
static int check(const void *ptr, size_t len, int pe) {
    if (!g.ready) return PGAS_ERR_STATE;
    if (pe < 0 || pe >= g.n) return PGAS_ERR_PE;
    if (!pgas_addr_is_symmetric(ptr, len)) return PGAS_ERR_RANGE;
    std::lock_guard<std::mutex> lk(g.mu);
    if (g.isolated) return PGAS_ERR_ISOLATED;
    if ((g.dead | g.left) & bit(pe)) return PGAS_ERR_PEER_DEAD;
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

    if (pe == g.me) {
        if (nbytes) heap_write(off, src, nbytes);
        return set_error(PGAS_OK);
    }
    for (size_t done = 0; done < nbytes; done += CHUNK) {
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

// register a request and send it. returns 0 if the PE is dead
static uint64_t start_request(const Msg &msg, Request r) {
    Msg m = msg;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.dead & bit(r.pe)) return 0;
        m.seq = g.next_seq++;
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

    if (pe == g.me) {
        if (nbytes) memmove(dest, source, nbytes);
        return set_error(PGAS_OK);
    }
    uint64_t off = pgas_local_offset(source);
    std::vector<uint64_t> seqs;
    for (size_t done = 0; done < nbytes; done += CHUNK) {
        Request r;
        r.pe = pe;
        r.dest = (char *)dest + done;
        r.len = std::min(CHUNK, nbytes - done);
        r.nbi = nbi;
        Msg m = new_msg(OP_GET);
        m.offset = off + done;
        m.a = r.len;
        uint64_t seq = start_request(m, r);
        if (seq == 0) {
            err = PGAS_ERR_PEER_DEAD;
            break;
        }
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
        for (int i = 0; i < g.n; i++)
            if (g.inflight[i]) return false;
        return true;
    });
    return ok ? PGAS_OK : PGAS_ERR_TIMEOUT;
}

extern "C" int pgas_quiet(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    int err = wait_inflight();
    std::lock_guard<std::mutex> lk(g.mu);
    if (!err) err = g.put_error;
    g.put_error = 0;
    return set_error(err);
}

// Everything to one PE goes through one FIFO queue and one connection and is
// applied in that order, so there is nothing to send here.
extern "C" int pgas_fence(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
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

    if (pe == g.me) return do_atomic((int64_t *)dest, kind, a, b);

    Msg m = new_msg(OP_ATOMIC);
    m.offset = pgas_local_offset(dest);
    m.code = kind;
    m.a = a;
    m.b = b;
    Request r;
    r.pe = pe;
    int64_t old = 0;
    uint64_t seq = start_request(m, r);
    set_error(seq ? wait_request(seq, &old) : PGAS_ERR_PEER_DEAD);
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
    return set_error(PGAS_OK);
}

// ---- locks ----
// The lock word holds owner PE + 1, or 0 when it's free.

// spread the locks over the PEs, skipping dead ones
static int lock_home(int64_t *lock) {
    int pe = (pgas_local_offset(lock) / 64) % g.n;
    while (!pgas_is_alive(pe)) pe = (pe + 1) % g.n;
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
    if (old != g.me + 1) return set_error(PGAS_ERR_ARG);    // wasn't ours
    return set_error(qerr);
}
