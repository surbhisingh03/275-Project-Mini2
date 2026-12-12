// Key-value table spread over the PEs. hash(key) picks the owner, so every
// read or write is one hop and there is no cache server.
#include "pgas.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const int SLOTS = 4096;     // per PE
const int LOCKS = 64;

struct Entry {
    int64_t key;            // 0 = empty
    char value[56];
};

Entry *table_;
int64_t *locks;             // each one is 64 bytes apart, see kv_put

int owner(int64_t key) { return (key * 2654435761u >> 8) % pgas_n_pes(); }
int first_slot(int64_t key) { return (key * 40503u) % SLOTS; }

bool kv_put(int64_t key, const char *value) {
    int pe = owner(key);
    int64_t *lock = &locks[key % LOCKS * 8];
    // two keys can land on the same slots, so claim a slot with cswap first
    for (int i = 0; i < SLOTS; i++) {
        Entry *e = &table_[(first_slot(key) + i) % SLOTS];
        int64_t old = pgas_int64_cswap(&e->key, 0, key, pe);
        if (old != 0 && old != key) continue;
        if (pgas_set_lock(lock) != PGAS_OK) return false;
        char v[56] = {0};
        strncpy(v, value, sizeof v - 1);
        pgas_put(e->value, v, sizeof v, pe);
        return pgas_clear_lock(lock) == PGAS_OK;
    }
    return false;   // full
}

bool kv_get(int64_t key, char *value) {
    int pe = owner(key);
    for (int i = 0; i < SLOTS; i++) {
        Entry e;
        pgas_get(&e, &table_[(first_slot(key) + i) % SLOTS], sizeof e, pe);
        if (e.key == 0) return false;
        if (e.key == key) {
            memcpy(value, e.value, sizeof e.value);
            return true;
        }
    }
    return false;
}

int main() {
    if (pgas_init() != PGAS_OK) return 1;
    int me = pgas_my_pe(), np = pgas_n_pes();
    table_ = (Entry *)pgas_malloc(SLOTS * sizeof(Entry));
    locks = (int64_t *)pgas_malloc(LOCKS * 64);

    const int N = 1000;     // keys per PE
    char v[56], want[56];
    int bad = 0;

    pgas_barrier_all();
    double t = pgas_wtime();
    for (int i = 0; i < N; i++) {
        int64_t key = 1 + me * N + i;
        snprintf(v, sizeof v, "value-%lld", (long long)key);
        if (!kv_put(key, v)) bad++;
    }
    pgas_barrier_all();
    double put_time = pgas_wtime() - t;

    // read what the next PE wrote
    t = pgas_wtime();
    for (int i = 0; i < N; i++) {
        int64_t key = 1 + (me + 1) % np * N + i;
        snprintf(want, sizeof want, "value-%lld", (long long)key);
        if (!kv_get(key, v) || strcmp(v, want) != 0) bad++;
    }
    pgas_barrier_all();
    double get_time = pgas_wtime() - t;

    int64_t mine = bad, total = 0;
    pgas_int64_sum_to_all(&total, &mine, 1);
    if (me == 0) {
        printf("kvtable: %d keys, %lld errors\n", N * np, (long long)total);
        printf("kvtable,%d,put,%.0f,ops/s\n", np, N * np / put_time);
        printf("kvtable,%d,get,%.0f,ops/s\n", np, N * np / get_time);
    }
    pgas_finalize();
    return total ? 1 : 0;
}
