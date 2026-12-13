# pgas

A shared-memory (PGAS) library for CMPE 275 Mini 2, with an API in the style of
OpenSHMEM. Processes (PEs) on several laptops share one symmetric heap. A PE can
`put`, `get` or run an atomic on another PE's memory, and the owner's program
never calls receive. Under the hood every remote access is a remote procedure
call over gRPC, using protobuf messages (not JSON). That combination is
"PGAS along with remote procedures".

Outputs:
- `build/libpgas.a` and `build/libpgas.so`
- the API in [include/pgas.h](include/pgas.h)
- test programs in [tests/](tests/) (Part 2A, cases C1–C12)
- benchmarks in [bench/](bench/) (Part 2B, experiments P1–P10)

The interesting facts we found along the way are in [findings.md](findings.md).

## Build (every laptop)

    brew install grpc pkg-config
    make            # library + tests + benchmarks into build/
    make test       # C1-C12 on this laptop (25 checks, about 1 minute)
    make bench      # P1-P10 on this laptop -> results/local/*.csv

## Config file

The config file has one `host:port` line per PE. The line order is the PE
number, so the first line is PE 0. It can also hold optional `key = value`
settings. All laptops must use the same file: at startup the PEs compare a hash
of it and refuse to start if they differ.

    192.168.0.102:25000
    192.168.0.103:25000
    192.168.0.104:25000
    replication = on

`pgas_init(path)` reads `path`. If `path` is NULL it reads `$PGAS_CONFIG`, and
if that is not set it reads `pgas.conf`. A PE works out its own number from the
laptop's IP addresses. When one laptop runs several PEs, set `PGAS_PE`.
`scripts/labrun` does this for you.

| Setting (env `PGAS_<KEY>`) | Default | Meaning |
| --- | --- | --- |
| `heap_size` | 64M | symmetric heap per PE |
| `replication` | off | `on`: every partition has a backup on the next PE |
| `ack_mode` | sync | `sync`: a write returns after the backup has it. `async`: the backup is updated in the background |
| `max_inflight` | 64 | `put_nbi` calls in flight before the caller blocks |
| `heartbeat_ms` | 200 | how often each PE sends a heartbeat to every other PE |
| `suspect_timeout_ms` | 1000 | a PE that stays silent this long is suspected dead |
| `rpc_timeout_ms` | 500 | a request with no answer after this long is resent |
| `chunk_size` | 1M | large puts and gets are split into chunks of this size |
| `startup_timeout_ms` | 30000 | how long init waits for every PE to connect |
| `op_timeout_ms` | 30000 | how long any call waits before giving up with `PGAS_ERR_TIMEOUT` |
| `async_queue` | 1024 | maximum number of unsent backup updates in async mode |
| `trace` | 0 | `1`: explain every step in plain words (for the demo). `2`: also show heartbeats |

Example: `PGAS_TRACE=1 PGAS_SUSPECT_TIMEOUT_MS=500 scripts/labrun lab/lab3.conf ./build/counter atomic 2000`

## Three-laptop demo

1. Connect laptops A, B and C to the same router.
2. Run `ifconfig | grep "inet "` on each laptop and put the addresses into
   [lab/](lab/)`*.conf`. They currently say A=.102, B=.103, C=.104.
3. Allow incoming connections for the terminal in the macOS firewall. In
   VS Code's terminal, also allow *Local Network* access in System Settings →
   Privacy, otherwise you get "No route to host".
4. Run the **same command on all three laptops** within 30 s of each other.
   `labrun` starts the PEs that belong to that laptop. Fault flags such as
   `--kill 3@2000` only act inside the PE they name, so passing them on every
   laptop is correct.

| Config | PEs | Used for |
| --- | --- | --- |
| `lab/lab3.conf` | A, B, C | most cases |
| `lab/lab4.conf` | A, B, C, C' (PE 3 is the one we kill) | C6–C8 |
| `lab/lab5.conf` | A, B, C, A', B' | C11 |
| `lab/lab6.conf` | two PEs per laptop | P5, P6, P9 |

Below, `R` means `scripts/labrun`. Add `PGAS_TRACE=1` in front of any command
to see each step explained.

