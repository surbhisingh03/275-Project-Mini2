/*
 * pgas.h - a small PGAS / OpenSHMEM-style library over gRPC.
 *
 * Every process (PE) links libpgas and lists the same config file: line i is
 * PE i's host:port. There is no central server. Each PE has a symmetric heap:
 * pgas_malloc returns the same offset on every PE, so (pe, pointer) names
 * memory anywhere in the job.
 *
 * Consistency (release consistency, see README):
 *   pgas_put            returns once the owner (and in sync mode its backup) has it
 *   pgas_put_nbi        returns at once; no guarantee until pgas_quiet
 *   pgas_quiet          every earlier put of ours has completed
 *   pgas_fence          = pgas_quiet (stronger than OpenSHMEM requires)
 *   pgas_barrier_all    quiet + dissemination barrier, no coordinator
 *
 * Fault tolerance: heartbeats find dead PEs, the coordinator (lowest live PE)
 * gets a majority to agree on a new view, and with replication on the next
 * live PE keeps a backup of each partition and takes over when it dies.
 *
 * Single-threaded use: call the library from one thread per process.
 */
#ifndef PGAS_H
#define PGAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PGAS_OK                    0
#define PGAS_ERR_CONFIG            1   /* config file missing or wrong */
#define PGAS_ERR_INIT              2   /* startup failed (peer didn't answer, port busy...) */
#define PGAS_ERR_DUP_RANK          3   /* two processes claim the same PE number */
#define PGAS_ERR_NOT_INIT          4   /* pgas_init not called (or already finalized) */
#define PGAS_ERR_PE                5   /* PE number out of range */
#define PGAS_ERR_NOT_SYMMETRIC     6   /* pointer is not inside the symmetric heap */
#define PGAS_ERR_OUT_OF_BOUNDS     7   /* offset + length runs past the end of the heap */
#define PGAS_ERR_MISALIGNED        8   /* atomics and locks need 8-byte alignment */
#define PGAS_ERR_ARG               9   /* bad argument (NULL buffer, bad comparison...) */
#define PGAS_ERR_TIMEOUT          10   /* no answer within op_timeout_ms */
#define PGAS_ERR_PEER_DOWN        11   /* the PE holding that memory is gone (no replica) */
#define PGAS_ERR_HEAP_FULL        12   /* symmetric heap is full */
#define PGAS_ERR_HEAP_MISMATCH    13   /* PEs called malloc/free differently */
#define PGAS_ERR_NO_QUORUM        14   /* we can't reach a majority: we stop (no split brain) */
#define PGAS_ERR_STALE_EPOCH      15   /* the group moved on without us (zombie) */
#define PGAS_ERR_VIEW_CHANGED     16   /* collective interrupted by a view change, call it again */
#define PGAS_ERR_REPLICA_MISMATCH 17   /* primary and backup copies differ */
#define PGAS_ERR_NOT_OWNER        18   /* pgas_clear_lock on a lock we don't hold */

/* comparisons for pgas_wait_until */
#define PGAS_CMP_EQ 0
#define PGAS_CMP_NE 1
#define PGAS_CMP_GT 2
#define PGAS_CMP_GE 3
#define PGAS_CMP_LT 4
#define PGAS_CMP_LE 5

/* F1 setup. config_path NULL means $PGAS_CONFIG, else "pgas.conf". Our PE
 * number comes from $PGAS_PE, or from the one config line that is an address
 * of this machine. */
int pgas_init(const char *config_path);
int pgas_finalize(void);
int pgas_my_pe(void);
int pgas_n_pes(void);
double pgas_wtime(void);                    /* seconds, for timing */
const char *pgas_errmsg(int err);           /* one sentence explaining the error */
const char *pgas_errname(int err);          /* "PGAS_ERR_NO_QUORUM" */
int pgas_last_error(void);                  /* for calls that return a value */

/* F2 symmetric heap. Every PE must make the same calls in the same order;
 * this is checked at the next barrier. */
void *pgas_malloc(size_t size);
int pgas_free(void *ptr);

/* F3 remote reads and writes */
int pgas_put(void *dest, const void *src, size_t nbytes, int pe);
int pgas_get(void *dest, const void *src, size_t nbytes, int pe);
int pgas_put_nbi(void *dest, const void *src, size_t nbytes, int pe);
int pgas_quiet(void);
int pgas_fence(void);

/* F4 atomics on aligned 64-bit words, run by the owner. Value-returning calls
 * report errors through pgas_last_error(). */
int64_t pgas_fetch_add(int64_t *dest, int64_t value, int pe);
int     pgas_add(int64_t *dest, int64_t value, int pe);
int64_t pgas_compare_swap(int64_t *dest, int64_t cond, int64_t value, int pe);
int64_t pgas_swap(int64_t *dest, int64_t value, int pe);
int64_t pgas_atomic_fetch(const int64_t *dest, int pe);

/* F5 synchronisation */
int pgas_barrier_all(void);
int pgas_wait_until(int64_t *ivar, int cmp, int64_t value);   /* ivar is in our own heap */

/* F6 ticket lock. Allocate it with pgas_malloc(sizeof(pgas_lock_t)); it lives
 * on one owner PE picked from its address. Locks are served in FIFO order. */
typedef struct {
    int64_t next_ticket;
    int64_t now_serving;
    int64_t holder;         /* PE + 1, 0 = free */
} pgas_lock_t;
int pgas_set_lock(pgas_lock_t *lock);
int pgas_test_lock(pgas_lock_t *lock);      /* 0 = got it, 1 = busy, -1 = error */
int pgas_clear_lock(pgas_lock_t *lock);

/* F7-F10 membership and replication */
int pgas_epoch(void);                       /* view number */
int pgas_is_alive(int pe);                  /* in the current view */
int pgas_coordinator(void);                 /* lowest live PE */
int pgas_host_of(int pe);                   /* PE serving pe's partition now */
int pgas_check_replicas(void);              /* collective: compare primary and backup checksums */
int pgas_replication_mode(void);            /* 0 off, 1 async, 2 sync */

typedef struct {
    int epoch;              /* view that removed them */
    uint64_t removed;       /* bit i = PE i */
    double detect_ms;       /* last message heard -> suspected */
    double view_ms;         /* suspected -> new view committed */
    double promote_ms;      /* committed -> backups promoted and writes resent */
} pgas_failover_t;
int pgas_last_failover(pgas_failover_t *out);   /* PGAS_ERR_ARG if none yet */

#ifdef __cplusplus
}
#endif

#endif
