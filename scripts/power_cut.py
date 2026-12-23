#!/usr/bin/env python3
"""Power-cut simulator for LogKV.

`kill -9` keeps the page cache, so it can't show whether fsync is used
correctly. This does, in three steps:

  1. Run the real `logkv` binary on a scripted workload with a small library
     loaded (tools/powercut/trace.cc) that records every write, sync, rename
     and acknowledgement in order.
  2. For every point in that recording, build the disks that a power cut could
     leave there. Synced data is always present. Data that was not synced may
     be missing, present, cut in the middle, or present without an earlier
     write. New names and renames count only after their directory is synced.
  3. Open each disk with the real binary and compare it with the states the
     store had after 0, 1, 2, ... operations.

What must hold for every disk:
  sync policies   the store equals the state after k operations, with
                  k >= the number acknowledged before the cut
  nosync          the store still equals the state after some k operations
                  (nothing invented or half-applied), or strict recovery
                  refuses to open it; how many acknowledged operations were
                  lost is reported, not judged

Directory changes are assumed to reach the disk in order, as on a journaling
file system. Uses only the standard library.
"""
import argparse
import csv
import hashlib
import os
import platform
import random
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor


# ------------------------------------------------------------------ workload

def make_script(rng, n_ops, batch, compact_every):
    """Returns (stdin script, states); states[k] is the store after k ops."""
    lines, state, states = [], {}, [{}]
    commits = 0
    while len(states) <= n_ops:
        for _ in range(batch):
            key = f"k{rng.randrange(25)}"
            if rng.random() < 0.2:
                lines.append(f"del {key}")
                state.pop(key, None)
            else:
                value = f"v{len(states)}-" + "x" * rng.randrange(0, 900)
                lines.append(f"put {key} {value}")
                state[key] = value
            states.append(dict(state))
        lines.append("commit")
        commits += 1
        if compact_every and commits % compact_every == 0:
            lines.append("compact")
    return "\n".join(lines) + "\n", states


def record(binary, tracer, root, policy, script):
    trace = os.path.join(root, "trace")
    var = "DYLD_INSERT_LIBRARIES" if platform.system() == "Darwin" else "LD_PRELOAD"
    env = dict(os.environ, LOGKV_TRACE=trace, **{var: os.path.abspath(tracer)})
    db = os.path.join(root, "db")
    subprocess.run([binary, "replay", db, policy], input=script, text=True, env=env,
                   check=True, stdout=subprocess.DEVNULL)
    with open(trace) as f:
        events = [line.rstrip("\n").split(" ") for line in f]
    kinds = Counter(e[0] for e in events)
    for need in ("mkdir", "open", "pwrite", "out", "sync"):
        if not kinds[need]:
            sys.exit(f"the recording has no '{need}' call: the tracer isn't working")
    return db, events


# ---------------------------------------------------------------- disk model

class File:
    def __init__(self):
        self.durable = b""
        self.pending = []  # ("w", offset, bytes) or ("t", length)


def apply(data, ops):
    data = bytearray(data)
    for op in ops:
        if op[0] == "t":
            del data[op[1]:]
            data.extend(bytes(op[1] - len(data)))
        else:
            _, off, buf = op
            if len(data) < off:
                data.extend(bytes(off - len(data)))  # a hole reads as zeros
            data[off:off + len(buf)] = buf
    return bytes(data)


