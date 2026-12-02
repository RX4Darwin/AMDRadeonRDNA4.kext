#!/usr/bin/env python3
"""gpu-timeline.py FILE...            what the gfx timeline recorded, per process (docs/gpu-parallel-plan.md)
   gpu-timeline.py FILE... --trace OUT.json   ... and a trace for https://ui.perfetto.dev (or chrome://tracing)
   gpu-timeline.py --selftest

FILE is what `sudo sysctl -b debug.rdna4_gputimeline_read` printed (the kext's records since the last read; several reads of one boot
can be given in order). Turn the recording on with `sudo sysctl debug.rdna4_gputimeline=1` (or the boot-arg rdna4-gputimeline=1).

Per gfx submission the kext keeps: when the call came in, when it had the runtime's lock, when the doorbell rang (CPU clock), and when
the command processor reached the IB and when its work was done (GPU clock). Per long wait for or hold of the runtime's lock: who, where
(the source line) and how long. From that, per process:
  lock    the submit's wait for the runtime's lock
  submit  the kext's time from the lock to the doorbell
  queued  from the doorbell to the CP reaching the IB: the time it waited behind work already in the ring
  gpu     its own GPU time: from its start (or the end of the work before it) to its end
  total   from the call to the end of its work
and who the waiting was behind: other processes' GPU work while a submission was queued, other processes' lock holds while it waited
for the lock.

The GPU clock has no common zero with the CPU's: it is placed on the CPU's time by the shortest gap between a doorbell and the CP
reaching that IB (the CP picks an idle ring's work up within microseconds), so absolute GPU times can be early by that much."""
import json
import struct
import sys
from collections import defaultdict

HEADER = struct.Struct("<4IQ2I2Q")
RECORD = struct.Struct("<5Q3IH2B16s")
MAGIC = 0x314C5452
DONE, LOST, LOCK, POOLED = 1, 2, 4, 8


def parse(blob):
    """(header dict, [record dict]) of one read"""
    if len(blob) < HEADER.size:
        raise ValueError("too short for the header")
    magic, version, size, count, dropped, numer, denom, gpu_hz, capacity = HEADER.unpack_from(blob)
    if magic != MAGIC or size != RECORD.size:
        raise ValueError("not a gpu timeline read (magic 0x%x, record %d bytes)" % (magic, size))
    head = dict(version=version, count=count, dropped=dropped, numer=numer, denom=denom, gpu_hz=gpu_hz, capacity=capacity)
    recs = []
    for i in range(count):
        e, l, k, gs, ge, pid, fence, dwords, ahead, vmid, flags, name = RECORD.unpack_from(blob, HEADER.size + i * RECORD.size)
        recs.append(dict(entered=e, locked=l, kicked=k, gpu_start=gs, gpu_end=ge, pid=pid, fence=fence, dwords=dwords, ahead=ahead,
                         vmid=vmid, flags=flags, name=name.split(b"\0")[0].decode("utf-8", "replace") or "?"))
    return head, recs


def load(blobs):
    """the reads' records in one list, CPU times in ns, GPU times in ns on the CPU's clock (None when not seen)"""
    recs, dropped, head = [], 0, None
    for blob in blobs:
        head, part = parse(blob)
        dropped += head["dropped"]
        recs += part
    if head is None:
        return [], 0
    cpu = lambda t: t * head["numer"] / head["denom"]
    gpu = lambda t: t * 1e9 / head["gpu_hz"]
    for r in recs:
        for k in ("entered", "locked", "kicked"):
            r[k] = cpu(r[k])
        r["gpu_start"] = gpu(r["gpu_start"]) if r["gpu_start"] else None
        r["gpu_end"] = gpu(r["gpu_end"]) if r["gpu_end"] else None
    subs = [r for r in recs if not r["flags"] & LOCK and r["flags"] & DONE]
    if subs:
        offset = min(r["gpu_start"] - r["kicked"] for r in subs)
        for r in subs:
            r["gpu_start"] -= offset
            r["gpu_end"] -= offset
    return recs, dropped


def who(r):
    return "%s[%d]" % (r["name"], r["pid"])


