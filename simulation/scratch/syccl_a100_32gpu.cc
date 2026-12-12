// SyCCL's A100 (A800) testbed, 4-host configuration (SIGCOMM '25 §7.1, Figure 13(a); its harness's
// run_a100): 4 hosts x 8 GPUs = 32 GPUs, 2 leaf switches and 1 spine.
//
//     srv<s>.gpu{2k,2k+1} --(23.59 GB/s each)-- nics<s>.nic<k> --(23.59 GB/s)-- leaf<s/2> --(377.49 GB/s)-- spine
//     srv<s>.gpu<g> -- srv<s>.nvsw (314.57 GB/s each)
//
// A host's 4 NICs each serve two GPUs and have one 23.59 GB/s network port, so the two share it.
// The NIC is an NVSwitchNode here (the DSL's `pcie` type): a self-routing forwarder with no
// switch program, as testbed_3node.cc models its host bounce buffer. Hosts 0-1 are on leaf0,
// hosts 2-3 on leaf1; the spine is over-provisioned 2x, so the NICs are the only network
// bottleneck. The topology body below is generated from experiments/topologies/syccl_a100_32gpu.topo:
//     experiments/scripts/sim/gen_scratch.py \
//         experiments/topologies/syccl_a100_32gpu.topo  scratch/syccl_a100_32gpu.cc
//
// LATENCY. The .topo's link delays are SyCCL's measured per-link latencies (a100_link_specs:
// NVLink 13.5 us, leaf 25.5 us, spine 26.5 us, GPU-NIC 0), which include software. Left on the
// links, every packet, ack and credit would pay them. As testbed_3node.cc does with its
// host-staging latency, this program moves them off the wire (see after the generated topology):
// every link gets --wireNs of delay (700 ns, the other topologies' value), and each message pays
// the rest once, as a per-path send overhead on posting, acks and credits exempt:
//     overhead(src, dst) = SyCCL's latency for the path - the path's wire delay
// SyCCL's model (PerfModel Link::communication_delay) charges each link's latency on every hop,
// so the path's latency is the sum over its links: GPU-NVSwitch-GPU 2 x nvlink; same leaf
// 2 x (gpu-nic + leaf); across the spine 2 x (gpu-nic + leaf + spine). With the large specs:
// 27, 51, 104 us, overheads 25.6, 48.2, 99.8 us. SyCCL's harness uses its small specs (nvlink
// 4.5, leaf 3, spine 3 us: 9, 6, 12 us per path; overheads 7.6, 3.2, 7.8 us) when the per-GPU
// chunk C is 1 MiB or less (ConfigGen.CS_THRES); --sycclLatency=auto (the default) does the
// same, from --coll and --inputBytes. --sycclLatency=large|small forces one; =off keeps the
// .topo's delays on the wires, as before 2026-12-01; =wire moves them and charges nothing.
//
// Ranks: GPU g of host s is rank 8s + g, the .topo's GPU order and SyCCL's own (h * G + j).
// leaf0, leaf1 and spine are regswtches 0, 1 and 2 (a switch JSON's switch_id_map).
//
// Inputs: scratch/xml_input/syccl_a100_32gpu_<ag|rs|a2a>[_<sched>][_no_rate].xml, named as
// mini_harness.h derives it; --xml=<file> runs any XML in xml_input. The defaults here are
// --flowId=0 --nicSel=merged, for unicast schedules without a switch JSON (SyCCL's). A schedule
// with flow ids, switch multicast or in-switch reduction (ours) needs its
// json_input/<stem>_<coll>[_<sched>].json and --flowId=1 --nicSel=schedule.
//
//     ./ns3 run "syccl_a100_32gpu --coll=allgather --sched=syccl-32KB --inputBytes=32768"
// SyCCL solves each size anew, so its files are named by the chunk C they hold for
// (experiments/scripts/paper/stage_sim_xml.sh; its manifest gives each file's flags).
// Sizes are base 2. --inputBytes is one rank's input: for AllGather its one chunk C (the output
// is 32 C), for ReduceScatter and AllToAll its whole buffer, 32 C.

#include "mini_harness.h"

#include <map>
#include <set>
#include <sstream>

using namespace ns3;

