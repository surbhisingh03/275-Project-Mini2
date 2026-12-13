# Implementation guide

This guide is for anyone in the team, or a reviewer, who wants to know:
- what the library does,
- how each part works inside,
- and what each demo scenario shows and why.

Section 6 is the scenarios; read it before the demo. Commands for the three
laptops are in [README.md](README.md). The numbers and the surprises we hit
along the way are in [findings.md](findings.md).

Contents
1. The idea in one example
2. Architecture: processes, threads, messages
3. Features (F1–F10, F13) and where they live
4. How each mechanism works
5. How to read the output
6. Demo scenarios C1–C12, step by step
7. Performance experiments P1–P10
8. File by file
9. Questions we may get

---

## 1. The idea in one example

Three laptops run one program each. Each process is a *PE* (processing
element), numbered 0, 1 and 2. Every PE has a 64 MB *symmetric heap*, and all
PEs allocate from it in the same order:

```c
pgas_init(NULL);                              // reads $PGAS_CONFIG
int64_t *counter = pgas_malloc(8);            // same offset on every PE
pgas_barrier_all();
for (int i = 0; i < 10000; i++)
    pgas_fetch_add(counter, 1, 2);            // +1 on PE 2's copy of counter
pgas_barrier_all();
```

PE 0 and PE 1 add to the counter that lives in PE 2's memory. PE 2's program
never calls "receive": the PGAS library on PE 2 serves the request in the
background. That is what *one-sided* means. The caller names a remote address,
written as (PE, pointer), and reads, writes or updates it directly.

Underneath, each remote access is a **remote procedure call over gRPC**, using
protobuf messages ([proto/pgas.proto](proto/pgas.proto)). Each part has a
clear role:
- PGAS is the programming model the application sees.
- gRPC is the transport between laptops.
- The library turns one into the other.

Laptops have no RDMA hardware, so a thread on the target does the memory copy.
The operation is one-sided for the application, not for the CPU.

---

## 2. Architecture

```
 Laptop A (PE 0)                       Laptop B (PE 1)                Laptop C (PE 2)
+----------------------------------+
| application thread               |
|   pgas_put / get / fetch_add ... |
|----------------------------------|     one gRPC bidirectional stream per pair of PEs
| rma.cpp    check, route, retry   |<===================>  PE 1  <=================>  PE 2
| memory.cpp serve, replicate      |<============================================>
| coll.cpp   barrier               |
| member.cpp heartbeats, views     |   (the lower-numbered PE dials, the higher one accepts)
| transport_grpc.cpp               |
|   per peer: reader + writer thread
|   tick thread (every 10 ms)      |
|   async replication sender       |
|----------------------------------|
| symmetric heap (64 MB, mmap)     |  PE 0's partition, plus a backup of PE 2's partition
+----------------------------------+  when replication is on (the backup is a 2nd mmap)
```

**Threads in each PE**
- **Application thread(s).** These call the API. A blocking call sends a
  request and waits on a condition variable for the reply.
- **Reader thread, one per peer.** It receives packets and handles them
  directly: it writes into the heap, runs the atomic, and sends the reply. It
  never waits for the application.
- **Writer thread, one per peer.** It drains a send queue onto the gRPC stream.
  The queue keeps every send call non-blocking for the caller, and messages to
  one peer stay in order.
- **Tick thread (every 10 ms).** It sends heartbeats, checks timeouts, drives
  view changes and resends slow requests.
- **Replication sender.** Used only with `ack_mode = async`. It drains the
  queue of backup updates.

**The message.** Everything is one protobuf `Packet`:

| Field | Meaning |
| --- | --- |
| `op` | message type (below) |
| `src` | sender PE |
| `epoch` | sender's view number |
| `lpe` | partition being addressed |
| `code` | error code |
| `seq` | request id |
| `offset` | heap offset |
| `a`, `b` | operands |
| `data` | payload bytes |

The `op` values:
- `HELLO`, `HEARTBEAT`, `BYE`
- `PUT`, `PUT_ACK`, `GET`, `GET_REPLY`, `ATOMIC`, `ATOMIC_REPLY`
- `COLL` (barrier signals)
- `SUSPECT`, `PROPOSE`, `PROMISE`, `COMMIT`, `STALE` (membership)
- `REPLICA`, `REPLICA_ACK` (backups)

---

## 3. Features and where they live

