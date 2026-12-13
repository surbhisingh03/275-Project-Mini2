// Serving memory: F4 atomics under the partition lock, F6 lock state, F8
// primary/backup replication, F11 duplicate detection, and promotion.
//
// Partition L (PE L's heap) has its primary on host_of(L): the first live PE
// at or after L in the ring, which is L itself while L is alive. The primary's
// backup is the next live PE after it. With replication on, every write the
// primary applies is forwarded to the backup as {seq, op, writer, result}:
//   sync:  the reply to the writer waits until the backup confirms
//   async: the reply goes at once; records leave through a bounded queue
// When a primary is removed from the view, its backup is by definition the new
// host_of(L): it promotes the backup and serves L from then on. Then every PE
// copies what it serves to its (possibly new) backup: re-replication.
#include "internal.h"

#include <deque>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

enum RepKind { R_WRITE, R_ATOMIC, R_BEGIN, R_CHUNK, R_TABLE, R_LOCKS, R_END };

struct Applied {            // F11: last request applied from one writer
    uint64_t seq;
    int64_t result, result2;
};

struct Held {               // reply waiting for the backup (sync)
    int dest;               // writer, or us
    int buddy;
    Msg reply;
    bool local;
};

struct Parked {             // request for a partition we are about to take over
    int src;
    Msg m;
    std::vector<char> data;
};

struct Queued {
    Msg m;
    std::vector<char> data;
};

// F4: the partition lock. Lock order: mem_mu, then g.mu.
static std::mutex mem_mu;
static char *hosted[MAX_PES];           // partitions we serve; hosted[me] = g.heap
static char *backup[MAX_PES];           // partitions we keep a backup of
static bool valid[MAX_PES];             // backup is complete
static bool lost[MAX_PES];              // we should serve it but had no backup
static Applied applied[MAX_PES][MAX_PES];               // [partition][writer]
static std::map<std::pair<int, uint64_t>, std::map<int64_t, int>> tickets;   // lock -> ticket -> PE
static int copied_to = -1;
static uint64_t copied_set = 0;
static uint32_t handled_epoch = 0;
static std::map<uint64_t, Held> held;
static std::map<uint64_t, std::vector<Held>> copy_waiters;
static uint64_t next_token = 1;
static std::vector<Parked> parked;

// async replication queue
static std::mutex q_mu;
static std::condition_variable q_cv;
static std::deque<Queued> queue;
static std::thread *q_thread;
static bool q_stop = false, q_busy = false;

int host_of(int lpe, uint64_t live) {
    for (int i = 0; i < g.n; i++) {
        int pe = (lpe + i) % g.n;
        if (live & bit(pe)) return pe;
    }
    return -1;
}

static int next_live(uint64_t live) {
    for (int i = 1; i < g.n; i++) {
        int pe = (g.me + i) % g.n;
        if (live & bit(pe)) return pe;
    }
    return -1;
}

static int prev_live(uint64_t live) {
    for (int i = 1; i < g.n; i++) {
        int pe = (g.me - i + g.n) % g.n;
        if (live & bit(pe)) return pe;
    }
    return -1;
}

static uint64_t live_now() {
    std::lock_guard<std::mutex> lk(g.mu);
    return g.live;
}