int main(int argc, char *argv[]) {
    NS_LOG_COMPONENT_DEFINE("SYCCL_A100_32GPU");
    LogComponentEnable("AlgoTopo", LOG_LEVEL_WARN);

    mini::Options opt = mini::Options::For("syccl_a100_32gpu", 32);
    opt.flowId = false;
    opt.nicSel = "merged";
    // The MSCCL kernel's gridOffset step, as in testbed_3node.cc: NCCL Simple's 4 MiB buffer over
    // NCCL_STEPS = 8 is 512 KiB per FIFO step, and msccl_kernel.cu advances MSCCL_CHUNKSTEPS = 4
    // steps per iteration, 2 MiB. A runtime property, not a fabric one, so it holds here too
    // (SyCCL's hardware runs were on MSCCL). --protoChunkBytes overrides it.
    opt.protoChunkBytes = 2u << 20;
    std::string sycclLatency = "auto";
    int64_t wireNs = 700;
    CommandLine cmd;
    opt.AddTo(cmd);
    cmd.AddValue("sycclLatency", "SyCCL's measured latency: auto (small specs at a chunk <= 1 MiB, else large) | large | small | off (on the wires, the .topo's delays) | wire (moved off, charged nowhere)", sycclLatency);
    cmd.AddValue("wireNs", "Link delay in ns once SyCCL's latency is moved off the wires", wireNs);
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

    // ---- topology: generated from experiments/topologies/syccl_a100_32gpu.topo ----
    // by experiments/scripts/sim/gen_scratch.py; edit the .topo, not this block.
    // rdma values of the .topo not used here (the harness sets its own): CcMode=12 L2AckInterval=0 L2ChunkSize=4000
    constexpr uint32_t kTopoMtu = 4096;
    for (uint32_t i = 0; i < 32; ++i) { gpunodes.Add(CreateObject<GPU>()); }
    for (uint32_t i = 0; i < 3; ++i) { regswtches.Add(CreateObject<SwitchNode>()); }
    for (uint32_t i = 0; i < 20; ++i) { nvswtches.Add(CreateObject<NVSwitchNode>()); }
    QbbHelper link_helper0;
    link_helper0.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper0.SetChannelAttribute("Delay", StringValue("13500ns"));
    link_helper0.SetDeviceAttribute("DataRate", StringValue("314573MBps"));

    QbbHelper link_helper1;
    link_helper1.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper1.SetChannelAttribute("Delay", StringValue("0ns"));
    link_helper1.SetDeviceAttribute("DataRate", StringValue("23593MBps"));

    QbbHelper link_helper2;
    link_helper2.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper2.SetChannelAttribute("Delay", StringValue("25500ns"));
    link_helper2.SetDeviceAttribute("DataRate", StringValue("23593MBps"));

    QbbHelper link_helper3;
    link_helper3.SetDeviceAttribute("Mtu", UintegerValue(4096));
    link_helper3.SetChannelAttribute("Delay", StringValue("26500ns"));
    link_helper3.SetDeviceAttribute("DataRate", StringValue("377487MBps"));

    NetDeviceContainer devs0_0 = link_helper0.Install(gpunodes.Get(0), nvswtches.Get(0));
    NetDeviceContainer devs0_1 = link_helper0.Install(gpunodes.Get(1), nvswtches.Get(0));
    NetDeviceContainer devs0_2 = link_helper0.Install(gpunodes.Get(2), nvswtches.Get(0));
    NetDeviceContainer devs0_3 = link_helper0.Install(gpunodes.Get(3), nvswtches.Get(0));
    NetDeviceContainer devs0_4 = link_helper0.Install(gpunodes.Get(4), nvswtches.Get(0));
    NetDeviceContainer devs0_5 = link_helper0.Install(gpunodes.Get(5), nvswtches.Get(0));
    NetDeviceContainer devs0_6 = link_helper0.Install(gpunodes.Get(6), nvswtches.Get(0));
    NetDeviceContainer devs0_7 = link_helper0.Install(gpunodes.Get(7), nvswtches.Get(0));
    NetDeviceContainer devs1_8 = link_helper1.Install(gpunodes.Get(0), nvswtches.Get(1));
    NetDeviceContainer devs1_9 = link_helper1.Install(gpunodes.Get(1), nvswtches.Get(1));
    NetDeviceContainer devs1_10 = link_helper1.Install(gpunodes.Get(2), nvswtches.Get(2));
    NetDeviceContainer devs1_11 = link_helper1.Install(gpunodes.Get(3), nvswtches.Get(2));
    NetDeviceContainer devs1_12 = link_helper1.Install(gpunodes.Get(4), nvswtches.Get(3));
    NetDeviceContainer devs1_13 = link_helper1.Install(gpunodes.Get(5), nvswtches.Get(3));
    NetDeviceContainer devs1_14 = link_helper1.Install(gpunodes.Get(6), nvswtches.Get(4));
    NetDeviceContainer devs1_15 = link_helper1.Install(gpunodes.Get(7), nvswtches.Get(4));
    NetDeviceContainer devs0_16 = link_helper0.Install(gpunodes.Get(8), nvswtches.Get(5));
    NetDeviceContainer devs0_17 = link_helper0.Install(gpunodes.Get(9), nvswtches.Get(5));
    NetDeviceContainer devs0_18 = link_helper0.Install(gpunodes.Get(10), nvswtches.Get(5));
    NetDeviceContainer devs0_19 = link_helper0.Install(gpunodes.Get(11), nvswtches.Get(5));
    NetDeviceContainer devs0_20 = link_helper0.Install(gpunodes.Get(12), nvswtches.Get(5));
    NetDeviceContainer devs0_21 = link_helper0.Install(gpunodes.Get(13), nvswtches.Get(5));
    NetDeviceContainer devs0_22 = link_helper0.Install(gpunodes.Get(14), nvswtches.Get(5));
    NetDeviceContainer devs0_23 = link_helper0.Install(gpunodes.Get(15), nvswtches.Get(5));
    NetDeviceContainer devs1_24 = link_helper1.Install(gpunodes.Get(8), nvswtches.Get(6));
    NetDeviceContainer devs1_25 = link_helper1.Install(gpunodes.Get(9), nvswtches.Get(6));
    NetDeviceContainer devs1_26 = link_helper1.Install(gpunodes.Get(10), nvswtches.Get(7));
    NetDeviceContainer devs1_27 = link_helper1.Install(gpunodes.Get(11), nvswtches.Get(7));
    NetDeviceContainer devs1_28 = link_helper1.Install(gpunodes.Get(12), nvswtches.Get(8));
    NetDeviceContainer devs1_29 = link_helper1.Install(gpunodes.Get(13), nvswtches.Get(8));
    NetDeviceContainer devs1_30 = link_helper1.Install(gpunodes.Get(14), nvswtches.Get(9));
    NetDeviceContainer devs1_31 = link_helper1.Install(gpunodes.Get(15), nvswtches.Get(9));
    NetDeviceContainer devs0_32 = link_helper0.Install(gpunodes.Get(16), nvswtches.Get(10));
    NetDeviceContainer devs0_33 = link_helper0.Install(gpunodes.Get(17), nvswtches.Get(10));
    NetDeviceContainer devs0_34 = link_helper0.Install(gpunodes.Get(18), nvswtches.Get(10));
    NetDeviceContainer devs0_35 = link_helper0.Install(gpunodes.Get(19), nvswtches.Get(10));
    NetDeviceContainer devs0_36 = link_helper0.Install(gpunodes.Get(20), nvswtches.Get(10));
    NetDeviceContainer devs0_37 = link_helper0.Install(gpunodes.Get(21), nvswtches.Get(10));
    NetDeviceContainer devs0_38 = link_helper0.Install(gpunodes.Get(22), nvswtches.Get(10));
    NetDeviceContainer devs0_39 = link_helper0.Install(gpunodes.Get(23), nvswtches.Get(10));
    NetDeviceContainer devs1_40 = link_helper1.Install(gpunodes.Get(16), nvswtches.Get(11));
    NetDeviceContainer devs1_41 = link_helper1.Install(gpunodes.Get(17), nvswtches.Get(11));
    NetDeviceContainer devs1_42 = link_helper1.Install(gpunodes.Get(18), nvswtches.Get(12));
    NetDeviceContainer devs1_43 = link_helper1.Install(gpunodes.Get(19), nvswtches.Get(12));
    NetDeviceContainer devs1_44 = link_helper1.Install(gpunodes.Get(20), nvswtches.Get(13));
    NetDeviceContainer devs1_45 = link_helper1.Install(gpunodes.Get(21), nvswtches.Get(13));
    NetDeviceContainer devs1_46 = link_helper1.Install(gpunodes.Get(22), nvswtches.Get(14));
    NetDeviceContainer devs1_47 = link_helper1.Install(gpunodes.Get(23), nvswtches.Get(14));
    NetDeviceContainer devs0_48 = link_helper0.Install(gpunodes.Get(24), nvswtches.Get(15));
    NetDeviceContainer devs0_49 = link_helper0.Install(gpunodes.Get(25), nvswtches.Get(15));
    NetDeviceContainer devs0_50 = link_helper0.Install(gpunodes.Get(26), nvswtches.Get(15));
    NetDeviceContainer devs0_51 = link_helper0.Install(gpunodes.Get(27), nvswtches.Get(15));
    NetDeviceContainer devs0_52 = link_helper0.Install(gpunodes.Get(28), nvswtches.Get(15));
    NetDeviceContainer devs0_53 = link_helper0.Install(gpunodes.Get(29), nvswtches.Get(15));
    NetDeviceContainer devs0_54 = link_helper0.Install(gpunodes.Get(30), nvswtches.Get(15));
    NetDeviceContainer devs0_55 = link_helper0.Install(gpunodes.Get(31), nvswtches.Get(15));
    NetDeviceContainer devs1_56 = link_helper1.Install(gpunodes.Get(24), nvswtches.Get(16));
    NetDeviceContainer devs1_57 = link_helper1.Install(gpunodes.Get(25), nvswtches.Get(16));
    NetDeviceContainer devs1_58 = link_helper1.Install(gpunodes.Get(26), nvswtches.Get(17));
    NetDeviceContainer devs1_59 = link_helper1.Install(gpunodes.Get(27), nvswtches.Get(17));
    NetDeviceContainer devs1_60 = link_helper1.Install(gpunodes.Get(28), nvswtches.Get(18));
    NetDeviceContainer devs1_61 = link_helper1.Install(gpunodes.Get(29), nvswtches.Get(18));
    NetDeviceContainer devs1_62 = link_helper1.Install(gpunodes.Get(30), nvswtches.Get(19));
    NetDeviceContainer devs1_63 = link_helper1.Install(gpunodes.Get(31), nvswtches.Get(19));
    NetDeviceContainer devs2_64 = link_helper2.Install(nvswtches.Get(1), regswtches.Get(0));
    NetDeviceContainer devs2_65 = link_helper2.Install(nvswtches.Get(2), regswtches.Get(0));
    NetDeviceContainer devs2_66 = link_helper2.Install(nvswtches.Get(3), regswtches.Get(0));
    NetDeviceContainer devs2_67 = link_helper2.Install(nvswtches.Get(4), regswtches.Get(0));
    NetDeviceContainer devs2_68 = link_helper2.Install(nvswtches.Get(6), regswtches.Get(0));
    NetDeviceContainer devs2_69 = link_helper2.Install(nvswtches.Get(7), regswtches.Get(0));
    NetDeviceContainer devs2_70 = link_helper2.Install(nvswtches.Get(8), regswtches.Get(0));
    NetDeviceContainer devs2_71 = link_helper2.Install(nvswtches.Get(9), regswtches.Get(0));
    NetDeviceContainer devs2_72 = link_helper2.Install(nvswtches.Get(11), regswtches.Get(1));
    NetDeviceContainer devs2_73 = link_helper2.Install(nvswtches.Get(12), regswtches.Get(1));
    NetDeviceContainer devs2_74 = link_helper2.Install(nvswtches.Get(13), regswtches.Get(1));
    NetDeviceContainer devs2_75 = link_helper2.Install(nvswtches.Get(14), regswtches.Get(1));
    NetDeviceContainer devs2_76 = link_helper2.Install(nvswtches.Get(16), regswtches.Get(1));
    NetDeviceContainer devs2_77 = link_helper2.Install(nvswtches.Get(17), regswtches.Get(1));
    NetDeviceContainer devs2_78 = link_helper2.Install(nvswtches.Get(18), regswtches.Get(1));
    NetDeviceContainer devs2_79 = link_helper2.Install(nvswtches.Get(19), regswtches.Get(1));
    NetDeviceContainer devs3_80 = link_helper3.Install(regswtches.Get(0), regswtches.Get(2));
    NetDeviceContainer devs3_81 = link_helper3.Install(regswtches.Get(1), regswtches.Get(2));
    // ---- end generated topology ----

    // SyCCL's latency, moved off the wires into a per-path send overhead (see the header).
    if (sycclLatency != "auto" && sycclLatency != "large" && sycclLatency != "small"
        && sycclLatency != "off" && sycclLatency != "wire")
        NS_FATAL_ERROR("--sycclLatency=" << sycclLatency << ": auto, large, small, off or wire");
    if (sycclLatency != "off") {
        const uint32_t n = gpunodes.GetN();
        const uint64_t C = opt.coll == "allgather" ? opt.inputBytes : opt.inputBytes / n;
        const bool small = sycclLatency == "small" || (sycclLatency == "auto" && C <= (1u << 20));
        // The .topo's delays are SyCCL's large specs. Read them per link class before replacing
        // them, and check they are what this program's comment says.
        std::set<Ptr<Channel>> seen;
        std::map<std::string, std::set<int64_t>> largeNs;   // class -> delays seen
        auto cls = [&](Ptr<Node> a, Ptr<Node> b) -> std::string {
            const bool ga = a->GetId() < n, gb = b->GetId() < n;
            const bool sa = DynamicCast<SwitchNode>(a) != nullptr, sb = DynamicCast<SwitchNode>(b) != nullptr;
            if (sa && sb) return "spine";
            if (sa || sb) return "leaf";
            if (ga || gb) {  // GPU to an NVSwitchNode: the host NVSwitch or a NIC (pcie)
                Ptr<Node> o = ga ? b : a;
                for (uint32_t d = 0; d < o->GetNDevices(); ++d) {
                    Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(o->GetDevice(d));
                    if (!dev) continue;
                    Ptr<QbbChannel> ch = DynamicCast<QbbChannel>(dev->GetChannel());
                    Ptr<NetDevice> p = (ch->GetDevice(0) == dev) ? ch->GetDevice(1) : ch->GetDevice(0);
                    if (DynamicCast<SwitchNode>(p->GetNode())) return "nic";   // a NIC faces a leaf
                }
                return "nvlink";
            }
            return "other";
        };
        NodeContainer all(gpunodes, regswtches, nvswtches);
        for (uint32_t i = 0; i < all.GetN(); ++i) {
            Ptr<Node> node = all.Get(i);
            for (uint32_t d = 0; d < node->GetNDevices(); ++d) {
                Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(node->GetDevice(d));
                if (!dev) continue;
                Ptr<QbbChannel> ch = DynamicCast<QbbChannel>(dev->GetChannel());
                if (!ch || !seen.insert(ch).second) continue;
                Ptr<NetDevice> p = (ch->GetDevice(0) == dev) ? ch->GetDevice(1) : ch->GetDevice(0);
                largeNs[cls(node, p->GetNode())].insert(ch->GetDelay().GetNanoSeconds());
                ch->SetAttribute("Delay", TimeValue(NanoSeconds(wireNs)));
            }
        }
        const std::map<std::string, int64_t> wantLarge = {{"nvlink", 13500}, {"nic", 0}, {"leaf", 25500}, {"spine", 26500}};
        for (const auto& [k, v] : largeNs) {
            auto w = wantLarge.find(k);
            if (w == wantLarge.end() || v.size() != 1 || *v.begin() != w->second)
                NS_FATAL_ERROR("link class " << k << ": the .topo's delays are not SyCCL's large spec ("
                    << (w == wantLarge.end() ? -1 : w->second) << " ns); regenerate from syccl_a100_32gpu.topo");
        }
        // SyCCL's small specs (config_gen.py a100_link_specs_small), per link, in ns.
        const std::map<std::string, int64_t> smallSpec = {{"nvlink", 4500}, {"nic", 0}, {"leaf", 3000}, {"spine", 3000}};
        const std::map<std::string, int64_t>& L = small ? smallSpec : wantLarge;
        const int64_t intra = 2 * L.at("nvlink");
        const int64_t leaf = 2 * (L.at("nic") + L.at("leaf"));
        const int64_t spine = 2 * (L.at("nic") + L.at("leaf") + L.at("spine"));
        auto over = [&](int64_t lat, int links) {
            return sycclLatency == "wire" ? int64_t(0) : std::max<int64_t>(0, lat - links * wireNs);
        };
        opt.sendOverheadByPeerNs.assign((size_t) n * n, 0);
        for (uint32_t a = 0; a < n; ++a)
            for (uint32_t b = 0; b < n; ++b) {
                if (a == b) continue;
                const int64_t v = a / 8 == b / 8 ? over(intra, 2) : (a / 16 == b / 16 ? over(leaf, 4) : over(spine, 6));
                opt.sendOverheadByPeerNs[(size_t) a * n + b] = v;
            }
        std::ostringstream note;
        note << "SyCCL " << (sycclLatency == "wire" ? "latency dropped" : (small ? "small" : "large")) << " specs"
             << (sycclLatency == "auto" ? (small ? " (auto: C <= 1 MiB)" : " (auto: C > 1 MiB)") : "")
             << ", links " << wireNs << " ns; same host " << over(intra, 2) << " ns, same leaf " << over(leaf, 4)
             << " ns, across the spine " << over(spine, 6) << " ns";
        opt.sendOverheadNote = note.str();
    }

    opt.mtu = kTopoMtu;
    opt.SetRdmaDefaults();

    // ---- RDMA fabric: addressing, switch/nvswitch routing, RdmaHw/RdmaDriver ----
    RdmaFabricHelper rdmaFabric;
    rdmaFabric.Build(gpunodes, regswtches, nvswtches);

    return mini::Run(opt, gpunodes, regswtches, nvswtches);
}
