// F7 failure detection, F9 coordinator, F10 view change.
//
// F7: every PE sends a heartbeat to every member each heartbeat_ms. A member
//     we haven't heard from for suspect_timeout_ms (any message counts), or
//     whose connection closed, is suspected.
// F9: the coordinator is the lowest live PE that nobody suspects (Bully
//     style). Its only job is to propose view changes. If it is suspected, the
//     next lowest takes over after a random backoff.
// F10: the coordinator proposes view e+1 without the suspected PEs. It commits
//     once a majority of the ORIGINAL N (N/2+1) accepted, and broadcasts it.
//     A PE that can't reach a majority stops (PGAS_ERR_NO_QUORUM). Every
//     message carries the sender's view; messages from a PE removed from the
//     view are refused (PGAS_ERR_STALE_EPOCH, see message.cpp).
//
// Lease: heartbeats echo the send time of the other side's last heartbeat. A
// PE serves and writes only while a majority echoed a heartbeat it sent in the
// last 3/4 suspect timeout, so a cut-off or paused PE stops before the others
// can have replaced it.
#include "internal.h"

#include <random>

static std::thread *thr;
static std::atomic<bool> stop_flag{false};
static std::mt19937 rng;

// view change in progress (g.mu)
static bool proposing = false;
static uint32_t prop_epoch = 0;
static uint64_t prop_live = 0, accepts = 0;
static int64_t prop_deadline = 0, propose_at = 0;
static uint64_t told_mask = 0;
static int told_coord = -1;
static int64_t grace_until = 0;

typedef std::vector<std::pair<int, Msg>> Outbox;

static void flush(Outbox &out) {
    for (auto &o : out) send_msg(o.first, o.second);
    out.clear();
}

static int view_timeout_ms() { return std::max(2 * g.c.rpc_timeout_ms, 4 * g.c.heartbeat_ms); }

bool lease_ok() {
    int64_t since = std::max(now_ms() - (int64_t)g.c.suspect_ms * 3 / 4, g.resume_ms);
    int count = 0;
    for (int pe = 0; pe < g.n; pe++)
        if ((g.live & bit(pe)) && (pe == g.me || g.echo[pe] >= since)) count++;
    bool ok = count >= g.majority;
    if (ok) g.lease_ever = true;
    return ok;
}

// heartbeat echoes don't signal the condition variable, so poll
int wait_lease(std::unique_lock<std::mutex> &lk) {
    int64_t deadline = now_ms() + g.c.startup_ms;
    while (!g.no_quorum && !g.fenced && !lease_ok()) {
        if (now_ms() > deadline) return PGAS_ERR_TIMEOUT;
        g.cv.wait_for(lk, std::chrono::milliseconds(5));
    }
    if (g.fenced) return PGAS_ERR_STALE_EPOCH;
    if (g.no_quorum) return PGAS_ERR_NO_QUORUM;
    return PGAS_OK;
}

static void check_quorum() {     // g.mu held
    int reach = count_bits(g.live & ~g.my_suspects);
    if (reach >= g.majority || g.no_quorum) return;
    g.no_quorum = true;
    proposing = false;
    propose_at = 0;
    note("NO QUORUM: we can reach only %d of the %d PEs %s, and a majority needs %d. We may be the side that got cut "
         "off, so we stop serving and writing -> PGAS_ERR_NO_QUORUM (this is what prevents split brain)",
         reach, g.n, pe_set(g.live & ~g.my_suspects).c_str(), g.majority);
    g.cv.notify_all();
}

static void suspect(int pe, bool direct, const char *why) {     // g.mu held
    if (pe == g.me || !(g.live & bit(pe))) return;
    bool fresh = !(g.suspected & bit(pe));
    bool fresh_direct = direct && !(g.my_suspects & bit(pe));
    if (!fresh && !fresh_direct) return;
    g.suspected |= bit(pe);
    if (direct) g.my_suspects |= bit(pe);
    if (fresh) {
        g.t_suspect = now_ms();
        g.t_last_heard = g.last_seen[pe];
    }
    note("suspect PE %d: %s", pe, why);
    if (direct) check_quorum();
}