static char *new_region() {
    void *p = mmap(NULL, g.heap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? nullptr : (char *)p;
}

static void free_region(char *&p) {
    if (p && p != g.heap) munmap(p, g.heap_size);
    p = nullptr;
}

static uint64_t hosted_set() {
    uint64_t s = 0;
    for (int pe = 0; pe < g.n; pe++)
        if (hosted[pe]) s |= bit(pe);
    return s;
}

static void write_bytes(char *base, uint64_t off, const void *src, size_t len) {
    if (len == 8 && off % 8 == 0) {     // a flag somebody may be waiting on
        int64_t v;
        memcpy(&v, src, 8);
        __atomic_store_n((int64_t *)(base + off), v, __ATOMIC_RELEASE);
    } else {
        memmove(base + off, src, len);
    }
}

static void q_loop() {
    trace_who = "rep";
    std::unique_lock<std::mutex> lk(q_mu);
    while (true) {
        q_cv.wait(lk, [] { return q_stop || !queue.empty(); });
        if (queue.empty()) break;
        Queued q = std::move(queue.front());
        queue.pop_front();
        q_busy = true;
        q_cv.notify_all();
        lk.unlock();
        int buddy = next_live(live_now());
        if (buddy >= 0) {
            // keep the gRPC send queue short, so the bound really is async_queue
            while (transport_backlog(buddy) > 8 && !g.stopping)
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            send_msg(buddy, q.m, q.data.data(), q.data.size());
        }
        lk.lock();
        q_busy = false;
        q_cv.notify_all();
    }
}

bool memory_init() {
    hosted[g.me] = g.heap;
    if (!g.c.replication || g.n < 2) return true;
    // all heaps start as zeros, so our backup of the predecessor starts complete
    int pred = (g.me - 1 + g.n) % g.n;
    backup[pred] = new_region();
    if (!backup[pred]) return false;
    valid[pred] = true;
    copied_to = (g.me + 1) % g.n;
    copied_set = bit(g.me);
    if (!g.c.sync) q_thread = new std::thread(q_loop);
    return true;
}

void memory_drain() {
    if (!q_thread) return;
    std::unique_lock<std::mutex> lk(q_mu);
    q_cv.wait(lk, [] { return queue.empty() && !q_busy; });
}

void memory_stop() {
    if (q_thread) {
        {
            std::lock_guard<std::mutex> lk(q_mu);
            q_stop = true;
            q_cv.notify_all();
        }
        q_thread->join();
        q_thread = nullptr;
    }
    std::lock_guard<std::mutex> lk(mem_mu);
    for (int pe = 0; pe < MAX_PES; pe++) {
        if (pe != g.me) free_region(hosted[pe]);
        free_region(backup[pe]);
    }
    hosted[g.me] = nullptr;
}

void memory_clear(uint64_t offset, size_t len) {
    std::lock_guard<std::mutex> lk(mem_mu);
    for (int pe = 0; pe < g.n; pe++) {
        if (hosted[pe] && hosted[pe] != g.heap) memset(hosted[pe] + offset, 0, len);
        if (backup[pe]) memset(backup[pe] + offset, 0, len);
    }
}

// Send a record to our backup. sync: *token is what the backup confirms.
// mem_mu held.
static void send_record(Msg r, const std::vector<char> &payload, uint64_t *token, int *buddy_out) {
    *token = 0;
    int buddy = next_live(live_now());
    *buddy_out = buddy;
    if (buddy < 0) return;      // nobody left to hold a copy
    if (g.c.sync) {
        r.seq = *token = next_token++;
        send_msg(buddy, r, payload.data(), payload.size());
        return;
    }
    std::unique_lock<std::mutex> lk(q_mu);
    if ((int)queue.size() >= g.c.async_queue) {
        if (tracing()) trace("async queue full (%d records): waiting for it to drain", g.c.async_queue);
        q_cv.wait(lk, [] { return (int)queue.size() < g.c.async_queue || q_stop; });
    }
    queue.push_back(Queued{r, payload});
    q_cv.notify_all();
}

// Skip the turns of tickets whose PE is no longer a member. w = lock words.
static bool skip_dead_tickets(int lpe, uint64_t off, int64_t *w, uint64_t live) {
    auto &reg = tickets[{lpe, off}];
    bool changed = false;
    while (w[1] < w[0]) {
        auto it = reg.find(w[1]);
        if (it == reg.end()) break;             // unknown: don't guess
        if (live & bit(it->second)) {
            __atomic_store_n(&w[2], it->second + 1, __ATOMIC_RELEASE);
            return changed;
        }
        note("lock @%llu: ticket %lld belongs to PE %d, which is no longer in the group: skipping its turn",
             (unsigned long long)off, (long long)w[1], it->second);
        reg.erase(it);
        __atomic_store_n(&w[1], w[1] + 1, __ATOMIC_RELEASE);
        changed = true;
    }
    __atomic_store_n(&w[2], 0, __ATOMIC_RELEASE);
    return changed;
}

// F6 lock operations, run by the lock's owner. w[0] next_ticket, w[1]
// now_serving, w[2] holder (PE + 1).
static int lock_op(int src, int lpe, int64_t *w, uint64_t off, int kind, int64_t *v, int64_t *v2) {
    auto &reg = tickets[{lpe, off}];
    switch (kind) {
    case A_TICKET: {
        int64_t t = w[0];
        __atomic_store_n(&w[0], t + 1, __ATOMIC_RELEASE);
        reg[t] = src;
        if (w[1] == t) __atomic_store_n(&w[2], src + 1, __ATOMIC_RELEASE);
        *v = t;
        *v2 = w[1];
        if (tracing())
            trace("lock @%llu: PE %d takes ticket %lld (now serving %lld)%s", (unsigned long long)off, src, (long long)t,
                  (long long)w[1], w[1] == t ? " -> it holds the lock" : "");
        return PGAS_OK;
    }
    case A_TRYLOCK:
        if (w[0] == w[1]) {
            reg[w[0]] = src;
            __atomic_store_n(&w[0], w[0] + 1, __ATOMIC_RELEASE);
            __atomic_store_n(&w[2], src + 1, __ATOMIC_RELEASE);
            *v = 0;
        } else {
            *v = 1;
            *v2 = w[2] - 1;
        }
        return PGAS_OK;
    case A_UNLOCK: {
        // holder 0 with a ticket being served means we lost track of who (a
        // recovered lock); a free lock (serving == next) can't be released
        if (w[1] >= w[0] || (w[2] != 0 && w[2] != src + 1)) return PGAS_ERR_NOT_OWNER;
        reg.erase(w[1]);
        __atomic_store_n(&w[1], w[1] + 1, __ATOMIC_RELEASE);
        skip_dead_tickets(lpe, off, w, live_now());
        *v = w[1];
        *v2 = w[2];
        if (tracing())
            trace("lock @%llu: PE %d released it, now serving ticket %lld%s", (unsigned long long)off, src,
                  (long long)w[1], w[2] ? (" (PE " + std::to_string(w[2] - 1) + ")").c_str() : " (nobody waiting)");
        return PGAS_OK;
    }
    }
    return PGAS_ERR_ARG;
}

// Apply a put or atomic to partition lpe, which we serve, and forward it to
// our backup. mem_mu held. *token != 0: the reply must wait for the backup.
static int apply(int src, int lpe, const Msg &m, const char *data, int64_t *v, int64_t *v2, uint64_t *token,
                 int *buddy) {
    *token = 0;
    *v = *v2 = 0;
    *buddy = -1;
    char *base = hosted[lpe];
    if (!base) return PGAS_ERR_PEER_DOWN;
    Applied &last = applied[lpe][src];
    if (m.seq && m.seq <= last.seq) {
        note("request #%llu from PE %d was already applied to PE %d's partition (a resend): NOT applied again, "
             "returning the saved result",
             (unsigned long long)m.seq, src, lpe);
        *v = last.result;
        *v2 = last.result2;
        return PGAS_OK;
    }
    bool is_put = m.op == OP_PUT;
    int kind = m.code;
    size_t span = is_put ? m.len : (kind >= A_TICKET ? sizeof(pgas_lock_t) : 8);
    if (m.offset > g.heap_size || span > g.heap_size - m.offset) return PGAS_ERR_OUT_OF_BOUNDS;
    if (!is_put && m.offset % 8) return PGAS_ERR_MISALIGNED;
    int64_t *w = (int64_t *)(base + m.offset);
    if (is_put) {
        write_bytes(base, m.offset, data, m.len);
    } else if (kind < A_TICKET) {
        *v = do_atomic(w, kind, m.a, m.b);
    } else {
        int err = lock_op(src, lpe, w, m.offset, kind, v, v2);
        if (err) return err;
    }
    if (m.seq) last = Applied{m.seq, *v, *v2};

    if (!g.c.replication || (!is_put && kind == A_FETCH)) return PGAS_OK;
    Msg r = new_msg(OP_REPLICA);
    r.lpe = lpe;
    r.offset = m.offset;
    r.a = src;
    r.b = m.seq;
    std::vector<char> payload;
    if (is_put) {
        r.code = R_WRITE;
        payload.assign(data, data + m.len);
    } else {
        r.code = R_ATOMIC;
        int64_t head[3] = {kind, *v, *v2};
        payload.resize(sizeof head + span);
        memcpy(payload.data(), head, sizeof head);
        memcpy(payload.data() + sizeof head, w, span);
    }
    send_record(r, payload, token, buddy);
    if (tracing() && *buddy >= 0)
        trace("-> copy to backup PE %d: PE %d's partition, offset %llu, %s%s", *buddy, lpe, (unsigned long long)m.offset,
              is_put ? preview(data, m.len).c_str() : ("new value " + std::to_string(w[0])).c_str(),
              g.c.sync ? " (sync: the reply waits for its confirmation)" : " (async: queued, the reply goes now)");
    return PGAS_OK;
}

static void release(const Held &h) {
    if (h.local) {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.rep_local > 0) g.rep_local--;
        g.cv.notify_all();
    } else {
        send_msg(h.dest, h.reply);
    }
}

