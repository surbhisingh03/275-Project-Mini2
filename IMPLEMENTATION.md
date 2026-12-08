# What is implemented, file by file

Suggested reading order: section 1 to 3 for the big picture, then section 4 with
the code open next to it.

## 1. The idea in one example

PE means "processing element", which is just one process of our job. With two
PEs on two machines:

    int64_t *x = pgas_malloc(8);      // both PEs call this
    int64_t v = 42;
    pgas_put(x, &v, 8, 1);            // PE 0 runs this: x = 42 on PE 1

PE 1 never calls receive. This is what happens:

1. `pgas_put` on PE 0 turns the pointer `x` into an offset from the start of
   the heap, say 128. Pointers are different on every machine, offsets are not.
2. It sends a PUT message (offset 128, 8 bytes, the data) to PE 1 and returns.
3. On PE 1 the library has its own thread, the progress thread. It reads the
   message, copies the data to heap + 128 and sends back an ACK.
4. When PE 0 calls `pgas_quiet`, it waits until all its ACKs are back.

## 2. Features and where they are

Numbers are from the design doc.

| # | Feature | Files | Status |
| --- | --- | --- | --- |
| 1 | Startup and connections | `src/init.cpp`, `src/transport_tcp.cpp`, `scripts/pgasrun` | tested on one laptop |
| 2 | Symmetric heap | `src/heap.cpp` | tested |
| 3 | put and get | `src/rma.cpp`, `src/message.cpp` | tested |
| 4 | Non-blocking put/get, quiet, fence | `src/rma.cpp` | tested |
| 5 | Barrier | `src/coll.cpp` | tested |
| 6 | Atomics | `src/rma.cpp`, `src/message.cpp` | tested |
| 7 | Locks and wait_until | `src/rma.cpp` | tested |
| 8 | Error checking | all of `src/`, codes in `include/pgas.h` | tested |
| 9 | Benchmarks | `tests/bench.cpp`, `tests/baseline.cpp`, `scripts/bench.sh` | one laptop only, no charts |
| 10 | Example applications | `examples/` | one laptop only |
| 11 | gRPC transport | `src/transport_grpc.cpp`, `proto/pgas.proto` | **written, never compiled** |
| 12 | Python | `python/pgas.py` | tested |
| 13 | Heartbeats | `src/member.cpp` | tested |
| 14 | Membership epoch | `src/member.cpp`, `src/coll.cpp` | tested with 3 PEs |
| 15 | Copy of each heap on a buddy PE | | not done |
| 16 | Buddy takes over | | not done |

Already in the repo before: `examples/pi.cpp`, `examples/prodcons.cpp`,
`tests/test_c_api.c` (not changed), `scripts/pgasrun` and `tests/test_core.cpp`
(small changes). The old `src/pgas.cpp` was replaced by the files in `src/`.

## 3. How the parts fit together

       your program
            |            include/pgas.h
      rma.cpp  heap.cpp  coll.cpp        what the program calls
            |
      message.cpp  member.cpp            messages, who is alive
            |
      transport_tcp.cpp                  sockets (or transport_grpc.cpp)

Each process has three threads:

| Thread | Job |
| --- | --- |
| application | runs your program |
| progress | reads all sockets and handles the messages |
| heartbeat | sends heartbeats, notices silent peers |

They share one struct, `State g`. Most of it is protected by one mutex, `g.mu`,
and whoever has to wait waits on one condition variable, `g.cv`. The rule is to
never send a message while holding `g.mu`.

## 4. The library files

### include/pgas.h

The public API. Error codes are at the top. Most functions return `PGAS_OK` (0)
or an error code. Atomics return a value, so for those you check
`pgas_last_error()`.

### src/internal.h

Things the library files share:

- `Msg`, the 56 byte header in front of every message. Main fields: `op` (PUT,
  GET...), `src` (who sent it), `offset` (where in the heap), `len` (bytes that
  follow), `seq` (to match a reply with its request), `a` and `b` (operands).
- `Request`, a get or atomic that is waiting for its reply.
- `State`, all the global state.
- The four functions a transport must have: start, send, close, stop.

### src/init.cpp

`pgas_init` does this in order:

1. Read `PGAS_HOSTFILE` and `PGAS_PE`. Our line number in the file is our PE
   number, so nobody has to hand out numbers.
