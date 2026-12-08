// Sending and handling messages. handle_msg runs on the transport's thread, so
// the application on the target never has to receive anything.
#include "internal.h"

#include <stdio.h>
#include <string.h>

static const char *op_name[] = {"HELLO", "PUT", "ACK", "GET", "GET_REPLY", "ATOMIC",
                                "ATOMIC_REPLY", "COLL", "HEARTBEAT", "MEMBER", "BYE"};

Msg new_msg(int op) {
    Msg m;
    memset(&m, 0, sizeof m);
    m.magic = MAGIC;
    m.op = op;
    m.src = g.me;
    return m;
}

void send_msg(int pe, Msg m, const void *data, size_t len) {
    m.len = len;
    if (g.debug)
        fprintf(stderr, "[pe %d] -> %d %s off=%llu len=%llu\n", g.me, pe, op_name[m.op],
                (unsigned long long)m.offset, (unsigned long long)m.len);
    g.last_sent[pe] = now_ms();
    transport_send(pe, m, data);
}

void heap_write(uint64_t offset, const void *src, size_t len) {
    // a single aligned word is probably a flag somebody is spinning on
    if (len == 8 && offset % 8 == 0) {
        int64_t v;
        memcpy(&v, src, 8);
        __atomic_store_n((int64_t *)(g.heap + offset), v, __ATOMIC_RELEASE);
    } else {
        memmove(g.heap + offset, src, len);
    }
}

int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b) {
    switch (kind) {
    case A_FETCH: return __atomic_load_n(p, __ATOMIC_SEQ_CST);
    case A_SET:   return __atomic_exchange_n(p, a, __ATOMIC_SEQ_CST);
    case A_ADD:   return __atomic_fetch_add(p, a, __ATOMIC_SEQ_CST);
    case A_CSWAP: {
        int64_t expected = b;   // gets the old value if the swap fails
        __atomic_compare_exchange_n(p, &expected, a, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return expected;
    }
    }
    return 0;
}

static bool in_heap(uint64_t offset, uint64_t len) {
    return offset <= g.heap_size && len <= g.heap_size - offset;
}

static void one_less_inflight(int pe) {     // g.mu held
    if (g.inflight[pe] > 0) g.inflight[pe]--;
    if (g.inflight[pe] == 0) g.cv.notify_all();
}

static void finish_request(int src, const Msg &m, const char *data) {
    std::lock_guard<std::mutex> lk(g.mu);
    auto it = g.requests.find(m.seq);
    if (it == g.requests.end()) return;     // it already timed out
    Request &r = it->second;
    r.err = m.code;
    r.value = m.a;
    if (m.op == OP_GET_REPLY && !r.err) {
        if (m.len == r.len) memcpy(r.dest, data, r.len);
        else r.err = PGAS_ERR_RANGE;
    }
    r.done = true;
    if (r.nbi) {
        if (r.err) g.put_error = r.err;
        g.requests.erase(it);
        one_less_inflight(src);
    }
    g.cv.notify_all();
}

void handle_msg(int src, const Msg &m, const char *data) {
    {
        // a process that was declared dead doesn't get to write anything
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.dead & bit(src)) return;
    }
    saw_peer(src);
    if (g.debug && m.op <= OP_BYE)
        fprintf(stderr, "[pe %d] <- %d %s off=%llu len=%llu\n", g.me, src, op_name[m.op],
                (unsigned long long)m.offset, (unsigned long long)m.len);

    switch (m.op) {
    case OP_PUT: {
        Msg r = new_msg(OP_ACK);
        if (in_heap(m.offset, m.len)) heap_write(m.offset, data, m.len);
        else r.code = PGAS_ERR_RANGE;
        send_msg(src, r);
        break;
    }
    case OP_ACK: {
        std::lock_guard<std::mutex> lk(g.mu);
        if (m.code) g.put_error = m.code;
        one_less_inflight(src);
        break;
    }
    case OP_GET: {
        Msg r = new_msg(OP_GET_REPLY);
        r.seq = m.seq;
        if (in_heap(m.offset, m.a)) {
            send_msg(src, r, g.heap + m.offset, m.a);
        } else {
            r.code = PGAS_ERR_RANGE;
            send_msg(src, r);
        }
        break;
    }
    case OP_ATOMIC: {
        Msg r = new_msg(OP_ATOMIC_REPLY);
        r.seq = m.seq;
        if (!in_heap(m.offset, 8)) r.code = PGAS_ERR_RANGE;
        else if (m.offset % 8) r.code = PGAS_ERR_ALIGN;
        else r.a = do_atomic((int64_t *)(g.heap + m.offset), m.code, m.a, m.b);
        send_msg(src, r);
        break;
    }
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
    case OP_HEARTBEAT:
        break;
    case OP_MEMBER:
        member_msg(src, m.a);
        break;
    case OP_BYE: {
        std::lock_guard<std::mutex> lk(g.mu);
        g.left |= bit(src);
        check_agreement();
        g.cv.notify_all();
        break;
    }
    }
}
