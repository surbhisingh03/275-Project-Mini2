#!/bin/bash
# Benchmarks for LAPTOP A (line 1 of lab/*.conf). Run bench_A.sh, bench_B.sh and
# bench_C.sh at the same time, one per laptop, with the same arguments.
#   scripts/bench_A.sh            env, P2, P1, P7, P8, P9
#   scripts/bench_A.sh P8 P9      only these
LAPTOP=A
MY_LINE=1
source "$(dirname "$0")/bench_common.sh"
