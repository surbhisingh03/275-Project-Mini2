# Shared memory across machines

**One process writes into another one's memory. The other one never calls receive.**

- 106 KB library, no dependencies besides the standard library
- No server, no leader
- TCP connection between every pair, a thread in the library does the work
- Fast by default, you ask for consistency when you need it (quiet, barrier, lock)
- If a process dies the others notice in under a second and keep going

| 8 byte write (one laptop) | |
| --- | --- |
| raw TCP | 18 us |
| ours | 24 us |
| through a server in the middle | 34 us |

Demo: `prodcons`, `counter`, then `failover` and kill one
