#include "htsim-fabric.h"

#include "callback_pipe.h"
#include "compositequeue.h"
#include "fat_tree_switch.h" // for freeBSDHash, the hash its switches pick paths with
#include "pipe.h"
#include "queue.h"
#include "switch.h"
#include "uecpacket.h"

#include <algorithm>
#include <cassert>
#include <deque>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>

namespace ns3
{
namespace uet
{

namespace
{
constexpr uint32_t UNREACHED = std::numeric_limits<uint32_t>::max();
// main_uec.cpp's values
constexpr uint16_t TRIM_BYTES = 64;
constexpr double HOST_BUFFER_PACKETS = 1000;
} // namespace

// htsim's queue with one addition: a prioritised flow's packets go into its high-priority half,
// where ACKs and trimmed packets travel.
class FabricQueue : public CompositeQueue
{
  public:
    FabricQueue(const HtsimFabric& fabric, linkspeed_bps speed, mem_b size, EventList& events)
        : CompositeQueue(speed, size, events, nullptr, TRIM_BYTES, false),
          m_fabric(fabric)
    {
    }

    void receivePacket(Packet& pkt) override
    {
        if (pkt.header_only() || !m_fabric.IsPrioritised(pkt.flow_id()))
        {
            CompositeQueue::receivePacket(pkt);
            return;
        }
        Packet* p = &pkt;
        _enqueued_high.push(p);
        _queuesize_high += pkt.size();
        if (_serv == QUEUE_INVALID)
        {
            beginService();
        }
    }

  private:
    const HtsimFabric& m_fabric;
};

// What FatTreeSwitch does with its ECMP strategy, for any graph.
class GraphSwitch : public Switch
{
  public:
    GraphSwitch(HtsimFabric& fabric, uint32_t node, EventList& events)
        : Switch(events, "Switch_" + std::to_string(node)),
          m_fabric(fabric),
          m_node(node),
          m_ingress(0, events, this),
          m_salt(random())
    {
    }

    // A packet comes here twice: from the link, and again after the (zero) switching delay.
    void receivePacket(Packet& pkt) override
    {
        auto seen = m_inside.find(&pkt);
        if (seen == m_inside.end())
        {
            m_inside.emplace(&pkt, true);
            pkt.set_route(*getNextHop(pkt, nullptr));
            m_ingress.receivePacket(pkt);
        }
        else
        {
            m_inside.erase(seen);
            pkt.sendOn();
        }
    }

    Route* getNextHop(Packet& pkt, BaseQueue*) override
    {
        auto local = m_flows.find(pkt.dst());
        if (local != m_flows.end())
        {
            return local->second.at(pkt.flow_id()).get();
        }
        const std::vector<Route*>& next = NextHops(pkt.dst());
        return next[next.size() == 1 ? 0
                                     : freeBSDHash(pkt.flow_id(), pkt.pathid(), m_salt) % next.size()];
    }

    void AddFlow(uint32_t host, flowid_t flow, PacketSink* port)
    {
        const std::vector<uint32_t> out = m_fabric.NextHops(m_node, host);
        m_flows[host][flow].reset(MakeRoute(out.at(0), port));
    }

  private:
    const std::vector<Route*>& NextHops(uint32_t host)
    {
        auto known = m_fib.find(host);
        if (known != m_fib.end())
        {
            return *known->second;
        }
        const std::vector<uint32_t> out = m_fabric.NextHops(m_node, host);
        assert(!out.empty());
        const std::vector<HtsimFabric::Port>& ports = m_fabric.m_ports[m_node];
        const bool up = m_fabric.m_level[ports[out[0]].to] > m_fabric.m_level[m_node];
        // Like FatTreeSwitch, a switch with hosts shuffles its uplinks once for all destinations,
        // and one further up once per destination.
        const bool share = up && m_fabric.m_level[m_node] == 1;
        if (share)
        {
            auto same = m_shared.find(out);
            if (same != m_shared.end())
            {
                return *(m_fib[host] = same->second);
            }
        }
        auto routes = std::make_shared<std::vector<Route*>>();
        for (uint32_t p : out)
        {
            m_routes.emplace_back(MakeRoute(p, m_fabric.m_switches[ports[p].to - m_fabric.m_hosts].get()));
            routes->push_back(m_routes.back().get());
        }
        if (up)
        {
            // FatTreeSwitch::permute_paths
            const int n = routes->size();
            for (int i = 0; i < n; ++i)
            {
                std::swap((*routes)[random() % (n - i)], (*routes)[n - 1 - i]);
            }
        }
        if (share)
        {
            m_shared[out] = routes;
        }
        return *(m_fib[host] = routes);
    }

