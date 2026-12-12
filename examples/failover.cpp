// Keeps counting and doing barriers until every PE reaches ROUNDS. Kill one of
// the PEs while it runs and the rest should carry on.
//   failover [ROUNDS] [VICTIM] [kill|stop]
// With a VICTIM, that PE kills (or freezes) itself at round 10.
#include "pgas.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe();
    int64_t rounds = argc > 1 ? atoi(argv[1]) : 200;
    int victim = argc > 2 ? atoi(argv[2]) : -1;
    int sig = argc > 3 && strcmp(argv[3], "stop") == 0 ? SIGSTOP : SIGKILL;

    int64_t *count = (int64_t *)pgas_malloc(8);
    printf("PE %d is pid %d\n", me, (int)getpid());
    fflush(stdout);

    int64_t i = 0;
    while (i < rounds) {
        if (me == victim && i == 10) kill(getpid(), sig);
        double t = pgas_wtime();
        int err = pgas_barrier_all();
        if (err == PGAS_OK) {
            pgas_int64_fetch_add(count, 1, me);
            i++;
            usleep(20000);
            continue;
        }
        if (err != PGAS_ERR_PEER_DEAD) {
            printf("PE %d: giving up: %s\n", me, pgas_errmsg(err));
            return 1;
        }
        // Some PEs may be one round ahead of others, agree on the highest
        printf("PE %d: lost a peer in round %lld after %.0f ms, epoch %d, %d alive\n", me, (long long)i,
               (pgas_wtime() - t) * 1000, pgas_epoch(), pgas_n_alive());
        int64_t mine = i;
        while (err == PGAS_ERR_PEER_DEAD) err = pgas_int64_max_to_all(&i, &mine, 1);
        if (err) return 1;
    }
    printf("PE %d finished, counted %lld\n", me, (long long)*count);
    return pgas_finalize() == PGAS_OK ? 0 : 1;
}
