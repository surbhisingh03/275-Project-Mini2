#include "internal.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// never deleted, so it's still there if the program exits without finalize
State &g = *new State;

static double env_num(const char *name, double def) {
    const char *s = getenv(name);
    if (!s) return def;
    double v = atof(s);
    return v > 0 ? v : def;
}

static size_t heap_size_from_env() {
    const char *s = getenv("PGAS_HEAP_SIZE");
    if (!s) return 64 << 20;
    char *end;
    size_t v = strtoull(s, &end, 10);
    if (*end == 'K' || *end == 'k') v <<= 10;
    if (*end == 'M' || *end == 'm') v <<= 20;
    if (*end == 'G' || *end == 'g') v <<= 30;
    return v;
}

// one host:port per line, # starts a comment
static bool read_hostfile(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        // "host:port", "1.2.3.4:port" or "[ipv6]:port". The port is after
        // the last colon, so a bare IPv6 address without brackets also works.
        char word[300];
        if (sscanf(line, " %299s", word) != 1) continue;     // blank line
        std::string s = word, host;
        size_t colon = s.rfind(':');
        int port = 0;
        if (colon != std::string::npos) {
            host = s.substr(0, colon);
            port = atoi(s.c_str() + colon + 1);
        }
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        if (host.empty() || port <= 1024 || port > 65535) {
            fprintf(stderr, "pgas: bad hostfile line: %s\n", line);
            fclose(f);
            return false;
        }
        g.host.push_back(host);
        g.port.push_back(port);
    }
    fclose(f);
    return !g.host.empty();
}

static int init_error(const char *msg) {
    fprintf(stderr, "pgas_init: %s\n", msg);
    return set_error(PGAS_ERR_INIT);
}

extern "C" int pgas_init(void) {
    if (g.me != -1) return set_error(PGAS_ERR_STATE);   // can only init once

    int one = 1;
    if (*(char *)&one != 1) return init_error("only little endian machines are supported");

    g.t0 = pgas_wtime();
    const char *hostfile = getenv("PGAS_HOSTFILE");
    const char *pe = getenv("PGAS_PE");
    if (!hostfile || !pe) return init_error("set PGAS_HOSTFILE and PGAS_PE, or use scripts/pgasrun");
    if (!read_hostfile(hostfile)) return init_error("can't read the hostfile");

    g.n = g.host.size();
    if (g.n > MAX_PES) return init_error("too many PEs, max is 64");
    char *end;
    long id = strtol(pe, &end, 10);
    if (end == pe || *end || id < 0 || id >= g.n) return init_error("PGAS_PE is not in the hostfile");
    g.me = id;

    g.debug = getenv("PGAS_DEBUG") && atoi(getenv("PGAS_DEBUG"));
    g.trace = getenv("PGAS_TRACE") ? atoi(getenv("PGAS_TRACE")) : 0;
    g.start_timeout = env_num("PGAS_STARTUP_TIMEOUT", 15);
    g.timeout = env_num("PGAS_COLL_TIMEOUT", 15);
    g.hb_ms = env_num("PGAS_HB_MS", 200);
    g.hb_miss = env_num("PGAS_HB_MISS", 4);
    if (g.hb_ms < 1) g.hb_ms = 1;
    if (g.hb_miss < 1) g.hb_miss = 1;

    // key so a process left over from another run can't connect to us
    const char *key = getenv("PGAS_KEY");
    for (const char *c = key ? key : ""; *c; c++) g.key = g.key * 31 + *c;

    for (int i = 0; i < MAX_PES; i++) {
        g.last_seen[i] = 0;
        g.last_sent[i] = 0;
    }

    g.heap_size = heap_size_from_env();
    if (g.heap_size < 4096) return init_error("PGAS_HEAP_SIZE is too small");
    void *p = mmap(NULL, g.heap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return init_error("mmap failed");
    g.heap = (char *)p;

    // buddy replication, features 15 and 16 (replica.cpp)
    const char *rep = getenv("PGAS_REPLICATE");
    std::string r = rep ? rep : "";
    if (r == "" || r == "0" || r == "off") g.rep_mode = REP_OFF;
    else if (r == "async") g.rep_mode = REP_ASYNC;
    else if (r == "sync" || r == "1") g.rep_mode = REP_SYNC;
    else return init_error("PGAS_REPLICATE must be off, async or sync");
    if (!replica_init()) return init_error("mmap failed for the buddy backup");

    signal(SIGPIPE, SIG_IGN);
    if (tracing())
        trace("starting: I am PE %d of %d at %s:%d, heap %zu MB. Connecting to every other PE, no server", g.me, g.n,
              g.host[g.me].c_str(), g.port[g.me], g.heap_size >> 20);
    if (!transport_start()) return init_error("could not connect to all PEs");
    if (tracing()) {
        const char *mode[] = {"off", "async", "sync"};
        trace("connected to all %d other PE(s), one connection each. Replication: %s", g.n - 1, mode[g.rep_mode]);
    }
    start_heartbeat();
    g.ready = true;
    return set_error(pgas_barrier_all());
}

extern "C" int pgas_finalize(void) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);

    if (tracing()) trace("finalize: last barrier, then say BYE and close");
    // if somebody died, the first barrier just tells us so. try again
    int err = pgas_barrier_all();
    for (int i = 0; i < g.n && err == PGAS_ERR_PEER_DEAD; i++) err = pgas_barrier_all();

    // Say goodbye and wait for the others to say it too, otherwise closing
    // the socket early looks like a crash to them.
    stop_heartbeat();
    if (err == PGAS_OK) {
        for (int pe = 0; pe < g.n; pe++)
            if (pe != g.me) send_msg(pe, new_msg(OP_BYE));
        std::unique_lock<std::mutex> lk(g.mu);
        uint64_t everyone = g.n == 64 ? ~0ull : bit(g.n) - 1;
        wait_for(lk, [&] { return (g.dead | g.left | bit(g.me)) == everyone; });
    }
    g.ready = false;
    g.stopping = true;
    transport_stop();
    replica_stop();
    munmap(g.heap, g.heap_size);
    g.heap = nullptr;
    return set_error(err);
}

