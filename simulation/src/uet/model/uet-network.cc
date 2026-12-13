// The only file that includes uet-htsim. It includes nothing of ns-3: htsim's headers say
// `using namespace std` and declare Packet, Queue and Switch globally.
#include "uet-network.h"

#include "eventlist.h"
#include "fat_tree_switch.h"
#include "fat_tree_topology.h"
#include "network.h"
#include "uec.h"
#include "uec_mp.h"
#include "uec_pdcses.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>

#ifdef NDEBUG
#error "uet-htsim relies on assert(); build this target without NDEBUG."
#endif

// EventList can run its next event but not say when it is due, which is what a host simulator must
// know. Naming a private member in an explicit instantiation is legal C++, so this reads the list
// without changing uet-htsim. It is the only place that reaches past htsim's public interface.
using PendingSources = std::multimap<simtime_picosec, EventSource*>;
PendingSources& GetPendingSources();

template <PendingSources* P>
struct PendingSourcesAccess
{
    friend PendingSources& GetPendingSources()
    {
        return *P;
    }
};

template struct PendingSourcesAccess<&EventList::_pendingsources>;

namespace ns3
{
namespace uet
{

// ---------------------------------------------------------------------------------------------
// LeafSpineSpec
// ---------------------------------------------------------------------------------------------

// The loader reports these by calling exit(1) or assert, so they are checked here first.
std::string
LeafSpineSpec::Check() const
{
    std::ostringstream why;
    if (hosts == 0 || hostsPerLeaf == 0 || uplinksPerLeaf == 0 || cablesPerSpine == 0)
    {
        why << "a host, port or cable count is zero";
    }
    else if (hostLinkGbps == 0 || uplinkGbps == 0 || hostLinkDelayNs == 0 || uplinkDelayNs == 0)
    {
        why << "a link speed (whole Gbps) or delay (whole ns) is zero";
    }
    else if (hosts % hostsPerLeaf != 0)
    {
        why << hosts << " hosts do not fill leaves of " << hostsPerLeaf;
    }
    else if (hosts == hostsPerLeaf)
    {
        why << "there is only one leaf, so no spine tier";
    }
    else if (uplinksPerLeaf % cablesPerSpine != 0)
    {
        why << uplinksPerLeaf << " uplinks per leaf do not split into bundles of " << cablesPerSpine;
    }
    else if (hostLinkGbps != uplinkGbps)
    {
        why << "uplinks run at " << uplinkGbps << " Gbps and host links at " << hostLinkGbps
            << " Gbps; htsim's loader needs them equal";
    }
    else if (hostsPerLeaf % uplinksPerLeaf != 0)
    {
        why << hostsPerLeaf << " host ports over " << uplinksPerLeaf
            << " uplinks is not a whole oversubscription ratio";
    }
    return why.str();
}

std::string
LeafSpineSpec::ToHtsim() const
{
    const uint32_t leaves = hosts / hostsPerLeaf;
    std::ostringstream s;
    s << "Nodes " << hosts << "\nTiers 2\nPodsize " << hosts << "\n\nTier 0\nDownlink_speed_Gbps "
      << hostLinkGbps << "\nRadix_Down " << hostsPerLeaf << "\nRadix_Up " << uplinksPerLeaf
      << "\nOversubscribed " << hostsPerLeaf / uplinksPerLeaf << "\nDownlink_Latency_ns "
      << hostLinkDelayNs << "\n\nTier 1\nDownlink_speed_Gbps " << uplinkGbps << "\nRadix_Down "
      << leaves * cablesPerSpine << "\nBundle " << cablesPerSpine << "\nDownlink_Latency_ns "
      << uplinkDelayNs << "\n";
    return s.str();
}

// ---------------------------------------------------------------------------------------------
// HtsimState
// ---------------------------------------------------------------------------------------------

// Held whenever htsim code runs. htsim draws from the C library's random() and prints to cout, both
// of which the host program shares: without this, unrelated use of rand() would change which paths
// packets take, and every flow start and finish would land in the program's output.
class HtsimState
{
  public:
    explicit HtsimState(uint32_t seed, const std::string& logPath)
    {
        // 128 bytes selects the generator srandom() seeds by default, so htsim draws the same
        // numbers as htsim_uec -seed <seed>.
        char* host = initstate(seed, m_random, sizeof(m_random));
        // htsim also draws from rand(). In glibc that is the same generator, so it is isolated
        // too; elsewhere (macOS) it is a separate one that cannot be saved, only seeded.
        srand(seed);
        setstate(host);
        if (!logPath.empty())
        {
            m_log.open(logPath);
            if (!m_log)
            {
                throw std::invalid_argument("cannot write the uet-htsim log " + logPath);
            }
        }
    }

