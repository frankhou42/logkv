# LogKV

A small crash-safe key-value store in C++17: an append-only log with CRC-checked records, an in-memory hash index, atomic write batches, crash recovery and compaction. About 550 lines of library code (with comments) with no dependencies.

**The demo:** start a writer, `kill -9` it at a random moment, restart it, and check that every write it acknowledged is still there. Repeat 25 times on the same store.

```
$ make crash-demo
== 1. kill -9 at a random moment, restart, verify ==
round  1: committed=    37  unacked_but_present=1  torn_tail_bytes=0  OK
round  2: committed=   123  unacked_but_present=1  torn_tail_bytes=0  OK
...
round 25: committed=  1528  unacked_but_present=1  torn_tail_bytes=0  OK

== 2. torn write: persist half a record, then crash ==
writer exited with 42 during append #38; committed=1565  torn_tail_bytes=480  OK

== 3. compact, restart, verify ==
compacted 884308 -> 851362 bytes  OK

PASS: 1565 committed keys, 0 failures (seed=414690112)
```

## Build and run

Needs a C++17 compiler, `make`, and `python3` (only for the crash demo). It builds on macOS and Linux.

```sh
make            # library, CLI, tests, benchmark
make test       # unit + property tests
make sanitize   # the same tests under AddressSanitizer + UBSan
make crash-demo # the kill -9 demo above
make bench      # write throughput by durability policy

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

`make bench` on an M1 Pro MacBook (APFS, internal SSD), 100-byte values:

| Policy | ops/s | µs/op |
|---|---:|---:|
| fsync every put | 242 | 4131 |
| batch of 16, one fsync | 3,983 | 251 |
| batch of 128, one fsync | 26,397 | 38 |
| no fsync | 360,957 | 2.8 |

The cost is almost all `F_FULLFSYNC`. Group commit spreads it over a batch, so throughput grows roughly linearly with batch size. Expect different absolute numbers on Linux, where `fdatasync` on a typical NVMe drive is far cheaper than `F_FULLFSYNC`.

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