class Disk:
    """Page cache and durable state of the store directory, and of its entry
    in the parent directory."""

    def __init__(self, db, honor_sync=True):
        self.db, self.parent, self.honor_sync = db, os.path.dirname(db), honor_sync
        self.fds, self.names = {}, {}        # what the process sees
        self.durable_names = {}              # what survives
        self.pending_names = []              # ordered changes inside db/
        self.dir_exists_durably = False

    def run(self, e):
        op = e[0]
        if op == "mkdir":
            assert e[1] == self.db
        elif op == "open":
            fd, create, path = int(e[1]), e[2] == "c", e[3]
            if path in (self.db, self.parent):
                self.fds[fd] = path
            elif os.path.dirname(path) == self.db:
                name = os.path.basename(path)
                if name not in self.names:
                    assert create, path
                    self.names[name] = File()
                    self.pending_names.append(("set", name, self.names[name]))
                self.fds[fd] = self.names[name]
        elif op == "close":
            self.fds.pop(int(e[1]), None)
        elif op == "pwrite":
            self.fds[int(e[1])].pending.append(("w", int(e[2]), bytes.fromhex(e[3])))
        elif op == "truncate":
            self.fds[int(e[1])].pending.append(("t", int(e[2])))
        elif op == "rename":
            a, b = os.path.basename(e[1]), os.path.basename(e[2])
            self.names[b] = self.names.pop(a)
            self.pending_names.append(("move", a, b, self.names[b]))
        elif op == "unlink":
            name = os.path.basename(e[1])
            self.names.pop(name)
            self.pending_names.append(("drop", name))
        elif op == "sync" and self.honor_sync:
            target = self.fds[int(e[1])]
            if target == self.parent:
                self.dir_exists_durably = True
            elif target == self.db:
                self.durable_names = self.names_after(len(self.pending_names))
                self.pending_names = []
            else:
                target.durable = apply(target.durable, target.pending)
                target.pending = []

    def names_after(self, n):
        names = dict(self.durable_names)
        for c in self.pending_names[:n]:
            if c[0] == "set":
                names[c[1]] = c[2]
            elif c[0] == "move":
                names.pop(c[1], None)
                names[c[2]] = c[3]
            else:
                names.pop(c[1], None)
        return names

    def crashes(self, rng, samples):
        """Yields (kind, {name: bytes} or None). None: the whole directory is
        gone."""
        if not self.dir_exists_durably:
            yield "store directory lost", None
        for n in range(len(self.pending_names) + 1):
            names = self.names_after(n)
            for kind, contents in self.contents(names, rng, samples):
                yield kind, contents

    @staticmethod
    def contents(names, rng, samples):
        def disk(choose):
            return {name: apply(f.durable, choose(f.pending)) for name, f in names.items()}

        yield "unsynced data lost", disk(lambda p: [])
        yield "unsynced data kept", disk(lambda p: p)
        longest = max((len(f.pending) for f in names.values()), default=0)
        if longest == 0:
            return
        # Cut the last write short: inside the header, at the header's end, in
        # the middle, at each 512-byte sector, and one byte before the end.
        last = next(f.pending[-1] for f in names.values() if len(f.pending) == longest)
        if last[0] == "w":
            size = len(last[2])
            for cut in sorted({3, 8, size // 2, size - 1, *range(512, size, 512)}):
                if 0 < cut < size:
                    yield "last write cut short", disk(
                        lambda p: p[:-1] + [(*p[-1][:2], p[-1][2][:cut])]
                        if p and p[-1] is last else p)
        if longest > 1:
            for _ in range(samples):
                k = rng.randrange(longest)
                yield "only the oldest writes kept", disk(lambda p: p[:k])
                keep = {i for i in range(longest) if rng.random() < 0.7}
                yield "writes kept out of order", disk(
                    lambda p: [op for i, op in enumerate(p) if i in keep])


# --------------------------------------------------------------------- check

def recovered(binary, contents, scratch):
    """Opens a crashed disk with the real binary. Returns (state, error)."""
    d = tempfile.mkdtemp(dir=scratch)
    try:
        db = os.path.join(d, "db")
        if contents is not None:
            os.mkdir(db)
            for name, data in contents.items():
                with open(os.path.join(db, name), "wb") as f:
                    f.write(data)
        out = subprocess.run([binary, "scan", db], capture_output=True, text=True)
        if out.returncode != 0:
            return None, out.stderr.strip()
        return dict(line.split("\t") for line in out.stdout.splitlines()), None
    finally:
        shutil.rmtree(d)


def simulate(args, policy, batch, honor_sync, label, writer, cap=None):
    rng = random.Random(args.seed)
    script, states = make_script(rng, args.ops, batch, args.compact_every)
    index = {frozenset(s.items()): k for k, s in enumerate(states)}  # highest k wins
    root = os.path.realpath(tempfile.mkdtemp(prefix="logkv-powercut-"))
    try:
        db, events = record(args.bin, args.tracer, root, policy, script)
        disk, acked, jobs, seen = Disk(db, honor_sync), 0, [], set()
        for at, e in enumerate(events):
            disk.run(e)
            if e[0] == "out":
                acked = int(bytes.fromhex(e[1]).split()[1])
            for kind, contents in disk.crashes(rng, args.samples):
                h = hashlib.sha256(repr((acked, contents)).encode()).digest()
                if h not in seen:
                    seen.add(h)
                    jobs.append((at, acked, kind, contents))
        built = len(jobs)
        if cap and built > cap:  # policies without a guarantee: a random sample
            jobs = [jobs[i] for i in sorted(rng.sample(range(built), cap))]
        with ThreadPoolExecutor(8) as pool:
            results = list(pool.map(
                lambda j: recovered(args.bin, j[3], root), jobs))
    finally:
        shutil.rmtree(root)

    broken = lossy = refused = worst = 0
    first = None
    for (at, acked, kind, _), (state, error) in zip(jobs, results):
        k = None if state is None else index.get(frozenset(state.items()))
        lost = max(0, acked - k) if k is not None else 0
        if error:
            refused += 1
            outcome = "refused"
        elif k is None:
            broken += 1
            outcome = "wrong state"
        elif lost:
            lossy += 1
            worst = max(worst, lost)
            outcome = "acknowledged data lost"
        else:
            outcome = "ok"
        if outcome != "ok" and first is None:
            first = f"{outcome}: {kind}, after call {at} ({events[at][0]}), " \
                    f"{acked} acknowledged, {k} recovered{': ' + error if error else ''}"
        writer.writerow([label, at, events[at][0], acked, kind, outcome,
                         "" if k is None else k, lost])
    print(f"{label:<24}{len(events):>7}{built:>8}{len(jobs):>8}{lossy:>12}{worst:>10}"
          f"{refused:>9}{broken:>8}")
    return dict(label=label, lossy=lossy, broken=broken, refused=refused, first=first)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--bin", default="build/logkv")
    ap.add_argument("--tracer", default="build/powercut_trace.so")
    ap.add_argument("--ops", type=int, default=160)
    ap.add_argument("--compact-every", type=int, default=25, help="commits between compactions")
    ap.add_argument("--samples", type=int, default=2, help="random partial disks per point")
    ap.add_argument("--cap", type=int, default=600,
                    help="disks to test for the two policies that guarantee nothing")
    ap.add_argument("--seed", type=int, default=2026)
    ap.add_argument("--csv", default=None, help="write one row per simulated disk")
    args = ap.parse_args()
    args.bin = os.path.abspath(args.bin)

    sink = open(args.csv or os.devnull, "w", newline="")
    writer = csv.writer(sink, lineterminator="\n")
    writer.writerow("policy,call_index,call,acked,crash,outcome,recovered_ops,lost_acked".split(","))
    print(f"seed={args.seed} ops={args.ops} platform={platform.system()}\n")
    print(f"{'policy':<24}{'calls':>7}{'disks':>8}{'tested':>8}{'lost acked':>12}{'worst':>10}"
          f"{'refused':>9}{'wrong':>8}")
    runs = [simulate(args, "sync", 1, True, "sync every put", writer),
            simulate(args, "sync", 16, True, "sync every 16 (batch)", writer),
            simulate(args, "nosync", 1, True, "no sync", writer, args.cap),
            simulate(args, "sync", 1, False, "control: sync is a lie", writer, args.cap)]
    sink.close()
    print("\n'lost acked': disks where an acknowledged write is gone. 'worst': most "
          "acknowledged\nops lost on one disk. 'refused': strict recovery reported a hole. "
          "'wrong': disks\nwhose contents match no point in history.\n")
    ok = True
    for r in runs[:2]:
        good = not (r["lossy"] or r["broken"] or r["refused"])
        ok &= good
        print(f"{'PASS' if good else 'FAIL'}: {r['label']}" + ("" if good else f"\n      {r['first']}"))
    good = not runs[2]["broken"]
    ok &= good
    print(f"{'PASS' if good else 'FAIL'}: no sync never returns a wrong state (losing data is expected)")
    good = runs[3]["lossy"] > 0
    ok &= good
    print(f"{'PASS' if good else 'FAIL'}: the control loses acknowledged data, so the simulator can see a missing sync")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
