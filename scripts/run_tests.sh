#!/bin/bash
# Part 2A correctness cases C1-C12 (plus the F1-F3/F7/F8 "done when" checks),
# all as local processes on this machine. Logs go to build/logs/.
#   scripts/run_tests.sh            all
#   scripts/run_tests.sh C6 C9      only these
cd "$(dirname "$0")/.."
B=build
LOG=$B/logs
mkdir -p "$LOG"
RUN=scripts/pgasrun
pass=0
fail=0
ONLY="$*"

want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }

# check NAME DESCRIPTION REGEX-THAT-MUST-APPEAR [REGEX-THAT-MUST-NOT] -- command...
check() {
    local name=$1 desc=$2 must=$3 mustnot=$4
    shift 4
    [ "$1" = "--" ] && shift
    want "$name" || return 0
    local log="$LOG/$name.log"
    "$@" > "$log" 2>&1
    if grep -Eq "$must" "$log" && { [ -z "$mustnot" ] || ! grep -Eq "$mustnot" "$log"; }; then
        printf "%-4s %-62s PASS\n" "$name" "$desc"
        pass=$((pass + 1))
    else
        printf "%-4s %-62s FAIL (see %s)\n" "$name" "$desc" "$log"
        fail=$((fail + 1))
    fi
}

REP="env PGAS_REPLICATION=on"

check F1  "3 PEs start, print rank and count; offsets match; 1 B-8 MB" "PASS: 33 round trips" "FAIL|MISMATCH" -- $RUN -n 3 $B/basics
check C1  "atomic counter 3 x 10000 = 30000 exactly" "RESULT: counter = 30000.*expected 30000" "FAIL" -- $RUN -n 3 $B/counter atomic 10000
check C2  "race (get + put) loses updates" "AS EXPECTED: [0-9]+ updates lost" "" -- $RUN -n 3 $B/counter race 10000
check C3  "inventory with compare_swap: never below 0, no oversell" "PASS: never below 0" "FAIL" -- $RUN -n 3 $B/inventory safe 1000
check C3n "inventory naive (get, check, put) oversells" "AS EXPECTED: oversold" "" -- $RUN -n 3 $B/inventory naive 1000
check C4  "message passing WITH fence: never stale" "PASS: with a fence, never stale" "FAIL" -- $RUN -n 3 $B/msgpass fence 100 262144 --split
check C4n "message passing WITHOUT fence (data and flag on 2 PEs)" "RESULT: [0-9]+ of 100" "FAIL" -- $RUN -n 3 $B/msgpass nofence 100 262144 --split
check C5  "Bakery lock with fences: 0 overlaps" "PASS: with fences, mutual exclusion held" "FAIL" -- $RUN -n 3 $B/bakery check fence 300
check C5n "Bakery lock without fences: overlaps counted" "RESULT: [0-9]+ overlaps" "FAIL" -- $RUN -n 3 $B/bakery check nofence 300
check F6  "ticket lock: plain counter under the lock is exact" "RESULT: 0 overlaps.*plain counter 600 of 600" "FAIL" -- $RUN -n 3 $B/bakery bench ticket 200
check C6  "sync: kill -9 PE 3 mid-run, still exact (3 workers)" "RESULT: counter = 30000.*expected 30000" "FAIL:|DIFFER" -- $REP $RUN -n 4 $B/counter atomic 10000 --kill 3@400
check F8  "  ... and every primary matches its backup afterwards" "every primary matches its backup" "DIFFER" -- cat "$LOG/C6.log"
check C7  "async: kill -9 PE 3, loss at most the queue length" "PASS: exact|AS EXPECTED \(async\)" "FAIL:" -- env PGAS_ACK_MODE=async $REP $RUN -n 4 $B/counter atomic 10000 --kill 3@300
check C8  "kill the coordinator PE 0: PE 1 takes over, view commits" "PE 1: view 1 committed.*Coordinator: PE 1 \(new coordinator\)" "FAIL:" -- $REP $RUN -n 3 $B/counter atomic 10000 --kill 0@300
check C8r "  ... and the counter is still exact" "PASS: exact" "FAIL:" -- cat "$LOG/C8.log"
check C9  "network cut of PE 2: majority continues, PE 2 NO_QUORUM" "PE 2.*PGAS_ERR_NO_QUORUM" "" -- $REP $RUN -n 3 $B/stayalive 8 --cut 2@1500:3000
check C9b "  ... majority side finished in view 1" "PE 0 .*finished: [0-9]+ successful operations, view 1" "" -- cat "$LOG/C9.log"
check C10 "zombie: PE 2 frozen 3 s, wakes up -> STALE_EPOCH" "PE 2 .*PGAS_ERR_STALE_EPOCH" "" -- $REP $RUN -n 3 $B/stayalive 8 --pause 2@1500:3000
check F7  "pause shorter than suspect timeout: no false alarm" "finished: .*view 0" "suspect PE" -- $REP $RUN -n 3 $B/stayalive 5 --pause 2@1500:600
check C11 "5 PEs: kill PE 2, then PE 3 after re-replication: data survives" "RESULT: counter = 30000.*expected 30000" "FAIL:|is lost" -- $REP $RUN -n 5 $B/counter atomic 10000 --kill 2@300,3@1500
check C12 "bad PE, out of bounds, misaligned, not initialized... right codes" "RESULT: PASS, every error code was right" "WRONG" -- $RUN -n 3 $B/errors

# ---- startup errors (F1): a clean error instead of a hang ----
TMPC=$(mktemp "${TMPDIR:-/tmp}/pgas-bad.XXXXXX")
printf '127.0.0.1:31001\nthis line is wrong\n' > "$TMPC"
check C12a "bad config file: error with the line number" "line 2: expected host:port" "" -- env PGAS_CONFIG="$TMPC" PGAS_PE=0 $B/basics
printf '127.0.0.1:31002\n127.0.0.1:31003\nstartup_timeout_ms = 2000\n' > "$TMPC"
check C12b "a peer never starts: clean error after the timeout" "did not answer within 2 s" "" -- env PGAS_CONFIG="$TMPC" PGAS_PE=0 $B/basics
printf '127.0.0.1:31004\n127.0.0.1:31005\nstartup_timeout_ms = 3000\n' > "$TMPC"
dup_rank() {
    PGAS_CONFIG="$TMPC" PGAS_PE=0 $B/basics > /dev/null 2>&1 &
    local p=$!
    sleep 0.5
    PGAS_CONFIG="$TMPC" PGAS_PE=0 $B/basics
    kill -9 $p 2>/dev/null
    wait $p 2>/dev/null
}
check C12c "the same PE number started twice: refused" "already running as PE 0|PGAS_ERR_DUP_RANK" "" -- dup_rank
printf '10.255.255.1:31006\n127.0.0.1:31007\n' > "$TMPC"
check C12d "PE number whose host is another machine: refused" "not an address of this machine" "" -- env PGAS_CONFIG="$TMPC" PGAS_PE=0 $B/basics
rm -f "$TMPC"

echo "$pass passed, $fail failed"
[ $fail -eq 0 ]
