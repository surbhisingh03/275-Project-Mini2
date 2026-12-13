// Buddy replication (feature 15) and promotion (feature 16). Run with
// PGAS_REPLICATE=sync (or async to see what it can lose) on every PE.
//
//   buddy [INCREMENTS] [VICTIM] [KILL_AFTER_MS]
//
// The victim PE (default: the last one) holds a table and a counter. Every PE
// writes its row of the table into the victim. Then all the others keep adding
// to the victim's counter with fetch_add, and the victim kills itself part way
// through. Afterwards:
//   - the table must still read back (the backup kept it, feature 15)
//   - the counter must equal the number of fetch_adds that returned OK:
//     nothing acknowledged was lost and nothing was counted twice (feature 16)
#include "pgas.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe(), np = pgas_n_pes();
    int n = argc > 1 ? atoi(argv[1]) : 3000;
    int victim = argc > 2 ? atoi(argv[2]) : np - 1;
    int kill_ms = argc > 3 ? atoi(argv[3]) : 300;
    const char *mode[] = {"off", "async", "sync"};
    if (np < 3 || victim < 0 || victim >= np) {
        if (me == 0) fprintf(stderr, "buddy: needs 3+ PEs and a valid victim\n");
        pgas_finalize();
        return 1;
    }
    if (me == 0) printf("replication: %s, %d PEs, victim PE %d\n", mode[pgas_replication()], np, victim);

    int64_t *table = (int64_t *)pgas_malloc(64 * sizeof(int64_t));
    int64_t *counter = (int64_t *)pgas_malloc(sizeof(int64_t));
    int64_t row = 1000 + me;
    pgas_put(&table[me], &row, sizeof row, victim);
    pgas_quiet();
    pgas_barrier_all();

    if (me == victim) {
        printf("PE %d is pid %d, killing itself in %d ms\n", me, (int)getpid(), kill_ms);
        fflush(stdout);
        usleep(kill_ms * 1000);
        kill(getpid(), SIGKILL);
    }

    int64_t acked = 0, failed = 0;
    double t = pgas_wtime();
    for (int i = 0; i < n; i++) {
        pgas_int64_fetch_add(counter, 1, victim);
        if (pgas_last_error() == PGAS_OK) acked++;
        else failed++;
        usleep(100);        // spread the run out so the kill lands in the middle
    }
    t = pgas_wtime() - t;

    // the first collective after a death reports it, then works on the survivors
    int err;
    while ((err = pgas_barrier_all()) == PGAS_ERR_PEER_DEAD) {}
    int64_t total = 0, total_failed = 0;
    pgas_int64_sum_to_all(&total, &acked, 1);
    pgas_int64_sum_to_all(&total_failed, &failed, 1);

    int ok = 1;
    if (me == (victim == 0 ? 1 : 0)) {
        int64_t c = pgas_int64_fetch(counter, victim);
        printf("PE %d's memory is now served by PE %d\n", victim, pgas_host_of(victim));
        printf("counter %lld, acknowledged fetch_adds %lld, failed %lld: %s\n", (long long)c,
               (long long)total, (long long)total_failed,
               c == total ? "ok, none lost or doubled" : c < total ? "LOST acknowledged updates" : "COUNTED TWICE");
        ok = c == total;
        int good = 0;
        for (int p = 0; p < np; p++) {
            int64_t v = 0;
            if (pgas_get(&v, &table[p], sizeof v, victim) == PGAS_OK && v == 1000 + p) good++;
        }
        printf("table rows read back from the backup: %d of %d\n", good, np);
        ok = ok && good == np;
        printf("%s (%.2f s of increments)\n", ok ? "PASS" : "FAIL", t);
    }
    pgas_finalize();
    return ok ? 0 : 1;
}
