// C9/C10: every PE keeps working (one fetch_add on the next PE's counter every
// 200 ms) and prints what happens, while a PE is cut off or frozen.
//
//   stayalive [SECONDS] --cut 2@2000:4000     C9: PE 2's cable is "pulled" at 2 s
//                                             for 4 s (or pull it for real)
//   stayalive [SECONDS] --pause 2@2000:4000   C10: PE 2 is frozen for 4 s; when it
//                                             wakes up it is a zombie
// Run with replication = on so the others keep serving PE 2's partition.
// Expected: the majority side carries on in a new view; the cut-off PE gets
// PGAS_ERR_NO_QUORUM; once it is reachable again (or wakes up) its messages
// are refused and it gets PGAS_ERR_STALE_EPOCH.
#include "common.h"

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    double seconds = argc > 1 ? atof(argv[1]) : 10;
    int me = pgas_my_pe(), n = pgas_n_pes();
    int64_t *counter = (int64_t *)pgas_malloc(8);
    die_if(barrier(), "barrier");
    int target = (me + 1) % n;
    if (me == 0) say("every PE does fetch_add on the next PE's counter every 200 ms for %.0f s", seconds);

    int last_err = -1, last_epoch = pgas_epoch();
    long ok = 0;
    int same_err = 0;
    while (pgas_wtime() - T0 < seconds) {
        int64_t old = pgas_fetch_add(counter, 1, target);
        int err = pgas_last_error();
        int epoch = pgas_epoch();
        if (err) {
            if (err != last_err || ++same_err % 10 == 0)
                say("fetch_add on PE %d -> %s: %s", target, pgas_errname(err), pgas_errmsg(err));
            if (err != last_err) same_err = 0;
        } else {
            ok++;
            if (last_err != 0 || epoch != last_epoch || ok % 10 == 0)
                say("fetch_add on PE %d -> ok (was %lld), view %d, members alive %d, PE %d's partition served by PE %d",
                    target, (long long)old, epoch, [&] {
                        int c = 0;
                        for (int pe = 0; pe < n; pe++) c += pgas_is_alive(pe);
                        return c;
                    }(), target, pgas_host_of(target));
        }
        last_err = err;
        last_epoch = epoch;
        if (err == PGAS_ERR_STALE_EPOCH) {
            say("we are a zombie: the group moved on without us. Stopping.");
            pgas_finalize();
            return 3;
        }
        usleep(200 * 1000);
    }
    if (last_err == PGAS_ERR_NO_QUORUM) {
        say("ended without a quorum: this side stopped itself (no split brain)");
        pgas_finalize();
        return 3;
    }
    int err = barrier();
    say("finished: %ld successful operations, view %d, barrier %s", ok, pgas_epoch(), pgas_errname(err));
    pgas_finalize();
    return 0;
}
