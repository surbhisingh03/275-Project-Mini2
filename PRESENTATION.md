# PGAS with remote procedures

Slide outline and demo run order (about 15 minutes). Details are in
IMPLEMENTATION.md §6; the commands are in the README table.

---

## 1. The idea

**One process writes into another one's memory. The other one never calls receive.**

- OpenSHMEM-style API: `pgas_malloc`, `put`, `get`, `fetch_add`, `compare_swap`, locks, barrier
- Every remote access is a gRPC call with protobuf (no JSON, no OpenMPI)
- 3 laptops, one shared heap, each laptop owns a partition
- vs a cache server: one hop instead of two, and no single server that can die

## 2. How a put travels

```
PE 0 app: pgas_put(x, buf, 8, 2)
   -> gRPC stream 0<->2: PUT {seq, offset, data}
PE 2 library thread: copy into heap -> copy to backup PE 0 -> PUT_ACK
PE 0 app: returns
```

The program on PE 2 does nothing. One-sided for the app; a library thread
does the copy, because laptops have no RDMA hardware.

## 3. Consistency: fast by default, ordered when you ask

| Use | When |
| --- | --- |
| plain put / get | fast; ordered per target, races like normal memory |
| atomics | exact, executed at the owner |
| fence / quiet / barrier | wait until your writes have landed |
| lock | ticket lock: fair, one round trip to take |

**Demo:** C1 (30,000 exact) vs C2 (≈half lost) → C3 inventory (CAS vs oversell) → C4 (no fence: ~25 % stale; fence: 0)

## 4. When a machine dies

| Step | Mechanism |
| --- | --- |
| notice | heartbeats (200 ms), suspect after 1 s, or at once when the stream closes |
| decide | coordinator = lowest live PE (Bully) |
| agree | PROPOSE / PROMISE / COMMIT, majority of the original N (Paxos-style) |
| keep the data | primary-backup, backup on the next PE, sync or async |
| take over | promote the backup, re-copy to a new backup, resend; duplicates suppressed by request id |

**Demo:** C6 kill PE 3 → still 30,000, replicas MATCH, stall 2 ms → C8 kill the coordinator → PE 1 takes over

## 5. The hard cases

- **Network split (C9):** both sides think the other is dead. Only the majority continues; the minority gets `NO_QUORUM`. No split brain.
- **Zombie (C10):** a frozen PE wakes up still thinking it is primary. The epoch on every message plus leases → `STALE_EPOCH`.
- **Two failures (C11):** 5 PEs, kill two in a row, still exact (re-replication in between).

**Demo:** C9 with `--cut`, or pull laptop C's cable → C10 with `--pause`

## 6. Numbers (one laptop; laptop numbers to add)

| | |
| --- | --- |
| raw TCP / TCP via a relay / PGAS put (8 B) | 18 / 36 / 96 µs |
| `put_nbi` pipelining (64 in flight) | 5.5× blocking |
| sync replication | atomic throughput ½; async ≈ free |
| ticket vs Bakery lock, N = 6 | 2.4× faster |
| failover time | = suspect timeout for a silent failure; 1–6 ms for `kill -9` |

## 7. Why this design

- **Not Raft everywhere:** a majority vote per write = 2+ round trips. We vote only on membership changes.
- **A stream, not a unary call per operation:** ordering per PE pair for free, no per-call setup.
- **Ticket lock, not Bakery:** O(1) vs O(N) remote reads, and Bakery needs fences on PGAS.
- **CP, not AP:** the minority stops rather than diverge.

## Demo checklist

1. All 3 laptops: same commit, `make`, IPs in `lab/*.conf`, firewall allowed.
2. `scripts/labrun lab/lab3.conf ./build/basics`: smoke test.
3. C1 → C2 → C3/C3n → C4n/C4 → C6 → C8 → C9 → C10 → C12 (startup errors last).
4. Add `PGAS_TRACE=1` to one run (e.g. C1 with 2 iterations) to show the step-by-step trace.
