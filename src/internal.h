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

const int VERSION = 4;
const int MAX_PES = 64;

enum Op {
    OP_HELLO, OP_HEARTBEAT,
    OP_PUT, OP_PUT_ACK, OP_GET, OP_GET_REPLY, OP_ATOMIC, OP_ATOMIC_REPLY,
    OP_COLL,
    OP_SUSPECT, OP_PROPOSE, OP_PROMISE, OP_COMMIT, OP_STALE,
    OP_REPLICA, OP_REPLICA_ACK,
    OP_BYE,
    OP_COUNT
};

enum AtomicKind { A_FETCH, A_SWAP, A_ADD, A_CSWAP, A_TICKET, A_TRYLOCK, A_UNLOCK };

struct Msg {
    uint32_t op = 0;
    int32_t src = 0;
    uint32_t epoch = 0;
    int32_t lpe = 0;
    int32_t code = 0;
    uint64_t seq = 0;
    uint64_t offset = 0;
    uint64_t len = 0;
    int64_t a = 0, b = 0;
};

struct Config {
    std::vector<std::string> host;
    std::vector<int> port;
    size_t heap_size = 64 << 20;
    bool replication = false;
    bool sync = true;
    int max_inflight = 64;
    int heartbeat_ms = 200;
    int suspect_ms = 1000;
    int rpc_timeout_ms = 500;
    size_t chunk = 1 << 20;
    int startup_ms = 30000;
    int op_timeout_ms = 30000;
    int async_queue = 1024;
    int trace = 0;
};

struct Request {
    int lpe = 0;
    int host = 0;
    Msg msg;
    std::vector<char> data;
    char *dest = nullptr;
    bool nbi = false;
    bool done = false;
    int err = 0;
    int64_t value = 0, value2 = 0;
    int64_t sent_ms = 0;
};

typedef std::tuple<uint32_t, uint64_t, uint64_t, int> CollKey;

struct State {
    Config c;
    int me = -1, n = 0, majority = 1;
    std::atomic<bool> ready{false}, stopping{false};
    double t0 = 0;

    char *heap = nullptr;
    size_t heap_size = 0;
    std::atomic<uint64_t> heap_hw{0};

    std::mutex mu;
    std::condition_variable cv;

    uint64_t next_seq = 1;
    std::map<uint64_t, Request> requests;
    int inflight[MAX_PES] = {0};
    int nbi_error = 0;
    long rep_local = 0;
    uint64_t resends = 0;

    std::map<CollKey, std::vector<char>> inbox;
    uint64_t coll_seq = 0;
    uint32_t coll_epoch = 0;
    uint64_t barriers = 0;
    uint64_t heap_hash = 7;

    uint32_t epoch = 0;
    uint64_t live = 0;
    uint64_t suspected = 0;
    uint64_t my_suspects = 0;
    uint64_t left = 0;
    uint32_t promised = 0;
    bool no_quorum = false;
    bool fenced = false;
    uint64_t routed_live = 0;
    uint32_t routed_epoch = 0;
    bool lease_ever = false;
    int64_t resume_ms = 0;

    std::atomic<int64_t> last_seen[MAX_PES];
    std::atomic<int64_t> echo[MAX_PES];
    std::atomic<int64_t> their_hb[MAX_PES];
    std::atomic<bool> cut{false};

    pgas_failover_t failover{};
    bool have_failover = false;
    int64_t t_suspect = 0, t_last_heard = 0, t_commit = 0;
};

extern State &g;

inline uint64_t bit(int pe) { return 1ull << pe; }
inline int count_bits(uint64_t x) { return __builtin_popcountll(x); }
inline int lowest(uint64_t mask) { return mask ? __builtin_ctzll(mask) : -1; }

inline int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

template <class F>
bool wait_ms(std::unique_lock<std::mutex> &lk, int ms, F cond) {
    return g.cv.wait_for(lk, std::chrono::milliseconds(ms), cond);
}

extern thread_local const char *trace_who;
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int fail(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int set_error(int err);
std::string preview(const void *data, size_t len);
std::string atomic_name(int kind, int64_t a, int64_t b);
std::string pe_set(uint64_t mask);
inline bool tracing(int level = 1) { return g.c.trace >= level; }

int load_config(const char *path, Config &c);
int pick_rank(const Config &c, int *me);

Msg new_msg(int op);
void send_msg(int pe, Msg m, const void *data = nullptr, size_t len = 0);
void handle_msg(int src, const Msg &m, const char *data);
int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b);

void finish_request(int src, const Msg &m, const char *data);
void after_view_requests(uint64_t removed, uint64_t live, uint32_t epoch);
void resend_slow_requests(int64_t now);
int wait_quiet();
int64_t atomic_op(const void *dest, int kind, int64_t a, int64_t b, int pe, int64_t *value2);

int host_of(int lpe, uint64_t live);
bool memory_init();
void memory_stop();
void memory_msg(int src, const Msg &m, const char *data);
int memory_local(int lpe, Msg m, const void *data, int64_t *value, int64_t *value2, void *dest);
void memory_clear(uint64_t offset, size_t len);
void memory_after_view(uint32_t epoch, uint64_t removed, uint64_t live);
void memory_drain();

int exchange(const void *mine, size_t len, std::vector<std::vector<char>> &all);

void member_start();
void member_stop();
void member_msg(int src, const Msg &m);
void peer_gone(int pe);
bool lease_ok();
int wait_lease(std::unique_lock<std::mutex> &lk);
inline void saw_peer(int pe) { g.last_seen[pe] = now_ms(); }

bool transport_start(int *err);
void transport_send(int pe, const Msg &m, const void *data);
size_t transport_backlog(int pe);
void transport_stop();
