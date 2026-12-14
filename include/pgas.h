#ifndef PGAS_H
#define PGAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PGAS_OK                    0
#define PGAS_ERR_CONFIG            1
#define PGAS_ERR_INIT              2
#define PGAS_ERR_DUP_RANK          3
#define PGAS_ERR_NOT_INIT          4
#define PGAS_ERR_PE                5
#define PGAS_ERR_NOT_SYMMETRIC     6
#define PGAS_ERR_OUT_OF_BOUNDS     7
#define PGAS_ERR_MISALIGNED        8
#define PGAS_ERR_ARG               9
#define PGAS_ERR_TIMEOUT          10
#define PGAS_ERR_PEER_DOWN        11
#define PGAS_ERR_HEAP_FULL        12
#define PGAS_ERR_HEAP_MISMATCH    13
#define PGAS_ERR_NO_QUORUM        14
#define PGAS_ERR_STALE_EPOCH      15
#define PGAS_ERR_VIEW_CHANGED     16
#define PGAS_ERR_REPLICA_MISMATCH 17
#define PGAS_ERR_NOT_OWNER        18

#define PGAS_CMP_EQ 0
#define PGAS_CMP_NE 1
#define PGAS_CMP_GT 2
#define PGAS_CMP_GE 3
#define PGAS_CMP_LT 4
#define PGAS_CMP_LE 5

int pgas_init(const char *config_path);
int pgas_finalize(void);
int pgas_my_pe(void);
int pgas_n_pes(void);
double pgas_wtime(void);
const char *pgas_errmsg(int err);
const char *pgas_errname(int err);
int pgas_last_error(void);

void *pgas_malloc(size_t size);
int pgas_free(void *ptr);

int pgas_put(void *dest, const void *src, size_t nbytes, int pe);
int pgas_get(void *dest, const void *src, size_t nbytes, int pe);
int pgas_put_nbi(void *dest, const void *src, size_t nbytes, int pe);
int pgas_quiet(void);
int pgas_fence(void);

int64_t pgas_fetch_add(int64_t *dest, int64_t value, int pe);
int     pgas_add(int64_t *dest, int64_t value, int pe);
int64_t pgas_compare_swap(int64_t *dest, int64_t cond, int64_t value, int pe);
int64_t pgas_swap(int64_t *dest, int64_t value, int pe);
int64_t pgas_atomic_fetch(const int64_t *dest, int pe);

int pgas_barrier_all(void);
int pgas_wait_until(int64_t *ivar, int cmp, int64_t value);

typedef struct {
    int64_t next_ticket;
    int64_t now_serving;
    int64_t holder;
} pgas_lock_t;
int pgas_set_lock(pgas_lock_t *lock);
int pgas_test_lock(pgas_lock_t *lock);
int pgas_clear_lock(pgas_lock_t *lock);

int pgas_epoch(void);
int pgas_is_alive(int pe);
int pgas_coordinator(void);
int pgas_host_of(int pe);
int pgas_check_replicas(void);
int pgas_replication_mode(void);

typedef struct {
    int epoch;
    uint64_t removed;
    double detect_ms;
    double view_ms;
    double promote_ms;
} pgas_failover_t;
int pgas_last_failover(pgas_failover_t *out);

#ifdef __cplusplus
}
#endif

#endif
