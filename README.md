# pgas

A small peer-to-peer partitioned global address space. Processes on one
machine or several share a symmetric heap. A put writes another process's
memory directly. That process does not receive a message.

This is an original library. The call shapes follow OpenSHMEM. The source
is not taken from OpenMPI or Sandia OpenSHMEM. The design write-up is in
[REPORT.md](REPORT.md).

## Build

```bash
make
make test
make demo
```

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

The project directory has to exist at the same path on both hosts if you
use `--ssh`. Otherwise start the binary yourself:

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

```c
pgas_put(payload, local, nbytes, consumer);
pgas_fence();
pgas_int64_set(flag, 1, consumer);
```

The consumer spins on `pgas_int64_load(flag)` and then reads `payload`.
It never calls get or recv. Spin on `pgas_int64_load`, not on a plain C
load. A plain load can stay in a register forever.

Collectives (`pgas_malloc`, `pgas_free` of a non-NULL pointer, barrier,
broadcast, reductions) are called by one thread per PE, in the same order
on every PE.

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