def analyse(recs):
    """per process sums, who waited behind whom, behind work already running or started later, the lock's waits and holds (ns)"""
    subs = sorted((r for r in recs if not r["flags"] & LOCK and r["flags"] & DONE), key=lambda r: r["gpu_end"])
    locks = [r for r in recs if r["flags"] & LOCK]
    prev_end = None
    for r in subs:
        start = r["gpu_start"] if prev_end is None else max(r["gpu_start"], prev_end)
        r["own"] = (start, r["gpu_end"])   # its own GPU time: the ring is in order, one IB's work after the other's
        prev_end = r["gpu_end"]

    per = defaultdict(lambda: defaultdict(float))
    behind_gpu = defaultdict(float)    # (waiting process, process whose GPU work it waited behind) -> ns
    behind_kind = defaultdict(lambda: [0.0, 0.0])   # waiting process -> [behind work already running at its doorbell, behind work started later]
    behind_lock = defaultdict(float)   # (waiting process, holder at line) -> ns
    lost = defaultdict(int)
    for r in recs:
        if not r["flags"] & LOCK and r["flags"] & LOST:
            lost[who(r)] += 1
    for r in subs:
        p = per[who(r)]
        p["n"] += 1
        p["lock"] += r["locked"] - r["entered"]
        p["submit"] += r["kicked"] - r["locked"]
        p["queued"] += max(0.0, r["gpu_start"] - r["kicked"])
        p["gpu"] += r["own"][1] - r["own"][0]
        p["total"] += r["gpu_end"] - r["entered"]
        p["worst"] = max(p["worst"], r["gpu_end"] - r["entered"])
        p["ahead"] += r["ahead"]
    # what each submission was queued behind: the others' own GPU time between its doorbell and its start
    order = sorted(subs, key=lambda r: r["own"][0])
    for r in subs:
        lo, hi = r["kicked"], r["gpu_start"]
        if hi <= lo:
            continue
        for o in order:
            if o["own"][0] >= hi:
                break
            if o is r or o["own"][1] <= lo:
                continue
            overlap = min(hi, o["own"][1]) - max(lo, o["own"][0])
            behind_gpu[(who(r), who(o))] += overlap
            behind_kind[who(r)][0 if o["own"][0] < lo else 1] += overlap
    # what a submit's lock wait was behind: lock holds that overlapped it
    for r in subs:
        lo, hi = r["entered"], r["locked"]
        if hi - lo < 50000:
            continue
        for h in locks:
            if h["kicked"] <= lo or h["locked"] >= hi or (h["pid"] == r["pid"] and h["locked"] == r["locked"]):
                continue
            behind_lock[(who(r), "%s at runtime.cpp:%d" % (who(h), h["fence"]))] += min(hi, h["kicked"]) - max(lo, h["locked"])
    lock_lines = defaultdict(lambda: [0, 0.0, 0.0, 0.0])   # (holder, line) -> n, waited, held, longest held
    for h in locks:
        held = max(0.0, h["kicked"] - h["locked"] - h["dwords"] * 1000.0)
        s = lock_lines[(who(h), h["fence"])]
        s[0] += 1
        s[1] += h["locked"] - h["entered"]
        s[2] += held
        s[3] = max(s[3], held)
    return per, behind_gpu, behind_kind, behind_lock, lock_lines, lost, subs


def span(recs):
    times = [r["entered"] for r in recs] + [r["gpu_end"] for r in recs if r.get("gpu_end")]
    return (max(times) - min(times)) if times else 0.0