| # | Feature | Where | Status |
| --- | --- | --- | --- |
| F1 | Config file (`host:port` lines + settings), rank detection, startup handshake | `config.cpp`, `transport_grpc.cpp`, `init.cpp` | done, C12a–d |
| F2 | Symmetric heap: `pgas_malloc` / `pgas_free`, same offsets on every PE | `heap.cpp`, checked in `coll.cpp` | done, F1 test |
| F3 | One-sided `put`, `get`, `put_nbi`; chunking of large transfers | `rma.cpp`, `memory.cpp` | done, 1 B–8 MB checked |
| F4 | Remote atomics: `fetch_add`, `add`, `compare_swap`, `swap`, `atomic_fetch` | `rma.cpp`, `memory.cpp` (`do_atomic`) | done, C1/C3 |
| F5 | Ordering and consistency: `quiet`, `fence`, `barrier_all`, `wait_until` | `rma.cpp`, `coll.cpp` | done, C4 |
| F6 | Distributed lock (ticket lock, survives the holder dying) | `lock.cpp`, `memory.cpp` (`lock_op`) | done, F6/P8 |
| F7 | Heartbeats, failure detection, pause detection | `member.cpp` | done, F7/C10 |
| F8 | Primary-backup replication, sync or async; replica check | `memory.cpp` | done, C6/C7/F8 |
| F9 | Membership views: coordinator, view change with majority, fencing, leases | `member.cpp`, `message.cpp` | done, C8–C10 |
| F10 | Failover: promotion, re-replication, resends, duplicate suppression | `memory.cpp`, `rma.cpp` | done, C6–C8, C11 |
| F13 | Every tuning knob in the config, overridable by `PGAS_<KEY>` | `config.cpp` | done (README table) |
| — | Clear error codes and plain-English trace for the demo | `trace.cpp`, `pgas.h` | done, C12 |

---

## 4. How each mechanism works

### 4.1 Startup (F1)

1. **Read the config.** `load_config` reads the file named by `pgas_init(path)`,
   or `$PGAS_CONFIG`, or `pgas.conf`.
   - Lines are either `host:port` or `key = value`.
   - Then every `PGAS_<KEY>` environment variable overrides its setting.
   - Any mistake gives `PGAS_ERR_CONFIG` with the line number.
2. **Pick our PE number.** `pick_rank` uses `PGAS_PE` if it is set. It refuses
   a number whose host is not one of this machine's addresses. Otherwise it
   finds the one config line that matches a local IP (via `getifaddrs`).
3. **Map the heap.** The heap is an anonymous `mmap` of `heap_size`, plus one
   more for the backup when replication is on.
4. **Connect.** Start a gRPC server on `[::]:port`, then dial every
   higher-numbered PE, retrying until `startup_timeout_ms`.
   - If the port is busy, we return `PGAS_ERR_DUP_RANK` with an `lsof` hint.
   - Each connection starts with a `HELLO`. It carries the protocol version,
     N, the heap size, the replication mode and a hash of the host list.
   - Any difference is refused with a message that names the setting that
     differs.
5. **Synchronise.** Start the tick thread, run the startup barrier, and wait
   for the first lease (4.8). Then print `ready`.

### 4.2 Symmetric heap (F2)

- `pgas_malloc` is a bump allocator with 8-byte alignment. It sends no
  messages. Every PE runs the same sequence of mallocs, so every PE gets the
  same offset.
- A pointer is turned into an *offset*, and remote accesses send
  (PE, offset), because raw pointers mean nothing on another laptop.
- Every malloc and free is folded into a running hash. The barrier carries the
  min and max of that hash across PEs. If they differ, someone allocated
  differently and the barrier returns `PGAS_ERR_HEAP_MISMATCH` (C12 shows this).
- `pgas_free` only gives back memory if the block was the last one allocated,
  a stack-like free. That is enough for our programs and keeps offsets
  identical without any agreement messages.

### 4.3 Put and get (F3)

`pgas_put(dst, src, len, pe)`:
1. `check()` validates the arguments. Bad input gets `PE`, `NOT_SYMMETRIC`,
   `OUT_OF_BOUNDS` or `ARG`.
2. `route()` finds who currently hosts PE `pe`'s partition. That is normally
   `pe` itself, or its backup after a failover.
3. The data is split into `chunk_size` pieces. Each piece is a `PUT` request
   with a new request id (`seq`).
4. The owner's reader thread copies the data into the heap, replicates it if
   replication is on, and replies `PUT_ACK`.
5. A blocking `put` returns when every chunk is acknowledged.

`pgas_put_nbi` sends and returns at once. Up to `max_inflight` requests can be
unacknowledged before the next call blocks; this is P4. `pgas_get` works the
same way, with `GET` / `GET_REPLY`. A put or get to our own PE is a `memcpy`
under the partition lock.

### 4.4 Atomics (F4)

`fetch_add`, `add`, `compare_swap`, `swap` and `atomic_fetch` all run on the
owner of the word, inside `do_atomic`, under that partition's lock.
- **Why that makes them exact:** two PEs adding to the same counter at the
  same time are serialised at the owner. No update is lost (C1), and
  `compare_swap` can never sell an item twice (C3).
- **Alignment:** an atomic needs an 8-byte aligned address, otherwise it
  returns `PGAS_ERR_MISALIGNED`.

### 4.5 Ordering: quiet, fence, barrier, wait_until (F5)

We follow **release consistency**, as in OpenSHMEM:

