# Mini 2: PGAS with Remote Procedures

Put your name and team here before submitting.

## 1. What we built

`libpgas` (`.a` and `.so`) is a PGAS library in the style of OpenSHMEM.
Processes (PEs) on several machines share a symmetric heap. A PE can `put`,
`get` or run an atomic on another PE's memory without the other program taking
part. Every remote access is carried as a **remote procedure call over gRPC**
with protobuf messages; no JSON and no OpenMPI are used. On top of the memory
model we added:
- replication,
- failure detection,
- a coordinator,
- majority-based membership changes,
- zombie fencing,

so that a job keeps running, with exact data, when a machine dies.

Compare this with a cache server like Redis:
- With a cache server, A sends data to the server and B fetches it from
  there: two hops, and the server is a single point of failure.
- With PGAS, each PE serves its own partition, A writes straight into B's
  memory in one hop, and a backup takes over if B dies.

The deliverables are the library, 4 test programs covering the demo cases
F1, C1, C2, C6, C8, C9 and C10 plus the startup-error checks (`make test`,
14 checks), and 2 benchmark programs covering experiments P1, P2, P7, P8 and
P9 (`make bench`). [IMPLEMENTATION.md](IMPLEMENTATION.md) explains each
mechanism and each demo scenario in detail.

## 2. Design

**Symmetric heap.**
- Each PE maps a heap of `heap_size`. `pgas_malloc` is a bump allocator
  called in the same order everywhere, so it returns the same offset on every
  PE without any messages.
- A remote address is (PE, offset).
- The barrier compares a hash of every PE's malloc/free history, so a program
  that allocates differently on different PEs gets `PGAS_ERR_HEAP_MISMATCH`
  instead of silent corruption.

**PGAS on top of RPC.**
- The application sees memory. Underneath, `put`, `get` and the atomics are
  request/reply messages on one gRPC bidirectional stream per pair of PEs.
- A reader thread on the owner applies the request to its heap and replies,
  so the owner's application never calls receive.
- Laptops have no RDMA, so the operation is one-sided for the program, not
  for the CPU.
- We chose a long-lived stream over a unary call per operation for two
  reasons:
  - It keeps puts to the same PE in order, which `put` ordering needs.
  - It avoids setting up a new call for every operation.

**Consistency.** We use release consistency, as in OpenSHMEM [1, 3]:

| Construct | Guarantee |
| --- | --- |
| plain puts and gets | fast, ordered per target PE, unordered across PEs |
| `quiet` / `fence` | wait for our writes to be acknowledged |
| `barrier_all` | `quiet` plus everyone arrives |
| atomics | linearizable per word, executed at the owner under its partition lock |

C2 shows that plain get + put races, exactly like normal memory; C1 shows
that the atomic `fetch_add` does not. A fence matters when data and flag live
on *different* PEs: the flag must not land before the data.

**Locks.**
- `pgas_set_lock` is a **ticket lock**: one remote `fetch_add` takes a
  ticket, then the PE polls `now_serving` with bounded backoff. It is FIFO and
  fair.
- We compare it with **Lamport's Bakery** [5], which needs only reads and
  writes. Bakery needs O(N) remote reads to enter and, on PGAS, fences between
  its writes (P8).
- The ticket lock survives a dead holder: the owner skips that PE's tickets
  when it leaves the view.

**Barrier.** A dissemination barrier [4]: ⌈log₂N⌉ rounds, no root, so no
single PE whose death blocks everyone. P9 compares it with a central barrier.

## 3. When a machine dies

We assume crash and omission failures: a process dies, freezes, or loses its
network. We do not handle Byzantine behaviour.

| Problem | Mechanism | Standard source |
| --- | --- | --- |
| Notice a failure | heartbeats every 200 ms; suspect after `suspect_timeout_ms` silence, or immediately when the gRPC stream closes | heartbeat failure detectors |
| Who decides? | coordinator = lowest live PE; the next one takes over after a random 50–200 ms backoff | Bully algorithm [6] |
| Agree on the new membership | PROPOSE / PROMISE / COMMIT, needing a **majority of the original N** | Paxos phases 1–2 [7] |
| Split brain | a PE that can't reach a majority stops with `NO_QUORUM` | quorum intersection |
| Old primary wakes up (zombie) | every message carries the view epoch; members reject old epochs → `STALE_EPOCH`; a PE also needs a majority lease to serve, and detects its own pauses | fencing tokens and leases [8, 9] |
| Keep the data | primary-backup with k = 2, backup on the next live PE; sync or async acknowledgement | primary-backup / chain replication [10] |
| Take over | promote the backup (`host_of(L)` = first live PE at or after L), copy the partition to a new backup, resend pending requests | |
| Resends applied twice | `(writer, seq)` on every request; a replicated applied-table returns the saved result | at-most-once RPC |

