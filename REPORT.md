# Mini 2: Multi-process Shared Memory

Put your name and team here before submitting.

## 1. What we built

A library that gives processes on different machines a shared heap (PGAS).
With a cache like Redis, A sends data to a server and B fetches it from there,
which is two hops, and the server is a single point of failure. Here A writes
directly into B's memory and B's code doesn't do anything.

We focused on keeping it small and on what happens when a process dies.

## 2. Design

**Heap.** Each process (PE) has a 64 MB heap. All PEs call `pgas_malloc` in the
same order and get the same offset. An address is (PE, offset), since pointers
mean nothing on another machine. We compare a hash of the malloc/free calls on
all PEs to catch a mismatch.

**Put and get.** Each pair of PEs has one TCP connection. A progress thread in
the library polls all the sockets. When a PUT arrives it copies the data into
the heap and sends an ACK. Without RDMA hardware there is always some thread
doing the copy, so the one-sidedness is emulated. It's one-sided for the
application, not for the CPU.

**RPC and shared memory.** The shared memory is what the programmer sees. The
messages (RPC) are how we implement it between machines. The transport is
four functions, so it can be swapped: `transport_tcp.cpp` or `transport_grpc.cpp`.

**Latency or consistency?** Latency by default. A put returns right away and
there are no guarantees until a sync point (`quiet`, `barrier`, a lock). This is
the same idea as release consistency [3]. Waiting for every put to be confirmed
makes small puts about 7.5x slower (section 4). Ordering to the same PE is
free, because it's one TCP connection.

**Race conditions.** Normal puts and gets can race, like normal memory.
`examples/counter` shows it: with get + put most increments get lost if several
PEs run at once, with `fetch_add` the total is exact. Atomics run on the owner
of the memory using hardware atomics.

**Locks.** A lock is a word with the owner's number in it, taken with
compare-and-swap. In terms of the mutual exclusion phases: `set_lock` is Try
(retry with a growing delay), `clear_lock` is Exit (wait for our writes to land,
then release). Lamport's Bakery [5] only needs reads and writes, but a process
has to read the state of all N others to get in, which would be at least N
network round trips. With CAS it's one when nobody else wants the lock. The
downside is that ours isn't fair. If the owner dies the next one takes it over.

**Barrier.** Dissemination barrier [4]. log2(N) rounds and no root.

## 3. When a process dies

We assume processes crash or lose the network, not that they lie, so no
Byzantine voting.

- **No leader.** Every PE does the same thing, so there's no election and nobody
  to replace.
- **Detecting it.** A closed socket, or no message for 800 ms. Any message counts,
  heartbeats only go out when a link is idle. A shorter timeout finds
  failures faster but a slow machine could get kicked out by mistake.
- **Agreeing.** The PE that notices sends its set of dead PEs to the survivors.
  Everyone merges the sets and passes on anything new. When all survivors have
  reported the same set, they move to the next epoch. It's closest to gossip, except that
  with a full mesh we can tell everybody directly. We didn't use Raft because
  it would put a vote on every write, and the only thing we need to agree on is
  who is alive.
- **Quorum.** If a PE loses more than half of the group at once, it assumes it
  was the one that got cut off and stops. An exact half is allowed to
  continue, otherwise two PEs could never survive one failure. So a network
  split right down the middle would leave both halves running.
- **What the program sees.** The next collective returns `PGAS_ERR_PEER_DEAD` once
  on each survivor, then they carry on without it.

The dead PE's data is lost, we have no replication. Our plan for it would be
that PE i+1 keeps a copy of PE i's heap, at the cost of twice the writes. New
PEs can't join a running job either.

Tested with 3 PEs: after `kill -9` the other two noticed immediately (the socket
closes). When we froze a PE with SIGSTOP, which keeps its sockets open, they
noticed after about 780 ms. When it was resumed it stopped by itself.

## 4. Results

Apple M1, 8 GB, all processes **on one laptop** over loopback. Median of 5 runs, raw
data in `results/`. TODO: run on two machines with Ethernet.

Time for one write to be confirmed, in microseconds (p50):

| Size | raw TCP | pgas put + quiet | through a relay (2 hops) |
| --- | ---: | ---: | ---: |
| 8 B | 18 | 24 | 34 |
| 4 KB | 18 | 23 | 36 |
| 32 KB | 23 | 30 | 43 |
| 256 KB | 50 | 66 | 99 |
| 1 MB | 119 | 164 | 251 |

We are about 1.3-1.4x raw TCP and the relay is about 1.9-2.1x. The raw TCP number
for small messages was between 12 and 18 us in different runs, so the exact
ratio isn't reliable. On a real network the second hop should matter more.

| | 2 PEs | 3 PEs | 4 PEs |
| --- | ---: | ---: | ---: |
| barrier (us) | 17 | 43 | 54 |
| fetch_add on one counter (ops/s) | 83k | 88k | 106k |
| lock + unlock on one lock (ops/s) | 40k | 28k | 27k |

2 PEs need one barrier round, 3 and 4 need two. Use `fetch_add` instead of a
lock where possible.

8 byte puts: 40k/s with a quiet after each one, 308k/s with one quiet at the
end.

**Scaling.** The heat example doesn't get faster on one laptop:

| PEs | 4M cells total (strong) | 1M cells per PE (weak) |
| --- | ---: | ---: |
| 1 | 0.23 s | 0.04 s |
| 2 | 0.25 s | 0.14 s |
| 4 | 0.27 s | 0.26 s |

We think it's memory bandwidth. Four separate copies of the program that don't
communicate at all also slow down from 0.04 to 0.22 s. It has to be tested on
several machines, where each PE has its own memory.

## 5. Dependencies

`libpgas.so` is about 106 KB and only links the C and C++ standard libraries. gRPC
brings in protobuf, abseil and more. TODO: build the gRPC version and compare
latency and size.

## 6. Using it

- **Adopting:** one header, one library, a hostfile. No server to run.
- **Changing / removing:** the calls are close to OpenSHMEM, so moving to a real
  one is mostly renaming.
- **Languages:** C, C++ and Python (ctypes). C and Python can be in the same job.
- **When is it worth it?** When processes share small, often updated data and can
  accept that it's lost with its owner. Not when the data has to survive, or
  processes come and go.

## 7. Limits

- 64 PEs, and every PE connects to every other one
- little-endian machines only
- no encryption, the key only stops accidental connections
- lots of puts without a quiet use memory, because the send queue has no limit
- if a PE dies while others are inside `pgas_malloc`, the heaps can get out of
  sync. The next malloc reports it.

## References

1. OpenSHMEM specification 1.5, 2020. http://www.openshmem.org
2. Open MPI documentation, OpenSHMEM man pages. https://docs.open-mpi.org
3. K. Gharachorloo et al., "Memory Consistency and Event Ordering in Scalable
   Shared-Memory Multiprocessors", ISCA 1990.
4. D. Hensgen, R. Finkel, U. Manber, "Two Algorithms for Barrier
   Synchronization", Int. Journal of Parallel Programming, 1988.
5. L. Lamport, "A New Solution of Dijkstra's Concurrent Programming Problem",
   CACM, 1974.
