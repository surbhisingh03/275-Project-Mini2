// Shared between the library's .cpp files, not for users.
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
const int MAX_PES = 64;     // PE sets are 64-bit masks

enum Op {
    OP_HELLO, OP_HEARTBEAT,
    OP_PUT, OP_PUT_ACK, OP_GET, OP_GET_REPLY, OP_ATOMIC, OP_ATOMIC_REPLY,
    OP_COLL,                                    // barrier / exchange rounds
    OP_SUSPECT, OP_PROPOSE, OP_PROMISE, OP_COMMIT, OP_STALE,   // membership
    OP_REPLICA, OP_REPLICA_ACK,                 // primary -> backup
    OP_BYE,
    OP_COUNT
};

// atomic operations, run by the owner of the memory
enum AtomicKind { A_FETCH, A_SWAP, A_ADD, A_CSWAP, A_TICKET, A_TRYLOCK, A_UNLOCK };

// One message. Turned into a protobuf Packet by the gRPC transport.
struct Msg {
    uint32_t op = 0;
    int32_t src = 0;
    uint32_t epoch = 0;     // sender's view number, for fencing
    int32_t lpe = 0;        // partition (logical PE) a memory op is for
    int32_t code = 0;       // atomic kind in a request, error code in a reply
    uint64_t seq = 0;       // request id: matches replies, drops duplicates
    uint64_t offset = 0;    // heap offset
    uint64_t len = 0;       // payload bytes
    int64_t a = 0, b = 0;   // operands / results
};

// F13 settings, from the config file (or PGAS_<KEY> environment variables)
struct Config {
    std::vector<std::string> host;
    std::vector<int> port;
    size_t heap_size = 64 << 20;
    bool replication = false;
    bool sync = true;               // ack_mode
    int max_inflight = 64;
    int heartbeat_ms = 200;
    int suspect_ms = 1000;          // suspect_timeout_ms
    int rpc_timeout_ms = 500;
    size_t chunk = 1 << 20;         // chunk_size
    int startup_ms = 30000;
    int op_timeout_ms = 30000;
    int async_queue = 1024;
    int trace = 0;
};

// a remote put/get/atomic we sent and haven't had the answer to
struct Request {
    int lpe = 0;                // partition it is for
    int host = 0;               // PE it was sent to
    Msg msg;                    // kept to resend
    std::vector<char> data;     // put payload, kept to resend
    char *dest = nullptr;       // get: where the reply goes
    bool nbi = false;
    bool done = false;
    int err = 0;
    int64_t value = 0, value2 = 0;
    int64_t sent_ms = 0;
};

typedef std::tuple<uint32_t, uint64_t, uint64_t, int> CollKey;     // epoch, seq, round, sender

struct State {
    Config c;
    int me = -1, n = 0, majority = 1;
    std::atomic<bool> ready{false}, stopping{false};
    double t0 = 0;

    char *heap = nullptr;
    size_t heap_size = 0;
    std::atomic<uint64_t> heap_hw{0};       // highest offset ever allocated

    // One lock for everything below. Never call send_msg while holding it.
    std::mutex mu;
    std::condition_variable cv;

    uint64_t next_seq = 1;
    std::map<uint64_t, Request> requests;
    int inflight[MAX_PES] = {0};            // unacknowledged put_nbi per host
    int nbi_error = 0;
    long rep_local = 0;                     // our own writes waiting for the backup (sync)
    uint64_t resends = 0;

    std::map<CollKey, std::vector<char>> inbox;
    uint64_t coll_seq = 0;
    uint32_t coll_epoch = 0;
    uint64_t barriers = 0;
    uint64_t heap_hash = 7;                 // hash of our malloc/free calls

    // membership (member.cpp)
    uint32_t epoch = 0;                     // current view
    uint64_t live = 0;                      // members of the current view
    uint64_t suspected = 0;                 // members we or others suspect
    uint64_t my_suspects = 0;               // members WE can't reach (quorum check)
    uint64_t left = 0;                      // said BYE
    uint32_t promised = 0;                  // highest view we accepted a proposal for
    bool no_quorum = false;
    bool fenced = false;
    uint64_t routed_live = 0;               // view our routing/resends are up to date with
    uint32_t routed_epoch = 0;
    bool lease_ever = false;
    int64_t resume_ms = 0;                  // after a pause (SIGSTOP), lease needs fresh echoes

    std::atomic<int64_t> last_seen[MAX_PES];    // when we last heard from them (our clock)
    std::atomic<int64_t> echo[MAX_PES];         // our heartbeat time they last echoed back
    std::atomic<int64_t> their_hb[MAX_PES];     // their heartbeat time, echoed in ours
    std::atomic<bool> cut{false};               // simulated network cut (SIGUSR1)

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

// wait on g.cv until cond() or ms pass; false on timeout
template <class F>
bool wait_ms(std::unique_lock<std::mutex> &lk, int ms, F cond) {
    return g.cv.wait_for(lk, std::chrono::milliseconds(ms), cond);
}

// trace.cpp. trace_who names the thread: "app" = the user's program,
// "net" = applies incoming messages, "hb" = heartbeats and membership.
extern thread_local const char *trace_who;
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));     // always printed
int fail(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));  // set + explain an error
int set_error(int err);
std::string preview(const void *data, size_t len);
std::string atomic_name(int kind, int64_t a, int64_t b);
std::string pe_set(uint64_t mask);
inline bool tracing(int level = 1) { return g.c.trace >= level; }

// config.cpp
int load_config(const char *path, Config &c);
int pick_rank(const Config &c, int *me);

// message.cpp
Msg new_msg(int op);
void send_msg(int pe, Msg m, const void *data = nullptr, size_t len = 0);
void handle_msg(int src, const Msg &m, const char *data);      // called by the transport
int64_t do_atomic(int64_t *p, int kind, int64_t a, int64_t b);

// rma.cpp
void finish_request(int src, const Msg &m, const char *data);
void after_view_requests(uint64_t removed, uint64_t live, uint32_t epoch);
void resend_slow_requests(int64_t now);
int wait_quiet();
int64_t atomic_op(const void *dest, int kind, int64_t a, int64_t b, int pe, int64_t *value2);

// memory.cpp: serving partitions, replication, promotion
int host_of(int lpe, uint64_t live);
bool memory_init();
void memory_stop();
void memory_msg(int src, const Msg &m, const char *data);
int memory_local(int lpe, Msg m, const void *data, int64_t *value, int64_t *value2, void *dest);
void memory_clear(uint64_t offset, size_t len);
void memory_after_view(uint32_t epoch, uint64_t removed, uint64_t live);
void memory_drain();

// coll.cpp
int exchange(const void *mine, size_t len, std::vector<std::vector<char>> &all);

// member.cpp
void member_start();
void member_stop();
void member_msg(int src, const Msg &m);
void peer_gone(int pe);
bool lease_ok();                // g.mu held
int wait_lease(std::unique_lock<std::mutex> &lk);   // g.mu held
inline void saw_peer(int pe) { g.last_seen[pe] = now_ms(); }

// transport_grpc.cpp
bool transport_start(int *err);
void transport_send(int pe, const Msg &m, const void *data);
size_t transport_backlog(int pe);
void transport_stop();
