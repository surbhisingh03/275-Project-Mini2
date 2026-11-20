# Mini 2: a peer shared-memory layer

Put your name and team here before submitting.

## The question

The brief asks whether a Partitioned Global Address Space can sit under
ordinary service processes. OpenSHMEM, as implemented inside OpenMPI, is
one PGAS: every process owns a heap, the same allocation on every process
lands at the same offset, and a put writes that offset on a peer. The
peer application does not handle a message. A progress engine deposits
the bytes.

Caches such as Redis and Memcached answer a nearby question with a
different shape. A client sends a request to a third process, that
process stores the bytes, and another client reads them back. That is
two network hops, a process whose death stops everyone, and a translation
from the application's objects into the cache's format. The brief rules
those systems out, along with message queues and databases, for the same
reason: the deployment footprint and the single coordinator.

The library in this repository is a direct answer. `libpgas` is a C
library. Processes form a full mesh of TCP connections. Each one maps a
private symmetric heap. Puts, gets, and atomics are one-sided. Barriers
and reductions have no permanent root. Nothing in the steady state is a
process that the others cannot survive without.

## What was built

| Piece | Role |
| --- | --- |
| `build/libpgas.a`, `build/libpgas.so` | The library. On macOS the `.so` is a Mach-O shared library |
| `scripts/pgasrun` | Starts N local processes, or SSHes out from a hostfile |
| `tests/test_core` | Init, symmetric malloc, put/get, one-sided flag, atomics, broadcast, reductions, LIFO free |
| `examples/prodcons` | Live demo of a put the consumer never receives |
| `examples/pi` | A 2,000,000-step integral of `4/(1+x^2)`, summed across PEs |

The public header is `include/pgas.h`. It is a C API, so a C program can
link it. `tests/test_c_api.c` does that. A Python or Rust service could
call the same ABI later without taking a dependency on those languages
inside the library. Shipping those bindings now would add a toolchain for
no current caller, so they are not in the tree.

OpenMPI is not linked, and its sources were not copied. The OpenSHMEM
man page and the PGAS literature were used as a description of the
problem, the way the brief suggests: concepts and corner cases, not code.

## Why the stack looks like this

The communication choice is the main design decision, because the brief
grades dependency weight.

gRPC would have been the obvious teaching stack. It is a bad fit here
for two concrete reasons. First, a gRPC server is a function the
application registers and a thread the application owns. A PGAS put is
the opposite: the target application does not have a handler. Second,
gRPC pulls in protobuf and a large support library. The assignment says
the smaller dependency chain is the higher grade. Thrift has the same
shape, a generated RPC stub on both sides.

The transport is therefore TCP, written in this repository. The kernel
already provides a reliable, ordered byte stream. That ordering is the
memory-model property we need: two puts on the same connection cannot
pass each other. A reliable-UDP layer, which some PGAS runtimes build,
would reimplement retransmission, ordering, and congestion control. That
is a larger stack and a larger set of corner cases, and it does not
change the programming model. TCP is the smaller honest choice.

There is no broker. Each PE listens on the port in its hostfile line and
keeps one connection to every other PE. The lower rank dials, so a pair
never ends up with two connections. The hostfile is a launch-time list
of addresses, the same role an MPI hostfile has. It is not a process.
After `pgas_init` returns, killing any one PE fails the job the way
losing any MPI rank fails a job. There is no extra rank whose only job
is coordination.

The wire format is a 56-byte little-endian header (`PGAS`, version,
opcode, request id, heap offset, payload length, two integer arguments)
followed by the payload. Integers are written byte by byte so two
machines do not have to agree on struct padding. Init refuses a
big-endian host. Payloads are raw bytes, which is safe for `int64_t`
and IEEE-754 `double` on the little-endian machines this course will
actually use (x86-64 and arm64).

## Memory model

This is single-copy PGAS, not a cache-coherence protocol.

Li and Hudak's shared virtual memory keeps a page in one place and
invalidates replicas. That is the right design when the program is
ordinary loads and stores and the runtime has to guess which pages
matter. It is the wrong design here. We do not want a page size, false
sharing, or a directory. The application already says which bytes move,
by calling put. There is one copy of each offset, in the PE that owns
that heap. Coherence work reduces to three rules:

