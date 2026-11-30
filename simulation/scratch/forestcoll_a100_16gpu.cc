// ForestColl's 2-box NVIDIA DGX A100 testbed (NSDI '26 §6.2.2, Figure 11): 2 boxes x 8 A100 =
// 16 GPUs. Per box one NVSwitch (300 GB/s per GPU); between boxes two InfiniBand switches, every
// even-numbered GPU's 25 GB/s NIC on ib0 and every odd one's on ib1. The NIC is folded into the
// GPU's uplink (it serves one GPU at the same rate). Every link is 700 ns: ForestColl models no
// latency.
//
//     srv0.gpu{0,2,4,6} --+                  +-- srv1.gpu{0,2,4,6}      (25 GB/s each)
//                         +------ ib0 -------+
//     srv0.gpu{1,3,5,7} --+                  +-- srv1.gpu{1,3,5,7}
//                         +------ ib1 -------+
//     srv<s>.gpu<g> -- srv<s>.nvsw (300 GB/s each)
//
// ib0 and ib1 are not connected, and neither are the two NVSwitches, so an even GPU reaches an
// odd GPU of the other box only through a GPU of its own box (ForestColl's trees do exactly
// that). The topology body below is generated from experiments/topologies/forestcoll_a100_16gpu.topo:
//     experiments/scripts/sim/gen_scratch.py \
//         experiments/topologies/forestcoll_a100_16gpu.topo  scratch/forestcoll_a100_16gpu.cc
//
// Ranks: GPU g of box s is rank 8s + g, the .topo's GPU order, ForestColl's own gpu_index and
// every planner's schedule numbering. ib0 and ib1 are regswtches 0 and 1 (the switch JSON's
// switch_id_map).
//
// Inputs: scratch/xml_input/forestcoll_a100_16gpu_<ag|rs|a2a>[_<sched>][_no_rate].xml, named as
// mini_harness.h derives it; --xml=<file> runs any XML in xml_input. The defaults here are
// --flowId=0 --nicSel=merged: unicast schedules carry no flow ids, and each GPU has one fabric
// link, so there is no NIC to choose. A schedule with switch multicast or in-switch reduction
// (ForestColl in-network, ours) needs its json_input/<stem>_<coll>[_<sched>].json and
// --flowId=1 --nicSel=schedule: the switches replicate and sum only with flow forwarding on.
//
//     ./ns3 run "forestcoll_a100_16gpu --coll=allgather --sched=forestcoll --inputBytes=1048576"
//     ./ns3 run "forestcoll_a100_16gpu --coll=allgather --sched=forestcoll-innet --flowId=1 --nicSel=schedule --inputBytes=1048576"
// Sizes are base 2. --inputBytes is one rank's input: for AllGather its one chunk C (the output
// is 16 C), for ReduceScatter and AllToAll its whole buffer, 16 C.

#include "mini_harness.h"

using namespace ns3;

int main(int argc, char *argv[]) {
    NS_LOG_COMPONENT_DEFINE("FORESTCOLL_A100_16GPU");
    LogComponentEnable("AlgoTopo", LOG_LEVEL_WARN);

    mini::Options opt = mini::Options::For("forestcoll_a100_16gpu", 16);
    opt.flowId = false;
    opt.nicSel = "merged";
    // The MSCCL kernel's gridOffset step, as in testbed_3node.cc: NCCL Simple's 4 MiB buffer over
    // NCCL_STEPS = 8 is 512 KiB per FIFO step, and msccl_kernel.cu advances MSCCL_CHUNKSTEPS = 4
    // steps per iteration, 2 MiB. A runtime property, not a fabric one, so it holds here too
    // (ForestColl's hardware runs were on MSCCL). --protoChunkBytes overrides it.
    opt.protoChunkBytes = 2u << 20;
    CommandLine cmd;
    opt.AddTo(cmd);
    cmd.Parse(argc, argv);
    opt.Validate();

    NodeContainer gpunodes;
    NodeContainer regswtches;
    NodeContainer nvswtches;

    // PFC backpressure (CheckAndSendPfc) runs unconditionally in SwitchNode, but only
    // has an effect once QcnEnabled lets a stalled NIC's queue resume; ECN marking is
    // separately gated per-switch by the EcnEnabled attribute. This must precede any
    // device creation, so it stays ahead of the generated link list below.
    Config::SetDefault("ns3::QbbNetDevice::QcnEnabled", BooleanValue(true));

    // ---- topology: generated from experiments/topologies/forestcoll_a100_16gpu.topo ----
    // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
    // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
    constexpr uint32_t kTopoMtu = 4096;
    for (uint32_t i = 0; i < 16; ++i) { gpunodes.Add(CreateObject<GPU>()); }
    for (uint32_t i = 0; i < 2; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
    for (uint32_t i = 0; i < 2; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
    QbbHelper link_helper0;
    link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
    link_helper0.SetDeviceAttribute("DataRate", StringValue("300GBps"));

    QbbHelper link_helper1;
    link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
    link_helper1.SetDeviceAttribute("DataRate", StringValue("25GBps"));

    NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
    NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
    NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
    NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
    NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
    NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
    NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
    NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
    NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
    NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(1));
    NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
    NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(1));
    NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
    NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(1));
    NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
    NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(1));
    NetDeviceContainer devs0_16 = link_helper0.Install(gpunodes.Get(8), nvswtches.Get(1));
    NetDeviceContainer devs0_17 = link_helper0.Install(gpunodes.Get(9), nvswtches.Get(1));
    NetDeviceContainer devs0_18 = link_helper0.Install(gpunodes.Get(10), nvswtches.Get(1));
    NetDeviceContainer devs0_19 = link_helper0.Install(gpunodes.Get(11), nvswtches.Get(1));
    NetDeviceContainer devs0_20 = link_helper0.Install(gpunodes.Get(12), nvswtches.Get(1));
    NetDeviceContainer devs0_21 = link_helper0.Install(gpunodes.Get(13), nvswtches.Get(1));
    NetDeviceContainer devs0_22 = link_helper0.Install(gpunodes.Get(14), nvswtches.Get(1));
    NetDeviceContainer devs0_23 = link_helper0.Install(gpunodes.Get(15), nvswtches.Get(1));
    NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
    NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(1));
    NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
    NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(1));
    NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
    NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(1));
    NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
    NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(1));
    // ---- end generated topology ----

    opt.mtu = kTopoMtu;
    opt.SetRdmaDefaults();

    // ---- RDMA fabric: addressing, switch/nvswitch routing, RdmaHw/RdmaDriver ----
    RdmaFabricHelper rdmaFabric;
    rdmaFabric.Build(gpunodes, regswtches, nvswtches);

    return mini::Run(opt, gpunodes, regswtches, nvswtches);
}
