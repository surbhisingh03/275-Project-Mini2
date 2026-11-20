# pgas — one slide

**A peer shared heap. A put lands in another process. That process never receives a message.**

**Problem.** OpenSHMEM-style PGAS for service processes. No OpenMPI, no Redis, no queue, no database, no central process in the steady state.

**Design.** C library (`libpgas.a` / `libpgas.so`). One symmetric heap per process, same `pgas_malloc` offset on every PE. Full TCP mesh: the lower rank dials, a progress thread applies puts. `quiet` = remote completion. `fence` = ordered before the next flag. Barrier is dissemination (`log n`, no root). Allreduce is a ring. Hostfile is launch-time only.

**Proof it is one-sided.** `prodcons`: PE 0 puts a sentence and sets a flag. Other PEs spin on the flag and read the sentence. Their code has no get and no recv.

**Numbers on one M4, loopback, not a cluster.** 1 MiB put+ack ≈ 1.1 GB/s at 2, 4, and 8 PEs. int64 allreduce 16 µs → 175 µs from 2 to 8 PEs (`n-1` ring steps). Core tests pass at 1, 3, 4, 5, and 8 PEs.

**Demo.** `make demo` then, on two machines, the same hostfile of `lan-ip:port` and `scripts/pgasrun -H hosts --ssh`.
