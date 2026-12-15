#!/usr/bin/env python3
"""
MSCCL-XML transcriptions of NCCL's Ring AllGather and Ring ReduceScatter on
rail_optimized_256gpu_dual_plane (32 nodes x 8 GPUs), the algorithm NCCL selects for both there.

NCCL 2.31.2-1 (7b83616d). README_nccl_ring.md, alongside, has the full argument. In short:

  Which algorithm (tuning/tuning.cc ncclTuningCompute, the model map in tuning_general.cc):
    the fastest valid (algorithm, protocol) by the model. Only Ring is valid here: NVLS and
    CollNet need a SHARP plugin across nodes, PAT with 8 ranks per node needs NVLS (and is
    priced at FLT_MAX/2), symmetric kernels need registered windows and GIN across nodes, and
    copy-engine collectives are disabled in pretuning.
  Which rings (graph/search.cc, graph/connect.cc):
    8 search rings, ring b entering every node at GPU b's NIC (rail b) and visiting the node's
    GPUs b, b+1, ..., b+7; nodes in rank order. Its inter-node edge, GPU b-1 of node n to GPU b
    of node n+1, leaves through NIC b by PXN (GPU b-1 -> NVLink -> GPU b -> NIC b), so the
    network hop stays on rail b. DupChannels (x2), the ring postset (x2): 32 channels, channel
    c running ring c mod 8 (every duplication copies channel c - start into c).
  How many channels a call uses (tuning_general.cc ncclTuningGetChannels):
    nc = 32, then nc-- while nBytes < nc * 512 threads * 64 (Simple), nBytes = 256 x the
    per-GPU chunk. 8 channels at 1 KB, 16 at 2 KB, 32 from 4 KB.
  How a call's bytes split over those channels (enqueue.cc scheduleCollTasksToPlan):
    cells of 128 B, spread evenly by traffic: channel c gets the c-th 1/nc of every rank's
    chunk (cbd_split below transcribes it and the generator asserts the split is even).
  What a channel does (device/all_gather.h, device/reduce_scatter.h runRing):
    AllGather: send own part; N-2 x recvCopySend the predecessor's; recv the last.
    ReduceScatter: send the predecessor's part; N-2 x recvReduceSend; recvReduceCopy own.
    Looped over 2 MiB chunks (stepSize 512 KiB x 4 chunk steps, calcCollChunking), which is
    the sweep's --protoChunkBytes: the runtime's gridOffset loop replays the schedule per slice.

  NCCL concept                         MSCCL XML / ns-3 runtime
  -----------------------------------  ------------------------------------------------------
  channel = one CUDA block, one ring   chan=c; one <tb> per GPU with send=next, recv=prev
  ring step                            one <step>: s, rcs, r (AllGather); s, rrs, rrc (RS)
  PXN through GPU b's NIC              a relay <tb> on GPU b: rcs into scratch, one per step;
                                       the sender's next (and the receiver's prev) is GPU b
  protocol                             Simple (the simulator has no LL/LL128)
  merged dual-port NIC                 --nicSel=merged
"""

import argparse
import os

NODES, LOCAL = 32, 8
N = NODES * LOCAL
SEARCH_RINGS = LOCAL            # one ring per rail NIC (8 search channels before duplication)
MAX_CHANNELS = 32               # comm->nChannels (8 x DupChannels 2 x postset 2)
SIMPLE_NTHREADS = 512           # NCCL_SIMPLE_MAX_NTHREADS
SIMPLE_THREAD_THRESHOLD = 64    # NCCL_SIMPLE_THREAD_THRESHOLD
MIN_TRAFFIC_PER_CHANNEL = 32 << 10
STEM = "rail_optimized_256gpu_dual_plane"


def node(g): return g // LOCAL
def local(g): return g % LOCAL
def gpu(n, l): return (n % NODES) * LOCAL + (l % LOCAL)


# ---------------------------------------------------------------- NCCL, transcribed

