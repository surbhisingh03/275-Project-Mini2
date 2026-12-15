# Findings from testing on two laptops

Notes from running the library on two MacBooks, first over a phone hotspot and
then over a wired router (December 2026). What went wrong, why, and what we did
about it. The results so far are at the end.

## Setup 1: phone hotspot

| | |
| --- | --- |
| Network | iPhone Personal Hotspot, both laptops on Wi-Fi (`en0`) |
| Addresses | IPv6 link-local (`fe80::...%en0`) |
| Laptop B | PE 0 (and PE 1 in 4-PE runs), listed first in the hostfile |
| Laptop A | PE 1 (PE 2 and PE 3 in 4-PE runs) |
| Code | commit `929a956` (IPv6 support), rebuilt on both laptops |

Environment, set in each terminal on both laptops:

    export PGAS_KEY=demo1 PGAS_STARTUP_TIMEOUT=60 PGAS_COLL_TIMEOUT=300 PGAS_HB_MS=1000 PGAS_HB_MISS=10

For the failure tests, `PGAS_HB_MS=500 PGAS_HB_MISS=6` notices a dead PE faster.

`hosts` (2 PEs):

    [fe80::<laptop B>%en0]:25000
    [fe80::<laptop A>%en0]:25000

`hosts4` (4 PEs):

    [fe80::<laptop B>%en0]:25000
    [fe80::<laptop B>%en0]:25001
    [fe80::<laptop A>%en0]:25000
    [fe80::<laptop A>%en0]:25001

Find the address with `ifconfig en0 | grep "inet6 fe80"`. It can change when a
laptop reconnects or restarts, so check it before every session. Don't commit
`hosts` or `hosts4`.

Start the laptop with the higher PE numbers (A) first. The other one has
`PGAS_STARTUP_TIMEOUT` seconds to start.

## Setup 2: router with USB-C Ethernet (works, preferred)

| | |
| --- | --- |
| Network | home router, each laptop on a LAN port with a USB-C Ethernet adapter. The router has no internet. |
| Laptop A | Ethernet `en6`, `192.168.0.102` (DHCP from the router) |
| Laptop B | Ethernet `en5`, `192.168.0.103` (DHCP from the router) |
| Internet | stays on Wi-Fi: Wi-Fi is first in the service order on both laptops (finding 10) |
| Round trip | `ping` about 1.7-2.0 ms, no loss |
| Code | commit `929a956`, rebuilt on both laptops |

`hosts` (2 PEs), B first as before:

    192.168.0.103:25000
    192.168.0.102:25000

`hosts4` (4 PEs):

    192.168.0.103:25000
    192.168.0.103:25001
    192.168.0.102:25000
    192.168.0.102:25001

Plain IPv4 works here, so the fe80 addresses aren't needed. The default
timeouts were fine; none of the hotspot settings were needed.

Find each laptop's Ethernet device with `networksetup -listallhardwareports`
("USB 10/100/1000 LAN"), then its address with `ipconfig getifaddr en6`.

## Problems we hit

### 1. No Ethernet port

The MacBooks have no Ethernet port, so we couldn't use the switch. Other ways to
connect them: USB-C Ethernet adapters, a Thunderbolt cable (Thunderbolt Bridge),
the same Wi-Fi, or several PEs on one laptop (`scripts/pgasrun -n N`). We used a
phone hotspot.

School Wi-Fi usually doesn't let laptops talk to each other, so it is no use here.

### 2. The hotspot gives no real IPv4 address

`ipconfig getifaddr en0` printed nothing, and `ifconfig en0` showed:

    inet 192.0.0.2 netmask 0xffffffff

**Why:** the phone's carrier network is IPv6-only. macOS makes up `192.0.0.2`
(464XLAT/CLAT) so IPv4 internet still works. Both laptops get the same fake
address, so they can't reach each other over IPv4.

**What didn't work:** adding a manual IPv4 address on Wi-Fi
(`sudo ifconfig en0 alias 10.10.10.x`). The phone didn't pass IPv4 between the
laptops. `ping6 ff02::1%en0` (ping every device on the network) did show the
other laptop, so IPv6 between the laptops works.

**What we did:** added IPv6 support (commit `929a956`):

- `src/init.cpp`: the hostfile accepts `[ipv6]:port`. The port is after the last colon.
- `src/transport_tcp.cpp`: connects with `AF_UNSPEC`. Listens on an IPv6 socket
  with `IPV6_V6ONLY` off, so it takes IPv4 and IPv6 connections.
- `tests/baseline.cpp`: the same change, so the TCP baseline also runs over IPv6.

`make test` on one laptop still passes. Plain IPv4 hostfiles work as before.

### 3. The manual IPv4 address broke school Wi-Fi

After the hotspot tests, Laptop A wouldn't work on school Wi-Fi.

**Why:** the `10.10.10.1` alias was still on `en0`, and with a `/8` mask (the
command had no `netmask` keyword). School Wi-Fi uses `10.x.x.x`, so the two
clashed.

**Fix:** `sudo ifconfig en0 -alias 10.10.10.1`, then `sudo ipconfig set en0 DHCP`,
or restart. We don't need the alias any more.

**Side note:** `networksetup -getairportnetwork en0` says "not associated" even when
connected, on recent macOS. Don't trust it.

### 4. `git push` did nothing

`git commit` opened `.git/COMMIT_EDITMSG` in VS Code. It was closed without a
message, so the commit was aborted and there was nothing to push. Use
`git commit -m "..."`.

### 5. Laptop B doesn't accept incoming connections

PE 0 on Laptop A: `can't reach PE 1 at fe80::...`. Ping from B to A worked, ping
from A to B didn't.

**Why:** something on Laptop B (the macOS firewall or stealth mode) blocks incoming
traffic. B can open connections, it just can't accept them. In our transport the
lower PE dials the higher one, so whoever has PE 1 must accept.

**What we did:** listed Laptop B first in the hostfile, so it has the lower PEs and
only ever dials out. The baseline benchmark's `echo` server also runs on Laptop A.

The other fix would be to turn off Laptop B's firewall. Both work.

### 6. Laptop B ran an old binary

Laptop B printed `pgas_init: could not connect to PE 1 at [...]`. That message is
not in the current code. It was in the old `src/pgas.cpp` (commit `d2a9370`).

**Why:** Laptop B had pulled the new code but not rebuilt it.

