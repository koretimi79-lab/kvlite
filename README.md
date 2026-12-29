# KVLite

A small key-value database in C++20, in the spirit of Redis. It keeps data in memory, evicts the least recently used key when full, survives crashes through a write-ahead log, and serves many clients over TCP.

## Quick start

You need CMake 3.16+ and a C++20 compiler. On a Mac: `xcode-select --install`, then `brew install cmake`.

```sh
cmake -S . -B build && cmake --build build && ctest --test-dir build
./build/kvlite
```

In a second terminal:

```
$ nc localhost 6380
SET name koretimi
OK
GET name
koretimi
```

To see crash recovery, run `kill -9 $(pgrep -x kvlite)`, start `./build/kvlite` again, and `GET name` still answers. `./build/kvlite --help` lists the options.

## Architecture

```mermaid
flowchart LR
    C[Clients] -->|TCP, one command per line| A[Accept loop]
    A -->|queue| P[Thread pool]
    P --> X[Protocol parser]
    X --> S[Store, one lock]
    S -->|1. append| W[(Write-ahead log)]
    S -->|2. update| L[LRU cache: hash map + linked list]
    W -->|replay on startup| L
```

| File | Job |
|---|---|
| `src/lru_cache.hpp` | O(1) get, put and evict |
| `src/wal.cpp` | Log format, replay, compaction |
| `src/store.cpp` | Combines cache, log and lock |
| `src/protocol.cpp` | Turns a command line into a reply |
| `src/server.cpp`, `src/thread_pool.hpp` | Sockets and worker threads |

## Protocol

One command per line. Command names are not case-sensitive.

| Command | Reply |
|---|---|
| `SET key value` | `OK`. The value is the rest of the line, spaces included. |
| `GET key` | The value, or `NIL` |
| `DEL key` | `OK`, or `NIL` if it was not there |
| `SIZE` | Number of keys |
| `COMPACT` | `OK`, after shrinking the log |
| `PING` | `PONG` |
| `QUIT` | `BYE`, then disconnects |
| anything else | `ERR` and a reason |

## Durability

Each write is logged before memory changes. A log line is a CRC-32 checksum and the command: `84783b90 SET name koretimi`.

| `--sync` | Survives `kill -9` | Survives a power cut |
|---|---|---|
| `off` | no | no |
| `flush` (default) | yes | not guaranteed |
| `fsync` | yes | yes, if the disk honors flushes |

- A half-written last line is an interrupted write, so startup removes it.
- Damage earlier in the log stops startup, because skipping it would lose data silently.
- When the log has grown large and at least half of it is out of date, it is rewritten with only the current keys and swapped in with an atomic rename.

## Benchmark

Machine: Intel(R) Xeon(R) Processor @ 2.10GHz, 4 hardware threads. Values are 100 bytes, 100000 keys.
This was a shared cloud virtual machine with 15 GB of RAM, Ubuntu 24.04, ext4 and GCC 13.3, on 2026-12-29. Clients and server ran on the same machine, so no real network is included. A second run gave the same picture; the largest differences were in the `fsync` rows. Run `./build/kvlite_bench` for your own numbers.

### Engine (direct calls, no network)

| Log | Threads | Command | Operations | Ops/sec | p50 (us) | p99 (us) |
|---|---:|---|---:|---:|---:|---:|
| off | 1 | SET | 1000000 | 1039701 | 0.88 | 1.51 |
| off | 1 | GET | 1000000 | 1214090 | 0.69 | 1.41 |
| off | 8 | SET | 1000000 | 273403 | 1.21 | 134.44 |
| off | 8 | GET | 1000000 | 368487 | 1.35 | 140.69 |
| flush | 1 | SET | 1000000 | 370345 | 1.76 | 3.89 |
| flush | 1 | GET | 1000000 | 1480981 | 0.59 | 1.16 |
| flush | 8 | SET | 1000000 | 187854 | 3.26 | 433.51 |
| flush | 8 | GET | 1000000 | 372697 | 1.37 | 136.50 |
| fsync | 1 | SET | 20000 | 9405 | 84.39 | 334.43 |
| fsync | 1 | GET | 1000000 | 1566551 | 0.56 | 1.11 |
| fsync | 8 | SET | 20000 | 8774 | 91.88 | 536.68 |
| fsync | 8 | GET | 1000000 | 340450 | 1.25 | 136.87 |

### Server (TCP on localhost, log = flush, half SET and half GET)

| Clients | Operations | Ops/sec | p50 (us) | p99 (us) |
|---:|---:|---:|---:|---:|
| 1 | 1000000 | 28411 | 32.2 | 58.3 |
| 8 | 1000000 | 134790 | 39.1 | 209.6 |
| 64 | 1000000 | 189773 | 279.4 | 1071.2 |
| 256 | 999936 | 170034 | 1357.0 | 3966.9 |

What the numbers say:

- **Durability costs speed.** With one thread, logging cut SETs from about 1,040K to 370K per second. Forcing each one to disk cut them to about 9K.
- **More threads make the engine slower.** Every operation needs the same lock, so 8 threads mostly wait for each other.
- **More clients still help the server.** Most of a request's time is network work, which does run in parallel. Throughput peaked at 64 of the client counts tested.

## Design trade-offs

- **GET takes an exclusive lock.** An LRU read moves the key to the front of the list, so it is really a write. Only `SIZE` can share the lock. Splitting the keys over several independently locked shards would be the next step.
- **Evictions are logged as deletes.** GETs change the eviction order but are not logged. Without this, replay could evict a different key from the one the live store did, and lose data.
- **One thread per client.** The code stays simple, but `--threads` caps how many clients are served at once, and an idle client holds its thread. Extra clients wait. An event loop (epoll or kqueue) would remove the cap.
- **Compaction blocks other requests** while it runs, and briefly doubles memory use.
- **The text protocol is easy to test with `nc`**, but values cannot contain line breaks, and a stored value of `NIL` looks like a missing key.
- **It listens on localhost only**, because it has no password or encryption.

## Tests

45 GoogleTest cases. They include cutting the log at every byte of a record, killing a writing process with SIGKILL, a write that fails part-way, and 64 clients connected at once.

```sh
cmake -S . -B build-asan -DKVLITE_SANITIZE=address && cmake --build build-asan && ctest --test-dir build-asan
cmake -S . -B build-tsan -DKVLITE_SANITIZE=thread  && cmake --build build-tsan && ctest --test-dir build-tsan
```

GitHub Actions runs both on Ubuntu, plus a normal build on macOS.
