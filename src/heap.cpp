// F2: the symmetric heap. A bump allocator with 8-byte alignment: every PE
// makes the same calls in the same order, so every PE gets the same offsets
// without sending anything. Each PE hashes its call sequence; the hashes are
// compared at the next barrier (PGAS_ERR_HEAP_MISMATCH).
#include "internal.h"

#include <string.h>

static uint64_t top = 0;                            // next free offset
static std::map<uint64_t, uint64_t> blocks;         // offset -> size

static void remember(uint64_t v) {
    std::lock_guard<std::mutex> lk(g.mu);
    g.heap_hash = (g.heap_hash ^ v) * 1099511628211ull;
}

extern "C" void *pgas_malloc(size_t size) {
    if (!g.ready) {
        fail(PGAS_ERR_NOT_INIT, "pgas_malloc: pgas_init has not been called");
        return NULL;
    }
    remember(size * 2 + 1);
    if (size == 0) return NULL;
    uint64_t need = (size + 7) / 8 * 8;
    if (size > g.heap_size || need > g.heap_size - top) {
        fail(PGAS_ERR_HEAP_FULL, "pgas_malloc(%zu): only %llu of %zu MB left in the symmetric heap", size,
             (unsigned long long)(g.heap_size - top), g.heap_size >> 20);
        return NULL;
    }
    uint64_t off = top;
    top += need;
    blocks[off] = need;
    memset(g.heap + off, 0, need);      // may be reused after a free
    memory_clear(off, need);
    if (top > g.heap_hw) g.heap_hw = top;
    if (tracing())
        trace("pgas_malloc(%zu) -> offset %llu. Every PE gets this same offset with no messages (checked at the next "
              "barrier)", size, (unsigned long long)off);
    set_error(PGAS_OK);
    return g.heap + off;
}

// A bump allocator can only give back the last block; others stay reserved.
extern "C" int pgas_free(void *ptr) {
    if (!g.ready) return fail(PGAS_ERR_NOT_INIT, "pgas_free: pgas_init has not been called");
    if (!ptr) return set_error(PGAS_OK);
    char *p = (char *)ptr;
    if (p < g.heap || p >= g.heap + g.heap_size)
        return fail(PGAS_ERR_NOT_SYMMETRIC, "pgas_free: %p is not in the symmetric heap", ptr);
    uint64_t off = p - g.heap;
    auto it = blocks.find(off);
    if (it == blocks.end()) return fail(PGAS_ERR_ARG, "pgas_free: offset %llu is not the start of a block", (unsigned long long)off);
    remember(off * 2);
    if (off + it->second == top) top = off;
    blocks.erase(it);
    if (tracing()) trace("pgas_free(offset %llu)", (unsigned long long)off);
    return set_error(PGAS_OK);
}