// put/get/atomic from another PE
static void serve(int src, const Msg &m, const char *data, bool from_parked) {
    std::lock_guard<std::mutex> lk(mem_mu);
    int lpe = m.lpe;
    int rop = m.op == OP_PUT ? OP_PUT_ACK : m.op == OP_GET ? OP_GET_REPLY : OP_ATOMIC_REPLY;
    Msg r = new_msg(rop);
    r.seq = m.seq;
    r.lpe = lpe;
    r.offset = m.offset;
    if (lpe < 0 || lpe >= g.n) {
        r.code = PGAS_ERR_PE;
        send_msg(src, r);
        return;
    }
    {
        std::lock_guard<std::mutex> lk2(g.mu);
        if (g.no_quorum || g.fenced || (g.lease_ever && !lease_ok())) {
            if (tracing())
                trace("ignoring request #%llu from PE %d: we can't confirm we still belong to the majority, so we may "
                      "have been replaced. It will be resent to whoever serves PE %d's partition",
                      (unsigned long long)m.seq, src, lpe);
            return;
        }
    }
    if (!hosted[lpe] && !lost[lpe]) {
        if (g.c.replication && !from_parked) {
            if (tracing())
                trace("<- request from PE %d for PE %d's partition: we will serve it after the view change, parking it",
                      src, lpe);
            parked.push_back(Parked{src, m, std::vector<char>(data, data + m.len)});
        }
        return;     // the sender resends after its own view change
    }
    if (lost[lpe]) {
        r.code = PGAS_ERR_PEER_DOWN;
        send_msg(src, r);
        return;
    }
    char *base = hosted[lpe];
    if (m.op == OP_GET) {
        uint64_t len = m.a;
        if (m.offset > g.heap_size || len > g.heap_size - m.offset) {
            r.code = PGAS_ERR_OUT_OF_BOUNDS;
            send_msg(src, r);
            return;
        }
        if (tracing())
            trace("<- GET from PE %d: read %llu bytes of %s partition at offset %llu %s, reply -> PE %d", src,
                  (unsigned long long)len, lpe == g.me ? "our" : ("PE " + std::to_string(lpe) + "'s").c_str(),
                  (unsigned long long)m.offset, preview(base + m.offset, len).c_str(), src);
        send_msg(src, r, base + m.offset, len);
        return;
    }
    if (tracing()) {
        std::string whose = lpe == g.me ? "our heap" : "PE " + std::to_string(lpe) + "'s partition";
        if (m.op == OP_PUT)
            trace("<- PUT from PE %d: wrote %llu bytes into %s at offset %llu %s. Our program was not involved", src,
                  (unsigned long long)m.len, whose.c_str(), (unsigned long long)m.offset, preview(data, m.len).c_str());
        else if (m.code < A_TICKET)
            trace("<- ATOMIC %s from PE %d on %s at offset %llu: %lld -> %lld", atomic_name(m.code, m.a, m.b).c_str(),
                  src, whose.c_str(), (unsigned long long)m.offset, (long long)*(int64_t *)(base + m.offset),
                  (long long)(m.code == A_ADD ? *(int64_t *)(base + m.offset) + m.a
                              : m.code == A_SWAP ? m.a
                              : m.code == A_CSWAP && *(int64_t *)(base + m.offset) == m.b ? m.a
                              : *(int64_t *)(base + m.offset)));
    }
    int64_t v, v2;
    uint64_t token;
    int buddy;
    r.code = apply(src, lpe, m, data, &v, &v2, &token, &buddy);
    r.a = v;
    r.b = v2;
    if (token) {
        held[token] = Held{src, buddy, r, false};
        return;
    }
    if (tracing() && !r.code) trace("-> %s to PE %d", m.op == OP_PUT ? "ACK" : "reply (old value)", src);
    send_msg(src, r);
}

