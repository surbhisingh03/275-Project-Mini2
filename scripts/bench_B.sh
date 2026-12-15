#!/bin/bash
# Benchmarks for LAPTOP B (line 2 of lab/*.conf). Run bench_A.sh, bench_B.sh and
# bench_C.sh at the same time, one per laptop, with the same arguments.
#   scripts/bench_B.sh            env, P2, P1, P7, P8, P9
#   scripts/bench_B.sh P8 P9      only these
LAPTOP=B
MY_LINE=2
source "$(dirname "$0")/bench_common.sh"
