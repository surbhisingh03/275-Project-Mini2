// Buddy replication (feature 15) and promoting the buddy (feature 16).
// Turned on with PGAS_REPLICATE=sync or async, off by default.
//
// Logical PE L's memory lives on host_of(L): the first live process at or
// after L in the ring. While everybody is alive that's L itself. The host's
// buddy is the next live process after it, and keeps a backup copy of all the
// memory the host serves. Every write the host applies is sent on to the buddy,
// in the order it was applied.
//
// When a host dies, its buddy is by definition the new host_of(L), so it turns
// the backup into the real thing and keeps serving L. pgas_n_pes() doesn't
// change. Writers keep every write until it's acknowledged and resend it to the
// new host. The (writer, seq) of the last write applied for each logical PE is
// copied to the buddy with the data, so a resent write that already reached
// the backup isn't applied twice: fetch_add stays exact.
//
// Afterwards every survivor copies the memory it serves to its (new) buddy, so
// the job can survive the next failure too. A host and its buddy dying at the
// same time loses that memory.
#include "internal.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

// what an OP_REPLICA message carries, in Msg.code
enum RepKind {
    R_WRITE,    // a put the host applied
    R_ATOMIC,   // an atomic: payload is the new value and the old one
    R_BEGIN,    // a full copy of target starts, the backup is not usable until R_END
    R_CHUNK,    // part of a full copy
    R_TABLE,    // the last applied (seq, result) per writer
    R_END,      // full copy done
};

// last write applied to a logical PE from one writer
struct Applied {
    uint64_t seq;
    int64_t result;
};

// a reply we hold back until the buddy has the write (sync mode)
struct Held {
    int dest;       // writer, or us
    int buddy;
    Msg reply;
};

// a request for memory we don't serve yet: the writer already knows about a
// failover that we haven't finished handling
struct Parked {
    int src;
    Msg m;
    std::vector<char> data;
};

// Everything below is guarded by rep_mu. Lock order: rep_mu, then g.mu.
static std::mutex rep_mu;
static char *hosted[MAX_PES];           // memory we serve, hosted[g.me] = g.heap
static char *backup[MAX_PES];           // backups we keep for our predecessor
static bool valid[MAX_PES];             // backup is a complete copy
static bool lost[MAX_PES];              // we should serve it, but had no backup
static Applied applied[MAX_PES][MAX_PES];   // [logical PE][writer]
static int copied_to = -1;              // buddy holding a full copy of what we serve
static uint64_t copied_set = 0;         // which PEs that copy covered
static uint64_t handled_dead = 0;       // dead set the last failover step was for
static std::map<uint64_t, Held> held;   // by token
static uint64_t next_token = 1;
static std::vector<Parked> parked;

int host_of(int lpe, uint64_t dead) {
    for (int i = 0; i < g.n; i++) {
        int pe = (lpe + i) % g.n;
        if (!(dead & bit(pe))) return pe;
    }
    return -1;
}

static int next_live(uint64_t gone) {
    for (int i = 1; i < g.n; i++) {
        int pe = (g.me + i) % g.n;
        if (!(gone & bit(pe))) return pe;
    }
    return -1;
}

static int prev_live(uint64_t gone) {
    for (int i = 1; i < g.n; i++) {
        int pe = (g.me - i + g.n) % g.n;
        if (!(gone & bit(pe))) return pe;
    }
    return -1;
}

