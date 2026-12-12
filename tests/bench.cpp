// Benchmarks, prints CSV:  test,pes,bytes,run,value,unit
//   ./scripts/pgasrun -n 2 ./build/bench > results.csv
#include "pgas.h"

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

const int RUNS = 5;
int me, np;

void row(const char *test, int bytes, int run, double value, const char *unit) {
    printf("%s,%d,%d,%d,%.3f,%s\n", test, np, bytes, run, value, unit);
}

// prints p50 and p99 of a list of times in seconds
void latency_row(const char *name, int bytes, int run, std::vector<double> &t) {
    std::sort(t.begin(), t.end());
    char label[64];
    snprintf(label, sizeof label, "%s_p50", name);
    row(label, bytes, run, t[t.size() / 2] * 1e6, "us");
    snprintf(label, sizeof label, "%s_p99", name);
    row(label, bytes, run, t[t.size() * 99 / 100] * 1e6, "us");
}

int main() {
    if (pgas_init() != PGAS_OK) return 1;
    me = pgas_my_pe();
    np = pgas_n_pes();
    if (np < 2) {
        fprintf(stderr, "bench needs 2 or more PEs\n");
        return 1;
    }
    if (me == 0) printf("test,pes,bytes,run,value,unit\n");

    const int MAX = 1 << 20;
    char *buf = (char *)pgas_malloc(MAX);
    int64_t *cell = (int64_t *)pgas_malloc(8);
    int64_t *lock = (int64_t *)pgas_malloc(8);
    std::vector<char> local(MAX, 1);

    // warm up
    if (me == 0)
        for (int i = 0; i < 500; i++) {
            pgas_put(buf, local.data(), 8, 1);
            pgas_quiet();
        }
    pgas_barrier_all();

    for (int run = 0; run < RUNS; run++) {
        // latency and throughput, PE 0 -> PE 1 while the others sit in the barrier
        if (me == 0) {
            for (int size : {8, 64, 512, 4096, 32768, 262144, 1048576}) {
                int iters = size > 100000 ? 100 : 1000;
                std::vector<double> put, get, at;
                for (int i = 0; i < iters; i++) {
                    double t = pgas_wtime();
                    pgas_put(buf, local.data(), size, 1);
                    pgas_quiet();
                    put.push_back(pgas_wtime() - t);

                    t = pgas_wtime();
                    pgas_get(local.data(), buf, size, 1);
                    get.push_back(pgas_wtime() - t);

                    t = pgas_wtime();
                    pgas_int64_fetch_add(cell, 1, 1);
                    at.push_back(pgas_wtime() - t);
                }
                latency_row("put", size, run, put);
                latency_row("get", size, run, get);
                if (size == 8) latency_row("atomic", 8, run, at);
            }

            // 1 MB puts
            double t = pgas_wtime();
            for (int i = 0; i < 100; i++) pgas_put(buf, local.data(), MAX, 1);
            pgas_quiet();
            row("put_bandwidth", MAX, run, 100.0 * MAX / 1e6 / (pgas_wtime() - t), "MB/s");

            // small puts: quiet after every one vs one quiet at the end
            t = pgas_wtime();
            for (int i = 0; i < 5000; i++) {
                pgas_put(buf, local.data(), 8, 1);
                pgas_quiet();
            }
            row("put_quiet_each", 8, run, 5000 / (pgas_wtime() - t), "ops/s");
            t = pgas_wtime();
            for (int i = 0; i < 5000; i++) pgas_put_nbi(buf, local.data(), 8, 1);
            pgas_quiet();
            row("put_quiet_once", 8, run, 5000 / (pgas_wtime() - t), "ops/s");
            fflush(stdout);
        }
        pgas_barrier_all();

        double t = pgas_wtime();
        for (int i = 0; i < 1000; i++) pgas_barrier_all();
        if (me == 0) row("barrier", 0, run, (pgas_wtime() - t) * 1e6 / 1000, "us");

        // everybody hits the same counter, then the same lock
        pgas_barrier_all();
        t = pgas_wtime();
        for (int i = 0; i < 2000; i++) pgas_int64_fetch_add(cell, 1, 0);
        pgas_barrier_all();
        if (me == 0) row("contended_add", 8, run, 2000.0 * np / (pgas_wtime() - t), "ops/s");

        t = pgas_wtime();
        for (int i = 0; i < 200; i++) {
            pgas_set_lock(lock);
            pgas_clear_lock(lock);
        }
        pgas_barrier_all();
        if (me == 0) row("contended_lock", 8, run, 200.0 * np / (pgas_wtime() - t), "ops/s");
    }
    pgas_finalize();
    return 0;
}
