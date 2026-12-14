#!/bin/bash
# Demo script for LAPTOP B (PE 1, second line of lab/*.conf).
#   scripts/demo_B.sh          menu
#   scripts/demo_B.sh 1a       run one step (0, 1a, 1b, 2, 3, 4, 5)
#   scripts/demo_B.sh all      every step in order
# Run demo_A.sh on laptop A and demo_C.sh on laptop C at the same time.
LAPTOP=B
MY_LINE=2

notes() {
    case "$1" in
    0) echo "This laptop  : runs PE 1."
       echo "Watch here   : 'this laptop runs PE 1 of 3', the same heap offset as on A and C, then PASS." ;;
    1) echo "This laptop  : PE 1, a worker. The final result is printed on LAPTOP A (coordinator)."
       echo "Watch here   : '2500/10000 ... 10000/10000 increments done', then 'done: 10000 ok, 0 failed, ... ops/s'." ;;
    2) echo "This laptop  : PE 1, a worker. The result (updates lost) is printed on LAPTOP A."
       echo "Watch here   : the increments finish with 0 failed: no error is reported, the updates are just lost silently." ;;
    3) echo "This laptop  : PE 1, a worker. Its increments go to PE 3 on laptop C, which is killed at 2 s."
       echo "Watch here   : 'done: 10000 ok, 0 failed' and 'slowest single increment' of ~10 ms:"
       echo "               that is the whole stall during failover. The result is printed on LAPTOP A." ;;
    4) echo "This laptop  : PE 1 TAKES OVER as coordinator when PE 0 (laptop A) is killed at 2 s. LOOK HERE."
       echo "Watch here   : 'RESULT: counter = 20000 ... expected 20000' (PE 0's own increments died with it), 'PASS',"
       echo "               'FAILOVER (view 1, removed PE mask 0x1): ... view change ~80 ms' (the random backoff),"
       echo "               'host of PE 0's partition is now PE 1; view 1, coordinator PE 1', and every replica MATCH." ;;
    5) echo "This laptop  : PE 1, on the majority side (A + B = 2 of 3)."
       echo "Watch here   : 'resending 1 request(s) ... same request ids, so nothing is applied twice', then"
       echo "               'fetch_add on PE 2 -> ok ... view 1, members alive 2, PE 2's partition served by PE 0'."
       echo "               C's data is still reachable: its backup on A was promoted." ;;
    6) echo "This laptop  : PE 1, on the majority side."
       echo "Watch here   : 'suspect PE 2: no message for 1001 ms', then 'PE 2's partition served by PE 0' in view 1."
       echo "               When C wakes: 'rejected REPLICA_ACK from PE 2: it is still in view 0 ... STALE_EPOCH'." ;;
    esac
}

source "$(dirname "$0")/demo_common.sh"
