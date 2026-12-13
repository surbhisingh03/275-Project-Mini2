// F6: distributed ticket lock.
//
// The lock is three words on one owner PE: next_ticket, now_serving, holder.
//   acquire: t = fetch_add(next_ticket, 1); poll now_serving until it is t
//   release: now_serving += 1
// Tickets are served in the order they were taken (FIFO, fair). The owner
// remembers which PE took which ticket, so after a view change it can skip
// the turn of a PE that died holding the lock or waiting for it (memory.cpp).
#include "internal.h"

#include <algorithm>

// the owner PE of a lock, picked from its address
static int lock_owner(const pgas_lock_t *lock) {
    uint64_t off = (const char *)lock - g.heap;
    return (off / sizeof(pgas_lock_t)) % g.n;
}

static bool in_heap(const pgas_lock_t *lock) {
    const char *p = (const char *)lock;
    return g.ready && p >= g.heap && p + sizeof(pgas_lock_t) <= g.heap + g.heap_size;
}

extern "C" int pgas_set_lock(pgas_lock_t *lock) {
    if (!in_heap(lock)) {
        atomic_op(lock, A_TICKET, 0, 0, 0, nullptr);    // reports the right error
        return pgas_last_error();
    }
    int owner = lock_owner(lock);
    uint64_t off = (char *)lock - g.heap;
    double t0 = pgas_wtime();
    int64_t serving = 0;
    int64_t ticket = atomic_op(lock, A_TICKET, 0, 0, owner, &serving);
    if (pgas_last_error()) return pgas_last_error();
    if (tracing()) {
        if (ticket == serving)
            trace("lock @%llu (lives on PE %d): took ticket %lld, it is being served -> we hold the lock",
                  (unsigned long long)off, owner, (long long)ticket);
        else
            trace("lock @%llu (lives on PE %d): took ticket %lld, now serving %lld -> %lld PE(s) ahead of us, waiting",
                  (unsigned long long)off, owner, (long long)ticket, (long long)serving, (long long)(ticket - serving));
    }
    int wait_us = 20;
    int64_t deadline = now_ms() + g.c.op_timeout_ms;
    bool quiet = g.c.trace < 2;      // don't trace every poll unless trace = 2
    while (serving != ticket) {
        std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
        wait_us = std::min(wait_us * 2, 200);       // backoff, capped near a few round trips
        int saved = g.c.trace;
        if (quiet) g.c.trace = 0;
        serving = atomic_op(&lock->now_serving, A_FETCH, 0, 0, owner, nullptr);
        g.c.trace = saved;
        if (pgas_last_error()) return pgas_last_error();
        if (now_ms() > deadline)
            return fail(PGAS_ERR_TIMEOUT, "lock @%llu: still waiting for ticket %lld (serving %lld)",
                        (unsigned long long)off, (long long)ticket, (long long)serving);
    }
    if (tracing() && pgas_wtime() - t0 > 0)
        trace("lock @%llu: our turn (ticket %lld) after %.3f ms -> entering the critical section",
              (unsigned long long)off, (long long)ticket, (pgas_wtime() - t0) * 1000);
    return set_error(PGAS_OK);
}

extern "C" int pgas_test_lock(pgas_lock_t *lock) {
    int owner = in_heap(lock) ? lock_owner(lock) : 0;
    int64_t holder = 0;
    int64_t busy = atomic_op(lock, A_TRYLOCK, 0, 0, owner, &holder);
    if (pgas_last_error()) return -1;
    if (tracing()) {
        unsigned long long off = (char *)lock - g.heap;
        if (busy) trace("test_lock @%llu: busy (held by PE %lld)", off, (long long)holder);
        else trace("test_lock @%llu: was free, now ours", off);
    }
    return busy ? 1 : 0;
}

extern "C" int pgas_clear_lock(pgas_lock_t *lock) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "clear_lock: pgas_init has not been called");
    // writes made under the lock must land before the next holder gets in
    int err = pgas_quiet();
    if (err) return err;
    int owner = in_heap(lock) ? lock_owner(lock) : 0;
    int64_t next_holder = 0;
    int64_t serving = atomic_op(lock, A_UNLOCK, 0, 0, owner, &next_holder);
    if (pgas_last_error()) return pgas_last_error();
    if (tracing())
        trace("unlock @%llu: our writes were confirmed first, now serving ticket %lld%s",
              (unsigned long long)((char *)lock - g.heap), (long long)serving,
              next_holder ? (" (PE " + std::to_string(next_holder - 1) + "'s turn)").c_str() : " (nobody waiting)");
    return set_error(PGAS_OK);
}