2. Reserve the heap with `mmap`.
3. Connect to all the other PEs (`transport_start`).
4. Start the heartbeat thread.
5. Do one barrier so everybody leaves init together.

`pgas_finalize` does a barrier, sends BYE to everybody and waits for their BYE.
Without it, closing the socket would look like a crash to the others.

### src/heap.cpp

`pgas_malloc` keeps a sorted list of used blocks and takes the first gap that is
big enough (first fit). All PEs make the same calls in the same order, so they
all pick the same offset without talking about it.

To catch mistakes, each PE keeps a hash of all its malloc/free calls.
`check_same` compares it with the other PEs, and a difference gives
`PGAS_ERR_MISMATCH`. Since it waits for everyone, nobody can write to a block
before all PEs have it.

`pgas_free` does a barrier first, so nobody is still writing to the block.

### src/rma.cpp

RMA = remote memory access.

- **`check`** runs before every call: are we initialized, is the PE number valid,
  is the address in the heap, is the PE alive.
- **`pgas_put`** splits the data in 1 MB chunks. For each one it adds 1 to
  `g.inflight[pe]` and sends a PUT. Each ACK takes 1 off again. A put to
  ourselves is just a memory copy.
- **`pgas_get`** sends a GET and waits for the reply with the same `seq`.
- **`pgas_quiet`** waits until `inflight` is 0 for all PEs.
- **`pgas_fence`** has almost nothing to do. All messages to one PE go through one
  TCP connection, which already keeps them in order.
- **Atomics** send an ATOMIC message. The PE that owns the memory does the
  operation with a hardware atomic and sends back the old value. This is why two
  PEs adding to the same counter don't lose updates.
- **`pgas_int64_wait_until`** keeps checking a word in our own heap until somebody
  changes it. It gives up on a timeout or if a PE dies.
- **Locks.** The lock is one word: 0 = free, otherwise owner + 1.
  `pgas_set_lock` tries to swap 0 for our number, and if that fails it sleeps a
  bit (20 us, doubling up to 1 ms) and tries again. `pgas_clear_lock` first calls
  quiet so our writes land before the next one gets in. Locks are spread over
  the PEs so PE 0 isn't overloaded. If the owner is dead, the next PE takes the
  lock over.

### src/message.cpp

`handle_msg` is one big switch that decides what to do with a message. It runs
on the progress thread, so this is the one-sided part.

| Message | What we do |
| --- | --- |
| PUT | copy the data into our heap, send ACK |
| ACK | one less put in flight |
| GET | send the data back |
| ATOMIC | do the operation, send the old value back |
| GET_REPLY, ATOMIC_REPLY | wake up the thread that is waiting |
| COLL | store it for the barrier/reduction that needs it |
| HEARTBEAT | nothing, any message already counts as a sign of life |
| MEMBER | somebody says a PE is dead, see `member.cpp` |
| BYE | that PE finished normally |

Messages from a PE that was declared dead are ignored.

### src/coll.cpp

Collectives are calls that all PEs make together.

**Barrier** (dissemination). In round k, send to the PE 2^k places to the right
and wait for the one 2^k places to the left. With 4 PEs:

    round 0:  0->1  1->2  2->3  3->0
    round 1:  0->2  1->3  2->0  3->1

After round 0, PE 1 knows 0 arrived. In round 1 it hears from PE 3, which had
already heard from 2. So two rounds are enough to know all 4 arrived, and no PE
is special.

**Reductions** (sum, min, max): everybody sends their value to everybody and
each PE calculates the result.

**Broadcast**: the root sends to everybody.

Each message has the epoch, the collective's number and the round on it, so a
fast PE's next barrier doesn't get mixed up with the current one.

### src/member.cpp

**Finding out that a PE died.** Either its socket closes (a crash, immediate) or
we hear nothing for 4 x 200 ms (frozen, or the cable is out). Heartbeats are only
sent if we sent nothing else for 200 ms.

**Agreeing on it**, example with 3 PEs where PE 2 crashes:

1. PE 0 notices. It marks 2 as dead and fails everything that was waiting on it.
2. PE 0 sends MEMBER "dead = {2}" to PE 1.
3. PE 1 does the same and sends "dead = {2}" to PE 0.
4. Both see that all the survivors have the same set, so they move to epoch 1.
   (The epoch is simply the number of dead PEs they agreed on.)
