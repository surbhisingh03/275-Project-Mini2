/*
 * pgas — peer partitioned global address space.
 *
 * Each PE listens on the address in the hostfile and keeps one TCP
 * connection to every other PE. The lower PE id dials; the higher one
 * accepts. That gives a single socket per pair without a rendezvous
 * server in the steady state.
 *
 * Application threads never block inside read(). A progress thread polls
 * every socket, writes incoming puts straight into the symmetric heap,
 * and answers gets and atomics. That is the one-sided part: the target
 * program has no receive call.
 *
 * Lock order, when more than one is held:
 *   collective_mu -> heap_mu -> out_mu
 *   conns_mu -> out_mu
 * Progress never takes collective_mu, and never waits on the application.
 */

#include "pgas.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

namespace {

constexpr uint16_t kWireVersion = 1;
constexpr size_t kHeaderSize = 56;
constexpr size_t kAlign = 64;
constexpr uint64_t kDefaultHeap = 64ull << 20;

enum Op : uint16_t {
    OP_HELLO = 1,
    OP_HELLO_ACK = 2,
    OP_PUT = 3,
    OP_PUT_ACK = 4,
    OP_GET = 5,
    OP_GET_RESP = 6,
    OP_ATOMIC = 7,
    OP_ATOMIC_RESP = 8,
    OP_BARRIER = 9,
    OP_BCAST = 10,
    OP_REDUCE = 11,
};

enum AtomicOp : uint16_t {
    ATOM_FETCH = 1,
    ATOM_SET = 2,
    ATOM_FETCH_ADD = 3,
    ATOM_CSWAP = 4,
};

enum ReduceOp : uint16_t {
    RED_SUM_I64 = 1,
    RED_MIN_I64 = 2,
    RED_MAX_I64 = 3,
    RED_SUM_F64 = 4,
};

struct Header {
    uint16_t op = 0;
    uint32_t flags = 0;
    uint32_t src = 0;
    uint64_t req = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    int64_t arg0 = 0;
    int64_t arg1 = 0;
};

struct Pending {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    uint32_t flags = 0;
    int64_t value = 0;
    std::vector<uint8_t> data;
};

struct CollMsg {
    int from = 0;
    uint64_t epoch = 0;
    uint64_t step = 0;
    uint32_t flags = 0;
    std::vector<uint8_t> bytes;
};

struct Range {
    uint64_t off = 0;
    uint64_t len = 0;
    uint8_t *ptr = nullptr;
};

struct Conn {
    int fd = -1;
    int pe = -1;
    bool outbound = false;
    bool ready = false;
    std::mutex out_mu;
    std::condition_variable drain_cv;
    std::deque<uint8_t> outq;
    uint64_t queued_seq = 0;
    uint64_t written_seq = 0;
    std::vector<uint8_t> inbuf;
    size_t in_off = 0;
};

struct Runtime {
    int me = -1;
    int np = 0;
    bool debug = false;
    bool inited = false;
    std::atomic<bool> stop{false};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> io_error{false};
    int coll_timeout_s = 15;
    int startup_timeout_s = 20;

    uint8_t *heap = nullptr;
    size_t heap_size = 0;
    uint64_t heap_used = 0;
    std::vector<Range> ranges;
    std::mutex heap_mu;

    std::vector<std::string> host;
    std::vector<int> port;

    int listen_fd = -1;
    int wake_r = -1;
    int wake_w = -1;
    std::thread progress;

    std::mutex conns_mu;
    std::vector<std::unique_ptr<Conn>> conns;
    std::vector<Conn *> by_pe;

    std::mutex ready_mu;
    std::condition_variable ready_cv;
    int n_ready = 0;

    std::mutex quiet_mu;
    std::condition_variable quiet_cv;
    uint64_t outstanding = 0;
    uint32_t put_failures = 0;

    std::mutex pend_mu;
    std::map<uint64_t, Pending *> pending;
    std::atomic<uint64_t> next_req{1};

    std::mutex collective_mu;
    std::mutex bar_mu;
    std::condition_variable bar_cv;
    std::vector<CollMsg> bar_inbox;
    uint64_t barrier_epoch = 0;

    std::mutex bcast_mu;
    std::condition_variable bcast_cv;
    std::vector<CollMsg> bcast_inbox;
    uint64_t bcast_epoch = 0;

    std::mutex red_mu;
    std::condition_variable red_cv;
    std::vector<CollMsg> red_inbox;
    uint64_t reduce_epoch = 0;

    std::mutex err_mu;
    std::string err_msg;

    std::atomic<uint64_t> puts{0};
    std::atomic<uint64_t> gets{0};
    std::atomic<uint64_t> put_bytes{0};
    std::atomic<uint64_t> get_bytes{0};
    std::atomic<uint64_t> atomics{0};
    std::atomic<uint64_t> barriers{0};
    std::atomic<uint64_t> broadcasts{0};
    std::atomic<uint64_t> reductions{0};
    std::atomic<uint64_t> bytes_sent{0};
    std::atomic<uint64_t> bytes_recv{0};
};

Runtime *rt = nullptr;

[[noreturn]] void die(const std::string &msg) {
    int me = rt ? rt->me : -1;
    std::fprintf(stderr, "pgas PE %d: %s\n", me, msg.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}

std::string error_text() {
    std::lock_guard<std::mutex> lk(rt->err_mu);
    if (rt->err_msg.empty()) return "I/O error";
    return rt->err_msg;
}

void dbg(const char *fmt, ...) {
    if (!rt || !rt->debug) return;
    std::fprintf(stderr, "[pe %d] ", rt->me);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

void put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
}

void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
}

uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

uint32_t get_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}

uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

void encode_header(uint8_t *p, const Header &h) {
    p[0] = 'P';
    p[1] = 'G';
    p[2] = 'A';
    p[3] = 'S';
    put_u16(p + 4, kWireVersion);
    put_u16(p + 6, h.op);
    put_u32(p + 8, h.flags);
    put_u32(p + 12, h.src);
    put_u64(p + 16, h.req);
    put_u64(p + 24, h.offset);
    put_u64(p + 32, h.length);
    put_u64(p + 40, (uint64_t)h.arg0);
    put_u64(p + 48, (uint64_t)h.arg1);
}

bool decode_header(const uint8_t *p, Header &h) {
    if (p[0] != 'P' || p[1] != 'G' || p[2] != 'A' || p[3] != 'S') return false;
    if (get_u16(p + 4) != kWireVersion) return false;
    h.op = get_u16(p + 6);
    h.flags = get_u32(p + 8);
    h.src = get_u32(p + 12);
    h.req = get_u64(p + 16);
    h.offset = get_u64(p + 24);
    h.length = get_u64(p + 32);
    h.arg0 = (int64_t)get_u64(p + 40);
    h.arg1 = (int64_t)get_u64(p + 48);
    return true;
}