static uint64_t gone_now() {
    std::lock_guard<std::mutex> lk(g.mu);
    return g.dead | g.left;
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

bool replica_init() {
    hosted[g.me] = g.heap;
    if (!g.rep_mode || g.n < 2) return true;
    // all heaps start as zeros, so the backup of our predecessor is complete
    int pred = (g.me - 1 + g.n) % g.n;
    backup[pred] = new_region();
    if (!backup[pred]) return false;
    valid[pred] = true;
    copied_to = (g.me + 1) % g.n;
    copied_set = bit(g.me);
    return true;
}

void replica_stop() {
    std::lock_guard<std::mutex> lk(rep_mu);
    for (int pe = 0; pe < MAX_PES; pe++) {
        if (pe != g.me) free_region(hosted[pe]);
        free_region(backup[pe]);
    }
    hosted[g.me] = nullptr;
}

// pgas_malloc zeroes new blocks. All PEs allocate the same blocks, so each one
// zeroes its own copies of the other PEs' memory too.
void replica_clear(uint64_t offset, size_t len) {
    std::lock_guard<std::mutex> lk(rep_mu);
    for (int pe = 0; pe < g.n; pe++) {
        if (hosted[pe] && hosted[pe] != g.heap) memset(hosted[pe] + offset, 0, len);
        if (backup[pe]) memset(backup[pe] + offset, 0, len);
    }
}

// hand a held reply to whoever was waiting for it. rep_mu held
static void release(const Held &h) {
    if (h.dest == g.me) {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.rep_local > 0) g.rep_local--;
        g.cv.notify_all();
    } else {
        send_msg(h.dest, h.reply);
    }
}

// Apply a put or atomic from writer src to logical PE lpe, which we serve, and
// send it on to our buddy. rep_mu held. If the buddy has to confirm first
// (sync mode), *wait_for is set to the buddy and *token to the confirmation id.
static int apply(int src, int lpe, const Msg &m, const char *data, int64_t *value, int *wait_for,
                 uint64_t *token) {
    *wait_for = -1;
    *token = 0;
    char *base = hosted[lpe];
    if (!base) return PGAS_ERR_PEER_DEAD;
    Applied &last = applied[lpe][src];
    if (m.seq && m.seq <= last.seq) {       // resent after a failover, it's already in
        note("PE %d resent a write to PE %d that the backup already had, not applied again",  src, lpe);
        *value = last.result;
        return PGAS_OK;
    }

    Msg r = new_msg(OP_REPLICA);
    r.target = lpe;
    r.offset = m.offset;
    r.a = src;
    r.b = m.seq;
    int64_t pair[2];
    const void *payload;
    size_t plen;
    if (m.op == OP_PUT) {
        if (!in_heap(m.offset, m.len)) return PGAS_ERR_RANGE;
        heap_write_at(base, m.offset, data, m.len);
        r.code = R_WRITE;
        payload = data;
        plen = m.len;
        *value = 0;
    } else {
        if (!in_heap(m.offset, 8)) return PGAS_ERR_RANGE;
        if (m.offset % 8) return PGAS_ERR_ALIGN;
        int64_t *p = (int64_t *)(base + m.offset);
        *value = do_atomic(p, m.code, m.a, m.b);
        pair[0] = __atomic_load_n(p, __ATOMIC_SEQ_CST);     // nobody else writes it, we hold rep_mu
        pair[1] = *value;
        r.code = R_ATOMIC;
        payload = pair;
        plen = sizeof pair;
    }
    if (m.seq) last = Applied{m.seq, *value};

    int buddy = next_live(gone_now());
    if (buddy < 0) return PGAS_OK;          // nobody left to keep a copy
    if (m.op == OP_ATOMIC && m.code == A_FETCH) return PGAS_OK;     // a read, nothing to copy
    if (g.rep_mode == REP_SYNC) {
        r.seq = *token = next_token++;
        *wait_for = buddy;
    }
    if (tracing())
        trace("-> copy to buddy PE %d: PE %d's memory, offset %llu, %s%s", buddy, lpe, (unsigned long long)m.offset,
              m.op == OP_PUT ? preview(data, m.len).c_str() : ("new value " + std::to_string(pair[0])).c_str(),
              g.rep_mode == REP_SYNC ? " (we hold the ACK until it confirms)" : " (async: ACK not held)");
    send_msg(buddy, r, payload, plen);
    return PGAS_OK;
}

