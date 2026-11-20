#include "pgas.h"

#include <stdio.h>

int main(void) {
    int *slot;
    int value = 7;
    if (pgas_init() != PGAS_OK) {
        fprintf(stderr, "c api init failed: %s\n", pgas_errmsg(PGAS_ERR_INIT));
        return 1;
    }
    slot = (int *)pgas_malloc(sizeof(int));
    if (!slot) return 1;
    if (pgas_put(slot, &value, sizeof value, pgas_my_pe()) != PGAS_OK) return 1;
    if (*slot != 7) return 1;
    if (pgas_free(slot) != PGAS_OK) return 1;
    printf("c api ok pe %d/%d\n", pgas_my_pe(), pgas_n_pes());
    if (pgas_finalize() != PGAS_OK) return 1;
    return 0;
}
