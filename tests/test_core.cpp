#include "pgas.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static void fail(const char *msg) {
    std::fprintf(stderr, "FAIL pe %d: %s\n", pgas_my_pe(), msg);
    std::exit(1);
}

static void expect(bool cond, const char *msg) {
    if (!cond) fail(msg);
}

static void section(const char *name) {
    if (pgas_barrier_all() != PGAS_OK) fail("barrier before section");
    if (pgas_my_pe() == 0) {
        std::printf("== %s\n", name);
        std::fflush(stdout);
    }
    if (pgas_barrier_all() != PGAS_OK) fail("barrier after section banner");
}

static void test_identity() {
    section("identity");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    expect(me >= 0 && me < np, "rank out of range");
    expect(std::string(pgas_version()).find("pgas") != std::string::npos, "version");
}

static void test_malloc_symmetry() {
    section("symmetric malloc");
    void *p = pgas_malloc(100);
    expect(p != nullptr, "malloc");
    expect(((uintptr_t)p % 64) == 0, "alignment");
    expect(pgas_addr_is_symmetric(p, 64) == 1, "range check");
    int64_t off = (int64_t)pgas_local_offset(p);
    int64_t mn = 0, mx = 0;
    expect(pgas_int64_min_to_all(&mn, &off, 1) == PGAS_OK, "min offset");
    expect(pgas_int64_max_to_all(&mx, &off, 1) == PGAS_OK, "max offset");
    expect(mn == mx && mn == off, "offsets diverged");
    expect(pgas_malloc(0) == nullptr, "zero-size malloc");
    expect(pgas_free(p) == PGAS_OK, "free");
}

static void test_bad_args() {
    section("argument checks");
    int np = pgas_n_pes();
    int me = pgas_my_pe();
    int *slot = (int *)pgas_malloc(sizeof(int));
    int x = 1, y = 0;
    int stack = 0;
    expect(pgas_put(slot, &x, sizeof x, np) == PGAS_ERR_PE, "put bad pe");
    expect(pgas_put(slot, &x, sizeof x, -1) == PGAS_ERR_PE, "put negative pe");
    expect(pgas_get(&y, slot, sizeof y, np) == PGAS_ERR_PE, "get bad pe");
    expect(pgas_put(&stack, &x, sizeof x, me) == PGAS_ERR_RANGE, "put non-symmetric");
    expect(pgas_put(slot, nullptr, sizeof x, me) == PGAS_ERR_ARG, "put null source");
    expect(pgas_put(slot, &x, 0, me) == PGAS_OK, "empty put");
    expect(pgas_free(slot) == PGAS_OK, "free slot");
}

static void test_self_and_sizes() {
    section("self put/get and sizes");
    int me = pgas_my_pe();
    const size_t sizes[] = {1, 7, 8, 9, 127, 4096, 100000};
    for (size_t n : sizes) {
        auto *buf = (uint8_t *)pgas_malloc(n);
        std::vector<uint8_t> src(n), got(n, 0);
        for (size_t i = 0; i < n; i++) src[i] = (uint8_t)(i * 31 + n);
        expect(pgas_put(buf, src.data(), n, me) == PGAS_OK, "self put");
        expect(std::memcmp(buf, src.data(), n) == 0, "self put visible");
        expect(pgas_get(got.data(), buf, n, me) == PGAS_OK, "self get");
        expect(got == src, "self get bytes");
        expect(pgas_free(buf) == PGAS_OK, "free buf");
    }
}

static void test_remote_roundtrip() {
    section("remote put/get");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    const size_t n = 10000;
    auto *buf = (uint8_t *)pgas_malloc(n);
    if (np == 1) {
        expect(pgas_free(buf) == PGAS_OK, "free");
        return;
    }
    int peer = (me + 1) % np;
    std::vector<uint8_t> src(n), got(n, 0);
    for (size_t i = 0; i < n; i++) src[i] = (uint8_t)(me + i * 3);
    expect(pgas_put(buf, src.data(), n, peer) == PGAS_OK, "remote put");
    expect(pgas_quiet() == PGAS_OK, "quiet");
    expect(pgas_get(got.data(), buf, n, peer) == PGAS_OK, "remote get");
    expect(got == src, "remote bytes");
    if (pgas_barrier_all() != PGAS_OK) fail("barrier");
    expect(pgas_free(buf) == PGAS_OK, "free");
}

