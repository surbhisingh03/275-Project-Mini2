// C5 and P8: Lamport's Bakery lock built from plain puts and gets, next to the
// library's ticket lock.
//
//   bakery check fence   [ITERS]   Bakery with a fence after each write
//   bakery check nofence [ITERS]   Bakery with put_nbi and no fence
//   bakery bench ticket  [ITERS]   time the ticket lock (P8)
//   bakery bench bakery  [ITERS]   time the Bakery lock (P8)
//
// Bakery state: choosing[N] lives on one PE and number[N] on another, so the
// writes travel on different streams. Lamport's proof assumes a write is
// visible before the next one; without a fence it may not be.
// Inside the critical section each PE does fetch_add(+1) on an occupancy
// counter: if the old value isn't 0, two PEs were inside at once (an overlap).
// It also increments a plain counter with get + put, which only comes out
// exact if the lock really excludes.
#include "common.h"

#include <algorithm>

static int me, n, c_home, n_home;
static int64_t *choosing, *number;
static bool use_fence;

static void write_word(int64_t *arr, int idx, int64_t v, int home) {
    die_if(pgas_put_nbi(&arr[idx], &v, 8, home), "bakery put");
    if (use_fence) die_if(pgas_fence(), "fence");
}

static void bakery_lock() {
    std::vector<int64_t> num(n), ch(n);
    write_word(choosing, me, 1, c_home);
    die_if(pgas_get(num.data(), number, n * 8, n_home), "get numbers");
    int64_t mx = *std::max_element(num.begin(), num.end());
    write_word(number, me, mx + 1, n_home);
    write_word(choosing, me, 0, c_home);
    for (int j = 0; j < n; j++) {
        if (j == me) continue;
        do die_if(pgas_get(&ch[j], &choosing[j], 8, c_home), "get choosing");
        while (ch[j]);
        while (true) {
            int64_t nj;
            die_if(pgas_get(&nj, &number[j], 8, n_home), "get number");
            if (nj == 0 || nj > mx + 1 || (nj == mx + 1 && j > me)) break;
        }
    }
}

static void bakery_unlock() { write_word(number, me, 0, n_home); }

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    const char *mode = argc > 1 ? argv[1] : "check";
    const char *kind = argc > 2 ? argv[2] : "fence";
    long iters = argc > 3 ? atol(argv[3]) : 200;
    me = pgas_my_pe();
    n = pgas_n_pes();
    c_home = n - 1;
    n_home = n > 1 ? n - 2 : 0;
    bool bench = !strcmp(mode, "bench");
    bool ticket = bench && !strcmp(kind, "ticket");
    use_fence = bench || !strcmp(kind, "fence");

    choosing = (int64_t *)pgas_malloc(64 * 8);
    number = (int64_t *)pgas_malloc(64 * 8);
    int64_t *occupancy = (int64_t *)pgas_malloc(8);
    int64_t *plain = (int64_t *)pgas_malloc(8);
    int64_t *slots = (int64_t *)pgas_malloc(64 * 8);
    pgas_lock_t *lock = (pgas_lock_t *)pgas_malloc(sizeof(pgas_lock_t));
    die_if(barrier(), "barrier");
    if (me == 0) {
        if (ticket) say("TICKET lock (library), %d PEs x %ld acquisitions", n, iters);
        else say("BAKERY lock %s, %d PEs x %ld acquisitions; choosing[] on PE %d, number[] on PE %d",
                 use_fence ? "WITH fence" : "WITHOUT fence (put_nbi only)", n, iters, c_home, n_home);
    }

    long overlaps = 0;
    double acquire_total = 0;
    die_if(barrier(), "barrier");
    double t = pgas_wtime();       // from here to the barrier after the loop: wall time for everyone
    for (long i = 0; i < iters; i++) {
        double t1 = pgas_wtime();
        if (ticket) die_if(pgas_set_lock(lock), "set_lock");
        else bakery_lock();
        acquire_total += pgas_wtime() - t1;

        int64_t inside = pgas_fetch_add(occupancy, 1, 0);
        if (inside != 0) overlaps++;
        int64_t v;
        die_if(pgas_get(&v, plain, 8, 0), "get");
        v++;
        die_if(pgas_put(plain, &v, 8, 0), "put");
        pgas_fetch_add(occupancy, -1, 0);

        if (ticket) die_if(pgas_clear_lock(lock), "clear_lock");
        else bakery_unlock();
    }
    die_if(pgas_quiet(), "quiet");
    die_if(barrier(), "barrier");
    double secs = pgas_wtime() - t;
    say("%ld acquisitions, %ld overlaps seen, average acquire %.3f ms", iters, overlaps, acquire_total / iters * 1000);

    int64_t total_overlaps;
    bool reporter = gather_sum(slots, overlaps, &total_overlaps);
    die_if(barrier(), "barrier");
    if (reporter) {
        int64_t count;
        die_if(pgas_get(&count, plain, 8, 0), "get");
        long expected = (long)n * iters;
        say("RESULT: %lld overlaps in the critical section; plain counter %lld of %ld", (long long)total_overlaps,
            (long long)count, expected);
        if (bench) {
            printf("P8,%s,%d,locks_per_s,%.1f\n", ticket ? "ticket" : "bakery", n, expected / secs);
            printf("P8,%s,%d,acquire_ms,%.4f\n", ticket ? "ticket" : "bakery", n, acquire_total / iters * 1000);
            fflush(stdout);
        }
        else if (use_fence)
            say(total_overlaps == 0 && count == expected ? "PASS: with fences, mutual exclusion held"
                                                         : "FAIL: overlaps with fences");
        else
            say(total_overlaps ? "AS EXPECTED: without fences the Bakery lock let PEs in together"
                               : "NOTE: no overlap this time (it can happen without a fence, it just didn't)");
    }
    die_if(barrier(), "barrier");
    pgas_finalize();
    return 0;
}
