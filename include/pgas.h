/*
 * pgas.h — a small peer-to-peer partitioned global address space.
 *
 * This is an original library. The call shapes follow the OpenSHMEM idea
 * (symmetric heap, one-sided put/get, quiet/fence/barrier). It is not
 * derived from OpenMPI or Sandia OpenSHMEM source.
 *
 * Memory model, short version
 * ---------------------------
 * Every PE owns one symmetric heap. pgas_malloc is collective: the same
 * call sequence on every PE reserves the same byte offset, which is the
 * global address. A put writes that offset on a remote PE. The remote
 * application does not receive a message; a progress thread deposits the
 * bytes into its heap.
 *
 *   pgas_put     copies the source and returns (local completion).
 *   pgas_quiet   waits until those puts have been applied remotely.
 *   pgas_fence   waits until previously queued puts are on the wire,
 *                so a later put/atomic cannot pass them on that PE.
 *   pgas_barrier_all
 *                quiet, then a peer-to-peer barrier. After it returns,
 *                every PE has finished every put it issued before the
 *                barrier, and those puts are visible in the targets.
 *
 * Publishing a buffer and a flag: put the buffer, fence, then
 * pgas_int64_set the flag. The consumer spins on pgas_int64_load.
 * Do not spin on a plain C load; the compiler can hoist it.
 *
 * Collectives are called by one thread per PE, in the same order on
 * every PE, the same way MPI collectives are. pgas_malloc and pgas_free
 * of a non-NULL pointer are collectives. pgas_free is LIFO.
 */
#ifndef PGAS_H
#define PGAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PGAS_OK 0
#define PGAS_ERR_INIT 1
#define PGAS_ERR_STATE 2
#define PGAS_ERR_PE 3
#define PGAS_ERR_RANGE 4
#define PGAS_ERR_ORDER 5
#define PGAS_ERR_ARG 6
#define PGAS_ERR_TIMEOUT 7
#define PGAS_ERR_IO 8
#define PGAS_ERR_NOMEM 9

typedef struct pgas_stats {
    uint64_t puts;
    uint64_t gets;
    uint64_t put_bytes;
    uint64_t get_bytes;
    uint64_t atomics;
    uint64_t barriers;
    uint64_t broadcasts;
    uint64_t reductions;
    uint64_t bytes_sent;
    uint64_t bytes_recv;
    uint64_t outstanding_puts;
} pgas_stats_t;

/* PGAS_HOSTFILE and PGAS_PE are required. See README. */
int pgas_init(void);
int pgas_finalize(void);

int pgas_my_pe(void);
int pgas_n_pes(void);
double pgas_wtime(void);
const char *pgas_version(void);
const char *pgas_errmsg(int err);

/* Collective. size == 0 returns NULL and still synchronizes the heap. */
void *pgas_malloc(size_t size);
/* NULL is a local no-op. Any other pointer is a collective LIFO free.
 * It barriers first, so remote atomics issued before free have finished
 * on every PE before the object disappears. */
int pgas_free(void *ptr);

/* Byte offset of a symmetric address, or (uint64_t)-1 if ptr is outside. */
uint64_t pgas_local_offset(const void *ptr);
int pgas_addr_is_symmetric(const void *addr, size_t nbytes);

/*
 * put: write nbytes at dest on PE pe, reading them from source locally.
 * get: read nbytes at source on PE pe into dest locally.
 * dest (put) and source (get) are symmetric-heap addresses, usually the
 * pointer pgas_malloc returned on this PE. The offset is what travels.
 */
int pgas_put(void *dest, const void *source, size_t nbytes, int pe);
int pgas_get(void *dest, const void *source, size_t nbytes, int pe);
int pgas_quiet(void);
int pgas_fence(void);

/* Remote atomics are linearizable on the target PE. Bad arguments abort. */
int64_t pgas_int64_fetch(const int64_t *dest, int pe);
void pgas_int64_set(int64_t *dest, int64_t value, int pe);
int64_t pgas_int64_fetch_add(int64_t *dest, int64_t value, int pe);
int64_t pgas_int64_cswap(int64_t *dest, int64_t cond, int64_t value, int pe);

/* Local atomic access to this PE's symmetric heap. */
int64_t pgas_int64_load(const int64_t *addr);
void pgas_int64_store(int64_t *addr, int64_t value);

int pgas_barrier_all(void);

/* dest must be writable on every PE. src is read only on root. */
int pgas_broadcast(void *dest, const void *src, size_t nbytes, int root);

/* Buffers are ordinary local memory. Every PE gets the combined result. */
int pgas_int64_sum_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_int64_min_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_int64_max_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_double_sum_to_all(double *dest, const double *src, int nelems);

<<<<<<< Updated upstream
void pgas_get_stats(pgas_stats_t *out);
=======
/* membership */
int pgas_is_alive(int pe);          /* is the process alive */
int pgas_n_alive(void);
int pgas_epoch(void);               /* goes up when the survivors agree a PE died */
>>>>>>> Stashed changes

/* Buddy replication, set PGAS_REPLICATE=sync or async on every PE (default
 * off). Each PE's memory is copied to the next live PE. When a PE dies, that
 * buddy serves its memory from then on, so puts, gets and atomics to the dead
 * PE keep working and pgas_n_pes() stays the same. sync: a write is
 * acknowledged once the backup has it. async: faster, but the last writes
 * before a crash can be lost. Only writes made through this library are
 * copied; after plain C stores into your own heap, call pgas_backup. */
int pgas_replication(void);         /* 0 off, 1 async, 2 sync */
int pgas_host_of(int pe);           /* process serving PE pe's memory now */
int pgas_backup(const void *ptr, size_t nbytes);

#ifdef __cplusplus
}
#endif

#endif /* PGAS_H */