void wake_progress() {
    if (!rt || rt->wake_w < 0) return;
    char b = 1;
    ssize_t n = ::write(rt->wake_w, &b, 1);
    (void)n;
}

void signal_failure(const std::string &msg);

void destroy_runtime() {
    if (!rt) return;
    rt->stop.store(true);
    wake_progress();
    if (rt->progress.joinable()) rt->progress.join();
    for (auto &c : rt->conns) {
        if (c && c->fd >= 0) {
            /* Block until sent bytes are acknowledged, and do not abort the
             * connection. shutdown(SHUT_RDWR) with unread data can RST and
             * drop a barrier token the peer has not read yet. */
            struct linger lin;
            lin.l_onoff = 1;
            lin.l_linger = 2;
            ::setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &lin, sizeof lin);
            ::close(c->fd);
            c->fd = -1;
        }
    }
    if (rt->listen_fd >= 0) {
        ::close(rt->listen_fd);
        rt->listen_fd = -1;
    }
    if (rt->wake_r >= 0) {
        ::close(rt->wake_r);
        rt->wake_r = -1;
    }
    if (rt->wake_w >= 0) {
        ::close(rt->wake_w);
        rt->wake_w = -1;
    }
    if (rt->heap) {
        ::munmap(rt->heap, rt->heap_size);
        rt->heap = nullptr;
    }
    delete rt;
    rt = nullptr;
}

int fail_init(const std::string &msg) {
    std::fprintf(stderr, "pgas_init: %s\n", msg.c_str());
    destroy_runtime();
    return PGAS_ERR_INIT;
}

void signal_failure(const std::string &msg) {
    {
        std::lock_guard<std::mutex> lk(rt->err_mu);
        if (rt->err_msg.empty()) rt->err_msg = msg;
    }
    rt->io_error.store(true);
    dbg("io error: %s", msg.c_str());
    {
        std::lock_guard<std::mutex> lk(rt->quiet_mu);
        rt->quiet_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(rt->bar_mu);
        rt->bar_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(rt->bcast_mu);
        rt->bcast_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(rt->red_mu);
        rt->red_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(rt->ready_mu);
        rt->ready_cv.notify_all();
    }
    std::vector<Conn *> cs;
    {
        std::lock_guard<std::mutex> lk(rt->conns_mu);
        for (auto &c : rt->conns) cs.push_back(c.get());
    }
    for (Conn *c : cs) {
        std::lock_guard<std::mutex> lk(c->out_mu);
        c->drain_cv.notify_all();
    }
    std::vector<Pending *> ps;
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        for (auto &kv : rt->pending) ps.push_back(kv.second);
    }
    for (Pending *p : ps) {
        std::lock_guard<std::mutex> lk(p->mu);
        p->cv.notify_all();
    }
}

void note_io_or_continue() {
    if (rt->io_error.load()) die(error_text());
}

bool enqueue_conn(Conn *c, Header h, const void *payload, size_t len) {
    if (!c || c->fd < 0) return false;
    h.src = (uint32_t)rt->me;
    if (h.length != len) return false;
    std::vector<uint8_t> frame(kHeaderSize + len);
    encode_header(frame.data(), h);
    if (len) std::memcpy(frame.data() + kHeaderSize, payload, len);
    {
        std::lock_guard<std::mutex> lk(c->out_mu);
        c->outq.insert(c->outq.end(), frame.begin(), frame.end());
        c->queued_seq++;
    }
    wake_progress();
    return true;
}

bool send_to(int pe, Header h, const void *payload, size_t len) {
    if (pe < 0 || pe >= rt->np || pe == rt->me) return false;
    Conn *c = nullptr;
    {
        std::lock_guard<std::mutex> lk(rt->ready_mu);
        if ((size_t)pe < rt->by_pe.size()) c = rt->by_pe[pe];
    }
    if (!c) return false;
    return enqueue_conn(c, h, payload, len);
}

void mark_ready(Conn *c) {
    std::lock_guard<std::mutex> lk(rt->ready_mu);
    if (c->ready) return;
    if (c->pe < 0 || c->pe >= rt->np) return;
    c->ready = true;
    rt->by_pe[c->pe] = c;
    rt->n_ready++;
    rt->ready_cv.notify_all();
    dbg("peer %d ready (%d/%d)", c->pe, rt->n_ready, rt->np - 1);
}

bool range_contains(uint64_t off, uint64_t len) {
    if (len == 0) return true;
    for (const Range &r : rt->ranges) {
        if (off >= r.off && off - r.off <= r.len - len && len <= r.len) return true;
    }
    return false;
}

bool ptr_to_offset(const void *p, size_t n, uint64_t *off) {
    if (n == 0) {
        *off = 0;
        return true;
    }
    if (!p || !rt->heap) return false;
    auto addr = (uintptr_t)p;
    auto base = (uintptr_t)rt->heap;
    if (addr < base) return false;
    uint64_t delta = (uint64_t)(addr - base);
    if (delta > rt->heap_size || n > rt->heap_size - delta) return false;
    std::lock_guard<std::mutex> lk(rt->heap_mu);
    if (!range_contains(delta, n)) return false;
    *off = delta;
    return true;
}

int64_t apply_atomic(int64_t *cell, uint16_t op, int64_t value, int64_t comparand) {
    int64_t old = *cell;
    switch (op) {
    case ATOM_FETCH:
        break;
    case ATOM_SET:
        *cell = value;
        break;
    case ATOM_FETCH_ADD:
        *cell = old + value;
        break;
    case ATOM_CSWAP:
        if (old == comparand) *cell = value;
        break;
    default:
        break;
    }
    return old;
}

void complete_put_ack(uint32_t flags) {
    std::lock_guard<std::mutex> lk(rt->quiet_mu);
    if (rt->outstanding > 0) rt->outstanding--;
    if (flags != 0) rt->put_failures++;
    rt->quiet_cv.notify_all();
}

void complete_pending_bytes(uint64_t req, uint32_t flags, const uint8_t *payload, size_t len) {
    Pending *p = nullptr;
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        auto it = rt->pending.find(req);
        if (it == rt->pending.end()) return;
        p = it->second;
    }
    std::lock_guard<std::mutex> lk(p->mu);
    p->flags = flags;
    p->data.assign(payload, payload + len);
    p->done = true;
    p->cv.notify_all();
}

void complete_pending_value(uint64_t req, uint32_t flags, int64_t value) {
    Pending *p = nullptr;
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        auto it = rt->pending.find(req);
        if (it == rt->pending.end()) return;
        p = it->second;
    }
    std::lock_guard<std::mutex> lk(p->mu);
    p->flags = flags;
    p->value = value;
    p->done = true;
    p->cv.notify_all();
}