// a record from the primary we back up
static void keep_backup(int src, const Msg &m, const char *data) {
    std::lock_guard<std::mutex> lk(mem_mu);
    int lpe = m.lpe;
    bool ok = lpe >= 0 && lpe < g.n && !hosted[lpe];
    if (ok && !backup[lpe]) {
        backup[lpe] = new_region();
        valid[lpe] = false;
        ok = backup[lpe] != nullptr;
    }
    if (ok) {
        char *base = backup[lpe];
        switch (m.code) {
        case R_WRITE:
        case R_CHUNK:
            if (m.offset <= g.heap_size && m.len <= g.heap_size - m.offset) write_bytes(base, m.offset, data, m.len);
            if (m.code == R_WRITE && tracing())
                trace("<- backup copy from PE %d: PE %d's partition, offset %llu, %s (kept in case PE %d dies)", src,
                      lpe, (unsigned long long)m.offset, preview(data, m.len).c_str(), src);
            break;
        case R_ATOMIC: {
            int64_t head[3];
            if (m.len < sizeof head) break;
            memcpy(head, data, sizeof head);
            size_t span = m.len - sizeof head;
            if (m.offset > g.heap_size || span > g.heap_size - m.offset) break;
            write_bytes(base, m.offset, data + sizeof head, span);
            if (span == sizeof(pgas_lock_t)) {      // lock state: keep the ticket table too
                int64_t *w = (int64_t *)(base + m.offset);
                auto &reg = tickets[{lpe, m.offset}];
                if (head[0] == A_TICKET) reg[head[1]] = m.a;
                if (head[0] == A_TRYLOCK && head[1] == 0) reg[w[0] - 1] = m.a;
                reg.erase(reg.begin(), reg.lower_bound(w[1]));
            }
            if (tracing())
                trace("<- backup copy from PE %d: PE %d's partition, offset %llu, new value %lld", src, lpe,
                      (unsigned long long)m.offset, (long long)*(int64_t *)(base + m.offset));
            if (m.b) applied[lpe][m.a] = Applied{(uint64_t)m.b, head[1], head[2]};
            break;
        }
        case R_BEGIN:
            valid[lpe] = false;
            for (auto it = tickets.begin(); it != tickets.end();)
                it = it->first.first == lpe ? tickets.erase(it) : std::next(it);
            break;
        case R_TABLE:
            if (m.len == sizeof applied[lpe]) memcpy(applied[lpe], data, m.len);
            break;
        case R_LOCKS:
            for (size_t i = 0; i + 24 <= m.len; i += 24) {
                int64_t t[3];
                memcpy(t, data + i, 24);
                tickets[{lpe, (uint64_t)t[0]}][t[1]] = (int)t[2];
            }
            break;
        case R_END:
            valid[lpe] = true;
            note("now holding a complete backup of PE %d's partition (copied from PE %d)", lpe, src);
            break;
        }
        if (m.code == R_WRITE && m.b) applied[lpe][m.a] = Applied{(uint64_t)m.b, 0, 0};
    }
    if (m.seq) {    // sync: the primary is waiting for this
        Msg a = new_msg(OP_REPLICA_ACK);
        a.seq = m.seq;
        send_msg(src, a);
    }
}

