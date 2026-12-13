#!/bin/bash
# Part 2B performance experiments P1-P10 on this machine (local processes).
# Writes results/local/<experiment>.csv with columns exp,variant,x,metric,value.
#   scripts/run_bench.sh            all
#   scripts/run_bench.sh P4 P8      only these
# On the laptops run the same commands per PE with the lab config (README).
cd "$(dirname "$0")/.."
B=build
OUT=${OUT:-results/local}
mkdir -p "$OUT"
RUN=scripts/pgasrun
ONLY="$*"
want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }
header() { echo "exp,variant,x,metric,value" > "$OUT/$1.csv"; }
csv() { grep -E "^P[0-9]+," >> "$OUT/$1.csv"; }

if want P1; then
    echo "P1 latency vs size"
    header P1
    $RUN -n 2 $B/bench latency P1 2>/dev/null | csv P1
fi

if want P2; then
    echo "P2 one hop (library, raw TCP) vs two hops (relay)"
    header P2
    $RUN -n 2 $B/bench latency P2 2>/dev/null | grep ',put,' | csv P2
    P=$((40000 + RANDOM % 10000))
    $B/relay echo $P & E=$!
    sleep 0.3
    $B/relay client 127.0.0.1 $P tcp_direct | csv P2
    wait $E
    $B/relay echo $((P + 1)) & E=$!
    sleep 0.3
    $B/relay relay $((P + 2)) 127.0.0.1 $((P + 1)) & R=$!
    sleep 0.3
    $B/relay client 127.0.0.1 $((P + 2)) tcp_via_relay | csv P2
    wait $E $R
fi

if want P3; then
    echo "P3 bandwidth vs chunk_size"
    header P3
    for c in 64K 256K 1M 4M; do
        PGAS_CHUNK_SIZE=$c $RUN -n 2 $B/bench bandwidth 2>/dev/null | csv P3
    done
fi

if want P4; then
    echo "P4 pipelining: blocking put vs put_nbi with max_inflight"
    header P4
    for m in 1 8 64; do
        PGAS_MAX_INFLIGHT=$m $RUN -n 2 $B/bench pipeline 2>/dev/null | csv P4
    done
fi

if want P5; then
    echo "P5 scaling"
    header P5
    for n in 1 2 4 6 8; do
        $RUN -n $n $B/bench scale 2>/dev/null | csv P5
    done
fi

if want P6; then
    echo "P6 hot spot vs spread"
    header P6
    for n in 3 4 6 8; do
        $RUN -n $n $B/bench hotspot 2>/dev/null | csv P6
    done
fi

if want P7; then
    echo "P7 cost of replication"
    header P7
    BENCH_LABEL=off: $RUN -n 3 $B/bench latency P7 2>/dev/null | csv P7
    BENCH_LABEL=sync: PGAS_REPLICATION=on $RUN -n 3 $B/bench latency P7 2>/dev/null | csv P7
    BENCH_LABEL=async: PGAS_REPLICATION=on PGAS_ACK_MODE=async $RUN -n 3 $B/bench latency P7 2>/dev/null | csv P7
    for mode in off sync async; do
        rep=on; ack=sync
        [ $mode = off ] && rep=off
        [ $mode = async ] && ack=async
        PGAS_REPLICATION=$rep PGAS_ACK_MODE=$ack $RUN -n 3 $B/counter atomic 5000 2>/dev/null |
            sed -nE "s/.*\[PE 0 .*done: [0-9]+ ok, [0-9]+ failed, ([0-9]+) ops\/s.*/P7,$mode:counter_ops,3,ops_per_s,\1/p" | csv P7
    done
fi

if want P8; then
    echo "P8 ticket lock vs Bakery"
    header P8
    for n in 2 3 4 6; do
        for k in ticket bakery; do
            $RUN -n $n $B/bakery bench $k 200 2>/dev/null | csv P8
        done
    done
fi

if want P9; then
    echo "P9 barrier vs N"
    header P9
    for n in 2 3 4 5 6 8; do
        $RUN -n $n $B/bench barrier 2>/dev/null | csv P9
    done
fi

if want P10; then
    echo "P10 failover time vs suspect_timeout_ms (PE 3 cut off, so only the timeout can find it)"
    header P10
    for t in 500 1000 2000; do
        for run in 1 2 3; do
            hb=$((t / 5))
            PGAS_SUSPECT_TIMEOUT_MS=$t PGAS_HEARTBEAT_MS=$hb PGAS_REPLICATION=on \
                $RUN -n 4 $B/counter atomic 4000 --cut 3@300:$((t * 3)) 2>/dev/null |
                sed -nE "s/.*FAILOVER .*detection ([0-9]+) ms, view change ([0-9]+) ms, promotion \+ resend ([0-9]+) ms; longest stall of one increment ([0-9]+) ms.*/P10,cut,$t,detect_ms,\1\nP10,cut,$t,view_change_ms,\2\nP10,cut,$t,promote_ms,\3\nP10,cut,$t,kill_to_first_ok_ms,\4/p" | csv P10
        done
        PGAS_SUSPECT_TIMEOUT_MS=$t PGAS_HEARTBEAT_MS=$((t / 5)) PGAS_REPLICATION=on \
            $RUN -n 4 $B/counter atomic 4000 --kill 3@300 2>/dev/null |
            sed -nE "s/.*FAILOVER .*detection ([0-9]+) ms.*longest stall of one increment ([0-9]+) ms.*/P10,kill9,$t,detect_ms,\1\nP10,kill9,$t,kill_to_first_ok_ms,\2/p" | csv P10
    done
fi
echo "CSV files in $OUT/"