**Fix:** `make clean && make` after every pull. Check with
`git log -1 --oneline` that both laptops are on the same commit.

### 7. `test_sync` failed on the shared counter

    FAIL pe 0 line 122: pgas_int64_fetch(c, 0) == 5000 * (int64_t)np
    pgas PE 1: PE 0 is dead

**Why:** a timeout, not a bug. In `test_counter` (`tests/test_sync.cpp:118`)
each PE does 5000 blocking `fetch_add` calls on PE 0. On PE 0 they are local and
take no time. On PE 1 every call is a full round trip over the hotspot (15-40 ms),
so 5000 take 75-200 s. With `PGAS_COLL_TIMEOUT=60`, PE 0 gave up at the barrier,
read a counter below 10000 and failed. Then it exited, and PE 1 reported it as dead.

**Fix:** `export PGAS_COLL_TIMEOUT=300` on both laptops. `counter 2000` needs it too.

**For the report:** every blocking atomic costs one network round trip. Over Wi-Fi
that's thousands of times slower than on one machine. Use non-blocking puts and
fewer, bigger operations. Also: when PE 0 exited, PE 1 noticed straight away.

### 8. `test_sync` failed again: both PEs said the other one was dead

With `PGAS_COLL_TIMEOUT=300`, both laptops printed at about the same time:

    pgas PE 1: no heartbeat from PE 0
    pgas PE 0: no heartbeat from PE 1
    FAIL pe 0/1 line 122: pgas_int64_fetch(c, 0) == 5000 * (int64_t)np

**Why:** a PE is declared dead after `PGAS_HB_MS x PGAS_HB_MISS` with nothing
received (500 ms x 6 = 3 s, `src/member.cpp:34`). Any message counts, and both
PEs were sending all the time. So when both give up together, the hotspot carried
nothing in either direction for over 3 s. Phone hotspots do that: the phone
saving power or locking its screen, AirDrop (AWDL) taking the Wi-Fi radio to
another channel, or TCP waiting longer and longer to resend after packet loss.

**Fix:**

- More slack: `export PGAS_HB_MS=1000 PGAS_HB_MISS=10` (dead after 10 s).
- Steadier link: phone awake and plugged in, AirDrop off on both laptops
  (`sudo ifconfig awdl0 down` until restart), everything close together.
- Check the link: `ping6 -c 300 -i 0.2 <A>%en0` from B. Look at loss and max time.
- For the failure tests the shorter settings are fine again (500 x 6), because
  they don't make thousands of round trips.

**For the report:**

- The failure detector worked as designed, but a long pause on the link looks
  the same as a crash. Short timeouts catch crashes fast but give false alarms
  on Wi-Fi. Long ones don't, but take longer to notice a real crash.
- With 2 PEs each side lost exactly half. Quorum only stops a PE when *more*
  than half is gone, so both would have carried on alone. This is the split brain
  case from IMPLEMENTATION.md, and here it happened by accident.

### 9. eduroam doesn't let laptops reach each other

Both laptops were on the same eduroam subnet (`10.250.0.0/16`). A `nc` test on
port 41873 never arrived. Ping failed both ways, and neither laptop could find
the other's hardware address (`arp` showed "incomplete" on B and "no entry" on A).

**Why:** eduroam has client isolation. The network drops traffic between
connected devices, whatever the laptops' firewalls say. Laptop A's firewall was
set up correctly (block-all off, signed software allowed, stealth off).

**What we did:** stopped there and didn't try to get around it, which could break
the school network's rules. Hole punching wouldn't help anyway, because isolation
drops traffic in both directions. On eduroam we use Tailscale: its relays carry
the traffic over the internet, encrypted, so the laptops don't need to talk
directly. Its `100.x.y.z` addresses work with the code as it is.

### 10. Plugging into the router cut off the internet

As soon as the Ethernet cable was in, Wi-Fi internet stopped working on the laptop.

**Why:** macOS sends internet traffic over the highest service in the network
service order that is connected. The USB Ethernet adapter was above Wi-Fi, and
the router has no internet connection.

**Fix:** System Settings → Network → "…" → Set Service Order, drag Wi-Fi above
the USB LAN adapter. Check with `route -n get default` (should say `en0`) and
`route -n get 192.168.0.103` (should say the Ethernet device). Traffic between
the laptops still goes over the cable, because `192.168.0.0/24` is only reachable
through it. If it still breaks, give the Ethernet adapter a manual IP with no
router (gateway).

**Watch out:** the router's subnet must not overlap with the Wi-Fi one. School
Wi-Fi is `10.251.0.0/16`, the router is `192.168.0.0/24`, so no clash.

### 11. "No route to host" from inside VS Code