static void start_proposal(Outbox &out, bool *commit_now) {    // g.mu held
    uint64_t want = g.live & ~g.suspected;
    if (count_bits(want) < g.majority) return;      // can't commit; check_quorum handles us
    prop_epoch = std::max(g.epoch, g.promised) + 1;
    prop_live = want;
    g.promised = prop_epoch;
    accepts = bit(g.me);
    proposing = true;
    prop_deadline = now_ms() + view_timeout_ms();
    note("coordinator: proposing view %u = %s (removing %s). It commits when %d of the %d PEs accept", prop_epoch,
         pe_set(prop_live).c_str(), pe_set(g.live & ~prop_live).c_str(), g.majority, g.n);
    for (int pe = 0; pe < g.n; pe++) {
        if (pe == g.me || !(prop_live & bit(pe))) continue;
        Msg m = new_msg(OP_PROPOSE);
        m.seq = prop_epoch;
        m.a = prop_live;
        out.push_back({pe, m});
    }
    *commit_now = count_bits(accepts) >= g.majority;
}

static void install_view(uint32_t e, uint64_t newlive);

static void commit(uint32_t e, uint64_t newlive) {
    for (int pe = 0; pe < g.n; pe++) {
        if (pe == g.me || !(newlive & bit(pe))) continue;
        Msg m = new_msg(OP_COMMIT);
        m.seq = e;
        m.a = newlive;
        send_msg(pe, m);
    }
    install_view(e, newlive);
}

// decide what to do about suspected members: tell the coordinator, or be it
static void view_progress() {
    Outbox out;
    bool commit_now = false;
    uint32_t ce = 0;
    uint64_t cl = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.stopping || g.no_quorum || g.fenced) return;
        uint64_t sus = g.suspected & g.live;
        if (!sus) return;
        int coord = lowest(g.live & ~g.suspected);
        if (coord < 0) return;
        if (coord != g.me) {
            if (sus != told_mask || coord != told_coord) {
                told_mask = sus;
                told_coord = coord;
                Msg m = new_msg(OP_SUSPECT);
                m.a = sus;
                out.push_back({coord, m});
                if (tracing()) trace("-> telling the coordinator PE %d that we suspect %s", coord, pe_set(sus).c_str());
            }
        } else if (!proposing && !propose_at) {
            int old = lowest(g.live);
            if (old != g.me && (g.suspected & bit(old))) {
                int delay = 50 + rng() % 150;
                propose_at = now_ms() + delay;
                note("the coordinator PE %d is suspected. We are the lowest PE left, so we take over as coordinator in "
                     "%d ms (random backoff so two candidates don't collide)", old, delay);
            } else {
                start_proposal(out, &commit_now);
                ce = prop_epoch;
                cl = prop_live;
                if (commit_now) proposing = false;
            }
        }
    }
    flush(out);
    if (commit_now) commit(ce, cl);
}

static void install_view(uint32_t e, uint64_t newlive) {
    uint64_t removed;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (e <= g.epoch) return;
        removed = g.live & ~newlive;
        int old_coord = lowest(g.live);
        uint32_t old_epoch = g.epoch;
        __atomic_store_n(&g.epoch, e, __ATOMIC_RELAXED);
        g.live = newlive;
        g.promised = std::max(g.promised, e);
        g.suspected &= newlive;
        g.my_suspects &= newlive;
        proposing = false;
        propose_at = 0;
        told_mask = 0;
        int64_t now = now_ms();
        g.t_commit = now;
        g.failover.epoch = e;
        g.failover.removed = removed;
        g.failover.detect_ms = g.t_suspect ? g.t_suspect - g.t_last_heard : 0;
        g.failover.view_ms = g.t_suspect ? now - g.t_suspect : 0;
        g.t_suspect = 0;
        if (!(newlive & bit(g.me))) {
            g.fenced = true;
            note("view %u does not include us: we were removed -> PGAS_ERR_STALE_EPOCH", e);
            g.cv.notify_all();
            return;
        }
        note("view %u committed (was %u): members %s, removed %s. Coordinator: PE %d%s", e, old_epoch,
             pe_set(newlive).c_str(), pe_set(removed).c_str(), lowest(newlive),
             lowest(newlive) != old_coord ? " (new coordinator)" : "");
        g.cv.notify_all();
    }
    memory_after_view(e, removed, newlive);     // promote backups, re-replicate, resend
    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.failover.promote_ms = now_ms() - g.t_commit;
        g.have_failover = true;
    }
    view_progress();    // anyone else still suspected?
}

