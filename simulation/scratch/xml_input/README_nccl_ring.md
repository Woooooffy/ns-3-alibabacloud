# NCCL Ring AllGather and ReduceScatter on rail_optimized_256gpu_dual_plane

`gen_nccl_ring.py` writes what NCCL 2.31.2-1 (7b83616d) runs for `ncclAllGather` and
`ncclReduceScatter` on this fabric, as MSCCL XML:

    python3 gen_nccl_ring.py                       # both collectives, 32, 16 and 8 channels
    python3 gen_nccl_ring.py --coll allgather --channels 32,8

| file | channels | NCCL uses it for a per-GPU chunk of |
| --- | --- | --- |
| `rail_optimized_256gpu_dual_plane_<coll>_nccl.xml` | 32 | 4 KB and up |
| `..._<coll>_nccl-c16.xml` | 16 | 2 KB |
| `..._<coll>_nccl-c8.xml` | 8 | 1 KB |

Each is also linked as `_no_rate.xml`, since NCCL has no rates. Run one with the sweep's `--sched`.
They need no switch table, so use the configs without flow ids: `baseline` over RDMA (`--nicSel=merged`)
and `uet` over UET.

    ./sweep_dual_plane_features.py rail_optimized_256gpu_dual_plane --coll allgather --sched nccl --configs baseline,uet

The files are 72 MB (8 channels) to 289 MB (32 channels) and are not committed; generate them where
the simulator runs. Before writing, the generator replays every file abstractly and stops if anything
is wrong. The replay checks three things:
- every receive matches a send;
- nothing is left in flight;
- every GPU ends with every rank's part (AllGather), or with its part summed over all 256 ranks,
  each counted once (ReduceScatter).

The simulator's own check (`--verify`) passes for both collectives at 8 and 32 channels.

## What NCCL does here, and where it says so

**Algorithm.** `ncclTuningCompute` (tuning/tuning.cc) picks the fastest valid algorithm and protocol
by NCCL's cost model. Ring is the only valid algorithm on this fabric, for AllGather and ReduceScatter
alike:
- **NVLS and CollNet:** across nodes, both need a CollNet (SHARP) plugin with iallgather and
  ireducescatter, and `collnetEnable`.
- **PAT:** with more than one rank per node it needs NVLS, and it is priced at FLT_MAX/2, so it runs
  only on request.
- **Symmetric kernels:** across nodes they are the GIN rail kernels only, which need symmetric-window
  registration. The AllGather variant also needs NVLS multimem.
- **Copy-engine collectives:** disabled in collective pretuning ("disable ce temporarily").

**Rings.** These come from graph/search.cc and graph/connect.cc.
- *Merged NIC.* Each GPU's two 400G ports are one dual-port NIC, which NCCL merges into one 100 GB/s
  device. The simulator's `--nicSel=merged` is the same.
- *Search rings.* The search finds 8 rings, one per rail NIC. Ring b starts at NET b and enters
  each node at GPU b. On the NVSwitch it tries the next GPU first, so it visits GPUs b, b+1, …, b+7.
- *PXN.* The ring returns to NET b with `crossNic=0` through PXN: GPU b−1 → NVLink → GPU b → NIC b.
  PXN is on by default. The pass-1 search order finds this before any cross-NIC pairing, and
  `CompareGraphs` replaces a solution only for strictly more bandwidth.
- *Inter-node hops.* `connectRings` joins node n's last GPU to node n+1's first. So every inter-node
  hop of ring b runs from NIC b to NIC b on rail b. Rails b and b+4 share a leaf, so no ring
  traffic crosses the 2:1 spine.
- *Without PXN.* GPU b−1 would send from its own NIC on rail b−1, and every hop would cross a spine.
- *32 channels.* `ncclTopoDupChannels` doubles the 8 rings to 16 (bwIntra ≥ 50), and the ring postset
  doubles them again to 32. Every copy puts channel c − start into channel c, so channel c runs
  ring c mod 8.
- *What 32 assumes.* The GPU→NIC path is at least sm100's 96 GB/s inter speed. That holds for PCIe
  Gen6, and for the simulator, which has no PCIe. With Gen5 (48 GB/s) NCCL ends with 16 channels.

**Channels per call.** `ncclTuningGetChannels` (tuning/tuning_general.cc) starts at 32. It decrements
while `nBytes < nc × 512 × 64`, Simple's threads and thread threshold. `nBytes` is 256 × the per-GPU
chunk for both collectives (`ncclFuncMaxSendRecvCount`). That gives 8 channels at 1 KB, 16 at 2 KB
and 32 from 4 KB up.

**Bytes per channel.** `scheduleCollTasksToPlan` (enqueue.cc) cuts a chunk into 128 B cells and
spreads them by traffic. For a lone task of these sizes every channel gets the same share: channel c
carries the c-th 1/nc of every rank's chunk. `cbd_split` transcribes this, and the generator asserts
the even split for 1 KB to 64 MB.

**Steps of a channel.** From device/all_gather.h and device/reduce_scatter.h, `runRing`:
- *AllGather:* send its own part, then N−2 × `recvCopySend` of each predecessor's part, then `recv`
  the last. The XML steps are `s`, `rcs` and `r`.
- *ReduceScatter:* send its predecessor's part, then N−2 × `recvReduceSend`, then `recvReduceCopy`
  of its own part into the output. The XML steps are `s`, `rrs` and `rrc`.

**Chunking.** NCCL loops each channel over 2 MiB chunks: `calcCollChunking`, Ring/Simple, a 512 KiB
step × 4 chunk steps. That equals the sweep's `--protoChunkBytes`, and the runtime's gridOffset loop
replays the schedule per slice the same way.

## How it is written

| NCCL | XML / runtime |
| --- | --- |
| a channel (one CUDA block, one ring) | `chan=c`, one `<tb>` per GPU with `send` = next, `recv` = previous |
| a ring step | one `<step>`, `cnt="1"`, on chunk (rank × nc + c) |
| PXN through GPU b's NIC | a relay `<tb>` on GPU b: one `rcs` into scratch per step, forwarding what GPU b−1 sends to node n+1's GPU b |
| merged dual-port NIC | `--nicSel=merged` |
| Simple protocol | the runtime has only Simple; LL and LL128 are not modelled |

The relay stands in for NCCL's proxy. GPU b−1 writes the data into GPU b's memory over NVLink, and
GPU b's NIC sends it from there. In the XML, GPU b−1's next on the ring is GPU b, and node n+1's
GPU b receives from GPU b. Per GPU that makes nc ring threadblocks of 256 steps each, plus nc/8 relay
threadblocks.

## What is not modelled

- **Protocol.** For most of the sweep's range NCCL's model would pick LL (below about 20 KB per GPU)
  or LL128 (up to about 9.7 MB per GPU). The simulator runs everything as Simple, as it does for every
  other schedule.
- **Channel count above 4 KB.** It is fixed at 32 from 4 KB up, the count for a PCIe-uncapped
  GPU→NIC path (see "What 32 assumes" above).
