// Heartbeats, and agreeing on who is still alive.
//
// When a PE notices that a peer died it sends its set of dead PEs to all the
// survivors, who merge it with their own. Once everybody has reported the same
// set, the epoch becomes the number of PEs in it. Nobody is in charge of this.
#include "internal.h"

#include <stdio.h>

static std::thread *hb_thread;
static std::atomic<bool> hb_stop{false};

static void heartbeat_loop() {
    trace_who = "hb";
    int64_t last_loop = now_ms();
    while (!hb_stop) {
        std::this_thread::sleep_for(std::chrono::microseconds(g.hb_ms * 1000 / 2));
        int64_t now = now_ms();

        // If we were the ones who got stuck, give the others a fresh start
        bool we_stalled = now - last_loop > 2 * g.hb_ms + 100;
        last_loop = now;

        uint64_t gone;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            gone = g.dead | g.left;
        }
        for (int pe = 0; pe < g.n && !hb_stop; pe++) {
            if (pe == g.me || (gone & bit(pe))) continue;
            if (now - g.last_sent[pe] >= g.hb_ms) {
                if (tracing(2)) trace("-> heartbeat to PE %d (nothing else sent for %d ms)", pe, g.hb_ms);
                send_msg(pe, new_msg(OP_HEARTBEAT));
            }

            // last_seen is 0 until the first message, it may still be starting
            if (g.last_seen[pe] == 0) continue;
            if (we_stalled) saw_peer(pe);
            if (now - g.last_seen[pe] > g.hb_ms * g.hb_miss) {
                note("no heartbeat from PE %d",  pe);
                mark_dead(bit(pe));
            }
        }
    }
}

void start_heartbeat() { hb_thread = new std::thread(heartbeat_loop); }

void stop_heartbeat() {
    hb_stop = true;
    hb_thread->join();
}

void check_agreement() {
    for (int pe = 0; pe < g.n; pe++) {
        if (pe == g.me || ((g.dead | g.left) & bit(pe))) continue;
        if (g.reported[pe] != g.dead) return;
    }
    uint32_t new_epoch = count_bits(g.dead);
    if (new_epoch == g.epoch) return;

    // Quorum: if more than half of the last group is gone in one go, it's
    // probably us who got cut off. Stop instead of carrying on alone.
    int before = g.n - g.epoch;
    int after = g.n - new_epoch;
    if (after * 2 < before) {
        note("lost most of the other PEs, stopping");
        g.isolated = true;
    }
    if (tracing())
        trace("all survivors agree: dead = %s, epoch %u -> %u. Collectives continue without them", pe_set(g.dead).c_str(),
              g.epoch, new_epoch);
    g.epoch = new_epoch;
    g.agreed_dead = g.dead;     // replica_after_agreement picks this up
    g.agreed_new = true;
    g.cv.notify_all();
}

void mark_dead(uint64_t mask) {
    uint64_t dead, fresh, gone;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        fresh = mask & ~g.dead & ~g.left & ~bit(g.me);
        g.dead |= fresh;
        dead = g.dead;
        gone = g.dead | g.left | bit(g.me);

        // Fail everything that was waiting on them. With replication the
        // memory survives on the buddy, so it's resent there after the
        // agreement instead (resend_after_failover).
        for (int pe = 0; pe < g.n && !g.rep_mode; pe++) {
            if (!(fresh & bit(pe))) continue;
            if (g.inflight[pe]) g.put_error = PGAS_ERR_PEER_DEAD;
            g.inflight[pe] = 0;
        }
        for (auto it = g.requests.begin(); it != g.requests.end() && !g.rep_mode;) {
            Request &r = it->second;
            if ((fresh & bit(r.pe)) && !r.done) {
                r.done = true;
                r.err = PGAS_ERR_PEER_DEAD;
                if (r.nbi) {
                    it = g.requests.erase(it);
                    continue;
                }
            }
            ++it;
        }
        check_agreement();
        g.cv.notify_all();
    }
    if (!fresh) {
        replica_after_agreement();      // a report from someone else may have completed it
        return;
    }

    for (int pe = 0; pe < g.n; pe++) {
        if (fresh & bit(pe)) {
            note("PE %d is dead",  pe);
            transport_close(pe);
        }
    }
    replica_peer_dead(fresh);
    if (tracing()) trace("-> telling every survivor that %s is dead", pe_set(dead).c_str());
    Msg m = new_msg(OP_MEMBER);
    m.a = dead;
    for (int pe = 0; pe < g.n; pe++)
        if (!(gone & bit(pe))) send_msg(pe, m);
    replica_after_agreement();
}

void member_msg(int src, uint64_t mask) {
    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.reported[src] |= mask;    // sets only grow, so a late message is harmless
    }
    mark_dead(mask);
}

void peer_gone(int pe) {
    if (g.stopping) return;
    mark_dead(bit(pe));     // ignored if it said goodbye first
}

extern "C" int pgas_is_alive(int pe) {
    if (!g.ready || pe < 0 || pe >= g.n) return 0;
    std::lock_guard<std::mutex> lk(g.mu);
    return !(g.dead & bit(pe));
}

extern "C" int pgas_n_alive(void) {
    if (!g.ready) return -1;
    std::lock_guard<std::mutex> lk(g.mu);
    return g.n - count_bits(g.dead);
}

extern "C" int pgas_epoch(void) {
    std::lock_guard<std::mutex> lk(g.mu);
    return g.epoch;
}
