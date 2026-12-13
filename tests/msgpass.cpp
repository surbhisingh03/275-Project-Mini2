// C4: message passing through memory. PE 0 writes a block of data, then a
// flag; PE 1 waits for the flag and checks the data.
//
//   msgpass fence   [ROUNDS] [BLOCK] [--split]   put_nbi data; fence; put_nbi flag
//   msgpass nofence [ROUNDS] [BLOCK] [--split]   put_nbi data;        put_nbi flag
//
// Default: data and flag both go to PE 1. They travel on one ordered gRPC
// stream, so even without a fence the data always lands first.
// --split (3+ PEs): the data goes to PE 2 and only the flag to PE 1, which then
// reads the data from PE 2. Two different streams can overtake each other, so
// without a fence PE 1 can see the flag before the data arrived: stale.
#include "common.h"


int main(int argc, char **argv) {
    init_or_die(argc, argv, &argc);
    bool fence = !(argc > 1 && !strcmp(argv[1], "nofence"));
    long rounds = argc > 2 && argv[2][0] != '-' ? atol(argv[2]) : 100;
    long BLOCK = argc > 3 && argv[3][0] != '-' ? atol(argv[3]) : 262144;     // bigger data = more time to overtake
    bool split = false;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--split")) split = true;
    int me = pgas_my_pe(), n = pgas_n_pes();
    if (n < 2 || (split && n < 3)) {
        if (me == 0) say("needs %d PEs", split ? 3 : 2);
        pgas_finalize();
        return 1;
    }
    int data_pe = split ? 2 : 1;

    char *data = (char *)pgas_malloc((size_t)rounds * BLOCK);
    int64_t *flag = (int64_t *)pgas_malloc(8);
    int64_t *ack = (int64_t *)pgas_malloc(8);     // consumer -> producer: round checked
    die_if(barrier(), "barrier");
    if (me == 0)
        say("%s, %ld rounds of %ld bytes: data -> PE %d, flag -> PE 1%s", fence ? "WITH fence" : "WITHOUT fence", rounds,
            BLOCK, data_pe, split ? " (different PEs: different streams)" : " (same PE: one ordered stream)");

    if (me == 0) {
        std::vector<char> block(BLOCK);
        for (long r = 1; r <= rounds; r++) {
            memset(block.data(), (int)(r % 251) + 1, BLOCK);
            die_if(pgas_put_nbi(data + (r - 1) * BLOCK, block.data(), BLOCK, data_pe), "put data");
            if (fence) die_if(pgas_fence(), "fence");
            int64_t f = r;
            die_if(pgas_put_nbi(flag, &f, 8, 1), "put flag");
            die_if(pgas_wait_until(ack, PGAS_CMP_GE, r), "wait for ack");     // one fresh race per round
        }
        die_if(pgas_quiet(), "quiet");
    } else if (me == 1) {
        long stale = 0;
        std::vector<char> got(BLOCK);
        for (long r = 1; r <= rounds; r++) {
            die_if(pgas_wait_until(flag, PGAS_CMP_GE, r), "wait_until");
            die_if(pgas_get(got.data(), data + (r - 1) * BLOCK, BLOCK, data_pe), "get data");
            char want = (char)((r % 251) + 1);
            bool ok = true;
            for (int i = 0; i < BLOCK; i++)
                if (got[i] != want) ok = false;
            if (!ok) {
                stale++;
                if (stale <= 3) say("round %ld: flag was set but the data was not there yet (STALE read)", r);
            }
            int64_t a = r;
            die_if(pgas_put(ack, &a, 8, 0), "ack");
        }
        say("RESULT: %ld of %ld rounds read stale data", stale, rounds);
        if (fence) say(stale ? "FAIL: the fence must prevent stale reads" : "PASS: with a fence, never stale");
        else say(stale ? "AS EXPECTED: without a fence the flag can overtake the data"
                       : "NOTE: no stale read this time%s",
                 split ? " (it can happen, it just didn't)" : " (one ordered stream: the data always lands first)");
    }
    die_if(barrier(), "barrier");
    pgas_finalize();
    return 0;
}