    Route* MakeRoute(uint32_t port, PacketSink* next)
    {
        const HtsimFabric::Port& p = m_fabric.m_ports[m_node][port];
        auto* route = new Route();
        route->push_back(p.queue);
        route->push_back(p.pipe);
        route->push_back(next);
        return route;
    }

    using Routes = std::shared_ptr<std::vector<Route*>>;

    HtsimFabric& m_fabric;
    uint32_t m_node;
    CallbackPipe m_ingress;
    uint32_t m_salt;
    std::unordered_map<Packet*, bool> m_inside;
    std::unordered_map<uint32_t, Routes> m_fib;       // host on another switch -> next hops
    std::map<std::vector<uint32_t>, Routes> m_shared; // ports -> the shuffled list of them
    std::vector<std::unique_ptr<Route>> m_routes;
    std::unordered_map<uint32_t, std::unordered_map<flowid_t, std::unique_ptr<Route>>> m_flows;
};

HtsimFabric::HtsimFabric(const FabricSpec& spec, EventList& events)
    : m_hosts(spec.hosts),
      m_events(events),
      m_ports(spec.hosts + spec.switches)
{
    for (const FabricSpec::Link& l : spec.links)
    {
        m_ports[l.a].push_back({l.b, l.bps, l.delayPs});
        m_ports[l.b].push_back({l.a, l.bps, l.delayPs});
    }
    for (std::vector<Port>& ports : m_ports)
    {
        std::stable_sort(ports.begin(), ports.end(), [](const Port& x, const Port& y) {
            return x.to < y.to;
        });
    }
    for (uint32_t host = 0; host < m_hosts; ++host)
    {
        m_fastestHostBps = std::max(m_fastestHostBps, GetHostSpeed(host));
    }

    m_level.assign(m_ports.size(), UNREACHED);
    m_hops.assign(m_hosts, std::vector<uint32_t>(m_ports.size(), UNREACHED));
    for (uint32_t host = 0; host < m_hosts; ++host)
    {
        std::vector<uint32_t>& hops = m_hops[host];
        hops[host] = 0;
        std::deque<uint32_t> queue{host};
        while (!queue.empty())
        {
            const uint32_t node = queue.front();
            queue.pop_front();
            m_level[node] = std::min(m_level[node], hops[node]);
            if (node != host && IsHost(node))
            {
                continue; // a host is an end, not a way through
            }
            for (const Port& p : m_ports[node])
            {
                if (hops[p.to] == UNREACHED)
                {
                    hops[p.to] = hops[node] + 1;
                    queue.push_back(p.to);
                }
            }
        }
    }
    m_baseRtt = LongestRtt();
    for (uint32_t i = 0; i < spec.switches; ++i)
    {
        m_switches.push_back(std::make_unique<GraphSwitch>(*this, m_hosts + i, events));
    }
}

// htsim's queues and pipes stay for the life of the process, as in FatTreeTopology.
HtsimFabric::~HtsimFabric() = default;

void
HtsimFabric::AddQueues(mem_b queue, mem_b ecnLow, mem_b ecnHigh)
{
    for (uint32_t node = 0; node < m_ports.size(); ++node)
    {
        for (Port& p : m_ports[node])
        {
            if (IsHost(node))
            {
                p.queue = new FairPriorityQueue(p.bps, memFromPkt(HOST_BUFFER_PACKETS), m_events, nullptr);
            }
            else
            {
                mem_b size = queue;
                mem_b low = ecnLow;
                mem_b high = ecnHigh;
                if (p.bps < m_fastestHostBps)
                {
                    const double share = static_cast<double>(p.bps) / m_fastestHostBps;
                    size *= share;
                    low *= share;
                    high *= share;
                }
                auto* q = new FabricQueue(*this, p.bps, size, m_events);
                q->set_ecn_thresholds(low, high);
                m_switches[node - m_hosts]->addPort(q);
                p.queue = q;
            }
            p.queue->setName(std::to_string(node) + "->" + std::to_string(p.to));
            p.pipe = new Pipe(p.delay, m_events);
        }
    }
}

bool
HtsimFabric::Joined(uint32_t src, uint32_t dst) const
{
    auto reaches = [this](uint32_t from, uint32_t to) {
        return std::all_of(m_ports[from].begin(), m_ports[from].end(), [&](const Port& p) {
            return m_hops[to][p.to] != UNREACHED;
        });
    };
    return reaches(src, dst) && reaches(dst, src);
}

Route*
HtsimFabric::RouteIn(uint32_t host, uint32_t port)
{
    const Port& p = m_ports[host][port];
    auto* route = new Route(); // held by htsim for the life of the connection
    route->push_back(p.queue);
    route->push_back(p.pipe);
    route->push_back(m_switches[p.to - m_hosts].get());
    return route;
}

void
HtsimFabric::AddFlow(uint32_t host, uint32_t port, flowid_t flow, PacketSink* sink)
{
    m_switches[m_ports[host][port].to - m_hosts]->AddFlow(host, flow, sink);
}

void
HtsimFabric::Prioritise(flowid_t flow)
{
    m_prioritised.resize(std::max<size_t>(m_prioritised.size(), flow + 1));
    m_prioritised[flow] = true;
}

std::vector<uint32_t>
HtsimFabric::NextHops(uint32_t node, uint32_t host) const
{
    const std::vector<uint32_t>& hops = m_hops[host];
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < m_ports[node].size(); ++i)
    {
        const uint32_t to = m_ports[node][i].to;
        if (hops[to] != UNREACHED && hops[to] + 1 == hops[node] && (to == host || !IsHost(to)))
        {
            out.push_back(i);
        }
    }
    return out;
}

uint32_t
HtsimFabric::CountUnequalChoices() const
{
    uint32_t count = 0;
    for (uint32_t node = m_hosts; node < m_ports.size(); ++node)
    {
        bool unequal = false;
        for (uint32_t host = 0; host < m_hosts && !unequal; ++host)
        {
            const std::vector<uint32_t> out = NextHops(node, host);
            for (uint32_t i : out)
            {
                const Port& first = m_ports[node][out[0]];
                const Port& p = m_ports[node][i];
                unequal = unequal || p.bps != first.bps || p.delay != first.delay;
            }
        }
        count += unequal;
    }
    return count;
}

simtime_picosec
HtsimFabric::LongestRtt() const
{
    const int packetBits = Packet::data_packet_size() * 8;
    const int ackBits = UecBasePacket::get_ack_size() * 8;
    auto onLink = [&](const Port& p) {
        return 2.0 * p.delay + (packetBits + ackBits) / speedAsGbps(p.bps) * 1000;
    };
    double longest = -1;
    simtime_picosec rtt = 0;
    std::vector<double> cost(m_ports.size());
    std::vector<const Port*> via(m_ports.size());
    for (uint32_t host = 0; host < m_hosts; ++host)
    {
        // The slowest shortest path from every node to host, nearest nodes first.
        const std::vector<uint32_t>& hops = m_hops[host];
        std::map<uint32_t, std::vector<uint32_t>> byDistance;
        for (uint32_t node = 0; node < m_ports.size(); ++node)
        {
            if (hops[node] != UNREACHED)
            {
                byDistance[hops[node]].push_back(node);
            }
        }
        for (const auto& at : byDistance)
        {
            for (uint32_t node : at.second)
            {
                cost[node] = node == host ? 0 : -1;
                via[node] = nullptr;
                for (uint32_t i : NextHops(node, host))
                {
                    const Port& p = m_ports[node][i];
                    if (onLink(p) + cost[p.to] > cost[node])
                    {
                        cost[node] = onLink(p) + cost[p.to];
                        via[node] = &p;
                    }
                }
                if (IsHost(node) && cost[node] > longest)
                {
                    longest = cost[node];
                    // Summed as calculate_rtt does, one term per link speed, so that the result is
                    // the same to the picosecond where all links are alike.
                    simtime_picosec oneWay = 0;
                    std::map<uint64_t, uint32_t> links;
                    for (const Port* p = via[node]; p; p = via[p->to])
                    {
                        oneWay += p->delay;
                        ++links[p->bps];
                    }
                    double out = 0;
                    double back = 0;
                    for (const auto& l : links)
                    {
                        out += packetBits / speedAsGbps(l.first) * l.second * 1000;
                        back += ackBits / speedAsGbps(l.first) * l.second * 1000;
                    }
                    rtt = 2 * oneWay + out + back;
                }
            }
        }
    }
    return rtt;
}

} // namespace uet
} // namespace ns3
