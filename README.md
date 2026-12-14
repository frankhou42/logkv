# LogKV

A small key-value store in C++17 with **process-crash recovery**: an append-only log with CRC-checked records, an in-memory hash index, atomic write batches, crash recovery and compaction. About 550 lines of library code (with comments) with no dependencies.

**The demo:** start a writer, `kill -9` it at a random moment, restart it, and check that every write it acknowledged is still there. Repeat 25 times on the same store. The verify step checks three things. Every acknowledged key is present with the right value. A key written but not yet acknowledged is either absent or complete, never partial. New writes on the recovered store survive another kill and restart.

```
$ python3 scripts/crash_demo.py --seed 2026
seed=2026 store=<tmpdir>/db

== 1. kill -9 at a random moment, restart, verify ==
round  1: committed=    19  unacked_but_present=1  torn_tail_bytes=0  OK
round  2: committed=    79  unacked_but_present=1  torn_tail_bytes=0  OK
round  3: committed=   139  unacked_but_present=1  torn_tail_bytes=0  OK
...
round 23: committed=  1350  unacked_but_present=1  torn_tail_bytes=0  OK
round 24: committed=  1384  unacked_but_present=1  torn_tail_bytes=0  OK
round 25: committed=  1480  unacked_but_present=1  torn_tail_bytes=0  OK

== 2. torn write: persist half a record, then crash ==
writer exited with 42 during append #27; committed=1506  torn_tail_bytes=389  OK

== 3. compact, restart, verify ==
compacted 849964 -> 817861 bytes  OK

== 4. new writes after recovery: kill -9 again, restart, verify ==
wrote 65 more committed keys; all 1571 verified after restart  OK

PASS: 1571 committed keys, 0 failures (seed=2026)
```

Full output: [`results/crash_demo.txt`](results/crash_demo.txt). Each run picks kill times at random, so counts differ between runs unless you pass the same `--seed`. Even then, timing varies.

## Build and run

Needs a C++17 compiler, `make`, and `python3` (only for the crash demo). It builds on macOS and Linux.

```sh
make            # library, CLI, tests, benchmark
make test       # unit + property tests
make sanitize   # the same tests under AddressSanitizer + UBSan
make crash-demo # the kill -9 demo above
make bench      # write/read latency, recovery time; raw CSV in results/

./build/logkv put /tmp/db hello world
./build/logkv get /tmp/db hello
```

## Design

```
data.log = record*
record   = crc32 (4) | len (4) | payload (len)
payload  = count (4) | op*
op       = type (1) | key_len (4) | val_len (4) | key | value
```