// put/get/atomic from another PE, for a logical PE we may be serving
static void serve(int src, const Msg &m, const char *data) {
    std::lock_guard<std::mutex> lk(rep_mu);
    int lpe = m.target;
    int op = m.op == OP_PUT ? OP_ACK : m.op == OP_GET ? OP_GET_REPLY : OP_ATOMIC_REPLY;
    Msg r = new_msg(op);
    r.seq = m.seq;
    r.target = lpe;
    r.offset = m.offset;
    if (lpe >= g.n) {
        r.code = PGAS_ERR_PE;
        send_msg(src, r);
        return;
    }
    if (!hosted[lpe] && !lost[lpe]) {
        // the sender is ahead of us, keep it until we have promoted the backup
        if (tracing())
            trace("<- request from PE %d for PE %d's memory: we haven't taken it over yet, parking it", src, lpe);
        parked.push_back(Parked{src, m, std::vector<char>(data, data + m.len)});
        return;
    }
    if (m.op == OP_GET) {
        if (!hosted[lpe]) r.code = PGAS_ERR_PEER_DEAD;
        else if (!in_heap(m.offset, m.a)) r.code = PGAS_ERR_RANGE;
        else {
            if (tracing())
                trace("<- GET from PE %d: read %lld bytes of PE %d's memory at offset %llu %s, reply -> PE %d", src,
                      (long long)m.a, lpe, (unsigned long long)m.offset, preview(hosted[lpe] + m.offset, m.a).c_str(), src);
            send_msg(src, r, hosted[lpe] + m.offset, m.a);
            return;
        }
        send_msg(src, r);
        return;
    }
    bool isolated;
    {
        std::lock_guard<std::mutex> lk2(g.mu);
        isolated = g.isolated;
    }
    if (isolated) {     // we may have been cut off and replaced: don't take writes
        r.code = PGAS_ERR_ISOLATED;
        send_msg(src, r);
        return;
    }
    int64_t value = 0;
    int buddy;
    uint64_t token;
    if (tracing()) {
        if (m.op == OP_PUT)
            trace("<- PUT from PE %d: wrote %llu bytes into PE %d's memory at offset %llu %s. Our program was not involved",
                  src, (unsigned long long)m.len, lpe, (unsigned long long)m.offset, preview(data, m.len).c_str());
        else
            trace("<- ATOMIC %s from PE %d on PE %d's memory at offset %llu", atomic_name(m.code, m.a, m.b).c_str(), src,
                  lpe, (unsigned long long)m.offset);
    }
    r.code = apply(src, lpe, m, data, &value, &buddy, &token);
    r.a = value;
    if (tracing() && !token)
        trace("-> %s to PE %d%s", m.op == OP_PUT ? "ACK" : "reply", src,
              m.op == OP_ATOMIC ? (", old value " + std::to_string(value)).c_str() : "");
    if (token) held[token] = Held{src, buddy, r};
    else send_msg(src, r);
}

// the host sent us a write or part of a full copy
static void keep_backup(int src, const Msg &m, const char *data) {
    std::lock_guard<std::mutex> lk(rep_mu);
    int lpe = m.target;
    bool ok = lpe < g.n && !hosted[lpe];    // if we serve it ourselves, the sender is behind
    if (ok && !backup[lpe]) {
        backup[lpe] = new_region();
        valid[lpe] = false;
        ok = backup[lpe] != nullptr;
    }
    if (ok && tracing() && (m.code == R_WRITE || m.code == R_ATOMIC))
        trace("<- backup copy from PE %d: PE %d's memory, offset %llu, %s. Kept in case PE %d dies", src, lpe,
              (unsigned long long)m.offset, preview(data, m.code == R_ATOMIC ? 8 : m.len).c_str(), src);
    if (ok) {
        char *base = backup[lpe];
        switch (m.code) {
        case R_WRITE:
        case R_CHUNK:
            if (in_heap(m.offset, m.len)) heap_write_at(base, m.offset, data, m.len);
            break;
        case R_ATOMIC: {
            int64_t pair[2];
            if (m.len != sizeof pair || !in_heap(m.offset, 8)) break;
            memcpy(pair, data, sizeof pair);
            __atomic_store_n((int64_t *)(base + m.offset), pair[0], __ATOMIC_SEQ_CST);
            break;
        }
        case R_BEGIN:
            valid[lpe] = false;
            break;
        case R_TABLE:
            if (m.len == g.n * sizeof(Applied)) memcpy(applied[lpe], data, m.len);
            break;
        case R_END:
            valid[lpe] = true;
            break;
        }
        if ((m.code == R_WRITE || m.code == R_ATOMIC) && m.b) {
            Applied &last = applied[lpe][m.a];
            if ((uint64_t)m.b > last.seq) {
                last.seq = m.b;
                last.result = 0;
                if (m.code == R_ATOMIC) memcpy(&last.result, data + 8, 8);
            }
        }
    }
    if (m.seq) {    // sync mode: the host is waiting for this
        Msg a = new_msg(OP_REPLICA_ACK);
        a.seq = m.seq;
        send_msg(src, a);
    }
}

