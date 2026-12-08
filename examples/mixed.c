/* C half of the C + Python test, see python/mixed.py */
#include "pgas.h"

#include <stdio.h>

int main(void) {
    int64_t *a, v;
    int me, np;
    if (pgas_init() != PGAS_OK) return 1;
    me = pgas_my_pe();
    np = pgas_n_pes();
    a = (int64_t *)pgas_malloc(np * sizeof(int64_t));
    v = 100 + me;
    for (int pe = 0; pe < np; pe++) pgas_put(&a[me], &v, sizeof v, pe);
    pgas_barrier_all();
    for (int pe = 0; pe < np; pe++) {
        if (a[pe] != 100 + pe) {
            printf("C PE %d: wrong value from PE %d\n", me, pe);
            return 1;
        }
    }
    pgas_int64_fetch_add(&a[0], 1, 0);
    pgas_barrier_all();
    printf("C PE %d sees everybody's values\n", me);
    return pgas_finalize();
}