1. A put returns when the source bytes have been copied into the send
   queue. The caller may reuse the source. The remote heap changes
   later. `pgas_quiet` waits until every outstanding put has been
   applied and acknowledged.
2. Puts on one connection stay in program order. `pgas_fence` waits
   until previously queued bytes have been written to the socket, so a
   later put or atomic on that PE cannot pass them. `pgas_quiet` is
   stronger: the remote side has applied them.
3. A published flag is an atomic. The pattern is put, fence,
   `pgas_int64_set`. The consumer uses `pgas_int64_load`. The progress
   thread applies the payload under the heap lock before it applies the
   flag. The consumer's load takes the same lock. Seeing the flag
   therefore happens-after the payload write. A plain C load of the flag
   is not enough, because the compiler can hoist it out of the loop.

Atomics on one PE are linearizable because that PE's progress thread and
the local atomic API share one mutex. A fetch-add from many PEs into one
counter has a single total order: the order the target applied them.
`test_core` checks that N PEs adding 200 times produce `200 * N`.

`pgas_malloc` is collective and checked. Each PE bumps its heap by the
same aligned size, then allreduces the resulting high-water mark. If any
PE passed a different size, the sums disagree and the library aborts with
an explicit message. That is the corner case OpenSHMEM leaves as
"undefined if you don't call it everywhere." Failing closed is the better
library behavior. `pgas_free` is LIFO for the same reason a symmetric
heap cannot free a hole on one PE only. It also barriers before it
drops the object. A fast PE must not recycle an offset while a slow PE
still has an atomic in flight to it. That bug showed up in testing and
is covered by the barrier inside free.

`pgas_barrier_all` is quiet plus a barrier. After it returns, every PE
has finished the puts it issued before the call, and those puts are
visible in the targets.

## Collectives without a master

The barrier is the dissemination barrier of Hensgen, Finkel, and Manber.
In round `k` each PE sends one token to the PE `2^k` ranks away and
waits for the token from the PE `2^k` ranks behind. For any PE count,
not only powers of two, this finishes in `ceil(log2 n)` rounds and has
no root. A tree barrier would elect a root for every call. Dissemination
does not. The implementation detail that matters: the application thread
only enqueues the token and waits on a condition variable. A dedicated
progress thread reads the socket. If the application thread both sent
and blocked in `recv`, two PEs exchanging tokens would deadlock. That
deadlock is the classic first bug in a home-grown barrier, and the
progress thread is what removes it.

Broadcast is a binomial tree rooted at the caller for that call. The
root is an argument, not a process that exists for the life of the job.
When a PE returns, its destination buffer is ready. Other PEs may still
be inside the call. That is the same completion rule as `MPI_Bcast`.

The allreduce is a ring. Each PE sends the contribution it just received,
not its running total. Sending the total would count values more than
once. After `n - 1` steps every original value has been added exactly
once at every PE. Sum, min, and max are the same loop with a different
combiner. The ring is `O(n)` steps. A recursive-doubling tree is
`O(log n)` and is the right next change if N gets large. For the service
sizes this library is aimed at, tens of processes, the ring is short,
uses one connection per step, and the code is small enough to check by
hand. `test_core` runs it at 1, 3, 4, 5, and 8 PEs, including counts
that are not powers of two, and checks the closed form
`n * (n + 1) / 2`.

## What another developer has to know

The cost of adoption is one header, two environment variables
(`PGAS_HOSTFILE`, `PGAS_PE`), and the collective rule. There is no
codegen step, no sidecar process, and no schema. The cost of removing it
later is the set of call sites. They are explicit. Nothing is hidden in
a framework interceptor.

The cost of using it wrong is also explicit. A malloc size that differs
across PEs aborts. A free that is not the most recent allocation returns
`PGAS_ERR_ORDER`. A put aimed at a stack address returns `PGAS_ERR_RANGE`.
A collective that not every PE enters times out after
`PGAS_COLL_TIMEOUT` seconds (default 15) and names the likely cause: a
peer crashed, or it called a different collective.

Multi-language support stops at the C ABI on purpose. The implementation
is C++17 because `std::thread`, mutexes, and containers are the
smallest way to write the progress thread correctly. Callers see C.

## How it was measured

The question the brief asks is how to make the number mean something.
The benchmark fixes the binary, the heap size, and the host, and changes
one variable at a time.