void replica_msg(int src, const Msg &m, const char *data) {
    switch (m.op) {
    case OP_REPLICA:
        keep_backup(src, m, data);
        break;
    case OP_REPLICA_ACK: {
        std::lock_guard<std::mutex> lk(rep_mu);
        auto it = held.find(m.seq);
        if (it == held.end()) return;
        if (tracing()) {
            if (it->second.dest == g.me) trace("<- buddy PE %d confirmed our own write", src);
            else trace("<- buddy PE %d confirmed, now -> %s to PE %d", src,
                       it->second.reply.op == OP_ACK ? "ACK" : "reply", it->second.dest);
        }
        release(it->second);
        held.erase(it);
        break;
    }
    default:
        serve(src, m, data);
    }
}

// put or atomic by this PE to memory it serves
int replica_local_write(int lpe, Msg m, const void *data, int64_t *value) {
    std::lock_guard<std::mutex> lk(rep_mu);
    int buddy;
    uint64_t token;
    int err = apply(g.me, lpe, m, (const char *)data, value, &buddy, &token);
    if (token) {
        held[token] = Held{g.me, buddy, Msg{}};
        std::lock_guard<std::mutex> lk2(g.mu);
        g.rep_local++;          // pgas_quiet waits for it
    }
    return err;
}

int replica_local_read(int lpe, uint64_t offset, void *dest, size_t len) {
    std::lock_guard<std::mutex> lk(rep_mu);
    if (!hosted[lpe]) return PGAS_ERR_PEER_DEAD;
    memmove(dest, hosted[lpe] + offset, len);
    return PGAS_OK;
}

// Our buddy died: it will never confirm, so let the held replies go. The data
// is safe with us, and gets copied to the next buddy after the agreement.
void replica_peer_dead(uint64_t fresh) {
    if (!g.rep_mode) return;
    std::lock_guard<std::mutex> lk(rep_mu);
    for (auto it = held.begin(); it != held.end();) {
        if (fresh & bit(it->second.buddy)) {
            release(it->second);
            it = held.erase(it);
        } else {
            ++it;
        }
    }
}

// send everything we serve to our buddy. rep_mu held
static void full_copy(int buddy) {
    uint64_t hw = g.heap_hw;
    double t = pgas_wtime();
    int count = 0;
    for (int lpe = 0; lpe < g.n; lpe++) {
        if (!hosted[lpe]) continue;
        Msg m = new_msg(OP_REPLICA);
        m.target = lpe;
        m.code = R_BEGIN;
        send_msg(buddy, m);
        m.code = R_CHUNK;
        for (uint64_t off = 0; off < hw; off += CHUNK) {
            m.offset = off;
            send_msg(buddy, m, hosted[lpe] + off, std::min<uint64_t>(CHUNK, hw - off));
        }
        m.offset = 0;
        m.code = R_TABLE;
        send_msg(buddy, m, applied[lpe], g.n * sizeof(Applied));
        m.code = R_END;
        send_msg(buddy, m);
        count++;
    }
    note("copied %d heap(s), %.1f KB each, to new buddy PE %d (%.1f ms)", 
            count, hw / 1024.0, buddy, (pgas_wtime() - t) * 1000);
}

