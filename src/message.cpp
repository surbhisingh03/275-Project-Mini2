// Sending and dispatching messages. handle_msg runs on the transport's reader
// thread ("net"), so the program on the receiving PE never calls receive.
#include "internal.h"

#include <string.h>

static const char *op_name[] = {"HELLO",   "HEARTBEAT", "PUT",    "PUT_ACK", "GET",     "GET_REPLY",
                                "ATOMIC",  "ATOMIC_REPLY", "COLL", "SUSPECT", "PROPOSE", "PROMISE",
                                "COMMIT",  "STALE",     "REPLICA", "REPLICA_ACK", "BYE"};

Msg new_msg(int op) {
    Msg m;
    m.op = op;
    m.src = g.me;
    m.epoch = __atomic_load_n(&g.epoch, __ATOMIC_RELAXED);
    return m;
}

void send_msg(int pe, Msg m, const void *data, size_t len) {
    if (g.cut || pe == g.me) return;      // simulated cable pull drops everything
    m.len = len;
    transport_send(pe, m, data);
}

// F4: run under the partition lock (memory.cpp), so read-modify-write is one
// step. The word is still stored atomically for pgas_wait_until readers.
int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b) {
    int64_t old = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    switch (kind) {
    case A_FETCH: break;
    case A_SWAP:  __atomic_store_n(p, a, __ATOMIC_RELEASE); break;
    case A_ADD:   __atomic_store_n(p, old + a, __ATOMIC_RELEASE); break;
    case A_CSWAP: if (old == b) __atomic_store_n(p, a, __ATOMIC_RELEASE); break;
    }
    return old;
}

// Epoch fencing: a PE that the group removed (it crashed and came back, was
// paused, or was cut off) may still think it is a member. Anything it sends
// is refused, and we tell it so once in a while.
static bool fenced_out(int src, const Msg &m) {
    static int64_t last_told[MAX_PES];
    uint32_t epoch;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.live & bit(src)) return false;
        if (g.left & bit(src)) return true;     // finished normally, ignore stragglers
        epoch = g.epoch;
    }
    int64_t now = now_ms();
    bool tell = now - last_told[src] > 300;
    if (tell) {
        last_told[src] = now;
        note("rejected %s from PE %d: it is still in view %u, but PE %d was removed from the group (we are in view "
             "%u). Zombie fencing -> PGAS_ERR_STALE_EPOCH",
             m.op < OP_COUNT ? op_name[m.op] : "?", src, m.epoch, src, epoch);
    }
    // a request gets an error reply so the caller returns at once
    int reply = m.op == OP_PUT ? OP_PUT_ACK : m.op == OP_GET ? OP_GET_REPLY : m.op == OP_ATOMIC ? OP_ATOMIC_REPLY : -1;
    if (reply >= 0) {
        Msg r = new_msg(reply);
        r.seq = m.seq;
        r.code = PGAS_ERR_STALE_EPOCH;
        send_msg(src, r);
    }
    if (tell) {
        Msg s = new_msg(OP_STALE);
        send_msg(src, s);
    }
    return true;
}

void handle_msg(int src, const Msg &m, const char *data) {
    if (g.cut || src < 0 || src >= g.n) return;
    if (m.op != OP_HELLO && fenced_out(src, m)) return;
    saw_peer(src);

    switch (m.op) {
    case OP_HEARTBEAT:
        g.their_hb[src] = m.a;                          // echo it back in our next heartbeat
        if (m.b > g.echo[src]) g.echo[src] = m.b;       // they heard our heartbeat sent at time b
        if (tracing(2)) trace("<- heartbeat from PE %d", src);
        break;
    case OP_PUT:
    case OP_GET:
    case OP_ATOMIC:
    case OP_REPLICA:
    case OP_REPLICA_ACK:
        memory_msg(src, m, data);
        break;
    case OP_PUT_ACK:
    case OP_GET_REPLY:
    case OP_ATOMIC_REPLY:
        finish_request(src, m, data);
        break;
    case OP_COLL: {
        std::lock_guard<std::mutex> lk(g.mu);
        g.inbox[CollKey(m.epoch, m.seq, m.offset, src)] = std::vector<char>(data, data + m.len);
        g.cv.notify_all();
        break;
    }
    case OP_SUSPECT:
    case OP_PROPOSE:
    case OP_PROMISE:
    case OP_COMMIT:
    case OP_STALE:
        member_msg(src, m);
        break;
    case OP_BYE: {
        if (tracing()) trace("<- PE %d is finished (BYE)", src);
        std::lock_guard<std::mutex> lk(g.mu);
        g.left |= bit(src);
        g.cv.notify_all();
        break;
    }
    }
}