bool dispatch(Conn *c, const Header &h, const uint8_t *payload) {
    switch (h.op) {
    case OP_HELLO: {
        int src = (int)h.src;
        int target = (int)h.arg0;
        if (target != rt->me || src < 0 || src >= rt->np || src == rt->me) {
            signal_failure("HELLO from an unexpected PE (hostfile mismatch?)");
            return false;
        }
        bool dup = false;
        {
            std::lock_guard<std::mutex> lk(rt->ready_mu);
            dup = rt->by_pe[src] != nullptr;
            if (!dup) c->pe = src;
        }
        if (dup) {
            signal_failure("duplicate connection from PE " + std::to_string(src));
            return false;
        }
        Header ack{};
        ack.op = OP_HELLO_ACK;
        ack.arg0 = src;
        ack.length = 0;
        if (!enqueue_conn(c, ack, nullptr, 0)) {
            signal_failure("failed to send HELLO_ACK");
            return false;
        }
        mark_ready(c);
        return true;
    }
    case OP_HELLO_ACK: {
        if (!c->outbound || (int)h.src != c->pe) {
            signal_failure("HELLO_ACK identity mismatch (two PEs may share a port)");
            return false;
        }
        mark_ready(c);
        return true;
    }
    case OP_PUT: {
        uint32_t status = 0;
        {
            std::lock_guard<std::mutex> lk(rt->heap_mu);
            if (!range_contains(h.offset, h.length)) {
                status = PGAS_ERR_RANGE;
            } else if (h.length) {
                std::memcpy(rt->heap + h.offset, payload, (size_t)h.length);
            }
        }
        Header ack{};
        ack.op = OP_PUT_ACK;
        ack.flags = status;
        ack.req = h.req;
        ack.length = 0;
        if (!enqueue_conn(c, ack, nullptr, 0)) {
            signal_failure("failed to ack put");
            return false;
        }
        return true;
    }
    case OP_PUT_ACK:
        complete_put_ack(h.flags);
        return true;
    case OP_GET: {
        /* Request payload is empty. The byte count rides in arg0 so the
         * framed length stays 0 and we do not expect a body. */
        uint64_t nbytes = (uint64_t)h.arg0;
        uint32_t status = 0;
        if (h.length != 0 || nbytes > rt->heap_size) {
            status = PGAS_ERR_RANGE;
            nbytes = 0;
        }
        std::vector<uint8_t> data((size_t)nbytes);
        {
            std::lock_guard<std::mutex> lk(rt->heap_mu);
            if (status == 0 && !range_contains(h.offset, nbytes)) {
                status = PGAS_ERR_RANGE;
            } else if (status == 0 && nbytes) {
                std::memcpy(data.data(), rt->heap + h.offset, (size_t)nbytes);
            }
        }
        if (status != 0) nbytes = 0;
        Header resp{};
        resp.op = OP_GET_RESP;
        resp.flags = status;
        resp.req = h.req;
        resp.length = nbytes;
        const void *body = nbytes ? data.data() : nullptr;
        if (!enqueue_conn(c, resp, body, (size_t)resp.length)) {
            signal_failure("failed to answer get");
            return false;
        }
        return true;
    }
    case OP_GET_RESP:
        complete_pending_bytes(h.req, h.flags, payload, (size_t)h.length);
        return true;
    case OP_ATOMIC: {
        uint32_t status = 0;
        int64_t old = 0;
        {
            std::lock_guard<std::mutex> lk(rt->heap_mu);
            if (h.length != 0 || (h.offset % 8) != 0 || !range_contains(h.offset, 8)) {
                status = PGAS_ERR_RANGE;
            } else {
                auto *cell = (int64_t *)(rt->heap + h.offset);
                old = apply_atomic(cell, (uint16_t)h.flags, h.arg0, h.arg1);
            }
        }
        Header resp{};
        resp.op = OP_ATOMIC_RESP;
        resp.flags = status;
        resp.req = h.req;
        resp.arg0 = old;
        resp.length = 0;
        if (!enqueue_conn(c, resp, nullptr, 0)) {
            signal_failure("failed to answer atomic");
            return false;
        }
        return true;
    }
    case OP_ATOMIC_RESP:
        complete_pending_value(h.req, h.flags, h.arg0);
        return true;
    case OP_BARRIER: {
        CollMsg m;
        m.from = (int)h.src;
        m.epoch = (uint64_t)h.arg0;
        m.step = (uint64_t)h.arg1;
        std::lock_guard<std::mutex> lk(rt->bar_mu);
        rt->bar_inbox.push_back(std::move(m));
        rt->bar_cv.notify_all();
        return true;
    }
    case OP_BCAST: {
        CollMsg m;
        m.from = (int)h.src;
        m.epoch = (uint64_t)h.arg0;
        m.step = (uint64_t)h.arg1;
        m.bytes.assign(payload, payload + h.length);
        std::lock_guard<std::mutex> lk(rt->bcast_mu);
        rt->bcast_inbox.push_back(std::move(m));
        rt->bcast_cv.notify_all();
        return true;
    }
    case OP_REDUCE: {
        CollMsg m;
        m.from = (int)h.src;
        m.epoch = (uint64_t)h.arg0;
        m.step = (uint64_t)h.arg1;
        m.flags = h.flags;
        m.bytes.assign(payload, payload + h.length);
        std::lock_guard<std::mutex> lk(rt->red_mu);
        rt->red_inbox.push_back(std::move(m));
        rt->red_cv.notify_all();
        return true;
    }
    default:
        signal_failure("unknown opcode " + std::to_string(h.op));
        return false;
    }
}

bool parse_frames(Conn *c) {
    while (true) {
        if (c->inbuf.size() < c->in_off + kHeaderSize) break;
        Header h;
        if (!decode_header(c->inbuf.data() + c->in_off, h)) {
            signal_failure("peer sent a header this library does not understand");
            return false;
        }
        if (h.length > rt->heap_size) {
            signal_failure("incoming message is larger than the symmetric heap");
            return false;
        }
        if (c->inbuf.size() < c->in_off + kHeaderSize + (size_t)h.length) break;
        const uint8_t *payload = c->inbuf.data() + c->in_off + kHeaderSize;
        if (!dispatch(c, h, payload)) return false;
        c->in_off += kHeaderSize + (size_t)h.length;
        if (c->in_off > (1u << 20)) {
            c->inbuf.erase(c->inbuf.begin(), c->inbuf.begin() + (std::ptrdiff_t)c->in_off);
            c->in_off = 0;
        }
    }
    return true;
}