**Why this hybrid and not Raft everywhere?** Raft [9] would put a majority
vote on every write: 2+ round trips and N copies. We use a majority only for
membership changes, which are rare. A write costs one extra hop with sync
replication and nothing extra with async. The quorum on membership is what
makes the cheap data path safe: there is never more than one primary per
partition in the same epoch.

## 4. Results

All tests pass on one laptop (`make test`: 14/14). The three-laptop runs
use the same programs through `scripts/labrun`; commands are in the README.

**Correctness (Part 2A): the demo cases**

| Step | Case | Result |
| --- | --- | --- |
| 0 | F1 basics: put/get/atomics/barrier on every PE | all checks pass |
| 1 | C1 atomic counter, 3 × 10,000 | exactly 30,000 |
| 1 | C2 same with get + put | ~14,000 of 30,000 updates lost |
| 2 | C6 kill the PE holding the counter (sync) | still 30,000; detection 1 ms, longest stall 2 ms; replicas match |
| 3 | C8 kill the coordinator | PE 1 takes over after a ~140 ms backoff; exact |
| 4 | C9 network cut | majority continues in view 1; the cut PE gets `NO_QUORUM`, later `STALE_EPOCH` |
| 5 | C10 frozen 3 s | wakes up as a zombie, fenced with `STALE_EPOCH` |
| – | startup errors (C12a–d) | config typo, a peer that never starts, the same PE started twice, a PE number on the wrong machine: each gives a clear message naming the line, PE or port instead of hanging |

**Performance (Part 2B, one laptop over loopback; CSVs in `results/local/`)**

| Exp | Finding |
| --- | --- |
| P1 latency vs size | ~97 µs per put/get/fetch_add from 64 B to 32 KB (flat: the cost is the round trip); 147 µs at 256 KB, 331 µs at 1 MB |
| P2 one hop vs a server in the middle (64 B) | raw TCP 20 µs; plain gRPC direct 77 µs; **PGAS put 96 µs**; **gRPC through a cache-style server 157 µs**. PGAS is 1.6× faster than the server pattern on the same gRPC stack, and our library adds ~20 µs over bare gRPC. gRPC + protobuf itself costs ~57 µs over a raw socket |
| P7 replication cost | put 97 µs off → 194 µs sync (one extra hop to the backup) → 110 µs async. Counter throughput 7.8k ops/s off, 4.0k sync, 6.5k async |
| P8 ticket vs Bakery lock | ticket 1.5× faster at N = 2, 2.3× at N = 6 (1,142 vs 505 locks/s): O(1) vs O(N) remote reads |
| P9 barrier vs N | dissemination 122 µs (N = 2) → 594 µs (N = 8); a central barrier is a tie (114 → 569 µs). On one laptop all PEs share the CPU, so log N rounds give no gain up to 8 PEs; the gain is no single root |

**What determines whether PGAS is worth it?**
- PGAS pays off when processes touch *small pieces of shared state* often:
  counters, inventories, flags, locks, distributed tables. There a one-sided
  atomic (one round trip, no receiver code) beats a request to a server that
  must be written, run and replicated separately.
- PGAS also beats the server pattern on the same RPC stack: 96 µs vs 157 µs
  (P2), because it removes a hop. Across laptops, where a hop costs
  milliseconds instead of microseconds, the gap should grow.
- It does not pay off for bulk transfers, where a raw socket is 3–4× cheaper
  (P2), or for data that one process owns entirely.
- Sync replication doubles the cost of every write (P7). Choose it for data
  that must survive a crash, and async for everything else.

## 5. When to use PGAS, and when a central server

P2 shows that one hop through PGAS beats two hops through a server (96 µs vs
157 µs on the same gRPC stack). Speed is not the only criterion, though. A
central server (a database, Redis, a gRPC service) is the better design when:

1. **Clients come and go.** PGAS needs a fixed group: every PE is in the
   config, connects to every other at startup, and allocates the same heap in
   the same order. A web app with thousands of browsers, or an autoscaling
   fleet, needs one well-known address that anyone can join at any time.
2. **The data must outlive the processes.** In PGAS the data lives in the
   running processes' memory and is gone when the job ends. A server keeps it
   while its clients restart, redeploy or crash.
3. **Requests must be checked.** PGAS lets any PE write raw bytes into another
   PE's memory, with no authentication, permissions or validation. A server
   can enforce all of these, which is why a bank's ledger sits behind an API.