extern "C" int pgas_my_pe(void) { return g.ready ? g.me : -1; }
extern "C" int pgas_n_pes(void) { return g.ready ? g.n : -1; }
extern "C" const char *pgas_version(void) { return "pgas 0.2"; }

extern "C" double pgas_wtime(void) {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static thread_local int last_error = PGAS_OK;

int set_error(int err) {
    last_error = err;
    return err;
}

extern "C" int pgas_last_error(void) { return last_error; }

extern "C" const char *pgas_errmsg(int err) {
    switch (err) {
    case PGAS_OK:            return "ok";
    case PGAS_ERR_INIT:      return "init failed";
    case PGAS_ERR_STATE:     return "library is not initialized (or already was)";
    case PGAS_ERR_PE:        return "PE number out of range";
    case PGAS_ERR_RANGE:     return "address is not inside the symmetric heap";
    case PGAS_ERR_ALIGN:     return "atomics need an 8 byte aligned address";
    case PGAS_ERR_ARG:       return "bad argument";
    case PGAS_ERR_TIMEOUT:   return "timed out waiting for another PE";
    case PGAS_ERR_PEER_DEAD: return "a PE has died";
    case PGAS_ERR_NOMEM:     return "symmetric heap is full, raise PGAS_HEAP_SIZE";
    case PGAS_ERR_MISMATCH:  return "PEs made different collective calls";
    case PGAS_ERR_ISOLATED:  return "lost contact with most of the PEs";
    }
    return "unknown error";
}

extern "C" void pgas_get_stats(pgas_stats_t *s) {
    if (!s) return;
    s->puts = g.puts;
    s->gets = g.gets;
    s->atomics = g.atomics;
    s->barriers = g.barriers;
    s->put_bytes = g.put_bytes;
    s->get_bytes = g.get_bytes;
}
