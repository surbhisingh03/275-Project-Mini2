// Performance experiments. Prints CSV lines "experiment,variant,x,metric,value"
// from the coordinator (PE 0), so a script can collect them.
//
//   bench latency [EXP]   P1/P7: put and get, 8 B - 1 MB, median and p99 (PE 0 -> PE 1)
//   bench bandwidth       P3: 8 MB puts, MB/s (vary chunk_size with PGAS_CHUNK_SIZE)
//   bench pipeline        P4: 8 B puts, blocking vs put_nbi (vary PGAS_MAX_INFLIGHT)
//   bench scale           P5: every PE does fetch_add on random other PEs for 2 s
//   bench hotspot         P6: everyone on one counter vs each on its own
//   bench barrier         P9: barrier latency
#include "common.h"

#include <algorithm>

static int me, n;

static void csv(const char *exp, const std::string &variant, long x, const char *metric, double v) {
    if (me == 0) {
        printf("%s,%s,%ld,%s,%.3f\n", exp, variant.c_str(), x, metric, v);
        fflush(stdout);
    }
}

static double pct(std::vector<double> &t, double p) {
    std::sort(t.begin(), t.end());
    return t[std::min(t.size() - 1, (size_t)(t.size() * p))];
}

static std::string env_or(const char *name, const char *def) {
    const char *v = getenv(name);
    return v ? v : def;
}

static void latency(const char *exp) {
    const size_t MAX = 1 << 20;
    char *buf = (char *)pgas_malloc(MAX);
    std::vector<char> local(MAX, 7);
    std::string label = env_or("BENCH_LABEL", "");
    die_if(barrier(), "barrier");
    if (me == 0 && n > 1) {
        for (size_t size : {8, 64, 512, 4096, 32768, 262144, 1048576}) {
            int reps = size >= 262144 ? 50 : 300;
            for (int op = 0; op < 2; op++) {
                std::vector<double> t;
                for (int i = 0; i < reps + 10; i++) {
                    double s = pgas_wtime();
                    if (op == 0) die_if(pgas_put(buf, local.data(), size, 1), "put");
                    else die_if(pgas_get(local.data(), buf, size, 1), "get");
                    if (i >= 10) t.push_back((pgas_wtime() - s) * 1e6);     // skip warm-up
                }
                std::string v = label + (op == 0 ? "put" : "get");
                csv(exp, v, size, "p50_us", pct(t, 0.5));
                csv(exp, v, size, "p99_us", pct(t, 0.99));
            }
        }
        // one atomic too, for P7
        std::vector<double> t;
        int64_t *w = (int64_t *)buf;
        for (int i = 0; i < 310; i++) {
            double s = pgas_wtime();
            pgas_fetch_add(w, 1, 1);
            die_if(pgas_last_error(), "fetch_add");
            if (i >= 10) t.push_back((pgas_wtime() - s) * 1e6);
        }
        csv(exp, label + "fetch_add", 8, "p50_us", pct(t, 0.5));
        csv(exp, label + "fetch_add", 8, "p99_us", pct(t, 0.99));
    }
    die_if(barrier(), "barrier");
}

static void bandwidth() {
    const size_t SIZE = 8 << 20;
    char *buf = (char *)pgas_malloc(SIZE);
    std::vector<char> local(SIZE, 3);
    die_if(barrier(), "barrier");
    if (me == 0 && n > 1) {
        die_if(pgas_put(buf, local.data(), SIZE, 1), "warm-up");
        int reps = 10;
        double s = pgas_wtime();
        for (int i = 0; i < reps; i++) die_if(pgas_put(buf, local.data(), SIZE, 1), "put");
        double secs = pgas_wtime() - s;
        csv("P3", "chunk=" + env_or("PGAS_CHUNK_SIZE", "1M"), SIZE, "MB_per_s", reps * SIZE / secs / 1e6);
    }
    die_if(barrier(), "barrier");
}

static void pipeline() {
    int64_t *buf = (int64_t *)pgas_malloc(8 * 4096);
    die_if(barrier(), "barrier");
    if (me == 0 && n > 1) {
        const int K = 3000;
        int64_t v = 1;
        double s = pgas_wtime();
        for (int i = 0; i < K; i++) die_if(pgas_put(&buf[i % 4096], &v, 8, 1), "put");
        csv("P4", "blocking", 1, "ops_per_s", K / (pgas_wtime() - s));
        s = pgas_wtime();
        for (int i = 0; i < K; i++) die_if(pgas_put_nbi(&buf[i % 4096], &v, 8, 1), "put_nbi");
        die_if(pgas_quiet(), "quiet");
        csv("P4", "nbi", atol(env_or("PGAS_MAX_INFLIGHT", "64").c_str()), "ops_per_s", K / (pgas_wtime() - s));
    }
    die_if(barrier(), "barrier");
}

// every PE runs `op` for `secs` and the totals are added up
template <class F>
static double timed_total(int64_t *slots, double secs, F op, bool active = true) {
    die_if(barrier(), "barrier");
    long count = 0;
    double s = pgas_wtime();
    while (active && pgas_wtime() - s < secs) {
        op();
        count++;
    }
    double rate = count / (pgas_wtime() - s);
    int64_t total = 0;
    gather_sum(slots, (int64_t)rate, &total);
    die_if(barrier(), "barrier");
    return (double)total;
}

static void scale() {
    int64_t *counters = (int64_t *)pgas_malloc(8);
    int64_t *slots = (int64_t *)pgas_malloc(64 * 8);
    srand(me + 1);
    double total = timed_total(slots, 2.0, [&] {
        int target = n == 1 ? 0 : (me + 1 + rand() % (n - 1)) % n;
        pgas_fetch_add(counters, 1, target);
    });
    csv("P5", "fetch_add_random", n, "total_ops_per_s", total);
}

static void hotspot() {
    int64_t *counter = (int64_t *)pgas_malloc(8);
    int64_t *slots = (int64_t *)pgas_malloc(64 * 8);
    // PE 0 owns the hot counter and only serves (its own adds would be local memory
    // ops and swamp the total). Workers are PEs 1..n-1 in both runs, all ops remote.
    bool worker = me != 0;
    double hot = timed_total(slots, 2.0, [&] { pgas_fetch_add(counter, 1, 0); }, worker);
    double spread = timed_total(slots, 2.0, [&] { pgas_fetch_add(counter, 1, (me + 1) % n); }, worker);
    csv("P6", "one_owner", n, "total_ops_per_s", hot);
    csv("P6", "spread", n, "total_ops_per_s", spread);
}

static void barriers() {
    std::vector<double> t;
    die_if(barrier(), "barrier");
    for (int i = 0; i < 510; i++) {
        double s = pgas_wtime();
        die_if(pgas_barrier_all(), "barrier");
        if (i >= 10) t.push_back((pgas_wtime() - s) * 1e6);
    }
    csv("P9", "barrier", n, "p50_us", pct(t, 0.5));
    csv("P9", "barrier", n, "p99_us", pct(t, 0.99));
}

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    me = pgas_my_pe();
    n = pgas_n_pes();
    std::string what = argc > 1 ? argv[1] : "latency";
    if (what == "latency") latency(argc > 2 ? argv[2] : "P1");
    else if (what == "bandwidth") bandwidth();
    else if (what == "pipeline") pipeline();
    else if (what == "scale") scale();
    else if (what == "hotspot") hotspot();
    else if (what == "barrier") barriers();
    else if (me == 0) fprintf(stderr, "usage: bench latency|bandwidth|pipeline|scale|hotspot|barrier\n");
    pgas_finalize();
    return 0;
}
