#include "uet-transport.h"

#include "ns3/abort.h"
#include "ns3/log.h"
#include "ns3/nvswitch-node.h"
#include "ns3/qbb-channel.h"
#include "ns3/qbb-net-device.h"
#include "ns3/switch-node.h"

#include <algorithm>
#include <numeric>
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
		struct Nic{
			std::vector<LinkEnd> ports;
			uint64_t legPs = 0; // from a GPU to the NIC, if that is a node of its own
		};
		std::vector<Nic> nics;
		std::map<uint32_t, uint32_t> sharedNic; // NIC node id -> number in nics
		for (uint32_t g = 0; g < gpus.GetN(); ++g){
			Ptr<Node> gpu = gpus.Get(g);
			std::set<uint32_t> mine;
			const std::vector<LinkEnd> direct = LinksToSwitches(gpu);
			if (!direct.empty()){
				mine.insert(static_cast<uint32_t>(nics.size()));
				nics.push_back({direct, 0});
			}
			for (const LinkEnd& l : LinksOf(gpu)){
				if (!DynamicCast<NVSwitchNode>(l.to)) continue;
				const std::vector<LinkEnd> up = LinksToSwitches(l.to);
				if (up.empty()) continue; // an NVSwitch, not a NIC
				uint64_t bps = 0;
				for (const LinkEnd& p : up) bps += p.bps;
				if (l.bps < bps){
					NS_FATAL_ERROR("UET: GPU " << gpu->GetId() << " reaches its NIC (node " << l.to->GetId() << ") at " << l.bps / 1e9
						<< " Gbps, slower than the NIC's " << up.size() << " port(s) at " << bps / 1e9 << " Gbps. That link is not"
						" simulated over UET, so the run would be too fast.");
				}
				auto known = sharedNic.find(l.to->GetId());
				if (known == sharedNic.end()){
					known = sharedNic.emplace(l.to->GetId(), static_cast<uint32_t>(nics.size())).first;
					nics.push_back({up, l.delayPs});
				}
				mine.insert(known->second);
			}
			if (mine.size() != 1){
				NS_FATAL_ERROR("UET: GPU " << gpu->GetId() << " has " << mine.size() << " NICs into the network. Each GPU needs"
					" exactly one; it may have several ports.");
			}
			m_nicOf[gpu->GetId()] = *mine.begin();
		}

		// Number the NICs leaf by leaf, as htsim_uec does, so that runs can be compared with it.
		std::map<uint32_t, uint32_t> leafRank; // by the switch of a NIC's first port
		for (const Nic& nic : nics) leafRank.emplace(nic.ports[0].to->GetId(), static_cast<uint32_t>(leafRank.size()));
		std::vector<uint32_t> byLeaf(nics.size());
		std::iota(byLeaf.begin(), byLeaf.end(), 0);
		std::stable_sort(byLeaf.begin(), byLeaf.end(), [&](uint32_t a, uint32_t b){
			return leafRank.at(nics[a].ports[0].to->GetId()) < leafRank.at(nics[b].ports[0].to->GetId());
		});
		std::vector<Nic> sorted;
		std::vector<uint32_t> newNumber(nics.size());
		for (uint32_t old : byLeaf){
			newNumber[old] = static_cast<uint32_t>(sorted.size());
			sorted.push_back(nics[old]);
		}
		nics = std::move(sorted);
		for (auto& g : m_nicOf) g.second = newNumber[g.second];

		// Number the switches plane by plane, and in a plane tier by tier, outwards from the NICs.
		std::map<uint32_t, uint32_t> plane; // switch node id -> plane
		uint32_t planes = 0;
		for (const Nic& nic : nics){
			for (const LinkEnd& p : nic.ports){
				if (plane.count(p.to->GetId())) continue;
				std::vector<Ptr<Node>> found{p.to};
				plane[p.to->GetId()] = planes;
				for (size_t i = 0; i < found.size(); ++i)
					for (const LinkEnd& l : LinksToSwitches(found[i]))
						if (plane.emplace(l.to->GetId(), planes).second) found.push_back(l.to);
				++planes;
			}
		}
		uet::FabricSpec spec;
		spec.hosts = static_cast<uint32_t>(nics.size());
		std::map<uint32_t, uint32_t> number; // switch node id -> node number in spec
		std::vector<Ptr<Node>> order;
		auto add = [&](Ptr<Node> sw){
			if (number.emplace(sw->GetId(), spec.hosts + static_cast<uint32_t>(order.size())).second) order.push_back(sw);
		};
		std::set<uint32_t> done; // channels between switches, each met from both ends
		for (uint32_t k = 0; k < planes; ++k){
			size_t next = order.size();
			for (uint32_t n = 0; n < nics.size(); ++n){
				for (const LinkEnd& p : nics[n].ports){
					if (plane.at(p.to->GetId()) != k) continue;
					add(p.to);
					spec.links.push_back({n, number.at(p.to->GetId()), p.bps, p.delayPs + nics[n].legPs});
				}
			}
			for (; next < order.size(); ++next){
				for (const LinkEnd& l : LinksToSwitches(order[next])){
					add(l.to);
					if (done.insert(l.channel).second)
						spec.links.push_back({number.at(order[next]->GetId()), number.at(l.to->GetId()), l.bps, l.delayPs});
				}
			}
		}
		spec.switches = static_cast<uint32_t>(order.size());
		return spec;
	}

	Ptr<FabricConnection> UetTransport::Connect(Ptr<Node> src, Ptr<Node> dst, uint32_t maxMsgsInFlight,
			uet::Connection::BytesCallback onBytes, bool prioritised){
		const uint32_t from = m_nicOf.at(src->GetId());
		const uint32_t to = m_nicOf.at(dst->GetId());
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
		size_t ports = 0;
		for (const uet::FabricSpec::Link& l : m_spec.links) ports += l.a < m_spec.hosts;
		os << "UET fabric: " << m_spec.hosts << " NICs with " << ports / m_spec.hosts << " port(s), " << m_spec.switches
			<< " switches, " << m_spec.links.size() - ports << " links between switches; base round trip "
			<< m_net->GetBaseRttPs() / 1000 << " ns; " << m_connections << " connections" << std::endl;
		os << "UET packets: " << s.newPackets << " sent, " << s.retransmits << " retransmitted, " << s.nacks
			<< " trimmed (NACKs), " << s.ecnMarked << " ECN-marked, " << s.outOfOrder << " arrived out of order, "
			<< s.duplicates << " duplicates" << std::endl;
	}

	UetConnection::UetConnection(uet::Connection* conn): m_conn(conn){}

	// deferWake needs no counterpart. Receive callbacks run once htsim has finished with the packet,
	// its ACK included, and a message posted from one starts in an htsim event of its own.
	void UetConnection::Send(const FabricMessage& msg, bool /*deferWake*/){
		NS_ABORT_MSG_UNLESS(msg.onWire.IsNull(), "UET does not report when a message has left the node.");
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