`ping 192.168.0.103` run from VS Code (Claude Code's shell) on Laptop A gave
`sendto: No route to host`, but the same ping from the user's terminal worked
(about 2 ms). `arp -a` already had B's hardware address, so the cable and router
were fine.

**Why:** macOS Local Network privacy. An app that hasn't been allowed to use the
local network gets `EHOSTUNREACH`, which looks like a routing problem. It would
block our PGAS programs too if started from that app.

**Fix:** System Settings → Privacy & Security → Local Network, turn on Visual
Studio Code and Terminal, then quit and reopen the app. Or run the programs from
Terminal.app.

### 12. Both PEs rejected each other: different `PGAS_KEY`

    A: pgas PE 1: rejected a connection, it's not from our job
    B: pgas PE 0: PE 1 refused us (different key, heap size, hostfile or version)

**Why:** Laptop B still had `PGAS_KEY=demo1` exported from the hotspot sessions
(the `export` line in Setup 1). Laptop A had no key. The handshake compares the
protocol version, the number of hostfile lines, the heap size and the key
(`src/transport_tcp.cpp`, `hello_matches`). Everything else matched.

**Fix:** `unset PGAS_KEY` on B, or set the same key on both. When the handshake
fails, check `echo "[$PGAS_KEY] [$PGAS_HEAP_SIZE]"` on both laptops first.

**For the report:** the check did its job. It is meant to stop a process from
another run joining by accident, and it did, with a clear message on both
sides. The message could say *which* field differs, though; that would have
saved a round of checking.

### 13. `failover`: startup failed, then "Address already in use"

First try:

    B: pgas PE 0: can't reach PE 1 at 192.168.0.103:25001
    A: pgas PE 3: only 1 of 3 lower PEs connected

Second try, on A:

    pgas PE 2: can't listen on port 25000: Address already in use

**Why:** first, PE 1 on B was started too late. All PEs must connect within
`PGAS_STARTUP_TIMEOUT` (15 s), and starting 4 terminals by hand is close to that.
Killing PE 2 by hand was also too slow: `failover` runs 200 rounds of about
20 ms, so it is over in about 5 s. Second, an old `failover` had been stopped with
Ctrl+Z, not Ctrl+C. `ps` showed it in state `T` (suspended), still holding port 25000.

**Fix:**

- `PGAS_STARTUP_TIMEOUT=60` for 4-PE runs started by hand.
- Let the program kill itself: `./build/failover 200 2 kill` on all 4 PEs makes
  PE 2 kill itself at round 10.
- Free the port: `lsof -nP -iTCP:25000-25001`, then `kill -9 <pid>`. Stop
  programs with Ctrl+C, never Ctrl+Z.

## PGAS-TCP vs PGAS-gRPC

Both are the same PGAS library. Only the transport under it changes:
PGAS-TCP uses our own sockets (`src/transport_tcp.cpp`), PGAS-gRPC uses gRPC
(`src/transport_grpc.cpp`). This answers the brief's "dependency complexity
versus bespoke" question with numbers.

**PGAS-gRPC works.** It had never been compiled before. With Homebrew gRPC
1.86.0 and protobuf 36.2 it compiled on the first try (`make grpc`) and passed
the whole `make test` suite, including both failover tests (kill noticed after
about 5 ms, freeze after about 790 ms). README and REPORT still say it is
untested; update them.

Measured on Laptop A (Apple M1), one laptop over loopback, 2 PEs, median of 3
runs. Raw data in `results/transport/`.

Footprint:

| | PGAS-TCP | PGAS-gRPC | |
| --- | --- | --- | --- |
| extra packages to install | 0 | 7 (grpc, protobuf, abseil, openssl, c-ares, re2, ca-certificates) | |
| install size | 0 | about 94 MB | |
| `libpgas.so` | 106 KB | 348 KB | 3.3x |
| `libpgas.a` | 1.7 MB | 8.2 MB | 4.7x |
| libraries loaded by an example | 2 (libc++, libSystem, both part of macOS) | 87 (78 are abseil) | 43x |
| clean build | 8.2 s | 11.9 s | 1.45x |
| transport code we maintain | 353 lines | 213 lines + 20-line `.proto` | 0.6x |
| code generated by `protoc` | 0 | 1,679 lines | |
| memory per process (prodcons) | 1.5 MB | 18 MB | 12x |

Speed:

| | PGAS-TCP | PGAS-gRPC | |
| --- | ---: | ---: | ---: |
| put 8 B, p50 | 24.7 us | 96.0 us | 3.9x slower |
| put 8 B, p99 | 45.8 us | 130.6 us | 2.9x slower |
| put 1 MB, p50 | 169 us | 358 us | 2.1x slower |
| 1 MB put bandwidth | 11,356 MB/s | 4,755 MB/s | 0.42x |
| barrier | 18 us | 55 us | 3.1x slower |
| contended `fetch_add` | 79.8k ops/s | 20.6k ops/s | 0.26x |
| lock + unlock | 39.7k ops/s | 10.2k ops/s | 0.26x |
| 8 B puts, one quiet at the end | 316k ops/s | 47.6k ops/s | 0.15x |

**For the report:**

- gRPC means about 40% less transport code to write, plus tested framing.
- PGAS-TCP has no dependencies, is 3x smaller, uses 12x less memory and has about
  4x lower latency for small messages. gRPC's fixed cost per message (HTTP/2
  framing, protobuf encoding, its own threads) hurts most on small operations,
  which is what PGAS mostly does (atomics, locks, flags). For 1 MB the gap is about 2x.
- Owning gRPC means 87 libraries pinned to matching gRPC/protobuf/abseil
  versions on every machine. PGAS-TCP needs only a C++17 compiler.
- Our choice: PGAS-TCP. Keeping the transport behind four functions is what let
  us build and measure the gRPC option without touching the rest.
- Not measured yet: the two-laptop comparison (needs `brew install grpc
  pkg-config && make grpc` on B too). The network round trip should make the
  gap smaller there.

### How the two transports differ inside

Everything above the transport is shared and produces the same 56-byte `Msg`
header plus data. The transport is four functions (`src/internal.h:138`).

