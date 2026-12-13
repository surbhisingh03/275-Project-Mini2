// Sending and handling messages. handle_msg runs on the transport's thread, so
// the application on the target never has to receive anything.
#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *op_name[] = {"HELLO", "PUT", "ACK", "GET", "GET_REPLY", "ATOMIC",
                                "ATOMIC_REPLY", "COLL", "HEARTBEAT", "MEMBER", "BYE",
                                "REPLICA", "REPLICA_ACK"};

// ---- demo trace ----

thread_local const char *trace_who = "app";

// One line per call, written in one go so lines from different threads don't
// mix. Coloured by PE when stderr is a terminal.
void trace(const char *fmt, ...) {
    static const char *colors[] = {"\033[36m", "\033[33m", "\033[35m", "\033[32m", "\033[34m", "\033[31m"};
    static const bool color = isatty(2) && !getenv("NO_COLOR");
    char line[600];
    int n = snprintf(line, sizeof line, "%s[PE %d %-3s %9.3f ms]%s ", color ? colors[g.me % 6] : "", g.me,
                     trace_who, (pgas_wtime() - g.t0) * 1000, color ? "\033[0m" : "");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    (void)!write(2, line, n);
}

// Messages that are always printed (a PE died, a backup was promoted...). In
// the trace format when PGAS_TRACE is on, so they line up with the rest.
void note(const char *fmt, ...) {
    char msg[480];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (tracing()) trace("** %s", msg);
    else fprintf(stderr, "pgas PE %d: %s\n", g.me, msg);
}

// what the bytes look like: an 8 byte write is shown as a number, otherwise
// the first readable text in it, otherwise the first bytes in hex
std::string preview(const void *data, size_t len) {
    if (!data || !len) return "";
    const unsigned char *p = (const unsigned char *)data;
    char buf[96];
    if (len == 8) {
        int64_t v;
        memcpy(&v, p, 8);
        snprintf(buf, sizeof buf, "value %lld", (long long)v);
        return buf;
    }
    size_t start = 0, run = 0;
    for (size_t i = 0; i < len && i < 4096; i++) {
        if (p[i] >= 32 && p[i] < 127) {
            if (run++ == 0) start = i;
            if (run >= 4) break;
        } else {
            run = 0;
        }
    }
    if (run >= 4) {
        size_t end = start;
        while (end < len && p[end] >= 32 && p[end] < 127 && end - start < 48) end++;
        bool more = end < len && p[end] >= 32 && p[end] < 127;
        snprintf(buf, sizeof buf, "\"%.*s%s\"", (int)(end - start), (const char *)p + start, more ? "..." : "");
        return buf;
    }
    int k = snprintf(buf, sizeof buf, "bytes");
    for (size_t i = 0; i < len && i < 8; i++) k += snprintf(buf + k, sizeof buf - k, " %02x", p[i]);
    if (len > 8) snprintf(buf + k, sizeof buf - k, " ...");
    return buf;
}

std::string atomic_name(int kind, int64_t a, int64_t b) {
    char buf[64];
    switch (kind) {
    case A_FETCH: return "fetch";
    case A_SET:   snprintf(buf, sizeof buf, "set/swap(%lld)", (long long)a); break;
    case A_ADD:   snprintf(buf, sizeof buf, "fetch_add(%+lld)", (long long)a); break;
    case A_CSWAP: snprintf(buf, sizeof buf, "compare_swap(if %lld then %lld)", (long long)b, (long long)a); break;
    default:      return "atomic";
    }
    return buf;
}

std::string pe_set(uint64_t mask) {
    std::string s = "{";
    for (int pe = 0; pe < 64; pe++) {
        if (!(mask & bit(pe))) continue;
        if (s.size() > 1) s += ",";
        s += std::to_string(pe);
    }
    return s + "}";
}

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

void heap_write_at(char *base, uint64_t offset, const void *src, size_t len) {
    // a single aligned word is probably a flag somebody is spinning on
    if (len == 8 && offset % 8 == 0) {
        int64_t v;
        memcpy(&v, src, 8);
        __atomic_store_n((int64_t *)(base + offset), v, __ATOMIC_RELEASE);
    } else {
        memmove(base + offset, src, len);
    }
}