void member_msg(int src, const Msg &m) {
    switch (m.op) {
    case OP_SUSPECT: {
        {
            std::lock_guard<std::mutex> lk(g.mu);
            for (int pe = 0; pe < g.n; pe++)
                if ((m.a & bit(pe)) && !(g.suspected & bit(pe))) {
                    char why[80];
                    snprintf(why, sizeof why, "PE %d reports it can't reach it", src);
                    suspect(pe, false, why);
                }
        }
        view_progress();
        break;
    }
    case OP_PROPOSE: {
        Msg r = new_msg(OP_PROMISE);
        r.seq = m.seq;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            bool ok = !g.no_quorum && !g.fenced && m.seq > g.promised && m.seq > g.epoch;
            if (ok) {
                g.promised = m.seq;
                proposing = false;      // a higher proposal wins over ours
            }
            r.code = ok ? 0 : 1;
            r.a = g.promised;
            if (tracing()) {
                if (ok) trace("<- PROPOSE view %llu = %s from coordinator PE %d: accept", (unsigned long long)m.seq,
                              pe_set(m.a).c_str(), src);
                else trace("<- PROPOSE view %llu from PE %d: refuse (we already promised view %u)",
                           (unsigned long long)m.seq, src, g.promised);
            }
        }
        send_msg(src, r);
        break;
    }
    case OP_PROMISE: {
        bool commit_now = false;
        uint32_t ce = 0;
        uint64_t cl = 0;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            if (!proposing || m.seq != prop_epoch) break;
            if (m.code == 0) {
                accepts |= bit(src);
                if (tracing())
                    trace("<- PE %d accepts view %u (%d of %d needed)", src, prop_epoch, count_bits(accepts),
                          g.majority);
                if (count_bits(accepts) >= g.majority) {
                    proposing = false;
                    commit_now = true;
                    ce = prop_epoch;
                    cl = prop_live;
                    note("view %u has a majority (%d of %d): committing", ce, count_bits(accepts), g.n);
                }
            } else {
                proposing = false;
                g.promised = std::max<uint32_t>(g.promised, m.a);
                propose_at = now_ms() + 50 + rng() % 150;
                note("PE %d refused view %u: it already promised view %lld to another coordinator. Retrying with a "
                     "higher number", src, prop_epoch, (long long)m.a);
            }
        }
        if (commit_now) commit(ce, cl);
        break;
    }
    case OP_COMMIT:
        if (tracing()) trace("<- COMMIT view %llu = %s from coordinator PE %d", (unsigned long long)m.seq,
                             pe_set(m.a).c_str(), src);
        install_view(m.seq, m.a);
        break;
    case OP_STALE: {
        std::lock_guard<std::mutex> lk(g.mu);
        if (!g.fenced && m.epoch > g.epoch) {
            g.fenced = true;
            note("PE %d says the group is at view %u and we are not in it: we were removed while unreachable. We are a "
                 "zombie and stop -> PGAS_ERR_STALE_EPOCH", src, m.epoch);
            g.cv.notify_all();
        }
        break;
    }
    }
}

void peer_gone(int pe) {
    if (g.stopping) return;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if ((g.left & bit(pe)) || !(g.live & bit(pe))) return;
        suspect(pe, true, "its connection closed (the process crashed or was killed)");
    }
    view_progress();
}

static void send_heartbeats(int64_t now) {
    uint64_t to;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.fenced) return;
        to = g.live & ~g.left & ~bit(g.me);
    }
    for (int pe = 0; pe < g.n; pe++) {
        if (!(to & bit(pe))) continue;
        Msg m = new_msg(OP_HEARTBEAT);
        m.a = now;                  // they echo it back: proves they heard us after `now`
        m.b = g.their_hb[pe];       // echo theirs
        if (tracing(2)) trace("-> heartbeat to PE %d", pe);
        send_msg(pe, m);
    }
}