| Case | Command (on every laptop) | What you should see |
| --- | --- | --- |
| F1 | `R lab/lab3.conf ./build/basics` | ranks, identical offsets, 33 round trips from 1 B to 8 MB |
| C1 | `R lab/lab3.conf ./build/counter atomic 10000` | `counter = 30000` exactly |
| C2 | `R lab/lab3.conf ./build/counter race 10000` | updates lost (get + put is not atomic) |
| C3 | `R lab/lab3.conf ./build/inventory safe 1000` | stock never below 0 (compare_swap) |
| C3n | `R lab/lab3.conf ./build/inventory naive 1000` | oversold |
| C4 | `R lab/lab3.conf ./build/msgpass fence 100 262144 --split` | 0 stale reads |
| C4n | `R lab/lab3.conf ./build/msgpass nofence 100 262144 --split` | some stale reads (the data and the flag live on different PEs) |
| C5 | `R lab/lab3.conf ./build/bakery check fence 300` | Bakery lock: 0 overlaps |
| C5n | `R lab/lab3.conf ./build/bakery check nofence 300` | overlaps counted |
| C6 | `R lab/lab4.conf ./build/counter atomic 10000 --kill 3@2000` | still 30000, FAILOVER timings, replicas MATCH |
| C7 | `PGAS_ACK_MODE=async R lab/lab4.conf ./build/counter atomic 10000 --kill 3@2000` | loss at most the async queue (usually 0) |
| C8 | `PGAS_REPLICATION=on R lab/lab3.conf ./build/counter atomic 10000 --kill 0@2000` | PE 1 becomes the new coordinator, view 1, still exact |
| C9 | `PGAS_REPLICATION=on R lab/lab3.conf ./build/stayalive 20 --cut 2@3000:6000` | PE 2 cut off: the majority continues in view 1, PE 2 stops with `NO_QUORUM` |
| C10 | `PGAS_REPLICATION=on R lab/lab3.conf ./build/stayalive 20 --pause 2@3000:6000` | PE 2 is frozen (SIGSTOP), wakes up as a zombie and gets `STALE_EPOCH` |
| F7 | `PGAS_REPLICATION=on R lab/lab3.conf ./build/stayalive 10 --pause 2@3000:600` | a short pause causes no false alarm (still view 0) |
| C11 | `R lab/lab5.conf ./build/counter atomic 10000 --kill 2@2000,3@5000` | two failures, still 30000 |
| C12 | `R lab/lab3.conf ./build/errors` | every misuse returns the right error code |

For C9 you can also really unplug laptop C, or turn its Wi-Fi off. `--cut` is
the repeatable version: it drops every message to and from that PE without
closing the sockets, so only the heartbeat timeout can notice.

Setup errors worth showing:
- a typo in the config gives the line number
- a laptop that never starts: "PE 2 (…) did not answer within 30 s… firewall port …"
- the same PE started twice: refused with `PGAS_ERR_DUP_RANK`
- `PGAS_PE` pointing at another laptop's line: "not an address of this machine"

## Benchmarks on the laptops

On one laptop, `make bench` writes everything to `results/local/`. On the three
laptops, run the same command on each. Only PE 0 prints the CSV, so redirect its
output, e.g. `R lab/lab3.conf ./build/bench latency P1 > results/lab/P1.csv`.

| Exp | Command | Question |
| --- | --- | --- |
| P1 | `./build/bench latency P1` | latency of put, get and fetch_add vs size |
| P2 | `./build/relay echo 26000` on B, then `./build/relay client <B> 26000 tcp_direct` on A. Add `./build/relay relay 26001 <B> 26000` on C and point the client at C:26001 for `tcp_via_relay` | library cost vs a raw socket vs one extra hop |
| P3 | `PGAS_CHUNK_SIZE=64K\|256K\|1M\|4M … ./build/bench bandwidth` | bandwidth vs chunk size |
| P4 | `PGAS_MAX_INFLIGHT=1\|8\|64 … ./build/bench pipeline` | blocking put vs put_nbi |
| P5 | `lab6.conf ./build/bench scale` | total ops/s vs N |
| P6 | `lab6.conf ./build/bench hotspot` | everyone on one owner vs spread |
| P7 | `BENCH_LABEL=sync: PGAS_REPLICATION=on … ./build/bench latency P7` (also `off:`, `async:`) | cost of replication |
| P8 | `./build/bakery bench ticket\|bakery 200` | ticket lock vs Bakery lock |
| P9 | `lab6.conf ./build/bench barrier` | barrier latency vs N |
| P10 | `PGAS_SUSPECT_TIMEOUT_MS=500\|1000\|2000 PGAS_HEARTBEAT_MS=… ./build/counter atomic 4000 --cut 2@2000:6000` | failover time vs suspect timeout |

## How it works (one paragraph each)

