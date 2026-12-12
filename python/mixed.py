"""Python half of the C + Python test (C half is examples/mixed.c).
Run both in one job with:  ./scripts/pgasrun -n 2 ./scripts/mixed.sh
"""
import sys
import pgas

pgas.init()
me = pgas.my_pe()
np = pgas.n_pes()
a = pgas.malloc_int64(np)
for pe in range(np):
    pgas.put(a, me, 100 + me, pe)
pgas.barrier()
if list(a) != [100 + pe for pe in range(np)]:
    print("Python PE", me, "got wrong values", list(a))
    sys.exit(1)
pgas.fetch_add(a, 0, 1, 0)
pgas.barrier()
assert pgas.get(a, 0, 0) == 100 + np
print("Python PE", me, "sees everybody's values")
pgas.finalize()
