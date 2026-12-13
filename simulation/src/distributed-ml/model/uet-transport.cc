#include "uet-transport.h"

#include "ns3/log.h"
#include "ns3/nvswitch-node.h"
#include "ns3/qbb-channel.h"
#include "ns3/qbb-net-device.h"
#include "ns3/switch-node.h"

#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ns3 {

	NS_LOG_COMPONENT_DEFINE("UetTransport");

	namespace {

		// One end of a link, seen from the node it belongs to.
		struct LinkEnd{
			Ptr<Node> to;
			uint32_t channel; // the same from both ends
			uint64_t bps;
			uint64_t delayPs;
		};

		std::vector<LinkEnd> LinksOf(Ptr<Node> node){
			std::vector<LinkEnd> links;
			for (uint32_t i = 0; i < node->GetNDevices(); ++i){
				Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(node->GetDevice(i));
				Ptr<QbbChannel> ch = dev ? DynamicCast<QbbChannel>(dev->GetChannel()) : nullptr;
				if (!ch) continue;
				links.push_back({ch->GetDevice(ch->GetDevice(0) == dev ? 1 : 0)->GetNode(), ch->GetId(),
					dev->GetDataRate().GetBitRate(), static_cast<uint64_t>(ch->GetDelay().GetPicoSeconds())});
			}
			return links;
		}

		std::vector<LinkEnd> LinksToSwitches(Ptr<Node> node){
			std::vector<LinkEnd> links;
			for (const LinkEnd& l : LinksOf(node))
				if (DynamicCast<SwitchNode>(l.to)) links.push_back(l);
			return links;
		}

	} // namespace

	UetTransport::UetTransport(const NodeContainer& gpus, const Config& config): m_spec(ReadTopology(gpus)){
		const std::string why = m_spec.Check();
		if (!why.empty()) NS_FATAL_ERROR("UET: this network cannot be simulated: " << why << ".");
		uet::UetNetwork::Config c;
		c.fabric = m_spec;
		c.seed = config.seed;
		c.logPath = config.logPath;
		m_net = std::make_unique<uet::UetNetwork>(c, m_clock);
		if (const uint32_t n = m_net->CountUnequalChoices()){
			NS_LOG_UNCOND("UET: " << n << " switch(es) spread traffic over links of different speed or delay. UET's"
				" congestion control is designed for equal paths (UE spec 1.1, 3.6.16), so expect it to do poorly here.");
		}
	}

	uet::FabricSpec UetTransport::ReadTopology(const NodeContainer& gpus){
		struct NetworkPort{
			LinkEnd link;       // into the network
			uint64_t legPs = 0; // from the GPU to the NIC, if that is a node of its own
		};
		std::vector<NetworkPort> ports;
		std::map<uint32_t, uint32_t> portOfNic; // NIC node id -> port
		for (uint32_t g = 0; g < gpus.GetN(); ++g){
			Ptr<Node> gpu = gpus.Get(g);
			std::set<uint32_t> mine;
			for (const LinkEnd& l : LinksOf(gpu)){
				if (DynamicCast<SwitchNode>(l.to)){
					mine.insert(static_cast<uint32_t>(ports.size()));
					ports.push_back({l, 0});
					continue;
				}
				if (!DynamicCast<NVSwitchNode>(l.to)) continue;
				const std::vector<LinkEnd> up = LinksToSwitches(l.to);
				if (up.empty()) continue; // an NVSwitch, not a NIC
				if (up.size() > 1){
					NS_FATAL_ERROR("UET: node " << l.to->GetId() << ", the NIC of GPU " << gpu->GetId() << ", has " << up.size()
						<< " links into the network. Only one is supported.");
				}
				if (l.bps < up[0].bps){
					NS_FATAL_ERROR("UET: GPU " << gpu->GetId() << " reaches its NIC (node " << l.to->GetId() << ") at " << l.bps / 1e9
						<< " Gbps, slower than the NIC's port at " << up[0].bps / 1e9 << " Gbps. That link is not simulated over"
						" UET, so the run would be too fast.");
				}
				auto known = portOfNic.find(l.to->GetId());
				if (known == portOfNic.end()){
					known = portOfNic.emplace(l.to->GetId(), static_cast<uint32_t>(ports.size())).first;
					ports.push_back({up[0], l.delayPs});
				}
				mine.insert(known->second);
			}
			if (mine.size() != 1){
				NS_FATAL_ERROR("UET: GPU " << gpu->GetId() << " has " << mine.size() << " ports into the network. Each GPU needs"
					" exactly one: several network planes are not supported yet.");
			}
			m_portOf[gpu->GetId()] = *mine.begin();
		}

		// Number the switches tier by tier, outwards from the ports.
		uet::FabricSpec spec;
		spec.hosts = static_cast<uint32_t>(ports.size());
		std::map<uint32_t, uint32_t> number; // switch node id -> node number in spec
		std::vector<Ptr<Node>> order;
		auto add = [&](Ptr<Node> sw){
			if (number.emplace(sw->GetId(), spec.hosts + static_cast<uint32_t>(order.size())).second) order.push_back(sw);
		};
		for (uint32_t p = 0; p < ports.size(); ++p){
			add(ports[p].link.to);
			spec.links.push_back({p, number.at(ports[p].link.to->GetId()), ports[p].link.bps, ports[p].link.delayPs + ports[p].legPs});
		}
		std::set<uint32_t> done; // channels between switches, each met from both ends
		for (size_t i = 0; i < order.size(); ++i){
			for (const LinkEnd& l : LinksToSwitches(order[i])){
				add(l.to);
				if (done.insert(l.channel).second)
					spec.links.push_back({number.at(order[i]->GetId()), number.at(l.to->GetId()), l.bps, l.delayPs});
			}
		}
		spec.switches = static_cast<uint32_t>(order.size());
		return spec;
	}

	Ptr<FabricConnection> UetTransport::Connect(Ptr<Node> src, Ptr<Node> dst, uint32_t maxMsgsInFlight,
			uet::Connection::BytesCallback onBytes, bool prioritised){
		const uint32_t from = m_portOf.at(src->GetId());
		const uint32_t to = m_portOf.at(dst->GetId());
		uet::Connection* conn = nullptr;
		try {
			conn = m_net->Connect(from, to, std::move(onBytes), prioritised);
		} catch (const std::invalid_argument& e){
			NS_FATAL_ERROR("UET: the schedule sends from GPU " << src->GetId() << " to GPU " << dst->GetId() << " over the"
				" network, but " << e.what() << ".");
		}
		conn->SetMaxMessagesInFlight(maxMsgsInFlight);
		++m_connections;
		return Create<UetConnection>(conn);
	}

	void UetTransport::PrintReport(std::ostream& os) const {
		const uet::TransportStats s = GetStats();
		os << "UET fabric: " << m_spec.hosts << " ports, " << m_spec.switches << " switches, "
			<< m_spec.links.size() - m_spec.hosts << " links between switches; base round trip "
			<< m_net->GetBaseRttPs() / 1000 << " ns; " << m_connections << " connections" << std::endl;
		os << "UET packets: " << s.newPackets << " sent, " << s.retransmits << " retransmitted, " << s.nacks
			<< " trimmed (NACKs), " << s.ecnMarked << " ECN-marked, " << s.outOfOrder << " arrived out of order, "
			<< s.duplicates << " duplicates" << std::endl;
	}

	UetConnection::UetConnection(uet::Connection* conn): m_conn(conn){}

	// deferWake needs no counterpart. Receive callbacks run once htsim has finished with the packet,
	// its ACK included, and a message posted from one starts in an htsim event of its own.
	void UetConnection::Send(const FabricMessage& msg, bool /*deferWake*/){
		uet::Connection::SentCallback onSent;
		if (!msg.onSent.IsNull()) onSent = [cb = msg.onSent]() mutable { cb(); };
		m_conn->Send(msg.bytes, msg.data, std::move(onSent), msg.credits);
	}

	void UetConnection::EnableCredits(uint32_t initial){
		m_conn->EnableCredits(initial);
	}

	void UetConnection::GrantCredits(uint32_t n){
		m_conn->GrantCredits(n);
	}

	// Connections live as long as the network. Closing one changes nothing in it.
	void UetConnection::Close(){}

} // namespace ns3
