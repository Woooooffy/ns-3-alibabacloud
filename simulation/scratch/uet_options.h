// The command line of a run over UET, and its set-up, for every program that can run collectives over
// it: mini_harness.h's, rail_optimized_256gpu_dual_plane.cc and dual_plane_hetero.cc.

#ifndef UET_OPTIONS_H
#define UET_OPTIONS_H

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/distributed-ml-module.h"
#include "ns3/network-module.h"

#include <iostream>
#include <string>

struct UetOptions {
    // What carries traffic between servers. rdma: the ns-3 RoCE model. uet: Ultra Ethernet, simulated
    // by uet-htsim on the same topology (src/uet/README.md); NVLink stays in ns-3. UET sprays packets
    // over every path and paces them itself, so the schedule's flow ids, NIC choices and rates do not
    // apply, and the options for RDMA's ACKs and pacing act on NVLink traffic only. What still applies:
    // the schedule's order and dependences, credits, the in-flight limit and pipelining.
    std::string transport = "rdma";
    uint32_t seed = 13;  // of UET's packet spraying
    bool log = false;    // keep htsim's own log in logs/uet_htsim_<label>.log

    bool On() const { return transport == "uet"; }

    void AddTo(ns3::CommandLine& cmd) {
        cmd.AddValue("transport", "Between servers: rdma (the ns-3 RoCE model) | uet (Ultra Ethernet, simulated by uet-htsim; flow ids, NIC choices and rates do not apply)", transport);
        cmd.AddValue("uetSeed", "With --transport=uet: seed of the packet spraying", seed);
        cmd.AddValue("uetLog", "With --transport=uet: keep htsim's own log in logs/uet_htsim_<label>.log", log);
    }

    // After parsing. Over UET nothing would read flow ids or NIC pins, so no switch JSON is needed.
    // The NVLink ordering gates are part of enforcing the schedule, which a UET run does without.
    void Validate(bool& flowId, std::string& nicSel, bool& nvlinkDeps) const {
        if (transport != "rdma" && transport != "uet")
            NS_FATAL_ERROR("Unknown --transport value '" << transport << "' (expected rdma|uet).");
        if (On()) {
            flowId = false;
            nicSel = "rr";
            nvlinkDeps = false;
        }
    }

    // Null over RDMA. Call once the apps are installed, before Simulator::Run.
    ns3::Ptr<ns3::UetTransport> Install(const ns3::NodeContainer& gpus, const ns3::ApplicationContainer& apps,
                                        const std::string& logDir, const std::string& label) const {
        if (!On()) return nullptr;
        ns3::UetTransport::Config config;
        config.seed = seed;
        if (log) config.logPath = ns3::SystemPath::Append(logDir, "uet_htsim_" + label + ".log");
        ns3::Ptr<ns3::UetTransport> uet = ns3::Create<ns3::UetTransport>(gpus, config);
        for (uint32_t i = 0; i < apps.GetN(); ++i)
            ns3::DynamicCast<ns3::CollectivesApplication>(apps.Get(i))->SetUetTransport(uet);
        return uet;
    }

    static void PrintSetup() {
        std::cout << "Transport between servers: UET, simulated by uet-htsim (the schedule's flow ids, "
                     "NIC choices and rates do not apply)" << std::endl;
    }

    // In place of the report on ns-3's switches, which are idle: `switchBytes` is what crossed them.
    static void PrintReport(ns3::Ptr<ns3::UetTransport> uet, uint64_t switchBytes) {
        if (switchBytes > 0)
            NS_FATAL_ERROR("BUG: " << switchBytes << " bytes crossed ns-3's switches in a UET run.");
        uet->PrintReport(std::cout);
    }
};

#endif // UET_OPTIONS_H
