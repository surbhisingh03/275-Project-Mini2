# pgas

A small peer-to-peer partitioned global address space. Processes on one
machine or several share a symmetric heap. A put writes another process's
memory directly. That process does not receive a message.

This is an original library. The call shapes follow OpenSHMEM. The source
is not taken from OpenMPI or Sandia OpenSHMEM. The design write-up is in
[REPORT.md](REPORT.md).

## Build

<<<<<<< Updated upstream
```bash
make
make test
make demo
```
=======
    make              # build/libpgas.a, build/libpgas.so, tests and examples
    make test
    make test-replica # kill a PE mid-run with buddy replication on
    make test-python  # C and Python processes in one job
    make demo
    make bench        # writes CSV files to results/
>>>>>>> Stashed changes

`make` produces:

- `build/libpgas.a` static library
- `build/libpgas.so` shared library
- `build/test_core`, `build/bench`
- `build/pi`, `build/prodcons`

The only dependencies are a C++17 compiler and the POSIX socket API.

## Run

`scripts/pgasrun` starts one process per PE and assigns ranks from a hostfile.

```bash
./scripts/pgasrun -n 4 ./build/prodcons
./scripts/pgasrun -n 4 ./build/pi
./scripts/pgasrun -n 4 ./build/test_core
```

Useful environment variables:

| Variable | Meaning |
| --- | --- |
| `PGAS_HOSTFILE` | File of `host:port` lines, one PE per line |
| `PGAS_PE` | This process's line number, starting at 0 |
| `PGAS_HEAP_SIZE` | Symmetric heap size. Default `64M`. Suffixes `K`, `M`, `G` work |
| `PGAS_COLL_TIMEOUT` | Seconds to wait in a collective. Default 15 |
| `PGAS_DEBUG` | Set to `1` for connection logs |

## Two machines

Put the same hostfile on both machines. Use LAN addresses, not `127.0.0.1`.
Wi-Fi ad hoc is out of scope for the assignment; use a normal network.

```text
192.168.1.20:25000
192.168.1.21:25000
```

<<<<<<< Updated upstream
The project directory has to exist at the same path on both hosts if you
use `--ssh`. Otherwise start the binary yourself:
=======
| Variable | Default | |
| --- | --- | --- |
| `PGAS_HOSTFILE` | | list of `host:port` |
| `PGAS_PE` | | which line we are |
| `PGAS_KEY` | empty | must be the same on all PEs, pgasrun sets it |
| `PGAS_HEAP_SIZE` | 64M | |
| `PGAS_STARTUP_TIMEOUT` | 15 | seconds to wait for everybody to connect |
| `PGAS_COLL_TIMEOUT` | 15 | seconds before any blocking call gives up |
| `PGAS_HB_MS`, `PGAS_HB_MISS` | 200, 4 | a peer is dead after 4 x 200 ms of silence |
| `PGAS_TRACE` | 0 | 1 explains every step in plain words, for demos (below). 2 adds heartbeats |
| `PGAS_DEBUG` | 0 | 1 prints every message, raw |
| `PGAS_REPLICATE` | off | `sync` or `async`: keep a copy of each PE's memory on the next PE (below). Same on all PEs |

## Seeing what happens (demo trace)

`PGAS_TRACE=1` prints one line per step on every PE: what the program asked
for, which messages went where, and what the receiving side did with them.

    PGAS_TRACE=1 ./scripts/pgasrun -n 2 ./build/prodcons

    [PE 0 app     1.122 ms] put 56 bytes -> PE 1 at offset 0 "one-sided put landed without a receive". Returns now; PE 1's program won't see a message
    [PE 1 net     1.156 ms] <- PUT from PE 0: wrote 56 bytes at offset 0 "one-sided put landed..." into our heap. Our program was not involved
    [PE 1 net     1.163 ms] -> ACK to PE 0 (the put is in our memory)
    [PE 0 net     1.200 ms] <- ACK from PE 1: put at offset 0 confirmed (0 put(s) to PE 1 still unconfirmed)
    [PE 1 app     1.236 ms] wait_until: offset 64 is now 1 after 0.094 ms; the write came from another PE's put

- `app` is the user's program, `net` is the library's own thread that applies
  incoming messages, `hb` sends heartbeats. A `net` line on the target and no
  `app` line is the one-sided part.
- `->` is a message sent, `<-` one received. Data is shown as a number (8
  bytes) or as the text in it.
- `**` lines are events: a PE died, a backup took over, a resent write was dropped.
- Times are milliseconds since that PE started, so they can't be compared
  between machines.
- Every lost update, ACK and copy prints a line, so use small counts in
  demos (`counter 3`, `buddy 30 2 5`). Colours per PE in a terminal;
  `NO_COLOR=1` turns them off.
