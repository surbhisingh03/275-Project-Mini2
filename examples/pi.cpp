/*
 * Each PE integrates a slice of 4/(1+x^2) on [0, 1]. The integral is pi.
 * The only communication is one allreduce. This is the "is PGAS worth it
 * for a service?" case: a collective over plain local numbers.
 */
#include "pgas.h"

#include <cstdio>

int main() {
    if (pgas_init() != PGAS_OK) {
        std::fprintf(stderr, "init failed\n");
        return 1;
    }
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    const long steps = 2000000;
    double sum = 0.0;
    for (long i = me; i < steps; i += np) {
        double x = (i + 0.5) / (double)steps;
        sum += 4.0 / (1.0 + x * x);
    }
    sum /= (double)steps;
    double pi = 0.0;
    if (pgas_double_sum_to_all(&pi, &sum, 1) != PGAS_OK) return 1;
    if (me == 0) {
        double err = pi - 3.141592653589793;
        if (err < 0) err = -err;
        std::printf("pi ≈ %.12f   steps=%ld  pes=%d  abs_error=%.3e\n", pi, steps, np, err);
    }
    pgas_finalize();
    return 0;
}
