<!--
UPDATE GUIDE (for whoever, or whichever Claude session, fills in the numbers):

Two kinds of markers appear in the text. Every marker must be gone before submission.

  ⟦1L: what⟧   A single-laptop number. The value printed next to it is a DRAFT
               from an earlier run. After the final run on one laptop, replace the
               draft with the new value and delete the marker.
               Source: `make bench` -> results/local/P1,P2,P7,P8,P9.csv (p50 values);
                       `make test` -> build/logs/*.log (C6 stall, C8 view change, C9 detection).

  ⟦3L: what⟧   A three-laptop result that doesn't exist yet. Replace the whole marker.
               Source: results/lab/*.csv (README "Benchmarks", run with scripts/labrun)
                       and the output of scripts/demo_A.sh / demo_B.sh / demo_C.sh.

To list every marker that is left:   grep -n "⟦" report/Mini2_Report.md
Figures: [FIGURE …] lines mark where a chart from the results slide goes.
-->

# CMPE 275 Mini 2 Report: PGAS with Remote Procedures over gRPC

*Team: Aishwarya Hiremath, Disha Jadav, Surbhi Singh*

**Abstract.** We present `libpgas`, a partitioned global address space (PGAS)
library in the style of OpenSHMEM. Every remote memory operation in it is carried
as a remote procedure call over gRPC. The library provides one-sided put, get and
atomic operations, release consistency, locks and barriers. It also provides
replication, failure detection and majority-based membership, so that a job
continues with exact data when a process fails. On a single machine, a one-hop
PGAS put completes in 101 µs ⟦1L: P2 pgas_put 64 B⟧, compared with 167 µs
⟦1L: P2 grpc_via_server 64 B⟧ for the same message relayed through a central
server, which is the access pattern of a cache such as Redis. A shared counter
remained exact while the process holding it was killed, with a maximum stall of
2 ms ⟦1L: C6 longest stall⟧. Synchronous replication doubles the cost of a
write; asynchronous replication adds 18% ⟦1L: P7 async vs off⟧.
⟦3L: one sentence summarising the three-laptop results⟧

## 1. Introduction

A common way for distributed processes to share state is through a central
server. If process A needs to share a value with process B, A writes it to a cache
server such as Redis and B reads it from there. Every exchange therefore takes two
network hops, and the server is a single point of failure that must itself be
deployed, operated and replicated.

A **partitioned global address space** (PGAS) [1][18] removes the intermediary.
Each process (a **processing element**, or PE) owns one partition of a shared
memory. Any PE can read, write or atomically update another PE's partition
directly, in one hop, without the owner's program taking part. This is the model
defined by OpenSHMEM [1]. Ordinary laptops have no RDMA hardware, so in our library
each remote access is carried as a **remote procedure call** over gRPC [2]: a
handler on the owner applies the request to its memory and replies [16].

This report addresses three questions:

- **RQ1.** How does a one-hop PGAS access compare with the two-hop central-server
  pattern, and what does the RPC layer cost?
- **RQ2.** What consistency and synchronization guarantees do correct programs
  need, and what do they cost?
- **RQ3.** What does it cost to keep the shared memory correct and available when
  a process or machine fails?

## 2. System design

### 2.1 Symmetric heap

Each PE maps a heap of the same size. `pgas_malloc` is a bump allocator called in
the same order on every PE, so it returns the same offset on every PE without
exchanging messages. A remote address is the pair (PE, offset). The barrier also
compares a hash of each PE's allocation history. A program that allocates
differently on different PEs therefore receives `PGAS_ERR_HEAP_MISMATCH` instead
of silently corrupting memory.

### 2.2 Remote memory access as RPC over gRPC

To the application, put, get and the atomic operations are memory operations.
Underneath, each one is a request and reply on a **single long-lived gRPC
bidirectional stream per pair of PEs**, carrying protobuf messages. A reader thread
on the owner applies the request to its heap and replies, so the owner's
application never calls receive. The operation is one-sided from the program's
point of view, although the owner's CPU still runs the handler.

We chose a long-lived stream over one unary call per operation for two reasons:
- A stream delivers messages in order, which keeps puts to the same PE ordered
  without extra protocol.
- It avoids the cost of setting up a call for every operation.

The library uses no JSON and no OpenMPI. Its only dependencies are gRPC with
protobuf and a C++17 compiler.

### 2.3 Consistency model

We adopt release consistency, as OpenSHMEM does [1][3]. Ordinary operations are
fast and only weakly ordered; the programmer orders them explicitly where needed.

| Construct | Guarantee |
| --- | --- |
| plain put and get | ordered per target PE; not ordered across different PEs |
| `quiet` / `fence` | wait until earlier writes have been acknowledged |
| `barrier_all` | `quiet`, and all PEs have arrived |
| atomics (`fetch_add`, compare-and-swap) | linearizable per word: executed at the owner under its partition lock |

### 2.4 Locks and barrier

`pgas_set_lock` is a **ticket lock** [11]. One remote `fetch_add` obtains a ticket,
after which the PE polls `now_serving` with bounded backoff. It is first-come,
first-served and fair. For comparison we also implemented **Lamport's Bakery
algorithm** [5], which uses only reads and writes. The barrier is a
**dissemination barrier** [4][11] with ⌈log₂N⌉ rounds and no root PE. We compare
it with a central barrier in which every PE reports to PE 0.

## 3. Fault tolerance

### 3.1 Failure model

We assume crash and omission failures: a process may stop, freeze, or lose its
network connection. Byzantine (malicious) behaviour is out of scope.

### 3.2 Mechanisms

| Problem | Mechanism | Basis |
| --- | --- | --- |
| Detecting a failure | heartbeats every 200 ms; a PE is suspected after `suspect_timeout_ms` of silence, or immediately when its gRPC stream closes | heartbeat failure detectors [15] |
| Choosing a coordinator | the lowest live PE; when the coordinator itself fails, the next PE takes over after a random 50–200 ms delay | lowest-ID rule, as in the Bully algorithm [6] |
| Agreeing on membership | PROPOSE / PROMISE / COMMIT, requiring a **majority of the original N** | Paxos-style [7]; view changes as in Viewstamped Replication [13][14] |
| Preventing split brain | a PE that cannot reach a majority stops with `NO_QUORUM` | quorum intersection; CP in CAP terms [19] |
| Stopping a returning stale owner | every message carries the view epoch; old epochs are rejected with `STALE_EPOCH`; serving also requires a majority lease | fencing tokens [20] and leases [8][12] |
| Preserving data | primary-backup with two copies; the backup is the next live PE; synchronous or asynchronous | primary-backup [17], chain replication [10] |
| Taking over | promote the backup, copy the partition to a new backup, resend pending requests | view change [14] |
| Avoiding duplicate updates | every request carries (writer, sequence number); a replicated table returns the saved result for a resend | at-most-once RPC [16] |

[FIGURE: replication ring A·PE 0 → B·PE 1 → C·PE 2 → A, "each PE keeps a backup of the PE before it" (same as the current report)]

Each PE stores a backup of the preceding PE's partition. When a PE fails, its
successor already holds an up-to-date copy and becomes the new owner. It then
copies the partition to a new backup, so that the system can survive a later
failure.

### 3.3 Design rationale

A consensus protocol such as Raft [9] could replicate every write. However, each
write would then need a majority vote, two or more round trips, and copies on a
majority of the N nodes. We apply majority agreement only to **membership
changes**, which are rare. An ordinary write costs one additional hop under
synchronous replication and none under asynchronous replication. Majority
agreement on membership is what makes the inexpensive data path safe: within any
epoch, each partition has exactly one owner.

## 4. Experimental setup

| | Single machine | Multiple machines |
| --- | --- | --- |
| Hardware | Apple M1 MacBook, 8 GB | ⟦3L: the three laptop models (`sysctl -n machdep.cpu.brand_string`)⟧ |
| Network | loopback (127.0.0.1) | ⟦3L: router + wired Ethernet; average RTT from `ping -c 20`⟧ |
| PE placement | all PEs on one machine | ⟦3L: one PE per laptop (lab3); four PEs, two on laptop C (lab4, for C6); two per laptop (lab6, for P8/P9 at 6 PEs)⟧ |

**Correctness** is evaluated with four test programs (`basics`, `counter`,
`stayalive`, `bakery`). They cover the demo cases F1, C1, C2, C6, C8, C9 and C10,
plus four startup-error checks (C12a–d). `make test` runs 14 checks; the suite
passed 14 of 14 ⟦1L: rerun `make test` before submission⟧. **Performance** is
evaluated with two benchmark programs (`bench` and `relay`) covering experiments
P1, P2, P7, P8 and P9 (`make bench`). Latencies are reported as medians (p50);
p99 values were also recorded. Raw results are stored as CSV files in
`results/`.

To answer RQ1, experiment P2 sends the same 64-byte payload along four paths:
1. raw TCP (a lower bound);
2. plain gRPC to the destination (one hop);
3. a PGAS put (one hop);
4. plain gRPC relayed through a central server process (two hops).

The three gRPC paths use the same protobuf message and the same kind of
bidirectional stream, so only the hop count differs. The relay models the
cache-server pattern without the extra processing a real cache would do.

## 5. Results

### 5.1 PGAS compared with a central server (RQ1)

[FIGURE: P2 bar chart "Round trip of a 64-byte message (median)": raw TCP / plain gRPC / our PGAS put / gRPC via server, regenerated with the final numbers]

**Analysis.**

- **One hop is faster than the central-server pattern.** A PGAS put completes in
  101 µs ⟦1L: P2 pgas_put⟧, compared with 167 µs ⟦1L: P2 grpc_via_server⟧ when the
  same message is relayed through a server, a reduction of about 40%
  ⟦1L: recompute⟧. In addition, the PGAS design has no separate server to deploy
  or replicate.
- **gRPC accounts for most of the per-operation cost.** A plain gRPC round trip
  (79 µs ⟦1L: P2 grpc_direct⟧) costs about 62 µs ⟦1L: recompute⟧ more than raw
  TCP (17 µs ⟦1L: P2 tcp_direct⟧). The extra time goes to protobuf encoding,
  HTTP/2 framing and gRPC's internal threads.
- **The PGAS layer itself adds about 20 µs** ⟦1L: recompute⟧ over plain gRPC, for
  owner lookup, request bookkeeping and applying the operation to the heap.
- On a network with a round-trip time of ⟦3L: measured RTT⟧, gRPC's fixed cost
  would be only a small part of each operation. Section 5.6 tests this
  expectation.

### 5.2 Correctness under concurrency (RQ2)

| Case | Result |
| --- | --- |
| C1 atomic counter, 3 PEs × 10,000 | exactly **30,000** |
| C2 same counter using get + put | about **14,000 of 30,000** updates lost ⟦1L: C2 log⟧ |
| C12a–d startup errors (configuration typo, a peer that never starts, the same PE started twice, a PE number whose address is on another machine) | each produces a clear error naming the line, PE or port, instead of hanging |

**Analysis.**

- **Atomic operations are necessary for shared updates.** With get + put, about
  half of the counter updates were lost (C2), exactly as with unsynchronized
  shared memory. A single remote atomic per update removes the error (C1).

### 5.3 Performance of the primitives

| Exp | Measurement | Result |
| --- | --- | --- |
| P1 | latency versus message size | about **98 µs** ⟦1L: P1 put 64 B–32 KB⟧, flat up to 32 KB; **367 µs** ⟦1L: P1 put 1 MB⟧ at 1 MB |
| P8 | ticket lock versus Bakery | ticket lock **2.1×** ⟦1L: P8 ticket/bakery locks_per_s at N = 6⟧ faster at N = 6 |
| P9 | dissemination versus central barrier | N = 2: 122 vs 114 µs; N = 4: 240 vs 235 µs; N = 8: 594 vs 569 µs ⟦1L: P9 p50⟧ |

[FIGURE: latency versus message size (P1), as on the slide]
[FIGURE: ticket lock versus Bakery, locks/s at 2, 4 and 6 PEs (P8), as on the slide]
[FIGURE: barrier time, dissemination versus central at 2, 4 and 8 PEs (P9), as on the slide]

**Analysis.**

- **Latency is dominated by the fixed per-message cost.** It stays near 98 µs up
  to 32 KB. Only beyond that does copying the data become significant (P1).
- **The ticket lock outperforms Bakery because it reads a single word.** Bakery
  must read every other PE's `choosing` and `number` entries, which costs O(N)
  remote reads per acquisition. The ticket lock is 2.1× ⟦1L⟧ faster at N = 6, and
  the gap grows with N overall, though not at every step (P8).
- **The dissemination barrier performs about the same as a central barrier up to
  N = 8 on one machine.** In an additional single-machine run with 10–15 PEs, the
  central barrier was faster, because all PEs share the same CPU cores. The
  dissemination barrier's advantage is structural: it has no single root that
  receives every arrival. Whether this helps across machines is tested in
  Section 5.6 (P9).
- **Single-machine results are limited** because all PEs share the same CPU and
  the network is loopback. Section 5.6 repeats the measurements across
  laptops.

### 5.4 Behaviour under failure (RQ3)

| Case | Result |
| --- | --- |
| C6 kill the PE holding the counter (synchronous replication) | counter still **30,000**; detected in 1 ms; longest stall 2 ms ⟦1L: C6 FAILOVER line; a recent run showed 11 ms, so report the range⟧; replicas identical |
| C8 kill the coordinator | PE 1 takes over after a random 50–200 ms backoff (78 ms in our latest run ⟦1L: C8 FAILOVER view change⟧); counter **20,000 = expected 20,000**, because the killed coordinator's own increments die with it |
| C9 network partition | the majority continues in view 1; the isolated PE reports `NO_QUORUM`, later `STALE_EPOCH` |
| C10 PE frozen (3 s in `make test`, 6 s in the demo) | on resuming it detects its own pause and is fenced with `STALE_EPOCH` |

### 5.5 Cost of fault tolerance (RQ3)

[FIGURE: P7 bar chart "Replication: write latency off / sync / async", regenerated with the final numbers]

**Analysis.**

- **Synchronous replication doubles the cost of a write**: 100 µs to 201 µs
  ⟦1L: P7 off/sync put 64 B⟧, because each write waits for a second hop to the
  backup. Asynchronous replication adds 18% ⟦1L: P7 async⟧ (118 µs). Atomic
  counter throughput with three PEs is 7,785 ops/s with replication off, 3,860
  with synchronous and 7,222 with asynchronous ⟦1L: P7 counter_ops⟧. Reads are
  unaffected.
- **Failover time is set by detection time.**
  - A killed process is detected within 1 ms ⟦1L: C6⟧, because the operating
    system closes its connections.
  - A frozen process or a network cut is detected only when `suspect_timeout_ms`
    expires: about 1,002 ms with the default of 1,000 ms ⟦1L: C9 "suspect PE 2"
    line⟧.
  - Once a failure is detected, the view change and promotion take about 1 ms.
    The exception is when the coordinator itself fails: the 50–200 ms takeover
    backoff is then added (C8).
  - A shorter timeout gives faster failover, at the risk of false suspicions on
    unreliable networks.

### 5.6 Results across multiple machines

⟦3L: brief description of the three-laptop run: number of machines, network, measured RTT and PE placement⟧

| Test / experiment | Single machine | Multiple machines |
| --- | --- | --- |
| Demo steps 0–5 (F1, C1, C2, C6, C8, C9, C10) via `scripts/demo_A/B/C.sh` | 14 / 14 checks (`make test`) | ⟦3L: steps passed⟧ |
| C1 atomic counter | 30,000 exact | ⟦3L⟧ |
| C6 kill the counter's PE (synchronous) | 30,000; detected in 1 ms | ⟦3L: counter, detection, longest stall⟧ |
| C8 kill the coordinator | PE 1 takes over; exact | ⟦3L: view change time⟧ |
| C9 network partition | majority continues; isolated PE `NO_QUORUM` | ⟦3L: also note if the real cable pull was tried⟧ |
| C10 frozen PE | fenced with `STALE_EPOCH` | ⟦3L⟧ |
| P1 latency, small messages | ~98 µs ⟦1L⟧ | ⟦3L⟧ |
| P2 raw TCP / gRPC / PGAS put / via server | 17 / 79 / 101 / 167 µs ⟦1L⟧ | ⟦3L⟧ |
| P7 write latency: off / sync / async | 100 / 201 / 118 µs ⟦1L⟧ | ⟦3L⟧ |
| P8 ticket vs Bakery, largest N | 2.1× at N = 6 ⟦1L⟧ | ⟦3L⟧ |
| P9 dissemination vs central, largest N | 594 vs 569 µs at N = 8 ⟦1L⟧ | ⟦3L⟧ |

**Analysis.**

- ⟦3L: Did one hop keep its advantage over the central server across the network,
  and did gRPC's fixed cost become a small fraction of the round trip?⟧
- ⟦3L: Did the dissemination barrier or the ticket lock behave differently when
  the PEs were on separate machines?⟧
- ⟦3L: How did failure detection, failover and fencing behave across machines?⟧

## 6. Discussion

**When is PGAS worthwhile?** PGAS is most effective when processes frequently
access **small items of shared state**, such as counters, flags, locks and
distributed tables. A one-sided atomic needs one round trip and no code on the
receiving side. The central-server pattern needs two hops and a separate service
to operate and replicate. PGAS is less suitable for **bulk data**: at 1 MB a raw
socket took 99 µs against 337 µs for a PGAS put ⟦1L: P2 tcp_direct and pgas_put
at 1 MB⟧. It is also less suitable for data used by a single process.

**Cost of adopting gRPC.** gRPC provides tested framing, generated message code
and a path to TLS. It reduces the transport code we maintain to a 21-line
`.proto` file plus a thin wrapper. Its costs are:
- a fixed overhead of about 62 µs ⟦1L: recompute⟧ per round trip over raw TCP
  (P2);
- a substantial dependency: on macOS it needs seven Homebrew packages (about
  94 MB) and loads 87 shared libraries, which must be at compatible versions on
  every machine.

The `.proto` file could generate stubs in other languages. However, the heap,
atomics and membership logic are written in C++, so another language would use
the library through its C API, not through gRPC alone.

**Consistency and fault-tolerance trade-offs.**
- Release consistency keeps ordinary operations fast, but makes the programmer
  responsible for using atomics and fences correctly (C1–C2).
- Synchronous replication is appropriate for data that must survive a crash: no
  acknowledged write is lost.
- Asynchronous replication costs much less, but keeps the backup up to
  `async_queue` writes behind. A crash of the primary, whether of the process or
  of the whole machine, can lose those acknowledged writes.
- Restricting majority agreement to membership changes keeps the common write
  path inexpensive.

## 7. Limitations and future work

**Limitations**

- At most 64 PEs, each connected to every other PE.
- `pgas_free` releases only the most recently allocated block (stack order).
- Two copies of each partition: if an owner and its backup fail
  **simultaneously**, that partition is lost. A single failure is tolerated, and
  re-replication restores two copies before the next one (C6, C8). Two failures
  one after another are not tested in the current suite.
- Backup placement does not know which PEs share a machine. With two PEs on one
  laptop (lab4), a partition and its backup can sit on the same laptop, and losing
  that laptop loses the partition.
- The group is fixed at startup: a removed PE cannot rejoin, and no new PE can be
  added; the job must be restarted.
- An even split (for example, 2 against 2) halts both halves. This is safe, but
  unavailable.
- Writes through a plain C pointer into a PE's own heap bypass the library and
  are not replicated.
- No encryption or authentication.

**Future work**

- **Adding a PE, or letting a removed PE rejoin.**
  - A JOIN message, plus a view change that adds a member, using the same
    PROPOSE / PROMISE / COMMIT.
  - State transfer before the new PE serves anything: the heap layout, then
    hand-over of its partition with the existing full-copy mechanism. Epoch
    fencing already prevents two owners during the hand-over.
- **Backup placement by machine.** Choose the next PE *on a different laptop* as
  the backup.
- **Incremental re-replication.** Copy only the pages written since the last copy,
  instead of the whole used heap.
- **TLS** through gRPC's built-in support.

## 8. Conclusion

We implemented a PGAS library in which every remote memory operation is a
remote procedure call over gRPC, and evaluated it for latency, correctness and
fault tolerance.
- A one-hop PGAS put was about 40% ⟦1L⟧ faster than relaying the same message
  through a central server, and the PGAS layer added only about 20 µs ⟦1L⟧ over
  plain gRPC.
- Remote atomics were necessary and sufficient for correct shared updates.
- By using majority agreement only for membership changes, and epoch fencing for
  everything else, the library kept a shared counter exact while processes were
  killed, partitioned and frozen. The cost was doubled write latency under
  synchronous replication.
- ⟦3L: one sentence on the multi-machine results⟧

Our results indicate that PGAS over RPC is well suited to small, frequently
shared state, but not to bulk data transfer. In a distributed setting, the
network round trip, not the library, determines performance, and the system must
be designed to tolerate uncertainty about which processes are alive.

## References

1. OpenSHMEM Specification 1.5, 2020. http://www.openshmem.org
2. gRPC documentation, Core concepts: bidirectional streaming RPC. https://grpc.io/docs/what-is-grpc/core-concepts/
3. K. Gharachorloo, D. Lenoski, J. Laudon, P. Gibbons, A. Gupta, J. Hennessy, "Memory Consistency and Event Ordering in Scalable Shared-Memory Multiprocessors", ISCA 1990.
4. D. Hensgen, R. Finkel, U. Manber, "Two Algorithms for Barrier Synchronization", *International Journal of Parallel Programming* 17(1), 1988.
5. L. Lamport, "A New Solution of Dijkstra's Concurrent Programming Problem", *Communications of the ACM* 17(8), 1974.
6. H. Garcia-Molina, "Elections in a Distributed Computing System", *IEEE Transactions on Computers* C-31(1), 1982.
7. L. Lamport, "Paxos Made Simple", *ACM SIGACT News* 32(4), 2001.
8. M. Burrows, "The Chubby Lock Service for Loosely-Coupled Distributed Systems", OSDI 2006.
9. D. Ongaro, J. Ousterhout, "In Search of an Understandable Consensus Algorithm (Raft)", USENIX ATC 2014.
10. R. van Renesse, F. Schneider, "Chain Replication for Supporting High Throughput and Availability", OSDI 2004.
11. J. Mellor-Crummey, M. Scott, "Algorithms for Scalable Synchronization on Shared-Memory Multiprocessors", *ACM Transactions on Computer Systems* 9(1), 1991.
12. C. Gray, D. Cheriton, "Leases: An Efficient Fault-Tolerant Mechanism for Distributed File Cache Consistency", SOSP 1989.
13. B. Oki, B. Liskov, "Viewstamped Replication: A New Primary Copy Method to Support Highly-Available Distributed Systems", PODC 1988.
14. B. Liskov, J. Cowling, "Viewstamped Replication Revisited", MIT Technical Report MIT-CSAIL-TR-2012-021, 2012.
15. T. Chandra, S. Toueg, "Unreliable Failure Detectors for Reliable Distributed Systems", *Journal of the ACM* 43(2), 1996.
16. A. Birrell, B. Nelson, "Implementing Remote Procedure Calls", *ACM Transactions on Computer Systems* 2(1), 1984.
17. N. Budhiraja, K. Marzullo, F. Schneider, S. Toueg, "The Primary-Backup Approach", in S. Mullender (ed.), *Distributed Systems*, 2nd ed., Addison-Wesley, 1993.
18. M. De Wael, S. Marr, B. De Fraine, T. Van Cutsem, W. De Meuter, "Partitioned Global Address Space Languages", *ACM Computing Surveys* 47(4), 2015.
19. S. Gilbert, N. Lynch, "Brewer's Conjecture and the Feasibility of Consistent, Available, Partition-Tolerant Web Services", *ACM SIGACT News* 33(2), 2002.
20. M. Kleppmann, "How to do distributed locking", 2016. https://martin.kleppmann.com/2016/02/08/how-to-do-distributed-locking.html

## Further reading (introductory explanations)

These are tutorials, articles and videos that explain each mechanism more gently
than the papers above.

**PGAS and OpenSHMEM**
- Intel, "Manage your memory address space with OpenSHMEM": https://community.intel.com/t5/Blogs/Tech-Innovation/Tools/Manage-Your-Memory-Address-Space-with-OpenSHMEM/post/1478126
- SC12 PGAS tutorial (NERSC): https://www.nersc.gov/assets/pubs_presos/SCTutorialPGAS2012.pdf

**Release consistency**
- Wikipedia, "Release consistency": https://en.wikipedia.org/wiki/Release_consistency
- University of Rochester, consistency models lecture: https://www.cs.rochester.edu/users/faculty/sandhya/csc258/lectures/consistency_models.pdf

**Ticket lock and Bakery**
- CoffeeBeforeArch, "Spinlocks, part 6" (ticket lock): https://coffeebeforearch.github.io/2020/11/07/spinlocks-6.html
- LWN, "Ticket spinlocks": https://lwn.net/Articles/267968
- GeeksforGeeks, "Bakery Algorithm in Process Synchronization": https://www.geeksforgeeks.org/bakery-algorithm-in-process-synchronization
- Educative, "What is Lamport's bakery algorithm?": https://educative.io/answers/what-is-the-lamports-bakery-algorithm

**Failure detection and coordinator election**
- GeeksforGeeks, "How can heartbeats detection provide a solution to network failures in distributed systems": https://www.geeksforgeeks.org/?p=968977
- ByteByteGo, "How do we detect node failures in distributed systems?": https://bytebytego.com/guides/how-do-we-detect-node-failures-in-distributed-systems/
- GeeksforGeeks, "Bully Algorithm in Distributed System": https://www.geeksforgeeks.org/?p=1068338
- Rutgers CS 417, notes on election algorithms: https://people.cs.rutgers.edu/pxk/417/notes/elections.html

**Paxos and Raft**
- Medium, "Paxos algorithm": https://medium.com/paxos-algorithm/paxos-algorithm-71b76aaeb6b
- Rutgers CS 417, "Understanding Paxos": https://people.cs.rutgers.edu/~pxk/417/notes/paxos.html
- The Secret Lives of Data, animated Raft walkthrough: http://thesecretlivesofdata.com/raft/

**Split brain and fencing**
- Medium (Nerd for Tech), "Split brain in distributed systems": https://medium.com/nerd-for-tech/split-brain-in-distributed-systems-252b0d4d122e
- DEV, "How Kafka applies zombie fencing": https://dev.to/oleg_potapov/how-kafka-applies-zombie-fencing-1o6e

**Primary-backup, view changes and chain replication**
- freeCodeCamp, "Viewstamped Replication Revisited: a summary": https://www.freecodecamp.org/news/viewstamped-replication-revisited-a-summary-144ac94bd16f/
- Medium (Level Up Coding), "Deep dive into primary/secondary replication for fault tolerance": https://levelup.gitconnected.com/deep-dive-into-primary-secondary-replication-for-fault-tolerance-6ba203b06901
- M. Demirbas, blog post on chain replication: https://muratbuffalo.blogspot.com/2011/02/chain-replication-for-supporting-high.html

**Duplicate suppression (request ids)**
- Apache Kudu design document, "RPC retry and failover": https://apache.googlesource.com/kudu/+/a51eab0a83b28fa2e713f3cee1f0b7a7106887e9/docs/design-docs/rpc-retry-and-failover.md

**Video lecture series**
- M. Kleppmann, *Distributed Systems* (University of Cambridge, 8 lectures on YouTube; links and lecture notes): https://martin.kleppmann.com/2020/11/18/distributed-systems-and-elliptic-curves.html
- MIT 6.824 / 6.5840 *Distributed Systems* lectures: https://pdos.csail.mit.edu/6.824/
