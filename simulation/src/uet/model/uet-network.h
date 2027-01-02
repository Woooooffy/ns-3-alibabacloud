#ifndef UET_NETWORK_H
#define UET_NETWORK_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
 * Ultra Ethernet Transport (UET) fabric, simulated by the UEC's own uet-htsim
 * (third_party/uet-htsim, with three fixes: see README.md).
 *
 * htsim has its own event list and picosecond clock. UetNetwork slaves both to a host simulator
 * through HostClock: it asks to be woken at htsim's next event time, runs htsim up to the host's
 * current time, and only then, with htsim idle, hands results to the caller. Neither simulator
 * ever calls into the other from inside an event.
 *
 * What is modelled is UET's unordered reliable delivery (RUD) with message sequence numbers, as a
 * *CCL network plugin uses it (UE spec 1.1, 3.4.10.1): packets are sprayed over many paths, placed
 * in any order and selectively retransmitted, while the plugin and proxy above consume messages in
 * posting order. So arrivals and completions are released here in posting order, per connection.
 * The hold-back happens after the transport has taken and acknowledged the packet, so it changes
 * nothing inside the network.
 *
 * This header and uet-network.cc know nothing of ns-3 (see uet-fabric.h for the binding), and this
 * header exposes nothing of htsim, whose headers declare global names such as Packet and Switch.
 */
namespace ns3
{
namespace uet
{

/** The host simulator, as the engine needs it. Times are absolute, in picoseconds. */
class HostClock
{
  public:
    virtual ~HostClock() = default;
    virtual uint64_t NowPs() const = 0;
    /**
     * Run fn at the first instant the host can represent that is not before ps. Must never run fn
     * from inside this call.
     */
    virtual void ScheduleAtPs(uint64_t ps, std::function<void()> fn) = 0;
};

/**
 * The network between the NICs: hosts, switches and the cables between them, in any shape. Nodes are
 * numbered hosts first, then switches. Packets take every shortest path.
 */
struct FabricSpec
{
    /** One cable: the same speed and delay both ways. Parallel cables are listed one by one. */
    struct Link
    {
        uint32_t a;
        uint32_t b;
        uint64_t bps;
        uint64_t delayPs;
    };

    /**
     * NICs, all with the same number of ports: one link is one port. NICs may differ in speed, the
     * ports of one NIC may not. Several ports are for a network of
     * several planes, with a port on each. A connection then sprays its packets over all of them
     * (UE spec 1.1, 3.6.16.6.1), so every plane must join its two ends.
     */
    uint32_t hosts = 0;
    uint32_t switches = 0;
    std::vector<Link> links;

    /** Why this cannot be simulated, or "" if it can. */
    std::string Check() const;
};

/** Totals over every connection, from htsim's own per-connection counters. */
struct TransportStats
{
    uint64_t newPackets = 0;
    uint64_t retransmits = 0;
    uint64_t nacks = 0; //!< received by senders, one per trimmed packet
    uint64_t acks = 0;
    uint64_t ecnMarked = 0;   //!< data packets that arrived marked
    uint64_t outOfOrder = 0;  //!< data packets that arrived ahead of a missing one
    uint64_t duplicates = 0;  //!< data packets that arrived twice
};

/**
 * One persistent, one-way connection. Messages are sent in posting order and may be posted at any
 * time, including from the callbacks.
 */
class Connection
{
  public:
    /**
     * The next bytes of this connection's stream have arrived. data is null when the message was
     * sent without a payload. A call never spans two messages.
     */
    using BytesCallback = std::function<void(const uint8_t* data, uint32_t bytes)>;
    /** Every packet of the message, and of all messages before it, has been acknowledged. */
    using SentCallback = std::function<void()>;

    virtual ~Connection() = default;

    /**
     * Post a message of bytes > 0. data, if not null, is read as each packet first leaves the NIC
     * and must stay valid until then.
     *
     * \param credits how many receiver credits the message takes, if EnableCredits was called.
     */
    virtual void Send(uint32_t bytes,
                      const uint8_t* data,
                      SentCallback onSent,
                      uint32_t credits = 0) = 0;

    /** At most n messages sent and not yet completed at once; 0 (the default) is no limit. */
    virtual void SetMaxMessagesInFlight(uint32_t n) = 0;
    /** From now on a message starts only once the credits granted cover it and all before it. */
    virtual void EnableCredits(uint32_t initial) = 0;
    virtual void GrantCredits(uint32_t n) = 0;

    /** Messages posted whose SentCallback has not run yet. */
    virtual size_t GetOutstanding() const = 0;
};

/**
 * The fabric. htsim keeps its event list and parameters in static variables, so only one instance
 * may ever be created in a process.
 */
class UetNetwork
{
  public:
    struct Config
    {
        FabricSpec fabric;
        uint32_t seed = 13;         //!< htsim_uec's default
        uint32_t packetBytes = 4150; //!< htsim_uec's default, 64-byte header included
        uint32_t paths = 64;        //!< htsim_uec's default
        /** htsim's own output (parameters, flow starts and finishes) goes here; "" discards it. */
        std::string logPath;
    };

    /** Throws std::invalid_argument if fabric.Check() fails. clock must outlive this. */
    UetNetwork(const Config& config, HostClock& clock);
    ~UetNetwork();
    UetNetwork(const UetNetwork&) = delete;
    UetNetwork& operator=(const UetNetwork&) = delete;

    /**
     * Open a connection between two different hosts. It lives as long as the network. Throws
     * std::invalid_argument if no path joins them, on every plane.
     *
     * \param prioritised switches forward its messages ahead of all others' data, in the class ACKs
     *        use, and never trim them. For small control messages. The host's NIC still gives it its
     *        turn like any other connection: that is decided inside the transport.
     */
    Connection* Connect(uint32_t srcHost,
                        uint32_t dstHost,
                        Connection::BytesCallback onBytes,
                        bool prioritised = false);

    TransportStats GetStats() const;
    /** The round-trip time congestion control is set up with: that of the longest path, unloaded. */
    uint64_t GetBaseRttPs() const;
    /**
     * How many switches choose between equally short links that differ in speed or delay. UET's
     * congestion control assumes there are none (UE spec 1.1, 3.6.16).
     */
    uint32_t CountUnequalChoices() const;
    /** htsim events run so far. */
    uint64_t GetEventCount() const;

    class Impl; //!< defined in uet-network.cc, where htsim is visible

  private:
    std::unique_ptr<Impl> m_impl;
};

} // namespace uet
} // namespace ns3

#endif /* UET_NETWORK_H */
