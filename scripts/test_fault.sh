#!/bin/bash
# Kill or freeze PE 2 out of 3 and check that the other two finish.
B=${1:-build}
OUT=$(mktemp)

check() {
    if [ "$(grep -c finished "$OUT")" -ne 2 ]; then
        echo "FAIL: $1"
        cat "$OUT"
        rm -f "$OUT"
        exit 1
    fi
    grep "lost a peer" "$OUT"
    echo "ok: $1"
}

./scripts/pgasrun -n 3 ./$B/failover 40 2 kill > "$OUT" 2>&1
check "survivors carry on after kill -9"

# a frozen process keeps its sockets open, so only heartbeats can catch this
./scripts/pgasrun -n 3 ./$B/failover 40 2 stop > "$OUT" 2>&1 &
job=$!
sleep 5
check "survivors carry on after a PE freezes"

# wake it up again. it should notice it was dropped and not carry on alone
kill -CONT "$(sed -n 's/^PE 2 is pid //p' "$OUT")"
wait $job
if ! grep -q "PE 2: giving up" "$OUT"; then
    echo "FAIL: the frozen PE did not stop after waking up"
    cat "$OUT"
    rm -f "$OUT"
    exit 1
fi
echo "ok: frozen PE stops when it wakes up"
rm -f "$OUT"
