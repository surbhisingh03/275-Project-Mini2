// All PEs add to one counter on PE 0, first with get+put and then with the
// atomic. The first one loses updates.
#include "pgas.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe(), np = pgas_n_pes();
    int n = argc > 1 ? atoi(argv[1]) : 10000;
    int64_t *bad = (int64_t *)pgas_malloc(8);
    int64_t *good = (int64_t *)pgas_malloc(8);

    pgas_barrier_all();
    for (int i = 0; i < n; i++) {
        int64_t v;
        pgas_get(&v, bad, 8, 0);
        v++;
        pgas_put(bad, &v, 8, 0);
        pgas_quiet();
    }
    pgas_barrier_all();

    double t = pgas_wtime();
    for (int i = 0; i < n; i++) pgas_int64_fetch_add(good, 1, 0);
    pgas_barrier_all();
    t = pgas_wtime() - t;

    int ok = 1;
    if (me == 0) {
        printf("expected   %d\n", n * np);
        printf("get + put  %lld\n", (long long)*bad);
        printf("fetch_add  %lld  (%.0f ops/s)\n", (long long)*good, n * np / t);
        ok = *good == (int64_t)n * np;
    }
    pgas_finalize();
    return ok ? 0 : 1;
}
