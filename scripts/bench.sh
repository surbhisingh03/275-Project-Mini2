#!/bin/bash
# Run all the benchmarks on this machine and collect them in results/
mkdir -p results
OUT=results/local.csv
./scripts/pgasrun -n 2 ./build/bench > $OUT || exit 1
for n in 3 4; do
    ./scripts/pgasrun -n $n ./build/bench | grep -E '^(barrier|contended)' >> $OUT
done

# raw TCP
./build/baseline echo 26001 &
./build/baseline client 127.0.0.1 26001 tcp >> $OUT
wait

# same thing with a server in the middle
./build/baseline echo 26002 &
./build/baseline relay 26003 127.0.0.1 26002 &
./build/baseline client 127.0.0.1 26003 relay >> $OUT
wait

# gRPC, if it was built with make grpc
if [ -x build/grpc/bench ]; then
    ./scripts/pgasrun -n 2 ./build/grpc/bench > results/local_grpc.csv
fi

# scaling
SCALE=results/heat.csv
echo "test,pes,cells,steps,value,unit" > $SCALE
for run in 1 2 3 4 5; do
    for n in 1 2 4; do
        ./scripts/pgasrun -n $n ./build/heat 4000000 200 | grep ^heat_ >> $SCALE
        ./scripts/pgasrun -n $n ./build/heat 1000000 200 weak | grep ^heat_ >> $SCALE
    done
done
echo "wrote $OUT and $SCALE"