static void test_onesided_matrix() {
    section("one-sided matrix");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    const size_t chunk = 4096;
    auto *region = (uint8_t *)pgas_malloc(chunk * (size_t)np);
    std::vector<uint8_t> mine(chunk);
    for (size_t i = 0; i < chunk; i++) mine[i] = (uint8_t)(me * 17 + i);
    for (int pe = 0; pe < np; pe++) {
        expect(pgas_put(region + (size_t)me * chunk, mine.data(), chunk, pe) == PGAS_OK, "matrix put");
    }
    expect(pgas_quiet() == PGAS_OK, "matrix quiet");
    if (pgas_barrier_all() != PGAS_OK) fail("matrix barrier");
    /* No get. Peers wrote our heap. The application never received a message. */
    for (int pe = 0; pe < np; pe++) {
        const uint8_t *row = region + (size_t)pe * chunk;
        for (size_t i = 0; i < chunk; i++) {
            if (row[i] != (uint8_t)(pe * 17 + i)) fail("matrix byte mismatch");
        }
    }
    expect(pgas_free(region) == PGAS_OK, "free region");
}

static void test_flag_coherence() {
    section("flag coherence");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    const size_t n = 1024;
    auto *data = (uint8_t *)pgas_malloc(n);
    auto *flag = (int64_t *)pgas_malloc(sizeof(int64_t));
    if (np == 1) {
        std::memset(data, 0x5a, n);
        pgas_int64_store(flag, 1);
        expect(pgas_int64_load(flag) == 1, "local flag");
        expect(data[0] == 0x5a && data[n - 1] == 0x5a, "local payload");
    } else if (me == 0) {
        std::vector<uint8_t> src(n, 0x5a);
        for (int pe = 1; pe < np; pe++) {
            expect(pgas_put(data, src.data(), n, pe) == PGAS_OK, "payload put");
            expect(pgas_fence() == PGAS_OK, "fence");
            pgas_int64_set(flag, 1, pe);
        }
        expect(pgas_quiet() == PGAS_OK, "flag quiet");
    } else {
        auto start = std::chrono::steady_clock::now();
        while (pgas_int64_load(flag) == 0) {
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) {
                fail("timed out waiting for one-sided flag");
            }
            std::this_thread::yield();
        }
        for (size_t i = 0; i < n; i++) {
            if (data[i] != 0x5a) fail("flag became visible before payload");
        }
    }
    if (pgas_barrier_all() != PGAS_OK) fail("coherence barrier");
    expect(pgas_free(flag) == PGAS_OK, "free flag");
    expect(pgas_free(data) == PGAS_OK, "free data");
}

static void test_atomics() {
    section("atomics");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    auto *counter = (int64_t *)pgas_malloc(sizeof(int64_t));
    const int iters = 200;
    for (int i = 0; i < iters; i++) pgas_int64_fetch_add(counter, 1, 0);
    if (pgas_barrier_all() != PGAS_OK) fail("atomic barrier");
    if (me == 0) {
        int64_t v = pgas_int64_load(counter);
        expect(v == (int64_t)iters * np, "fetch-add total");
    }
    expect(pgas_free(counter) == PGAS_OK, "free counter");

    auto *word = (int64_t *)pgas_malloc(sizeof(int64_t));
    int64_t old = pgas_int64_cswap(word, 0, me + 1, 0);
    int64_t wins = (old == 0) ? 1 : 0;
    int64_t total = 0;
    expect(pgas_int64_sum_to_all(&total, &wins, 1) == PGAS_OK, "winner sum");
    expect(total == 1, "exactly one cswap winner");
    if (pgas_barrier_all() != PGAS_OK) fail("cswap barrier");
    int64_t seen = pgas_int64_fetch(word, 0);
    expect(seen >= 1 && seen <= np, "winner value");
    if (old == 0) expect(seen == me + 1, "winner kept its value");
    expect(pgas_free(word) == PGAS_OK, "free word");
}

