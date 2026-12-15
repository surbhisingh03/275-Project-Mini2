#!/bin/bash
# Shared part of the three-laptop demo. Do not run this file directly:
# run scripts/demo_A.sh, scripts/demo_B.sh or scripts/demo_C.sh on the
# matching laptop. Those scripts set LAPTOP, MY_LINE and the notes() function,
# then source this file.
#
# Every step runs the SAME command on all three laptops (labrun starts only
# the PEs that belong to this laptop). Start a step on all three laptops
# within 30 s of each other: the presenter says "3, 2, 1, go" and everyone
# presses Enter.

set -u
cd "$(dirname "$0")/.." || exit 1
R=scripts/labrun
LAB=${LAB:-lab}   # folder with lab3.conf and lab4.conf

# ---- the demo steps (identical on every laptop) -----------------------------
STEP_KEY=(0 1a 1b 2 3 4 5)
STEP_TITLE=(
    "Step 0  F1  Startup and basics (smoke test)"
    "Step 1a C1  Atomic counter: 3 x 10,000 fetch_add"
    "Step 1b C2  Race: the same counter with get + put"
    "Step 2  C6  Kill the PE holding the data (lab4)"
    "Step 3  C8  Kill the coordinator"
    "Step 4  C9  Network cut: laptop C is cut off"
    "Step 5  C10 Zombie: laptop C freezes and wakes up"
)
STEP_CMD=(
    "$R $LAB/lab3.conf ./build/basics"
    "$R $LAB/lab3.conf ./build/counter atomic 10000"
    "$R $LAB/lab3.conf ./build/counter race 10000"
    "$R $LAB/lab4.conf ./build/counter atomic 10000 --kill 3@2000"
    "PGAS_REPLICATION=on $R $LAB/lab3.conf ./build/counter atomic 10000 --kill 0@2000"
    "PGAS_REPLICATION=on $R $LAB/lab3.conf ./build/stayalive 20 --cut 2@3000:6000"
    "PGAS_REPLICATION=on $R $LAB/lab3.conf ./build/stayalive 20 --pause 2@3000:6000"
)
STEP_IDEA=(
    "Every laptop starts one PE, they connect, allocate the same symmetric heap and do puts/gets of 1 B to 8 MB."
    "Each PE adds 1 to a counter on another laptop 10,000 times with ONE remote fetch_add. The owner's program never calls receive."
    "Same counter, but read (get) then write (put). Two PEs read the same value, both write value+1: one update is lost."
    "4 PEs (PE 3 is a second process on laptop C and owns the counter). Replication is on: every write is copied to a backup. After 2 s PE 3 is killed; the backup is promoted."
    "PE 0 (laptop A) is the coordinator. After 2 s it is killed. PE 1 notices, waits a random backoff, becomes coordinator and runs the view change."
    "After 3 s every message to and from PE 2 (laptop C) is dropped for 6 s, sockets stay open. Only heartbeats notice. A and B are a majority (2 of 3) and continue; C alone has no quorum and stops."
    "After 3 s PE 2 (laptop C) is frozen with SIGSTOP for 6 s. A and B move to view 1 without it. When C wakes up it still thinks it is in view 0; its messages carry an old epoch and are rejected."
)
STEP_SAY=(
    "Same config on every laptop, line number = PE number. Same malloc order, so the same offset on every PE without messages."
    "Atomics run at the owner under its partition lock: linearizable, so exactly 30,000."
    "Plain get/put behaves like normal memory: fast but racy. That is why we have atomics and locks."
    "Primary-backup with k = 2 on a ring. Sync replication + request-id dedup: nothing lost, nothing applied twice."
    "Bully-style coordinator (lowest live PE), PROPOSE/PROMISE/COMMIT needing a majority of the original N (Paxos-style)."
    "CP, not AP: the minority stops (NO_QUORUM) instead of diverging. No split brain."
    "Epoch fencing + leases: the zombie gets STALE_EPOCH and stops itself."
)

# ---- checks -------------------------------------------------------------------
my_ips() { ifconfig | awk '/inet6? /{print $2}' | sed 's/%.*//'; }

check_setup() {
    local ok=1
    for p in basics counter stayalive; do
        [ -x build/$p ] || { echo "build/$p missing: running make"; make -s || exit 1; break; }
    done
    for conf in $LAB/lab3.conf $LAB/lab4.conf; do
        local host
        host=$(grep -v '^\s*#' "$conf" | grep -v '=' | grep -v '^\s*$' | sed -n "${MY_LINE}p" | sed 's/:[0-9]*$//; s/^\[//; s/\]$//')
        if ! my_ips | grep -qx "$host"; then
            echo "!! $conf says laptop $LAPTOP is $host, but this laptop's addresses are:"
            my_ips | grep -Ev '^(127\.|::1$|fe80)' | sed 's/^/     /'
            ok=0
        fi
    done
    if [ $ok = 0 ]; then
        echo "!! Fix the IPs in $LAB/*.conf (same files on all three laptops), or run the right script for this laptop."
        exit 2
    fi
    echo "OK: this is laptop $LAPTOP ($host), build is ready."
}

banner() { printf '\n\033[1m==== %s ====\033[0m\n' "$1"; }

index_of() {   # step key (0, 1a, 1b, 2..5) -> array index, or empty
    local k
    for k in "${!STEP_KEY[@]}"; do [ "${STEP_KEY[$k]}" = "$1" ] && echo "$k"; done
}

run_step() {
    local i=$1
    banner "${STEP_TITLE[$i]}  (laptop $LAPTOP)"
    echo "What happens : ${STEP_IDEA[$i]}"
    echo
    notes "$i"
    echo
    echo "Say          : ${STEP_SAY[$i]}"
    echo "Command      : ${STEP_CMD[$i]}"
    echo
    pkill -f 'build/(basics|counter|stayalive)' 2>/dev/null   # free ports left by an interrupted run
    read -r -p ">> Press Enter on all 3 laptops together (within 30 s)  [s = skip] " ans
    [ "$ans" = s ] && return
    local trace=""
    [ "${TRACE:-0}" = 1 ] && trace="PGAS_TRACE=1 "
    echo
    mkdir -p results/lab/logs
    local log="results/lab/logs/step${STEP_KEY[$i]}_$LAPTOP.log"
    script -q "$log" /bin/bash -c "$trace${STEP_CMD[$i]}"    # keeps live output on screen, also saves it
    local rc=$?
    echo
    echo "-- step finished (exit code $rc), output saved in $log --"
}

menu() {
    while true; do
        banner "Three-laptop PGAS demo, laptop $LAPTOP"
        for i in "${!STEP_TITLE[@]}"; do printf '  %-3s %s\n' "${STEP_KEY[$i]})" "${STEP_TITLE[$i]}"; done
        echo "  a) all steps in order    t) toggle step-by-step trace (now: ${TRACE:-0})    q) quit"
        read -r -p "Choose: " c
        idx=$(index_of "$c")
        case "$c" in
            a) for i in "${!STEP_TITLE[@]}"; do run_step "$i"; done ;;
            t) [ "${TRACE:-0}" = 1 ] && TRACE=0 || TRACE=1 ;;
            q) exit 0 ;;
            *) [ -n "$idx" ] && run_step "$idx" ;;
        esac
    done
}

check_setup
case "${1:-}" in
    "") menu ;;
    all) for i in "${!STEP_TITLE[@]}"; do run_step "$i"; done ;;
    *) idx=$(index_of "$1")
       [ -n "$idx" ] || { echo "usage: $0 [0|1a|1b|2|3|4|5|all]   (no argument = menu)"; exit 2; }
       run_step "$idx" ;;
esac
