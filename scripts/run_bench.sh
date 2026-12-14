#!/bin/bash
# Performance experiments P1, P2, P7, P8, P9 on this machine (local processes).
# Writes results/local/<experiment>.csv with columns exp,variant,x,metric,value.
#   scripts/run_bench.sh            all
#   scripts/run_bench.sh P2 P8      only these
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
    echo "P2 raw TCP vs plain gRPC vs PGAS (1 hop) vs gRPC through a server (2 hops)"
    header P2
    P=$((40000 + RANDOM % 10000))
    $B/relay tcp-echo $P & E=$!
    $B/relay tcp-client 127.0.0.1 $P tcp_direct | csv P2
    wait $E
    $B/relay grpc-echo $((P + 1)) 2>/dev/null & E=$!
    $B/relay grpc-client 127.0.0.1 $((P + 1)) grpc_direct 2>/dev/null | csv P2
    BENCH_LABEL=pgas_ $RUN -n 2 $B/bench latency P2 2>/dev/null | grep ',pgas_put,' | csv P2
    $B/relay grpc-server $((P + 2)) 127.0.0.1 $((P + 1)) 2>/dev/null & S=$!
    $B/relay grpc-client 127.0.0.1 $((P + 2)) grpc_via_server 2>/dev/null | csv P2
    kill $E $S 2>/dev/null
    wait $E $S 2>/dev/null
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
    for n in 2 3 4 6 8; do
        $RUN -n $n $B/bench barrier 2>/dev/null | csv P9
    done
fi

echo "CSV files in $OUT/"
