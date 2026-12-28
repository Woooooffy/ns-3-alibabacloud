// Heterogeneous Case 2: GPU generations with different GPU counts per host. Case 2a, 24 GPUs, and
// Case 2b without its RTX PRO servers, 32 GPUs, chosen with --scenario=<a|b32>_<network>:
//
//     2 x DGX H100 (8 GPUs each, 0-15) + 2 x GB200 VM (4 GPUs each, 16-23): the same 400G NIC per
//     GPU, NVSwitch twice as fast on the GB200 VMs, which are two separate NVLink domains
//     a_n1    all NICs on one switch
//     a_n2    one leaf per generation, joined by a spine
//     a_n2t   the same, with half the leaf-to-spine cables (2:1)
//
//     1 x DGX B200 (0-7) + 2 x DGX H100 (8-23) + 2 x H200 NVL server (4 GPUs each, 24-31). The four
//     GPUs of an H200 NVL server have a direct 150 GB/s link per pair and no NVSwitch, and each two
//     share one 400G NIC over PCIe, an NVSwitchNode here as in syccl_a100_32gpu.cc. The direct links
//     are Qbb links, so traffic between the four takes them, one hop, and never the NICs.
//     b32_n1, b32_n2, b32_n2t    the same three networks
//
// The design is in TE-CCL's teccl/hetero_case2_design.md, the topologies in its
// teccl/topologies/hetero_case2_a_<network>.topo. Each block below is generated from one of them, by
// the experiments repo's scripts/sim/gen_scratch.py (b32 from that repo's topologies/):
//     gen_scratch.py <TE-CCL>/teccl/topologies/hetero_case2_a_n1.topo  scratch/hetero_case2.cc
//
// Schedules: import_teccl_hetero.py --case 2. Names, options and sizes are those of hetero_case1.cc:
//     ./ns3 run "hetero_case2 --scenario=a_n1 --coll=allgatherv --sched=copy --correctness=0"
//     ./ns3 run "hetero_case2 --scenario=a_n1 --coll=reduce_scatterv --sched=innet --sizeScale=0.015625"

#include "mini_harness.h"

using namespace ns3;