4. **Many readers share the same data.** With PGAS, a popular partition makes
   its owner a hot spot, and there is no caching layer. A server can cache and
   serve many readers.
5. **Different languages, teams or organisations are involved.** A server
   exposes a stable API (HTTP, gRPC, SQL). PGAS requires every participant to
   link the same library and agree on the exact memory layout.
6. **The network is wide or untrusted.** PGAS assumes a fast, trusted LAN or
   cluster with N² connections. Across data centres or the internet, a
   server with TLS and N connections is the practical choice.

PGAS is the better design for **a fixed group of cooperating processes
working on one job** (simulation, ML training, graph processing, parallel
analytics) that make frequent small updates to shared state (counters, flags,
locks, neighbour data), trust each other, and care about latency. There it
removes a network hop and the server as a single point of failure.

| Situation | Choose |
| --- | --- |
| Fixed set of processes, one job, tight coupling, small frequent updates | PGAS (1 hop) |
| Clients that come and go, data that must persist, access rules, many teams | Central server (2 hops) |

## 6. Dependencies

gRPC and protobuf (`brew install grpc pkg-config`) and a C++17 compiler.
Nothing else: no OpenMPI.

## 7. Limits

- At most 64 PEs, each connected to every other PE.
- `pgas_free` only frees the most recent block (stack order).
- k = 2: if a primary and its backup fail *at the same time*, that partition
  is lost (`PGAS_ERR_PEER_DOWN`). One failure at a time is fine (C6, C8).
- A removed PE cannot rejoin, and no new PE can be added while the job runs
  (see §8).
- An even split (e.g. 2 against 2) stops both halves. That is safe, but
  unavailable.
- No encryption or authentication.

## 8. Future work

**Adding a PE, or letting a removed one rejoin.** Today the group is fixed at
startup, as in OpenSHMEM, UPC and Chapel, and views can only shrink. The
pieces to grow the group already exist:

1. **Spare slots.** The config lists more PEs than start. The majority is
   still counted over the configured N, so quorum stays safe.
2. **JOIN.** The new PE dials every live PE (the transport would accept late
   connections) and sends `JOIN` to the coordinator.
3. **A view change that adds a member.** The same PROPOSE / PROMISE / COMMIT
   with `live | {new}` and a higher epoch.
4. **State transfer before it serves.**
   - Send the heap high-water mark and allocation hash, so that `pgas_malloc`
     offsets match.
   - Hand a rejoining PE its partition back with the existing `full_copy`
     (`R_BEGIN` … `R_END`), then commit a view where it hosts the partition
     again. Pending requests are rerouted by the existing resend logic, with
     duplicate suppression by request id.
   - Make the newcomer its predecessor's backup.

Epoch fencing already prevents two PEs from serving the same partition during
the hand-off. A zombie (C10) could restart with an empty heap and rejoin the
same way. Estimated size: 300–400 lines in `member.cpp` and
`transport_grpc.cpp`.

**Laptop-aware backup placement.** The ring places each backup on the next
PE, which may run on the same machine as its primary (`lab4`: PE 2 and PE 3
both run on laptop C). Choosing the next PE *on a different host* would let
the data survive the loss of a whole laptop.

**Incremental re-replication.** `full_copy` sends the whole used heap to a new
backup. Sending only the pages written since the last copy would make
recovery fast for large heaps.

## References

1. OpenSHMEM specification 1.5, 2020. http://www.openshmem.org
2. gRPC documentation, bidirectional streaming RPC. https://grpc.io/docs/what-is-grpc/core-concepts/
3. K. Gharachorloo et al., "Memory Consistency and Event Ordering in Scalable
   Shared-Memory Multiprocessors", ISCA 1990.
4. D. Hensgen, R. Finkel, U. Manber, "Two Algorithms for Barrier
   Synchronization", Int. Journal of Parallel Programming, 1988.
5. L. Lamport, "A New Solution of Dijkstra's Concurrent Programming Problem",
   CACM, 1974.
6. H. Garcia-Molina, "Elections in a Distributed Computing System", IEEE
   Trans. Computers, 1982.
7. L. Lamport, "Paxos Made Simple", ACM SIGACT News, 2001.
8. M. Burrows, "The Chubby Lock Service for Loosely-Coupled Distributed
   Systems", OSDI 2006.
9. D. Ongaro, J. Ousterhout, "In Search of an Understandable Consensus
   Algorithm (Raft)", USENIX ATC 2014.
10. R. van Renesse, F. Schneider, "Chain Replication for Supporting High
    Throughput and Availability", OSDI 2004.