void read_conn(Conn *c) {
    uint8_t buf[8192];
    while (!rt->stop.load()) {
        ssize_t n = ::recv(c->fd, buf, sizeof buf, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            signal_failure(std::string("recv: ") + std::strerror(errno));
            rt->stop.store(true);
            return;
        }
        if (n == 0) {
            /* Finalize closes after the last barrier. A FIN then is the
             * peer leaving, not a lost message. Keep polling other sockets. */
            if (rt->shutting_down.load() || rt->stop.load()) return;
            signal_failure("peer closed the connection");
            rt->stop.store(true);
            return;
        }
        c->inbuf.insert(c->inbuf.end(), buf, buf + n);
        rt->bytes_recv.fetch_add((uint64_t)n, std::memory_order_relaxed);
        if (!parse_frames(c)) {
            rt->stop.store(true);
            return;
        }
    }
}

void flush_conn(Conn *c) {
    std::vector<uint8_t> chunk;
    {
        std::lock_guard<std::mutex> lk(c->out_mu);
        if (c->outq.empty()) return;
        size_t n = std::min(c->outq.size(), (size_t)65536);
        chunk.assign(c->outq.begin(), c->outq.begin() + (std::ptrdiff_t)n);
    }
    ssize_t w = ::send(c->fd, chunk.data(), chunk.size(), 0);
    if (w < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        signal_failure(std::string("send: ") + std::strerror(errno));
        rt->stop.store(true);
        return;
    }
    if (w == 0) return;
    std::lock_guard<std::mutex> lk(c->out_mu);
    c->outq.erase(c->outq.begin(), c->outq.begin() + w);
    rt->bytes_sent.fetch_add((uint64_t)w, std::memory_order_relaxed);
    if (c->outq.empty()) {
        c->written_seq = c->queued_seq;
        c->drain_cv.notify_all();
    }
}

void tune_socket(int fd) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int buf = 1 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void accept_all() {
    while (!rt->stop.load()) {
        int fd = ::accept(rt->listen_fd, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            signal_failure(std::string("accept: ") + std::strerror(errno));
            rt->stop.store(true);
            return;
        }
        tune_socket(fd);
        auto conn = std::make_unique<Conn>();
        conn->fd = fd;
        conn->outbound = false;
        std::lock_guard<std::mutex> lk(rt->conns_mu);
        rt->conns.push_back(std::move(conn));
    }
}

void drain_wake() {
    char buf[256];
    while (::read(rt->wake_r, buf, sizeof buf) > 0) {
    }
}

void progress_main() {
    while (!rt->stop.load()) {
        std::vector<pollfd> pfds;
        std::vector<Conn *> map;
        pfds.push_back(pollfd{rt->wake_r, POLLIN, 0});
        map.push_back(nullptr);
        pfds.push_back(pollfd{rt->listen_fd, POLLIN, 0});
        map.push_back(nullptr);
        {
            std::lock_guard<std::mutex> lk(rt->conns_mu);
            for (auto &up : rt->conns) {
                short ev = POLLIN;
                {
                    std::lock_guard<std::mutex> olk(up->out_mu);
                    if (!up->outq.empty()) ev = (short)(ev | POLLOUT);
                }
                pfds.push_back(pollfd{up->fd, ev, 0});
                map.push_back(up.get());
            }
        }
        int rc = ::poll(pfds.data(), (nfds_t)pfds.size(), 100);
        if (rc < 0) {
            if (errno == EINTR) continue;
            signal_failure(std::string("poll: ") + std::strerror(errno));
            break;
        }
        if (rt->stop.load()) break;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) drain_wake();
        if (pfds[1].revents & POLLIN) accept_all();
        if (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            signal_failure("listen socket failed");
            break;
        }
        for (size_t i = 2; i < pfds.size(); i++) {
            if (rt->stop.load()) break;
            short rev = pfds[i].revents;
            if (rev & POLLIN) read_conn(map[i]);
            if (rt->stop.load()) break;
            if (rev & POLLOUT) flush_conn(map[i]);
            if ((rev & (POLLERR | POLLNVAL)) && !(rev & POLLIN)) {
                signal_failure("socket error");
                rt->stop.store(true);
                break;
            }
        }
    }
}

std::string trim(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char)s[b])) b++;
    size_t e = s.size();
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

uint64_t parse_size(const char *s) {
    char *end = nullptr;
    errno = 0;
    unsigned long long v = std::strtoull(s, &end, 10);
    if (end == s) return 0;
    if (end && (*end == 'K' || *end == 'k')) v <<= 10;
    else if (end && (*end == 'M' || *end == 'm')) v <<= 20;
    else if (end && (*end == 'G' || *end == 'g')) v <<= 30;
    return (uint64_t)v;
}

bool load_hostfile(const std::string &path) {
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        std::string s = trim(line);
        auto hash = s.find('#');
        if (hash != std::string::npos) s = trim(s.substr(0, hash));
        if (s.empty()) continue;
        auto colon = s.rfind(':');
        if (colon == std::string::npos || colon == 0) {
            std::fclose(f);
            return false;
        }
        std::string host = s.substr(0, colon);
        int port = std::atoi(s.substr(colon + 1).c_str());
        if (port <= 0 || port > 65535) {
            std::fclose(f);
            return false;
        }
        rt->host.push_back(host);
        rt->port.push_back(port);
    }
    std::fclose(f);
    return !rt->host.empty();
}

bool resolve_and_connect(int pe, int fd) {
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo *res = nullptr;
    std::string port = std::to_string(rt->port[pe]);
    int ga = ::getaddrinfo(rt->host[pe].c_str(), port.c_str(), &hints, &res);
    if (ga != 0 || !res) return false;
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    ::freeaddrinfo(res);
    if (rc == 0) return true;
    if (errno != EINPROGRESS) return false;
    pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    int pr = ::poll(&pfd, 1, 200);
    if (pr <= 0) return false;
    int soerr = 0;
    socklen_t sl = sizeof soerr;
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0) return false;
    return soerr == 0;
}

bool connect_to(int pe) {
    for (int attempt = 0; attempt < 80 && !rt->stop.load(); attempt++) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        if (!resolve_and_connect(pe, fd)) {
            ::close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        tune_socket(fd);
        auto conn = std::make_unique<Conn>();
        conn->fd = fd;
        conn->pe = pe;
        conn->outbound = true;
        Conn *raw = conn.get();
        {
            std::lock_guard<std::mutex> lk(rt->conns_mu);
            rt->conns.push_back(std::move(conn));
        }
        Header hello{};
        hello.op = OP_HELLO;
        hello.arg0 = pe;
        hello.length = 0;
        if (!enqueue_conn(raw, hello, nullptr, 0)) {
            return false;
        }
        dbg("dialed PE %d at %s:%d", pe, rt->host[pe].c_str(), rt->port[pe]);
        return true;
    }
    return false;
}

