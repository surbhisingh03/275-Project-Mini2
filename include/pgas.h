/*
 * pgas.h - public API of our shared memory library
 *
 * Every process (PE) has a heap of the same size. pgas_malloc() is called by
 * all PEs together and gives back the same offset on each one, so a local
 * pointer + a PE number is enough to name memory on another machine.
 *
 * Memory model is relaxed:
 *   pgas_put    returns when the source buffer can be reused
 *   pgas_fence  puts to the same PE are applied in order
 *   pgas_quiet  all my puts so far have been applied
 *   pgas_barrier_all  quiet + wait for everybody
 *
 * Collectives (malloc, free, barrier, broadcast, reductions) have to be called
 * by one thread on every PE in the same order.
 *
 * If a PE dies, the next collective on each survivor returns
 * PGAS_ERR_PEER_DEAD exactly once. After that, collectives run on the
 * survivors only.
 */
#ifndef PGAS_H
#define PGAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PGAS_OK             0
#define PGAS_ERR_INIT       1
#define PGAS_ERR_STATE      2
#define PGAS_ERR_PE         3
#define PGAS_ERR_RANGE      4
#define PGAS_ERR_ALIGN      5
#define PGAS_ERR_ARG        6
#define PGAS_ERR_TIMEOUT    7
#define PGAS_ERR_PEER_DEAD  8
#define PGAS_ERR_NOMEM      9
#define PGAS_ERR_MISMATCH  10   /* PEs called a collective with different args */
#define PGAS_ERR_ISOLATED  11   /* lost contact with most of the other PEs */

/* comparison for pgas_int64_wait_until */
#define PGAS_EQ 0
#define PGAS_NE 1
#define PGAS_GT 2
#define PGAS_GE 3
#define PGAS_LT 4
#define PGAS_LE 5

typedef struct pgas_stats {
    uint64_t puts, gets, atomics, barriers;
    uint64_t put_bytes, get_bytes;
} pgas_stats_t;

/* setup. needs PGAS_HOSTFILE and PGAS_PE, see README */
int pgas_init(void);
int pgas_finalize(void);
int pgas_my_pe(void);
int pgas_n_pes(void);
double pgas_wtime(void);            /* seconds */
const char *pgas_version(void);
const char *pgas_errmsg(int err);
int pgas_last_error(void);          /* for calls that don't return a code */
void pgas_get_stats(pgas_stats_t *out);

/* symmetric heap */
void *pgas_malloc(size_t size);
int pgas_free(void *ptr);
uint64_t pgas_local_offset(const void *ptr);
int pgas_addr_is_symmetric(const void *addr, size_t nbytes);

/* one sided read/write. nbi = don't wait, finish with pgas_quiet */
int pgas_put(void *dest, const void *source, size_t nbytes, int pe);
int pgas_get(void *dest, const void *source, size_t nbytes, int pe);
int pgas_put_nbi(void *dest, const void *source, size_t nbytes, int pe);
int pgas_get_nbi(void *dest, const void *source, size_t nbytes, int pe);
int pgas_quiet(void);
int pgas_fence(void);

/* atomics, they run on the PE that owns the memory. All but set return the
 * old value. Check pgas_last_error() if a peer could be dead. */
int64_t pgas_int64_fetch(const int64_t *dest, int pe);
void    pgas_int64_set(int64_t *dest, int64_t value, int pe);
int64_t pgas_int64_swap(int64_t *dest, int64_t value, int pe);
int64_t pgas_int64_fetch_add(int64_t *dest, int64_t value, int pe);
int64_t pgas_int64_cswap(int64_t *dest, int64_t cond, int64_t value, int pe);

/* atomic access to our own heap */
int64_t pgas_int64_load(const int64_t *addr);
void    pgas_int64_store(int64_t *addr, int64_t value);

/* wait until a word in our own heap satisfies the comparison */
int pgas_int64_wait_until(int64_t *addr, int cmp, int64_t value);

/* locks. the lock is an int64 from pgas_malloc, 0 = free */
int pgas_set_lock(int64_t *lock);
int pgas_test_lock(int64_t *lock);  /* 0 = got it, 1 = busy, -1 = error */
int pgas_clear_lock(int64_t *lock);

/* collectives */
int pgas_barrier_all(void);
int pgas_broadcast(void *dest, const void *src, size_t nbytes, int root);
int pgas_int64_sum_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_int64_min_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_int64_max_to_all(int64_t *dest, const int64_t *src, int nelems);
int pgas_double_sum_to_all(double *dest, const double *src, int nelems);

/* membership */
int pgas_is_alive(int pe);          /* is the process alive */
int pgas_n_alive(void);
int pgas_epoch(void);               /* goes up when the survivors agree a PE died */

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

#endif
