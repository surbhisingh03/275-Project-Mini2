// Performance experiments. Prints CSV lines "experiment,variant,x,metric,value"
// from the coordinator (PE 0), so a script can collect them.
//
//   bench latency [EXP]   P1/P2/P7: put and get, 8 B - 1 MB, median and p99 (PE 0 -> PE 1)
//   bench barrier         P9: our dissemination barrier vs a central barrier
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
                for (int i = 0; i < reps + 50; i++) {
                    double s = pgas_wtime();
                    if (op == 0) die_if(pgas_put(buf, local.data(), size, 1), "put");
                    else die_if(pgas_get(local.data(), buf, size, 1), "get");
                    if (i >= 50) t.push_back((pgas_wtime() - s) * 1e6);     // skip warm-up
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

// The textbook alternative to our dissemination barrier: everyone reports to
// PE 0 (one fetch_add each), PE 0 waits for all N, then releases everyone
// with one put per PE. 2 message delays, but PE 0 handles 2(N-1) messages.
// Built from the public API, so it is only a benchmark, not used by the library.
static void central_barrier(int64_t *count, int64_t *release, int64_t gen) {
    die_if(pgas_quiet(), "quiet");
    if (me == 0) {
        pgas_add(count, 1, 0);
        die_if(pgas_wait_until(count, PGAS_CMP_GE, gen * n), "wait");
        for (int pe = 1; pe < n; pe++) die_if(pgas_put_nbi(release, &gen, 8, pe), "release");
        die_if(pgas_quiet(), "quiet");
    } else {
        die_if(pgas_add(count, 1, 0), "arrive");
        die_if(pgas_wait_until(release, PGAS_CMP_GE, gen), "wait");
    }
}

static void barriers() {
    int64_t *count = (int64_t *)pgas_malloc(8);
    int64_t *release = (int64_t *)pgas_malloc(8);
    std::vector<double> t, c;
    die_if(barrier(), "barrier");
    for (int i = 0; i < 510; i++) {
        double s = pgas_wtime();
        die_if(pgas_barrier_all(), "barrier");
        if (i >= 10) t.push_back((pgas_wtime() - s) * 1e6);
    }
    die_if(barrier(), "barrier");
    for (int i = 0; i < 510; i++) {
        double s = pgas_wtime();
        central_barrier(count, release, i + 1);
        if (i >= 10) c.push_back((pgas_wtime() - s) * 1e6);
    }
    die_if(barrier(), "barrier");
    csv("P9", "dissemination", n, "p50_us", pct(t, 0.5));
    csv("P9", "dissemination", n, "p99_us", pct(t, 0.99));
    csv("P9", "central", n, "p50_us", pct(c, 0.5));
    csv("P9", "central", n, "p99_us", pct(c, 0.99));
}

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    me = pgas_my_pe();
    n = pgas_n_pes();
    std::string what = argc > 1 ? argv[1] : "latency";
    if (what == "latency") latency(argc > 2 ? argv[2] : "P1");
    else if (what == "barrier") barriers();
    else if (me == 0) fprintf(stderr, "usage: bench latency|barrier\n");
    pgas_finalize();
    return 0;
}