def report(recs, dropped, out=sys.stdout):
    per, behind_gpu, kind, behind_lock, lock_lines, lost, subs = analyse(recs)
    secs = span(recs) / 1e9
    ms = lambda ns: ns / 1e6
    out.write("%d records over %.2f s (%d submissions, %d lock records), %d dropped unread\n\n" %
              (len(recs), secs, len(subs), sum(1 for r in recs if r["flags"] & LOCK), dropped))
    out.write("%-24s %7s %9s %9s %9s %9s %9s %9s %6s  (ms per submission on average; gpu %% of the span)\n" %
              ("process", "subs", "lock", "submit", "queued", "gpu", "total", "worst", "gpu%"))
    for name, p in sorted(per.items(), key=lambda kv: -kv[1]["gpu"]):
        n = p["n"]
        out.write("%-24s %7d %9.3f %9.3f %9.3f %9.3f %9.3f %9.3f %5.1f%%\n" %
                  (name[:24], n, ms(p["lock"] / n), ms(p["submit"] / n), ms(p["queued"] / n), ms(p["gpu"] / n), ms(p["total"] / n),
                   ms(p["worst"]), 100.0 * p["gpu"] / 1e9 / secs if secs else 0.0))
    for name, n in sorted(lost.items()):
        out.write("%-24s %7d lost (no stamps: the ring was reset or wedged)\n" % (name[:24], n))
    if behind_gpu:
        out.write("\nqueued behind other processes' GPU work (ms in all):\n")
        for (a, b), ns in sorted(behind_gpu.items(), key=lambda kv: -kv[1])[:20]:
            out.write("  %-24s behind %-24s %9.1f\n" % (a[:24], b[:24], ms(ns)))
        out.write("\nof that, behind work already running at the doorbell (only preemption avoids it) / behind work that started later\n"
                  "(a scheduler or a second queue could let it go first), ms:\n")
        for a, (running, later) in sorted(kind.items(), key=lambda kv: -sum(kv[1])):
            out.write("  %-24s %9.1f / %9.1f\n" % (a[:24], ms(running), ms(later)))
    if behind_lock:
        out.write("\nwaited for the runtime's lock while (ms in all):\n")
        for (a, b), ns in sorted(behind_lock.items(), key=lambda kv: -kv[1])[:20]:
            out.write("  %-24s %-44s %9.1f\n" % (a[:24], b[:44], ms(ns)))
    if lock_lines:
        out.write("\nlong lock waits and holds (>= 50 us), by holder and runtime.cpp line:\n")
        out.write("  %-24s %6s %7s %11s %10s %10s\n" % ("holder", "line", "n", "waited ms", "held ms", "longest"))
        for (h, line), s in sorted(lock_lines.items(), key=lambda kv: -kv[1][2])[:25]:
            out.write("  %-24s %6d %7d %11.1f %10.1f %10.3f\n" % (h[:24], line, s[0], ms(s[1]), ms(s[2]), ms(s[3])))


def trace(recs):
    """Chrome trace events: per process a CPU track (lock wait, submit) and a GPU track (queued, own work); lock holds on their own track"""
    subs = [r for r in recs if not r["flags"] & LOCK and r["flags"] & DONE]
    analyse(recs)
    t0 = min([r["entered"] for r in recs] or [0])
    us = lambda ns: (ns - t0) / 1000.0
    ev, pids = [], {}

    def track(pid, name):
        if pid not in pids:
            pids[pid] = name
            ev.append(dict(ph="M", name="process_name", pid=pid, args=dict(name=name)))
            for tid, tname in ((1, "CPU: lock wait, submit"), (2, "GPU: queued, own work"), (3, "runtime lock held")):
                ev.append(dict(ph="M", name="thread_name", pid=pid, tid=tid, args=dict(name=tname)))
    for r in subs:
        track(r["pid"], who(r))
        args = dict(fence=r["fence"], dwords=r["dwords"], ahead=r["ahead"], vmid=r["vmid"])
        if r["locked"] > r["entered"]:
            ev.append(dict(ph="X", name="lock wait", pid=r["pid"], tid=1, ts=us(r["entered"]), dur=(r["locked"] - r["entered"]) / 1000.0))
        ev.append(dict(ph="X", name="submit", pid=r["pid"], tid=1, ts=us(r["locked"]), dur=max(0.001, (r["kicked"] - r["locked"]) / 1000.0),
                       args=args))
        if r["own"][0] > r["kicked"]:
            ev.append(dict(ph="X", name="queued", pid=r["pid"], tid=2, ts=us(r["kicked"]), dur=(r["own"][0] - r["kicked"]) / 1000.0))
        ev.append(dict(ph="X", name="gpu %u" % r["fence"], pid=r["pid"], tid=2, ts=us(r["own"][0]),
                       dur=max(0.001, (r["own"][1] - r["own"][0]) / 1000.0), args=args))
    for h in recs:
        if h["flags"] & LOCK:
            track(h["pid"], who(h))
            ev.append(dict(ph="X", name="line %d" % h["fence"], pid=h["pid"], tid=3, ts=us(h["locked"]),
                           dur=max(0.001, (h["kicked"] - h["locked"]) / 1000.0), args=dict(waited_us=(h["locked"] - h["entered"]) / 1000.0,
                                                                                            paused_us=h["dwords"])))
    return dict(traceEvents=ev, displayTimeUnit="ms")