void memory_msg(int src, const Msg &m, const char *data) {
    switch (m.op) {
    case OP_REPLICA:
        keep_backup(src, m, data);
        break;
    case OP_REPLICA_ACK: {
        std::lock_guard<std::mutex> lk(mem_mu);
        auto it = held.find(m.seq);
        if (it != held.end()) {
            if (tracing()) {
                if (it->second.local) trace("<- backup PE %d confirmed our own write", src);
                else trace("<- backup PE %d confirmed -> now %s to PE %d", src,
                           it->second.reply.op == OP_PUT_ACK ? "ACK" : "reply", it->second.dest);
            }
            release(it->second);
            held.erase(it);
        }
        auto cw = copy_waiters.find(m.seq);
        if (cw != copy_waiters.end()) {
            note("backup PE %d confirmed the full copy: re-replication done, every partition has 2 copies again", src);
            for (auto &h : cw->second) release(h);
            copy_waiters.erase(cw);
        }
        break;
    }
    default:
        serve(src, m, data, false);
    }
}

// an operation by this PE on a partition it serves (or a resend that landed here)
int memory_local(int lpe, Msg m, const void *data, int64_t *v, int64_t *v2, void *dest) {
    std::lock_guard<std::mutex> lk(mem_mu);
    *v = *v2 = 0;
    if (!hosted[lpe]) return PGAS_ERR_PEER_DOWN;
    if (m.op == OP_GET) {
        memcpy(dest, hosted[lpe] + m.offset, m.a);
        return PGAS_OK;
    }
    uint64_t token;
    int buddy;
    int err = apply(g.me, lpe, m, (const char *)data, v, v2, &token, &buddy);
    if (token) {
        held[token] = Held{g.me, buddy, Msg{}, true};
        std::lock_guard<std::mutex> lk2(g.mu);
        g.rep_local++;
    }
    return err;
}

