// 1D heat diffusion. Each PE has a piece of the rod and puts its edge cells
// into its neighbours every step.
//   heat CELLS STEPS [weak]
// Normally CELLS is for the whole rod (strong scaling). With "weak" it's the
// number of cells per PE.
#include "pgas.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utility>
#include <vector>

// the same thing on one process, to check the answer
double serial_sum(long cells, int steps) {
    std::vector<double> a(cells + 2, 0.0), b(cells + 2, 0.0);
    a[0] = b[0] = 100;
    for (int s = 0; s < steps; s++) {
        for (long i = 1; i <= cells; i++) b[i] = a[i] + 0.25 * (a[i - 1] - 2 * a[i] + a[i + 1]);
        a.swap(b);
    }
    double sum = 0;
    for (long i = 1; i <= cells; i++) sum += a[i];
    return sum;
}

int main(int argc, char **argv) {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe(), np = pgas_n_pes();
    long cells = argc > 1 ? atol(argv[1]) : 400000;
    int steps = argc > 2 ? atoi(argv[2]) : 500;
    bool weak = argc > 3 && strcmp(argv[3], "weak") == 0;

    long n = weak ? cells : cells / np;     // cells on this PE
    // 0 and n+1 are the ghost cells
    double *a = (double *)pgas_malloc((n + 2) * sizeof(double));
    double *b = (double *)pgas_malloc((n + 2) * sizeof(double));
    if (!a || !b) return 1;
    if (me == 0) a[0] = b[0] = 100;         // hot end of the rod

    pgas_barrier_all();
    double t = pgas_wtime();
    for (int s = 0; s < steps; s++) {
        if (me > 0) pgas_put(&a[n + 1], &a[1], 8, me - 1);
        if (me < np - 1) pgas_put(&a[0], &a[n], 8, me + 1);
        if (pgas_barrier_all() != PGAS_OK) return 1;
        for (long i = 1; i <= n; i++) b[i] = a[i] + 0.25 * (a[i - 1] - 2 * a[i] + a[i + 1]);
        std::swap(a, b);
    }
    t = pgas_wtime() - t;

    double sum = 0, total = 0;
    for (long i = 1; i <= n; i++) sum += a[i];
    pgas_double_sum_to_all(&total, &sum, 1);

    int ok = 1;
    if (me == 0) {
        double expect = serial_sum(n * np, steps);
        ok = fabs(total - expect) < 1e-6;
        printf("heat: total heat %.6f, serial %.6f %s\n", total, expect, ok ? "ok" : "WRONG");
        printf("heat_%s,%d,%ld,%d,%.4f,s\n", weak ? "weak" : "strong", np, n * np, steps, t);
    }
    pgas_finalize();
    return ok ? 0 : 1;
}
