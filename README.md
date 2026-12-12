# pgas

Shared memory library for CMPE 275 Mini 2. Processes on one or more machines
share a heap, and one process can write into another one's memory without the
other side calling receive. The API is similar to OpenSHMEM. It only needs a
C++17 compiler.

The design and results are in [REPORT.md](REPORT.md).

## Build

    make              # build/libpgas.a, build/libpgas.so, tests and examples
    make test
    make test-python  # C and Python processes in one job
    make demo
    make bench        # writes CSV files to results/

## Run on one machine

    ./scripts/pgasrun -n 4 ./build/prodcons

## Run on two or more machines

1. Connect them with a cable/switch and check that `ping` works both ways.
2. Open the port you want to use in the firewall (above 1024).
3. Build on every machine.
4. Put the same `hosts` file on every machine, one line per process:

       192.168.1.20:25000
       192.168.1.21:25000

   IPv6 addresses go in brackets, e.g. `[fe80::1414:2a7:5f83:704b%en0]:25000`.
   This helps on phone hotspots that give the laptops no usable IPv4
   address (`192.0.0.2`): find each laptop's address with
   `ifconfig en0 | grep fe80`.

5. Start one process per line. `PGAS_PE` is the line number, starting at 0.

       PGAS_PE=0 PGAS_HOSTFILE=hosts ./build/prodcons    # on .20
       PGAS_PE=1 PGAS_HOSTFILE=hosts ./build/prodcons    # on .21

   You have 15 seconds to start all of them. With ssh keys set up and the repo
   at the same path everywhere, this does it in one go:

       ./scripts/pgasrun -H hosts --ssh -- ./build/prodcons

## Settings

| Variable | Default | |
| --- | --- | --- |
| `PGAS_HOSTFILE` | | list of `host:port` |
| `PGAS_PE` | | which line we are |
| `PGAS_KEY` | empty | must be the same on all PEs, pgasrun sets it |
| `PGAS_HEAP_SIZE` | 64M | |
| `PGAS_STARTUP_TIMEOUT` | 15 | seconds to wait for everybody to connect |
| `PGAS_COLL_TIMEOUT` | 15 | seconds before any blocking call gives up |
| `PGAS_HB_MS`, `PGAS_HB_MISS` | 200, 4 | a peer is dead after 4 x 200 ms of silence |
| `PGAS_DEBUG` | 0 | 1 prints every message |

## Example

```c
#include "pgas.h"

pgas_init();
int64_t *x = pgas_malloc(sizeof(int64_t));    /* all PEs call this */
int64_t v = 42;
pgas_put(x, &v, sizeof v, 1);                 /* x = 42 on PE 1 */
pgas_barrier_all();
pgas_finalize();
```

To send data and tell the other side it's there: `pgas_put` the data,
`pgas_fence`, then `pgas_int64_set` a flag. The other side uses
`pgas_int64_wait_until` on the flag.

## Examples

| Program | |
| --- | --- |
| `prodcons` | PE 0 writes a record to everybody, nobody calls receive |
| `counter` | shared counter, with and without atomics |
| `kvtable` | key-value table split over the PEs |
| `heat` | heat diffusion, for scaling |
| `failover` | keeps going when you `kill -9` one of the PEs |
| `pi` | reduction |

## gRPC version

    brew install grpc
    make grpc         # goes to build/grpc
    make test-grpc

Not compiled or tested yet.

## Files

    include/pgas.h          public API
    src/init.cpp            startup, shutdown, error messages
    src/heap.cpp            pgas_malloc, pgas_free
    src/rma.cpp             put, get, atomics, locks
    src/message.cpp         what happens when a message arrives
    src/coll.cpp            barrier, broadcast, reductions
    src/member.cpp          heartbeats and membership
    src/transport_tcp.cpp   sockets
    src/transport_grpc.cpp  gRPC version of the same
    python/pgas.py          Python wrapper
