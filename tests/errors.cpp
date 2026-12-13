// C12: every misuse gets the right error code and nothing crashes.
// Run with 2+ PEs. (Bad config and duplicate rank are startup errors; the
// test script checks those by starting processes wrongly.)
#include "common.h"

static int fails = 0;

static void expect(const char *what, int got, int want) {
    bool ok = got == want;
    if (!ok) fails++;
    printf("  %-58s %-26s %s\n", what, pgas_errname(got), ok ? "ok" : (std::string("WRONG, wanted ") + pgas_errname(want)).c_str());
}

int main(int argc, char **argv) {
    char local_buf[64];
    int64_t word = 0;
    printf("errors before pgas_init:\n");
    expect("pgas_put before pgas_init", pgas_put(local_buf, local_buf, 8, 0), PGAS_ERR_NOT_INIT);
    expect("pgas_barrier_all before pgas_init", pgas_barrier_all(), PGAS_ERR_NOT_INIT);

    init_or_die(argc, argv, &argc);
    int me = pgas_my_pe(), n = pgas_n_pes();
    int64_t *x = (int64_t *)pgas_malloc(64);
    pgas_lock_t *lock = (pgas_lock_t *)pgas_malloc(sizeof(pgas_lock_t));
    die_if(barrier(), "barrier");
    if (me == 0) {
        printf("errors after pgas_init (PE 0):\n");
        int64_t v = 1;
        expect("put to PE n (does not exist)", pgas_put(x, &v, 8, n), PGAS_ERR_PE);
        expect("put to PE -1", pgas_put(x, &v, 8, -1), PGAS_ERR_PE);
        expect("put into a stack buffer (not symmetric)", pgas_put(local_buf, &v, 8, 1), PGAS_ERR_NOT_SYMMETRIC);
        expect("get from ordinary malloc memory", pgas_get(&v, &word, 8, 1), PGAS_ERR_NOT_SYMMETRIC);
        expect("put 128 MB starting inside the heap (out of bounds)", pgas_put(x, local_buf, (size_t)128 << 20, 1),
               PGAS_ERR_OUT_OF_BOUNDS);
        pgas_fetch_add((int64_t *)((char *)x + 4), 1, 1);
        expect("fetch_add on a misaligned address", pgas_last_error(), PGAS_ERR_MISALIGNED);
        expect("put with a NULL source", pgas_put(x, NULL, 8, 1), PGAS_ERR_ARG);
        expect("wait_until with an unknown comparison", pgas_wait_until(x, 99, 0), PGAS_ERR_ARG);
        expect("clear_lock on a lock we don't hold", pgas_clear_lock(lock), PGAS_ERR_NOT_OWNER);
        expect("put of 8 bytes to PE 1 (valid, for contrast)", pgas_put(x, &v, 8, 1), PGAS_OK);
    }
    die_if(barrier(), "barrier");

    // heap full: the same on every PE, so the heaps stay in step
    void *big = pgas_malloc((size_t)1 << 40);
    if (me == 0) expect("pgas_malloc(1 TB): heap full", pgas_last_error(), PGAS_ERR_HEAP_FULL);
    (void)big;
    die_if(barrier(), "barrier");

    // heap mismatch: PE 0 allocates one block more than the others
    if (me == 0) pgas_malloc(16);
    int err = pgas_barrier_all();
    if (me == 0) expect("barrier after PE 0 made an extra pgas_malloc", err, PGAS_ERR_HEAP_MISMATCH);
    else if (err != PGAS_ERR_HEAP_MISMATCH) fails++;
    if (me == 0) printf(fails ? "RESULT: FAIL, %d wrong\n" : "RESULT: PASS, every error code was right\n", fails);
    pgas_finalize();
    return fails ? 1 : 0;
}