    class Scope
    {
      public:
        explicit Scope(HtsimState& s)
            : m_hostRandom(setstate(s.m_random)),
              m_hostCout(std::cout.rdbuf())
        {
            if (s.m_log.is_open())
            {
                std::cout.rdbuf(s.m_log.rdbuf());
            }
            else
            {
                std::cout.rdbuf(&s.m_null);
            }
        }

        ~Scope()
        {
            std::cout.rdbuf(m_hostCout);
            setstate(m_hostRandom);
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

      private:
        char* m_hostRandom;
        std::streambuf* m_hostCout;
    };

  private:
    struct NullBuffer : std::streambuf
    {
        int overflow(int c) override
        {
            return traits_type::not_eof(c);
        }

        std::streamsize xsputn(const char*, std::streamsize n) override
        {
            return n;
        }
    };

    alignas(int32_t) char m_random[128];
    std::ofstream m_log;
    NullBuffer m_null;
};

// ---------------------------------------------------------------------------------------------
// UetNetwork::Impl and its connections
// ---------------------------------------------------------------------------------------------

class UetNetwork::Impl
{
  public:
    class Conn;

    Impl(const Config& config, HostClock& clock);

    Connection* Connect(uint32_t src, uint32_t dst, Connection::BytesCallback onBytes);

    // What htsim events leave behind for the host, kept in the order it happened.
    struct Notice
    {
        Conn* conn;
        uint32_t bytes; // 0: the connection's oldest message has completed
        std::vector<uint8_t> data;
    };

    HtsimState m_state;
    HostClock& m_clock;
    EventList& m_events;
    simtime_picosec m_rtt = 0;
    linkspeed_bps m_linkspeed = 0;
    uint32_t m_paths;
    std::unique_ptr<FatTreeTopologyCfg> m_cfg;
    std::unique_ptr<FatTreeTopology> m_topo;
    std::vector<std::unique_ptr<UecNIC>> m_nics;
    std::vector<std::unique_ptr<Conn>> m_conns;
    std::deque<Notice> m_notices;
    uint64_t m_eventCount = 0;

    // Run every htsim event due by the host's current time.
    void CatchUp();
    // Make sure the host wakes us for htsim's next event, or at once if notices are waiting.
    void Arm();

  private:
    void Configure(const Config& config);
    Route* RouteToLeaf(uint32_t host);
    void Wake();

    static constexpr uint64_t NOT_ARMED = std::numeric_limits<uint64_t>::max();
    uint64_t m_armedPs = NOT_ARMED;
};

// The official message layer, watched through its own virtual functions: getNextPacket sees each
// new packet leave and addRecvd sees each data packet arrive, duplicates included. Everything is
// passed to the base class first and unchanged, so the transport behaves as it would without us.
class TrackedPdc : public UecPdcSes, public UecMsg::StatusCallback
{
  public:
    TrackedPdc(UetNetwork::Impl& net, UecSrc* src, UetNetwork::Impl::Conn& owner)
        : UecPdcSes(src, net.m_events, UecSrc::_mss, UecSrc::_hdr_size, ""),
          m_net(net),
          m_owner(owner)
    {
    }

    mem_b getNextPacket(UecDataPacket::seq_t seq) override;
    void addRecvd(UecDataPacket::seq_t seq) override;
    void msg_status_changed(UecPdcSes&, UecMsg::msgid_t id, UecMsg::MsgStatus) override;