**Memory.** Every PE maps the same size heap. `pgas_malloc` is a bump
allocator that every PE calls in the same order, so the same pointer means the
same offset everywhere. The barrier compares a hash of the malloc/free history
and returns `PGAS_ERR_HEAP_MISMATCH` if two PEs differ.

**Transport.** gRPC carries the protobuf `Packet` messages from
[proto/pgas.proto](proto/pgas.proto). There is one bidirectional stream per
pair of PEs, and the lower-numbered PE dials. Puts, gets and atomics are
request/reply RPCs that the owner's library thread serves. The application on
the owner never sees them, which is what "one-sided" means.

**Consistency.** We follow release consistency, as in OpenSHMEM.
- `put` returns when the data has arrived. `put_nbi` returns at once.
- `quiet` and `fence` wait until every outstanding write has arrived.
- Atomics are linearizable per word, because each partition is guarded by its
  owner's lock.
- `barrier_all` is a dissemination barrier with ⌈log₂N⌉ rounds and also acts
  as `quiet`.

**Locks.** `pgas_set_lock` is a ticket lock: one `fetch_add` takes a ticket,
then the PE polls `now_serving`, backing off from 20 µs up to 200 µs. If a PE
dies, its ticket is skipped. The Bakery lock in `tests/bakery.cpp` uses only
put and get and serves as the comparison for P8 and C5.

**Failure detection.** Every PE sends a heartbeat every `heartbeat_ms`. A PE is
suspected after `suspect_timeout_ms` of silence, or at once if its stream
closes (kill -9). If the PE's own tick thread finds a long gap between ticks,
the PE was paused rather than its peers, so it gives its peers a grace period
before suspecting them.

**Coordinator and view change.**
- The coordinator is the lowest live PE (as in the Bully algorithm). If the
  coordinator is suspected, the next PE takes over after a random 50–200 ms
  backoff.
- The coordinator commits a new view (membership plus epoch) in a
  Paxos-style PROPOSE / PROMISE / COMMIT round. The round needs a majority of
  the original N, so a minority side can never commit a view. It gets
  `PGAS_ERR_NO_QUORUM` instead, which prevents split brain.

**Fencing and leases.**
- Every message carries the sender's epoch. Members of the new view reject
  messages from PEs that are not in it, and those PEs get
  `PGAS_ERR_STALE_EPOCH`. That is what stops a zombie.
- A PE serves requests only while it holds a lease: a majority has echoed one
  of its heartbeats recently. So a PE that was cut off stops serving before the
  others replace it.

**Replication.**
- This is primary-backup replication with k = 2: the partition of PE L has its
  backup on the next live PE.
- In sync mode, a write is acknowledged only after the backup has it. In async
  mode the backup is updated from a bounded queue by a sender thread.
- If the primary dies, the backup is promoted. `host_of(L)` is the first live
  PE at or after L. The new primary then copies the whole partition to a new
  backup.
- Request ids together with a per-writer "applied" table make resent requests
  safe: a duplicate is never applied twice.
- Requests in flight when the view changes are resent to the new primary.

## Error codes

| Code | Name | When |
| --- | --- | --- |
| 1 | `CONFIG` | config missing or wrong (the message names the line) |
| 2 | `INIT` | startup failed: a peer never answered, a version mismatch… |
| 3 | `DUP_RANK` | the PE number is already running, or belongs to another machine |
| 4 | `NOT_INIT` | called before `pgas_init` or after `pgas_finalize` |
| 5 | `PE` | PE number out of range |
| 6 | `NOT_SYMMETRIC` | pointer not from `pgas_malloc` |
| 7 | `OUT_OF_BOUNDS` | access runs past the end of the heap |
| 8 | `MISALIGNED` | atomics and locks need 8-byte alignment |
| 9 | `ARG` | bad argument |
| 10 | `TIMEOUT` | no answer within `op_timeout_ms` |
| 11 | `PEER_DOWN` | the owner is dead and there is no replica |
| 12 | `HEAP_FULL` | symmetric heap full |
| 13 | `HEAP_MISMATCH` | PEs called malloc/free differently |
| 14 | `NO_QUORUM` | this PE is cut off from the majority and stops |
| 15 | `STALE_EPOCH` | the group moved on without this PE (zombie) |
| 16 | `VIEW_CHANGED` | a collective was interrupted by a view change; call it again |
| 17 | `REPLICA_MISMATCH` | a primary and its backup differ |
| 18 | `NOT_OWNER` | `clear_lock` on a lock this PE doesn't hold |

`pgas_errname(err)` and `pgas_errmsg(err)` turn a code into text.