| | PGAS-TCP | PGAS-gRPC |
| --- | --- | --- |
| connection per pair of PEs | one TCP socket | one gRPC bidirectional stream over HTTP/2 |
| on the wire | the `Msg` struct as it is in memory, then the data | protobuf `Packet` (every field copied, data copied), in HTTP/2 frames |
| who sends | the calling thread writes to the socket itself if nothing is queued | queued; a per-peer writer thread wakes up, then gRPC's own threads write |
| who receives | one progress thread `poll()`s all sockets | gRPC threads decode, a per-peer reader thread calls `handle_msg` |
| threads per process, 4 PEs | **3** (main, progress, heartbeat) | **20** (reader + writer per peer, plus gRPC's pool) |
| listens on | IPv6 socket with V6ONLY off: IPv4 and IPv6 | `0.0.0.0`: **IPv4 only** |

Measured thread counts with `ps -M` during a 4-PE `failover` run on one laptop.

**Cost per message:** a round trip (put + ACK) is about **71 us** slower with gRPC
(96 vs 25 us on loopback): protobuf copy, waking the writer thread, encoding,
HTTP/2 framing, and two or three hand-offs between gRPC threads, in each direction.
For 8 B that's almost all the work; for 1 MB copying the data dominates, so the
gap shrinks to about 2x.

**Prediction to check across laptops:** with a 2 ms round trip on the router,
71 us is about 3.5% more per operation, so PGAS-gRPC should be nearly as fast
as PGAS-TCP there.

**PGAS-gRPC would not have worked on the hotspot:** it listens on `0.0.0.0`,
so it can't accept the IPv6 link-local (`fe80`) connections Setup 1 needed. The
IPv6 change in commit `929a956` only touched the TCP transport. Fine on the router
(IPv4). Fix if needed: listen on `[::]` instead.

### When to use which

The API and behaviour are the same, so this is a deployment choice; a rebuild
switches it.

- **PGAS-TCP (default):** trusted LAN or cluster, many small operations
  (atomics, locks, flags), small footprint wanted.
- **PGAS-gRPC:** only when gRPC buys something: TLS/authentication (one-line
  change from `InsecureChannelCredentials`; PGAS-TCP has no encryption), fitting
  into existing gRPC/HTTP/2 infrastructure (proxies, service mesh, monitoring),
  slow networks where 71 us disappears in the round trip, or mostly large
  transfers.
- **Not a reason:** "other languages for free". The `.proto` can generate Go or
  Java stubs, but the PGAS logic (heap, atomics, barrier, membership) is in C++, so
  a Go PE would have to reimplement all of it. Language support comes from the C
  API (and ctypes for Python), not from gRPC.

## Buddy replication and failover (design doc features 15 and 16)

Built on 2026-12-11, in `src/replica.cpp`. Off by default; `PGAS_REPLICATE=sync`
or `async` on every PE turns it on. The handshake checks that all PEs use the
same setting. The wire format changed (a `target` field), so `VERSION` is now 3:
**both laptops must pull and rebuild**, or they refuse each other.

### How it works

- **Who serves what:** logical PE L's memory lives on `host_of(L)`, the first
  live process at or after L in the ring. While everyone is alive that's L.
  The host's **buddy** is the next live process after it.
- **Feature 15, replication:** the host applies a put or atomic, then sends the
  result to its buddy, in the order it applied them. *sync*: the writer's ACK
  waits for the buddy's confirmation. *async*: ACK straight away.
- **Feature 16, promotion:** when a host dies, its buddy is by definition the
  new `host_of(L)`. After the survivors agree on the dead set, it turns the backup
  into the live copy. `pgas_n_pes()` doesn't change. Writers resend everything
  the dead host never acknowledged, with the same sequence number.
- **Exactly once:** the host records the last (writer, seq) applied for each
  logical PE and the backup gets it with every write. A resent write the backup
  already had is answered from that record and not applied again.
- **Ready for the next failure:** after promotion, every survivor copies the
  memory it serves to its new buddy. Only up to the highest allocated block is
  sent, not the whole 64 MB heap.
- **No overtaking:** while a failover is in progress, new requests wait until
  the resends have gone out, so a new write can't overtake an older resent one.
- **Not replicated:** plain C stores into a PE's own heap (the library never
  sees them; call `pgas_backup(ptr, n)`), and data written by broadcast or
  reductions.
- **Split brain:** a PE that's cut off from most of the group (`ISOLATED`) refuses
  writes, so a replaced host can't keep taking them. That's the lease idea from
  the design doc, built on the existing quorum rule. An exact half split still
  leaves both halves running.

New API: `pgas_replication()`, `pgas_host_of(pe)`, `pgas_backup(ptr, n)`.
Test: `examples/buddy.cpp`, `make test-replica`.

### Results (one laptop, loopback)

`buddy`: the victim PE holds a table and a counter. All others `fetch_add` to
the counter in a loop, and the victim kills itself mid-run (`kill -9`).

| Test | Runs | Result |
| --- | ---: | --- |
| sync, 3 and 4 PEs, 6 victim/PE-count combinations, kill at 130-400 ms | 60 | **60 pass**: counter = acknowledged fetch_adds exactly, table read back from the backup |
| async, same 6 combinations | 60 | **60 pass** |
| sync, 4 PEs, victim 3, with logging | 15 | 15 pass. Resends in 14 runs; in 8 runs the new host **dropped 13 duplicates** in total that would otherwise have been counted twice |
| `make test` with `PGAS_REPLICATE=sync` and `async` | | **pass**: replication doesn't change normal behaviour, including the kill/freeze tests |
| `make test` with replication off | | **pass**: nothing changed for the default |
| PGAS-gRPC, `buddy`, sync, 4 PEs | 3 | **3 pass** |

Sample output (3 PEs, PE 2 killed):

    pgas PE 0: PE 2 died, serving its memory from our backup
    pgas PE 1: copied 1 heap(s), 0.6 KB each, to new buddy PE 0 (0.0 ms)
    pgas PE 0: copied 2 heap(s), 0.6 KB each, to new buddy PE 1 (0.0 ms)
    PE 2's memory is now served by PE 0
    counter 6000, acknowledged fetch_adds 6000, failed 0: ok, none lost or doubled
    table rows read back from the backup: 3 of 3

Cost: 3 PEs on one laptop, median of 3 runs. Raw data in `results/replication/`.

| | off | async | sync | sync / off |
| --- | ---: | ---: | ---: | ---: |
| put 8 B, p50 | 25.2 us | 35.5 us | 47.5 us | 1.9x |
| put 1 MB, p50 | 168 us | 300 us | 379 us | 2.3x |
| get 8 B, p50 | 25.3 us | 25.5 us | 25.9 us | 1.0x |
| atomic 8 B, p50 | 24.6 us | 33.2 us | 46.8 us | 1.9x |
| 1 MB put bandwidth | 11,655 MB/s | 4,222 MB/s | 4,240 MB/s | 0.36x |
| 8 B puts, quiet each | 38.4k/s | 29.0k/s | 20.9k/s | 0.54x |
| barrier | 43.8 us | 43.0 us | 43.1 us | 1.0x |
| contended fetch_add | 90.5k/s | 73.6k/s | 47.6k/s | 0.53x |
| lock + unlock | 27.9k/s | 22.9k/s | 12.8k/s | 0.46x |

**For the report:**

- **sync costs one extra hop per write:** writer → host → buddy → host → writer.
  Puts and atomics take about 1.9x as long. Reads and barriers cost nothing extra,
  because they don't change memory. The design doc predicted "roughly double the
  network writes", and that's what we see.
- **Bandwidth drops to about a third:** every byte crosses the network twice, and
  on one laptop all three processes share the same memory bandwidth. Across
  machines, expect closer to half.
- **async never lost anything in 60 kill tests,** and that's expected: the host
  sends the copy to the buddy *before* it replies to the writer, and after
  `kill -9` the operating system still delivers what is already in the socket
  buffers. async only loses acknowledged writes when a whole machine or the
  network fails. A process crash doesn't. That's the trade-off to explain:
  async protects against process crashes almost for free in our tests, sync also
  protects against machine crashes.
- **Exactly-once matters:** 13 resent `fetch_add`s in 15 runs had already reached
  the backup. Without the (writer, seq) record they would have been counted twice.
- **Remaining limits:** a host and its buddy dying at the same time (before the
  re-copy) loses that memory, there's one backup per PE, and new PEs still
  can't join.
