#!/usr/bin/env python3
"""Crash demo for LogKV.

Three scenarios, each followed by a restart and a check that every
acknowledged write survived:

  1. kill -9 loop   start a writer, SIGKILL it at a random moment, restart,
                    verify. Repeated for --rounds rounds on the same store.
  2. torn write     fault injection makes the writer persist only half of a
                    record and then exit, like a crash between two disk
                    writes. Recovery must drop the half record.
  3. compaction     compact the store, then verify again.
  4. keep going     write more on the recovered store, kill -9, verify.

A write counts as committed when the writer printed "ACK i", which it does
only after Put(i) returned, i.e. after fsync.

Uses only the standard library.
"""
import argparse
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ACK_RE = re.compile(r"^ACK (\d+)$")


def last_ack(path):
    """Highest i from complete 'ACK i' lines, or None."""
    with open(path) as f:
        data = f.read()
    last = None
    for line in data.split("\n")[:-1]:  # ignore a trailing partial line
        m = ACK_RE.match(line)
        if m:
            last = int(m.group(1))
    return last


def verify(binary, db_dir, acked):
    out = subprocess.run([binary, "verify", db_dir, str(acked)],
                         capture_output=True, text=True)
    return out.returncode == 0, out.stdout.strip()


def stat_field(text, name):
    m = re.search(rf"{name}=(\d+)", text)
    return int(m.group(1)) if m else None


def run_writer(binary, db_dir, start, log_path, env=None):
    log = open(log_path, "w")
    proc = subprocess.Popen([binary, "writer", db_dir, str(start)],
                            stdout=log, stderr=subprocess.DEVNULL, env=env)
    return proc, log


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="build/logkv")
    ap.add_argument("--rounds", type=int, default=25)
    ap.add_argument("--seed", type=int, default=None)
    args = ap.parse_args()

    seed = args.seed if args.seed is not None else random.randrange(1 << 30)
    rng = random.Random(seed)
    binary = os.path.abspath(args.bin)
    work = tempfile.mkdtemp(prefix="logkv-crash-")
    db_dir = os.path.join(work, "db")
    ack_log = os.path.join(work, "acks.txt")
    failures = 0
    next_key = 0  # writer always starts here; keys [0, next_key) are committed

    print(f"seed={seed} store={db_dir}\n")
    print("== 1. kill -9 at a random moment, restart, verify ==")
    for r in range(1, args.rounds + 1):
        proc, log = run_writer(binary, db_dir, next_key, ack_log)
        time.sleep(rng.uniform(0.05, 0.4))
        os.kill(proc.pid, signal.SIGKILL)
        proc.wait()
        log.close()
        a = last_ack(ack_log)
        if a is not None:
            next_key = a + 1
        ok, out = verify(binary, db_dir, next_key)
        failures += not ok
        extra = stat_field(out, "unacked_but_present")
        tail = stat_field(out, "discarded_tail_bytes")
        print(f"round {r:2d}: committed={next_key:6d}  "
              f"unacked_but_present={extra}  torn_tail_bytes={tail}  "
              f"{'OK' if ok else 'FAIL'}")
        if not ok:
            print(out)

    print("\n== 2. torn write: persist half a record, then crash ==")
    k = rng.randint(5, 50)
    env = dict(os.environ, LOGKV_FAULT=f"torn_write:{k}")
    proc, log = run_writer(binary, db_dir, next_key, ack_log, env=env)
    rc = proc.wait()
    log.close()
    a = last_ack(ack_log)
    next_key = a + 1 if a is not None else next_key
    ok, out = verify(binary, db_dir, next_key)
    tail = stat_field(out, "discarded_tail_bytes")
    # The half record must be discarded (tail > 0) and must not show up.
    ok = ok and rc == 42 and tail and tail > 0 and \
        stat_field(out, "unacked_but_present") == 0
    failures += not ok
    print(f"writer exited with {rc} during append #{k}; committed={next_key}  "
          f"torn_tail_bytes={tail}  {'OK' if ok else 'FAIL'}")

    print("\n== 3. compact, restart, verify ==")
    out = subprocess.run([binary, "compact", db_dir], capture_output=True,
                         text=True)
    ok, vout = verify(binary, db_dir, next_key)
    failures += not ok or out.returncode != 0
    print(f"{out.stdout.strip()}  {'OK' if ok else 'FAIL'}")

    print("\n== 4. new writes after recovery: kill -9 again, restart, verify ==")
    before = next_key
    proc, log = run_writer(binary, db_dir, next_key, ack_log)
    time.sleep(rng.uniform(0.1, 0.3))
    os.kill(proc.pid, signal.SIGKILL)
    proc.wait()
    log.close()
    a = last_ack(ack_log)
    next_key = a + 1 if a is not None else next_key
    ok, out = verify(binary, db_dir, next_key)
    ok = ok and next_key > before
    failures += not ok
    print(f"wrote {next_key - before} more committed keys; all {next_key} "
          f"verified after restart  {'OK' if ok else 'FAIL'}")

    shutil.rmtree(work)
    print(f"\n{'PASS' if failures == 0 else 'FAIL'}: {next_key} committed keys, "
          f"{failures} failures (seed={seed})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
