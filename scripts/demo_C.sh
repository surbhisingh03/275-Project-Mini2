#!/bin/bash
# Demo script for LAPTOP C (PE 2, third line of lab/*.conf; also PE 3 in lab4).
#   scripts/demo_C.sh          menu
#   scripts/demo_C.sh 1a       run one step (0, 1a, 1b, 2, 3, 4, 5)
#   scripts/demo_C.sh all      every step in order
# Run demo_A.sh on laptop A and demo_B.sh on laptop B at the same time.
LAPTOP=C
MY_LINE=3

notes() {
    case "$1" in
    0) echo "This laptop  : runs PE 2."
       echo "Watch here   : 'this laptop runs PE 2 of 3', the same heap offset as on A and B, then PASS." ;;
    1) echo "This laptop  : PE 2, a worker. The final result is printed on LAPTOP A."
       echo "Watch here   : progress lines and 'done: 10000 ok, 0 failed'." ;;
    2) echo "This laptop  : PE 2, a worker. The result (updates lost) is printed on LAPTOP A."
       echo "Watch here   : 0 failed here, yet updates are lost: the race is silent." ;;
    3) echo "This laptop  : runs TWO PEs: PE 2 and PE 3. PE 3 owns the counter and KILLS ITSELF at 2 s."
       echo "Watch here   : 'labrun: this laptop runs PE 2 3 of 4'; PE 3 stops at 2 s and the shell prints 'Killed: 9';"
       echo "               PE 2 carries on. The FAILOVER line and the result are printed on LAPTOP A." ;;
    4) echo "This laptop  : PE 2, a worker. It sees the coordinator (PE 0 on A) disappear."
       echo "Watch here   : 'view 1 committed ... Coordinator: PE 1' and 'done: 10000 ok'. The result is on LAPTOP B." ;;
    5) echo "This laptop  : PE 2 IS CUT OFF from 3 s to 9 s (every message dropped, sockets stay open). LOOK HERE."
       echo "Watch here   : '*** simulated cable pull for 6000 ms ***', 'suspect PE 0 / PE 1',"
       echo "               'NO QUORUM: we can reach only 1 of the 3 PEs ... (this is what prevents split brain)',"
       echo "               'fetch_add on PE 0 -> PGAS_ERR_NO_QUORUM'. After the cut it is fenced with STALE_EPOCH."
       echo "Live option  : instead of --cut you can really turn this laptop's Wi-Fi off / unplug the cable at ~3 s." ;;
    6) echo "This laptop  : PE 2 IS FROZEN (SIGSTOP) from 3 s to 9 s. The screen goes quiet; that is expected. LOOK HERE."
       echo "Watch here   : '*** freezing this process (SIGSTOP) ***' ... '*** resuming it (SIGCONT) ***',"
       echo "               'we were frozen for 6.0 s ... we don't serve or write' (it detects its own pause),"
       echo "               'fetch_add on PE 0 -> PGAS_ERR_STALE_EPOCH' and 'we are a zombie: the group moved on without us. Stopping.'" ;;
    esac
}

source "$(dirname "$0")/demo_common.sh"
