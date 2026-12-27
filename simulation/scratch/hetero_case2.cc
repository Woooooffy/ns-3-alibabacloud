// Heterogeneous Case 2a: two GPU generations with different GPU counts per host, 24 GPUs. Three
// topologies, chosen with --scenario=a_<network>:
//
//     2 x DGX H100 (8 GPUs each, 0-15) + 2 x GB200 VM (4 GPUs each, 16-23): the same 400G NIC per
//     GPU, NVSwitch twice as fast on the GB200 VMs, which are two separate NVLink domains
//     a_n1    all NICs on one switch
//     a_n2    one leaf per generation, joined by a spine
//     a_n2t   the same, with half the leaf-to-spine cables (2:1)
//
// The design is in TE-CCL's teccl/hetero_case2_design.md, the topologies in its
// teccl/topologies/hetero_case2_a_<network>.topo. Each block below is generated from one of them, by
// the experiments repo's scripts/sim/gen_scratch.py:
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

    mini::Options opt = mini::Options::For("hetero_case2", 24);
    opt.coll = "allgatherv";
    CommandLine cmd;
    opt.AddTo(cmd);
    cmd.Parse(argc, argv);
    opt.Validate();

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
    } else {
        NS_FATAL_ERROR("--scenario=" << opt.scenario << ": expected a_n1, a_n2, a_n2t.");
    }

    opt.SetRdmaDefaults();

    // ---- RDMA fabric: addressing, switch/nvswitch routing, RdmaHw/RdmaDriver ----
    RdmaFabricHelper rdmaFabric;
    rdmaFabric.Build(gpunodes, regswtches, nvswtches);

    return mini::Run(opt, gpunodes, regswtches, nvswtches);
}