5. The next collective on each of them returns `PGAS_ERR_PEER_DEAD` once. After
   that barriers only include PE 0 and 1.

**Quorum.** If more than half of the group disappears at once, we assume that we
are the one who got cut off, and stop with `PGAS_ERR_ISOLATED`. This is what
happens when a frozen PE wakes up after the others already dropped it.

The set is stored as a 64 bit number with one bit per PE, so the limit is 64 PEs.

### src/transport_tcp.cpp

**Connecting.** For each pair, the lower PE dials and the higher one accepts, so
there is exactly one connection. Both send a Hello with the version, number of
PEs, heap size and job key, and refuse if they differ.

**Sending.** `transport_send` puts the message in that peer's queue and sends as
much as the socket takes. If the socket is full, the progress thread sends the
rest later. Sending never blocks. If it did, two PEs sending a lot to each other
could both get stuck.

**Receiving.** `progress_loop` uses `poll` to wait on all sockets. TCP doesn't
keep message boundaries, so `read_peer` remembers how much of the header and the
data it has so far, and calls `handle_msg` when the message is complete.

`TCP_NODELAY` is on, otherwise small messages can be held back.

### src/transport_grpc.cpp and proto/pgas.proto

The same four functions, on gRPC, to compare with TCP. **Not compiled yet, so
don't present it as working.**

- `pgas.proto` has one message, `Packet`, with the same fields as `Msg`, and one
  RPC that is a stream in both directions.
- Each pair of PEs keeps one stream open. A new RPC for every put would be slow.
- Each peer has a thread that reads and a thread that writes, so the reader never
  gets stuck on a write.

The rest of the library doesn't know which transport it has. The Makefile picks
one: `make` for TCP, `make grpc` for gRPC.

## 5. Other files

### Examples

| File | What it shows |
| --- | --- |
| `prodcons.cpp` | PE 0 writes a record to the others, who never call receive |
| `counter.cpp` | get + put loses updates, `fetch_add` doesn't |
| `kvtable.cpp` | key-value table. hash(key) picks the PE, so no cache server |
| `heat.cpp` | heat simulation, PEs exchange edge values. For scaling |
| `failover.cpp` | keeps running after a PE is killed |
| `pi.cpp` | reduction |
| `mixed.c` | C half of the C + Python test |

### Python

`python/pgas.py` loads `libpgas.so` with ctypes, so nothing to install.
`python/mixed.py` runs in the same job as `mixed.c`.

### Tests and benchmarks

| File | |
| --- | --- |
| `tests/test_core.cpp` | malloc, put, get, atomics, reductions |
| `tests/test_sync.cpp` | ordering, locks, big transfers, every PE sending at once, error codes |
| `tests/test_c_api.c` | the API works from plain C |
| `scripts/test_fault.sh` | kills and freezes a PE, the others must finish |
| `tests/bench.cpp` | latency, bandwidth, barrier, contention. Prints CSV |
| `tests/baseline.cpp` | plain TCP, with and without a relay in the middle. Only for comparing |

### Scripts

| File | |
| --- | --- |
| `scripts/pgasrun` | starts N processes with the right variables |
| `scripts/bench.sh` | runs all benchmarks, results go to `results/` |
| `scripts/mixed.sh` | even PEs run C, odd PEs run Python |

## 6. Questions we may get

**Is it really one-sided?** For the program yes, it never calls receive. Underneath,
a thread on the target does the copy. Avoiding that needs RDMA hardware.

**Who is the leader?** Nobody. All PEs run the same code.

**Raft, gossip or tree?** Closest to gossip, but only for who is alive. Raft would
need a vote on every write.

**Latency or consistency?** Latency by default. The programmer asks for consistency
with quiet, barrier or a lock.

**Are there race conditions?** Plain puts and gets can race, like normal memory. Use
atomics or locks. `counter` shows the difference.

**What happens if P2 dies?** The others notice in under a second, agree, and carry on.
P2's data is lost, because there is no replication.

**Can a new node join?** No, the hostfile is fixed at the start.

**What if the network splits in half?** Both halves would keep running. This is a
known weakness.

**What is RPC's role?** Shared memory is what the programmer sees, messages are how
it's done between machines.