void heap_write(uint64_t offset, const void *src, size_t len) { heap_write_at(g.heap, offset, src, len); }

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
    if (tracing()) {
        if (m.code) trace("<- reply from PE %d: error: %s", src, pgas_errmsg(m.code));
        else if (m.op == OP_GET_REPLY)
            trace("<- GET reply from PE %d: %llu bytes %s, copied into our buffer", src, (unsigned long long)m.len,
                  preview(data, m.len).c_str());
        else trace("<- ATOMIC reply from PE %d: old value was %lld", src, (long long)m.a);
    }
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
    if (g.debug && m.op < OP_COUNT)
        fprintf(stderr, "[pe %d] <- %d %s off=%llu len=%llu\n", g.me, src, op_name[m.op],
                (unsigned long long)m.offset, (unsigned long long)m.len);

    // with replication on, memory is reached through replica.cpp: it may be
    // a dead PE's memory we now serve, and every write is copied to the buddy
    if (g.rep_mode && (m.op == OP_PUT || m.op == OP_GET || m.op == OP_ATOMIC || m.op == OP_REPLICA ||
                       m.op == OP_REPLICA_ACK)) {
        replica_msg(src, m, data);
        return;
    }

    switch (m.op) {
    case OP_PUT: {
        Msg r = new_msg(OP_ACK);
        r.seq = m.seq;
        r.offset = m.offset;
        if (in_heap(m.offset, m.len)) heap_write(m.offset, data, m.len);
        else r.code = PGAS_ERR_RANGE;
        if (tracing()) {
            trace("<- PUT from PE %d: wrote %llu bytes at offset %llu %s into our heap. Our program was not involved",
                  src, (unsigned long long)m.len, (unsigned long long)m.offset, preview(data, m.len).c_str());
            trace("-> ACK to PE %d (the put is in our memory)", src);
        }
        send_msg(src, r);
        break;
    }
    case OP_ACK: {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.rep_mode) {       // drop the copy we kept for resending
            auto it = g.pending.find(m.seq);
            if (it == g.pending.end()) break;   // a duplicate after a resend
            g.pending.erase(it);
        }
        if (m.code) g.put_error = m.code;
        one_less_inflight(src);
        if (tracing())
            trace("<- ACK from PE %d: put at offset %llu confirmed (%ld put(s) to PE %d still unconfirmed)", src,
                  (unsigned long long)m.offset, g.inflight[src], src);
        break;
    }
    case OP_GET: {
        Msg r = new_msg(OP_GET_REPLY);
        r.seq = m.seq;
        if (in_heap(m.offset, m.a)) {
            if (tracing())
                trace("<- GET from PE %d: read %lld bytes at offset %llu %s, reply -> PE %d", src, (long long)m.a,
                      (unsigned long long)m.offset, preview(g.heap + m.offset, m.a).c_str(), src);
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
        if (tracing() && !r.code)
            trace("<- ATOMIC %s from PE %d at offset %llu: %lld -> %lld, reply old value -> PE %d",
                  atomic_name(m.code, m.a, m.b).c_str(), src, (unsigned long long)m.offset, (long long)r.a,
                  (long long)*(int64_t *)(g.heap + m.offset), src);
        send_msg(src, r);
        break;
    }
    case OP_GET_REPLY:
    case OP_ATOMIC_REPLY:
        finish_request(src, m, data);
        break;
    case OP_COLL: {
        if (tracing(2)) trace("<- collective message from PE %d (#%llu round %llu)", src, (unsigned long long)m.seq,
                              (unsigned long long)m.offset);
        std::lock_guard<std::mutex> lk(g.mu);
        g.inbox[CollKey(m.epoch, m.seq, m.offset, src)] = std::vector<char>(data, data + m.len);
        g.cv.notify_all();
        break;
    }
    case OP_HEARTBEAT:
        if (tracing(2)) trace("<- heartbeat from PE %d", src);
        break;
    case OP_MEMBER:
        if (tracing()) trace("<- PE %d says these PEs are dead: %s", src, pe_set(m.a).c_str());
        member_msg(src, m.a);
        break;
    case OP_BYE: {
        if (tracing()) trace("<- PE %d is finished (BYE)", src);
        {
            std::lock_guard<std::mutex> lk(g.mu);
            g.left |= bit(src);
            check_agreement();
            g.cv.notify_all();
        }
        replica_after_agreement();
        break;
    }
    }
}