void require_aligned(const void *addr) {
    if (((uintptr_t)addr & 7u) != 0) {
        die("int64 operation requires an 8-byte-aligned symmetric address");
    }
}

template <class Pred>
void wait_inbox(std::condition_variable &cv, std::unique_lock<std::mutex> &lk, Pred pred,
                const char *what) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(rt->coll_timeout_s);
    while (!pred()) {
        if (cv.wait_until(lk, deadline) == std::cv_status::timeout && !pred()) {
            die(std::string(what) +
                ". A peer crashed, missed the collective, or called a different one.");
        }
    }
    note_io_or_continue();
}

std::vector<uint8_t> take_reduce(int from, uint64_t epoch, uint64_t step, uint32_t flags, size_t nbytes) {
    std::unique_lock<std::mutex> lk(rt->red_mu);
    auto ready = [&]() {
        if (rt->io_error.load()) return true;
        for (const auto &m : rt->red_inbox) {
            if (m.from == from && m.epoch == epoch && m.step == step) return true;
        }
        return false;
    };
    wait_inbox(rt->red_cv, lk, ready, "reduction timed out");
    for (auto it = rt->red_inbox.begin(); it != rt->red_inbox.end(); ++it) {
        if (it->from == from && it->epoch == epoch && it->step == step) {
            if (it->flags != flags) {
                die("reduction mismatch: PEs called different collective operations");
            }
            if (it->bytes.size() != nbytes) die("reduction payload size mismatch");
            std::vector<uint8_t> bytes = std::move(it->bytes);
            rt->red_inbox.erase(it);
            return bytes;
        }
    }
    die("internal: reduction message disappeared");
}

