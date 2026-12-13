// Workloads that exercise the UET engine (src/uet) without the collective layer, for uet_check.cc.
// They use only the engine's ns-3-free interface.

#ifndef UET_WORKLOADS_H
#define UET_WORKLOADS_H

#include "../src/uet/model/uet-network.h"

#include <cstring>
#include <functional>
#include <memory>
#include <ostream>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace uetcheck
{

using ns3::uet::Connection;
using ns3::uet::HostClock;
using ns3::uet::LeafSpineSpec;
using ns3::uet::UetNetwork;

// The fabric of mini_2gpu_2nic.topo: 8 hosts, 2 leaves, 2 spines, 100 Gbps throughout, 2:1.
inline LeafSpineSpec
Mini2g2n()
{
    LeafSpineSpec t;
    t.hosts = 8;
    t.hostsPerLeaf = 4;
    t.uplinksPerLeaf = 2;
    t.cablesPerSpine = 1;
    t.hostLinkGbps = t.uplinkGbps = 100;
    t.hostLinkDelayNs = t.uplinkDelayNs = 700;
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
};

// Eight 8 MiB flows at once, three of them into host 0, over a 2:1 fabric: heavy trimming.
class Incast : public Workload
{
  public:
    void Start(UetNetwork& net, HostClock&) override
    {
        for (const auto& f : Flows())
        {
            net.Connect(f.first, f.second, [](const uint8_t*, uint32_t) {})
                ->Send(BYTES, nullptr, [this] { ++m_done; });
        }
    }

    std::string Verdict() const override
    {
        return m_done == Flows().size() ? "" : std::to_string(m_done) + " flows completed";
    }

    bool WriteTraffic(std::ostream& os) const override
    {
        os << "Nodes 8\nConnections " << Flows().size() << "\nTriggers 0\n";
        uint32_t id = 0;
        for (const auto& f : Flows())
        {
            os << f.first << "->" << f.second << " id " << ++id << " start 0 size " << BYTES << "\n";
        }
        return true;
    }

  private:
    static constexpr uint32_t BYTES = 8u << 20;

    static std::vector<std::pair<uint32_t, uint32_t>> Flows()
    {
        return {{0, 7}, {1, 5}, {2, 5}, {3, 6}, {4, 0}, {5, 0}, {6, 0}, {7, 1}};
    }

    size_t m_done = 0;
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
