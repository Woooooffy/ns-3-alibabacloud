#include "uet-transport.h"

#include "ns3/log.h"
#include "ns3/qbb-channel.h"
#include "ns3/qbb-net-device.h"
#include "ns3/switch-node.h"

#include <set>
#include <sstream>
#include <utility>
#include <vector>

namespace ns3 {

	NS_LOG_COMPONENT_DEFINE("UetTransport");

	namespace {

		// One link from a node to a switch.
		struct SwitchLink{
			Ptr<SwitchNode> to;
			uint64_t bps;
			Time delay;
		};

		std::vector<SwitchLink> LinksToSwitches(Ptr<Node> node){
			std::vector<SwitchLink> links;
			for (uint32_t i = 0; i < node->GetNDevices(); ++i){
				Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(node->GetDevice(i));
				Ptr<QbbChannel> ch = dev ? DynamicCast<QbbChannel>(dev->GetChannel()) : nullptr;
				if (!ch) continue;
				Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(ch->GetDevice(ch->GetDevice(0) == dev ? 1 : 0)->GetNode());
				if (sw) links.push_back({sw, dev->GetDataRate().GetBitRate(), ch->GetDelay()});
			}
			return links;
		}

		// Sets `gbps` and `ns` from the first link and stops the run on any later one that differs.
		void Take(const SwitchLink& link, const std::string& what, uint32_t& gbps, uint32_t& ns){
			const uint32_t g = static_cast<uint32_t>(link.bps / 1000000000);
			const uint32_t n = static_cast<uint32_t>(link.delay.GetNanoSeconds());
			if (link.bps % 1000000000 != 0 || (gbps != 0 && (g != gbps || n != ns))){
				NS_FATAL_ERROR("UET: " << what << " runs at " << link.bps / 1e9 << " Gbps with " << n << " ns of delay. htsim"
					" needs whole Gbps, and all links of a tier alike" << (gbps ? " (earlier ones: " + std::to_string(gbps)
					+ " Gbps, " + std::to_string(ns) + " ns)." : "."));
			}
			gbps = g;
			ns = n;
		}

	} // namespace

	UetTransport::UetTransport(const NodeContainer& gpus, const Config& config): m_spec(ReadTopology(gpus)){
		const std::string why = m_spec.Check();
		if (!why.empty()) NS_FATAL_ERROR("UET: htsim cannot build this network: " << why << ".");
		uet::UetNetwork::Config c;
		c.topology = m_spec;
		c.seed = config.seed;
		c.logPath = config.logPath;
		m_net = std::make_unique<uet::UetNetwork>(c, m_clock);
	}

	uet::LeafSpineSpec UetTransport::ReadTopology(const NodeContainer& gpus){
		uet::LeafSpineSpec spec;
		std::vector<Ptr<SwitchNode>> leaves; // in the order of their first GPU
		std::map<uint32_t, std::vector<uint32_t>> gpusOf; // leaf node id -> its GPUs' node ids
		for (uint32_t g = 0; g < gpus.GetN(); ++g){
			const uint32_t id = gpus.Get(g)->GetId();
			const std::vector<SwitchLink> links = LinksToSwitches(gpus.Get(g));
			if (links.size() != 1){
				NS_FATAL_ERROR("UET: GPU " << id << " has " << links.size() << " links to switches. Each GPU needs exactly one:"
					" NICs shared through the host, and several network planes, are not supported yet.");
			}
			Take(links[0], "the network link of GPU " + std::to_string(id), spec.hostLinkGbps, spec.hostLinkDelayNs);
			std::vector<uint32_t>& below = gpusOf[links[0].to->GetId()];
			if (below.empty()) leaves.push_back(links[0].to);
			below.push_back(id);
		}
		spec.hosts = gpus.GetN();
		spec.hostsPerLeaf = leaves.empty() ? 0 : gpusOf[leaves[0]->GetId()].size();

		// htsim puts host h on leaf h / hostsPerLeaf, and joins every leaf to every spine alike.
		std::set<uint32_t> spines;
		for (const Ptr<SwitchNode>& leaf : leaves){
			const std::vector<uint32_t>& below = gpusOf[leaf->GetId()];
			if (below.size() != spec.hostsPerLeaf){
				NS_FATAL_ERROR("UET: switch " << leaf->GetId() << " has " << below.size() << " GPUs and switch "
					<< leaves[0]->GetId() << " has " << spec.hostsPerLeaf << ". htsim needs the same number on every leaf.");
			}
			for (uint32_t id : below) m_hostOf.emplace(id, static_cast<uint32_t>(m_hostOf.size()));

			std::map<uint32_t, uint32_t> cables; // spine node id -> links from this leaf
			for (const SwitchLink& up : LinksToSwitches(leaf)){
				if (gpusOf.count(up.to->GetId())){
					NS_FATAL_ERROR("UET: switches " << leaf->GetId() << " and " << up.to->GetId() << " both have GPUs and are"
						" linked directly; htsim's leaves meet only at spines.");
				}
				Take(up, "an uplink of switch " + std::to_string(leaf->GetId()), spec.uplinkGbps, spec.uplinkDelayNs);
				++cables[up.to->GetId()];
			}
			if (leaf == leaves[0]){
				for (const auto& c : cables){
					spines.insert(c.first);
					spec.cablesPerSpine = c.second;
					spec.uplinksPerLeaf += c.second;
				}
			}
			bool regular = cables.size() == spines.size();
			for (const auto& c : cables) regular = regular && spines.count(c.first) && c.second == spec.cablesPerSpine;
			if (!regular){
				NS_FATAL_ERROR("UET: switch " << leaf->GetId() << " is not joined to every spine by the same number of links"
					" as the other leaves, which htsim needs.");
			}
		}
		for (const Ptr<SwitchNode>& leaf : leaves){
			for (const SwitchLink& up : LinksToSwitches(leaf)){
				if (LinksToSwitches(up.to).size() != leaves.size() * spec.cablesPerSpine){
					NS_FATAL_ERROR("UET: switch " << up.to->GetId() << " links to more than the leaves, so the network has"
						" more than two tiers; only two are supported.");
				}
			}
		}
		return spec;
	}

	Ptr<FabricConnection> UetTransport::Connect(Ptr<Node> src, Ptr<Node> dst, uint32_t maxMsgsInFlight,
			uet::Connection::BytesCallback onBytes){
		uet::Connection* conn = m_net->Connect(m_hostOf.at(src->GetId()), m_hostOf.at(dst->GetId()), std::move(onBytes));
		conn->SetMaxMessagesInFlight(maxMsgsInFlight);
		++m_connections;
		return Create<UetConnection>(conn);
	}

	void UetTransport::PrintReport(std::ostream& os) const {
		const uet::TransportStats s = GetStats();
		os << "UET fabric: " << m_spec.hosts << " ports on " << m_spec.hosts / m_spec.hostsPerLeaf << " leaves, "
			<< m_spec.uplinksPerLeaf / m_spec.cablesPerSpine << " spines x " << m_spec.cablesPerSpine << " link(s), "
			<< m_spec.hostLinkGbps << " Gbps, " << m_spec.hostsPerLeaf / m_spec.uplinksPerLeaf << ":1 oversubscribed; "
			<< m_connections << " connections" << std::endl;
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