template <class T, class Op>
void ring_reduce(T *dst, const T *src, int nelems, uint32_t opflag, Op op) {
    if (nelems < 0) die("negative reduction length");
    if (nelems == 0) return;
    if (!dst || !src) die("null reduction buffer");
    uint64_t bytes = (uint64_t)nelems * sizeof(T);
    if (bytes > rt->heap_size) die("reduction is larger than PGAS_HEAP_SIZE");
    std::vector<T> acc(src, src + nelems);
    std::vector<T> fwd = acc;
    if (rt->np == 1) {
        std::copy(acc.begin(), acc.end(), dst);
        rt->reductions.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    /* Forward the contribution just received, not the running total.
     * Adding the total back in would count values more than once. */
    uint64_t epoch = rt->reduce_epoch++;
    for (int step = 0; step < rt->np - 1; step++) {
        int to = (rt->me + 1) % rt->np;
        int from = (rt->me - 1 + rt->np) % rt->np;
        Header h{};
        h.op = OP_REDUCE;
        h.flags = opflag;
        h.arg0 = (int64_t)epoch;
        h.arg1 = step;
        h.length = bytes;
        if (!send_to(to, h, fwd.data(), (size_t)bytes)) die("reduction send failed");
        std::vector<uint8_t> raw = take_reduce(from, epoch, (uint64_t)step, opflag, (size_t)bytes);
        std::vector<T> incoming(nelems);
        std::memcpy(incoming.data(), raw.data(), (size_t)bytes);
        for (int i = 0; i < nelems; i++) acc[i] = op(acc[i], incoming[i]);
        fwd.swap(incoming);
    }
    std::copy(acc.begin(), acc.end(), dst);
    rt->reductions.fetch_add(1, std::memory_order_relaxed);
}

void check_symmetric_heap() {
    int64_t mine = (int64_t)rt->heap_used;
    int64_t total = 0;
    ring_reduce<int64_t>(&total, &mine, 1, RED_SUM_I64, [](int64_t a, int64_t b) { return a + b; });
    if (total != mine * (int64_t)rt->np) {
        die("symmetric heap diverged. pgas_malloc/pgas_free must be called "
            "with the same sizes, in the same order, on every PE");
    }
}

size_t align_up(size_t v) {
    return (v + (kAlign - 1)) & ~(kAlign - 1);
}

int ensure_ready() {
    if (!rt || !rt->inited) return PGAS_ERR_STATE;
    if (rt->io_error.load()) return PGAS_ERR_IO;
    return PGAS_OK;
}

int64_t atomic_issue(int64_t *dest, int64_t value, int64_t comparand, int pe, uint16_t op) {
    if (ensure_ready() != PGAS_OK) die("atomic called before pgas_init");
    if (pe < 0 || pe >= rt->np) die("atomic PE rank is out of range");
    require_aligned(dest);
    uint64_t off = 0;
    if (!ptr_to_offset(dest, 8, &off)) die("atomic address is not in the symmetric heap");
    rt->atomics.fetch_add(1, std::memory_order_relaxed);
    if (pe == rt->me) {
        std::lock_guard<std::mutex> lk(rt->heap_mu);
        return apply_atomic((int64_t *)(rt->heap + off), op, value, comparand);
    }
    Pending pend;
    uint64_t id = rt->next_req.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        rt->pending[id] = &pend;
    }
    Header h{};
    h.op = OP_ATOMIC;
    h.flags = op;
    h.req = id;
    h.offset = off;
    h.length = 0;
    h.arg0 = value;
    h.arg1 = comparand;
    if (!send_to(pe, h, nullptr, 0)) die("atomic send failed");
    {
        std::unique_lock<std::mutex> lk(pend.mu);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(rt->coll_timeout_s);
        while (!pend.done && !rt->io_error.load()) {
            if (pend.cv.wait_until(lk, deadline) == std::cv_status::timeout && !pend.done &&
                !rt->io_error.load()) {
                die("atomic timed out");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        rt->pending.erase(id);
    }
    note_io_or_continue();
    if (!pend.done) die(error_text());
    if (pend.flags != 0) die("remote atomic was rejected (address not allocated there)");
    return pend.value;
}

}  // namespace

extern "C" {

const char *pgas_version(void) { return "pgas 0.1"; }

const char *pgas_errmsg(int err) {
    switch (err) {
    case PGAS_OK:
        return "ok";
    case PGAS_ERR_INIT:
        return "initialization failed";
    case PGAS_ERR_STATE:
        return "library is not initialized";
    case PGAS_ERR_PE:
        return "PE rank is out of range";
    case PGAS_ERR_RANGE:
        return "address is outside an allocated symmetric object";
    case PGAS_ERR_ORDER:
        return "pgas_free is LIFO; this pointer is not the latest allocation";
    case PGAS_ERR_ARG:
        return "invalid argument";
    case PGAS_ERR_TIMEOUT:
        return "timed out waiting for peers";
    case PGAS_ERR_IO:
        return "transport error";
    case PGAS_ERR_NOMEM:
        return "symmetric heap is exhausted";
    default:
        return "unknown error";
    }
}

double pgas_wtime(void) {
    using clock = std::chrono::steady_clock;
    static const auto start = clock::now();
    return std::chrono::duration<double>(clock::now() - start).count();
}

int pgas_my_pe(void) { return rt && rt->inited ? rt->me : -1; }

int pgas_n_pes(void) { return rt && rt->inited ? rt->np : -1; }

int pgas_init(void) {
    if (rt) return PGAS_ERR_STATE;
    uint16_t endian = 1;
    if (*(uint8_t *)&endian != 1) {
        std::fprintf(stderr, "pgas_init: little-endian host required\n");
        return PGAS_ERR_INIT;
    }
    ::signal(SIGPIPE, SIG_IGN);

    rt = new Runtime();
    const char *dbg_env = std::getenv("PGAS_DEBUG");
    rt->debug = dbg_env && dbg_env[0] != '\0' && dbg_env[0] != '0';
    if (const char *t = std::getenv("PGAS_COLL_TIMEOUT")) rt->coll_timeout_s = std::atoi(t);
    if (const char *t = std::getenv("PGAS_STARTUP_TIMEOUT")) rt->startup_timeout_s = std::atoi(t);
    if (rt->coll_timeout_s < 1) rt->coll_timeout_s = 15;
    if (rt->startup_timeout_s < 1) rt->startup_timeout_s = 20;

    const char *hf = std::getenv("PGAS_HOSTFILE");
    const char *pe_s = std::getenv("PGAS_PE");
    if (!hf || !pe_s) {
        return fail_init("set PGAS_HOSTFILE and PGAS_PE (or launch with scripts/pgasrun)");
    }
    if (!load_hostfile(hf)) {
        return fail_init(std::string("cannot read hostfile ") + hf +
                         " (want lines of host:port, # comments allowed)");
    }
    rt->np = (int)rt->host.size();
    char *end = nullptr;
    long pe = std::strtol(pe_s, &end, 10);
    if (end == pe_s || pe < 0 || pe >= rt->np) {
        return fail_init("PGAS_PE is missing or outside the hostfile");
    }
    rt->me = (int)pe;
    rt->by_pe.assign((size_t)rt->np, nullptr);

    uint64_t heap = kDefaultHeap;
    if (const char *hs = std::getenv("PGAS_HEAP_SIZE")) {
        heap = parse_size(hs);
        if (heap < 4096) return fail_init("PGAS_HEAP_SIZE is too small");
    }
    rt->heap_size = (size_t)heap;
    void *mem = ::mmap(nullptr, rt->heap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return fail_init("mmap of the symmetric heap failed");
    rt->heap = (uint8_t *)mem;

    int fds[2];
    if (::pipe(fds) != 0) return fail_init("pipe failed");
    rt->wake_r = fds[0];
    rt->wake_w = fds[1];
    for (int fd : fds) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    rt->listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (rt->listen_fd < 0) return fail_init("socket failed");
    int one = 1;
    ::setsockopt(rt->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)rt->port[rt->me]);
    if (::bind(rt->listen_fd, (sockaddr *)&addr, sizeof addr) != 0) {
        return fail_init("bind failed on port " + std::to_string(rt->port[rt->me]) + " (" +
                         std::strerror(errno) + "). Another job may still be using it.");
    }
    if (::listen(rt->listen_fd, 128) != 0) return fail_init("listen failed");
    int flags = ::fcntl(rt->listen_fd, F_GETFL, 0);
    ::fcntl(rt->listen_fd, F_SETFL, flags | O_NONBLOCK);
    dbg("listening on port %d as PE %d/%d", rt->port[rt->me], rt->me, rt->np);

    rt->progress = std::thread(progress_main);

    for (int p = rt->me + 1; p < rt->np; p++) {
        if (!connect_to(p)) {
            return fail_init("could not connect to PE " + std::to_string(p) + " at " + rt->host[p] +
                             ":" + std::to_string(rt->port[p]));
        }
    }

    {
        std::unique_lock<std::mutex> lk(rt->ready_mu);
        bool ok = rt->ready_cv.wait_for(lk, std::chrono::seconds(rt->startup_timeout_s), [&]() {
            return rt->n_ready >= rt->np - 1 || rt->io_error.load();
        });
        if (rt->io_error.load()) return fail_init(error_text());
        if (!ok || rt->n_ready < rt->np - 1) {
            return fail_init("timed out waiting for " + std::to_string(rt->np - 1) +
                             " peers; check the hostfile, ports, and firewall");
        }
    }

    rt->inited = true;
    /* Every PE has a live socket to every other PE before init returns. */
    if (pgas_barrier_all() != PGAS_OK) return fail_init("startup barrier failed");
    dbg("init complete");
    return PGAS_OK;
}

int pgas_finalize(void) {
    if (!rt || !rt->inited) return PGAS_ERR_STATE;
    rt->shutting_down.store(true);
    int q = pgas_quiet();
    int b = pgas_barrier_all();
    int f = pgas_fence();
    rt->inited = false;
    destroy_runtime();
    if (q != PGAS_OK) return q;
    if (b != PGAS_OK) return b;
    if (f != PGAS_OK) return f;
    return PGAS_OK;
}

void *pgas_malloc(size_t size) {
    if (ensure_ready() != PGAS_OK) die("pgas_malloc called before pgas_init");
    std::lock_guard<std::mutex> col(rt->collective_mu);
    size_t nbytes = size == 0 ? 0 : align_up(size);
    uint8_t *ptr = nullptr;
    {
        std::lock_guard<std::mutex> lk(rt->heap_mu);
        if (rt->heap_used + nbytes > rt->heap_size) {
            die("symmetric heap exhausted; raise PGAS_HEAP_SIZE");
        }
        ptr = rt->heap + rt->heap_used;
        if (nbytes) {
            std::memset(ptr, 0, nbytes);
            Range r;
            r.off = rt->heap_used;
            r.len = nbytes;
            r.ptr = ptr;
            rt->ranges.push_back(r);
            rt->heap_used += nbytes;
        }
    }
    check_symmetric_heap();
    dbg("malloc %zu -> offset %llu", size, (unsigned long long)(ptr ? (uint64_t)(ptr - rt->heap) : 0));
    if (nbytes == 0) return nullptr;
    return ptr;
}

int pgas_free(void *ptr) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    if (!ptr) return PGAS_OK;
    /* Remote atomics are synchronous on the caller, but a fast PE can
     * reach free and drop the object before a slow PE issues its last
     * atomic. A barrier first means every PE has finished those calls. */
    if (pgas_quiet() != PGAS_OK) return PGAS_ERR_IO;
    if (pgas_barrier_all() != PGAS_OK) return PGAS_ERR_IO;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    {
        std::lock_guard<std::mutex> lk(rt->heap_mu);
        if (rt->ranges.empty() || rt->ranges.back().ptr != (uint8_t *)ptr) return PGAS_ERR_ORDER;
        rt->heap_used = rt->ranges.back().off;
        rt->ranges.pop_back();
    }
    check_symmetric_heap();
    return PGAS_OK;
}

uint64_t pgas_local_offset(const void *ptr) {
    if (!rt || !rt->inited || !ptr) return (uint64_t)-1;
    auto addr = (uintptr_t)ptr;
    auto base = (uintptr_t)rt->heap;
    if (addr < base || addr >= base + rt->heap_size) return (uint64_t)-1;
    return (uint64_t)(addr - base);
}

int pgas_addr_is_symmetric(const void *addr, size_t nbytes) {
    if (!rt || !rt->inited) return 0;
    uint64_t off = 0;
    return ptr_to_offset(addr, nbytes, &off) ? 1 : 0;
}

int pgas_put(void *dest, const void *source, size_t nbytes, int pe) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    if (pe < 0 || pe >= rt->np) return PGAS_ERR_PE;
    if (nbytes == 0) return PGAS_OK;
    if (!source) return PGAS_ERR_ARG;
    uint64_t off = 0;
    if (!ptr_to_offset(dest, nbytes, &off)) return PGAS_ERR_RANGE;
    if (pe == rt->me) {
        std::memmove(rt->heap + off, source, nbytes);
        rt->puts.fetch_add(1, std::memory_order_relaxed);
        rt->put_bytes.fetch_add(nbytes, std::memory_order_relaxed);
        return PGAS_OK;
    }
    uint64_t id = rt->next_req.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(rt->quiet_mu);
        rt->outstanding++;
    }
    Header h{};
    h.op = OP_PUT;
    h.req = id;
    h.offset = off;
    h.length = nbytes;
    if (!send_to(pe, h, source, nbytes)) {
        complete_put_ack(0);
        return PGAS_ERR_IO;
    }
    rt->puts.fetch_add(1, std::memory_order_relaxed);
    rt->put_bytes.fetch_add(nbytes, std::memory_order_relaxed);
    return PGAS_OK;
}