static void check_timeouts(int64_t now) {
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.stopping || g.no_quorum || g.fenced || now < grace_until) return;
        for (int pe = 0; pe < g.n; pe++) {
            if (pe == g.me || !(g.live & bit(pe)) || (g.left & bit(pe)) || (g.my_suspects & bit(pe))) continue;
            int64_t silent = now - g.last_seen[pe];
            if (silent <= g.c.suspect_ms) continue;
            char why[120];
            snprintf(why, sizeof why, "no message for %lld ms (suspect_timeout_ms = %d)", (long long)silent,
                     g.c.suspect_ms);
            suspect(pe, true, why);
        }
    }
    view_progress();
}

static void view_tick(int64_t now) {
    Outbox out;
    bool commit_now = false;
    uint32_t ce = 0;
    uint64_t cl = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.no_quorum || g.fenced) return;
        if (proposing && now > prop_deadline) {
            proposing = false;
            propose_at = now + 50 + rng() % 150;
            note("view %u: only %d of %d needed acceptances arrived in %d ms. Retrying with a higher view number",
                 prop_epoch, count_bits(accepts), g.majority, view_timeout_ms());
        }
        if (propose_at && now >= propose_at) {
            propose_at = 0;
            if (lowest(g.live & ~g.suspected) == g.me && (g.suspected & g.live)) {
                start_proposal(out, &commit_now);
                ce = prop_epoch;
                cl = prop_live;
                if (commit_now) proposing = false;
            }
        }
    }
    flush(out);
    if (commit_now) commit(ce, cl);
}

static void loop() {
    trace_who = "hb";
    int64_t last_hb = 0, last_tick = now_ms();
    bool cut_seen = false;
    while (!stop_flag) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        int64_t now = now_ms();
        if (g.cut != cut_seen) {
            cut_seen = g.cut;
            note(cut_seen ? "SIMULATED NETWORK CUT (SIGUSR1): dropping every message in and out, as if the cable was "
                            "pulled"
                          : "simulated network cut over (SIGUSR1 again): messages flow again");
        }
        // were we frozen (SIGSTOP, or starved)? then don't trust our view yet
        if (now - last_tick > std::max(3 * g.c.heartbeat_ms, 300)) {
            {
                std::lock_guard<std::mutex> lk(g.mu);
                g.resume_ms = now;
                grace_until = now + g.c.suspect_ms;
            }
            note("we were frozen for %.1f s (paused or starved). Until a majority answers our heartbeats again we "
                 "don't serve or write",
                 (now - last_tick) / 1000.0);
            last_hb = 0;
        }
        last_tick = now;
        if (now - last_hb >= g.c.heartbeat_ms) {
            last_hb = now;
            send_heartbeats(now);
        }
        check_timeouts(now);
        view_tick(now);
        resend_slow_requests(now);
    }
}

void member_start() {
    rng.seed(g.me * 7919 + (unsigned)now_ms());
    thr = new std::thread(loop);
}

void member_stop() {
    stop_flag = true;
    if (thr) thr->join();
    thr = nullptr;
}

// ---- API ----

extern "C" int pgas_epoch(void) {
    std::lock_guard<std::mutex> lk(g.mu);
    return g.epoch;
}

extern "C" int pgas_is_alive(int pe) {
    if (!g.ready || pe < 0 || pe >= g.n) return 0;
    std::lock_guard<std::mutex> lk(g.mu);
    return (g.live & bit(pe)) != 0;
}

extern "C" int pgas_coordinator(void) {
    std::lock_guard<std::mutex> lk(g.mu);
    return lowest(g.live);
}

extern "C" int pgas_last_failover(pgas_failover_t *out) {
    std::lock_guard<std::mutex> lk(g.mu);
    if (!out || !g.have_failover) return set_error(PGAS_ERR_ARG);
    *out = g.failover;
    return set_error(PGAS_OK);
}
