#include "ns3/ipv4.h"
#include "ns3/packet.h"
#include "ns3/ipv4-header.h"
#include "ns3/pause-header.h"
#include "ns3/flow-id-tag.h"
#include "ns3/boolean.h"
#include "ns3/uinteger.h"
#include "ns3/double.h"
#include "nvswitch-node.h"
#include <set>
#include "qbb-net-device.h"
#include "ppp-header.h"
#include "ns3/int-header.h"
#include "ns3/simulator.h"
#include <cmath>

namespace ns3 {

NS_OBJECT_ENSURE_REGISTERED(NVSwitchNode);

TypeId NVSwitchNode::GetTypeId (void)
{
  static TypeId tid = TypeId ("ns3::NVSwitchNode")
    .SetParent<Node> ()
    .AddConstructor<NVSwitchNode> ()
	.AddAttribute("AckHighPrio",
			"Send ACK/NACK in queue 0, the strict-priority control class (with PFC and QCN), "
			"instead of the data queue of the packet's priority group. On by default because "
			"that is how RoCE fabrics carry them: an ack queued FIFO behind reverse-direction "
			"data inflates the sender's RTT past the window the fabric helper sized, and with no "
			"standing queue to absorb it every such delay idles the wire -- 1A flowId+nic ran "
			"86% -> 93% of its host link on turning this on. Queue 0 also bypasses MMU "
			"admission and PFC, as a control class should.",
			UintegerValue(1),
			MakeUintegerAccessor(&NVSwitchNode::m_ackHighPrio),
			MakeUintegerChecker<uint32_t>())
  ;
  return tid;
}

NVSwitchNode::NVSwitchNode(){
	m_ecmpSeed = m_id;
	m_node_type = 2;
	m_mmu = CreateObject<SwitchMmu>();
	for (uint32_t i = 0; i < pCnt; i++)
		for (uint32_t j = 0; j < pCnt; j++)
			for (uint32_t k = 0; k < qCnt; k++)
				m_bytes[i][j][k] = 0;
	for (uint32_t i = 0; i < pCnt; i++){
		m_txBytes[i] = 0;
		last_txBytes[i] = 0;
		last_port_qlen[i] = 0;
	}
	for (uint32_t i = 0; i < pCnt; i++)
		m_lastPktSize[i] = m_lastPktTs[i] = 0;
	for (uint32_t i = 0; i < pCnt; i++)
		m_u[i] = 0;
}

int NVSwitchNode::GetOutDev(Ptr<const Packet> p, CustomHeader &ch){
	// look up entries
	auto entry = m_rtTable.find(ch.dip);

	// no matching entry
	if (entry == m_rtTable.end())
		return -1;

	// entry found
	auto &nexthops = entry->second;

	// pick one next hop based on hash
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

	uint32_t idx = EcmpHash(buf.u8, 12, m_ecmpSeed) % nexthops.size();
	return nexthops[idx];
}

void NVSwitchNode::SendToDev(Ptr<Packet>p, CustomHeader &ch){
	int idx = GetOutDev(p, ch);
	if (idx >= 0){
		NS_ASSERT_MSG(m_devices[idx]->IsLinkUp(), "The routing table look up should return link that is up");

		// determine the qIndex
		uint32_t qIndex;
		if (ch.l3Prot == 0xFF || ch.l3Prot == 0xFE || (m_ackHighPrio && (ch.l3Prot == 0xFD || ch.l3Prot == 0xFC))){  //QCN or PFC or NACK, go highest priority
			qIndex = 0;
		}else{
			qIndex = (ch.l3Prot == 0x06 ? 1 : ch.udp.pg); // if TCP, put to queue 1
		}


		// No admission control: the NVSwitch is modelled as congestion-free, an unbounded
		// lossless buffer that never drops and never pauses its senders. Real NVLink is
		// lossless (link-level credits, not RoCE PFC), and the RoCE MMU model does not fit it:
		// SwitchMmu checked admission here but nothing ever sent a PFC pause, so once headroom
		// filled under incast the switch dropped, and since the transport has no RTO a dropped
		// tail packet hung the qp. On fast NVLink (1800GBps) the per-port headroom summed past
		// SwitchMmu::buffer_size and GetPfcThreshold wrapped around uint32, which already gave
		// exactly this behaviour by accident; all earlier 256-GPU / dual-plane results ran that
		// way. Slower NVLink (e.g. A100 testbeds) did not wrap and dropped. The MMU still counts
		// the bytes so the queue-length traces stay meaningful.
		FlowIdTag t;
		p->PeekPacketTag(t);
		uint32_t inDev = t.GetFlowId();
		if (qIndex != 0){ //not highest priority
			m_mmu->UpdateIngressAdmission(inDev, qIndex, p->GetSize());
			m_mmu->UpdateEgressAdmission(idx, qIndex, p->GetSize());
		}
		m_bytes[inDev][idx][qIndex] += p->GetSize();
		m_devices[idx]->SwitchSend(qIndex, p, ch);
	}else
	{
		// Same black hole as SwitchNode::SendToDev; see the note there.
		static std::set<std::pair<uint32_t, uint32_t>> reported;
		if (reported.insert(std::make_pair(m_id, ch.dip)).second){
			printf("%lu %u Drop: no route to %u.%u.%u.%u (dropped at nvswitch, black hole)\n",
				Simulator::Now().GetTimeStep(), m_id,
				(ch.dip >> 24) & 0xff, (ch.dip >> 16) & 0xff, (ch.dip >> 8) & 0xff, ch.dip & 0xff);
			fflush(stdout);
		}
		return; // Drop
	}
}

uint32_t NVSwitchNode::EcmpHash(const uint8_t* key, size_t len, uint32_t seed) {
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

void NVSwitchNode::SetEcmpSeed(uint32_t seed){
	m_ecmpSeed = seed;
}

void NVSwitchNode::AddTableEntry(Ipv4Address &dstAddr, uint32_t intf_idx){
	uint32_t dip = dstAddr.Get();
	m_rtTable[dip].push_back(intf_idx);
}

void NVSwitchNode::ClearTable(){
	m_rtTable.clear();
}

// This function can only be called in switch mode
bool NVSwitchNode::SwitchReceiveFromDevice(Ptr<NetDevice> device, Ptr<Packet> packet, CustomHeader &ch){
	SendToDev(packet, ch);
	return true;
}

void NVSwitchNode::SwitchNotifyDequeue(uint32_t ifIndex, uint32_t qIndex, Ptr<Packet> p){
	FlowIdTag t;
	p->PeekPacketTag(t);
	if (qIndex != 0){
		uint32_t inDev = t.GetFlowId();
		m_mmu->RemoveFromIngressAdmission(inDev, qIndex, p->GetSize());
		m_mmu->RemoveFromEgressAdmission(ifIndex, qIndex, p->GetSize());
		m_bytes[inDev][ifIndex][qIndex] -= p->GetSize();
	}
	m_txBytes[ifIndex] += p->GetSize();
	m_lastPktSize[ifIndex] = p->GetSize();
	m_lastPktTs[ifIndex] = Simulator::Now().GetTimeStep();
}
// for monitor
/**
 * outoput format:
 * time, sw_id, port_id, q_id, qlen, port_len
*/
void NVSwitchNode::PrintSwitchQlen(FILE* qlen_output){
	uint32_t n_dev = this->GetNDevices();
	// From port 0, not 1: nvswitches get no InternetStackHelper and therefore no loopback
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
 * time, sw_id, port_id, txBytes
*/
void NVSwitchNode::PrintSwitchBw(FILE* bw_output, uint32_t bw_mon_interval){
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