  private:
    // Packets sent and not yet released to the receiver, in sequence order, which is also the
    // order of their bytes in the connection's stream.
    struct Pkt
    {
        uint32_t bytes;
        bool arrived;
        std::vector<uint8_t> data;
    };

    UetNetwork::Impl& m_net;
    UetNetwork::Impl::Conn& m_owner;
    std::map<UecDataPacket::seq_t, Pkt> m_pkts;
};

class UetNetwork::Impl::Conn : public Connection
{
  public:
    Conn(Impl& net, uint32_t src, uint32_t dst, flowid_t flow, BytesCallback onBytes);

    void Send(uint32_t bytes, const uint8_t* data, SentCallback onSent, uint32_t credits) override;

    void SetMaxMessagesInFlight(uint32_t n) override
    {
        m_maxInFlight = n;
        Start();
    }

    void EnableCredits(uint32_t initial) override
    {
        m_creditGated = true;
        GrantCredits(initial);
    }

    void GrantCredits(uint32_t n) override
    {
        m_creditsGranted += n;
        Start();
    }

    size_t GetOutstanding() const override
    {
        return m_msgs.size();
    }

    // The bytes of the next packet of the message being sent; called as it leaves.
    std::vector<uint8_t> TakePayload(uint32_t bytes);
    void OnAcked(UecMsg::msgid_t id);
    // Host side of OnAcked: retire the oldest message.
    void Complete();

    BytesCallback m_onBytes;
    std::unique_ptr<UecSrc> m_src;
    std::unique_ptr<UecSink> m_sink;

  private:
    struct Msg
    {
        uint32_t bytes;
        const uint8_t* data;
        SentCallback onSent;
        uint64_t creditSeq; // may start once this many credits have been granted in all
        uint32_t sent = 0;
        bool acked = false;
    };

    // Hand htsim every message that may start now.
    void Start();