def ring_order(b):
    """Search ring b, as connectRings links it: node n's GPUs b..b+7, then node n+1's."""
    return [gpu(n, b + j) for n in range(NODES) for j in range(LOCAL)]


def call_channels(chunk_bytes):
    """ncclTuningGetChannels, Ring/Simple: nBytes = nRanks x the per-GPU chunk for both
    AllGather (recv count) and ReduceScatter (send count), ncclFuncMaxSendRecvCount."""
    n_bytes = N * chunk_bytes
    nc = MAX_CHANNELS
    while n_bytes < nc * SIMPLE_NTHREADS * SIMPLE_THREAD_THRESHOLD:
        if nc >= 2:
            nc -= 1
        else:
            break
    return nc


def cbd_split(chunk_bytes, nc, elem=4):
    """scheduleCollTasksToPlan for one Ring task alone in its plan: bytes of each rank's
    chunk on each channel, in channel order. traffic per byte is nRanks for both."""
    div_up = lambda a, b: -(-a // b)
    count = chunk_bytes // elem
    traffic_bytes = max(MIN_TRAFFIC_PER_CHANNEL, count * elem * N)
    n_ch = min(nc, MAX_CHANNELS)
    traffic_per_channel = div_up(traffic_bytes // n_ch, 16) * 16
    cell = div_up(div_up(MIN_TRAFFIC_PER_CHANNEL, N), 16) * 16
    epc = cell // elem
    cells = div_up(count * elem, cell)
    per_cell = cell * N
    cpc = min(cells, div_up(traffic_per_channel, per_cell))
    # channelId is 0 and currentTraffic 0 for the plan's only task; the "last channel takes
    # everything" branch (channelId + 1 == nMaxChannels) needs nMaxChannels == 1.
    lo = cells if MAX_CHANNELS == 1 else min(cells, div_up(traffic_per_channel, per_cell))
    mid = (cells - lo) // cpc
    hi = (cells - lo) % cpc
    if 1 + mid + (1 if hi else 0) > MAX_CHANNELS:
        mid = MAX_CHANNELS - 2
        cpc = (cells - lo) // (mid + 1)
        hi = cpc + (cells - lo) % (mid + 1)
    if hi == 0 and mid != 0:
        hi, mid = cpc, mid - 1
    counts = [lo * epc] + [cpc * epc] * mid + ([hi * epc] if hi else [])
    counts[-1] -= cells * epc - count
    return [c * elem for c in counts if c]


# ---------------------------------------------------------------- the schedule

def build(coll, nc):
    """{gpu: [(chan, send, recv, [step dicts])]} for every GPU."""
    tbs = {g: [] for g in range(N)}
    for c in range(nc):
        b = c % SEARCH_RINGS
        order = ring_order(b)
        pos = {g: i for i, g in enumerate(order)}
        for g in range(N):
            p = pos[g]
            prev, nxt = order[p - 1], order[(p + 1) % N]
            # PXN: an inter-node hop goes through the sender's node-mate on the receiver's rail.
            send = gpu(node(g), local(nxt)) if node(nxt) != node(g) else nxt
            recv = gpu(node(prev), local(g)) if node(prev) != node(g) else prev
            chunk = lambda j: order[(p - j) % N] * nc + c      # j-th predecessor's part
            if coll == "allgather":
                steps = [dict(type="s", src=("i", c), dst=("o", g * nc + c))]
                steps += [dict(type="rcs", src=("o", chunk(j)), dst=("o", chunk(j)))
                          for j in range(1, N - 1)]
                steps.append(dict(type="r", src=("o", chunk(N - 1)), dst=("o", chunk(N - 1))))
                sent = [chunk(j) for j in range(0, N - 1)]
            else:
                steps = [dict(type="s", src=("i", chunk(1)), dst=("i", chunk(1)))]
                steps += [dict(type="rrs", src=("i", chunk(j)), dst=("i", chunk(j)))
                          for j in range(2, N)]
                steps.append(dict(type="rrc", src=("i", g * nc + c), dst=("o", c)))
                sent = [chunk(j) for j in range(1, N)]
            tbs[g].append((c, send, recv, steps))
            if send != nxt:   # the relay on `send`, forwarding exactly what g sends, in order
                tbs[send].append((c, nxt, g, [dict(type="rcs", src=("s", k), dst=("s", k))
                                              for k in sent]))
    return tbs


# ---------------------------------------------------------------- independent replay

def replay(coll, nc, tbs):
    """Execute the XML's steps abstractly: per (chan, src, dst) FIFO, steps in order inside a
    threadblock, any order across them. Checks that every recv is matched, nothing is left
    in flight, and the result is the collective (contributor sets for ReduceScatter)."""
    from collections import deque
    fifo = {}
    state = {}
    for g, lst in tbs.items():
        for i, (c, s, r, _) in enumerate(lst):
            state[(g, i)] = 0
    # Per GPU buffers: chunk id -> set of contributing ranks (AllGather: the owner alone).
    buf = {(g, "i"): {} for g in range(N)}
    for g in range(N):
        buf[(g, "o")], buf[(g, "s")] = {}, {}
        if coll == "allgather":
            for c in range(nc):
                buf[(g, "i")][c] = frozenset([g])
        else:
            for k in range(N * nc):
                buf[(g, "i")][k] = frozenset([g])
    progress = True
    while progress:
        progress = False
        for g, lst in tbs.items():
            for i, (c, s, r, steps) in enumerate(lst):
                while state[(g, i)] < len(steps):
                    st = steps[state[(g, i)]]
                    t = st["type"]
                    val = None
                    if t != "s":
                        q = fifo.get((c, r, g))
                        if not q:
                            break
                        val = q.popleft()
                    sb, so = st["src"]
                    db, do = st["dst"]
                    if t == "s":
                        out = buf[(g, sb)][so]
                    elif t in ("rcs", "r"):
                        buf[(g, db)][do] = val
                        out = val
                    elif t == "rrs":
                        mine = buf[(g, sb)][so]
                        assert not (mine & val), f"double count at {g} chunk {so}"
                        out = mine | val
                    elif t == "rrc":
                        mine = buf[(g, sb)][so]
                        assert not (mine & val), f"double count at {g} chunk {so}"
                        buf[(g, db)][do] = mine | val
                    if t in ("s", "rcs", "rrs"):
                        fifo.setdefault((c, g, s), deque()).append(out)
                    state[(g, i)] += 1
                    progress = True
    stuck = [(g, i) for (g, i), v in state.items() if v < len(tbs[g][i][3])]
    assert not stuck, f"{len(stuck)} threadblocks stuck, e.g. {stuck[:3]}"
    assert all(not q for q in fifo.values()), "messages left in flight"
    full = frozenset(range(N))
    for g in range(N):
        if coll == "allgather":
            for k in range(N * nc):
                want = frozenset([k // nc])
                got = buf[(g, "o")].get(k, want if k // nc == g else None)  # own part: tester's copy
                assert got == want, f"gpu {g} chunk {k}: {got}"
        else:
            for c in range(nc):
                assert buf[(g, "o")].get(c) == full, f"gpu {g} part {c} not fully reduced"


# ---------------------------------------------------------------- emission

HEADER = """<!--
  NCCL Ring {Coll} on {stem}, {nc} channels. GENERATED by
  simulation/scratch/xml_input/gen_nccl_ring.py; do not hand edit. Why each choice, and how
  to run it: README_nccl_ring.md.
  NCCL 2.31.2-1 (7b83616d): Ring/Simple is the only valid algorithm here. Channel c runs search
  ring c mod 8, which enters each node at GPU (c mod 8) and leaves it by PXN through the same
  GPU's NIC (the relay threadblock, scratch buffer). {nc} channels is what ncclTuningGetChannels
  picks for {when}; each channel carries 1/{nc} of every rank's chunk.
  Per GPU: {nc} ring threadblocks of {N} steps, plus one relay threadblock per channel whose ring
  enters the node at this GPU. No rates, no dependences, no flow ids: NCCL has none.
-->
"""


def emit(coll, nc, tbs, path):
    when = {8: "a 1 KB per-GPU chunk", 16: "a 2 KB per-GPU chunk"}.get(nc, "chunks of 4 KB and up")
    xml_coll = "allgather" if coll == "allgather" else "reducescatter"
    ic, oc = (nc, N * nc) if coll == "allgather" else (N * nc, nc)
    with open(path, "w") as f:
        f.write(HEADER.format(Coll="AllGather" if coll == "allgather" else "ReduceScatter",
                              stem=STEM, nc=nc, when=when, N=N))
        f.write(f'<algo name="nccl-ring" nchannels="{nc}" nchunksperloop="{N * nc}" proto="Simple" '
                f'maxBytes="9223372036854775807" minBytes="0" coll="{xml_coll}" inplace="0" '
                f'outofplace="1" redop="{"nop" if coll == "allgather" else "sum"}" ngpus="{N}">\n')
        for g in range(N):
            f.write(f'  <gpu id="{g}" i_chunks="{ic}" o_chunks="{oc}" s_chunks="{N * nc}">\n')
            for bid, (c, s, r, steps) in enumerate(tbs[g]):
                f.write(f'    <tb id="{bid}" send="{s}" recv="{r}" chan="{c}">\n')
                for sid, st in enumerate(steps):
                    (sb, so), (db, do) = st["src"], st["dst"]
                    f.write(f'      <step s="{sid}" type="{st["type"]}" srcbuf="{sb}" srcoff="{so}" '
                            f'dstbuf="{db}" dstoff="{do}" cnt="1" depid="-1" deps="-1" hasdep="0"/>\n')
                f.write('    </tb>\n')
            f.write('  </gpu>\n')
        f.write('</algo>\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--coll", choices=["allgather", "reduce_scatter", "both"], default="both")
    ap.add_argument("--channels", default="32,16,8",
                    help="channel counts to write: 32 is <stem>_<coll>_nccl.xml, others _nccl-c<n>.xml")
    ap.add_argument("--outdir", default=os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--no-replay", action="store_true", help="skip the abstract replay check")
    args = ap.parse_args()
    os.makedirs(args.outdir, exist_ok=True)

    # The channel counts NCCL would use across the sweep's sizes, and that they split evenly.
    for kb in [1 << k for k in range(0, 17)]:
        nc = call_channels(kb * 1024)
        split = cbd_split(kb * 1024, nc)
        assert len(split) == nc and len(set(split)) == 1, (kb, nc, split)
    assert [call_channels(s) for s in (1024, 2048, 4096)] == [8, 16, 32]

    colls = ["allgather", "reduce_scatter"] if args.coll == "both" else [args.coll]
    for coll in colls:
        for nc in map(int, args.channels.split(",")):
            tbs = build(coll, nc)
            if not args.no_replay:
                replay(coll, nc, tbs)
            name = "nccl" if nc == MAX_CHANNELS else f"nccl-c{nc}"
            base = f"{STEM}_{coll}_{name}"
            path = os.path.join(args.outdir, base + ".xml")
            emit(coll, nc, tbs, path)
            # The baseline flags (--rate=0) read _no_rate.xml. NCCL has no rates, so it is the
            # same file; a link, not a second copy of a few hundred MB.
            nr = os.path.join(args.outdir, base + "_no_rate.xml")
            if os.path.lexists(nr):
                os.remove(nr)
            os.symlink(os.path.basename(path), nr)
            ntb = max(len(v) for v in tbs.values())
            print(f"{base}.xml (+_no_rate link): {nc} channels, up to {ntb} threadblocks per GPU, "
                  f"{os.path.getsize(path) / 1e6:.0f} MB" + ("" if args.no_replay else ", replay OK"))


if __name__ == "__main__":
    main()
