// Runs the UET engine (src/uet) from ns-3's event loop, without the collective layer. uet_check.sh
// runs every case and compares the first four with htsim_uec, the UEC's own program.
//
//   --case=incast   8 simultaneous 8 MiB flows; must match htsim_uec exactly
//   --case=single   one 16 MiB flow alone; must match exactly too
//   --case=random   4 flows from every host to random others, on --fabric; must match exactly too
//   --case=nextpod  every host to the next pod of --fabric=pod, through its 8:1 top tier
//   --case=ring     160 messages, each sent when ns-3 sees the previous one complete; must match
//                   exactly with --ps=1, and closely at ns-3's usual 1 ns resolution
//   --case=stress   random overlapping messages; checks order, contents and the runtime's limits
//   --case=slow-to-fast, and others in MixedSpeeds: a few flows between NICs of 400 and 800 Gbps
//   --case=control  small messages across congestion, with --prioritised ahead of data at switches

#include "uet_workloads.h"

#include "ns3/core-module.h"
#include "ns3/uet-fabric.h"

#include <fstream>
#include <iostream>

using namespace ns3;

int
main(int argc, char* argv[])
{
    std::string which = "stress";
    std::string log;
    std::string topo;
    std::string traffic;
    uint32_t seed = 1;
    uint32_t credits = 2;
    uint32_t maxInFlight = 8;
    bool ps = false;
    bool prioritised = false;
    std::string fabric = "mini";
    CommandLine cmd;
    cmd.AddValue("case", "incast | single | random | nextpod | ring | stress | control", which);
    cmd.AddValue("log", "Write uet-htsim's own output here", log);
    cmd.AddValue("writeTopo", "Write the fabric here as an htsim topology file", topo);
    cmd.AddValue("writeTraffic", "Write the traffic here as an htsim connection matrix", traffic);
    cmd.AddValue("seed", "stress, random: which random traffic", seed);
    cmd.AddValue("credits", "stress: receiver credits per connection (0 = off)", credits);
    cmd.AddValue("maxInFlight", "stress: messages in flight per connection (0 = no limit)", maxInFlight);
    cmd.AddValue("fabric", "mini | bundled | threetier | dualmini | dual | pod | uneven | mixed | mixedleaf (incast, ring and control want mini, nextpod pod)", fabric);
    cmd.AddValue("prioritised", "control: switches forward the messages ahead of data", prioritised);
    cmd.AddValue("ps", "Run ns-3 at 1 ps resolution instead of 1 ns", ps);
    cmd.Parse(argc, argv);
    if (ps)
    {
        Time::SetResolution(Time::PS);
    }

    const uetcheck::TestFabric on = uetcheck::MakeFabric(fabric);
    if (on.spec.hosts == 0)
    {
        std::cerr << "Unknown --fabric=" << fabric << "\n";
        return 2;
    }
    std::unique_ptr<uetcheck::Workload> work;
    if (which == "incast")
    {
        work = uetcheck::Flows::Incast();
    }
    else if (which == "single")
    {
        work = uetcheck::Flows::Single();
    }
    else if (which == "nextpod")
    {
        work = uetcheck::Flows::NextPod();
    }
    else if (which == "random")
    {
        work = uetcheck::Flows::Random(on.spec.hosts, seed);
    }
    else if (which == "control")
    {
        work = std::make_unique<uetcheck::Control>(prioritised);
    }
    else if (which == "ring")
    {
        work = std::make_unique<uetcheck::Ring>();
    }
    else if (which == "stress")
    {
        work = std::make_unique<uetcheck::Stress>(seed, credits, maxInFlight);
    }
    else if (!(work = uetcheck::MixedSpeeds::Make(which)))
    {
        std::cerr << "Unknown --case=" << which
                  << " (expected incast|random|ring|stress|control, or one of MixedSpeeds)\n";
        return 2;
    }

    uet::UetNetwork::Config config;
    config.fabric = on.spec;
    config.logPath = log;
    if (!topo.empty())
    {
        std::ofstream(topo) << on.htsim;
    }
    if (!traffic.empty())
    {
        std::ofstream os(traffic);
        work->WriteTraffic(os);
    }

    UetSimulatorClock clock;
    uet::UetNetwork net(config, clock);
    work->Start(net, clock);
    Simulator::Run();

    const uet::TransportStats s = net.GetStats();
    std::string bad = work->Verdict();
    if ((net.CountUnequalChoices() > 0) != (fabric == "uneven"))
    {
        bad += "; wrong about whether this fabric's paths are equal";
    }
    std::cout << (bad.empty() ? "PASS " : "FAIL ") << which << (bad.empty() ? "" : ": " + bad)
              << " | end " << Simulator::Now().GetNanoSeconds() << " ns, packets " << s.newPackets
              << ", retransmits " << s.retransmits << ", nacks " << s.nacks << ", ecn "
              << s.ecnMarked << ", out of order " << s.outOfOrder << ", duplicates "
              << s.duplicates << ", htsim events " << net.GetEventCount() << work->Note() << std::endl;
    Simulator::Destroy();
    return bad.empty() ? 0 : 1;
}