// Send everything we serve to our backup. mem_mu held. Returns the token the
// backup confirms at the end (sync), else 0.
static uint64_t full_copy(int buddy) {
    uint64_t hw = g.heap_hw;
    uint64_t token = 0;
    double t = pgas_wtime();
    for (int lpe = 0; lpe < g.n; lpe++) {
        if (!hosted[lpe]) continue;
        Msg m = new_msg(OP_REPLICA);
        m.lpe = lpe;
        m.code = R_BEGIN;
        send_msg(buddy, m);
        m.code = R_CHUNK;
        for (uint64_t off = 0; off < hw; off += g.c.chunk) {
            m.offset = off;
            send_msg(buddy, m, hosted[lpe] + off, std::min<uint64_t>(g.c.chunk, hw - off));
        }
        m.offset = 0;
        m.code = R_TABLE;
        send_msg(buddy, m, applied[lpe], sizeof applied[lpe]);
        std::vector<int64_t> locks;
        for (auto &kv : tickets)
            if (kv.first.first == lpe)
                for (auto &t2 : kv.second) {
                    locks.push_back(kv.first.second);
                    locks.push_back(t2.first);
                    locks.push_back(t2.second);
                }
        m.code = R_LOCKS;
        send_msg(buddy, m, locks.data(), locks.size() * 8);
        m.code = R_END;
        if (g.c.sync) m.seq = token = next_token++;
        send_msg(buddy, m);
    }
    note("re-replication: copied partition(s) %s (%llu bytes each, the used part of the heap) to our new backup PE %d "
         "(%.1f ms to send)", pe_set(hosted_set()).c_str(), (unsigned long long)hw, buddy, (pgas_wtime() - t) * 1000);
    return token;
}