| Guarantee | What it means |
| --- | --- |
| Same-PE order | puts to the same PE arrive in order, because they share one gRPC stream |
| No order across PEs | a put to PE 1 and a put to PE 2 can arrive in either order |
| `pgas_quiet()` | waits until every write we issued has been acknowledged |
| `pgas_fence()` | our fence is the same as `quiet`. That is stronger than OpenSHMEM requires, but simple and correct |
| `pgas_barrier_all()` | `quiet` + every PE arrives + heap hashes compared |
| `pgas_wait_until(ivar, cmp, v)` | polls a local word until the comparison is true |
| Atomics | linearizable per word (serialised at the owner) |

The **barrier** is a *dissemination barrier* (Hensgen, Finkel & Manber):
- In round k, PE i signals PE (i + 2ᵏ) mod N and waits for PE (i − 2ᵏ) mod N.
- After ⌈log₂N⌉ rounds everyone knows everyone arrived.
- No coordinator is involved, so the barrier has no single bottleneck.
- If a view change happens in the middle, the barrier returns
  `PGAS_ERR_VIEW_CHANGED` once, and the caller calls it again with the new
  member list. The test helper `barrier()` does that.

### 4.6 Lock (F6)

`pgas_lock_t` holds three words: `next_ticket`, `now_serving` and `holder`. It
lives on one PE, chosen by the lock's offset.

| Call | What happens |
| --- | --- |
| `pgas_set_lock` | one atomic `TICKET` op takes a ticket (fetch_add on `next_ticket`), then polls `now_serving` until it equals our ticket. The poll backs off from 20 µs to at most 200 µs |
| `pgas_test_lock` | `TRYLOCK`: takes the lock only if nobody is waiting |
| `pgas_clear_lock` | `quiet`, then `UNLOCK`. It refuses with `PGAS_ERR_NOT_OWNER` if the lock is free or held by someone else |

- **Why a ticket lock:** it is fair (FIFO), and taking it costs one round
  trip.
- **Bakery comparison:** Lamport's Bakery lock needs only reads and writes,
  but it must read every other PE's `choosing[]` and `number[]`, so it costs
  O(N) round trips. P8 measures both.
- **Surviving a dead holder:** the owner keeps a registry of which PE holds
  which ticket. When a PE is removed from the view, its tickets are skipped
  and a held lock is released, so the next waiter gets in.

### 4.7 Heartbeats and failure detection (F7)

- Every `heartbeat_ms` (200 ms), each PE sends a `HEARTBEAT` to every other
  PE.
- A peer is **suspected** after `suspect_timeout_ms` (1000 ms) without any
  message from it, or **at once** when its gRPC stream closes. A `kill -9`
  closes the socket, so the OS tells us within about 1 ms.
- **Pause detection.** The tick thread runs every 10 ms. If it finds that much
  more time has passed (more than max(3 × heartbeat, 300 ms)), then *we* were
  frozen, not our peers. Examples are SIGSTOP, a laptop lid closed, or heavy
  swapping. We then give the peers a grace period instead of suspecting
  everyone, and we stop serving until our lease is renewed (4.8).

### 4.8 Views, coordinator, quorum, fencing, leases (F9)

A **view** is (epoch number, set of live members). Everyone starts in view 0
with all N PEs.

**Coordinator.** The lowest-numbered member that is not suspected, as in the
Bully algorithm.
- When a PE suspects someone, it tells the coordinator with a `SUSPECT`
  message.
- If the coordinator itself is suspected, the next-lowest PE takes over. It
  waits a random 50–200 ms backoff first, so two candidates rarely start at
  the same moment.

**View change.** A three-step round, modelled on Paxos phase 1 and phase 2,
with the coordinator acting as proposer:
1. The coordinator sends `PROPOSE(epoch + 1, new members)` to all reachable
   PEs.
2. Each PE that has not promised a higher epoch replies `PROMISE`.
3. With promises from a **majority of the original N** (N/2 + 1), the
   coordinator sends `COMMIT`. Everyone installs the new view.

Why the majority is counted against the original N:
- Two disjoint groups can never both hold a majority, so two different views
  can never be committed for the same epoch. That rules out **split brain**.
- A PE that cannot reach a majority reports `PGAS_ERR_NO_QUORUM` and stops
  serving and writing (C9). In a 2-against-2 split of 4 PEs, both halves stop.
  That is the price of safety.

**Epoch fencing.**
- Every message carries the sender's epoch.
- If a PE that was removed sends anything, the members reject it and reply
  `STALE`. The removed PE learns it is a **zombie**, and every call it makes
  returns `PGAS_ERR_STALE_EPOCH` (C10).
- Requests sent before a view change are re-routed after it, so they never go
  to an old primary.

**Leases.** A PE may serve requests only while it holds a lease:
- A majority must have echoed one of its heartbeats recently, within 0.75 ×
  suspect timeout.
- The other PEs need a full suspect timeout to remove it. So a cut-off PE
  stops serving **before** the others promote its backup, and two PEs never
  serve the same partition at once.

### 4.9 Replication (F8)