int pgas_get(void *dest, const void *source, size_t nbytes, int pe) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    if (pe < 0 || pe >= rt->np) return PGAS_ERR_PE;
    if (nbytes == 0) return PGAS_OK;
    if (!dest) return PGAS_ERR_ARG;
    uint64_t off = 0;
    if (!ptr_to_offset(source, nbytes, &off)) return PGAS_ERR_RANGE;
    if (pe == rt->me) {
        std::memmove(dest, rt->heap + off, nbytes);
        rt->gets.fetch_add(1, std::memory_order_relaxed);
        rt->get_bytes.fetch_add(nbytes, std::memory_order_relaxed);
        return PGAS_OK;
    }
    Pending pend;
    uint64_t id = rt->next_req.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        rt->pending[id] = &pend;
    }
    Header h{};
    h.op = OP_GET;
    h.req = id;
    h.offset = off;
    h.arg0 = (int64_t)nbytes;
    h.length = 0;
    if (!send_to(pe, h, nullptr, 0)) {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        rt->pending.erase(id);
        return PGAS_ERR_IO;
    }
    {
        std::unique_lock<std::mutex> lk(pend.mu);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(rt->coll_timeout_s);
        while (!pend.done && !rt->io_error.load()) {
            if (pend.cv.wait_until(lk, deadline) == std::cv_status::timeout && !pend.done &&
                !rt->io_error.load()) {
                die("get timed out");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(rt->pend_mu);
        rt->pending.erase(id);
    }
    note_io_or_continue();
    if (!pend.done) return PGAS_ERR_IO;
    if (pend.flags != 0) return (int)pend.flags;
    if (pend.data.size() != nbytes) return PGAS_ERR_IO;
    std::memcpy(dest, pend.data.data(), nbytes);
    rt->gets.fetch_add(1, std::memory_order_relaxed);
    rt->get_bytes.fetch_add(nbytes, std::memory_order_relaxed);
    return PGAS_OK;
}

int pgas_quiet(void) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::unique_lock<std::mutex> lk(rt->quiet_mu);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(rt->coll_timeout_s);
    while (rt->outstanding != 0 && !rt->io_error.load()) {
        if (rt->quiet_cv.wait_until(lk, deadline) == std::cv_status::timeout && rt->outstanding != 0 &&
            !rt->io_error.load()) {
            die("quiet timed out waiting for put acknowledgements");
        }
    }
    if (rt->io_error.load()) return PGAS_ERR_IO;
    if (rt->put_failures) {
        rt->put_failures = 0;
        return PGAS_ERR_RANGE;
    }
    return PGAS_OK;
}

int pgas_fence(void) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::vector<std::pair<Conn *, uint64_t>> marks;
    for (int pe = 0; pe < rt->np; pe++) {
        if (pe == rt->me) continue;
        Conn *c = nullptr;
        {
            std::lock_guard<std::mutex> lk(rt->ready_mu);
            c = rt->by_pe[pe];
        }
        if (!c) return PGAS_ERR_STATE;
        std::lock_guard<std::mutex> lk(c->out_mu);
        marks.push_back({c, c->queued_seq});
    }
    for (auto &m : marks) {
        std::unique_lock<std::mutex> lk(m.first->out_mu);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(rt->coll_timeout_s);
        while (m.first->written_seq < m.second && !rt->io_error.load()) {
            if (m.first->drain_cv.wait_until(lk, deadline) == std::cv_status::timeout &&
                m.first->written_seq < m.second && !rt->io_error.load()) {
                die("fence timed out flushing the send queue");
            }
        }
        if (rt->io_error.load()) return PGAS_ERR_IO;
    }
    return PGAS_OK;
}

int64_t pgas_int64_fetch(const int64_t *dest, int pe) {
    return atomic_issue(const_cast<int64_t *>(dest), 0, 0, pe, ATOM_FETCH);
}

void pgas_int64_set(int64_t *dest, int64_t value, int pe) {
    (void)atomic_issue(dest, value, 0, pe, ATOM_SET);
}

int64_t pgas_int64_fetch_add(int64_t *dest, int64_t value, int pe) {
    return atomic_issue(dest, value, 0, pe, ATOM_FETCH_ADD);
}

int64_t pgas_int64_cswap(int64_t *dest, int64_t cond, int64_t value, int pe) {
    return atomic_issue(dest, value, cond, pe, ATOM_CSWAP);
}

