// F1-F3 "done when" checks:
//   every PE prints its rank and the PE count (F1)
//   pgas_malloc gives the same offsets on every PE (F2)
//   random sizes from 1 B to 8 MB round-trip with matching checksums (F3),
//   with blocking put, with put_nbi + quiet, and to our own PE
#include "common.h"

static uint64_t checksum(const char *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)p[i]) * 1099511628211ull;
    return h;
}

int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    int me = pgas_my_pe(), n = pgas_n_pes();
    say("I am PE %d of %d", me, n);

    // F2: same offsets everywhere
    size_t sizes[] = {1, 8, 100, 4096, 12345};
    std::vector<char *> blocks;
    for (size_t s : sizes) blocks.push_back((char *)pgas_malloc(s));
    int64_t *offsets = (int64_t *)pgas_malloc(64 * 5 * 8);
    const size_t MAX = 8 << 20;
    char *buf = (char *)pgas_malloc(MAX);
    die_if(barrier(), "barrier");
    int64_t mine[5];
    for (int i = 0; i < 5; i++) mine[i] = blocks[i] - (char *)offsets + 1000000;     // relative, same on all PEs
    die_if(pgas_put(&offsets[me * 5], mine, sizeof mine, 0), "put offsets");
    die_if(barrier(), "barrier");
    int bad = 0;
    if (me == 0) {
        for (int pe = 1; pe < n; pe++)
            if (memcmp(&offsets[pe * 5], &offsets[0], sizeof mine)) bad++;
        say(bad ? "FAIL: offsets differ between PEs" : "PASS: pgas_malloc gave identical offsets on all %d PEs", n);
    }

    // F3: random sizes round trip, to the next PE and to ourselves
    srand(42 + me);
    std::vector<char> out(MAX), back(MAX);
    int target = (me + 1) % n, rounds = 0, mismatches = 0;
    size_t test_sizes[] = {1, 7, 8, 9, 1000, 4096, 65536, 1 << 20, (1 << 20) + 3, 3 << 20, MAX};
    for (size_t sz : test_sizes) {
        for (int mode = 0; mode < 3; mode++) {      // 0 blocking, 1 nbi + quiet, 2 to ourselves
            for (size_t i = 0; i < sz; i++) out[i] = (char)rand();
            int pe = mode == 2 ? me : target;
            die_if(barrier(), "barrier");           // nobody else writes our buf meanwhile
            if (mode == 1) {
                die_if(pgas_put_nbi(buf, out.data(), sz, pe), "put_nbi");
                die_if(pgas_quiet(), "quiet");
            } else {
                die_if(pgas_put(buf, out.data(), sz, pe), "put");
            }
            die_if(pgas_get(back.data(), buf, sz, pe), "get");
            rounds++;
            if (checksum(out.data(), sz) != checksum(back.data(), sz)) {
                mismatches++;
                say("MISMATCH: %zu bytes, mode %d", sz, mode);
            }
            die_if(barrier(), "barrier");
        }
    }
    say("%s: %d round trips from 1 B to 8 MB (blocking, nbi+quiet, local), %d checksum mismatches",
        mismatches ? "FAIL" : "PASS", rounds, mismatches);
    die_if(barrier(), "barrier");
    pgas_finalize();
    return mismatches || bad ? 1 : 0;
}
