// C1/C2/C6/C7/C8/C11 and P10: a shared counter.
//
//   counter atomic [ITERS] [--owner PE] [--kill PE@MS,...] [--cut PE@MS:DUR] [--pace US]
//   counter race   [ITERS] [--owner PE]
//
// The counter lives in one PE's partition (--owner, default the last PE, or
// the first --kill victim so its partition has to survive). Every PE that is
// not a kill victim adds 1 ITERS times:
//   atomic: pgas_fetch_add, so the total must be exact (C1), even when a PE is
//           killed with replication sync (C6). With async a few acknowledged
//           updates may be lost, at most about async_queue (C7).
//   race:   get, add 1, put. Updates get lost (C2).
// Afterwards PE coordinator prints expected vs actual, and with replication
// checks that every primary matches its backup (F8), and the failover timings.
#include "common.h"

#include <algorithm>

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    const char *mode = argc > 1 ? argv[1] : "atomic";
    bool race = !strcmp(mode, "race");
    long iters = argc > 2 ? atol(argv[2]) : 10000;
    int n = pgas_n_pes(), me = pgas_my_pe();
    int owner = !kills.empty() ? kills[0].pe : !cuts.empty() ? cuts[0].pe : n - 1;
    int pace_us = 0;
    for (int i = 3; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--owner")) owner = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "--pace")) pace_us = atoi(argv[i + 1]);
    }

    int64_t *counter = (int64_t *)pgas_malloc(8);
    int64_t *acked = (int64_t *)pgas_malloc(64 * 8);
    int64_t *stall = (int64_t *)pgas_malloc(64 * 8);
    die_if(barrier(), "barrier");

    int workers = 0;
    for (int pe = 0; pe < n; pe++)
        if (!is_victim(pe)) workers++;
    if (me == 0)
        say("%s counter on PE %d: %d worker PE(s) x %ld increments = %ld expected%s", race ? "RACE (get+put)" : "ATOMIC",
            owner, workers, iters, workers * iters, kills.empty() ? "" : " (victims don't increment)");

    long ok = 0, failed = 0;
    double longest = 0;
    double t = pgas_wtime();
    if (!is_victim(me)) {
        for (long i = 0; i < iters; i++) {
            double t1 = pgas_wtime();
            int err;
            if (race) {
                int64_t v = 0;
                err = pgas_get(&v, counter, 8, owner);
                v++;
                if (!err) err = pgas_put(counter, &v, 8, owner);
            } else {
                pgas_fetch_add(counter, 1, owner);
                err = pgas_last_error();
            }
            longest = std::max(longest, pgas_wtime() - t1);
            if (err) {
                failed++;
                if (failed <= 3) say("increment %ld failed: %s (%s)", i, pgas_errname(err), pgas_errmsg(err));
                if (err == PGAS_ERR_NO_QUORUM || err == PGAS_ERR_STALE_EPOCH) break;
            } else {
                ok++;
            }
            if ((i + 1) % (iters / 4 > 0 ? iters / 4 : 1) == 0) say("%ld/%ld increments done", i + 1, iters);
            if (pace_us) usleep(pace_us);
        }
    }
    double secs = pgas_wtime() - t;
    for (auto &f : cuts)            // a cut-off PE stays silent until it is out of the group
        if (f.pe == me) {
            usleep((f.at_ms + f.dur_ms) * 1000);
            say("cut-off PE: %s", pgas_errname(barrier()));
            return 3;
        }
    if (!is_victim(me))
        say("done: %ld ok, %ld failed, %.0f ops/s, slowest single increment %.1f ms", ok, failed, ok / secs,
            longest * 1000);

    int64_t total;
    int64_t *stall_slot = stall;
    int64_t mine_stall = (int64_t)(longest * 1e6);
    die_if(pgas_put(&stall_slot[me], &mine_stall, 8, pgas_coordinator()), "put");
    if (gather_sum(acked, ok, &total)) {
        int64_t value = pgas_atomic_fetch(counter, owner);
        die_if(pgas_last_error(), "read counter");
        say("RESULT: counter = %lld, acknowledged increments = %lld, expected %ld", (long long)value,
            (long long)total, workers * iters);
        if (race) {
            say(value < total ? "%s: %lld updates lost to the race (get + put is not atomic)" : "%s: no update lost this time",
                value < total ? "AS EXPECTED" : "NOTE", (long long)(total - value));
        } else if (value == total) {
            say("PASS: exact, no update lost and none applied twice");
        } else if (value < total) {
            say("%s: %lld acknowledged update(s) lost (async replication: they were still in the queue)",
                pgas_replication_mode() == 1 ? "AS EXPECTED (async)" : "FAIL", (long long)(total - value));
        } else {
            say("FAIL: %lld update(s) applied twice", (long long)(value - total));
        }
        pgas_failover_t f;
        if (pgas_last_failover(&f) == PGAS_OK) {
            int64_t worst = 0;
            for (int pe = 0; pe < n; pe++)
                if (pgas_is_alive(pe)) worst = std::max(worst, stall_slot[pe]);
            say("FAILOVER (view %d, removed PE mask 0x%llx): detection %.0f ms, view change %.0f ms, promotion + "
                "resend %.0f ms; longest stall of one increment %.0f ms",
                f.epoch, (unsigned long long)f.removed, f.detect_ms, f.view_ms, f.promote_ms, worst / 1000.0);
        }
        say("host of PE %d's partition is now PE %d; view %d, coordinator PE %d", owner, pgas_host_of(owner),
            pgas_epoch(), pgas_coordinator());
    }
    if (pgas_replication_mode()) {
        int err = pgas_check_replicas();
        if (me == pgas_coordinator())
            say(err ? "REPLICAS DIFFER: %s" : "replica check: every primary matches its backup%s",
                err ? pgas_errname(err) : "");
    }
    pgas_finalize();
    return 0;
}