With `replication = on`, partition L (PE L's heap) has its primary on PE L and
its **backup on the next live PE**. With 3 PEs:

| Partition | Primary | Backup |
| --- | --- | --- |
| 0 | PE 0 | PE 1 |
| 1 | PE 1 | PE 2 |
| 2 | PE 2 | PE 0 |

Every write (put chunk, atomic, lock op) is applied on the primary and then
forwarded as a `REPLICA` record, either the bytes written or the atomic's
result:

| ack_mode | Reply to the writer is sent… | Cost (P7) | On a primary crash |
| --- | --- | --- | --- |
| `sync` (default) | after the backup's `REPLICA_ACK` | about 2× write latency | nothing acknowledged is ever lost |
| `async` | immediately; a sender thread ships the queue (at most `async_queue` entries) | close to no replication | the last few updates can be lost (≤ queue) |

`pgas_check_replicas()` makes every primary and backup hash its copy. The
coordinator prints `MATCH` or `DIFFERENT` per partition (F8). This runs after
every failover test.

### 4.10 Failover (F10)

When a view without PE L is committed:
1. **Promotion.** `host_of(L)` becomes the first live PE at or after L. That
   PE already holds L's backup, so it is now L's primary and its data is
   intact.
2. **Re-replication.** The new primary copies the whole partition to the new
   backup, in chunks: `R_BEGIN`, `R_CHUNK`…, `R_TABLE`, `R_LOCKS`, `R_END`.
   Sync replies that were waiting for the dead backup are released when the
   copy is acknowledged. This is what lets C11 survive a *second* failure.
3. **Locks.** Tickets held by the dead PE are skipped.
4. **Resend.** Every request still waiting for a reply is re-sent to the new
   host, in request-id order.

**Duplicate suppression.** If the old primary applied a request and died
before replying, the resend would apply it twice. To prevent that:
- Every request carries `(writer, seq)`.
- Each partition keeps an `applied[writer]` table, which is replicated with
  the data. A resend with a seq that was already applied is **not applied
  again**; the saved result is returned.

The trace prints "already applied … NOT applied again". The same mechanism
makes `rpc_timeout_ms` resends safe.

`pgas_last_failover()` returns the timings that the tests print:
- **detection:** from the last message seen to the suspicion
- **view change:** from the suspicion to the commit
- **promotion + resend:** from the commit until requests flow again

---

## 5. How to read the output

There are three kinds of lines:

| Looks like | Comes from | Meaning |
| --- | --- | --- |
| `[PE 0   2.388 s] RESULT: …` | the test program | the outcome; also `PASS:`, `AS EXPECTED:`, `FAIL:` |
| `pgas PE 1: view 1 committed …` | the library, always on | important events (view changes, promotions, zombies) in plain words |
| `[PE 2 net 225.958 ms] <- ATOMIC …` | the library, only with `PGAS_TRACE=1` | every step; `app` = application thread, `net` = reader thread |

Arrows show direction: `->` we send, `<-` we received. `!! … -> PGAS_ERR_X`
marks a call that failed, with the error name. Example: one replicated
`fetch_add` with `PGAS_TRACE=1`:

```
[PE 1 app 225.699 ms] fetch_add(+1) on PE 2 at offset 0 -> request #1 sent, waiting for the old value
[PE 2 net 225.958 ms] <- ATOMIC fetch_add(+1) from PE 1 on our heap at offset 0: 0 -> 1
[PE 2 net 225.985 ms] -> copy to backup PE 0: PE 2's partition, offset 0, new value 1 (sync: the reply waits for its confirmation)
[PE 0 net 226.239 ms] <- backup copy from PE 2: PE 2's partition, offset 0, new value 1
```

`PGAS_TRACE=2` also shows heartbeats; that is very noisy.

---

## 6. Demo scenarios

For each scenario: what it shows, the command, what happens inside, the output
to point at, and what to say. Every scenario passes in `make test` on one
laptop. Exact 3-laptop commands are in the README table: run the **same**
command on all three laptops with `scripts/labrun lab/labN.conf …`.

Setup used below: **lab3** = PE 0 on A, PE 1 on B, PE 2 on C. **lab4** adds
PE 3 as a second process on C; that is the one we kill.

### F1 — Basics: startup, symmetric heap, transfers

`./build/basics` on lab3.
- **Inside:** every PE prints its rank and N, then allocates. All PEs
  exchange their offsets and compare them. Then random sizes from 1 B to 8 MB
  are put and got back, with a checksum per transfer. Blocking put,
  `put_nbi` + `quiet`, and transfers to its own PE are all covered.
- **Look for:** `PASS: 33 round trips`.
- **Say:** "Same offset on every PE without any messages. 8 MB is split into
  1 MB chunks automatically."

### C1 — Atomic counter is exact

`./build/counter atomic 10000` on lab3. The counter lives on PE 2; PEs 0, 1
and 2 each add 1, 10,000 times.
- **Inside:** each `fetch_add` is an `ATOMIC` request, applied at PE 2 under
  the partition lock, so concurrent increments are serialised.
- **Look for:** `RESULT: counter = 30000 … expected 30000`, then
  `PASS: exact`.
- **Say:** "Thirty thousand concurrent remote increments from three laptops,
  none lost."

### C2 — The race: get + put loses updates

`./build/counter race 10000`.
- **Inside:** each PE does `get`, adds 1 locally, then `put`. Two PEs read 41,
  both write 42, and one increment is gone.
- **Look for:** `AS EXPECTED: 13958 updates lost to the race`. The number
  varies; locally about half are lost.
- **Say:** "PGAS memory behaves like normal shared memory: plain reads and
  writes race. That is why the atomics in C1 exist."

### C3 / C3n — Inventory: compare-and-swap vs check-then-act

`./build/inventory safe 1000` and `./build/inventory naive 1000`. The stock is
1000 items on one PE. Every PE is a "service" that sells 1–3 items per order
until the stock is sold out.
- **safe:** read the stock, then `compare_swap(stock, old, old − k)`. If
  another service changed it in between, the CAS fails and we retry.
  - **Look for:** `PASS: never below 0`; exactly 1000 sold.
- **naive:** `get`, check `stock ≥ k`, `put(stock − k)`. Two services pass the
  check on the same old value.
  - **Look for:** `AS EXPECTED: oversold by 765`. Locally, 1765 were sold out
    of 1000 and the stock is −1.
- **Say:** "This is the classic oversell bug of a shop with several servers.
  The fix is one atomic instruction executed at the owner."

### C4 / C4n — Message passing: why fence exists

`./build/msgpass fence|nofence 100 262144 --split`. PE 0 writes a 256 KB data
block to PE 2, then sets a flag on PE 1. PE 1 waits for the flag, reads the
data from PE 2 and checks it.
- **nofence:** the data and the flag travel on *different* streams (0→2 and
  0→1), so the flag can arrive first.
  - **Look for:** `RESULT: 23 of 100 rounds read stale data` and
    `STALE read` lines. Locally 23–29 of 100.
- **fence:** `put_nbi(data); pgas_fence(); put_nbi(flag)`. The fence waits
  until the data is acknowledged.
  - **Look for:** `PASS: with a fence, never stale`.
- **Worth telling:** without `--split`, both puts go to PE 1 on one ordered
  stream and we *never* saw a stale read. Ordering comes for free on one
  stream; a fence is needed when two streams are involved.

### C5 / C5n — The Bakery lock needs fences

`./build/bakery check fence|nofence 300`. Lamport's Bakery lock is built only
from puts and gets. `choosing[]` lives on the last PE and `number[]` on the one
before it. Inside the critical section each PE does `fetch_add` on an
occupancy word; a non-zero old value means two PEs were inside at once.
- **fence:** `RESULT: 0 overlaps`, and the plain counter is exact.
- **nofence:** Lamport's proof assumes each write is visible before the next
  read. With `put_nbi` and no fence it may not be.
- **Be honest here:** on one laptop we saw an overlap in only 1 of 6 runs,
  because loopback is fast and the window is tiny. C4 is the reliable
  demonstration of the same effect. On real laptops the window is larger.
- **Say:** "Algorithms proven for shared memory assume sequential consistency;
  on PGAS you have to add the fences yourself."

### F6 — Ticket lock protects a plain counter

`./build/bakery bench ticket 200`. Each PE takes the library lock 200 times
and does a non-atomic get + put on a plain counter inside it.
- **Look for:** `RESULT: 0 overlaps … plain counter 600 of 600`.
- **Say:** "The same racy code as C2 becomes exact under the lock."

### C6 — Kill a PE, sync replication: nothing lost

`./build/counter atomic 10000 --kill 3@2000` on lab4 (replication on, sync).
The counter is in **PE 3's** partition, and PE 3 is the PE that gets killed:
`kill -9` itself 2 s in. PEs 0, 1 and 2 keep incrementing.
- **Inside:**
  1. PE 3's stream closes and the others suspect it within about 1 ms.
  2. PE 0 (the coordinator) proposes view 1 = {0,1,2}. It gets 3 of 4
     promises, a majority of 4, and commits.
  3. PE 0, which held PE 3's backup, is **promoted** to primary for
     partition 3.
  4. A new backup is filled by full copy.
  5. The increments that were in flight are re-sent to PE 0. Any that PE 3
     had already applied (and replicated) are recognised by request id and not
     applied twice.
- **Look for:**
  ```
  pgas PE 0: coordinator: proposing view 1 = {0,1,2} (removing {3}). It commits when 3 of the 4 PEs accept
  pgas PE 0: view 1 committed (was 0): members {0,1,2}, removed {3}. Coordinator: PE 0
  RESULT: counter = 30000, acknowledged increments = 30000, expected 30000
  PASS: exact, no update lost and none applied twice
  FAILOVER (view 1, removed PE mask 0x8): detection 1 ms, view change 0 ms, promotion + resend 0 ms; longest stall of one increment 2 ms
  partition 3: primary on PE 0 …, backup on PE 1 … -> MATCH
  ```
- **Say:** "The PE that held the data died, and the counter is still exact.
  The application saw one increment stall for 2 ms and got no error."

### C7 — Same with async replication

Same command with `PGAS_ACK_MODE=async`.
- **Inside:** a write is acknowledged before the backup has it, so if the
  primary dies with a non-empty queue, those updates are gone.
- **Look for:** `PASS: exact`, or `AS EXPECTED (async): N acknowledged updates
  lost`. Locally we always got 0 lost, because the queue drains in
  microseconds.
- **Say:** "Async trades a bounded loss window for speed. In P7 it costs
  almost nothing, while sync halves atomic throughput."

### C8 — Kill the coordinator

`PGAS_REPLICATION=on … ./build/counter atomic 10000 --kill 0@2000` on lab3.
- **Inside:**
  1. PE 1 sees that PE 0 (the coordinator) is gone. It is the lowest PE left,
     so it waits a random 50–200 ms backoff and takes over.
  2. PE 1 proposes view 1 = {1,2} and gets 2 of 3 promises, which is a
     majority.
  3. PE 1 is also PE 0's backup, so it is promoted for partition 0.
  4. Resent requests that were already applied are dropped.
- **Look for:**
  ```
  pgas PE 1: the coordinator PE 0 is suspected. We are the lowest PE left, so we take over as coordinator in 136 ms (random backoff …)
  pgas PE 1: view 1 committed (was 0): members {1,2}, removed {0}. Coordinator: PE 1 (new coordinator)
  pgas PE 1: request #1006 from PE 2 was already applied to PE 0's partition (a resend): NOT applied again …
  RESULT: counter = 20000 … expected 20000      (two surviving workers)
  ```
- **Say:** "There is no fixed leader. The coordinator is just the lowest live
  PE, and losing it costs a takeover backoff of about 100–200 ms."

### C9 — Network partition: the minority stops (no split brain)

`PGAS_REPLICATION=on … ./build/stayalive 20 --cut 2@3000:6000` on lab3. Every
PE does one `fetch_add` on the next PE every 200 ms. At 3 s, PE 2's "cable is
pulled" for 6 s: all its messages are dropped, but the sockets stay open. You
can also pull the real cable or turn off Wi-Fi on laptop C.
- **Inside:**
  1. Nothing closes, so only the heartbeat timeout (1 s) can notice.
  2. **PE 2's side:** PE 2's lease expires, so it stops serving even before
     the others act. It can reach 1 of 3 PEs, which is not a majority, so it
     reports `NO_QUORUM`.
  3. **Majority side:** PEs 0 and 1 form view 1 = {0,1} (2 of 3, a majority),
     and PE 0 is promoted for partition 2.
  4. When the cable is back, PE 2's messages carry epoch 0, so they are
     rejected (fencing).
- **Look for:**
  ```
  pgas PE 2: NO QUORUM: we can reach only 1 of the 3 PEs {2}, and a majority needs 2 … -> PGAS_ERR_NO_QUORUM (this is what prevents split brain)
  pgas PE 0: view 1 committed (was 0): members {0,1}, removed {2}. Coordinator: PE 0
  [PE 0] fetch_add on PE 1 -> ok (was 8), view 1, members alive 2 …
  [PE 1] fetch_add on PE 2 -> ok …, PE 2's partition served by PE 0
  ```
- **Say:** "Both sides think the other one died. Only the side with a
  majority may continue, so there are never two primaries for the same data.
  That is CAP: we choose consistency, and the minority loses availability."

### C10 — Zombie: a frozen PE comes back

`… ./build/stayalive 20 --pause 2@3000:6000`. A helper process sends
`SIGSTOP` to PE 2, then `SIGCONT` 6 s later. This is a long GC pause, a closed
laptop lid, or a VM being migrated.
- **Inside:**
  1. While PE 2 is frozen, the others remove it (view 1) and PE 0 takes over
     partition 2.
  2. When PE 2 wakes up, it still believes it is in view 0 and is the primary
     of partition 2: a **zombie**.
  3. Two independent protections stop it:
     - Its tick thread sees a 6 s gap ("we were frozen"), so it refuses to
       serve or write until a majority answers its heartbeats again.
     - Its first messages carry epoch 0. PEs 0 and 1 reject them and reply
       STALE.
- **Look for:**
  ```
  pgas PE 2: we were frozen for 3.0 s (paused or starved). Until a majority answers our heartbeats again we don't serve or write
  pgas PE 0: rejected HEARTBEAT from PE 2: it is still in view 0, but PE 2 was removed … Zombie fencing -> PGAS_ERR_STALE_EPOCH
  pgas PE 2: PE 0 says the group is at view 1 and we are not in it … We are a zombie and stop -> PGAS_ERR_STALE_EPOCH
  ```
- **Say:** "This is the case where a simple heartbeat design corrupts data: the
  old primary wakes up and keeps writing. Epochs and leases make it harmless."

### F7 — A short pause is not a failure

`… ./build/stayalive 10 --pause 2@3000:600`. PE 2 is frozen for 0.6 s, which
is less than the 1 s suspect timeout.
- **Look for:** everyone `finished … view 0`, and no "suspect" line.
- **Say:** "The timeout is a trade-off. P10 shows that failover time equals
  the timeout, while a timeout that is too short turns hiccups into failovers."

### C11 — Two failures in a row (5 PEs)

`./build/counter atomic 10000 --kill 2@2000,3@5000` on lab5 (replication on).
- **Inside:**
  1. PE 2 dies. View 1 = {0,1,3,4} commits with 3 of 5 promises.
  2. PE 3 is promoted for partition 2, and its data is copied to a new backup.
  3. Later PE 3 dies. View 2 = {0,1,4} still has 3 of 5.
  4. Partitions 2 and 3 are now served by PE 4. That works only because
     re-replication restored the second copy in between.
- **Look for:** two "view … committed" blocks, then `counter = 30000`,
  `PASS: exact`, and every partition `MATCH`.
- **Say:** "With k = 2 we survive any number of failures, as long as they are
  one at a time, there is time to re-copy in between, and a majority remains."

### C12 — Errors are clear and correct

`./build/errors` checks that each misuse returns the right code and nothing
crashes:
- a call before init → `NOT_INIT`
- PE out of range → `PE`
- a stack pointer → `NOT_SYMMETRIC`
- 128 MB past the end of the heap → `OUT_OF_BOUNDS`
- a misaligned atomic → `MISALIGNED`
- a NULL source buffer → `ARG`
- `wait_until` with an unknown comparison → `ARG`
- `clear_lock` on a lock we don't hold → `NOT_OWNER`
- 1 TB malloc → `HEAP_FULL`
- one PE doing an extra malloc before a barrier → `HEAP_MISMATCH`

**Look for:** `RESULT: PASS, every error code was right`.

Startup errors, worth showing live:

| Case | How to trigger it | Message |
| --- | --- | --- |
| C12a | a typo in the config | `… line 2: expected host:port (port 1025-65535) or key = value, got 'this line is wrong'` |
| C12b | start only two of the three laptops | `PE 2 at … did not answer within 30 s. Is it started with the same config? Is the firewall blocking port 25000?` |
| C12c | start the same PE twice | `can't listen on port …: it is in use. Is another process already running as PE 0? … lsof -i :…` → `PGAS_ERR_DUP_RANK` |
| C12d | `PGAS_PE=0` on laptop B | `PGAS_PE=0 is 192.168.0.102 in the config, which is not an address of this machine` |

---

## 7. Performance experiments (P1–P10)

`make bench` runs them on one laptop and writes `results/local/P*.csv`, with
columns `exp,variant,x,metric,value`. The laptop runs are described in the
README. The numbers below are one laptop over loopback; findings.md has the
discussion.

| Exp | Question | Local result |
| --- | --- | --- |
| P1 | Latency vs size | put/get p50 about 96 µs up to 32 KB, 150 µs at 256 KB, 420 µs at 1 MB. `fetch_add` 96 µs |
| P2 | What does the library cost? | raw TCP 18 µs; raw TCP via a relay (2 hops) 36 µs; PGAS put 96 µs |
| P3 | Bandwidth vs `chunk_size` | 64K: 1.0 GB/s; 256K: 2.2; 1M: 2.15; 4M: 1.95. Best in the middle |
| P4 | Pipelining | blocking 8.8k ops/s; `put_nbi` with max_inflight 1/8/64: 8.8k / 38.6k / 48.7k |
| P5 | Scaling with N (random fetch_add) | N = 2, 4, 6, 8: 17k, 25k, 26k, 23k ops/s; one laptop's CPUs saturate |
| P6 | Hot spot vs spread | equal locally (CPU-bound); needs the laptops |
| P7 | Cost of replication | 8 B put p50: off 167, sync 231, async 181 µs. Atomic counter: 7.8k / 3.9k / 7.2k ops/s |
| P8 | Ticket vs Bakery | N = 2: 2725 vs 1840 locks/s; N = 6: 1289 vs 532 |
| P9 | Barrier vs N | p50 127 µs (N = 2) to 523 µs (N = 8) |
| P10 | Failover vs `suspect_timeout_ms` | silent failure: detection ≈ timeout (505 / 1003 / 2005 ms for 500 / 1000 / 2000); `kill -9`: 1–6 ms |

---

## 8. File by file

**Library** (`build/libpgas.a`, `build/libpgas.so`; about 3,000 lines in total)

| File | Lines | What it does |
| --- | --- | --- |
| [include/pgas.h](include/pgas.h) | 128 | the public C API and error codes |
| [proto/pgas.proto](proto/pgas.proto) | — | the single `Packet` message and the `Pgas.Connect` bidirectional streaming RPC |
| [src/internal.h](src/internal.h) | 202 | `Msg`, `Config`, `State`, the op codes, declarations shared by the modules |
| [src/config.cpp](src/config.cpp) | 224 | config parsing, env overrides, PE number detection |
| [src/transport_grpc.cpp](src/transport_grpc.cpp) | 268 | gRPC server and client, HELLO checks, reader and writer threads, send queues |
| [src/init.cpp](src/init.cpp) | 108 | `pgas_init`, `pgas_finalize` |
| [src/heap.cpp](src/heap.cpp) | 58 | bump allocator and malloc/free hash |
| [src/rma.cpp](src/rma.cpp) | 542 | put/get/atomics on the caller side: argument checks, routing to the current host, chunking, in-flight limit, waiting, resends, quiet, fence, wait_until |
| [src/message.cpp](src/message.cpp) | 117 | dispatch of incoming packets, epoch fencing, `do_atomic` |
| [src/memory.cpp](src/memory.cpp) | 767 | the owner side: serving requests, duplicate table, lock ops, replication (sync/async), promotion, full copy, lock recovery, replica check |
| [src/member.cpp](src/member.cpp) | 439 | heartbeats, suspicion, pause detection, leases, quorum, coordinator, PROPOSE/PROMISE/COMMIT |
| [src/coll.cpp](src/coll.cpp) | 131 | dissemination barrier and the heap-hash check |
| [src/lock.cpp](src/lock.cpp) | 91 | ticket lock API |
| [src/trace.cpp](src/trace.cpp) | 172 | demo trace, notes, error names and messages |

**Tests** ([tests/](tests/)): each program prints `RESULT`, then `PASS:`,
`AS EXPECTED:` or `FAIL:`.

| Program | Cases |
| --- | --- |
| `basics` | F1–F3 |
| `counter` | C1, C2, C6, C7, C8, C11, P10 |
| `inventory` | C3 |
| `msgpass` | C4 |
| `bakery` | C5, F6, P8 |
| `stayalive` | C9, C10, F7 |
| `errors` | C12 |

`common.h` holds the shared helpers:
- `say()`, the fault flags `--kill PE@MS`, `--cut PE@MS:DUR` and
  `--pause PE@MS:DUR`
- a barrier that retries after a view change
- `gather_sum`

**Benchmarks** ([bench/](bench/)):
- `bench`: latency, bandwidth, pipeline, scale, hotspot, barrier
- `relay`: a raw TCP echo, relay and client, as the P2 baseline

**Scripts**

| Script | |
| --- | --- |
| `scripts/pgasrun -n N prog …` | N PEs on this laptop, with a temporary config on 127.0.0.1 ports |
| `scripts/labrun CONFIG prog …` | the same command on every laptop; starts the PEs whose IP is this laptop's |
| `scripts/run_tests.sh` | `make test`: 25 checks, logs in `build/logs/` |
| `scripts/run_bench.sh [P1 P4 …]` | `make bench`: CSVs in `results/local/` |

**Configs:** [lab/](lab/) `lab3`, `lab4`, `lab5` and `lab6` for the three
laptops.

---

## 9. Questions we may get

**Is it really one-sided?** Yes, for the application: the target program never
calls receive. A library thread on the target does the copy, because laptops
have no RDMA NIC.

**Where is the RPC in "PGAS with remote procedures"?** Every put, get and
atomic is a request/reply over a gRPC stream with protobuf messages. PGAS is
the interface; gRPC is how it crosses machines.

**Why one bidirectional stream instead of a unary RPC per operation?** A unary
call costs a new HTTP/2 stream per operation, and calls can complete out of
order. One stream per pair gives us per-pair ordering for free (C4), which is
what `put` ordering needs. It also lets either side send without a new call.

**Is there a leader?** For data, no: every PE owns its own partition and
serves it. For membership, yes: the coordinator is the lowest live PE. It
only runs view changes and is never on the data path.

**Which algorithms, and are they standard?** Each piece is a standard
algorithm. The combination is our own, a hybrid:

| Problem | Algorithm | Why this one |
| --- | --- | --- |
| barrier | dissemination barrier | log N rounds, no root |
| lock | ticket lock | fair, one round trip; compared with Lamport's Bakery |
| failure detection | heartbeats with a timeout | simple; and a closed stream gives instant detection |
| coordinator | Bully-style lowest live PE | deterministic, no voting needed |
| view change | Paxos-style PROPOSE / PROMISE / COMMIT with a majority quorum | prevents split brain |
| zombies | epoch fencing and leases | what Chubby and Raft use for the same problem |
| replication | primary-backup (chain-like successor backup) | one copy per write, simple promotion |

**Why not Raft for everything?** Raft would put a majority vote on every write,
which is 2+ round trips. We use a majority only to change membership, which
is rare. Writes need just one primary-backup hop.

**Latency or consistency?** Both are on offer:
- Data access is fast by default (`put_nbi`, async replication).
- You ask for ordering with `fence`, `quiet`, a barrier or a lock, and for
  durability with sync replication.
- Membership is always consistent: a minority stops rather than diverge (CP).

**What happens if the network splits in half?** The side with a majority of
the original N continues. The other side gets `NO_QUORUM` and stops. With an
even split (2 of 4), both sides stop.

**Can a removed PE rejoin?** No. Once fenced it stays out, and you restart the
job. Rejoin would need a state transfer into a new view; we left it out on
purpose.

**What are the limits?**
- N ≤ 64, with every PE connected to every other PE.
- Only stack-like `pgas_free`.
- No encryption or authentication.
- k = 2 replicas, so two *simultaneous* failures of a primary and its backup
  lose that partition (`PGAS_ERR_PEER_DOWN`).