- **Not measured yet:** the same tests across the two laptops (4 PEs, kill one of
  A's PEs), and how long the full copy takes for a big heap over Ethernet.

## Demo trace (`PGAS_TRACE=1`)

The first two-laptop runs passed, but the output only showed the end result
(`pe 1 read "..."`), so it wasn't clear what moved where. `PGAS_DEBUG=1` existed
but printed raw lines (`[pe 0] -> 1 PUT off=64 len=8`) mixed with heartbeats.
Added a plain-words trace on 2026-12-11.

Each line: `[PE <n> <thread> <ms since start>]` and what happened. `app` = the
user's program, `net` = the library thread that applies incoming messages,
`hb` = heartbeats. `->` sent, `<-` received, `**` an event (death, takeover,
duplicate dropped). Written as one `write()` per line so lines from different
threads don't mix.

What it shows, per feature:

| Feature | What the trace shows |
| --- | --- |
| one-sided put | `put ... -> PE 1` on PE 0's `app`, then `<- PUT from PE 0 ... Our program was not involved` on PE 1's `net`, ACK back |
| fence / quiet | fence sends nothing (one ordered connection); quiet says how many puts it waits for |
| flag wait | `wait_until` on the consumer, and when the other PE's put satisfied it |
| atomics | `<- ATOMIC fetch_add(+1) from PE 1 at offset 64: 3 -> 4` on the owner |
| race | get + put from two PEs interleaving on the same counter (the lost update) |
| barrier | each round: `tell PE x we're here, wait for PE y`, no leader |
| malloc | the offset, the same on every PE |
| failure | `** PE 2 is dead`, the dead-set messages, `all survivors agree ... epoch 0 -> 1` |
| replication | `-> copy to buddy`, `<- backup copy ... kept in case PE 2 dies`, ACK held until the buddy confirms |
| failover | `** PE 2 died, serving its memory from our backup`, `** resending`, `** ... backup already had, not applied again` |

Changed for it: `prodcons` consumers now use `pgas_int64_wait_until` instead of
spinning on plain loads, which the library can't see. Same behaviour, but now
traced. Trace off (the default) costs one `if` per call. `make test` and
`make test-replica` still pass, and the trace works on PGAS-gRPC too.

Found when re-checking after the rebase onto main:

- `PGAS_TRACE=2` shows no heartbeats in `prodcons`, `heat` or `counter`. That's
  correct: a heartbeat is only sent after 200 ms with nothing else sent to that
  PE, and those programs never go quiet that long. Any normal message counts as
  a sign of life. To show heartbeats, use a PE that sleeps, e.g. one that waits
  1 s before its barrier.
- The `not applied again` line (duplicate dropped) only shows in some `buddy`
  runs: 2 of 5 traced runs on one laptop. It needs the victim to die after the
  backup applied a write but before the ACK got back to the writer. Run the
  demo two or three times if you want to point at it.
- Full re-check on the rebased branch: `make test` with REPLICATE off/async/sync,
  `make test-replica` (8/8), `make test-grpc`, and `test_buddy.sh` on the gRPC
  build (8/8) all pass.

### Demo commands for the two laptops

Same `hosts`/`hosts4` as Setup 2, B first. Start all PEs within 15 s (use
`PGAS_STARTUP_TIMEOUT=60` for 4).

    # 1. one-sided put (2 PEs)
    PGAS_TRACE=1 PGAS_PE=0 PGAS_HOSTFILE=hosts ./build/prodcons      # B
    PGAS_TRACE=1 PGAS_PE=1 PGAS_HOSTFILE=hosts ./build/prodcons      # A

    # 2. lost update vs atomic, small count (2 PEs)
    PGAS_TRACE=1 PGAS_PE=<n> PGAS_HOSTFILE=hosts ./build/counter 3

    # 3. failover with buddy replication (4 PEs, PE 3 on A dies after 5 ms)
    PGAS_REPLICATE=sync PGAS_TRACE=1 PGAS_STARTUP_TIMEOUT=60 PGAS_PE=<n> PGAS_HOSTFILE=hosts4 ./build/buddy 30 3 5

Each laptop only prints its own PEs' lines. Put the two terminals side by side:
PE 0's `put ... -> PE 1` on B and PE 1's `<- PUT from PE 0` on A.

## Results so far

| Test | Command | Result |
| --- | --- | --- |
| 1 | `prodcons` | **pass**. PE 0 (B) put a record into PE 1 (A), A never called receive |
| 2 | `test_core` | **pass** on both PEs (puts, gets, ~200 atomics, 49 barriers) |
| 3 | `test_sync` | failed twice: 60 s timeout (finding 7), then heartbeat loss on the hotspot (finding 8). Next try: `PGAS_HB_MS=1000 PGAS_HB_MISS=10` |
| 4-9 | `test_c_api`, `pi`, `mixed.sh`, `heat` | not run yet |
| | benchmarks across laptops | not run yet |

Over the router (Setup 2), 4 PEs (B: PE 0-1, A: PE 2-3) unless noted:

| Test | Command | Result |
| --- | --- | --- |
| 10 | `prodcons` (2 PEs) | **pass**. PE 0 (B) wrote the record into PE 1 (A), checksum 3633, no receive call |
| 11 | `counter 2000` | expected 8000, get + put **4138** (about half the updates lost, as designed), fetch_add **8000** at **7,440 ops/s** |
| 12 | `kvtable` | **pass**, 4000 keys, 0 errors. put 4,484 ops/s, get 16,797 ops/s |
| 13 | `failover 200 2 kill` | **pass**. PE 2 killed itself at round 10. PE 0 noticed in 2 ms, PE 3 in 3 ms, `epoch 1, 3 alive`, both finished 200 rounds |

Only PE 0 prints in `counter` and `kvtable`; the others exit quietly.

**For the report:**

- **Network cost of a blocking atomic:** contended `fetch_add` with 4 PEs was
  106k ops/s on one laptop (REPORT §4) and 7.4k ops/s across the cable, about
  14x slower. Each call is a full round trip to PE 0.
- **kvtable get is about 3.7x faster than put:** a put is a compare-and-swap to
  claim the slot, take the lock, put the value, release the lock (about 4 round
  trips). A get is usually one `pgas_get`.
- **Failure detection:** `kill -9` is noticed in 2-3 ms across machines, because
  the OS closes the socket and the other side sees it straight away. The 800 ms
  heartbeat timeout only matters when a process hangs but keeps its sockets
  open (the `stop` variant).

`test_core` prints `pgas_malloc: heap is full, raise PGAS_HEAP_SIZE` during the run.
That's expected: the test asks for a huge block on purpose to check that the error
is returned (`tests/test_core.cpp:258`).

## Checklist for the next session (router)

1. Both laptops' Ethernet adapters in LAN ports on the router. Wi-Fi first in the service order.
2. `ipconfig getifaddr en6` (A) / `en5` (B). Check they are still `.102` / `.103`; DHCP can change them.
3. `ping` both ways from Terminal.app.
4. Same commit on both, `make clean && make`.
5. Same `hosts` / `hosts4` on both, B first.
6. `echo "[$PGAS_KEY]"` on both: empty on both, or the same.
7. `lsof -nP -iTCP:25000-25001` on both: nothing should be listening.
8. 4-PE runs: add `PGAS_STARTUP_TIMEOUT=60`.
9. For PGAS-gRPC: `make grpc` on both laptops and run `./build/grpc/...` on all PEs. A TCP PE and a gRPC PE can't talk to each other.
10. Since the replication change, `VERSION` is 3: both laptops on the same commit, rebuilt. For the failover demo, set the same `PGAS_REPLICATE=sync` on every PE.

## Checklist for the next session (hotspot)

1. Both laptops on the hotspot. `ifconfig en0 | grep "inet6 fe80"` on each.
2. `ping6 -c 3 <other>%en0` from B to A. A to B may fail because of B's firewall, that's fine.
3. Same commit on both (`git log -1 --oneline`), then `make clean && make`.
4. Write `hosts` / `hosts4` with B first, the same on both laptops.
5. `export` the variables above in every terminal.
6. Start A first, then B.
7. Afterwards: `pkill -f build/`, turn the firewall back on, go back to normal Wi-Fi.

---

# Plan v2 (branch `plan-v2`): the rebuilt library, 3 laptops

We rebuilt the library to match the new plan: Part 1 features F1–F10 and F13,
Part 2 cases C1–C12 and experiments P1–P10. Everything else was removed: the
raw-TCP transport, python, examples, the old tests and the old results. The old
code is still in the `replication` branch history. The transport is gRPC only.
README.md has the 3-laptop demo commands (`scripts/labrun` + `lab/*.conf`).
`make test` gives **25/25, run twice in a row** (one laptop, loopback).

### 14. Startup took 30 s: the lease wait never woke up

**What happened.** Every `pgas_init` took exactly 30 s.

**Why.** Init waits until this PE holds a lease, meaning a majority has echoed
one of its heartbeats. It waited on a condition variable, but the heartbeat
handler that records echoes never notified it. So init woke only when the
startup timeout ran out.

**Fix.** Poll every 5 ms. Startup is now about 234 ms.

**Lesson.** A condition variable wait needs a notify on every path that changes
the condition.

### 15. "FAILOVER" matched the test script's "FAIL" check

Five tests (C6, C7, C8, C8r, C11) were marked failed even though they had
passed. The script treated any line containing "FAIL" as a failure, and every
failover run prints a `FAILOVER (view 1, …)` timing line. The pattern is now
`FAIL:`.

### 16. Staleness without a fence only shows when data and flag live on different PEs

**Setup.** C4: the producer puts the data, then the flag; the consumer waits for
the flag, then reads the data.

**When data and flag are on the same PE, nothing goes wrong.** Both puts travel
on one ordered gRPC stream, so the flag can never overtake the data, fence or
no fence.

**With `--split`, staleness appears.** The data is on PE 2 and the flag on PE 1,
with lock-step rounds of 256 KB blocks. Without a fence, 29 of 100 rounds read
stale data. With `pgas_fence` between the two puts, 0 of 100 were stale.

**Lesson.** Ordering comes from the per-pair stream. A fence is needed exactly
when two different streams are involved.

### 17. clear_lock on a free lock used to succeed

The UNLOCK check only compared the holder field. Now:
- if `now_serving >= next_ticket` (the lock is free), or
- if the holder is not the caller,

the call returns `PGAS_ERR_NOT_OWNER`. This is part of C12.

### 18. P8: the ticket lock beats the Bakery lock, and the gap grows with N

Locally, 200 locks per PE:

| N | ticket locks/s | Bakery locks/s |
| --- | --- | --- |
| 2 | 2725 | 1840 |
| 3 | 1711 | 1604 |
| 4 | 1411 | 979 |
| 6 | 1289 | 532 |

- **Ticket lock:** acquiring costs one `fetch_add`, then polling one word.
- **Bakery lock:** acquiring has to read every other PE's `choosing[]` and
  `number[]` entries, so it costs O(N) remote gets.

**Measurement note.** We first timed only PE 0's loop, which made the numbers
noisy. It is now measured barrier to barrier. The lock's polling backoff cap
was also lowered from 1 ms to 200 µs; with 1 ms, sleep time dominated.

### 19. P10: detection time equals suspect_timeout_ms, but only for a silent failure

| Failure | suspect_timeout_ms | detection | first successful op after failure |
| --- | --- | --- | --- |
| `--cut` (sockets stay open) | 500 | 503–513 ms | 504–515 ms |
| `--cut` | 1000 | 1001–1005 ms | 1003–1007 ms |
| `--cut` | 2000 | 2003–2008 ms | 2005–2010 ms |
| `kill -9` | any | 1 ms | 2–6 ms |

- The view change and promotion take 0–1 ms on top of detection. The time is
  all spent detecting the failure.
- `kill -9` makes the OS close the socket, so the stream breaks and the PE is
  suspected at once, whatever the timeout is.
- The timeout only matters for a hang or a network cut. That is why C9/P10 use
  `--cut` (drop all messages while keeping the sockets) instead of a kill.
- The trade-off is that a shorter timeout fails over faster but risks false
  alarms. F7 checks this: a 0.6 s pause under a 1 s timeout causes no view
  change.

### 20. P7: what replication costs

The cost shows up on writes only; gets are unaffected. Locally, 3 PEs:

| Mode | put 8 B p50 | put 4 KB p50 | atomic counter (3 PEs) |
| --- | --- | --- | --- |
| off | 167 µs | 98 µs | 7785 ops/s |
| sync | 231 µs | 208 µs | 3860 ops/s |
| async | 181 µs | 119 µs | 7222 ops/s |

- **Sync** makes each write wait for a second hop (primary → backup → ack), so
  put latency roughly doubles and atomic throughput halves.
- **Async** costs almost nothing.
- In every async kill test so far (C7), the loss was 0. The queue drained
  before the kill landed. The guarantee is only "lose at most `async_queue`
  updates".

### 21. P2: what the library costs over a raw socket

> **Superseded by finding 25.** The relay here was raw TCP, so it compared software stacks, not hops.

Locally, p50 for small messages:

| Path | p50 |
| --- | --- |
| raw TCP, direct | ~18 µs |
| raw TCP through a relay (2 hops) | ~36 µs |
| PGAS put over gRPC | ~96 µs |

- The extra hop costs about one more round trip, as expected.
- The rest of the PGAS cost is gRPC, protobuf, the library threads and the
  request/reply bookkeeping.
- At 1 MB the gap narrows: 113 µs raw vs 420 µs PGAS.

### 22. P6 on one laptop: no hot spot visible

**Bug.** The first version had PE 0 own the hot counter and also increment it.
PE 0's own increments are local memory operations, about 5 million per second,
and they swamped the total.

**Fix.** PE 0 now only serves; the workers are PEs 1..N−1.

**Result.** "All workers on one owner" and "each on its own owner" then give
about the same rate locally: 16k, 21k, 25k and 26k ops/s for N = 3, 4, 6, 8. On
one laptop the bottleneck is the CPUs shared by all the processes, not the
owner. The experiment only means something on the laptops.

### 23. P3, P4, P5, P9 (local)

- **P3:** bandwidth with 64K chunks is 1.0 GB/s, and 2.2 GB/s for 256K and 1M.
  It drops to 1.95 GB/s for 4M chunks. The best is in the middle: small chunks
  pay per-message overhead, and large chunks lose pipelining.
- **P4:**

  | Method | ops/s |
  | --- | --- |
  | blocking put | 8.8k |
  | `put_nbi`, max_inflight 1 | 8.8k (the same, as it should be) |
  | `put_nbi`, max_inflight 8 | 38.6k |
  | `put_nbi`, max_inflight 64 | 48.7k |

- **P5:** N = 1 gives 7M ops/s, because everything is local. For N = 2, 4, 6, 8
  it is 17k, 25k, 26k and 23k: it flattens because one laptop's CPUs are
  shared.
- **P9:** barrier p50 is 127, 181, 210, 338, 386 and 523 µs for N = 2, 3, 4, 5,
  6 and 8. The dissemination barrier has ⌈log₂N⌉ rounds, but locally the
  growth is mostly CPU contention.

### 24. Bakery without fences rarely breaks on one laptop

**What we saw.** C5n (`bakery check nofence 300`) gave 1 overlap in 1 of 4
runs with 3 PEs, and 0 overlaps in 2 runs with 4 PEs.

**Why it is rare.** The bug needs a `put_nbi` to `choosing[]` or `number[]` to
still be in flight while another PE reads that entry. On loopback that window
is a few microseconds.

**What this means.** The test script only checks that C5n reports a RESULT,
not that overlaps happened. For showing the effect of a missing fence, C4
(about 25 % stale) is the reliable demo, and C5 is the "proven algorithm still
needs fences" talking point. The window should be larger across laptops.

### 25. P2 redone: PGAS (1 hop) vs gRPC through a server (2 hops), same stack

**Why we redid it.** Finding 21 compared PGAS with a *raw TCP* relay, and the
2-hop relay (36 µs) looked faster than a 1-hop PGAS put (96 µs). That compared
software stacks, not hops: the relay forwarded bytes with no parsing,
protobuf or replies.

**The new setup.** `bench/relay.cpp` now also has a plain gRPC echo and a
cache-style gRPC server. The server stores each message, forwards it to B, and
acks A after B acks. It uses the library's `Packet` and the same kind of
bidirectional stream, so only the number of hops differs.

**Results.** Locally, p50:

| Size | raw TCP | plain gRPC direct | **PGAS put** | **gRPC via server** |
| --- | --- | --- | --- | --- |
| 64 B | 20.6 µs | 79.9 µs | 98.4 µs | 166.0 µs |
| 4 KB | 20.1 µs | 81.5 µs | 100.3 µs | 170.5 µs |
| 1 MB | 93 µs | 281 µs | 404 µs | 642 µs |

**What it shows.**
- **With the same RPC stack, PGAS beats the server pattern by 1.7×**,
  because it has one hop fewer. Across laptops a hop costs far more than on
  loopback, so the gap should grow.
- **gRPC + protobuf** costs about 60 µs over a raw socket.
- **Our library** (argument checks, routing, request ids, a thread hand-off,
  epoch checks) adds only about 18 µs over bare gRPC.
- Raw TCP is the floor that no library can beat, not an alternative design.

**Side fix.** `bench latency` now skips 50 warm-up round trips instead of 10.
The first size (8 B) was noisy before: 129–172 µs.

### 26. P9: our dissemination barrier vs a central barrier is a tie up to 8 PEs

**Setup.** `bench barrier` now also times a central barrier built from the
public API: each PE does `add(count, 1)` on PE 0, PE 0 waits for N arrivals,
then puts a release flag to every PE.

**Results.** Locally, p50, average of 2 runs:

| PEs | 2 | 3 | 4 | 5 | 6 | 8 |
| --- | --- | --- | --- | --- | --- | --- |
| dissemination (ours) | 114 | 178 | 217 | 375 | 446 | 588 µs |
| central | 112 | 173 | 240 | 305 | 392 | 564 µs |

**Why there is no clear winner at this size.**
- Central needs only 2 message delays (arrive, release). Dissemination needs
  ⌈log₂N⌉ rounds, which is 3 at 8 PEs.
- On one laptop all PEs share the CPUs, so the total number of messages
  matters more than the load on PE 0. Dissemination sends N·log₂N messages per
  barrier; central sends 2(N−1).

**Where dissemination wins.** At hundreds of PEs on separate machines,
central's PE 0 has to handle 2(N−1) messages alone and becomes the
bottleneck. That is why MPI libraries use dissemination or tree barriers.

**Lesson.** The choice is about scale and avoiding a hot spot, not raw speed at
small N. The slide says "a tie at ≤ 8 PEs".

**More PEs on one laptop (8 cores).** Central pulls ahead:

| PEs | 8 | 10 | 12 | 15 |
| --- | --- | --- | --- | --- |
| dissemination | 650 / 599 | 1103 / 1022 | 1225 / 1290 | 1536 / 1582 µs |
| central | 514 / 552 | 720 / 734 | 1355 / 852 | 1233 / 1170 µs |

Each cell is run 1 / run 2. With more processes than cores, the total message
count decides the time: at 15 PEs dissemination sends 60 messages per barrier
and central sends 28. Each dissemination round also waits for one specific
partner, which may be descheduled. Dissemination's advantage needs separate
machines, where central's PE 0 processes 2(N−1) messages serially. We would
expect the crossover at a few dozen machines, which is more than our 3
laptops.

**Where the library uses the barrier.** Only in `pgas_barrier_all`, which runs
at init, at finalize, and wherever the application calls it. It is not on any
hot path in our tests.

### 27. P1: the first size measured (8 B) is always ~40 µs slow

**What we saw.** Over 3 runs of `bench latency`, the median put latency was:

| Size | 8 B | 64 B | 512 B | 4 KB | 32 KB | 256 KB | 1 MB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| µs | 140 | 97.7 | 98.0 | 98.6 | 102.7 | 151.6 | 366.5 |

**Why 8 B is slow.** It is slower than 64 B in every run (122–140 µs), even
with 50 warm-up round trips per size. It is the first size the loop measures,
so this is a start-up effect (CPU frequency, caches, the receiving thread),
not real behaviour.

**What we did.** The slide's line chart starts at 64 B. Everything from 64 B
to 32 KB is flat at about 98 µs, because the fixed per-message cost dominates;
the bytes only start to matter above 32 KB.

### 28. Scope trimmed to six demo steps and five measurements

**What we did.** We kept only the demo steps 0 F1, 1 C1/C2, 2 C6 (lab4), 3 C8,
4 C9 and 5 C10, plus the startup-error checks C12a–d, and only the
experiments P1, P2, P7, P8 and P9.
- Removed: tests/inventory.cpp (C3), tests/msgpass.cpp (C4), tests/errors.cpp
  (C12 misuse codes), lab/lab5.conf (C11), the bench modes for P3–P6 and P10,
  and their CSVs.
- The library itself is unchanged. `compare_swap`, `put_nbi`, fences and the
  ticket lock are still in the API, because the barrier, `clear_lock`, async
  replication (P7) and the lock benchmark (P8) use them.
- `make test`: 14/14 pass. `make bench` takes ~26 s. The new numbers match the
  slide within noise (P2 20 / 77 / 96 / 157 µs; P8 at N = 6 1,142 vs 505
  locks/s; P9 at N = 8 594 vs 569 µs).
- README, IMPLEMENTATION, REPORT and PRESENTATION now describe only these.

**Still open.** In lab4 the backup of partition 2 (PE 3) sits on the same
laptop C as its primary, so pulling C's cable would lose that partition. Fix:
move PE 3 to laptop B, or place backups by laptop.

### 29. Guided demo scripts, one per laptop

**What we did.** We added `scripts/demo_A.sh`, `demo_B.sh` and `demo_C.sh`,
with shared logic in `demo_common.sh`. They run the same `labrun` commands as
the README table, and add per-laptop notes on what to watch.

**What we verified on loopback.** Each "watch here" line quotes real output:
- C6: `removed PE mask 0x8` and `host of PE 3's partition is now PE 0`; the
  longest stall was ~11 ms locally.
- C8: `counter = 20000, expected 20000`. The killed coordinator's own
  increments die with it, so the result is not 30,000. The view change takes
  ~80 ms because of the random backoff.
- C9: PE 0 promotes PE 2's backup, and PE 1 resends 1 request with the same
  request id.
- C10: PE 2 detects its own 6 s freeze, then gets `STALE_EPOCH`.

**Startup check.** A laptop whose IP doesn't match its line refuses to start
and lists its real addresses. For testing, `LAB=dir` points the scripts at
another config folder.

### 30. Adding a PE at run time: not supported, recorded as future work

**Question.** Can a new PE join while the program runs?

**Answer.** No. The group is fixed at startup, and a removed PE cannot come
back. Five things assume a fixed group:
- N comes from the config;
- connections are made only at startup;
- the symmetric heap needs the same malloc history on every PE;
- the majority is counted over the original N, and views only shrink;
- a removed PE is fenced for good.

**Decision.** Keep it as future work: a JOIN message, a view change that
adds a member, and state transfer with `full_copy`. See REPORT.md §8.

### 31. Benchmark scripts for the three laptops

**What we did.** We added `scripts/bench_A.sh`, `bench_B.sh` and `bench_C.sh`
(shared logic in `bench_common.sh`), so that the three-laptop run measures
everything the report and the slide still have placeholders for.
- **Machine info:** CPU, macOS version and ping RTT for each laptop.
- **P2 with roles:** B runs the echo servers, C the relay server, A the
  clients, then the PGAS put on lab3.
- **The rest:** P1 and P7 on lab3, P8 on lab3 and lab6, and P9 on lab3, lab6
  and lab9. lab9 is generated from lab3, three PEs per laptop.
- **How the laptops stay in sync:** after one shared Enter, each run ends on all
  laptops at the same time, because the PEs finalize together. The startup
  timeout is set to 300 s, so B and C can wait while A runs the P2 relay clients.
- **Demo logs:** the demo scripts now also save each step's output in
  `results/lab/logs/`.

**What we verified.** We ran the full pipeline on one laptop (all PEs local)
and got all four P2 paths: 20 / 79 / 164 / 99 µs at 64 B. P1, P7, P8 and P9
CSVs came out in the `results/local` format.

**Caveat.** The 9-PE run can only be tested on three real laptops: on one
machine the generated ports clash.

### Checklist for the 3-laptop session

1. Same commit on all three laptops, `brew install grpc pkg-config`, `make clean && make`.
2. `ifconfig | grep "inet "` on each, then fix A, B and C in all three `lab/*.conf` files. C is a placeholder (.104).
3. Allow the firewall and Local Network access for the terminal or VS Code (finding 11).
4. Smoke test: `scripts/labrun lab/lab3.conf ./build/basics` on all three, within 30 s of each other.
5. Then `scripts/demo_A.sh` / `demo_B.sh` / `demo_C.sh`, then `scripts/bench_A.sh` / `bench_B.sh` / `bench_C.sh` (results in `results/lab/`).