def selftest():
    """A made-up read: WindowServer's frame queued behind Mixxx's long one, Mixxx waiting for the lock WindowServer held."""
    gpu_hz = 100000000

    def rec(e, l, k, gs, ge, pid, fence, name, flags=DONE, dwords=100, ahead=0):
        return RECORD.pack(int(e), int(l), int(k), int(gs * gpu_hz / 1e9) if gs is not None else 0,
                           int(ge * gpu_hz / 1e9) if ge is not None else 0, pid, fence, dwords, ahead, 9, flags, name.encode())
    G = 5000000   # the GPU clock's zero, 5 ms before the CPU's
    recs = [
        # Mixxx: 4 ms of GPU work from 1.02 ms
        rec(1000000, 1010000, 1020000, 1020000 + G, 5020000 + G, 300, 1, "Mixxx"),
        # WindowServer: rings at 1.5 ms, waits until Mixxx is done at 5.02 ms, 1 ms of work
        rec(1400000, 1450000, 1500000, 5020000 + G, 6020000 + G, 200, 7, "WindowServer", ahead=1),
        # WindowServer holds the lock at line 3000 from 6.1 ms to 6.9 ms; Mixxx's next submit waits for it from 6.2 ms
        rec(6100000, 6100000, 6900000, None, None, 200, 3000, "WindowServer", flags=LOCK | DONE, dwords=0),
        rec(6200000, 6900000, 6950000, 6950000 + G, 7950000 + G, 300, 2, "Mixxx"),
        rec(7000000, 7000000, 7010000, None, None, 300, 0, "Mixxx", flags=LOST),
    ]
    blob = HEADER.pack(MAGIC, 1, RECORD.size, len(recs), 3, 1, 1, gpu_hz, 32768) + b"".join(recs)
    loaded, dropped = load([blob])
    assert dropped == 3 and len(loaded) == 5
    assert abs(loaded[0]["gpu_start"] - loaded[0]["kicked"]) < 1, "the GPU clock placed by the shortest pickup"
    per, behind_gpu, kind, behind_lock, lock_lines, lost, subs = analyse(loaded)
    assert abs(kind["WindowServer[200]"][0] - 3520000) < 1 and kind["WindowServer[200]"][1] == 0, kind["WindowServer[200]"]
    assert per["Mixxx[300]"]["n"] == 2 and per["WindowServer[200]"]["n"] == 1
    assert abs(per["WindowServer[200]"]["queued"] - 3520000) < 1, per["WindowServer[200]"]["queued"]
    assert abs(per["WindowServer[200]"]["gpu"] - 1000000) < 1
    assert abs(behind_gpu[("WindowServer[200]", "Mixxx[300]")] - 3520000) < 1
    assert abs(behind_lock[("Mixxx[300]", "WindowServer[200] at runtime.cpp:3000")] - 700000) < 1
    assert lock_lines[("WindowServer[200]", 3000)][0] == 1 and lost["Mixxx[300]"] == 1
    t = trace(loaded)
    assert any(e.get("name") == "queued" and e["pid"] == 200 for e in t["traceEvents"])
    try:
        parse(b"\0" * 64)
        assert False, "a wrong magic is refused"
    except ValueError:
        pass
    print("gpu-timeline.py: self-test passed")


def main(argv):
    if argv[1:] == ["--selftest"]:
        selftest()
        return 0
    args, out = list(argv[1:]), None
    if "--trace" in args:
        i = args.index("--trace")
        out = args[i + 1]
        del args[i:i + 2]
    if not args:
        sys.stderr.write(__doc__)
        return 2
    blobs = []
    for path in args:
        with open(path, "rb") as f:
            blobs.append(f.read())
    recs, dropped = load(blobs)
    report(recs, dropped)
    if out:
        with open(out, "w") as f:
            json.dump(trace(recs), f)
        sys.stdout.write("\ntrace written to %s (open it in https://ui.perfetto.dev)\n" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
