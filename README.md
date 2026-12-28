# LogKV

A small key-value store in C++17 with **crash recovery**: an append-only log with CRC-checked records, an in-memory hash index, atomic write batches and compaction. About 650 lines of library code (with comments) with no dependencies.

It is tested two ways: by killing the process, and by simulating a power cut after every file-system call it makes. The second test found a real bug that the first one can't see ([below](#power-cuts)).

**The kill demo:** start a writer, `kill -9` it at a random moment, restart it, and check that every write it acknowledged is still there. Repeat 25 times on the same store. The verify step checks three things. Every acknowledged key is present with the right value. A key written but not yet acknowledged is either absent or complete, never partial. New writes on the recovered store survive another kill and restart.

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
make power-cut  # simulated power cuts, about 20 s
make bench      # write/read latency, recovery time; raw CSV in results/
make growth     # latency, restart and compaction as the log grows, about 4 min

./build/logkv put /tmp/db hello world
./build/logkv get /tmp/db hello
```

## Power cuts

`kill -9` keeps the page cache, so it passes even with no fsync at all. `make power-cut` tests what the kill demo can't:

1. It runs the real `logkv` binary with a small preloaded library that records every write, sync, rename and acknowledgement in order ([`tools/powercut/trace.cc`](tools/powercut/trace.cc)). LogKV itself has no test hooks for this.
2. For every point in the recording, it builds the disks that a power cut could leave there ([`scripts/power_cut.py`](scripts/power_cut.py)). Synced data is always present. Unsynced data may be missing, present, cut short, or present without an earlier write. A new file name or a rename counts only once its directory is synced.
3. It opens each disk with the real binary and compares the contents with the state after 0, 1, 2, ... operations.

160 puts and deletes with compactions mixed in ([full output](results/power_cut.txt), [every disk](results/power_cut.csv)):

| Policy | Disks built | Tested | Acknowledged data lost | Most operations lost | Refused by strict recovery | Wrong contents |
|---|---:|---:|---:|---:|---:|---:|
| sync every put | 1,176 | 1,176 | **0** | 0 | 0 | 0 |
| sync every 16 (batch) | 183 | 183 | **0** | 0 | 0 | 0 |
| no sync | 3,226 | 600 | 280 | 25 | 128 | 0 |
| control: syncs are ignored | 20,418 | 600 | 360 | 151 | 205 | 0 |

- **No sync** loses acknowledged writes, as documented, but never returns contents the store didn't have at some point. The loss stops at 25 operations because a compaction, which does sync, runs every 25 commits.
- **The control** treats every sync as a lie. It has to lose data. If it didn't, the simulator couldn't detect a missing sync.

**The bug it found.** `Open` created the store's directory but never synced the parent directory. After a power cut the whole store could be gone, with every write in it acknowledged. In the version before the fix, 160 of 1,336 disks under "sync every put" had lost data this way. `Open` now syncs both directories every time, because an earlier process may have died between creating the directory and syncing it.

This is a model, not a real power cut. It assumes that a sync does what it says and that directory changes reach the disk in order, as on a journaling file system.

## Design

```
data.log = record*
record   = crc32 (4) | len (4) | payload (len)
payload  = count (4) | op*
op       = type (1) | key_len (4) | val_len (4) | key | value
```

- **Commit point.** `Put` builds one record, appends it with `pwrite`, then calls `fdatasync` (Linux) or `fcntl(F_FULLFSYNC)` (macOS, where plain `fsync` stops at the drive's volatile cache). A write counts as committed only once that returns.
- **Recovery.** `Open` scans the log from the start and replays every valid record into the index. It stops at the first record that is cut short, fails its CRC, or doesn't parse. If nothing valid follows, that is a torn write, and the tail is truncated before new appends can land behind it.
- **Damage in the middle.** A crash can only damage the end of a synced log. If valid records follow the bad one, acknowledged data was damaged later, for example by bit rot. `Open` then throws `CorruptionError` with the offset of the bad record and of the next valid one, and leaves the file alone. `Recovery::kTruncate`, or `logkv repair`, drops everything from the bad record on.
- **Atomic batches.** A `WriteBatch` is a single record with a single checksum. After a crash it is applied completely or not at all.
- **Index.** `key -> (file offset, length)` of the value. `Get` is one `pread`.
- **Compaction.** Live keys are written to `data.log.compact` and fsynced. The file is then `rename`d over `data.log` and the directory is fsynced. A crash before the rename leaves the old log intact, and `Open` deletes the leftover file.
- **Failure handling.** After a failed `pwrite` or `fsync` the store refuses further writes until it is reopened. The kernel may already have dropped the dirty pages, so retrying the fsync could report success for data that is gone. The same applies if the directory sync after a compaction fails: the open log no longer has a name, so writing to it would lose data.
- **Single writer.** `Open` takes an exclusive `flock` on the directory, so a second process can't interleave appends.

## What the tests check

`tests/test_db.cc` (14 tests, ~14k checks):

| Test | Checks |
|---|---|
| TornTailAtEveryOffset | Cuts the log at **every byte** inside the final record. The earlier records survive, the partial one vanishes, the file is truncated, and new writes persist afterwards. |
| CorruptTailDetected | Flips each byte of the final record. The CRC or length check rejects it every time. |
| StrictReportsMidLogCorruption | Flips each byte of every record but the last. Strict mode names the exact offsets and leaves the file unchanged. Truncate mode keeps the records before the damage. |
| StrictFindsRecordsAcrossWindows | The search for a later record reads in 1 MiB windows. A record at every position around a window's edge is still found. |
| StrictRefusesTornRecordHoldingARecord | A known limit, see below. |
| FailedSyncAfterCompactionStopsWrites | After a failed directory sync, writes are refused instead of being acknowledged and lost. |
| BatchIsAtomic | Truncates a 4-op batch by one byte. None of its ops are visible, and the old value comes back. |
| RandomizedAgainstModel | 20k random puts/deletes/batches/gets checked against `std::map`, with reopens and compactions mixed in. |
| Compaction, StaleCompactionFileIgnored, SecondOpenIsRejected, ... | Compaction results, leftover temp files, locking, and basic operations. |

Two mutation checks. If a failed sync after compaction doesn't stop writes, `FailedSyncAfterCompactionStopsWrites` fails. With the tail `ftruncate` in recovery disabled, `TornTailAtEveryOffset` fails, because new writes land after the garbage and are lost on the next open.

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

### As the log grows

`make growth` keeps the live data fixed at 20,000 keys with 1 KiB values (about 20 MiB) and overwrites them until the log reaches each size. Each size runs in its own process, 3 times. Medians, in ms ([raw](results/growth.csv)):

| Log | Durable put p50 | p99 | Restart, cold cache | Restart, warm cache | Compaction | Longest put during compaction | Restart after compaction | Peak memory |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 33 MiB | 4.0 | 8.7 | 173 | 156 | 108 | 107 | 76 | 11 MiB |
| 129 MiB | 4.0 | 8.0 | 644 | 631 | 105 | 105 | 76 | 11 MiB |
| 513 MiB | 4.0 | 7.3 | 2,502 | 2,497 | 113 | 113 | 77 | 11 MiB |
| 1,025 MiB | 4.0 | 8.0 | **5,151** | 5,118 | 140 | 140 | 77 | 10 MiB |

- **Restart time is the cost of never compacting.** It grows with the log, not with the live data: 5.2 s for 1 GiB of log that holds 20 MiB of data. After compaction it is 77 ms.
- **The disk isn't what makes it slow.** A cold restart takes as long as a warm one. "Cold" means the log was out of the page cache, checked with `mincore`. Of about 5 µs per record, 3.6 µs is the byte-at-a-time CRC, so a hardware CRC is the first thing to fix. An earlier version of this README blamed the number of reads. That was wrong.
- **Write latency doesn't depend on log size.** Memory doesn't either, because it follows the number of live keys.
- **Compaction stops all writes** for as long as it runs, over 100 ms here. That time follows the live data.

**Under a hard memory cap.** In a Linux container limited to 48 MB, a 1 GiB log works: durable puts at p99 0.9 ms, restart 5.3 s, compaction 446 ms (single run, [details](results/growth-capped.txt)). With `sync = false`, though, the kernel killed the process while it was filling a 512 MiB log. LogKV itself used about 10 MiB; the unsynced writes piled up in the page cache faster than the disk drained them. Flushing every 8 MiB stopped the kills. `sync = false` has no such limit of its own, so a caller under a tight cap has to provide one.

## Limits

- **`kill -9` is not a power cut.** A killed process loses nothing that reached the page cache. The kill demo tests the ACK protocol and recovery logic, not the fsync. `unacked_but_present=1` in every round shows this: the writer is nearly always killed inside `F_FULLFSYNC`, after the record reached the page cache but before the ACK.
- **The power cuts are simulated.** No machine was unplugged, and no real drive was tested. Tools such as [LazyFS](https://github.com/dsrhaslab/lazyfs) or Linux `dm-log-writes` would test the file system too.
- **Damage to the last record looks like a torn write.** Nothing in the file tells them apart, so that record is dropped, and `discarded_bytes` reports it.
- **Strict recovery can refuse a log that a crash damaged.** This happens in two cases: with `sync = false`, where a power cut can leave a hole before a later write, and when a torn last record holds a value that is itself a LogKV record. It refuses instead of guessing.
- The whole index lives in memory, and compaction is manual and blocks writers.

## Layout

```
include/logkv/db.h      public API and on-disk format
src/db.cc               log append, recovery, compaction
src/crc32.cc            table-driven CRC-32
tools/logkv_cli.cc      CLI + the writer/verify pair used by the demo
tests/test_db.cc        tests
tools/powercut/trace.cc records file-system calls for the power-cut simulator
scripts/power_cut.py    power-cut simulator
scripts/crash_demo.py   kill -9 / torn-write / compaction demo
bench/bench.cc          durability-policy benchmark
bench/growth.cc         latency, restart and compaction as the log grows
```