// The survivors agreed on a new dead set. Promote backups, drop the ones we no
// longer need, copy to our new buddy, then resend what the dead never
// acknowledged. Runs on whichever library thread saw the agreement.
void replica_after_agreement() {
    if (!g.rep_mode) return;
    uint64_t dead;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (!g.agreed_new || g.isolated) return;
        g.agreed_new = false;
        dead = g.agreed_dead;
    }
    std::vector<Parked> todo;
    {
        std::lock_guard<std::mutex> lk(rep_mu);
        if ((dead & handled_dead) != handled_dead) return;      // older than what we did
        handled_dead = dead;

        for (int lpe = 0; lpe < g.n; lpe++) {
            if (host_of(lpe, dead) != g.me || hosted[lpe]) continue;
            if (backup[lpe] && valid[lpe]) {
                hosted[lpe] = backup[lpe];
                backup[lpe] = nullptr;
                valid[lpe] = false;
                note("PE %d died, serving its memory from our backup",  lpe);
            } else if (!lost[lpe]) {
                lost[lpe] = true;
                note("PE %d died and we have no backup of it, its memory is lost",  lpe);
            }
        }

        // we only back up what our predecessor serves now
        int pred = prev_live(dead);
        for (int lpe = 0; lpe < g.n; lpe++) {
            if (backup[lpe] && (pred < 0 || host_of(lpe, dead) != pred)) {
                free_region(backup[lpe]);
                valid[lpe] = false;
            }
        }

        int buddy = next_live(gone_now());
        uint64_t mine = hosted_set();
        if (buddy >= 0 && (buddy != copied_to || mine != copied_set)) {
            full_copy(buddy);
            copied_to = buddy;
            copied_set = mine;
        }
        todo.swap(parked);
    }
    for (auto &p : todo) serve(p.src, p.m, p.data.data());
    resend_after_failover(dead);
}

// ---- API ----

extern "C" int pgas_replication(void) { return g.rep_mode; }

extern "C" int pgas_host_of(int pe) {
    if (!g.ready) return set_error(PGAS_ERR_STATE), -1;
    if (pe < 0 || pe >= g.n) return set_error(PGAS_ERR_PE), -1;
    std::lock_guard<std::mutex> lk(g.mu);
    set_error(PGAS_OK);
    if (!g.rep_mode) return (g.dead & bit(pe)) ? -1 : pe;
    return host_of(pe, g.routed_dead);
}

// Writes through pgas_put and the atomics are copied to the buddy by the
// library. Plain C stores into our own heap aren't seen, so the program calls
// this for memory it wrote that way.
extern "C" int pgas_backup(const void *ptr, size_t nbytes) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    if (!pgas_addr_is_symmetric(ptr, nbytes)) return set_error(PGAS_ERR_RANGE);
    if (!g.rep_mode || nbytes == 0) return set_error(PGAS_OK);
    uint64_t off = pgas_local_offset(ptr);
    std::lock_guard<std::mutex> lk(rep_mu);
    int buddy = next_live(gone_now());
    if (buddy < 0) return set_error(PGAS_OK);
    for (uint64_t done = 0; done < nbytes; done += CHUNK) {
        Msg r = new_msg(OP_REPLICA);
        r.target = g.me;
        r.offset = off + done;
        r.code = R_WRITE;
        r.a = g.me;
        if (g.rep_mode == REP_SYNC) {
            r.seq = next_token++;
            held[r.seq] = Held{g.me, buddy, Msg{}};
            std::lock_guard<std::mutex> lk2(g.mu);
            g.rep_local++;
        }
        send_msg(buddy, r, g.heap + off + done, std::min<uint64_t>(CHUNK, nbytes - done));
    }
    return set_error(PGAS_OK);
}
