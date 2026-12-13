#ifndef UET_TRANSPORT_H
#define UET_TRANSPORT_H

#include "fabric-connection.h"

#include "ns3/node-container.h"
#include "ns3/uet-fabric.h"

#include <cstdint>
#include <map>
#include <memory>
#include <ostream>
#include <string>

namespace ns3 {

	// The network between the servers as an Ultra Ethernet fabric, simulated by uet-htsim (src/uet).
	// Switches, links, speeds and delays are read off the ns-3 nodes already built, whatever their
	// shape, so both transports run on the same topology. The ns-3 switches then carry nothing.
	//
	// A GPU's links to SwitchNodes are the ports of its NIC: one, or one for each plane of the
	// network. A connection sprays its packets over all of them. An NVSwitchNode between GPUs and
	// SwitchNodes is a NIC that those GPUs share. Its own links to the GPUs are not simulated: they
	// must be no slower than its ports together, and their delay is added to the ports'.
	//
	// Traffic inside a server stays in ns-3: see CollectivesApplication::UsesUet.
	class UetTransport : public SimpleRefCount<UetTransport>{
		public:
			struct Config{
				uint32_t seed = 13;  // of the packet spraying; htsim_uec's default
				std::string logPath; // htsim's own log; "" for none
			};

			// Stops the run, saying why, if the network cannot be simulated: every GPU in `gpus` needs
			// one NIC, all NICs the same number of ports, and all ports one speed.
			UetTransport(const NodeContainer& gpus, const Config& config);

			// A connection from one GPU to another, sending at most `maxMsgsInFlight` messages at
			// once. `onBytes` gets the stream at the receiver, in order. `prioritised`: the switches
			// forward its messages ahead of data. Stops the run if no path joins the two.
			Ptr<FabricConnection> Connect(Ptr<Node> src, Ptr<Node> dst, uint32_t maxMsgsInFlight,
				uet::Connection::BytesCallback onBytes, bool prioritised = false);

			uet::TransportStats GetStats() const { return m_net->GetStats(); }
			void PrintReport(std::ostream& os) const;

		private:
			uet::FabricSpec ReadTopology(const NodeContainer& gpus);

			std::map<uint32_t, uint32_t> m_nicOf; // GPU node id -> its NIC's host number in m_spec
			uet::FabricSpec m_spec;
			UetSimulatorClock m_clock;
			std::unique_ptr<uet::UetNetwork> m_net;
			uint32_t m_connections = 0;
	};

	// A FabricConnection over UET. Packets are sprayed over every path and paced by UET's congestion
	// control, so a message's flow id and rate have no meaning here and are ignored.
	class UetConnection : public FabricConnection{
		public:
			explicit UetConnection(uet::Connection* conn); // owned by the network, which outlives this

			void Send(const FabricMessage& msg, bool deferWake) override;
			void EnableCredits(uint32_t initial) override;
			void GrantCredits(uint32_t n) override;
			void Close() override;

		private:
			uet::Connection* m_conn;
	};

} // namespace ns3

#endif /* UET_TRANSPORT_H */
