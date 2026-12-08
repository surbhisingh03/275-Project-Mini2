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
const int VERSION = 2;
const int MAX_PES = 64;                 // dead PEs are kept in a 64 bit mask
const size_t CHUNK = 1 << 20;           // big puts/gets are split into 1 MB
const uint64_t MAX_MSG = 256 << 20;

enum Op {
    OP_HELLO, OP_PUT, OP_ACK, OP_GET, OP_GET_REPLY, OP_ATOMIC, OP_ATOMIC_REPLY,
    OP_COLL, OP_HEARTBEAT, OP_MEMBER, OP_BYE
};

enum AtomicKind { A_FETCH, A_SET, A_ADD, A_CSWAP };

// Wire header, sent as is. 56 bytes with no padding, little endian only.
struct Msg {
    uint32_t magic;
    uint16_t op;
    uint16_t src;
    uint32_t epoch;
    int32_t code;       // atomic kind in a request, error code in a reply
    uint64_t seq;       // matches a reply to its request
    uint64_t offset;    // heap offset (round number for collectives)
    uint64_t len;       // payload bytes after the header
    int64_t a, b;       // operands
};
static_assert(sizeof(Msg) == 56, "header must not have padding");

// a get or atomic we sent and are waiting on
struct Request {
    int pe = 0;
    char *dest = nullptr;
    uint64_t len = 0;
    bool nbi = false;
    bool done = false;
    int err = 0;
    int64_t value = 0;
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
    double start_timeout = 15, timeout = 15;    // seconds
    int hb_ms = 200, hb_miss = 4;

    char *heap = nullptr;
    size_t heap_size = 0;

    // One lock and one condition variable for everything below.
    // Never call send_msg() while holding mu.
    std::mutex mu;
    std::condition_variable cv;

    uint64_t next_seq = 1;
    std::map<uint64_t, Request> requests;
    long inflight[MAX_PES] = {0};       // un-acked puts + nbi gets per target
    int put_error = 0;

    std::map<CollKey, std::vector<char>> inbox;
    uint64_t coll_seq = 0;

    uint64_t dead = 0;                  // bit i set = PE i is dead
    uint64_t left = 0;                  // PEs that called finalize
    uint64_t reported[MAX_PES] = {0};   // dead mask each PE last told us
    uint32_t epoch = 0;                 // number of deaths all survivors agreed on
    uint32_t coll_epoch = 0;            // epoch our collectives are using
    bool isolated = false;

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

// message.cpp
Msg new_msg(int op);
void send_msg(int pe, Msg m, const void *data = nullptr, size_t len = 0);
void handle_msg(int src, const Msg &m, const char *data);   // called by the transport
void heap_write(uint64_t offset, const void *src, size_t len);
int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b);
int set_error(int err);

// rma.cpp
int wait_inflight();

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
