# ns-3 for GPU collectives

A packet-level simulator for collective communication on GPU clusters. It runs MSCCL-style schedules
(one XML per algorithm, such as those TE-CCL writes) on a model of the cluster's GPUs, NVSwitches, NICs
and switches. Traffic between servers goes over RDMA (RoCE) or Ultra Ethernet (UET).

This is a fork of [aliyun/ns-3-alibabacloud](https://github.com/aliyun/ns-3-alibabacloud), the ns-3
network backend of [SimAI](https://github.com/aliyun/SimAI). The RDMA and switch models come from there.
The collective layer, the UET transport and the topology generator are ours.

## Where things are

| Path | What it is |
|---|---|
| [simulation/](simulation) | The ns-3 tree (3.36.1, with [UNISON](simulation/README.md)). Build and run from here. |
| [simulation/src/distributed-ml/](simulation/src/distributed-ml) | **Collective layer**: the application that runs a schedule on each GPU |
| [simulation/src/uet/](simulation/src/uet) | **UET wrapper**: runs the Ultra Ethernet Consortium's simulator inside ns-3 |
| [simulation/third_party/uet-htsim/](simulation/third_party) | That simulator (submodule) |
| [simulation/src/point-to-point/](simulation/src/point-to-point) | **RDMA network model**: NICs, queue pairs, switches, NVSwitches, PFC |
| [simulation/scratch/](simulation/scratch) | Programs to run, one per cluster, with their inputs, sweeps and checks |
| [topology/](topology) | Generates an ns-3 program from a `.topo` description |
| [topology/dsl-frontend/](topology) | The `.topo` grammar, parser and examples (submodule) |
| [analysis/](analysis) | Upstream's tools for flow completion times and packet traces |

## How a run fits together

```
 .topo ── topology/main.py ──> nodes and links ─┐
                                                ├─> scratch/<program>.cc
 schedule XML  (scratch/xml_input) ─────────────┤        │
 switch JSON   (scratch/json_input) ────────────┘        v
                                  CollectivesApplication, one per GPU
                                                │
                   ┌────────────────────────────┼───────────────────────┐
          point-to-point GPU link           RDMA model                 UET
              (ns-3 sockets)         (servers and NVSwitch)   (between servers only)
```

The XML says what each GPU sends, receives and reduces, and in what order. The optional switch JSON says
which path each flow takes, and where switches copy or sum packets.

## Build and run

The XML parser needs libxml2. `rebuild.sh` takes it from the active conda environment and is written for
Linux. It does a clean rebuild.

```bash
git submodule update --init simulation/third_party/uet-htsim
cd simulation
./rebuild.sh                                              # or: ./rebuild.sh optimized

./ns3 run "mini_2gpu_2nic"                                # our alltoall schedule, over RDMA
./ns3 run "mini_2gpu_2nic --sched=p2p"                    # NCCL's alltoall
./ns3 run "mini_2gpu_2nic --transport=uet"                # over UET
./ns3 run "mini_2gpu_2nic --PrintHelp"                    # every option
```

A run prints its report and writes its traces to `simulation/scratch/logs/`.

## Collective layer

In [simulation/src/distributed-ml/](simulation/src/distributed-ml):

| File | Role |
|---|---|
| [model/collectives.h](simulation/src/distributed-ml/model/collectives.h), [.cc](simulation/src/distributed-ml/model/collectives.cc) | `CollectivesApplication` executes one GPU's threadblocks and steps, modelled on the MSCCL kernel. `MscclChannel` holds its connections to other GPUs. |
| [model/algo_topology.h](simulation/src/distributed-ml/model/algo_topology.h), [.cc](simulation/src/distributed-ml/model/algo_topology.cc) | `AlgoTopology` parses the schedule XML and the switch JSON, and installs the switch rules. |
| [model/msccl.h](simulation/src/distributed-ml/model/msccl.h) | The schedule's data structures and size limits, adapted from MSCCL |
| [model/gpu.h](simulation/src/distributed-ml/model/gpu.h) | `GPU`, the node type that holds a schedule |
| [model/collective-tests.h](simulation/src/distributed-ml/model/collective-tests.h) | `CollectiveTester` fills the input buffers and checks the outputs after the run (`--correctness`). |
| [model/collective-layout.h](simulation/src/distributed-ml/model/collective-layout.h) | Who holds what in a variable-size collective, from the XML's `.layout.json` |
| [model/fabric-connection.h](simulation/src/distributed-ml/model/fabric-connection.h) | `FabricConnection`, the interface RDMA and UET share |
| [model/uet-transport.h](simulation/src/distributed-ml/model/uet-transport.h) | `UetTransport` reads the ns-3 topology and opens UET connections on it. |
| [helper/rdma-fabric-helper.h](simulation/src/distributed-ml/helper/rdma-fabric-helper.h) | `RdmaFabricHelper` sets up addresses, ECMP routes, windows and switch buffers for any topology. |

The programs run allgather, alltoall, reduce-scatter and reduce, plus the variable-size allgatherv,
alltoallv and reduce_scatterv (`--coll`).

## UET wrapper

[simulation/src/uet/](simulation/src/uet) drives [uet-htsim](https://github.com/ultraethernet/uet-htsim)
from ns-3's event loop and adds persistent connections, in-order delivery and credits. It carries traffic
between servers only. NVLink traffic stays in the ns-3 model. Flow ids, NIC pins and rates in a schedule
do not apply, and switch multicast and in-switch reduction are not supported.

Its [README](simulation/src/uet/README.md) covers the design, the options, what is modelled, and
`scratch/uet_check.sh`, which compares it with the consortium's own program.

## Extensions to the RDMA network model

All in [simulation/src/point-to-point/model/](simulation/src/point-to-point/model) unless noted. For the
model itself, see its [README](simulation/src/point-to-point/README.md).

| Extension | Where |
|---|---|
| **Routing by flow id**: switches send a flow where the JSON says, instead of by ECMP hash | `switch-node`; the header is `msccl-flow-id-header` in [src/network/utils/](simulation/src/network/utils) |
| **Switch multicast**: switches copy a packet to several receivers | `switch-node`; acknowledgements in `rdma-hw`, `rdma-queue-pair` |
| **In-switch reduction**: switches sum the packets of several senders | `switch-node` |
| **Persistent queue pairs**: many messages per connection, several in flight, optional receiver credits | `rdma-queue-pair`, `rdma-hw` |
| **Rate pacing**: each message is sent at the rate its schedule step gives | `rdma-hw` (`UpdateNextAvail`) |
| **NIC choice** on GPUs with several NICs: from the schedule, striped over all, or round-robin | `rdma-hw` (`ResolveNic`), `NicSelection` in `collectives.h` |
| **Ack coalescing**, with senders able to request an ack | `rdma-hw` |
| **Lossless NVSwitch**: never drops or pauses | `nvswitch-node` |

[simulation/src/p4/](simulation/src/p4) is unfinished and left out of the build.

## Programs, inputs and scripts

In [simulation/scratch/](simulation/scratch), each `.cc` file is one program. Start with these:

| Program | Cluster |
|---|---|
| `mini_1gpu_1nic`, `mini_2gpu_1nic`, `mini_2gpu_2nic` | 4 or 8 GPUs on a small 2:1 leaf-spine network; quick to run |
| `rail_optimized_256gpu_dual_plane` | 256 GPUs, rail-optimized, two network planes |
| `pod_tapered_256gpu` | 256 GPUs in 4 pods, 8:1 oversubscribed between pods |
| `dual_plane_hetero` | 96 GPUs, two planes |
| `hetero_case1`, `hetero_case2` | Mixed GPU generations; pick the network with `--scenario` |
| `testbed_3node` | Our 3-node hardware testbed |
| `forestcoll_a100_16gpu`, `syccl_a100_32gpu` | The testbeds of the ForestColl and SyCCL papers |

All but `rail_optimized_256gpu_dual_plane` and `dual_plane_hetero` share their options and reports through
[mini_harness.h](simulation/scratch/mini_harness.h). Most of the other programs are earlier examples.

| Path in `scratch/` | Contents |
|---|---|
| `xml_input/`, `json_input/` | Schedules and switch rules. `xml_input/gen_nccl_*.py` write NCCL's own schedules. |
| `sweep_dual_plane_features.py` | Sweeps message sizes with features switched on and off |
| `sweep_testbed.py` | Runs the testbed schedules and compares them with hardware results |
| `import_teccl_*.py` | Copy schedules in from a TE-CCL checkout |
| `check_congestion.py`, `check_plane_balance.py` | Find congestion in a run's traces, or overload in a schedule |
| `rdma_regression.sh`, `uet_check.sh`, `vcoll_check.sh` | Regression checks: the RDMA path, UET, variable-size collectives |
| `logs/`, `sweep_results/` | Output |

## Adding a cluster

```bash
git submodule update --init topology/dsl-frontend         # uses an SSH URL
pip install lark
python topology/main.py topology/dsl-frontend/examples/mini_2gpu_2nic.topo
```

This writes `topology/output/mini_2gpu_2nic.cc`, which builds the nodes, links and routes. Copy it to
`simulation/scratch/` and add the run itself, as [mini_2gpu_2nic.cc](simulation/scratch/mini_2gpu_2nic.cc)
does with `mini_harness.h`. The language is described in the
[dsl-frontend README](https://github.com/Woooooffy/topology-dsl-frontend).

## License

GPL v2, as ns-3. See [LICENSE](LICENSE).