int main(int argc, char *argv[]) {
    NS_LOG_COMPONENT_DEFINE("HETERO_CASE2");
    LogComponentEnable("AlgoTopo", LOG_LEVEL_WARN);

    mini::Options opt = mini::Options::For("hetero_case2", 24); // b32_*: 32, set below
    opt.coll = "allgatherv";
    CommandLine cmd;
    opt.AddTo(cmd);
    cmd.Parse(argc, argv);
    opt.Validate();

    if (opt.scenario.rfind("b32_", 0) == 0) opt.ranks = 32;

    NodeContainer gpunodes;
    NodeContainer regswtches;
    NodeContainer nvswtches;

    // Must precede any device creation; see syccl_a100_32gpu.cc.
    Config::SetDefault("ns3::QbbNetDevice::QcnEnabled", BooleanValue(true));

    // --scenario picks the network here, as well as the input files.
    if (opt.scenario == "a_n1") {
        // ---- topology: generated from experiments/../TE-CCL/teccl/topologies/hetero_case2_a_n1.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 24; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 1; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 4; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs0_16 = link_helper0.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs0_17 = link_helper0.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs0_18 = link_helper0.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs0_19 = link_helper0.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs0_20 = link_helper0.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs0_21 = link_helper0.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs0_22 = link_helper0.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs0_23 = link_helper0.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs1_36 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(0));
        NetDeviceContainer devs1_37 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(0));
        NetDeviceContainer devs1_38 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(0));
        NetDeviceContainer devs1_39 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(0));
        NetDeviceContainer devs2_40 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(3));
        NetDeviceContainer devs2_41 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(3));
        NetDeviceContainer devs2_42 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(3));
        NetDeviceContainer devs2_43 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(3));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(0));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(0));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(0));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(0));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else if (opt.scenario == "a_n2") {
        // ---- topology: generated from experiments/../TE-CCL/teccl/topologies/hetero_case2_a_n2.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 24; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 3; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 4; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs0_16 = link_helper0.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs0_17 = link_helper0.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs0_18 = link_helper0.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs0_19 = link_helper0.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs0_20 = link_helper0.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs0_21 = link_helper0.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs0_22 = link_helper0.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs0_23 = link_helper0.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs1_36 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(1));
        NetDeviceContainer devs1_37 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(1));
        NetDeviceContainer devs1_38 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(1));
        NetDeviceContainer devs1_39 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(1));
        NetDeviceContainer devs2_40 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(3));
        NetDeviceContainer devs2_41 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(3));
        NetDeviceContainer devs2_42 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(3));
        NetDeviceContainer devs2_43 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(3));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(1));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(1));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(1));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(1));
        NetDeviceContainer devs1_48 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_49 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_50 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_51 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_52 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_53 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_54 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_55 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_56 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_57 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_58 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_59 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_60 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_61 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_62 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_63 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_64 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_65 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_66 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_67 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_68 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_69 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_70 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_71 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else if (opt.scenario == "a_n2t") {
        // ---- topology: generated from experiments/../TE-CCL/teccl/topologies/hetero_case2_a_n2t.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 24; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 3; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 4; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs0_16 = link_helper0.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs0_17 = link_helper0.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs0_18 = link_helper0.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs0_19 = link_helper0.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs0_20 = link_helper0.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs0_21 = link_helper0.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs0_22 = link_helper0.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs0_23 = link_helper0.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs1_36 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(1));
        NetDeviceContainer devs1_37 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(1));
        NetDeviceContainer devs1_38 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(1));
        NetDeviceContainer devs1_39 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(1));
        NetDeviceContainer devs2_40 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(3));
        NetDeviceContainer devs2_41 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(3));
        NetDeviceContainer devs2_42 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(3));
        NetDeviceContainer devs2_43 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(3));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(1));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(1));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(1));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(1));
        NetDeviceContainer devs1_48 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_49 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_50 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_51 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_52 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_53 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_54 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_55 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_56 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_57 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_58 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs1_59 = link_helper1.Install(regswtches.Get(1), regswtches.Get(2));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else if (opt.scenario == "b32_n1") {
        // ---- topology: generated from experiments/topologies/hetero_case2_b32_n1.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 32; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 1; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 7; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper3;
        link_helper3.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper3.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper3.SetDeviceAttribute("DataRate", StringValue("150GBps"));

        QbbHelper link_helper4;
        link_helper4.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper4.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper4.SetDeviceAttribute("DataRate", StringValue("64GBps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs2_16 = link_helper2.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs2_17 = link_helper2.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs2_18 = link_helper2.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs2_19 = link_helper2.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs2_20 = link_helper2.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs2_21 = link_helper2.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs2_22 = link_helper2.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs2_23 = link_helper2.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs2_36 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(2));
        NetDeviceContainer devs2_37 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(2));
        NetDeviceContainer devs2_38 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(2));
        NetDeviceContainer devs2_39 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(2));
        NetDeviceContainer devs1_40 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(0));
        NetDeviceContainer devs1_41 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(0));
        NetDeviceContainer devs1_42 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(0));
        NetDeviceContainer devs1_43 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(0));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(0));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(0));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(0));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(0));
        NetDeviceContainer devs3_48 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(25));

        NetDeviceContainer devs3_49 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(26));

        NetDeviceContainer devs3_50 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(27));

        NetDeviceContainer devs3_51 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(26));

        NetDeviceContainer devs3_52 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(27));

        NetDeviceContainer devs3_53 = link_helper3.Install(gpunodes.Get(26), gpunodes.Get(27));

        NetDeviceContainer devs4_54 = link_helper4.Install(gpunodes.Get(24), nvswtches.Get(3));
        NetDeviceContainer devs4_55 = link_helper4.Install(gpunodes.Get(25), nvswtches.Get(3));
        NetDeviceContainer devs1_56 = link_helper1.Install(nvswtches.Get(3), regswtches.Get(0));
        NetDeviceContainer devs4_57 = link_helper4.Install(gpunodes.Get(26), nvswtches.Get(4));
        NetDeviceContainer devs4_58 = link_helper4.Install(gpunodes.Get(27), nvswtches.Get(4));
        NetDeviceContainer devs1_59 = link_helper1.Install(nvswtches.Get(4), regswtches.Get(0));
        NetDeviceContainer devs3_60 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(29));

        NetDeviceContainer devs3_61 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(30));

        NetDeviceContainer devs3_62 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(31));

        NetDeviceContainer devs3_63 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(30));

        NetDeviceContainer devs3_64 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(31));

        NetDeviceContainer devs3_65 = link_helper3.Install(gpunodes.Get(30), gpunodes.Get(31));

        NetDeviceContainer devs4_66 = link_helper4.Install(gpunodes.Get(28), nvswtches.Get(5));
        NetDeviceContainer devs4_67 = link_helper4.Install(gpunodes.Get(29), nvswtches.Get(5));
        NetDeviceContainer devs1_68 = link_helper1.Install(nvswtches.Get(5), regswtches.Get(0));
        NetDeviceContainer devs4_69 = link_helper4.Install(gpunodes.Get(30), nvswtches.Get(6));
        NetDeviceContainer devs4_70 = link_helper4.Install(gpunodes.Get(31), nvswtches.Get(6));
        NetDeviceContainer devs1_71 = link_helper1.Install(nvswtches.Get(6), regswtches.Get(0));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else if (opt.scenario == "b32_n2") {
        // ---- topology: generated from experiments/topologies/hetero_case2_b32_n2.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 32; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 3; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 7; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper3;
        link_helper3.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper3.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper3.SetDeviceAttribute("DataRate", StringValue("150GBps"));

        QbbHelper link_helper4;
        link_helper4.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper4.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper4.SetDeviceAttribute("DataRate", StringValue("64GBps"));

        QbbHelper link_helper5;
        link_helper5.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper5.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper5.SetDeviceAttribute("DataRate", StringValue("800Gbps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs2_16 = link_helper2.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs2_17 = link_helper2.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs2_18 = link_helper2.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs2_19 = link_helper2.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs2_20 = link_helper2.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs2_21 = link_helper2.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs2_22 = link_helper2.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs2_23 = link_helper2.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs2_36 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(2));
        NetDeviceContainer devs2_37 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(2));
        NetDeviceContainer devs2_38 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(2));
        NetDeviceContainer devs2_39 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(2));
        NetDeviceContainer devs1_40 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(0));
        NetDeviceContainer devs1_41 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(0));
        NetDeviceContainer devs1_42 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(0));
        NetDeviceContainer devs1_43 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(0));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(0));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(0));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(0));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(0));
        NetDeviceContainer devs3_48 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(25));

        NetDeviceContainer devs3_49 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(26));

        NetDeviceContainer devs3_50 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(27));

        NetDeviceContainer devs3_51 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(26));

        NetDeviceContainer devs3_52 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(27));

        NetDeviceContainer devs3_53 = link_helper3.Install(gpunodes.Get(26), gpunodes.Get(27));

        NetDeviceContainer devs4_54 = link_helper4.Install(gpunodes.Get(24), nvswtches.Get(3));
        NetDeviceContainer devs4_55 = link_helper4.Install(gpunodes.Get(25), nvswtches.Get(3));
        NetDeviceContainer devs1_56 = link_helper1.Install(nvswtches.Get(3), regswtches.Get(1));
        NetDeviceContainer devs4_57 = link_helper4.Install(gpunodes.Get(26), nvswtches.Get(4));
        NetDeviceContainer devs4_58 = link_helper4.Install(gpunodes.Get(27), nvswtches.Get(4));
        NetDeviceContainer devs1_59 = link_helper1.Install(nvswtches.Get(4), regswtches.Get(1));
        NetDeviceContainer devs3_60 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(29));

        NetDeviceContainer devs3_61 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(30));

        NetDeviceContainer devs3_62 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(31));

        NetDeviceContainer devs3_63 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(30));

        NetDeviceContainer devs3_64 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(31));

        NetDeviceContainer devs3_65 = link_helper3.Install(gpunodes.Get(30), gpunodes.Get(31));

        NetDeviceContainer devs4_66 = link_helper4.Install(gpunodes.Get(28), nvswtches.Get(5));
        NetDeviceContainer devs4_67 = link_helper4.Install(gpunodes.Get(29), nvswtches.Get(5));
        NetDeviceContainer devs1_68 = link_helper1.Install(nvswtches.Get(5), regswtches.Get(1));
        NetDeviceContainer devs4_69 = link_helper4.Install(gpunodes.Get(30), nvswtches.Get(6));
        NetDeviceContainer devs4_70 = link_helper4.Install(gpunodes.Get(31), nvswtches.Get(6));
        NetDeviceContainer devs1_71 = link_helper1.Install(nvswtches.Get(6), regswtches.Get(1));
        NetDeviceContainer devs1_72 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_73 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_74 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_75 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_76 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_77 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_78 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_79 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_80 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_81 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_82 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_83 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_84 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_85 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_86 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_87 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_88 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_89 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_90 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_91 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_92 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_93 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_94 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_95 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs5_96 = link_helper5.Install(regswtches.Get(1), regswtches.Get(2));
        NetDeviceContainer devs5_97 = link_helper5.Install(regswtches.Get(1), regswtches.Get(2));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else if (opt.scenario == "b32_n2t") {
        // ---- topology: generated from experiments/topologies/hetero_case2_b32_n2t.topo ----
        // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
        // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
        constexpr uint32_t kTopoMtu = 4096;
        for (uint32_t i = 0; i < 32; ++i) { gpunodes.Add(CreateObject<GPU>()); }
        for (uint32_t i = 0; i < 3; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
        for (uint32_t i = 0; i < 7; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
        QbbHelper link_helper0;
        link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper0.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper0.SetDeviceAttribute("DataRate", StringValue("900GBps"));

        QbbHelper link_helper1;
        link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper1.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper1.SetDeviceAttribute("DataRate", StringValue("400Gbps"));

        QbbHelper link_helper2;
        link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper2.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper2.SetDeviceAttribute("DataRate", StringValue("450GBps"));

        QbbHelper link_helper3;
        link_helper3.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper3.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper3.SetDeviceAttribute("DataRate", StringValue("150GBps"));

        QbbHelper link_helper4;
        link_helper4.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper4.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper4.SetDeviceAttribute("DataRate", StringValue("64GBps"));

        QbbHelper link_helper5;
        link_helper5.SetDeviceAttribute("Mtu", UintegerValue(4096));
        link_helper5.SetChannelAttribute("Delay", StringValue("700ns"));
        link_helper5.SetDeviceAttribute("DataRate", StringValue("800Gbps"));

        NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
        NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
        NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
        NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
        NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
        NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
        NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
        NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
        NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), regswtches.Get(0));
        NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), regswtches.Get(0));
        NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), regswtches.Get(0));
        NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), regswtches.Get(0));
        NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), regswtches.Get(0));
        NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), regswtches.Get(0));
        NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), regswtches.Get(0));
        NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), regswtches.Get(0));
        NetDeviceContainer devs2_16 = link_helper2.Install(gpunodes.Get(8), nvswtches.Get(1));
        NetDeviceContainer devs2_17 = link_helper2.Install(gpunodes.Get(9), nvswtches.Get(1));
        NetDeviceContainer devs2_18 = link_helper2.Install(gpunodes.Get(10), nvswtches.Get(1));
        NetDeviceContainer devs2_19 = link_helper2.Install(gpunodes.Get(11), nvswtches.Get(1));
        NetDeviceContainer devs2_20 = link_helper2.Install(gpunodes.Get(12), nvswtches.Get(1));
        NetDeviceContainer devs2_21 = link_helper2.Install(gpunodes.Get(13), nvswtches.Get(1));
        NetDeviceContainer devs2_22 = link_helper2.Install(gpunodes.Get(14), nvswtches.Get(1));
        NetDeviceContainer devs2_23 = link_helper2.Install(gpunodes.Get(15), nvswtches.Get(1));
        NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), regswtches.Get(0));
        NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), regswtches.Get(0));
        NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), regswtches.Get(0));
        NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), regswtches.Get(0));
        NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), regswtches.Get(0));
        NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), regswtches.Get(0));
        NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), regswtches.Get(0));
        NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), regswtches.Get(0));
        NetDeviceContainer devs2_32 = link_helper2.Install(gpunodes.Get(16), nvswtches.Get(2));
        NetDeviceContainer devs2_33 = link_helper2.Install(gpunodes.Get(17), nvswtches.Get(2));
        NetDeviceContainer devs2_34 = link_helper2.Install(gpunodes.Get(18), nvswtches.Get(2));
        NetDeviceContainer devs2_35 = link_helper2.Install(gpunodes.Get(19), nvswtches.Get(2));
        NetDeviceContainer devs2_36 = link_helper2.Install(gpunodes.Get(20), nvswtches.Get(2));
        NetDeviceContainer devs2_37 = link_helper2.Install(gpunodes.Get(21), nvswtches.Get(2));
        NetDeviceContainer devs2_38 = link_helper2.Install(gpunodes.Get(22), nvswtches.Get(2));
        NetDeviceContainer devs2_39 = link_helper2.Install(gpunodes.Get(23), nvswtches.Get(2));
        NetDeviceContainer devs1_40 = link_helper1.Install(gpunodes.Get(16), regswtches.Get(0));
        NetDeviceContainer devs1_41 = link_helper1.Install(gpunodes.Get(17), regswtches.Get(0));
        NetDeviceContainer devs1_42 = link_helper1.Install(gpunodes.Get(18), regswtches.Get(0));
        NetDeviceContainer devs1_43 = link_helper1.Install(gpunodes.Get(19), regswtches.Get(0));
        NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), regswtches.Get(0));
        NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), regswtches.Get(0));
        NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), regswtches.Get(0));
        NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), regswtches.Get(0));
        NetDeviceContainer devs3_48 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(25));

        NetDeviceContainer devs3_49 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(26));

        NetDeviceContainer devs3_50 = link_helper3.Install(gpunodes.Get(24), gpunodes.Get(27));

        NetDeviceContainer devs3_51 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(26));

        NetDeviceContainer devs3_52 = link_helper3.Install(gpunodes.Get(25), gpunodes.Get(27));

        NetDeviceContainer devs3_53 = link_helper3.Install(gpunodes.Get(26), gpunodes.Get(27));

        NetDeviceContainer devs4_54 = link_helper4.Install(gpunodes.Get(24), nvswtches.Get(3));
        NetDeviceContainer devs4_55 = link_helper4.Install(gpunodes.Get(25), nvswtches.Get(3));
        NetDeviceContainer devs1_56 = link_helper1.Install(nvswtches.Get(3), regswtches.Get(1));
        NetDeviceContainer devs4_57 = link_helper4.Install(gpunodes.Get(26), nvswtches.Get(4));
        NetDeviceContainer devs4_58 = link_helper4.Install(gpunodes.Get(27), nvswtches.Get(4));
        NetDeviceContainer devs1_59 = link_helper1.Install(nvswtches.Get(4), regswtches.Get(1));
        NetDeviceContainer devs3_60 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(29));

        NetDeviceContainer devs3_61 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(30));

        NetDeviceContainer devs3_62 = link_helper3.Install(gpunodes.Get(28), gpunodes.Get(31));

        NetDeviceContainer devs3_63 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(30));

        NetDeviceContainer devs3_64 = link_helper3.Install(gpunodes.Get(29), gpunodes.Get(31));

        NetDeviceContainer devs3_65 = link_helper3.Install(gpunodes.Get(30), gpunodes.Get(31));

        NetDeviceContainer devs4_66 = link_helper4.Install(gpunodes.Get(28), nvswtches.Get(5));
        NetDeviceContainer devs4_67 = link_helper4.Install(gpunodes.Get(29), nvswtches.Get(5));
        NetDeviceContainer devs1_68 = link_helper1.Install(nvswtches.Get(5), regswtches.Get(1));
        NetDeviceContainer devs4_69 = link_helper4.Install(gpunodes.Get(30), nvswtches.Get(6));
        NetDeviceContainer devs4_70 = link_helper4.Install(gpunodes.Get(31), nvswtches.Get(6));
        NetDeviceContainer devs1_71 = link_helper1.Install(nvswtches.Get(6), regswtches.Get(1));
        NetDeviceContainer devs1_72 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_73 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_74 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_75 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_76 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_77 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_78 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_79 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_80 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_81 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_82 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs1_83 = link_helper1.Install(regswtches.Get(0), regswtches.Get(2));
        NetDeviceContainer devs5_84 = link_helper5.Install(regswtches.Get(1), regswtches.Get(2));
        // ---- end generated topology ----
        opt.mtu = kTopoMtu;
    } else {
        NS_FATAL_ERROR("--scenario=" << opt.scenario << ": expected a_n1, a_n2, a_n2t, b32_n1, b32_n2, b32_n2t.");
    }

    opt.SetRdmaDefaults();

    // ---- RDMA fabric: addressing, switch/nvswitch routing, RdmaHw/RdmaDriver ----
    RdmaFabricHelper rdmaFabric;
    rdmaFabric.Build(gpunodes, regswtches, nvswtches);

    return mini::Run(opt, gpunodes, regswtches, nvswtches);
}
