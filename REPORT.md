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

The deliverables are the library, 7 test programs covering cases C1–C12
(`make test`, 25 checks), and 2 benchmark programs covering experiments
P1–P10 (`make bench`). [IMPLEMENTATION.md](IMPLEMENTATION.md) explains each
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

C2 and C3 show that plain get + put races, exactly like normal memory. C4
shows the one case where a fence matters: data and flag on *different* PEs.

**Locks.**
- `pgas_set_lock` is a **ticket lock**: one remote `fetch_add` takes a
  ticket, then the PE polls `now_serving` with bounded backoff. It is FIFO and
  fair.
- We compare it with **Lamport's Bakery** [5], which needs only reads and
  writes. Bakery needs O(N) remote reads to enter and, on PGAS, fences between
  its writes (C5).
- The ticket lock survives a dead holder: the owner skips that PE's tickets
  when it leaves the view.

**Barrier.** A dissemination barrier [4]: ⌈log₂N⌉ rounds, no root.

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

All tests pass on one laptop (`make test`: 25/25, run twice in a row). The
three-laptop runs are next; commands are in the README.

**Correctness (Part 2A)**

| Case | Result |
| --- | --- |
| C1 atomic counter, 3 × 10,000 | exactly 30,000 |
| C2 get + put | ~14,000 of 30,000 updates lost |
| C3 inventory | CAS: exactly 1,000 sold. Naive: 1,765 sold out of 1,000 |
| C4 data/flag on different PEs | no fence: 23–29 of 100 rounds stale. Fence: 0 |
| C5 Bakery | with fences: 0 overlaps. Without: rare (1 in 6 runs locally) |
| C6 kill the PE holding the counter (sync) | still 30,000; detection 1 ms, longest stall 2 ms; replicas match |
| C7 same, async | 0 lost in our runs (bound: `async_queue`) |
| C8 kill the coordinator | PE 1 takes over after a ~140 ms backoff; exact |
| C9 network cut | majority continues in view 1; the cut PE gets `NO_QUORUM`, later `STALE_EPOCH` |
| C10 frozen 3 s | wakes up as a zombie, fenced with `STALE_EPOCH` |
| C11 5 PEs, two kills | still 30,000 after two view changes |
| C12 misuse | every error code correct; startup errors name the line, PE and port |

**Performance (Part 2B, one laptop over loopback; CSVs in `results/local/`)**

| Exp | Finding |
| --- | --- |
| P1 latency | ~96 µs per put/get/fetch_add up to 32 KB; 420 µs at 1 MB |
| P2 cost of the library | raw TCP 18 µs, raw TCP via a relay 36 µs, PGAS put 96 µs. The extra hop is one more round trip; the rest of our cost is gRPC + protobuf + threads |
| P3 chunk size | 1.0 GB/s with 64 KB chunks, 2.2 GB/s with 256 KB–1 MB, 1.95 GB/s with 4 MB |
| P4 pipelining | blocking 8.8k puts/s → `put_nbi` with 64 in flight 48.7k (5.5×) |
| P5 scaling | 17k → 26k ops/s from N = 2 to 6; one laptop's cores saturate |
| P6 hot spot | no difference on one laptop (CPU-bound): needs real machines |
| P7 replication cost | sync: put latency ×1.4–2, atomic throughput halves (7.8k → 3.9k). Async: ~7% |
| P8 ticket vs Bakery | ticket 1.5× faster at N = 2, 2.4× at N = 6 (O(1) vs O(N) remote reads) |
| P9 barrier | 127 µs (N = 2) → 523 µs (N = 8) |
| P10 failover time | silent failure: detection = `suspect_timeout_ms` (505 / 1003 / 2005 ms); the view change and promotion add < 2 ms. `kill -9`: 1–6 ms, because the closed socket is noticed at once |

**What determines whether PGAS is worth it?**
- PGAS pays off when processes touch *small pieces of shared state* often:
  counters, inventories, flags, locks, distributed tables. There a one-sided
  atomic (one round trip, no receiver code) beats a request to a server that
  must be written, run and replicated separately.
- It does not pay off for bulk transfers, where a raw socket is 3–4× cheaper
  (P2), or for data that one process owns entirely.
- Sync replication doubles the cost of every write (P7). Choose it for data
  that must survive a crash, and async for everything else.

## 5. Dependencies

gRPC and protobuf (`brew install grpc pkg-config`) and a C++17 compiler.
Nothing else: no OpenMPI.

## 6. Limits

- At most 64 PEs, each connected to every other PE.
- `pgas_free` only frees the most recent block (stack order).
- k = 2: if a primary and its backup fail *at the same time*, that partition
  is lost (`PGAS_ERR_PEER_DOWN`). One failure at a time is fine (C11).
- A removed PE cannot rejoin; restart the job.
- An even split (e.g. 2 against 2) stops both halves. That is safe, but
  unavailable.
- No encryption or authentication.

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