- Latency: PE 0 does 400 iterations of an 8-byte put to PE 1 followed by
  quiet. The result is the average of that round trip. Quiet waits for
  the acknowledgement, so this is remote completion, not just a local
  memcpy.
- Bandwidth: the same pattern with a 1 MiB buffer, 20 iterations.
  Throughput is payload bytes divided by wall time, including the ack.
- Barrier: 200 back-to-back `pgas_barrier_all` calls, divided by 200.
- Allreduce: 200 back-to-back sums of one `int64_t`.

All of the numbers below are from one Apple M4 (10 cores, 16 GB),
arm64, processes on `127.0.0.1`. They measure the library and the local
TCP stack. They are not a two-machine network result. A second computer
is a longer wire with the same protocol. The launcher and hostfile are
how that run is started. I would not quote these microseconds as cluster
performance.

| PEs | 8-byte put+ack | 1 MiB put+ack | barrier | int64 allreduce |
| --- | ---: | ---: | ---: | ---: |
| 2 | 58 µs | 1098 MB/s | 13 µs | 16 µs |
| 4 | 22 µs | 1113 MB/s | 47 µs | 67 µs |
| 8 | 33 µs | 1048 MB/s | 160 µs | 175 µs |

The bandwidth stays near 1.1 GB/s as N grows, which is what a one-sided
payload should do: the extra PEs are not on the path of that put. The
8-byte number moves around. On one machine it is mostly scheduler and
wakeup noise, so I do not treat the 4-PE number being lower than the
2-PE number as a speedup. Barrier and allreduce do grow with N. The
barrier does `ceil(log2 n)` rounds and the allreduce does `n - 1`
steps, and the times move in that direction: from 2 to 8 PEs the
allreduce goes from one ring step to seven, and from 16 µs to 175 µs.

Correctness is a separate run from the timer. `make test` covers 1, 2,
3, and 4 PEs. A repeat of the core test at 3, 5, and 8 PEs, several
times each, also passed. The non-power-of-two counts are the ones that
catch an off-by-one in the barrier and the ring.

`examples/pi` with 4 PEs and 2,000,000 rectangles produced
3.141592653590, an absolute error of about `3.4e-14` from π. That is
the "is this worth calling" case: a numeric reduction with no server
and no serialization format. `examples/prodcons` is the other case.
Three consumers print the sentence PE 0 put into their heaps. Their
source has no get and no receive.

## Limits

- Connections are a full mesh. Each PE holds `n - 1` sockets. That is
  appropriate for a service of tens of processes and a poor fit for
  thousands of ranks. A PGAS runtime aimed at a supercomputer would
  switch the collectives to trees and would stop using a dense mesh.
- The allreduce ring is linear in N. Replacing it is a local change.
  The tests already pin the numeric result.
- Collectives are single-threaded per PE, same as a typical MPI program.
  Two threads in one PE calling barrier will serialize locally and can
  disagree with the other PEs about which collective is in progress.
- Free is LIFO. A general symmetric allocator is a free-list that every
  PE updates identically. LIFO is enough to release scratch space and
  is the version that can be checked.
- Little-endian only. Detected at init.
- `pgas_finalize` is collective. A PE that exits without it looks like
  a crash to the others, which is the right signal.

## References

- Partitioned global address space. Wikipedia.
  https://en.wikipedia.org/wiki/Partitioned_global_address_space
- OpenSHMEM overview, the page the brief points at.
  https://docs.open-mpi.org/en/main/man-openshmem/man3/OpenSHMEM.3.html
- OpenSHMEM specification. https://github.com/openshmem-org/specification
- Sandia OpenSHMEM, an implementation that was read about and not copied.
  https://github.com/Sandia-OpenSHMEM/SOS
- Hensgen, D., Finkel, R., and Manber, U. Two algorithms for barrier
  synchronization. *International Journal of Parallel Programming*
  17(1), 1988. The dissemination barrier.
- Li, K. and Hudak, P. Memory coherence in shared virtual memory
  systems. *ACM Transactions on Computer Systems* 7(4), 1989. The
  page-based DSM design this library deliberately does not implement.
- Message Passing Interface Forum. MPI: A Message-Passing Interface
  Standard. https://www.mpi-forum.org/docs/ The completion rules for
  broadcast and the idea of a collective that has no permanent root.