int64_t pgas_int64_load(const int64_t *addr) {
    if (ensure_ready() != PGAS_OK) die("load called before pgas_init");
    require_aligned(addr);
    uint64_t off = 0;
    if (!ptr_to_offset(addr, 8, &off)) die("load address is not in the symmetric heap");
    std::lock_guard<std::mutex> lk(rt->heap_mu);
    return *(const int64_t *)(rt->heap + off);
}

void pgas_int64_store(int64_t *addr, int64_t value) {
    if (ensure_ready() != PGAS_OK) die("store called before pgas_init");
    require_aligned(addr);
    uint64_t off = 0;
    if (!ptr_to_offset(addr, 8, &off)) die("store address is not in the symmetric heap");
    std::lock_guard<std::mutex> lk(rt->heap_mu);
    *(int64_t *)(rt->heap + off) = value;
}

int pgas_barrier_all(void) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    st = pgas_quiet();
    if (st != PGAS_OK) return st;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    if (rt->np > 1) {
        uint64_t epoch = rt->barrier_epoch++;
        int round = 0;
        for (int d = 1; d < rt->np && d > 0; round++) {
            int to = (rt->me + d) % rt->np;
            int from = (rt->me - d + rt->np) % rt->np;
            Header h{};
            h.op = OP_BARRIER;
            h.arg0 = (int64_t)epoch;
            h.arg1 = round;
            h.length = 0;
            if (!send_to(to, h, nullptr, 0)) die("barrier send failed");
            std::unique_lock<std::mutex> lk(rt->bar_mu);
            auto ready = [&]() {
                if (rt->io_error.load()) return true;
                for (const auto &m : rt->bar_inbox) {
                    if (m.from == from && m.epoch == epoch && m.step == (uint64_t)round) return true;
                }
                return false;
            };
            wait_inbox(rt->bar_cv, lk, ready, "barrier timed out");
            rt->bar_inbox.erase(std::remove_if(rt->bar_inbox.begin(), rt->bar_inbox.end(),
                                               [&](const CollMsg &m) {
                                                   return m.epoch == epoch && m.step == (uint64_t)round &&
                                                          m.from == from;
                                               }),
                                rt->bar_inbox.end());
            if (d > rt->np / 2) break;
            d <<= 1;
        }
    }
    rt->barriers.fetch_add(1, std::memory_order_relaxed);
    return PGAS_OK;
}

int pgas_broadcast(void *dest, const void *src, size_t nbytes, int root) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    if (!dest || (nbytes && !src)) return PGAS_ERR_ARG;
    if (root < 0 || root >= rt->np) return PGAS_ERR_PE;
    if (nbytes > rt->heap_size) return PGAS_ERR_RANGE;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    if (rt->me == root && nbytes && dest != src) std::memmove(dest, src, nbytes);
    if (rt->np == 1) {
        rt->broadcasts.fetch_add(1, std::memory_order_relaxed);
        return PGAS_OK;
    }
    uint64_t epoch = rt->bcast_epoch++;
    int rel = (rt->me - root + rt->np) % rt->np;
    for (int i = 1; i < rt->np && i > 0;) {
        if (rel < i && rel + i < rt->np) {
            int peer = (root + rel + i) % rt->np;
            Header h{};
            h.op = OP_BCAST;
            h.arg0 = (int64_t)epoch;
            h.arg1 = i;
            h.length = nbytes;
            if (!send_to(peer, h, nbytes ? dest : nullptr, nbytes)) die("broadcast send failed");
        } else if (rel >= i && rel < 2 * i) {
            int peer = (root + rel - i) % rt->np;
            std::unique_lock<std::mutex> lk(rt->bcast_mu);
            auto ready = [&]() {
                if (rt->io_error.load()) return true;
                for (const auto &m : rt->bcast_inbox) {
                    if (m.from == peer && m.epoch == epoch && m.step == (uint64_t)i) return true;
                }
                return false;
            };
            wait_inbox(rt->bcast_cv, lk, ready, "broadcast timed out");
            for (auto it = rt->bcast_inbox.begin(); it != rt->bcast_inbox.end(); ++it) {
                if (it->from == peer && it->epoch == epoch && it->step == (uint64_t)i) {
                    if (it->bytes.size() != nbytes) die("broadcast size mismatch");
                    if (nbytes) std::memcpy(dest, it->bytes.data(), nbytes);
                    rt->bcast_inbox.erase(it);
                    break;
                }
            }
        }
        if (i > rt->np / 2) break;
        i <<= 1;
    }
    rt->broadcasts.fetch_add(1, std::memory_order_relaxed);
    return PGAS_OK;
}

int pgas_int64_sum_to_all(int64_t *dest, const int64_t *src, int nelems) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    ring_reduce<int64_t>(dest, src, nelems, RED_SUM_I64, [](int64_t a, int64_t b) { return a + b; });
    return PGAS_OK;
}

int pgas_int64_min_to_all(int64_t *dest, const int64_t *src, int nelems) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    ring_reduce<int64_t>(dest, src, nelems, RED_MIN_I64,
                         [](int64_t a, int64_t b) { return a < b ? a : b; });
    return PGAS_OK;
}

int pgas_int64_max_to_all(int64_t *dest, const int64_t *src, int nelems) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    ring_reduce<int64_t>(dest, src, nelems, RED_MAX_I64,
                         [](int64_t a, int64_t b) { return a > b ? a : b; });
    return PGAS_OK;
}

int pgas_double_sum_to_all(double *dest, const double *src, int nelems) {
    int st = ensure_ready();
    if (st != PGAS_OK) return st;
    std::lock_guard<std::mutex> col(rt->collective_mu);
    ring_reduce<double>(dest, src, nelems, RED_SUM_F64, [](double a, double b) { return a + b; });
    return PGAS_OK;
}

void pgas_get_stats(pgas_stats_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    if (!rt) return;
    out->puts = rt->puts.load(std::memory_order_relaxed);
    out->gets = rt->gets.load(std::memory_order_relaxed);
    out->put_bytes = rt->put_bytes.load(std::memory_order_relaxed);
    out->get_bytes = rt->get_bytes.load(std::memory_order_relaxed);
    out->atomics = rt->atomics.load(std::memory_order_relaxed);
    out->barriers = rt->barriers.load(std::memory_order_relaxed);
    out->broadcasts = rt->broadcasts.load(std::memory_order_relaxed);
    out->reductions = rt->reductions.load(std::memory_order_relaxed);
    out->bytes_sent = rt->bytes_sent.load(std::memory_order_relaxed);
    out->bytes_recv = rt->bytes_recv.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(rt->quiet_mu);
    out->outstanding_puts = rt->outstanding;
}

}  // extern "C"
