// Workloads that exercise the UET engine (src/uet) without the collective layer, for uet_check.cc.
// They use only the engine's ns-3-free interface.

#ifndef UET_WORKLOADS_H
#define UET_WORKLOADS_H

#include "../src/uet/model/uet-network.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <numeric>
#include <ostream>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace uetcheck
{

using ns3::uet::Connection;
using ns3::uet::FabricSpec;
using ns3::uet::HostClock;
using ns3::uet::UetNetwork;

// A network, and if htsim_uec can build it too, its topology file for that.
struct TestFabric
{
    FabricSpec spec;
    std::string htsim;
};

// A symmetric fat tree of two tiers (pods = 0) or three. Switches are numbered like htsim's: leaves,
// then spines (pod by pod), then cores. Core i joins spine i % spines of every pod.
struct FatTree
{
    uint32_t pods;
    uint32_t leaves; // per pod, or in all
    uint32_t hostsPerLeaf;
    uint32_t spines; // per pod, or in all
    uint32_t cablesToSpine;
    uint32_t coresPerSpine;
    uint32_t cablesToCore;
    uint32_t gbps;
    uint32_t delayNs[3]; // host-leaf, leaf-spine, spine-core

    TestFabric Build() const
    {
        const uint32_t nPods = pods ? pods : 1;
        const uint32_t nLeaves = nPods * leaves;
        const uint32_t nSpines = nPods * spines;
        const uint32_t nCores = pods ? spines * coresPerSpine : 0;
        TestFabric t;
        t.spec.hosts = nLeaves * hostsPerLeaf;
        t.spec.switches = nLeaves + nSpines + nCores;
        auto join = [&](uint32_t a, uint32_t b, uint32_t tier) {
            t.spec.links.push_back({a, b, gbps * 1000000000ull, delayNs[tier] * 1000ull});
        };
        const uint32_t leaf0 = t.spec.hosts;
        const uint32_t spine0 = leaf0 + nLeaves;
        const uint32_t core0 = spine0 + nSpines;
        for (uint32_t h = 0; h < t.spec.hosts; ++h)
        {
            join(h, leaf0 + h / hostsPerLeaf, 0);
        }
        for (uint32_t l = 0; l < nLeaves; ++l)
        {
            for (uint32_t s = 0; s < spines; ++s)
            {
                for (uint32_t c = 0; c < cablesToSpine; ++c)
                {
                    join(leaf0 + l, spine0 + l / leaves * spines + s, 1);
                }
            }
        }
        for (uint32_t s = 0; s < nSpines && pods; ++s)
        {
            for (uint32_t k = 0; k < coresPerSpine; ++k)
            {
                for (uint32_t c = 0; c < cablesToCore; ++c)
                {
                    join(spine0 + s, core0 + s % spines + k * spines, 2);
                }
            }
        }

        std::ostringstream f;
        const uint32_t leafUp = spines * cablesToSpine;
        const uint32_t spineDown = leaves * cablesToSpine;
        const uint32_t spineUp = coresPerSpine * cablesToCore;
        auto tier = [&](uint32_t i, uint32_t down, uint32_t up, uint32_t bundle) {
            f << "\nTier " << i << "\nDownlink_speed_Gbps " << gbps << "\nDownlink_Latency_ns " << delayNs[i]
              << "\nRadix_Down " << down << "\nBundle " << bundle << "\n";
            if (up)
            {
                f << "Radix_Up " << up << "\nOversubscribed " << down / up << "\n";
            }
        };
        f << "Nodes " << t.spec.hosts << "\nTiers " << (pods ? 3 : 2) << "\nPodsize "
          << leaves * hostsPerLeaf << "\n";
        tier(0, hostsPerLeaf, leafUp, 1);
        tier(1, spineDown, pods ? spineUp : 0, cablesToSpine);
        if (pods)
        {
            tier(2, pods * cablesToCore, 0, cablesToCore);
        }
        t.htsim = f.str();
        return t;
    }
};

// Several copies of a network, with a port of every host on each.
inline TestFabric
Planes(const TestFabric& one, uint32_t planes)
{
    TestFabric t;
    t.spec.hosts = one.spec.hosts;
    t.spec.switches = planes * one.spec.switches;
    for (uint32_t k = 0; k < planes; ++k)
    {
        auto in = [&](uint32_t node) {
            return node < one.spec.hosts ? node : node + k * one.spec.switches;
        };
        for (const FabricSpec::Link& l : one.spec.links)
        {
            t.spec.links.push_back({in(l.a), in(l.b), l.bps, l.delayPs});
        }
    }
    t.htsim = "# planes " + std::to_string(planes) + "\n" + one.htsim; // for uet_check.sh
    return t;
}

// mini: mini_2gpu_2nic.topo, 8 hosts, 2 leaves, 2 spines, 100 Gbps, 2:1.
// bundled: two tiers with parallel cables. threetier: three, 2:1 between pods.
// dualmini, dual: two planes of mini and of bundled.
// The rest htsim cannot build. mixed: 400 Gbps NICs (hosts 0-3) and 800 Gbps ones (4-7) on one switch,
// like network N1 of hetero case 1b. mixedleaf: a leaf for each and a spine, like N2.
// pod: pod_tapered_256gpu.topo, where both top switches join every
// spine of every pod, 8:1 between pods. uneven: nothing about it is symmetric.
inline TestFabric
MakeFabric(const std::string& name)
{
    if (name == "mini")
    {
        return FatTree{0, 2, 4, 2, 1, 0, 0, 100, {700, 700, 0}}.Build();
    }
    if (name == "bundled")
    {
        return FatTree{0, 4, 8, 2, 2, 0, 0, 400, {500, 1300, 0}}.Build();
    }
    if (name == "threetier")
    {
        return FatTree{4, 4, 4, 2, 2, 2, 2, 400, {500, 700, 900}}.Build();
    }
    if (name == "dualmini")
    {
        return Planes(MakeFabric("mini"), 2);
    }
    if (name == "dual")
    {
        return Planes(MakeFabric("bundled"), 2);
    }
    TestFabric t;
    if (name == "mixed" || name == "mixedleaf")
    {
        const bool leaves = name == "mixedleaf"; // switches 8 and 9, and 10 joins them
        t.spec.hosts = 8;
        t.spec.switches = leaves ? 3 : 1;
        for (uint32_t h = 0; h < 8; ++h)
        {
            const uint32_t side = h / 4;
            const uint64_t bps = (side ? 800 : 400) * 1000000000ull;
            t.spec.links.push_back({h, 8 + (leaves ? side : 0), bps, 700000});
            if (leaves)
            {
                t.spec.links.push_back({8 + side, 10, bps, 700000}); // as many cables as NICs
            }
        }
    }
    if (name == "pod")
    {
        // The tree without its top tier, and then that tier: 2 switches with a cable to all 16 spines.
        t = FatTree{0, 4, 16, 4, 4, 0, 0, 400, {700, 700, 0}}.Build();
        const std::vector<FabricSpec::Link> one = t.spec.links;
        t = TestFabric();
        t.spec.hosts = 256;
        t.spec.switches = 16 + 16 + 2;
        // In one pod: hosts 0-63, leaves 64-67, spines 68-71.
        auto renumber = [](uint32_t node, uint32_t pod) {
            return node < 64 ? pod * 64 + node
                             : node < 68 ? 256 + pod * 4 + node - 64 : 272 + pod * 4 + node - 68;
        };
        for (uint32_t pod = 0; pod < 4; ++pod)
        {
            for (const FabricSpec::Link& l : one)
            {
                t.spec.links.push_back({renumber(l.a, pod), renumber(l.b, pod), l.bps, l.delayPs});
            }
        }
        for (uint32_t spine = 272; spine < 288; ++spine)
        {
            t.spec.links.push_back({spine, 288, 400000000000ull, 700000});
            t.spec.links.push_back({spine, 289, 400000000000ull, 700000});
        }
    }
    if (name == "uneven")
    {
        // Hosts 0-4 on switch 8, 5-7 on switch 9. Switches 10 (half speed), 11 (two cables to one
        // side, one to the other) and 12 (longer cables) join them.
        const uint64_t g = 1000000000ull;
        t.spec.hosts = 8;
        t.spec.switches = 5;
        for (uint32_t h = 0; h < 8; ++h)
        {
            t.spec.links.push_back({h, h < 5 ? 8u : 9u, 100 * g, 700000});
        }
        t.spec.links.push_back({8, 10, 50 * g, 700000});
        t.spec.links.push_back({10, 9, 50 * g, 700000});
        t.spec.links.push_back({8, 11, 100 * g, 700000});
        t.spec.links.push_back({8, 11, 100 * g, 700000});
        t.spec.links.push_back({11, 9, 100 * g, 700000});
        t.spec.links.push_back({12, 8, 100 * g, 2000000});
        t.spec.links.push_back({9, 12, 100 * g, 2000000});
    }
    return t;
}

class Workload
{
  public:
    virtual ~Workload() = default;
    virtual void Start(UetNetwork& net, HostClock& clock) = 0;
    // "" if the run was correct.
    virtual std::string Verdict() const = 0;

    // The same traffic as an htsim_uec connection matrix; false if it cannot express it.
    virtual bool WriteTraffic(std::ostream&) const
    {
        return false;
    }

    // Anything else worth printing.
    virtual std::string Note() const
    {
        return "";
    }
};

// Flows that all start at time 0.
class Flows : public Workload
{
  public:
    using Pairs = std::vector<std::pair<uint32_t, uint32_t>>;

    Flows(uint32_t hosts, Pairs flows, uint32_t bytes)
        : m_hosts(hosts),
          m_flows(std::move(flows)),
          m_bytes(bytes)
    {
    }

    // Eight 8 MiB flows, three of them into host 0, over a 2:1 fabric: heavy trimming.
    static std::unique_ptr<Flows> Incast()
    {
        const Pairs flows = {{0, 7}, {1, 5}, {2, 5}, {3, 6}, {4, 0}, {5, 0}, {6, 0}, {7, 1}};
        return std::make_unique<Flows>(8, flows, 8u << 20);
    }

    // One 16 MiB flow alone: how much of its ports a single connection fills.
    static std::unique_ptr<Flows> Single()
    {
        return std::make_unique<Flows>(8, Pairs{{0, 7}}, 16u << 20);
    }

    // Every host of a pod sends 1 MiB to the same host of the next pod: 8:1 between them.
    static std::unique_ptr<Flows> NextPod()
    {
        Pairs flows;
        for (uint32_t h = 0; h < 256; ++h)
        {
            flows.emplace_back(h, (h + 64) % 256);
        }
        return std::make_unique<Flows>(256, flows, 1u << 20);
    }

    // Four 1 MiB flows from every host, to random others.
    static std::unique_ptr<Flows> Random(uint32_t hosts, uint32_t seed)
    {
        std::mt19937 rng(seed);
        Pairs flows;
        for (uint32_t i = 0; i < 4 * hosts; ++i)
        {
            const uint32_t src = i % hosts;
            flows.emplace_back(src, (src + 1 + rng() % (hosts - 1)) % hosts);
        }
        return std::make_unique<Flows>(hosts, flows, 1u << 20);
    }

    void Start(UetNetwork& net, HostClock&) override
    {
        for (const auto& f : m_flows)
        {
            net.Connect(f.first, f.second, [](const uint8_t*, uint32_t) {})
                ->Send(m_bytes, nullptr, [this] { ++m_done; });
        }
    }

    std::string Verdict() const override
    {
        return m_done == m_flows.size() ? "" : std::to_string(m_done) + " flows completed";
    }

    bool WriteTraffic(std::ostream& os) const override
    {
        os << "Nodes " << m_hosts << "\nConnections " << m_flows.size() << "\nTriggers 0\n";
        uint32_t id = 0;
        for (const auto& f : m_flows)
        {
            os << f.first << "->" << f.second << " id " << ++id << " start 0 size " << m_bytes << "\n";
        }
        return true;
    }

  private:
    uint32_t m_hosts;
    Pairs m_flows;
    uint32_t m_bytes;
    size_t m_done = 0;
};

// 32 MiB flows between NICs of different speeds (--fabric=mixed or mixedleaf), alone or sharing a link:
// whether they fill the slowest link on their way while all of them are active, and how they share it.
class MixedSpeeds : public Workload
{
  public:
    // gbps: of the link they share. alone: nothing may be trimmed, as one window fits into one queue.
    MixedSpeeds(std::vector<std::pair<uint32_t, uint32_t>> flows, uint32_t gbps, bool alone = false)
        : m_pairs(std::move(flows)),
          m_gbps(gbps),
          m_alone(alone)
    {
    }

    // null if there is no such case
    static std::unique_ptr<MixedSpeeds> Make(const std::string& name)
    {
        using M = MixedSpeeds;
        return name == "fast-to-slow"  ? std::make_unique<M>(Pairs{{4, 0}}, 400, true)
               : name == "slow-to-fast" ? std::make_unique<M>(Pairs{{0, 4}}, 400, true)
               : name == "fast-to-fast" ? std::make_unique<M>(Pairs{{4, 5}}, 800, true)
               : name == "slow-to-slow" ? std::make_unique<M>(Pairs{{0, 1}}, 400, true)
               : name == "slow-fill-fast" ? std::make_unique<M>(Pairs{{0, 4}, {1, 4}}, 800)
               : name == "both-to-slow" ? std::make_unique<M>(Pairs{{4, 0}, {1, 0}}, 400)
               : name == "both-to-fast" ? std::make_unique<M>(Pairs{{0, 4}, {5, 4}}, 800)
               : name == "slow-incast"  ? std::make_unique<M>(Pairs{{1, 0}, {2, 0}, {3, 0}}, 400)
                                        : nullptr;
    }

    void Start(UetNetwork& net, HostClock& clock) override
    {
        m_net = &net;
        m_arrived.assign(m_pairs.size(), 0);
        for (size_t i = 0; i < m_pairs.size(); ++i)
        {
            // Until the first flow has arrived: what is left of a slow one cannot fill a fast link.
            net.Connect(m_pairs[i].first,
                        m_pairs[i].second,
                        [this, i, &clock](const uint8_t*, uint32_t bytes) {
                            if (m_endPs == 0 && (m_arrived[i] += bytes) == BYTES)
                            {
                                m_endPs = clock.NowPs();
                            }
                        })
                ->Send(BYTES, nullptr, [this] { ++m_done; });
        }
    }

    std::string Verdict() const override
    {
        if (m_done != m_pairs.size())
        {
            return std::to_string(m_done) + " flows completed";
        }
        // Headers take 1.5%, and the first round trip a little.
        const double share = Gbps(std::accumulate(m_arrived.begin(), m_arrived.end(), 0ull)) / m_gbps;
        if (share < 0.95 || share > 1)
        {
            return "filled " + std::to_string(share) + " of the link";
        }
        return m_alone && m_net->GetStats().nacks ? "a flow alone had packets trimmed" : "";
    }

    std::string Note() const override
    {
        std::ostringstream s;
        s << "; Gbps of each flow until one ended";
        for (uint64_t bytes : m_arrived)
        {
            s << " " << Gbps(bytes);
        }
        return s.str();
    }

  private:
    using Pairs = std::vector<std::pair<uint32_t, uint32_t>>;
    static constexpr uint32_t BYTES = 32u << 20;

    double Gbps(uint64_t bytes) const
    {
        return bytes * 8.0 / (m_endPs / 1000.0);
    }

    Pairs m_pairs;
    uint32_t m_gbps;
    bool m_alone;
    UetNetwork* m_net = nullptr;
    std::vector<uint64_t> m_arrived; // bytes
    uint64_t m_endPs = 0;
    size_t m_done = 0;
};

// 64-byte messages across a congested fabric, prioritised or not: how long each takes.
class Control : public Workload
{
  public:
    explicit Control(bool prioritised)
        : m_prioritised(prioritised)
    {
    }

    void Start(UetNetwork& net, HostClock& clock) override
    {
        m_clock = &clock;
        for (uint32_t src = 0; src < 3; ++src)
        {
            // Hosts 0-2 keep the last link to host 7 congested.
            net.Connect(src, 7, [](const uint8_t*, uint32_t) {})->Send(4u << 20, nullptr, nullptr);
        }
        m_conn = net.Connect(3, 7, [this](const uint8_t*, uint32_t) {
            const uint64_t took = m_clock->NowPs() - m_sentPs;
            m_slowest = std::max(m_slowest, took);
            m_total += took;
            if (++m_done < MESSAGES)
            {
                m_clock->ScheduleAtPs(m_clock->NowPs() + 5000000, [this] { Send(); });
            }
        }, m_prioritised);
        Send();
    }

    std::string Verdict() const override
    {
        if (m_done != MESSAGES)
        {
            return std::to_string(m_done) + " messages arrived";
        }
        // Unloaded, a message takes 2.8 us of cable and under 0.1 us of everything else. At each of
        // the three switches it can find one data packet on the wire (0.33 us).
        return m_prioritised && m_slowest > 4000000
                   ? "a prioritised message took " + std::to_string(m_slowest / 1000) + " ns"
                   : "";
    }

    std::string Note() const override
    {
        return "; messages took " + std::to_string(m_total / MESSAGES / 1000) + " ns on average, " +
               std::to_string(m_slowest / 1000) + " at most";
    }

  private:
    static constexpr uint32_t MESSAGES = 60;

    void Send()
    {
        m_sentPs = m_clock->NowPs();
        m_conn->Send(64, nullptr, nullptr);
    }

    bool m_prioritised;
    HostClock* m_clock = nullptr;
    Connection* m_conn = nullptr;
    uint64_t m_sentPs = 0;
    uint64_t m_slowest = 0;
    uint64_t m_total = 0;
    uint32_t m_done = 0;
};

// Every host starts a chain of 20 messages that travels round the ring, each sent when the one
// before it has been acknowledged. Here the outside program decides when htsim sends. One
// connection per message, because htsim_uec cannot chain messages on one connection.
class Ring : public Workload
{
  public:
    void Start(UetNetwork& net, HostClock&) override
    {
        for (uint32_t k = 0; k < STEPS; ++k)
        {
            for (uint32_t h = 0; h < HOSTS; ++h)
            {
                m_conns.push_back(
                    net.Connect(h, (h + 1) % HOSTS, [](const uint8_t*, uint32_t) {}));
            }
        }
        for (uint32_t h = 0; h < HOSTS; ++h)
        {
            Send(0, h);
        }
    }

    std::string Verdict() const override
    {
        return m_done == STEPS * HOSTS ? "" : std::to_string(m_done) + " messages completed";
    }

    bool WriteTraffic(std::ostream& os) const override
    {
        // Trigger n starts flow n + HOSTS, when flow n ends.
        const uint32_t triggers = (STEPS - 1) * HOSTS;
        os << "Nodes " << HOSTS << "\nConnections " << STEPS * HOSTS << "\nTriggers " << triggers
           << "\n";
        for (uint32_t k = 0; k < STEPS; ++k)
        {
            for (uint32_t h = 0; h < HOSTS; ++h)
            {
                os << h << "->" << (h + 1) % HOSTS << " id " << k * HOSTS + h + 1;
                if (k == 0)
                {
                    os << " start 0";
                }
                else
                {
                    os << " trigger " << TriggerInto(k, h);
                }
                os << " size " << BYTES;
                if (k + 1 < STEPS)
                {
                    os << " send_done_trigger " << TriggerInto(k + 1, (h + 1) % HOSTS);
                }
                os << "\n";
            }
        }
        for (uint32_t t = 1; t <= triggers; ++t)
        {
            os << "trigger id " << t << " oneshot\n";
        }
        return true;
    }

  private:
    static constexpr uint32_t HOSTS = 8;
    static constexpr uint32_t STEPS = 20;
    static constexpr uint32_t BYTES = 1u << 20;

    static uint32_t TriggerInto(uint32_t k, uint32_t h)
    {
        return (k - 1) * HOSTS + h + 1;
    }

    void Send(uint32_t k, uint32_t h)
    {
        m_conns[k * HOSTS + h]->Send(BYTES, nullptr, [this, k, h] {
            ++m_done;
            if (k + 1 < STEPS)
            {
                Send(k + 1, (h + 1) % HOSTS);
            }
        });
    }

    std::vector<Connection*> m_conns;
    uint32_t m_done = 0;
};

// Random messages on 48 persistent connections, sent in overlapping bursts, under the runtime's
// limits (receiver credits returned as messages are consumed, and messages in flight). Checks what
// the collective layer depends on: every byte once, in order and intact; completions in order; no
// message started before the limits allowed it.
class Stress : public Workload
{
  public:
    // credits or maxInFlight of 0 leaves that limit off.
    Stress(uint32_t seed, uint32_t credits, uint32_t maxInFlight)
        : m_rng(seed),
          m_credits(credits),
          m_maxInFlight(maxInFlight)
    {
    }

    void Start(UetNetwork& net, HostClock& clock) override
    {
        m_clock = &clock;
        for (uint32_t s = 0; s < 8; ++s)
        {
            for (uint32_t d = 0; d < 8; ++d)
            {
                if (s / 2 == d / 2)
                {
                    continue; // same server
                }
                m_flows.push_back(std::make_unique<Flow>());
                Flow* f = m_flows.back().get();
                f->conn = net.Connect(s, d, [this, f](const uint8_t* p, uint32_t n) {
                    OnBytes(*f, p, n);
                });
                f->conn->SetMaxMessagesInFlight(m_maxInFlight);
                if (m_credits > 0)
                {
                    f->conn->EnableCredits(m_credits);
                }
            }
        }
        for (auto& f : m_flows)
        {
            Post(*f);
        }
    }

    std::string Verdict() const override
    {
        std::string bad = m_error;
        for (const auto& f : m_flows)
        {
            if (bad.empty() && (f->msgs.size() != MSGS || f->consumed != MSGS || f->sent != MSGS ||
                                f->conn->GetOutstanding() != 0))
            {
                bad = "a connection stopped at " + std::to_string(f->consumed) + " messages received, " +
                      std::to_string(f->sent) + " completed, of " + std::to_string(MSGS);
            }
        }
        return bad;
    }

  private:
    static constexpr uint32_t MSGS = 40;

    struct Flow
    {
        Connection* conn;
        std::vector<std::vector<uint8_t>> msgs;
        size_t consumed = 0; // messages wholly received
        size_t offset = 0;   // bytes received of the next one
        size_t sent = 0;     // messages completed at the sender
        size_t granted = 0;  // credits returned
    };

    void Fail(const std::string& what)
    {
        if (m_error.empty())
        {
            m_error = what;
        }
    }

    void Post(Flow& f)
    {
        for (uint32_t burst = 1 + m_rng() % 4; burst > 0 && f.msgs.size() < MSGS; --burst)
        {
            uint32_t bytes = 1 + m_rng() % 400000;
            if (m_rng() % 4 == 0)
            {
                bytes = 1 + m_rng() % 100;
            }
            std::vector<uint8_t> data(bytes);
            for (uint8_t& b : data)
            {
                b = static_cast<uint8_t>(m_rng());
            }
            f.msgs.push_back(std::move(data));
            const size_t index = f.msgs.size() - 1;
            f.conn->Send(
                bytes,
                f.msgs[index].data(),
                [this, &f, index] {
                    if (f.sent++ != index)
                    {
                        Fail("completions out of order");
                    }
                    if (index >= f.consumed)
                    {
                        Fail("a message completed before it was received");
                    }
                    Post(f);
                },
                1);
        }
        if (f.msgs.size() < MSGS)
        {
            // Often at this same instant, otherwise up to 40 packet times (332 ns) away.
            const uint64_t gap = m_rng() % 3 == 0 ? 0 : (m_rng() % 40) * 332000;
            m_clock->ScheduleAtPs(m_clock->NowPs() + gap, [this, &f] { Post(f); });
        }
    }

    void OnBytes(Flow& f, const uint8_t* p, uint32_t n)
    {
        if (f.consumed >= f.msgs.size() || f.offset + n > f.msgs[f.consumed].size() || !p ||
            std::memcmp(p, f.msgs[f.consumed].data() + f.offset, n) != 0)
        {
            Fail("wrong bytes received");
            return;
        }
        if (m_credits > 0 && f.consumed >= m_credits + f.granted)
        {
            Fail("a message started without a credit");
        }
        if (m_maxInFlight > 0 && f.consumed >= f.sent + m_maxInFlight)
        {
            Fail("too many messages in flight");
        }
        f.offset += n;
        if (f.offset == f.msgs[f.consumed].size())
        {
            f.offset = 0;
            ++f.consumed;
            if (m_credits > 0)
            {
                // Late, as a real credit is, so that a message which jumped the gate shows.
                m_clock->ScheduleAtPs(m_clock->NowPs() + 5000000, [&f] {
                    ++f.granted;
                    f.conn->GrantCredits(1);
                });
            }
        }
    }

    HostClock* m_clock = nullptr;
    std::mt19937 m_rng;
    uint32_t m_credits;
    uint32_t m_maxInFlight;
    std::vector<std::unique_ptr<Flow>> m_flows;
    std::string m_error;
};

} // namespace uetcheck

#endif