// A PE died holding a lock, or waiting in line for it: move the line on.
// mem_mu held.
static void recover_locks(uint64_t live) {
    for (auto &kv : tickets) {
        int lpe = kv.first.first;
        uint64_t off = kv.first.second;
        if (!hosted[lpe]) continue;
        int64_t *w = (int64_t *)(hosted[lpe] + off);
        bool changed = false;
        if (w[2] && !(live & bit(w[2] - 1))) {
            note("PE %lld died holding lock @%llu: releasing it for the next ticket", (long long)w[2] - 1,
                 (unsigned long long)off);
            kv.second.erase(w[1]);
            __atomic_store_n(&w[1], w[1] + 1, __ATOMIC_RELEASE);
            changed = true;
        }
        changed |= skip_dead_tickets(lpe, off, w, live);
        if (changed && g.c.replication) {
            Msg r = new_msg(OP_REPLICA);
            r.lpe = lpe;
            r.offset = off;
            r.code = R_ATOMIC;
            r.a = g.me;
            int64_t head[3] = {A_UNLOCK, w[1], w[2]};
            std::vector<char> payload(sizeof head + sizeof(pgas_lock_t));
            memcpy(payload.data(), head, sizeof head);
            memcpy(payload.data() + sizeof head, w, sizeof(pgas_lock_t));
            uint64_t token;
            int buddy;
            send_record(r, payload, &token, &buddy);
            if (token) {
                held[token] = Held{g.me, buddy, Msg{}, true};
                std::lock_guard<std::mutex> lk2(g.mu);
                g.rep_local++;
            }
        }
    }
}

void memory_after_view(uint32_t epoch, uint64_t removed, uint64_t live) {
    std::vector<Parked> todo;
    {
        std::lock_guard<std::mutex> lk(mem_mu);
        if (epoch <= handled_epoch) return;
        handled_epoch = epoch;
        if (g.c.replication) {
            // promotion: partitions whose primary was removed and whose backup is us
            for (int lpe = 0; lpe < g.n; lpe++) {
                if (host_of(lpe, live) != g.me || hosted[lpe]) continue;
                if (backup[lpe] && valid[lpe]) {
                    hosted[lpe] = backup[lpe];
                    backup[lpe] = nullptr;
                    valid[lpe] = false;
                    note("PROMOTION: PE %d was removed and we held its backup, so we are now the primary for PE %d's "
                         "partition. Its data is intact", lpe, lpe);
                } else if (!lost[lpe]) {
                    lost[lpe] = true;
                    note("PE %d was removed and we have no complete backup of it: its partition is lost "
                         "(PGAS_ERR_PEER_DOWN)", lpe);
                }
            }
            // keep only backups of what our predecessor serves now
            int pred = prev_live(live);
            for (int lpe = 0; lpe < g.n; lpe++) {
                if (backup[lpe] && (pred < 0 || host_of(lpe, live) != pred)) {
                    free_region(backup[lpe]);
                    valid[lpe] = false;
                    for (auto it = tickets.begin(); it != tickets.end();)
                        it = it->first.first == lpe ? tickets.erase(it) : std::next(it);
                }
            }
            memory_drain();
            // replies waiting for a backup that was removed now wait for the full copy
            std::vector<Held> orphans;
            for (auto it = held.begin(); it != held.end();) {
                if (removed & bit(it->second.buddy)) {
                    orphans.push_back(it->second);
                    it = held.erase(it);
                } else {
                    ++it;
                }
            }
            int buddy = next_live(live);
            uint64_t mine = hosted_set();
            uint64_t token = 0;
            if (buddy >= 0 && (buddy != copied_to || mine != copied_set)) {
                token = full_copy(buddy);
                copied_to = buddy;
                copied_set = mine;
            }
            if (token) copy_waiters[token] = orphans;
            else for (auto &h : orphans) release(h);
        }
        recover_locks(live);
        todo.swap(parked);
    }
    for (auto &p : todo) serve(p.src, p.m, p.data.data(), true);
    after_view_requests(removed, live, epoch);
}

