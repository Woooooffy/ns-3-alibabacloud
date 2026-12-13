// Runs the UET engine (src/uet) from ns-3's event loop, without the collective layer. uet_check.sh
// runs every case and compares the first two with htsim_uec, the UEC's own program.
//
//   --case=incast   8 simultaneous 8 MiB flows; must match htsim_uec exactly
//   --case=ring     160 messages, each sent when ns-3 sees the previous one complete; must match
//                   exactly with --ps=1, and closely at ns-3's usual 1 ns resolution
//   --case=stress   random overlapping messages; checks order, contents and the runtime's limits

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
    CommandLine cmd;
    cmd.AddValue("case", "incast | ring | stress", which);
    cmd.AddValue("log", "Write uet-htsim's own output here", log);
    cmd.AddValue("writeTopo", "Write the fabric here as an htsim topology file", topo);
    cmd.AddValue("writeTraffic", "Write the traffic here as an htsim connection matrix", traffic);
    cmd.AddValue("seed", "stress: which random traffic", seed);
    cmd.AddValue("credits", "stress: receiver credits per connection (0 = off)", credits);
    cmd.AddValue("maxInFlight", "stress: messages in flight per connection (0 = no limit)", maxInFlight);
    cmd.AddValue("ps", "Run ns-3 at 1 ps resolution instead of 1 ns", ps);
    cmd.Parse(argc, argv);
    if (ps)
    {
        Time::SetResolution(Time::PS);
    }

    std::unique_ptr<uetcheck::Workload> work;
    if (which == "incast")
    {
        work = std::make_unique<uetcheck::Incast>();
    }
    else if (which == "ring")
    {
        work = std::make_unique<uetcheck::Ring>();
    }
    else if (which == "stress")
    {
        work = std::make_unique<uetcheck::Stress>(seed, credits, maxInFlight);
    }
    else
    {
        std::cerr << "Unknown --case=" << which << " (expected incast|ring|stress)\n";
        return 2;
    }

    uet::UetNetwork::Config config;
    config.topology = uetcheck::Mini2g2n();
    config.logPath = log;
    if (!topo.empty())
    {
        std::ofstream(topo) << config.topology.ToHtsim();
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
    const std::string bad = work->Verdict();
    std::cout << (bad.empty() ? "PASS " : "FAIL ") << which << (bad.empty() ? "" : ": " + bad)
              << " | end " << Simulator::Now().GetNanoSeconds() << " ns, packets " << s.newPackets
              << ", retransmits " << s.retransmits << ", nacks " << s.nacks << ", ecn "
              << s.ecnMarked << ", out of order " << s.outOfOrder << ", duplicates "
              << s.duplicates << ", htsim events " << net.GetEventCount() << std::endl;
    Simulator::Destroy();
    return bad.empty() ? 0 : 1;
}
