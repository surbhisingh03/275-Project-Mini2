// Demo-friendly output: the trace (trace = 1 in the config, or PGAS_TRACE=1),
// notes that are always printed, and error explanations.
#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

thread_local const char *trace_who = "app";
static thread_local int last_error = PGAS_OK;

static void emit(const char *prefix_mark, const char *msg) {
    static const char *colors[] = {"\033[36m", "\033[33m", "\033[35m", "\033[32m", "\033[34m", "\033[31m"};
    static const bool color = isatty(2) && !getenv("NO_COLOR");
    char line[700];
    int n = snprintf(line, sizeof line, "%s[PE %d %-3s %9.3f ms]%s %s%s", color ? colors[(g.me < 0 ? 0 : g.me) % 6] : "",
                     g.me, trace_who, (pgas_wtime() - g.t0) * 1000, color ? "\033[0m" : "", prefix_mark, msg);
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    (void)!write(2, line, n);   // one write per line, so threads don't mix
}

void trace(const char *fmt, ...) {
    char msg[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    emit("", msg);
}

// important events (suspicion, view change, promotion, fencing): always shown
void note(const char *fmt, ...) {
    char msg[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (tracing()) emit("** ", msg);
    else fprintf(stderr, "pgas PE %d: %s\n", g.me, msg);
}

int set_error(int err) {
    last_error = err;
    return err;
}

// Set an error and, when tracing, say exactly what was wrong
int fail(int err, const char *fmt, ...) {
    if (tracing()) {
        char msg[500];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        char line[640];
        snprintf(line, sizeof line, "%s -> %s", msg, pgas_errname(err));
        emit("!! ", line);
    }
    return set_error(err);
}

extern "C" int pgas_last_error(void) { return last_error; }

extern "C" const char *pgas_errname(int err) {
    switch (err) {
    case PGAS_OK:                   return "PGAS_OK";
    case PGAS_ERR_CONFIG:           return "PGAS_ERR_CONFIG";
    case PGAS_ERR_INIT:             return "PGAS_ERR_INIT";
    case PGAS_ERR_DUP_RANK:         return "PGAS_ERR_DUP_RANK";
    case PGAS_ERR_NOT_INIT:         return "PGAS_ERR_NOT_INIT";
    case PGAS_ERR_PE:               return "PGAS_ERR_PE";
    case PGAS_ERR_NOT_SYMMETRIC:    return "PGAS_ERR_NOT_SYMMETRIC";
    case PGAS_ERR_OUT_OF_BOUNDS:    return "PGAS_ERR_OUT_OF_BOUNDS";
    case PGAS_ERR_MISALIGNED:       return "PGAS_ERR_MISALIGNED";
    case PGAS_ERR_ARG:              return "PGAS_ERR_ARG";
    case PGAS_ERR_TIMEOUT:          return "PGAS_ERR_TIMEOUT";
    case PGAS_ERR_PEER_DOWN:        return "PGAS_ERR_PEER_DOWN";
    case PGAS_ERR_HEAP_FULL:        return "PGAS_ERR_HEAP_FULL";
    case PGAS_ERR_HEAP_MISMATCH:    return "PGAS_ERR_HEAP_MISMATCH";
    case PGAS_ERR_NO_QUORUM:        return "PGAS_ERR_NO_QUORUM";
    case PGAS_ERR_STALE_EPOCH:      return "PGAS_ERR_STALE_EPOCH";
    case PGAS_ERR_VIEW_CHANGED:     return "PGAS_ERR_VIEW_CHANGED";
    case PGAS_ERR_REPLICA_MISMATCH: return "PGAS_ERR_REPLICA_MISMATCH";
    case PGAS_ERR_NOT_OWNER:        return "PGAS_ERR_NOT_OWNER";
    }
    return "PGAS_ERR_UNKNOWN";
}

extern "C" const char *pgas_errmsg(int err) {
    switch (err) {
    case PGAS_OK:                   return "ok";
    case PGAS_ERR_CONFIG:           return "the config file is missing or has a bad line";
    case PGAS_ERR_INIT:             return "startup failed: a peer did not answer in time, or our port is busy";
    case PGAS_ERR_DUP_RANK:         return "another process is already running as this PE number";
    case PGAS_ERR_NOT_INIT:         return "call pgas_init first (or the library was already finalized)";
    case PGAS_ERR_PE:               return "that PE number does not exist in the config";
    case PGAS_ERR_NOT_SYMMETRIC:    return "the pointer is not in the symmetric heap; allocate it with pgas_malloc";
    case PGAS_ERR_OUT_OF_BOUNDS:    return "offset + length runs past the end of the symmetric heap";
    case PGAS_ERR_MISALIGNED:       return "atomics and locks need an 8-byte aligned address";
    case PGAS_ERR_ARG:              return "bad argument";
    case PGAS_ERR_TIMEOUT:          return "no answer within op_timeout_ms";
    case PGAS_ERR_PEER_DOWN:        return "the PE that held this memory is gone and there is no replica";
    case PGAS_ERR_HEAP_FULL:        return "the symmetric heap is full; raise heap_size";
    case PGAS_ERR_HEAP_MISMATCH:    return "PEs called pgas_malloc/pgas_free differently";
    case PGAS_ERR_NO_QUORUM:        return "we can't reach a majority of PEs, so we stop to avoid split brain";
    case PGAS_ERR_STALE_EPOCH:      return "the other PEs removed us from the group while we were unreachable (zombie)";
    case PGAS_ERR_VIEW_CHANGED:     return "a PE was removed during this collective; call it again";
    case PGAS_ERR_REPLICA_MISMATCH: return "a primary and its backup hold different data";
    case PGAS_ERR_NOT_OWNER:        return "this PE does not hold that lock";
    }
    return "unknown error";
}

// 8 bytes are shown as a number, otherwise the first readable text, otherwise hex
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
        while (end < len && p[end] >= 32 && p[end] < 127 && end - start < 40) end++;
        bool more = end < len && p[end] >= 32 && p[end] < 127;
        snprintf(buf, sizeof buf, "\"%.*s%s\"", (int)(end - start), (const char *)p + start, more ? "..." : "");
        return buf;
    }
    int k = snprintf(buf, sizeof buf, "bytes");
    for (size_t i = 0; i < len && i < 6; i++) k += snprintf(buf + k, sizeof buf - k, " %02x", p[i]);
    if (len > 6) snprintf(buf + k, sizeof buf - k, " ...");
    return buf;
}

std::string atomic_name(int kind, int64_t a, int64_t b) {
    char buf[80];
    switch (kind) {
    case A_FETCH:   return "atomic_fetch";
    case A_SWAP:    snprintf(buf, sizeof buf, "swap(%lld)", (long long)a); break;
    case A_ADD:     snprintf(buf, sizeof buf, "fetch_add(%+lld)", (long long)a); break;
    case A_CSWAP:   snprintf(buf, sizeof buf, "compare_swap(if %lld then %lld)", (long long)b, (long long)a); break;
    case A_TICKET:  return "lock: take a ticket";
    case A_TRYLOCK: return "lock: try";
    case A_UNLOCK:  return "lock: release";
    default:        return "atomic";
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
