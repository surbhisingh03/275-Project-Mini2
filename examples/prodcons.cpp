/*
 * PE 0 writes a record into every other PE's heap, then sets a flag.
 * Consumers never call get, recv, or broadcast. They spin on the flag
 * and then read the bytes that the progress thread already deposited.
 *
 * That is the assignment's one-sided question, in one file.
 */
#include "pgas.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

enum { N = 48 };

struct Record {
    int64_t checksum;
    char text[N];
};

static int64_t sum_bytes(const char *s, int n) {
    int64_t c = 0;
    for (int i = 0; i < n; i++) c += (unsigned char)s[i];
    return c;
}

int main() {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    auto *rec = (Record *)pgas_malloc(sizeof(Record));
    auto *flag = (int64_t *)pgas_malloc(sizeof(int64_t));

    const char *text = "one-sided put landed without a receive";
    if (np == 1) {
        std::snprintf(rec->text, N, "%s", text);
        rec->checksum = sum_bytes(rec->text, N);
        pgas_int64_store(flag, 1);
    } else if (me == 0) {
        Record local;
        std::memset(&local, 0, sizeof local);
        std::snprintf(local.text, N, "%s", text);
        local.checksum = sum_bytes(local.text, N);
        for (int pe = 1; pe < np; pe++) {
            if (pgas_put(rec, &local, sizeof local, pe) != PGAS_OK) return 1;
            if (pgas_fence() != PGAS_OK) return 1;
            pgas_int64_set(flag, 1, pe);
        }
        pgas_quiet();
        std::printf("pe 0 published the record to %d peer(s)\n", np - 1);
    } else {
        // spin on our own memory until PE 0's put of the flag lands in it
        if (pgas_int64_wait_until(flag, PGAS_NE, 0) != PGAS_OK) return 1;
        int64_t got = sum_bytes(rec->text, N);
        if (got != rec->checksum) {
            std::fprintf(stderr, "pe %d saw the flag before a consistent record\n", me);
            return 1;
        }
        std::printf("pe %d read \"%s\" (checksum %lld) with no receive call\n", me, rec->text,
                    (long long)rec->checksum);
    }
    pgas_barrier_all();
    pgas_free(flag);
    pgas_free(rec);
    pgas_finalize();
    return 0;
}
