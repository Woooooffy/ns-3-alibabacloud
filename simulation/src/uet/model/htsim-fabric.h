#ifndef HTSIM_FABRIC_H
#define HTSIM_FABRIC_H

// Private to the engine: uses htsim, so nothing of ns-3 may include it.
#include "uet-network.h"

#include "eventlist.h"
#include "network.h"
#include "route.h"

#include <memory>
#include <vector>

namespace ns3
{
namespace uet
{

class GraphSwitch;

/**
 * The network between the NICs, built from a FabricSpec out of htsim's own parts: one composite
 * queue (trimming, ECN) and one pipe per direction of every link. It stands in for htsim's
 * FatTreeTopology, which builds only symmetric fat trees.
 *
 * On a fabric FatTreeTopology can build, everything here is done as it does it, down to the order
 * of the random draws, so that flows finish exactly as in htsim_uec (scratch/uet_check.sh):
 *  - a switch draws its hash salt when it is created, in the order of the spec;
 *  - next hops are listed by switch and then by cable, shuffled once where they lead up, and picked
 *    by htsim's hash of flow, path and salt;
 *  - every hop of a route is a queue, a pipe and what comes next, which is how the transport tells
 *    where a packet was trimmed.
 */
class HtsimFabric
{
  public:
    /** spec must have passed Check(). */
    HtsimFabric(const FabricSpec& spec, EventList& events);
    ~HtsimFabric();

    /**
     * What htsim_uec's calculate_rtt gives for the longest of the shortest paths between two hosts:
     * propagation both ways, plus a full packet out and an ACK back on every link.
     */
    simtime_picosec GetBaseRtt() const
    {
        return m_baseRtt;
    }

    /** Of each of host's ports: FabricSpec::Check() allows a host only one speed. */
    linkspeed_bps GetHostSpeed(uint32_t host) const
    {
        return m_ports[host][0].bps;
    }

    linkspeed_bps GetFastestHostSpeed() const
    {
        return m_fastestHostBps;
    }

    /**
     * Build the queues. Sizes are for a link as fast as the fastest host's. A slower one gets its share of
     * them, as htsim does for a degraded one, so that a full queue drains in the same time.
     */
    void AddQueues(mem_b queue, mem_b ecnLow, mem_b ecnHigh);

    uint32_t GetPortsPerHost() const
    {
        return m_ports[0].size();
    }

    /** Whether a packet from either host reaches the other whichever port it leaves by. */
    bool Joined(uint32_t src, uint32_t dst) const;
    /** From a port of host into its switch. A host's ports are in the order of their switches. */
    Route* RouteIn(uint32_t host, uint32_t port);
    /** Hand packets of flow that reach host through port to sink. */
    void AddFlow(uint32_t host, uint32_t port, flowid_t flow, PacketSink* sink);

    /** Switches forward the packets of flow ahead of all others' data, and never trim or mark them. */
    void Prioritise(flowid_t flow);

    bool IsPrioritised(flowid_t flow) const
    {
        return flow < m_prioritised.size() && m_prioritised[flow];
    }

    /** Switches with equally short next hops that differ in speed or delay. */
    uint32_t CountUnequalChoices() const;

  private:
    friend class GraphSwitch;

    // One direction of one link.
    struct Port
    {
        uint32_t to; // node
        uint64_t bps;
        simtime_picosec delay;
        BaseQueue* queue = nullptr;
        PacketSink* pipe = nullptr;
    };

    bool IsHost(uint32_t node) const
    {
        return node < m_hosts;
    }

    // Ports of node on a shortest path to host, in order.
    std::vector<uint32_t> NextHops(uint32_t node, uint32_t host) const;
    simtime_picosec LongestRtt() const;

    uint32_t m_hosts;
    EventList& m_events;
    std::vector<std::vector<Port>> m_ports;     // by node, sorted by neighbour
    std::vector<std::vector<uint32_t>> m_hops;  // [host][node]: links to host, or UNREACHED
    std::vector<uint32_t> m_level;              // by node: links to the nearest host
    std::vector<std::unique_ptr<GraphSwitch>> m_switches;
    simtime_picosec m_baseRtt = 0;
    linkspeed_bps m_fastestHostBps = 0;
    std::vector<bool> m_prioritised; // by flow
};

} // namespace uet
} // namespace ns3

#endif /* HTSIM_FABRIC_H */
