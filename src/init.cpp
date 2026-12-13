// F1: startup and shutdown
#include "internal.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

// never freed, so it's still valid if the program exits without finalize
State &g = *new State;

// SIGUSR1 simulates pulling this PE's network cable (and plugging it back)
static void on_cut(int) { g.cut = !g.cut; }

extern "C" double pgas_wtime(void) {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

extern "C" int pgas_init(const char *config_path) {
    if (g.me != -1) return fail(PGAS_ERR_INIT, "pgas_init called twice");
    g.t0 = pgas_wtime();
    if (!config_path) config_path = getenv("PGAS_CONFIG");
    if (!config_path) config_path = "pgas.conf";
    int err = load_config(config_path, g.c);
    if (!err) err = pick_rank(g.c, &g.me);
    if (err) {
        g.me = -1;
        return set_error(err);
    }
    // PGAS_TRACE works even if the config doesn't set trace
    g.n = g.c.host.size();
    g.majority = g.n / 2 + 1;
    g.live = g.routed_live = (g.n == 64) ? ~0ull : bit(g.n) - 1;
    for (int i = 0; i < MAX_PES; i++) {
        g.last_seen[i] = 0;
        g.echo[i] = 0;
        g.their_hb[i] = 0;
    }

    g.heap_size = g.c.heap_size;
    void *p = mmap(NULL, g.heap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return fail(PGAS_ERR_INIT, "can't reserve a %zu MB heap", g.heap_size >> 20);
    g.heap = (char *)p;
    if (!memory_init()) return fail(PGAS_ERR_INIT, "can't reserve memory for the backup copy");

    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_cut);
    if (tracing())
        trace("starting: I am PE %d of %d (%s:%d), heap %zu MB, replication %s%s. No central server: we connect to "
              "every other PE",
              g.me, g.n, g.c.host[g.me].c_str(), g.c.port[g.me], g.heap_size >> 20, g.c.replication ? "on" : "off",
              g.c.replication ? (g.c.sync ? " (sync)" : " (async)") : "");
    if (!transport_start(&err)) {
        g.me = -1;
        return set_error(err);
    }
    for (int pe = 0; pe < g.n; pe++) g.last_seen[pe] = now_ms();
    member_start();
    g.ready = true;
    if (tracing()) trace("connected to all %d other PE(s); startup barrier", g.n - 1);

    // startup barrier, then wait until heartbeats confirm we can reach a majority
    err = pgas_barrier_all();
    if (!err) {
        std::unique_lock<std::mutex> lk(g.mu);
        err = wait_lease(lk);
    }
    if (err) return set_error(err);
    if (tracing())
        trace("ready: %d PEs, view %u, coordinator PE %d, majority = %d of %d", g.n, g.epoch, lowest(g.live), g.majority,
              g.n);
    return set_error(PGAS_OK);
}

extern "C" int pgas_finalize(void) {
    if (!g.ready) return set_error(PGAS_ERR_NOT_INIT);
    if (tracing()) trace("finalize: barrier, then say BYE and close");
    int err = pgas_barrier_all();
    for (int i = 0; i < g.n && err == PGAS_ERR_VIEW_CHANGED; i++) err = pgas_barrier_all();
    memory_drain();

    // say goodbye and wait for the others, so closing doesn't look like a crash
    uint64_t live;
    bool ok;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        live = g.live;
        ok = !g.no_quorum && !g.fenced;
    }
    if (ok) {
        for (int pe = 0; pe < g.n; pe++)
            if (pe != g.me && (live & bit(pe))) send_msg(pe, new_msg(OP_BYE));
        std::unique_lock<std::mutex> lk(g.mu);
        wait_ms(lk, g.c.op_timeout_ms, [&] { return ((g.left | bit(g.me)) & g.live) == g.live; });
    }
    g.stopping = true;
    member_stop();
    g.ready = false;
    transport_stop();
    memory_stop();
    munmap(g.heap, g.heap_size);
    g.heap = nullptr;
    return set_error(err);
}

extern "C" int pgas_my_pe(void) { return g.ready ? g.me : -1; }
extern "C" int pgas_n_pes(void) { return g.ready ? g.n : -1; }