- **Commit point.** `Put` builds one record, appends it with `pwrite`, then calls `fdatasync` (Linux) or `fcntl(F_FULLFSYNC)` (macOS, where plain `fsync` stops at the drive's volatile cache). A write counts as committed only once that returns.
- **Recovery.** `Open` scans the log from the start. It stops at the first record that is cut short, fails its CRC, or doesn't parse. Everything before that point is replayed into the index. Everything after it is truncated before new appends can land behind the garbage. Records are only ever appended, so a crash can only damage the tail.
- **Atomic batches.** A `WriteBatch` is a single record with a single checksum. After a crash it is applied completely or not at all.
- **Index.** `key -> (file offset, length)` of the value. `Get` is one `pread`.
- **Compaction.** Live keys are written to `data.log.compact` and fsynced. The file is then `rename`d over `data.log` and the directory is fsynced. A crash before the rename leaves the old log intact, and `Open` deletes the leftover file.
- **Failure handling.** After a failed `pwrite` or `fsync` the store refuses further writes until it is reopened. The kernel may already have dropped the dirty pages, so retrying the fsync could report success for data that is gone.
- **Single writer.** `Open` takes an exclusive `flock` on the directory, so a second process can't interleave appends.

## What the tests check

`tests/test_db.cc` (10 tests, ~13.5k checks):

| Test | Checks |
|---|---|
| TornTailAtEveryOffset | Cuts the log at **every byte** inside the final record. The earlier records survive, the partial one vanishes, the file is truncated, and new writes persist afterwards. |
| CorruptTailDetected | Flips each byte of the final record. The CRC or length check rejects it every time. |
| BatchIsAtomic | Truncates a 4-op batch by one byte. None of its ops are visible, and the old value comes back. |
| RandomizedAgainstModel | 20k random puts/deletes/batches/gets checked against `std::map`, with reopens and compactions mixed in. |
| Compaction, StaleCompactionFileIgnored, SecondOpenIsRejected, ... | Compaction results, leftover temp files, locking, and basic operations. |

A mutation check: with the tail `ftruncate` in recovery disabled, `TornTailAtEveryOffset` fails, because new writes land after the garbage and are lost on the next open.

## Benchmark

`make bench` runs each measurement 3 times and prints the median. The raw per-run numbers are in [`results/bench.csv`](results/bench.csv), and the machine, compiler and commit are in [`results/bench-env.txt`](results/bench-env.txt). Measured on an M1 Pro MacBook (APFS, internal SSD).

**Write latency**, 100 B values, timed per `Write()` call:

| Policy | p50 | p95 | p99 | puts/s |
|---|---:|---:|---:|---:|
| fsync every put | 3,987 µs | 4,341 µs | 6,534 µs | 262 |
| batch of 16, one fsync | 3,997 µs | 5,002 µs | 6,293 µs | 4,027 |
| no fsync (page cache only) | 2.5 µs | 3.2 µs | 6.4 µs | 363,251 |

The fsync dominates: one `F_FULLFSYNC` takes about 4 ms whether it covers 1 put or 16. Group commit therefore raises throughput about 15× at the same per-call latency. Without fsync, a put costs only the `pwrite`, about 1,500× cheaper, and the price is durability across power loss. On Linux, `fdatasync` on NVMe is usually much cheaper than macOS `F_FULLFSYNC`, so expect a smaller gap there.

**Read latency:** random `Get` on 100k keys: p50 0.92 µs, p95 1.21 µs. That is one hash lookup plus one `pread`, measured with a warm page cache.

**Recovery time** (`DB::Open`), 1 KiB values:

| Log size | Records | Open time |
|---:|---:|---:|
| 1 MiB | 997 | 4.7 ms |
| 16 MiB | 15,929 | 73.9 ms |
| 128 MiB | 127,373 | 606.5 ms |

Recovery time grows linearly with log size, at about 210 MiB/s. Replay does two `pread` calls per record. Reading the log in large buffered chunks would be the next optimization, and compaction keeps the log small in the first place. These runs had a warm page cache. A cold-cache open after a reboot also pays the disk read.

## Limits of the demo

- **`kill -9` is not a power cut.** A killed process loses nothing that reached the page cache, so the kill loop would pass even with no fsync at all. It tests the ACK protocol and recovery logic, not the fsync itself. `unacked_but_present=1` in every round shows this: the writer is nearly always killed inside `F_FULLFSYNC`, after the record reached the page cache but before the ACK. To test power-loss durability you need a tool that drops unsynced writes, such as [LazyFS](https://github.com/dsrhaslab/lazyfs) or Linux `dm-log-writes`.
- **Torn writes are simulated.** The `LOGKV_FAULT=torn_write:N` hook writes half of record N and exits. On a real disk a torn write is a power-loss event.
- **Corruption in the middle of the log is treated like a torn tail.** Everything from the first bad record onward is dropped. That is correct for crash damage, but it hides bit rot in older records. Production systems such as LevelDB and RocksDB make this a configurable policy.
- The whole index lives in memory, and compaction is manual and blocks writers.

## Layout

```
include/logkv/db.h      public API and on-disk format
src/db.cc               log append, recovery, compaction
src/crc32.cc            table-driven CRC-32
tools/logkv_cli.cc      CLI + the writer/verify pair used by the demo
tests/test_db.cc        tests
scripts/crash_demo.py   kill -9 / torn-write / compaction demo
bench/bench.cc          durability-policy benchmark
```
