#include "ns3/ipv4.h"
#include "ns3/packet.h"
#include "ns3/ipv4-header.h"
#include "ns3/pause-header.h"
#include "ns3/flow-id-tag.h"
#include "ns3/msccl-flow-id-header.h"
#include "ns3/boolean.h"
#include "ns3/uinteger.h"
#include "ns3/double.h"
#include "switch-node.h"
#include <set>
#include "qbb-net-device.h"
#include "ppp-header.h"
#include "ns3/int-header.h"
#include "ns3/simulator.h"
#include "ns3/core-module.h"
#include <cmath>
#include <algorithm>
#include <ostream>

namespace ns3 {
NS_LOG_COMPONENT_DEFINE("SwitchNode");
NS_OBJECT_ENSURE_REGISTERED(SwitchNode);

std::function<void(uint8_t*, const uint8_t*, uint32_t)> SwitchNode::s_reduceAdd;
SwitchNode::ReduceStats SwitchNode::s_reduceStats;
// Every switch holding a reduce rule, and every flow some switch reduces, for IsReducedFlow and
// PrintReduceStats. Switches live for the whole run, so plain pointers are safe.
static std::vector<SwitchNode*> g_reducingSwitches;
static std::unordered_set<uint32_t> g_reducedFlows;

TypeId SwitchNode::GetTypeId (void)
{
  static TypeId tid = TypeId ("ns3::SwitchNode")
    .SetParent<Node> ()
    .AddConstructor<SwitchNode> ()
	.AddAttribute("EcnEnabled",
			"Enable ECN marking.",
			BooleanValue(false),
			MakeBooleanAccessor(&SwitchNode::m_ecnEnabled),
			MakeBooleanChecker())
	.AddAttribute("CcMode",
			"CC mode.",
			UintegerValue(0),
			MakeUintegerAccessor(&SwitchNode::m_ccMode),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("AckHighPrio",
			"Send ACK/NACK in queue 0, the strict-priority control class (with PFC and QCN), "
			"instead of the data queue of the packet's priority group. On by default because "
			"that is how RoCE fabrics carry them: an ack queued FIFO behind reverse-direction "
			"data inflates the sender's RTT past the window the fabric helper sized, and with no "
			"standing queue to absorb it every such delay idles the wire -- 1A flowId+nic ran "
			"86% -> 93% of its host link on turning this on. Queue 0 also bypasses MMU "
			"admission and PFC, as a control class should.",
			UintegerValue(1),
			MakeUintegerAccessor(&SwitchNode::m_ackHighPrio),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("MaxRtt",
			"Max Rtt of the network",
			UintegerValue(9000),
			MakeUintegerAccessor(&SwitchNode::m_maxRtt),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("CustomFlowForwarding",
			"When true, UDP data packets matching a flow-forwarding rule bypass ECMP and are sent out the rule's port.",
			BooleanValue(false),
			MakeBooleanAccessor(&SwitchNode::m_customFlowForwarding),
			MakeBooleanChecker())
	.AddAttribute("EcmpSeed",
			"Seed of the ECMP hash, mixed with the switch's own node id: another value draws other "
			"ports for every flow, at every switch. 0 = the node id alone, the hash from before "
			"this attribute. Flows with a flow-forwarding rule only use it to pick among parallel "
			"links to the rule's next hop.",
			UintegerValue(0),
			MakeUintegerAccessor(&SwitchNode::m_ecmpSalt),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("DebugDropMcastFlowId",
			"Debug: drop one copy (on the last port of its replicate rule) of the first multicast "
			"packet with this flow id and DebugDropMcastSeq, once per run. 4294967295 = off.",
			UintegerValue(MscclFlowIdHeader::NO_FLOW_ID),
			MakeUintegerAccessor(&SwitchNode::m_debugDropMcastFlowId),
			MakeUintegerChecker<uint32_t>())
	.AddAttribute("DebugDropMcastSeq",
			"Debug: the sequence number (byte offset on its qp) of the packet DebugDropMcastFlowId drops. "
			"Pick one that is not its qp's last packet: a loss is only detected when a later packet arrives.",
			UintegerValue(0),
			MakeUintegerAccessor(&SwitchNode::m_debugDropMcastSeq),
			MakeUintegerChecker<uint64_t>())
  ;
  return tid;
}

SwitchNode::SwitchNode(){
	m_ecmpSeed = m_id;
	m_node_type = 1;
	m_mmu = CreateObject<SwitchMmu>();
	for (uint32_t i = 0; i < pCnt; i++)
		for (uint32_t j = 0; j < pCnt; j++)
			for (uint32_t k = 0; k < qCnt; k++)
				m_bytes[i][j][k] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_txBytes[i] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_lastPktSize[i] = m_lastPktTs[i] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_u[i] = 0;
	// Zeroed for the same reason NVSwitchNode's constructor zeroes them: the monitors below
	// early-out by comparing the live counter against these, so reading them uninitialized
	// makes the first sample of every port either spuriously printed or spuriously skipped.
	for (uint32_t i = 0; i < pCnt; i++)
		last_txBytes[i] = last_port_qlen[i] = 0;
}

uint32_t SwitchNode::FlowHash(const CustomHeader &ch) const {
	union {
		uint8_t u8[4+4+2+2];
		uint32_t u32[3];
	} buf;
	buf.u32[0] = ch.sip;
	buf.u32[1] = ch.dip;
	if (ch.l3Prot == 0x6)
		buf.u32[2] = ch.tcp.sport | ((uint32_t)ch.tcp.dport << 16);
	else if (ch.l3Prot == 0x11)
		buf.u32[2] = ch.udp.sport | ((uint32_t)ch.udp.dport << 16);
	else if (ch.l3Prot == 0xFC || ch.l3Prot == 0xFD)
		buf.u32[2] = ch.ack.sport | ((uint32_t)ch.ack.dport << 16);

	// 7919: more nodes than any topology here has, so no two (switch, EcmpSeed) pairs share a seed.
	return EcmpHash(buf.u8, 12, m_ecmpSeed + 7919 * m_ecmpSalt);
}

int SwitchNode::GetOutDev(Ptr<const Packet> p, CustomHeader &ch){
	// look up entries
	auto entry = m_rtTable.find(ch.dip);

	// no matching entry
	if (entry == m_rtTable.end())
		return -1;

	// entry found
	auto &nexthops = entry->second;

	// pick one next hop based on hash
	uint32_t idx = FlowHash(ch) % nexthops.size();
	return nexthops[idx];
}

void SwitchNode::CheckAndSendPfc(uint32_t inDev, uint32_t qIndex){
	Ptr<QbbNetDevice> device = DynamicCast<QbbNetDevice>(m_devices[inDev]);
	if (m_mmu->CheckShouldPause(inDev, qIndex)){
		device->SendPfc(qIndex, 0);
		m_mmu->SetPause(inDev, qIndex);
	}
}
void SwitchNode::CheckAndSendResume(uint32_t inDev, uint32_t qIndex){
	Ptr<QbbNetDevice> device = DynamicCast<QbbNetDevice>(m_devices[inDev]);
	if (m_mmu->CheckShouldResume(inDev, qIndex)){
		device->SendPfc(qIndex, 1);
		m_mmu->SetResume(inDev, qIndex);
	}
}

void SwitchNode::SendToDev(Ptr<Packet>p, CustomHeader &ch){
	int idx = -1;
	if (m_customFlowForwarding && ch.l3Prot == 0x11 && ch.udp.mscclFlowId != MscclFlowIdHeader::NO_FLOW_ID){ // UDP data packet: try custom flow match before falling back to ECMP
		// A merge point of an in-switch reduction holds each part until the last one arrives, then
		// forwards their sum by the flow's ordinary rule below.
		if (!m_reduceRules.empty()){
			auto red = m_reduceRules.find(ch.udp.mscclFlowId);
			if (red != m_reduceRules.end() && !AbsorbReducePart(p, ch, red->second)) return;
		}
		auto search = m_flowForwardingTable.find(ch.udp.mscclFlowId);
		if (search == m_flowForwardingTable.end() || search->second.empty()){
			++m_flowRuleMisses;
		} else {
			++m_flowRuleHits;
			const std::vector<uint32_t>& ports = search->second;
			if (m_replicateFlows.count(ch.udp.mscclFlowId)){
				// A multicast branch point: one copy out of every listed port. The ingress buffer is
				// charged once for the packet, as a shared-buffer switch holds one cell for all the
				// copies; each copy is admitted at its own egress, so a full egress drops only its
				// branch. (Charging ingress once per copy made a 31-way rail256 leaf copy book 31
				// packets per arrival, and the in-flight bytes after a PAUSE overran the headroom.)
				ReplicateToPorts(p, ch, ports);
				return;
			}
			// The rule pins this flow to a next-hop *neighbor*; when several parallel ports reach
			// that neighbor, any of them keeps the dictated path, so hash within the candidate set
			// rather than always taking one port and leaving the other uplinks idle.
			idx = static_cast<int>(ports[ports.size() == 1 ? 0 : FlowHash(ch) % ports.size()]);
			NS_LOG_INFO("Switch " << m_id << " msccl flow-forwarding rule matched for flow " << ch.udp.mscclFlowId << ", sending out port " << idx << " (of " << ports.size() << " port(s) toward the rule's next hop)");
			if (idx != GetOutDev(p, ch)){
				NS_LOG_DEBUG("Switch " << m_id << " flow-forwarding rule for flow " << ch.udp.mscclFlowId << " sends out port " << idx << "; ECMP lookup would have sent to port " << GetOutDev(p, ch));
			}
		}
	}
	if (idx < 0){
		idx = GetOutDev(p, ch);
		NS_LOG_INFO("Switch " << m_id << " default ECMP lookup: sending out port " << idx << " for destination IP " << Ipv4Address(ch.dip));
	}
	if (idx >= 0){
		EnqueueOut(p, ch, idx);
	}else
	{
		// No routing-table entry for this destination. This is a black hole: the packet is
		// gone, the receiver sees a sequence gap, and in no-ack mode (L2AckInterval=0) the
		// resulting NACK surfaces only as RdmaHw's "shouldn't receive ack". Silence here cost
		// a long diagnosis once; say it out loud, but once per (switch, destination) so a
		// systematic hole does not drown the run in output.
		static std::set<std::pair<uint32_t, uint32_t>> reported;
		if (reported.insert(std::make_pair(m_id, ch.dip)).second){
			printf("%lu %u Drop: no route to %u.%u.%u.%u (dropped at switch, black hole)\n",
				Simulator::Now().GetTimeStep(), m_id,
				(ch.dip >> 24) & 0xff, (ch.dip >> 16) & 0xff, (ch.dip >> 8) & 0xff, ch.dip & 0xff);
			fflush(stdout);
		}
		return; // Drop
	}
}

// See ReduceRule. Every check here is fatal: the sender side has no way to resend one part of a
// merged packet (a retransmission would reach the slot as a duplicate), so a misaligned or repeated
// part means the run's data and timing are both wrong from this packet on.
bool SwitchNode::AbsorbReducePart(Ptr<Packet>& p, CustomHeader &ch, const ReduceRule& rule){
	FlowIdTag t;
	p->PeekPacketTag(t);
	const uint32_t inDev = t.GetFlowId();
	const uint32_t fid = ch.udp.mscclFlowId;
	const uint64_t seq = ch.udp.seq;
	if (std::find(rule.inPorts.begin(), rule.inPorts.end(), inDev) == rule.inPorts.end()){
		NS_FATAL_ERROR("Switch " << m_id << ": a packet of in-switch reduction flow " << fid << " (seq " << seq
			<< ") arrived on port " << inDev << ", which is not one of the ports its reduce block sums.");
	}
	const uint32_t size = p->GetSize();
	const uint32_t hdr = ch.GetSerializedSize();
	const auto key = std::make_pair(fid, seq);
	auto it = m_reduceSlots.find(key);
	if (it == m_reduceSlots.end()){
		ReduceSlot& slot = m_reduceSlots[key];
		slot.bytes.resize(size);
		p->CopyData(slot.bytes.data(), size);
		slot.portsSeen.push_back(inDev);
		slot.lastInDev = inDev;
		slot.payloadOffset = hdr;
		slot.ackReq = ch.udp.ackReq;
		slot.ecn = ch.GetIpv4EcnBits();
		m_reduceSlotBytes += size;
		++s_reduceStats.partsAbsorbed;
		s_reduceStats.peakSlots = std::max<uint64_t>(s_reduceStats.peakSlots, m_reduceSlots.size());
		s_reduceStats.peakSlotBytes = std::max<uint64_t>(s_reduceStats.peakSlotBytes, m_reduceSlotBytes);
		return false;
	}
	ReduceSlot& slot = it->second;
	if (std::find(slot.portsSeen.begin(), slot.portsSeen.end(), inDev) != slot.portsSeen.end()){
		NS_FATAL_ERROR("Switch " << m_id << ": a second packet of in-switch reduction flow " << fid << " with seq " << seq
			<< " arrived on port " << inDev << " before the merge completed: a retransmission, or a contributor whose"
			<< " stream is not cut like the others'. In-switch reduction assumes a lossless fabric.");
	}
	if (size != slot.bytes.size() || hdr != slot.payloadOffset){
		NS_FATAL_ERROR("Switch " << m_id << ": in-switch reduction flow " << fid << " seq " << seq << " has a " << size
			<< "-byte part on port " << inDev << " and a " << slot.bytes.size() << "-byte one on port " << slot.portsSeen[0]
			<< ": the contributors' streams are not cut into the same packets.");
	}
	if (s_reduceAdd && size > hdr){
		std::vector<uint8_t> part(size);
		p->CopyData(part.data(), size);
		s_reduceAdd(slot.bytes.data() + hdr, part.data() + hdr, size - hdr);
	}
	slot.portsSeen.push_back(inDev);
	slot.lastInDev = inDev;
	slot.ackReq |= ch.udp.ackReq;
	slot.ecn |= ch.GetIpv4EcnBits();
	if (slot.portsSeen.size() < rule.expected){
		++s_reduceStats.partsAbsorbed;
		return false;
	}
	// The sum leaves as the completing part's packet: its headers, the summed payload, and the
	// OR of every part's AckReq (a contributor that asked for an ack because its window is about
	// to fill must get one, or it stalls with its next part missing from every later slot) and
	// ECN bits. Both edits are in place, at the offsets CustomHeader serializes them to:
	// [ppp][ipv4 (tos at +1)] ... [udp 8][seq 8][pg|AckReq 2][INT][flow id 4].
	const uint32_t ipOff = PppHeader::GetStaticSize();
	const uint32_t pgOff = hdr - sizeof(uint32_t) - IntHeader::GetStaticSize() - sizeof(uint16_t);
	if (slot.ackReq) slot.bytes[pgOff] |= 0x80;
	slot.bytes[ipOff + 1] |= (slot.ecn & 0x3);
	Ptr<Packet> merged = Create<Packet>(slot.bytes.data(), size);
	merged->AddPacketTag(FlowIdTag(slot.lastInDev));
	ch.udp.ackReq = slot.ackReq;
	m_reduceSlotBytes -= size;
	m_reduceSlots.erase(it);
	++s_reduceStats.merged;
	p = merged;
	return true;
}

// One copy of a multicast packet per port of its replicate rule. The copies are taken before `p`
// itself is queued (it goes out the last port), so none of them sees a later change to it.
void SwitchNode::ReplicateToPorts(Ptr<Packet> p, CustomHeader &ch, const std::vector<uint32_t>& ports){
	// Debug drop (DebugDropMcastFlowId/DebugDropMcastSeq): lose the copy on this rule's LAST port
	// of the first packet matching both, once per run across all switches. It exists to put a
	// single, known loss on a single branch, which a lossless run never produces: with
	// aggregated acks that receiver alone must NAK and the sender must rewind to it; with UD
	// the receiver must report a gap and the run must not complete.
	static bool s_debugDropFired = false;
	int dropPort = -1;
	if (!s_debugDropFired && m_debugDropMcastFlowId != MscclFlowIdHeader::NO_FLOW_ID
		&& ch.udp.mscclFlowId == m_debugDropMcastFlowId && ch.udp.seq == m_debugDropMcastSeq){
		s_debugDropFired = true;
		dropPort = static_cast<int>(ports.back());
		printf("%lu %u DEBUG: dropped multicast flow %u seq %lu on port %d (DebugDropMcastFlowId)\n",
			(unsigned long) Simulator::Now().GetTimeStep(), m_id, ch.udp.mscclFlowId,
			(unsigned long) ch.udp.seq, dropPort);
		fflush(stdout);
	}
	const uint32_t qIndex = QueueIndex(ch);
	if (qIndex == 0){                       // control traffic: no admission, as in EnqueueOut
		for (size_t i = 0; i < ports.size(); ++i){
			const int port = static_cast<int>(ports[i]);
			if (port == dropPort) continue;
			EnqueueOut(i + 1 == ports.size() ? p : p->Copy(), ch, port);
		}
		return;
	}
	FlowIdTag t;
	p->PeekPacketTag(t);
	const uint32_t inDev = t.GetFlowId();
	const uint32_t size = p->GetSize();
	if (!m_mmu->CheckIngressAdmission(inDev, qIndex, size)) return;    // Drop every copy
	m_mmu->UpdateIngressAdmission(inDev, qIndex, size);
	// Count the copies before queueing any: SwitchSend can dequeue (and release) synchronously.
	const uint64_t uid = p->GetUid();
	uint32_t& refs = m_mcastIngressRefs[uid];
	NS_ASSERT_MSG(refs == 0, "Switch " << m_id << ": multicast packet uid " << uid << " replicated twice");
	refs = static_cast<uint32_t>(ports.size()) + 1;      // +1: held until every copy is queued
	for (size_t i = 0; i < ports.size(); ++i){
		const int port = static_cast<int>(ports[i]);
		if (port == dropPort || !EnqueueOut(i + 1 == ports.size() ? p : p->Copy(), ch, port, true))
			--m_mcastIngressRefs[uid];                    // that copy never leaves: not waited for
	}
	if (--m_mcastIngressRefs[uid] == 0){
		m_mcastIngressRefs.erase(uid);
		m_mmu->RemoveFromIngressAdmission(inDev, qIndex, size);
		CheckAndSendResume(inDev, qIndex);
	} else {
		CheckAndSendPfc(inDev, qIndex);
	}
}

uint32_t SwitchNode::QueueIndex(const CustomHeader &ch) const{
	if (ch.l3Prot == 0xFF || ch.l3Prot == 0xFE || (m_ackHighPrio && (ch.l3Prot == 0xFD || ch.l3Prot == 0xFC)))
		return 0;  //QCN or PFC or NACK, go highest priority
	return ch.l3Prot == 0x06 ? 1 : ch.udp.pg; // if TCP, put to queue 1
}

// Queue choice, MMU admission, PFC and transmit for one packet on one egress port. Shared by the
// unicast path and every multicast copy, so both get identical queueing and PFC.
bool SwitchNode::EnqueueOut(Ptr<Packet> p, CustomHeader &ch, int idx, bool ingressCharged){
	NS_ASSERT_MSG(m_devices[idx]->IsLinkUp(), "The routing table look up should return link that is up");

	const uint32_t qIndex = QueueIndex(ch);

	// admission control
	FlowIdTag t;
	p->PeekPacketTag(t);
	uint32_t inDev = t.GetFlowId();
	if (qIndex != 0){ //not highest priority
		if (ingressCharged){              // a multicast copy: ingress was charged for the packet
			if (!m_mmu->CheckEgressAdmission(idx, qIndex, p->GetSize()))
				return false; // Drop this copy
			m_mmu->UpdateEgressAdmission(idx, qIndex, p->GetSize());
		}else{
			if (m_mmu->CheckIngressAdmission(inDev, qIndex, p->GetSize()) && m_mmu->CheckEgressAdmission(idx, qIndex, p->GetSize())){			// Admission control
				m_mmu->UpdateIngressAdmission(inDev, qIndex, p->GetSize());
				m_mmu->UpdateEgressAdmission(idx, qIndex, p->GetSize());
			}else{
				return false; // Drop
			}
			CheckAndSendPfc(inDev, qIndex);
		}
	}
	m_bytes[inDev][idx][qIndex] += p->GetSize();
	m_devices[idx]->SwitchSend(qIndex, p, ch);
	return true;
}

uint32_t SwitchNode::EcmpHash(const uint8_t* key, size_t len, uint32_t seed) {
  uint32_t h = seed;
  if (len > 3) {
    const uint32_t* key_x4 = (const uint32_t*) key;
    size_t i = len >> 2;
    do {
      uint32_t k = *key_x4++;
      k *= 0xcc9e2d51;
      k = (k << 15) | (k >> 17);
      k *= 0x1b873593;
      h ^= k;
      h = (h << 13) | (h >> 19);
      h += (h << 2) + 0xe6546b64;
    } while (--i);
    key = (const uint8_t*) key_x4;
  }
  if (len & 3) {
    size_t i = len & 3;
    uint32_t k = 0;
    key = &key[i - 1];
    do {
      k <<= 8;
      k |= *key--;
    } while (--i);
    k *= 0xcc9e2d51;
    k = (k << 15) | (k >> 17);
    k *= 0x1b873593;
    h ^= k;
  }
  h ^= len;
  h ^= h >> 16;
  h *= 0x85ebca6b;
  h ^= h >> 13;
  h *= 0xc2b2ae35;
  h ^= h >> 16;
  return h;
}

void SwitchNode::SetEcmpSeed(uint32_t seed){
	m_ecmpSeed = seed;
}

void SwitchNode::AddTableEntry(Ipv4Address &dstAddr, uint32_t intf_idx){
	uint32_t dip = dstAddr.Get();
	m_rtTable[dip].push_back(intf_idx);
}

void SwitchNode::ClearTable(){
	m_rtTable.clear();
}

void SwitchNode::AddFlowForwardingRule(uint32_t flowId, const std::vector<uint32_t>& ports, bool replicate){
	m_flowForwardingTable[flowId] = ports;
	if (replicate) m_replicateFlows.insert(flowId);
	else m_replicateFlows.erase(flowId);
}

void SwitchNode::AddFlowReduceRule(uint32_t flowId, const std::vector<uint32_t>& inPorts, uint32_t expected){
	NS_ABORT_MSG_IF(expected < 2 || inPorts.size() != expected,
		"Switch " << m_id << ": a reduce rule for flow " << flowId << " must sum >= 2 streams, one per in-port.");
	m_reduceRules[flowId] = ReduceRule{expected, inPorts};
	if (std::find(g_reducingSwitches.begin(), g_reducingSwitches.end(), this) == g_reducingSwitches.end())
		g_reducingSwitches.push_back(this);
	g_reducedFlows.insert(flowId);
}

bool SwitchNode::IsReducedFlow(uint32_t flowId){
	return g_reducedFlows.count(flowId) > 0;
}

void SwitchNode::PrintReduceStats(std::ostream& os){
	if (g_reducingSwitches.empty()) return;
	uint64_t waiting = 0;
	const SwitchNode* firstSw = nullptr;
	std::pair<uint32_t, uint64_t> firstKey{0, 0};
	size_t firstParts = 0;
	for (const SwitchNode* sw : g_reducingSwitches){
		waiting += sw->m_reduceSlots.size();
		if (!firstSw && !sw->m_reduceSlots.empty()){
			firstSw = sw;
			firstKey = sw->m_reduceSlots.begin()->first;
			firstParts = sw->m_reduceSlots.begin()->second.portsSeen.size();
		}
	}
	os << "In-switch reduction: " << g_reducedFlows.size() << " flow(s) on " << g_reducingSwitches.size()
	   << " switch(es); " << s_reduceStats.merged << " summed packet(s) forwarded, " << s_reduceStats.partsAbsorbed
	   << " part(s) held until their packet completed; at most " << s_reduceStats.peakSlots
	   << " partly summed packet(s) (" << s_reduceStats.peakSlotBytes << " bytes) held by one switch.";
	if (waiting > 0){
		os << " BUG: " << waiting << " packet(s) still waiting for parts at the end, first on switch " << firstSw->m_id
		   << " (flow " << firstKey.first << ", seq " << firstKey.second << ", " << firstParts << " part(s) arrived).";
	}
	os << std::endl;
}

// This function can only be called in switch mode
bool SwitchNode::SwitchReceiveFromDevice(Ptr<NetDevice> device, Ptr<Packet> packet, CustomHeader &ch){
	SendToDev(packet, ch);
	return true;
}

void SwitchNode::SwitchNotifyDequeue(uint32_t ifIndex, uint32_t qIndex, Ptr<Packet> p){
	FlowIdTag t;
	p->PeekPacketTag(t);
	if (qIndex != 0){
		uint32_t inDev = t.GetFlowId();
		// A multicast copy releases the packet's one ingress charge only as the last copy out.
		auto mc = m_mcastIngressRefs.empty() ? m_mcastIngressRefs.end() : m_mcastIngressRefs.find(p->GetUid());
		if (mc == m_mcastIngressRefs.end()){
			m_mmu->RemoveFromIngressAdmission(inDev, qIndex, p->GetSize());
		}else if (--mc->second == 0){
			m_mcastIngressRefs.erase(mc);
			m_mmu->RemoveFromIngressAdmission(inDev, qIndex, p->GetSize());
		}
		m_mmu->RemoveFromEgressAdmission(ifIndex, qIndex, p->GetSize());
		m_bytes[inDev][ifIndex][qIndex] -= p->GetSize();
		if (m_ecnEnabled){
			bool egressCongested = m_mmu->ShouldSendCN(ifIndex, qIndex);
			if (egressCongested){
				PppHeader ppp;
				Ipv4Header h;
				p->RemoveHeader(ppp);
				p->RemoveHeader(h);
				h.SetEcn((Ipv4Header::EcnType)0x03);
				p->AddHeader(h);
				p->AddHeader(ppp);
			}
		}
		//CheckAndSendPfc(inDev, qIndex);
		CheckAndSendResume(inDev, qIndex);
	}
	if (1){
		uint8_t* buf = p->GetBuffer();
		if (buf[PppHeader::GetStaticSize() + 9] == 0x11){ // udp packet
			IntHeader *ih = (IntHeader*)&buf[PppHeader::GetStaticSize() + 20 + 8 + 6]; // ppp, ip, udp, SeqTs, INT
			Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(m_devices[ifIndex]);
			if (m_ccMode == 3){ // HPCC
				ih->PushHop(Simulator::Now().GetTimeStep(), m_txBytes[ifIndex], dev->GetQueue()->GetNBytesTotal(), dev->GetDataRate().GetBitRate());
			}else if (m_ccMode == 10){ // HPCC-PINT
				uint64_t t = Simulator::Now().GetTimeStep();
				uint64_t dt = t - m_lastPktTs[ifIndex];
				if (dt > m_maxRtt)
					dt = m_maxRtt;
				uint64_t B = dev->GetDataRate().GetBitRate() / 8; //Bps
				uint64_t qlen = dev->GetQueue()->GetNBytesTotal();
				double newU;

				/**************************
				 * approximate calc
				 *************************/
				int b = 20, m = 16, l = 20; // see log2apprx's paremeters
				int sft = logres_shift(b,l);
				double fct = 1<<sft; // (multiplication factor corresponding to sft)
				double log_T = log2(m_maxRtt)*fct; // log2(T)*fct
				double log_B = log2(B)*fct; // log2(B)*fct
				double log_1e9 = log2(1e9)*fct; // log2(1e9)*fct
				double qterm = 0;
				double byteTerm = 0;
				double uTerm = 0;
				if ((qlen >> 8) > 0){
					int log_dt = log2apprx(dt, b, m, l); // ~log2(dt)*fct
					int log_qlen = log2apprx(qlen >> 8, b, m, l); // ~log2(qlen / 256)*fct
					qterm = pow(2, (
								log_dt + log_qlen + log_1e9 - log_B - 2*log_T
								)/fct
							) * 256;
					// 2^((log2(dt)*fct+log2(qlen/256)*fct+log2(1e9)*fct-log2(B)*fct-2*log2(T)*fct)/fct)*256 ~= dt*qlen*1e9/(B*T^2)
				}
				if (m_lastPktSize[ifIndex] > 0){
					int byte = m_lastPktSize[ifIndex];
					int log_byte = log2apprx(byte, b, m, l);
					byteTerm = pow(2, (
								log_byte + log_1e9 - log_B - log_T
								)/fct
							);
					// 2^((log2(byte)*fct+log2(1e9)*fct-log2(B)*fct-log2(T)*fct)/fct) ~= byte*1e9 / (B*T)
				}
				if (m_maxRtt > dt && m_u[ifIndex] > 0){
					int log_T_dt = log2apprx(m_maxRtt - dt, b, m, l); // ~log2(T-dt)*fct
					int log_u = log2apprx(int(round(m_u[ifIndex] * 8192)), b, m, l); // ~log2(u*512)*fct
					uTerm = pow(2, (
								log_T_dt + log_u - log_T
								)/fct
							) / 8192;
					// 2^((log2(T-dt)*fct+log2(u*512)*fct-log2(T)*fct)/fct)/512 = (T-dt)*u/T
				}
				newU = qterm+byteTerm+uTerm;

				#if 0
				/**************************
				 * accurate calc
				 *************************/
				double weight_ewma = double(dt) / m_maxRtt;
				double u;
				if (m_lastPktSize[ifIndex] == 0)
					u = 0;
				else{
					double txRate = m_lastPktSize[ifIndex] / double(dt); // B/ns
					u = (qlen / m_maxRtt + txRate) * 1e9 / B;
				}
				newU = m_u[ifIndex] * (1 - weight_ewma) + u * weight_ewma;
				printf(" %lf\n", newU);
				#endif

				/************************
				 * update PINT header
				 ***********************/
				uint16_t power = Pint::encode_u(newU);
				if (power > ih->GetPower())
					ih->SetPower(power);

				m_u[ifIndex] = newU;
			}
		}
	}
	m_txBytes[ifIndex] += p->GetSize();
	m_lastPktSize[ifIndex] = p->GetSize();
	m_lastPktTs[ifIndex] = Simulator::Now().GetTimeStep();
}

int SwitchNode::logres_shift(int b, int l){
	static int data[] = {0,0,1,2,2,3,3,3,3,4,4,4,4,4,4,4,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5};
	return l - data[b];
}

int SwitchNode::log2apprx(int x, int b, int m, int l){
	int x0 = x;
	int msb = int(log2(x)) + 1;
	if (msb > m){
		x = (x >> (msb - m) << (msb - m));
		#if 0
		x += + (1 << (msb - m - 1));
		#else
		int mask = (1 << (msb-m)) - 1;
		if ((x0 & mask) > (rand() & mask))
			x += 1<<(msb-m);
		#endif
	}
	return int(log2(x) * (1<<logres_shift(b, l)));
}

// for monitor
/**
 * outoput format:
 * time, sw_id, port_id, q_id, qlen, port_len
*/
void SwitchNode::PrintSwitchQlen(FILE* qlen_output){
	uint32_t n_dev = this->GetNDevices();
	// From port 0, not 1: switches get no InternetStackHelper and therefore no loopback
	// device, so device 0 is the first real link and skipping it dropped a port from the log.
	for(uint32_t i = 0; i < n_dev; ++i){
		uint64_t port_len = 0;
		for(uint32_t j=0; j < qCnt; ++j){
			port_len += m_mmu->egress_bytes[i][j];
		}
		if(port_len == last_port_qlen[i]){
			continue;
		}
		for(uint32_t j=0; j < qCnt; ++j){
			fprintf(qlen_output, "%lu, %u, %u, %u, %u, %lu\n", Simulator::Now().GetTimeStep(), m_id, i, j, m_mmu->egress_bytes[i][j], port_len);
			fflush(qlen_output);
		}
		last_port_qlen[i] = port_len;
	}
}

/**
 * outoput format:
 * time, sw_id, port_id, bandwidth
*/
void SwitchNode::PrintSwitchBw(FILE* bw_output, uint32_t bw_mon_interval){
	uint32_t n_dev = this->GetNDevices();
	// From port 0 -- see PrintSwitchQlen above.
	for(uint32_t i = 0; i < n_dev; ++i){
		if(last_txBytes[i] == m_txBytes[i]){
			continue;
		}
		double bw = (m_txBytes[i] - last_txBytes[i]) * 8 * 1e6 / bw_mon_interval; // bit/s
		bw = bw*1.0 / 1e9; // Gbps
		fprintf(bw_output, "%lu, %u, %u, %f\n", Simulator::Now().GetTimeStep(), m_id, i, bw);
		fflush(bw_output);
		last_txBytes[i] = m_txBytes[i];
	}
}

} /* namespace ns3 */
