#!/bin/bash
# Features 15 and 16: kill a PE in the middle of a fetch_add run and check that
# its memory is still readable and no acknowledged update was lost or doubled.
# Different victims and PE counts, sync and async replication.
B=${1:-build}
OUT=$(mktemp)
fail=0

run() {     # mode, PEs, victim, kill after ms
    PGAS_REPLICATE=$1 ./scripts/pgasrun -n "$2" ./$B/buddy 2000 "$3" "$4" > "$OUT" 2>&1
    if grep -q "^PASS" "$OUT"; then
        echo "ok: $1, $2 PEs, PE $3 killed after $4 ms ($(grep -c 'not applied again' "$OUT") duplicate(s) dropped)"
    else
        echo "FAIL: $1, $2 PEs, PE $3 killed after $4 ms"
        cat "$OUT"
        fail=1
    fi
}

for mode in sync async; do
    run $mode 3 2 200
    run $mode 3 0 250
    run $mode 4 3 150
    run $mode 4 1 300
done
rm -f "$OUT"
exit $fail