static void test_broadcast() {
    section("broadcast");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    const size_t nbyte = 1000;
    auto *buf = (uint8_t *)pgas_malloc(nbyte);
    for (int root = 0; root < np; root++) {
        if (me == root) {
            for (size_t i = 0; i < nbyte; i++) buf[i] = (uint8_t)(root * 17 + i);
        } else {
            std::memset(buf, 0, nbyte);
        }
        if (pgas_barrier_all() != PGAS_OK) fail("pre broadcast barrier");
        expect(pgas_broadcast(buf, buf, nbyte, root) == PGAS_OK, "broadcast");
        for (size_t i = 0; i < nbyte; i++) {
            if (buf[i] != (uint8_t)(root * 17 + i)) fail("broadcast bytes");
        }
    }
    expect(pgas_free(buf) == PGAS_OK, "free broadcast buf");
}

static void test_reductions() {
    section("reductions");
    int me = pgas_my_pe();
    int np = pgas_n_pes();
    int64_t val = me + 1;
    int64_t sum = 0, mn = 0, mx = 0;
    expect(pgas_int64_sum_to_all(&sum, &val, 1) == PGAS_OK, "sum");
    expect(pgas_int64_min_to_all(&mn, &val, 1) == PGAS_OK, "min");
    expect(pgas_int64_max_to_all(&mx, &val, 1) == PGAS_OK, "max");
    expect(sum == (int64_t)np * (np + 1) / 2, "sum value");
    expect(mn == 1, "min value");
    expect(mx == np, "max value");

    int64_t src[4] = {me, me + 1, me + 2, me + 3};
    int64_t dst[4] = {0, 0, 0, 0};
    expect(pgas_int64_sum_to_all(dst, src, 4) == PGAS_OK, "vector sum");
    int64_t tri = (int64_t)(np - 1) * np / 2;
    for (int i = 0; i < 4; i++) {
        int64_t expect_i = tri + (int64_t)i * np;
        if (dst[i] != expect_i) fail("vector sum element");
    }

    double part = (me + 1) * 1.5;
    double total = 0;
    expect(pgas_double_sum_to_all(&total, &part, 1) == PGAS_OK, "double sum");
    double want = 0;
    for (int i = 0; i < np; i++) want += (i + 1) * 1.5;
    double err = total - want;
    if (err < 0) err = -err;
    expect(err < 1e-9, "double sum value");
}

static void test_free() {
    section("free and reuse");
    void *a = pgas_malloc(128);
    void *b = pgas_malloc(256);
    expect(a && b, "two allocs");
    expect(pgas_free(a) == PGAS_OK, "free a");
    void *c = pgas_malloc(100);
    expect(c == a, "hole is reused");
    expect(pgas_free(nullptr) == PGAS_OK, "free null");
    expect(pgas_free(b) == PGAS_OK, "free b");
    expect(pgas_free(b) == PGAS_ERR_ARG, "double free");
    expect(pgas_free(c) == PGAS_OK, "free c");
    expect(pgas_malloc((size_t)-1) == nullptr, "huge malloc");
    expect(pgas_last_error() == PGAS_ERR_NOMEM, "huge malloc error");
}

int main() {
    if (pgas_init() != PGAS_OK) {
        std::fprintf(stderr, "init failed\n");
        return 1;
    }
    test_identity();
    test_malloc_symmetry();
    test_bad_args();
    test_self_and_sizes();
    test_remote_roundtrip();
    test_onesided_matrix();
    test_flag_coherence();
    test_atomics();
    test_broadcast();
    test_reductions();
    test_free();
    pgas_stats_t st;
    pgas_get_stats(&st);
    if (pgas_barrier_all() != PGAS_OK) fail("final barrier");
    std::printf("pe %d/%d PASS  puts=%llu gets=%llu atomics=%llu barriers=%llu\n", pgas_my_pe(),
                pgas_n_pes(), (unsigned long long)st.puts, (unsigned long long)st.gets,
                (unsigned long long)st.atomics, (unsigned long long)st.barriers);
    std::fflush(stdout);
    if (pgas_finalize() != PGAS_OK) fail("finalize");
    return 0;
}