// ---- API ----

extern "C" int pgas_replication_mode(void) { return !g.c.replication ? 0 : g.c.sync ? 2 : 1; }

extern "C" int pgas_host_of(int pe) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "host_of: pgas_init has not been called"), -1;
    if (pe < 0 || pe >= g.n) return fail(PGAS_ERR_PE, "host_of(%d): no such PE", pe), -1;
    std::lock_guard<std::mutex> lk(g.mu);
    set_error(PGAS_OK);
    if (!g.c.replication) return (g.live & bit(pe)) ? pe : -1;
    return host_of(pe, g.routed_live);
}

static uint64_t checksum(const char *p, uint64_t len) {
    uint64_t h = 1469598103934665603ull;
    uint64_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < len; i++) h = (h ^ (unsigned char)p[i]) * 1099511628211ull;
    return h;
}

// F8 "done when": every PE reports a checksum of each partition it serves and
// each backup it holds; they must match.
extern "C" int pgas_check_replicas(void) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "check_replicas: pgas_init has not been called");
    int err = wait_quiet();
    memory_drain();
    std::vector<std::vector<char>> sync;
    if (!err) err = exchange(nullptr, 0, sync);     // everything sent before this has arrived
    if (err) return fail(err, "check_replicas");

    std::vector<int64_t> mine;      // (partition, role 0 = primary / 1 = backup, checksum)
    uint64_t hw = g.heap_hw;
    {
        std::lock_guard<std::mutex> lk(mem_mu);
        for (int lpe = 0; lpe < g.n; lpe++) {
            if (hosted[lpe]) mine.insert(mine.end(), {lpe, 0, (int64_t)checksum(hosted[lpe], hw)});
            if (backup[lpe] && valid[lpe]) mine.insert(mine.end(), {lpe, 1, (int64_t)checksum(backup[lpe], hw)});
        }
    }
    std::vector<std::vector<char>> all;
    err = exchange(mine.data(), mine.size() * 8, all);
    if (err) return fail(err, "check_replicas");

    int64_t primary[MAX_PES], copy[MAX_PES];
    int pwho[MAX_PES], cwho[MAX_PES];
    for (int i = 0; i < MAX_PES; i++) pwho[i] = cwho[i] = -1;
    std::vector<int> members;
    for (int pe = 0; pe < g.n; pe++)
        if (pgas_is_alive(pe)) members.push_back(pe);
    for (size_t k = 0; k < all.size() && k < members.size(); k++) {
        const int64_t *t = (const int64_t *)all[k].data();
        for (size_t i = 0; i + 3 <= all[k].size() / 8; i += 3) {
            if (t[i + 1] == 0) primary[t[i]] = t[i + 2], pwho[t[i]] = members[k];
            else copy[t[i]] = t[i + 2], cwho[t[i]] = members[k];
        }
    }
    bool show = g.me == pgas_coordinator();
    int bad = 0;
    for (int lpe = 0; lpe < g.n; lpe++) {
        if (pwho[lpe] < 0) continue;
        bool match = cwho[lpe] >= 0 && copy[lpe] == primary[lpe];
        if (g.c.replication && cwho[lpe] >= 0 && !match) bad++;
        if (!show) continue;
        if (cwho[lpe] < 0)
            note("partition %d: primary on PE %d, checksum %016llx, no backup", lpe, pwho[lpe],
                 (unsigned long long)primary[lpe]);
        else
            note("partition %d: primary on PE %d %016llx, backup on PE %d %016llx -> %s", lpe, pwho[lpe],
                 (unsigned long long)primary[lpe], cwho[lpe], (unsigned long long)copy[lpe],
                 match ? "MATCH" : "DIFFERENT");
    }
    if (bad) return fail(PGAS_ERR_REPLICA_MISMATCH, "%d partition(s) differ from their backup", bad);
    return set_error(PGAS_OK);
}