>>>>>>> Stashed changes

```bash
# machine .20
PGAS_PE=0 PGAS_HOSTFILE=hosts ./build/prodcons

# machine .21
PGAS_PE=1 PGAS_HOSTFILE=hosts ./build/prodcons
```

Or, from a machine that can SSH to every host:

```bash
./scripts/pgasrun -H hosts --ssh -- ./build/prodcons
```

Each PE binds `INADDR_ANY` on the port in its own hostfile line, and dials
the other lines. The lower rank is the one that connects.

## Using the library

```c
#include "pgas.h"

pgas_init();
int *slot = pgas_malloc(sizeof(int));
int value = 1;
pgas_put(slot, &value, sizeof value, /*pe=*/0);
pgas_quiet();             /* remote memory has been updated */
pgas_barrier_all();
pgas_free(slot);          /* collective, LIFO, and a barrier */
pgas_finalize();
```

`pgas_malloc` is collective. Every PE calls it with the same size, and
every PE gets the same offset in its own heap. Pass that local pointer to
put, get, and atomics. The library sends the offset, not the pointer value.

Publishing a buffer and a flag:

<<<<<<< Updated upstream
```c
pgas_put(payload, local, nbytes, consumer);
pgas_fence();
pgas_int64_set(flag, 1, consumer);
```

The consumer spins on `pgas_int64_load(flag)` and then reads `payload`.
It never calls get or recv. Spin on `pgas_int64_load`, not on a plain C
load. A plain load can stay in a register forever.
=======
| Program | |
| --- | --- |
| `prodcons` | PE 0 writes a record to everybody, nobody calls receive |
| `counter` | shared counter, with and without atomics |
| `kvtable` | key-value table split over the PEs |
| `heat` | heat diffusion, for scaling |
| `failover` | keeps going when you `kill -9` one of the PEs |
| `buddy` | a PE dies mid-run, its buddy takes over its memory, no update lost (needs `PGAS_REPLICATE`) |
| `pi` | reduction |

## Surviving a dead PE's memory (buddy replication)

Without replication, a PE's memory dies with it. With `PGAS_REPLICATE=sync`
on every PE:

- Every write to PE i's memory (puts and atomics) is also copied to PE i+1,
  its buddy. A write is acknowledged once the buddy has it.
- When PE i dies, the buddy keeps serving PE i's memory. Puts, gets and atomics
  to PE i keep working, `pgas_n_pes()` stays the same, and `pgas_host_of(i)`
  says who serves it now.
- Writes PE i never acknowledged are resent to the buddy. The buddy drops the
  ones it already had, so a `fetch_add` counts exactly once.
- Then every survivor copies its memory to its new buddy, so the job can
  survive another failure later. A PE and its buddy dying at the same time
  loses that PE's memory.

`async` acknowledges before the buddy confirms: faster, but if a whole machine
or the network fails, its last writes can be lost. Plain C stores into your own
heap aren't seen by the library; call `pgas_backup(ptr, n)` after them.

    PGAS_REPLICATE=sync ./scripts/pgasrun -n 3 ./build/buddy

Cost on one laptop: puts and atomics about 1.9x slower (one more hop), gets
and barriers unchanged.

## gRPC version
>>>>>>> Stashed changes

Collectives (`pgas_malloc`, `pgas_free` of a non-NULL pointer, barrier,
broadcast, reductions) are called by one thread per PE, in the same order
on every PE.

<<<<<<< Updated upstream
## Layout

```text
include/pgas.h          C API and the memory-model comment
src/pgas.cpp            runtime, transport, RMA, collectives
scripts/pgasrun         process launcher
tests/test_core.cpp     correctness, including one-sided and atomics
tests/bench.cpp         latency, bandwidth, barrier, allreduce
examples/prodcons.cpp   demo: put plus flag, no receive
examples/pi.cpp         demo: numeric integration plus allreduce
```
=======
Builds with Homebrew gRPC 1.86 and passes `make test`. It is about 4x slower
than TCP for small messages; see findings.md for the comparison.

## Files

    include/pgas.h          public API
    src/init.cpp            startup, shutdown, error messages
    src/heap.cpp            pgas_malloc, pgas_free
    src/rma.cpp             put, get, atomics, locks
    src/message.cpp         what happens when a message arrives
    src/coll.cpp            barrier, broadcast, reductions
    src/member.cpp          heartbeats and membership
    src/replica.cpp         buddy replication and failover
    src/transport_tcp.cpp   sockets
    src/transport_grpc.cpp  gRPC version of the same
    python/pgas.py          Python wrapper
>>>>>>> Stashed changes
