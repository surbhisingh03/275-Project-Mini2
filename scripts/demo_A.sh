#!/bin/bash
# Demo script for LAPTOP A (PE 0, first line of lab/*.conf).
#   scripts/demo_A.sh          menu
#   scripts/demo_A.sh 1a       run one step (0, 1a, 1b, 2, 3, 4, 5)
#   scripts/demo_A.sh all      every step in order
# Run demo_B.sh on laptop B and demo_C.sh on laptop C at the same time.
LAPTOP=A
MY_LINE=1

notes() {
    case "$1" in
    0) echo "This laptop  : runs PE 0, which is also the coordinator."
       echo "Watch here   : 'this laptop runs PE 0 of 3', the heap offset (same on all 3), round trips from 1 B to 8 MB, then PASS." ;;
    1) echo "This laptop  : PE 0, a worker AND the coordinator, so the final result is printed HERE."
       echo "Watch here   : 'RESULT: counter = 30000 ... expected 30000' and 'PASS: exact, no update lost'." ;;
    2) echo "This laptop  : PE 0, the coordinator, so the result is printed HERE."
       echo "Watch here   : 'RESULT: counter = ...' well below 30000 and '... updates lost to the race'."
       echo "               (Run it twice: the number lost changes every time.)" ;;
    3) echo "This laptop  : PE 0, coordinator. Laptop C runs PE 2 and PE 3; PE 3 owns the counter and is killed at 2 s."
       echo "Watch here   : 'FAILOVER (view 1, removed PE mask 0x8): detection 1 ms, ...; longest stall ...',"
       echo "               'host of PE 3's partition is now PE 0' (PE 0 held PE 3's backup: the ring wraps),"
       echo "               'partition N: primary ... backup ... -> MATCH' for every partition,"
       echo "               'RESULT: counter = 30000', 'PASS', and 'replica check: every primary matches its backup'." ;;
    4) echo "This laptop  : PE 0, the coordinator, IS THE VICTIM: it is killed 2 s in."
       echo "Watch here   : output stops after ~2 s and the shell prints 'Killed: 9'. That is expected."
       echo "               Then point the audience to LAPTOP B: it becomes coordinator and prints the result." ;;
    5) echo "This laptop  : PE 0, on the majority side (A + B = 2 of 3)."
       echo "Watch here   : 'suspect PE 2: no message for 1002 ms', 'proposing view 1 = {0,1}', 'view 1 has a majority',"
       echo "               'PROMOTION: ... we are now the primary for PE 2's partition. Its data is intact'."
       echo "               Work continues in 'view 1, members alive 2'. Then look at LAPTOP C: NO_QUORUM." ;;
    6) echo "This laptop  : PE 0, on the majority side."
       echo "Watch here   : after ~1 s of silence from C: 'PROMOTION: ... primary for PE 2's partition', view 1."
       echo "               When C wakes up: 'rejected HEARTBEAT from PE 2: it is still in view 0 ... STALE_EPOCH'."
       echo "               Then look at LAPTOP C: 'we are a zombie'." ;;
    esac
}

source "$(dirname "$0")/demo_common.sh"
