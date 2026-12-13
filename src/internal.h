// shared between the library's .cpp files, not for users
#pragma once

#include "pgas.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

const uint32_t MAGIC = 0x53414750;      // "PGAS"
const int VERSION = 3;
const int MAX_PES = 64;                 // dead PEs are kept in a 64 bit mask
const size_t CHUNK = 1 << 20;           // big puts/gets are split into 1 MB
const uint64_t MAX_MSG = 256 << 20;

enum Op {
    OP_HELLO, OP_PUT, OP_ACK, OP_GET, OP_GET_REPLY, OP_ATOMIC, OP_ATOMIC_REPLY,
    OP_COLL, OP_HEARTBEAT, OP_MEMBER, OP_BYE, OP_REPLICA, OP_REPLICA_ACK, OP_COUNT
};

// PGAS_REPLICATE
enum RepMode { REP_OFF, REP_ASYNC, REP_SYNC };

enum AtomicKind { A_FETCH, A_SET, A_ADD, A_CSWAP };

// Wire header, sent as is. 56 bytes with no padding, little endian only.
struct Msg {
    uint32_t magic;
    uint16_t op;
    uint16_t src;
    uint16_t epoch;
    uint16_t target;    // logical PE whose memory a put/get/atomic is for
    int32_t code;       // atomic kind in a request, error code in a reply
    uint64_t seq;       // matches a reply to its request
    uint64_t offset;    // heap offset (round number for collectives)
    uint64_t len;       // payload bytes after the header
    int64_t a, b;       // operands
};
static_assert(sizeof(Msg) == 56, "header must not have padding");

// a get or atomic we sent and are waiting on
struct Request {
    int pe = 0;             // process it was sent to
    int lpe = 0;            // logical PE whose memory it reads
    Msg msg{};              // kept so it can be resent after a failover
    char *dest = nullptr;
    uint64_t len = 0;
    bool nbi = false;
    bool done = false;
    int err = 0;
    int64_t value = 0;
};

// with replication on, a put is kept until it is acknowledged, so it can be
// resent to the new host if the old one dies first
struct PendingPut {
    int pe = 0, lpe = 0;
    uint64_t offset = 0;
    std::vector<char> data;
};

// epoch, collective number, round, sender
typedef std::tuple<uint32_t, uint64_t, uint64_t, int> CollKey;

struct State {
    int me = -1, n = 0;
    std::vector<std::string> host;
    std::vector<int> port;
    uint64_t key = 0;
    std::atomic<bool> ready{false};
    std::atomic<bool> stopping{false};
    bool debug = false;
    int trace = 0;                      // PGAS_TRACE: 1 = explain every step, 2 = also heartbeats
    double t0 = 0;                      // pgas_init time, for trace timestamps
    double start_timeout = 15, timeout = 15;    // seconds
    int hb_ms = 200, hb_miss = 4;

    char *heap = nullptr;
    size_t heap_size = 0;
    std::atomic<uint64_t> heap_hw{0};   // end of the highest block ever allocated
    int rep_mode = REP_OFF;

    // One lock and one condition variable for everything below.
    // Never call send_msg() while holding mu.
    std::mutex mu;
    std::condition_variable cv;

    uint64_t next_seq = 1;
    std::map<uint64_t, Request> requests;
    long inflight[MAX_PES] = {0};       // un-acked puts + nbi gets per target
    int put_error = 0;
    std::map<uint64_t, PendingPut> pending;     // replication only, by seq
    long rep_local = 0;                 // our own writes the buddy hasn't confirmed (sync)

    std::map<CollKey, std::vector<char>> inbox;
    uint64_t coll_seq = 0;

    uint64_t dead = 0;                  // bit i set = PE i is dead
    uint64_t left = 0;                  // PEs that called finalize
    uint64_t reported[MAX_PES] = {0};   // dead mask each PE last told us
    uint32_t epoch = 0;                 // number of deaths all survivors agreed on
    uint32_t coll_epoch = 0;            // epoch our collectives are using
    bool isolated = false;
    uint64_t agreed_dead = 0;           // dead set of the last agreement
    bool agreed_new = false;            // replication hasn't handled it yet
    uint64_t routed_dead = 0;           // dead set our routing and resends are up to date with

    std::atomic<int64_t> last_seen[MAX_PES];
    std::atomic<int64_t> last_sent[MAX_PES];

    std::atomic<uint64_t> puts{0}, gets{0}, atomics{0}, barriers{0};
    std::atomic<uint64_t> put_bytes{0}, get_bytes{0};
};

extern State &g;

inline uint64_t bit(int pe) { return 1ull << pe; }
inline int count_bits(uint64_t x) { return __builtin_popcountll(x); }

inline int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// wait on g.cv, false if it timed out
template <class F>
bool wait_for(std::unique_lock<std::mutex> &lk, F cond) {
    return g.cv.wait_for(lk, std::chrono::duration<double>(g.timeout), cond);
}

inline bool in_heap(uint64_t offset, uint64_t len) {
    return offset <= g.heap_size && len <= g.heap_size - offset;
}

// demo trace (message.cpp). trace_who names the thread: "app" is the user's
// program, "net" the library thread that applies incoming messages, "hb" heartbeats.
extern thread_local const char *trace_who;
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));     // always printed
std::string preview(const void *data, size_t len);      // "value 42" or "\"some text\""
std::string atomic_name(int kind, int64_t a, int64_t b);
std::string pe_set(uint64_t mask);
inline bool tracing(int level = 1) { return g.trace >= level; }

// message.cpp
Msg new_msg(int op);
void send_msg(int pe, Msg m, const void *data = nullptr, size_t len = 0);
void handle_msg(int src, const Msg &m, const char *data);   // called by the transport
void heap_write(uint64_t offset, const void *src, size_t len);
void heap_write_at(char *base, uint64_t offset, const void *src, size_t len);
int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b);
int set_error(int err);

// rma.cpp
int wait_inflight();
void resend_after_failover(uint64_t dead);

// replica.cpp, buddy replication (PGAS_REPLICATE)
int host_of(int lpe, uint64_t dead);    // process serving lpe's memory
bool replica_init();
void replica_stop();
void replica_msg(int src, const Msg &m, const char *data);
int replica_local_write(int lpe, Msg m, const void *data, int64_t *value);
int replica_local_read(int lpe, uint64_t offset, void *dest, size_t len);
void replica_clear(uint64_t offset, size_t len);
void replica_peer_dead(uint64_t fresh);
void replica_after_agreement();

// coll.cpp
int exchange(const void *mine, size_t len, std::vector<std::vector<char>> &all);

// member.cpp
void start_heartbeat();
void stop_heartbeat();
void mark_dead(uint64_t mask);
void member_msg(int src, uint64_t mask);
void check_agreement();                 // call with g.mu held
void peer_gone(int pe);                 // transport lost the connection
inline void saw_peer(int pe) { g.last_seen[pe] = now_ms(); }

// transport_tcp.cpp or transport_grpc.cpp, picked in the Makefile
bool transport_start();
void transport_send(int pe, const Msg &m, const void *data);
void transport_close(int pe);
void transport_stop();
