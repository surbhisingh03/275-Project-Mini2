// The symmetric heap. Every PE makes the same malloc/free calls in the same
// order, and the allocator is deterministic, so the offsets come out the same.
#include "internal.h"

#include <stdio.h>
#include <string.h>

const size_t ALIGN = 64;

static std::map<uint64_t, uint64_t> blocks;     // offset -> size of used blocks
static uint64_t history = 7;                    // hash of all malloc/free calls

// compare our call history with the other PEs. also acts as a barrier
static int check_same(uint64_t h) {
    std::vector<std::vector<char>> all;
    int err = exchange(&h, sizeof h, all);
    if (err) return err;
    for (auto &v : all) {
        if (memcmp(v.data(), &h, sizeof h) != 0) {
            fprintf(stderr, "pgas PE %d: malloc/free calls are not the same on all PEs\n", g.me);
            return PGAS_ERR_MISMATCH;
        }
    }
    history = h;
    return PGAS_OK;
}

extern "C" void *pgas_malloc(size_t size) {
    if (!g.ready) {
        set_error(PGAS_ERR_STATE);
        return NULL;
    }
    // rounding up would overflow for a huge size, so cap it first. it still
    // goes through check_same because the other PEs are waiting for us there
    size_t want = size > g.heap_size ? g.heap_size + 1 : size;
    size_t need = (want + ALIGN - 1) / ALIGN * ALIGN;

    // first fit: look for a gap between the used blocks
    uint64_t pos = 0;
    for (auto &b : blocks) {
        if (b.first - pos >= need) break;
        pos = b.first + b.second;
    }
    bool fits = pos + need <= g.heap_size;
    if (fits) {
        memset(g.heap + pos, 0, need);
        if (g.rep_mode) replica_clear(pos, need);
    }

    int err = check_same(history * 31 + size);
    if (!err && !fits) {
        fprintf(stderr, "pgas_malloc: heap is full, raise PGAS_HEAP_SIZE\n");
        err = PGAS_ERR_NOMEM;
    }
    set_error(err);
    if (err || size == 0) return NULL;
    blocks[pos] = need;
    if (tracing())
        trace("pgas_malloc(%zu) -> offset %llu. Every PE got the same offset (checked: all made the same calls)", size,
              (unsigned long long)pos);
    if (pos + need > g.heap_hw) g.heap_hw = pos + need;     // how much a full copy has to send
    return g.heap + pos;
}

extern "C" int pgas_free(void *ptr) {
    if (!g.ready) return set_error(PGAS_ERR_STATE);
    if (!ptr) return set_error(PGAS_OK);
    uint64_t off = pgas_local_offset(ptr);
    if (!blocks.count(off)) return set_error(PGAS_ERR_ARG);

    // make sure nobody is still writing to it
    int err = pgas_barrier_all();
    if (!err) err = check_same(history * 31 + off + 1);
    if (!err) blocks.erase(off);
    if (tracing() && !err) trace("pgas_free(offset %llu) on every PE", (unsigned long long)off);
    return set_error(err);
}

extern "C" uint64_t pgas_local_offset(const void *ptr) {
    const char *p = (const char *)ptr;
    if (!g.ready || p < g.heap || p >= g.heap + g.heap_size) return (uint64_t)-1;
    return p - g.heap;
}

extern "C" int pgas_addr_is_symmetric(const void *addr, size_t nbytes) {
    uint64_t off = pgas_local_offset(addr);
    return off != (uint64_t)-1 && nbytes <= g.heap_size - off;
}
