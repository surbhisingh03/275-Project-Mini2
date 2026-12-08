// locks, wait_until, ordering, non-blocking ops and the error checks
#include "pgas.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

int me, np;

#define CHECK(x)                                                            \
    if (!(x)) {                                                             \
        fprintf(stderr, "FAIL pe %d line %d: %s\n", me, __LINE__, #x);      \
        exit(1);                                                            \
    }

// put 1 MB, fence, put a flag. the data must be complete when the flag shows up
void test_data_then_flag() {
    const int N = 1 << 20;
    char *data = (char *)pgas_malloc(N);
    int64_t *flag = (int64_t *)pgas_malloc(8);
    int right = (me + 1) % np;
    std::vector<char> buf(N);
    for (int round = 1; round <= 20; round++) {
        memset(buf.data(), round, N);
        pgas_put_nbi(data, buf.data(), N, right);
        pgas_fence();
        int64_t f = round;
        pgas_put(flag, &f, 8, right);
        CHECK(pgas_int64_wait_until(flag, PGAS_GE, round) == PGAS_OK);
        for (int i = 0; i < N; i++) CHECK(data[i] == round);
        CHECK(pgas_barrier_all() == PGAS_OK);
    }
    pgas_free(flag);
    pgas_free(data);
}

void test_nbi() {
    const int N = 1000;
    int64_t *a = (int64_t *)pgas_malloc(N * 8);
    int right = (me + 1) % np, left = (me + np - 1) % np;
    for (int i = 0; i < N; i++) {
        int64_t v = i * 10 + me;
        pgas_put_nbi(&a[i], &v, 8, right);
    }
    CHECK(pgas_quiet() == PGAS_OK);
    pgas_barrier_all();
    for (int i = 0; i < N; i++) CHECK(a[i] == i * 10 + left);

    std::vector<int64_t> got(N);
    for (int i = 0; i < N; i++) pgas_get_nbi(&got[i], &a[i], 8, right);
    CHECK(pgas_quiet() == PGAS_OK);
    for (int i = 0; i < N; i++) CHECK(got[i] == i * 10 + me);
    pgas_free(a);

    // bigger than one chunk
    const int BIG = 5000001;
    char *b = (char *)pgas_malloc(BIG);
    std::vector<char> src(BIG), back(BIG);
    for (int i = 0; i < BIG; i++) src[i] = i * 7 + me;
    CHECK(pgas_put(b, src.data(), BIG, right) == PGAS_OK);
    CHECK(pgas_get(back.data(), b, BIG, right) == PGAS_OK);
    CHECK(src == back);
    pgas_free(b);
}

// everybody sends a lot to everybody at once. would hang if sends could block
void test_flood() {
    const int N = 2 << 20;
    char *a = (char *)pgas_malloc((size_t)N * np);
    std::vector<char> mine(N, me + 1), got(N);
    for (int round = 0; round < 3; round++) {
        for (int pe = 0; pe < np; pe++) pgas_put(a + (size_t)me * N, mine.data(), N, pe);
        for (int pe = 0; pe < np; pe++) {
            CHECK(pgas_get(got.data(), a + (size_t)me * N, N, pe) == PGAS_OK);
            CHECK(got == mine);
        }
    }
    pgas_barrier_all();
    for (int pe = 0; pe < np; pe++) CHECK(a[(size_t)pe * N] == pe + 1);
    pgas_free(a);
}

// all PEs move money between two accounts on different PEs
void test_lock() {
    int64_t *lock = (int64_t *)pgas_malloc(8);
    int64_t *balance = (int64_t *)pgas_malloc(8);
    int64_t *inside = (int64_t *)pgas_malloc(8);
    int other = np - 1;
    *balance = 1000;
    pgas_barrier_all();
    int64_t total = np > 1 ? 2000 : 1000;

    for (int i = 0; i < 100; i++) {
        CHECK(pgas_set_lock(lock) == PGAS_OK);
        CHECK(pgas_int64_fetch_add(inside, 1, 0) == 0);     // nobody else in here

        int64_t a, b;
        pgas_get(&a, balance, 8, 0);
        pgas_get(&b, balance, 8, other);
        CHECK((np > 1 ? a + b : a) == total);
        a -= i;
        b += i;
        if (np > 1) {
            pgas_put(balance, &a, 8, 0);
            pgas_put(balance, &b, 8, other);
        }
        CHECK(pgas_int64_fetch_add(inside, -1, 0) == 1);
        CHECK(pgas_clear_lock(lock) == PGAS_OK);
    }
    pgas_barrier_all();
    CHECK(pgas_clear_lock(lock) == PGAS_ERR_ARG);           // we don't hold it
    pgas_free(inside);
    pgas_free(balance);
    pgas_free(lock);
}

void test_counter() {
    int64_t *c = (int64_t *)pgas_malloc(8);
    for (int i = 0; i < 5000; i++) pgas_int64_fetch_add(c, 1, 0);
    pgas_barrier_all();
    CHECK(pgas_int64_fetch(c, 0) == 5000 * (int64_t)np);
    pgas_barrier_all();
    CHECK(pgas_int64_swap(c, 42, me) == (me == 0 ? 5000 * (int64_t)np : 0));
    CHECK(*c == 42);
    pgas_free(c);
}

void test_errors() {
    int64_t *a = (int64_t *)pgas_malloc(16);
    int64_t x = 0;
    size_t heap = 64 << 20;
    CHECK(pgas_init() == PGAS_ERR_STATE);
    CHECK(pgas_put(a, &x, 8, np) == PGAS_ERR_PE);
    CHECK(pgas_put(&x, &x, 8, 0) == PGAS_ERR_RANGE);
    CHECK(pgas_put(a, &x, heap + 1, 0) == PGAS_ERR_RANGE);
    CHECK(pgas_put(a, NULL, 8, 0) == PGAS_ERR_ARG);
    pgas_int64_fetch((int64_t *)((char *)a + 4), 0);
    CHECK(pgas_last_error() == PGAS_ERR_ALIGN);
    pgas_int64_fetch(&x, 0);
    CHECK(pgas_last_error() == PGAS_ERR_RANGE);
    pgas_int64_fetch(a, -1);
    CHECK(pgas_last_error() == PGAS_ERR_PE);
    CHECK(pgas_int64_wait_until(a, 99, 0) == PGAS_ERR_ARG);
    CHECK(pgas_broadcast(a, a, 8, np) == PGAS_ERR_PE);
    pgas_free(a);
    CHECK(pgas_malloc(heap * 2) == NULL);
    CHECK(pgas_last_error() == PGAS_ERR_NOMEM);

    if (np > 1) {
        // different size on one PE
        CHECK(pgas_malloc(me == 0 ? 100 : 200) == NULL);
        CHECK(pgas_last_error() == PGAS_ERR_MISMATCH);
    }
}

int main() {
    CHECK(pgas_barrier_all() == PGAS_ERR_STATE);
    CHECK(pgas_malloc(8) == NULL && pgas_last_error() == PGAS_ERR_STATE);
    CHECK(pgas_init() == PGAS_OK);
    me = pgas_my_pe();
    np = pgas_n_pes();

    test_data_then_flag();
    test_nbi();
    test_flood();
    test_lock();
    test_counter();
    test_errors();

    if (me == 0) printf("test_sync ok with %d PEs\n", np);
    CHECK(pgas_finalize() == PGAS_OK);
    CHECK(pgas_quiet() == PGAS_ERR_STATE);
    return 0;
}
