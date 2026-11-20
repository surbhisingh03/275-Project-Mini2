#include "pgas.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

static void sync_all() {
    if (pgas_barrier_all() != PGAS_OK) {
        std::fprintf(stderr, "barrier failed\n");
        std::exit(1);
    }
}

int main() {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    if (np < 2) {
        if (me == 0) std::fprintf(stderr, "bench needs at least 2 PEs\n");
        pgas_finalize();
        return 1;
    }

    auto *cell = (int *)pgas_malloc(sizeof(int));
    const int lat_n = 400;
    sync_all();
    double lat_us = 0;
    if (me == 0) {
        double t0 = pgas_wtime();
        for (int i = 0; i < lat_n; i++) {
            int v = i;
            if (pgas_put(cell, &v, sizeof v, 1) != PGAS_OK || pgas_quiet() != PGAS_OK) return 1;
        }
        lat_us = (pgas_wtime() - t0) * 1e6 / lat_n;
    }
    sync_all();

    const size_t bytes = 1u << 20;
    auto *big = (uint8_t *)pgas_malloc(bytes);
    std::vector<uint8_t> src(bytes, 1);
    const int bw_n = 20;
    sync_all();
    double mb_s = 0;
    if (me == 0) {
        double t0 = pgas_wtime();
        for (int i = 0; i < bw_n; i++) {
            if (pgas_put(big, src.data(), bytes, 1) != PGAS_OK || pgas_quiet() != PGAS_OK) return 1;
        }
        double secs = pgas_wtime() - t0;
        mb_s = (bw_n * (double)bytes) / secs / 1e6;
    }
    sync_all();

    const int bar_n = 200;
    sync_all();
    double t0 = pgas_wtime();
    for (int i = 0; i < bar_n; i++) sync_all();
    double bar_us = (pgas_wtime() - t0) * 1e6 / bar_n;

    const int red_n = 200;
    sync_all();
    t0 = pgas_wtime();
    for (int i = 0; i < red_n; i++) {
        int64_t v = me, s = 0;
        if (pgas_int64_sum_to_all(&s, &v, 1) != PGAS_OK) return 1;
    }
    double red_us = (pgas_wtime() - t0) * 1e6 / red_n;

    if (me == 0) {
        std::printf("pes %d\n", np);
        std::printf("put_ack_latency_us %.2f\n", lat_us);
        std::printf("put_1MiB_MBps %.2f\n", mb_s);
        std::printf("barrier_us %.2f\n", bar_us);
        std::printf("allreduce_1xi64_us %.2f\n", red_us);
        std::fflush(stdout);
    }
    pgas_free(big);
    pgas_free(cell);
    pgas_finalize();
    return 0;
}
