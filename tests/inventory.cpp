// C3: an inventory of STOCK items on one PE; every PE is a "service" selling
// 1-3 items per order, all at the same time, until it is sold out.
//
//   inventory safe  [STOCK]    compare_swap: never below 0, never oversold
//   inventory naive [STOCK]    get, check, put: the classic oversell bug
#include "common.h"

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    bool naive = argc > 1 && !strcmp(argv[1], "naive");
    long stock0 = argc > 2 ? atol(argv[2]) : 1000;
    int me = pgas_my_pe(), n = pgas_n_pes();
    int home = 0;

    int64_t *stock = (int64_t *)pgas_malloc(8);
    int64_t *sold_slots = (int64_t *)pgas_malloc(64 * 8);
    if (me == home) {
        int64_t v = stock0;
        die_if(pgas_put(stock, &v, 8, home), "set stock");
    }
    die_if(barrier(), "barrier");
    if (me == 0)
        say("%s: %ld items on PE %d, %d services ordering 1-3 items at a time", naive ? "NAIVE (get+check+put)" : "SAFE (compare_swap)",
            stock0, home, n);

    srand(me * 7 + 1);
    long sold = 0, orders = 0, retries = 0;
    while (true) {
        int64_t want = 1 + rand() % 3;
        if (naive) {
            int64_t s;
            die_if(pgas_get(&s, stock, 8, home), "get");
            if (s <= 0) break;
            int64_t left = s - want;            // another service may sell the same items meanwhile
            die_if(pgas_put(stock, &left, 8, home), "put");
            sold += want;
            orders++;
        } else {
            int64_t s = pgas_atomic_fetch(stock, home);
            die_if(pgas_last_error(), "fetch");
            if (s <= 0) break;
            if (want > s) want = s;             // sell what is left
            int64_t seen = pgas_compare_swap(stock, s, s - want, home);
            die_if(pgas_last_error(), "compare_swap");
            if (seen != s) {                    // someone else sold first: try again
                retries++;
                continue;
            }
            sold += want;
            orders++;
        }
    }
    say("sold %ld items in %ld orders%s", sold, orders,
        naive ? "" : (", " + std::to_string(retries) + " compare_swap retries (lost races, safely retried)").c_str());

    int64_t total;
    if (gather_sum(sold_slots, sold, &total)) {
        int64_t left;
        die_if(pgas_get(&left, stock, 8, home), "get");
        say("RESULT: started with %ld, sold %lld in total, stock now %lld", stock0, (long long)total, (long long)left);
        bool ok = left >= 0 && total == stock0 && left == 0;
        if (naive)
            say(total > stock0 || left < 0 ? "AS EXPECTED: oversold by %lld (two services sold the same items)"
                                           : "NOTE: no oversell this time (%lld)", (long long)(total - stock0));
        else say(ok ? "PASS: never below 0, nothing oversold" : "FAIL: stock %lld, sold %lld", (long long)left, (long long)total);
    }
    die_if(barrier(), "barrier");
    pgas_finalize();
    return 0;
}