    Impl& m_net;
    std::unique_ptr<TrackedPdc> m_pdc;
    // Posted and not completed, oldest first: [0, m_reported) acknowledged and reported to the
    // host, [.., m_started) given to htsim, the rest waiting for credits or the in-flight limit.
    std::deque<Msg> m_msgs;
    size_t m_reported = 0;
    size_t m_started = 0;
    size_t m_sending = 0; // the message htsim is cutting packets from
    UecMsg::msgid_t m_firstId = 1; // htsim's id of m_msgs[0]; it numbers from 1
    uint32_t m_maxInFlight = 0;
    bool m_creditGated = false;
    uint64_t m_creditsGranted = 0;
    uint64_t m_creditsPosted = 0;
};

mem_b
TrackedPdc::getNextPacket(UecDataPacket::seq_t seq)
{
    const mem_b wire = UecPdcSes::getNextPacket(seq);
    if (wire > 0)
    {
        const uint32_t bytes = wire - UecSrc::_hdr_size;
        m_pkts.emplace_hint(m_pkts.end(), seq, Pkt{bytes, false, m_owner.TakePayload(bytes)});
    }
    return wire;
}

void
TrackedPdc::addRecvd(UecDataPacket::seq_t seq)
{
    UecPdcSes::addRecvd(seq);
    auto it = m_pkts.find(seq);
    if (it == m_pkts.end())
    {
        return; // a duplicate of a packet already released
    }
    it->second.arrived = true;
    for (it = m_pkts.begin(); it != m_pkts.end() && it->second.arrived; it = m_pkts.erase(it))
    {
        m_net.m_notices.push_back({&m_owner, it->second.bytes, std::move(it->second.data)});
    }
}

void
TrackedPdc::msg_status_changed(UecPdcSes&, UecMsg::msgid_t id, UecMsg::MsgStatus)
{
    m_owner.OnAcked(id);
}

UetNetwork::Impl::Conn::Conn(Impl& net,
                             uint32_t src,
                             uint32_t dst,
                             flowid_t flow,
                             BytesCallback onBytes)
    : m_onBytes(std::move(onBytes)),
      m_net(net)
{
    // The order below is htsim_uec's (main_uec.cpp), which fixes the order of its random draws.
    m_src = std::make_unique<UecSrc>(nullptr,
                                     net.m_events,
                                     std::make_unique<UecMpMixed>(net.m_paths, false),
                                     *net.m_nics[src],
                                     1);
    m_src->setFlowId(flow);
    m_pdc = std::make_unique<TrackedPdc>(net, m_src.get(), *this);
    // Sender-based congestion control only: the pull pacer each sink gets here stays idle.
    m_sink = std::make_unique<UecSink>(nullptr,
                                       net.m_linkspeed,
                                       1.1,
                                       UecBasePacket::unquantize(UecSink::_credit_per_pull),
                                       net.m_events,
                                       *net.m_nics[dst],
                                       1);
    m_sink->setFlowId(flow);
    m_src->initNscc(0, net.m_rtt);
    m_src->setDst(dst);
    m_src->setName("Uec_" + std::to_string(src) + "_" + std::to_string(dst));
    m_sink->setSrc(src);
    m_src->connectPort(0, *net.RouteToLeaf(src), *net.RouteToLeaf(dst), *m_sink, TRIGGER_START);
    auto leafOf = [&](uint32_t host) {
        return net.m_topo->switches_lp[net.m_cfg->HOST_POD_SWITCH(host)];
    };
    leafOf(src)->addHostPort(src, flow, m_src->getPort(0));
    leafOf(dst)->addHostPort(dst, flow, m_sink->getPort(0));
}

void
UetNetwork::Impl::Conn::Send(uint32_t bytes,
                             const uint8_t* data,
                             SentCallback onSent,
                             uint32_t credits)
{
    if (bytes == 0)
    {
        throw std::invalid_argument("a UET message needs at least one byte: nothing would be sent, "
                                    "so nothing would complete");
    }
    m_creditsPosted += credits;
    m_msgs.push_back({bytes, data, std::move(onSent), m_creditsPosted});
    Start();
}

void
UetNetwork::Impl::Conn::Start()
{
    auto mayStart = [this] {
        return m_started < m_msgs.size() && (m_maxInFlight == 0 || m_started < m_maxInFlight) &&
               (!m_creditGated || m_msgs[m_started].creditSeq <= m_creditsGranted);
    };
    if (!mayStart())
    {
        return;
    }
    {
        HtsimState::Scope scope(m_net.m_state);
        // Bring htsim to the present first. UecPdcSes asserts if an ack empties the connection
        // while a message is queued but not yet due, so nothing older may be left to run between
        // queueing a message and its start event.
        m_net.CatchUp();
        const uint64_t now = m_net.m_clock.NowPs();
        while (mayStart())
        {
            UecMsg* msg = m_pdc->enque(m_msgs[m_started].bytes, now, true);
            assert(msg->msg_id() == m_firstId + m_started);
            msg->setStatusCallback(UecMsg::Finished, m_pdc.get());
            ++m_started;
        }
    }
    m_net.Arm();
}

std::vector<uint8_t>
UetNetwork::Impl::Conn::TakePayload(uint32_t bytes)
{
    Msg* msg = &m_msgs.at(m_sending);
    if (msg->sent == msg->bytes)
    {
        msg = &m_msgs.at(++m_sending);
    }
    assert(msg->sent + bytes <= msg->bytes);
    std::vector<uint8_t> payload;
    if (msg->data)
    {
        payload.assign(msg->data + msg->sent, msg->data + msg->sent + bytes);
    }
    msg->sent += bytes;
    return payload;
}

void
UetNetwork::Impl::Conn::OnAcked(UecMsg::msgid_t id)
{
    m_msgs.at(id - m_firstId).acked = true;
    while (m_reported < m_msgs.size() && m_msgs[m_reported].acked)
    {
        ++m_reported;
        m_net.m_notices.push_back({this, 0, {}});
    }
}

void
UetNetwork::Impl::Conn::Complete()
{
    SentCallback onSent = std::move(m_msgs.front().onSent);
    m_msgs.pop_front();
    ++m_firstId;
    --m_reported;
    --m_started;
    // m_sending stays on a finished message until the next packet is cut, so it can be the one
    // retired here; the next packet then comes from the new front.
    if (m_sending > 0)
    {
        --m_sending;
    }
    Start();
    if (onSent)
    {
        onSent();
    }
}

UetNetwork::Impl::Impl(const Config& config, HostClock& clock)
    : m_state(config.seed, config.logPath),
      m_clock(clock),
      m_events(EventList::getTheEventList()),
      m_paths(config.paths)
{
    HtsimState::Scope scope(m_state);
    Configure(config);
}

// What main() of htsim_uec does between parsing its options and creating connections, at its
// defaults plus -sender_cc_only. The formulas are copied from main_uec.cpp because it has no
// function to call; scratch/uet_check.sh compares the result with htsim_uec itself.
void
UetNetwork::Impl::Configure(const Config& config)
{
    Packet::set_packet_size(config.packetBytes);
    UecSrc::_mtu = Packet::data_packet_size();
    UecSrc::_mss = UecSrc::_mtu - UecSrc::_hdr_size;

    FatTreeSwitch::set_strategy(FatTreeSwitch::ECMP);
    FatTreeSwitch::_ar_sticky = FatTreeSwitch::PER_PACKET;
    FatTreeSwitch::_sticky_delta = timeFromUs(10.0f);
    FatTreeSwitch::_ecn_threshold_fraction = 0.5;
    FatTreeSwitch::_disable_trim = false;
    FatTreeSwitch::_trim_size = 64;

    // -sender_cc_only. Without it htsim_uec also turns on receiver-side control when the fabric is
    // oversubscribed.
    UecSrc::_sender_based_cc = true;
    UecSrc::_receiver_based_cc = false;
    UecSink::_oversubscribed_cc = false;

    m_events.setEndtime(0); // none: the host decides when the simulation is over

    std::istringstream topology(config.topology.ToHtsim());
    m_cfg = std::make_unique<FatTreeTopologyCfg>(topology, 0, COMPOSITE, FAIR_PRIO);
    m_linkspeed = speedFromGbps(config.topology.hostLinkGbps);

    // calculate_rtt, calculate_bdp_pkt
    m_rtt = 2 * m_cfg->get_diameter_latency() +
            (Packet::data_packet_size() * 8 / speedAsGbps(m_linkspeed) * m_cfg->get_diameter() *
             1000) +
            (UecBasePacket::get_ack_size() * 8 / speedAsGbps(m_linkspeed) * m_cfg->get_diameter() *
             1000);
    const uint32_t bdpPkts =
        ceil((timeAsSec(m_rtt) * (m_linkspeed / 8)) / (double)Packet::data_packet_size());

    const mem_b queue = memFromPkt(bdpPkts); // one bandwidth-delay product, the trimming default
    m_cfg->set_queue_sizes(queue);
    UecSrc::_min_rto = timeFromUs(15 + queue * 6.0 * 8 * 1000000 / m_linkspeed);
    m_cfg->set_ecn_parameters(true,
                              true,
                              memFromPkt(ceil(bdpPkts * 0.2)),
                              memFromPkt(ceil(bdpPkts * 0.8)));

    m_topo = std::make_unique<FatTreeTopology>(m_cfg.get(), nullptr, &m_events, nullptr);
    UecSrc::initNsccParams(m_rtt, m_linkspeed, 0, -1, true);
    for (uint32_t h = 0; h < m_cfg->no_of_nodes(); ++h)
    {
        m_nics.push_back(std::make_unique<UecNIC>(h, m_events, m_linkspeed, 1));
    }
}

Route*
UetNetwork::Impl::RouteToLeaf(uint32_t host)
{
    const uint32_t leaf = m_cfg->HOST_POD_SWITCH(host);
    BaseQueue* queue = m_topo->queues_ns_nlp[host][leaf][0];
    auto* route = new Route(); // held by htsim for the life of the connection
    route->push_back(queue);
    route->push_back(m_topo->pipes_ns_nlp[host][leaf][0]);
    route->push_back(queue->getRemoteEndpoint());
    return route;
}

Connection*
UetNetwork::Impl::Connect(uint32_t src, uint32_t dst, Connection::BytesCallback onBytes)
{
    if (src == dst || src >= m_nics.size() || dst >= m_nics.size())
    {
        throw std::invalid_argument("no UET connection from host " + std::to_string(src) + " to " +
                                    std::to_string(dst) + " in a fabric of " +
                                    std::to_string(m_nics.size()) + " hosts");
    }
    HtsimState::Scope scope(m_state);
    const flowid_t flow = m_conns.size() + 1;
    m_conns.push_back(std::make_unique<Conn>(*this, src, dst, flow, std::move(onBytes)));
    return m_conns.back().get();
}

void
UetNetwork::Impl::CatchUp()
{
    const PendingSources& pending = GetPendingSources();
    const uint64_t now = m_clock.NowPs();
    while (!pending.empty() && pending.begin()->first <= now)
    {
        m_events.doNextEvent();
        ++m_eventCount;
    }
}

void
UetNetwork::Impl::Arm()
{
    const PendingSources& pending = GetPendingSources();
    uint64_t next;
    if (!m_notices.empty())
    {
        next = m_clock.NowPs();
    }
    else if (!pending.empty())
    {
        next = std::max<uint64_t>(m_clock.NowPs(), pending.begin()->first);
    }
    else
    {
        return;
    }
    if (next >= m_armedPs)
    {
        return; // already due to wake by then
    }
    m_armedPs = next;
    // A wake-up overtaken by an earlier one finds m_armedPs changed and does nothing.
    m_clock.ScheduleAtPs(next, [this, next] {
        if (m_armedPs == next)
        {
            m_armedPs = NOT_ARMED;
            Wake();
        }
    });
}

void
UetNetwork::Impl::Wake()
{
    {
        HtsimState::Scope scope(m_state);
        CatchUp();
    }
    // htsim is idle from here on, so callbacks may post messages freely; any notices that causes
    // join the end of the queue.
    while (!m_notices.empty())
    {
        Notice n = std::move(m_notices.front());
        m_notices.pop_front();
        if (n.bytes > 0)
        {
            n.conn->m_onBytes(n.data.empty() ? nullptr : n.data.data(), n.bytes);
        }
        else
        {
            n.conn->Complete();
        }
    }
    Arm();
}

// ---------------------------------------------------------------------------------------------
// UetNetwork
// ---------------------------------------------------------------------------------------------

UetNetwork::UetNetwork(const Config& config, HostClock& clock)
{
    static bool s_created = false;
    if (s_created)
    {
        throw std::logic_error("uet-htsim keeps its state in static variables, so a process can "
                               "hold only one UetNetwork");
    }
    const std::string why = config.topology.Check();
    if (!why.empty())
    {
        throw std::invalid_argument("uet-htsim cannot build this fabric: " + why);
    }
    s_created = true;
    m_impl = std::make_unique<Impl>(config, clock);
}

UetNetwork::~UetNetwork() = default;

Connection*
UetNetwork::Connect(uint32_t srcHost, uint32_t dstHost, Connection::BytesCallback onBytes)
{
    return m_impl->Connect(srcHost, dstHost, std::move(onBytes));
}

TransportStats
UetNetwork::GetStats() const
{
    TransportStats t;
    for (const auto& c : m_impl->m_conns)
    {
        const UecSrc::Stats& tx = c->m_src->stats();
        const UecSink::Stats& rx = c->m_sink->stats();
        t.newPackets += tx.new_pkts_sent;
        t.retransmits += tx.rtx_pkts_sent;
        t.nacks += tx.nacks_received;
        t.acks += tx.acks_received;
        t.ecnMarked += rx.ecn_received;
        t.outOfOrder += rx.out_of_order;
        t.duplicates += rx.duplicates;
    }
    return t;
}

uint64_t
UetNetwork::GetEventCount() const
{
    return m_impl->m_eventCount;
}

} // namespace uet
} // namespace ns3
