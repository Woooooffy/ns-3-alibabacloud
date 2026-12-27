#include <cmath>
#include <ns3/simulator.h>
#include <algorithm>
#include <iomanip>
#include <functional>
#include <vector>
#include <ns3/simple-seq-ts-header.h>
#include <ns3/udp-header.h>
#include <ns3/ipv4-header.h>
#include "ns3/ppp-header.h"
#include "ns3/boolean.h"
#include "ns3/uinteger.h"
#include "ns3/double.h"
#include "ns3/data-rate.h"
#include "ns3/pointer.h"
#include "rdma-hw.h"
#include "ppp-header.h"
#include "qbb-header.h"
#include "cn-header.h"
#include "ns3/msccl-flow-id-header.h"
#ifdef NS3_MTP
#include "ns3/mtp-interface.h"
#endif
#include <iostream>	// debug

namespace ns3{

NS_OBJECT_ENSURE_REGISTERED(RdmaHw);
NS_LOG_COMPONENT_DEFINE("RdmaHw");

TypeId RdmaHw::GetTypeId (void)
{
	static TypeId tid = TypeId ("ns3::RdmaHw")
		.SetParent<Object> ()
		.AddAttribute("MinRate",
				"Minimum rate of a throttled flow",
				DataRateValue(DataRate("100Mb/s")),
				MakeDataRateAccessor(&RdmaHw::m_minRate),
				MakeDataRateChecker())
		.AddAttribute("Mtu",
				"Mtu.",
				UintegerValue(1000),
				MakeUintegerAccessor(&RdmaHw::m_mtu),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute ("CcMode",
				"which mode of DCQCN is running",
				UintegerValue(0),
				MakeUintegerAccessor(&RdmaHw::m_cc_mode),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("NACKGenerationInterval",
				"The NACK Generation interval",
				DoubleValue(500.0),
				MakeDoubleAccessor(&RdmaHw::m_nack_interval),
				MakeDoubleChecker<double>())
		.AddAttribute("L2ChunkSize",
				"Go-back-N rewind quantum, in bytes, used only when L2BackToZero is set: a "
				"loss rewinds both ends to a multiple of this rather than to the exact "
				"cumulative sequence number. 0 disables chunk mode. It no longer has any "
				"bearing on ack generation -- see AckEveryNPackets. If you do enable it, make "
				"it a multiple of the MTU, or the rewind lands mid-packet.",
				UintegerValue(0),
				MakeUintegerAccessor(&RdmaHw::m_chunk),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("L2AckInterval",
				"Acknowledgement mode: 0 disables acks entirely (the sender then infers "
				"completion from its own send completion). Any nonzero value enables them. "
				"This used to be a byte cadence as well; that role now belongs to "
				"AckEveryNPackets, because coalescing counts packets in real hardware and a "
				"byte threshold need not land on a packet -- or on a message -- boundary.",
				UintegerValue(0),
				MakeUintegerAccessor(&RdmaHw::m_ack_interval),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("AckEveryNPackets",
				"Mid-message ack coalescing: acknowledge at least every N in-order packets. "
				"The analogue of an HCA setting the BTH AckReq bit periodically inside a long "
				"message, and it exists for one reason -- to keep the sender's unacknowledged "
				"bytes under its window (RdmaQueuePair::IsWinBound), since snd_una only "
				"advances on an ack. An ack can trail its packet by up to N-1 packet-times, so "
				"RdmaFabricHelper sizes each window as BDP + N*MTU to cover that lag; a window "
				"of the bare BDP would stall every round trip at any N > 1. Progress never "
				"depends on N: the sender also sets AckReq on the packet that closes a message "
				"and on the packet that fills its window (RdmaHw::GetNxtPacket), so no N can "
				"deadlock. 0 leaves only those two. Ignored when L2AckInterval is 0.",
				UintegerValue(8),
				MakeUintegerAccessor(&RdmaHw::m_ackEveryNPkts),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("L2BackToZero",
				"Layer 2 go back to zero transmission.",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_backto0),
				MakeBooleanChecker())
		.AddAttribute("EwmaGain",
				"Control gain parameter which determines the level of rate decrease",
				DoubleValue(1.0 / 16),
				MakeDoubleAccessor(&RdmaHw::m_g),
				MakeDoubleChecker<double>())
		.AddAttribute ("RateOnFirstCnp",
				"the fraction of rate on first CNP",
				DoubleValue(1.0),
				MakeDoubleAccessor(&RdmaHw::m_rateOnFirstCNP),
				MakeDoubleChecker<double> ())
		.AddAttribute("ClampTargetRate",
				"Clamp target rate.",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_EcnClampTgtRate),
				MakeBooleanChecker())
		.AddAttribute("RPTimer",
				"The rate increase timer at RP in microseconds",
				DoubleValue(1500.0),
				MakeDoubleAccessor(&RdmaHw::m_rpgTimeReset),
				MakeDoubleChecker<double>())
		.AddAttribute("RateDecreaseInterval",
				"The interval of rate decrease check",
				DoubleValue(4.0),
				MakeDoubleAccessor(&RdmaHw::m_rateDecreaseInterval),
				MakeDoubleChecker<double>())
		.AddAttribute("FastRecoveryTimes",
				"The rate increase timer at RP",
				UintegerValue(5),
				MakeUintegerAccessor(&RdmaHw::m_rpgThreshold),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("AlphaResumInterval",
				"The interval of resuming alpha",
				DoubleValue(55.0),
				MakeDoubleAccessor(&RdmaHw::m_alpha_resume_interval),
				MakeDoubleChecker<double>())
		.AddAttribute("RateAI",
				"Rate increment unit in AI period",
				DataRateValue(DataRate("5Mb/s")),
				MakeDataRateAccessor(&RdmaHw::m_rai),
				MakeDataRateChecker())
		.AddAttribute("RateHAI",
				"Rate increment unit in hyperactive AI period",
				DataRateValue(DataRate("50Mb/s")),
				MakeDataRateAccessor(&RdmaHw::m_rhai),
				MakeDataRateChecker())
		.AddAttribute("VarWin",
				"Use variable window size or not",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_var_win),
				MakeBooleanChecker())
		.AddAttribute("FastReact",
				"Fast React to congestion feedback",
				BooleanValue(true),
				MakeBooleanAccessor(&RdmaHw::m_fast_react),
				MakeBooleanChecker())
		.AddAttribute("MiThresh",
				"Threshold of number of consecutive AI before MI",
				UintegerValue(5),
				MakeUintegerAccessor(&RdmaHw::m_miThresh),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("TargetUtil",
				"The Target Utilization of the bottleneck bandwidth, by default 95%",
				DoubleValue(0.95),
				MakeDoubleAccessor(&RdmaHw::m_targetUtil),
				MakeDoubleChecker<double>())
		.AddAttribute("UtilHigh",
				"The upper bound of Target Utilization of the bottleneck bandwidth, by default 98%",
				DoubleValue(0.98),
				MakeDoubleAccessor(&RdmaHw::m_utilHigh),
				MakeDoubleChecker<double>())
		.AddAttribute("RateBound",
				"Bound packet sending by rate, for test only",
				BooleanValue(true),
				MakeBooleanAccessor(&RdmaHw::m_rateBound),
				MakeBooleanChecker())
		.AddAttribute("RateTargeting",
				"Make per-message rate pacing accumulate credit (token-bucket shaper) so a qp "
				"reaches its target rate rather than only being upper-bounded. Default off "
				"preserves legacy reset-to-now pacing.",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_rateTargeting),
				MakeBooleanChecker())
		.AddAttribute("ExactPacing",
				"Carry the fraction of a nanosecond that rounding takes off a pacing gap over to the qp's next "
				"gap. Off, every gap is rounded down and a paced qp runs up to 0.1% above its rate.",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_exactPacing),
				MakeBooleanChecker())
		.AddAttribute("MaxMsgsInFlight",
				"How many messages a queue pair may have in flight at once, counting from the "
				"oldest unacknowledged message through the one it is currently sending. This is "
				"the transport's pipelining depth, and the analogue of NCCL's NCCL_STEPS ring "
				"slots: real hardware streams the next message's bytes out while earlier ones "
				"are still awaiting completion. 1 serializes messages, which leaves the wire "
				"idle for a full RTT at every message boundary. Only matters for a persistent qp "
				"that is given several messages at once (e.g. MSCCL pipelining); a qp carrying a "
				"single message behaves identically at any value.",
				UintegerValue(8),
				MakeUintegerAccessor(&RdmaHw::m_maxMsgsInFlight),
				MakeUintegerChecker<uint32_t>(1))
		.AddAttribute("PaceMaxCreditBytes",
				"Max banked catch-up burst for the accumulating rate-targeting pacer, in bytes "
				"(max_burst_sz analog). Only used when RateTargeting is true.",
				UintegerValue(8192),
				MakeUintegerAccessor(&RdmaHw::m_paceMaxCreditBytes),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("MultiRate",
				"Maintain multiple rates in HPCC",
				BooleanValue(true),
				MakeBooleanAccessor(&RdmaHw::m_multipleRate),
				MakeBooleanChecker())
		.AddAttribute("SampleFeedback",
				"Whether sample feedback or not",
				BooleanValue(false),
				MakeBooleanAccessor(&RdmaHw::m_sampleFeedback),
				MakeBooleanChecker())
		.AddAttribute("TimelyAlpha",
				"Alpha of TIMELY",
				DoubleValue(0.875),
				MakeDoubleAccessor(&RdmaHw::m_tmly_alpha),
				MakeDoubleChecker<double>())
		.AddAttribute("TimelyBeta",
				"Beta of TIMELY",
				DoubleValue(0.8),
				MakeDoubleAccessor(&RdmaHw::m_tmly_beta),
				MakeDoubleChecker<double>())
		.AddAttribute("TimelyTLow",
				"TLow of TIMELY (ns)",
				UintegerValue(50000),
				MakeUintegerAccessor(&RdmaHw::m_tmly_TLow),
				MakeUintegerChecker<uint64_t>())
		.AddAttribute("TimelyTHigh",
				"THigh of TIMELY (ns)",
				UintegerValue(500000),
				MakeUintegerAccessor(&RdmaHw::m_tmly_THigh),
				MakeUintegerChecker<uint64_t>())
		.AddAttribute("TimelyMinRtt",
				"MinRtt of TIMELY (ns)",
				UintegerValue(20000),
				MakeUintegerAccessor(&RdmaHw::m_tmly_minRtt),
				MakeUintegerChecker<uint64_t>())
		.AddAttribute("DctcpRateAI",
				"DCTCP's Rate increment unit in AI period",
				DataRateValue(DataRate("1000Mb/s")),
				MakeDataRateAccessor(&RdmaHw::m_dctcp_rai),
				MakeDataRateChecker())
		.AddAttribute("PintSmplThresh",
				"PINT's sampling threshold in rand()%65536",
				UintegerValue(65536),
				MakeUintegerAccessor(&RdmaHw::pint_smpl_thresh),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("GPUsPerServer",
				"the number of gpus in a server, used for routing",
				UintegerValue(1),
				MakeUintegerAccessor(&RdmaHw::m_gpus_per_server),
				MakeUintegerChecker<uint32_t>())
		.AddAttribute("TotalPauseTimes",
				"The number of pause times to simulate PFC pause due to PCIe",
				UintegerValue(0),
				MakeUintegerAccessor(&RdmaHw::m_total_pause_times),
				MakeUintegerChecker<uint64_t>())
		.AddAttribute("NVLS_enable",
				"NVLS enable info",
				UintegerValue(0),
				MakeUintegerAccessor(&RdmaHw::nvls_enable),
				MakeUintegerChecker<uint32_t>());
		;
	return tid;
}

RdmaHw::RdmaHw(){
}

void RdmaHw::enable_nvls() {
	nvls_enable = 1;
}

void RdmaHw::disable_nvls() {
	nvls_enable = 0;
}

void RdmaHw::add_nvswitch(uint32_t nvswitch_id) {
	nvswitch_set.insert(nvswitch_id);
}

void RdmaHw::SetNode(Ptr<Node> node){
	m_node = node;
}
void RdmaHw::Setup(QpCompleteCallback cb,SendCompleteCallback send_cb){
	tx_bytes.resize(m_nic.size());
	last_tx_bytes.resize(m_nic.size());
	for (uint32_t i = 0; i < m_nic.size(); i++){
		tx_bytes[i] = 0;
		last_tx_bytes[i] = 0;
		Ptr<QbbNetDevice> dev = m_nic[i].dev;
		if (dev == NULL)
			continue;
		// share data with NIC
		dev->m_rdmaEQ->m_qpGrp = m_nic[i].qpGrp;
		// setup callback
		dev->m_rdmaReceiveCb = MakeCallback(&RdmaHw::Receive, this);
        dev->m_rdmaSentCb = MakeCallback(&RdmaHw::SendPacketComplete, this);
        dev->m_rdmaLinkDownCb = MakeCallback(&RdmaHw::SetLinkDown, this);
		dev->m_rdmaPktSent = MakeCallback(&RdmaHw::PktSent, this);
		dev->m_rdmaUpdateTxBytes = MakeCallback(&RdmaHw::UpdateTxBytes, this);
		// config NIC
		dev->m_rdmaEQ->m_rdmaGetNxtPkt = MakeCallback(&RdmaHw::GetNxtPacket, this);
	}
	// setup qp complete callback
	m_qpCompleteCallback = cb;
    m_sendCompleteCallback = send_cb;
}
uint32_t ip_to_node_id(Ipv4Address ip) { return (ip.Get() >> 8) & 0xffff; }
// A qp uses one NIC for its whole life, as on real hardware: a verbs queue pair is bound to
// a device at creation and cannot migrate. The binding is resolved once, on the first call
// here, and cached on the qp -- every later call (TriggerTransmit, the ack and rate paths,
// ...) just reads it back, so the answer can never vary mid-connection.
uint32_t RdmaHw::GetNicIdxOfQp(Ptr<RdmaQueuePair> qp){
	if (qp->m_pinnedNicIdx != RdmaQueuePair::NIC_UNPINNED)
		return qp->m_pinnedNicIdx;

	// Which table holds this destination is decided by actual membership, not by a
	// src/m_gpus_per_server == dst/m_gpus_per_server guess. That guess assumes every NVSwitch
	// has the same GPU fan-out, which a heterogeneous fabric (e.g. dual_plane_hetero's 16-GPU
	// and 8-GPU NVSwitch groups) violates: a pair the guess calls "same server" can still have
	// its BFS-computed route sitting in m_rtTable rather than m_rtTable_nxthop_nvswitch, and
	// querying the wrong table hits an empty vector and asserts. rdma-fabric-helper.cc's
	// Build() already documents GPUsPerServer as a perf hint, not a routing-correctness input.
	uint32_t dip = qp->dip.Get();
	// A NIC the schedule dictates onto the fabric toward a GPU behind the same NVSwitch (a
	// ForestColl tree edge gpu -> ib -> gpu inside one box, or a leg of an in-switch reduction
	// whose contributor shares the receiver's NVSwitch) is taken as asked when it is also a
	// shortest-path fabric next hop. NicCandidates prefers the NVSwitch for such a pair, so
	// without this the qp silently went over NVLink: the switch holding the reduction never saw
	// that contributor and the receiver took its raw stream as the summed one.
	if (qp->m_requestedNicIdx != RdmaQueuePair::NIC_UNPINNED){
		auto net = m_rtTable.find(dip);
		if (net != m_rtTable.end()
				&& std::find(net->second.begin(), net->second.end(), (int) qp->m_requestedNicIdx) != net->second.end()){
			qp->m_pinnedNicIdx = qp->m_requestedNicIdx;
			return qp->m_pinnedNicIdx;
		}
	}
	qp->m_pinnedNicIdx = ResolveNic(qp, NicCandidates(dip));
	return qp->m_pinnedNicIdx;
}

// Binds a new qp to one of the equal-cost NICs BFS computed toward its destination.
//
// qp->m_requestedNicIdx is the NIC the schedule dictates, when there is one (AlgoTopology
// derives it from the switch JSON: the NIC facing the plane whose switches actually hold
// this connection's flow rules -- see MscclChannel::SetupRdmaSendPeer). Otherwise NICs are
// handed out round-robin, which is what a real collective library does: it assigns each
// connection a rail by topology, deliberately and evenly, rather than hashing. Hashing was
// the previous behavior and is not modeled anymore -- on a node with only two fabric NICs a
// per-connection coin flip leaves the busiest NIC ~35% over the mean, an artifact of the
// model rather than anything hardware does.
uint32_t RdmaHw::ResolveNic(Ptr<RdmaQueuePair> qp, const std::vector<int>& candidates){
	// NS_ASSERT compiles out in optimized builds, so this needs a real guard: the round-robin
	// below would otherwise take a modulus by zero.
	NS_ASSERT_MSG(candidates.size() > 0, "We assume at least one NIC is alive");
	if (candidates.empty()) return 0;
	if (candidates.size() == 1)
		return candidates[0]; // no choice to make, and no reason to disturb the rotation

	if (qp->m_requestedNicIdx != RdmaQueuePair::NIC_UNPINNED){
		if (std::find(candidates.begin(), candidates.end(), (int) qp->m_requestedNicIdx) != candidates.end())
			return qp->m_requestedNicIdx;
		NS_LOG_WARN("RdmaHw on node " << m_node->GetId() << ": qp to " << qp->dip
			<< " asks for NIC " << qp->m_requestedNicIdx << ", which is not an equal-cost next "
			<< "hop toward that destination; falling back to round-robin. The switch JSON's "
			<< "ingress port for this connection likely disagrees with the built topology.");
	}
	// Node-global rotation, not per-destination: the point is to spread this node's
	// connections evenly over its own NICs, and a per-destination counter would restart at
	// zero for every peer and pile every connection onto the first NIC.
	return candidates[m_nicRoundRobin++ % candidates.size()];
}
// The equal-cost next-hop NICs toward `dip`, preferring the NVSwitch.
//
// BFS records a next hop only when it is exactly one hop closer to the destination, so every
// entry in either table is already on a shortest path and choosing between them can never
// lengthen the route. For two GPUs behind the same NVSwitch BOTH tables get populated --
// gpu->nvswitch->gpu and gpu->leaf->gpu are both two hops -- so the tie has to be broken here,
// and it must be broken toward the NVSwitch: that is the intra-node interconnect (1800 GBps in
// dual_plane_hetero, ~36x a 400 Gbps fabric link), and a collective's schedule assumes intra-node
// transfers never touch the fabric at all. Preferring m_rtTable instead silently pushed every
// same-NVSwitch transfer out onto the network.
const std::vector<int>& RdmaHw::NicCandidates(uint32_t dip){
	static const std::vector<int> empty;
	auto nvs = m_rtTable_nxthop_nvswitch.find(dip);
	if (nvs != m_rtTable_nxthop_nvswitch.end() && !nvs->second.empty()) return nvs->second;
	auto net = m_rtTable.find(dip);
	if (net != m_rtTable.end() && !net->second.empty()) return net->second;
	NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
	return empty;
}

bool RdmaHw::GetNicsToward(Ipv4Address dip, std::vector<int>& out){
	out.clear();
	const std::vector<int>& c = NicCandidates(dip.Get());
	out = c;
	return !out.empty();
}
uint64_t RdmaHw::GetQpKey(uint32_t dip, uint16_t sport, uint16_t pg){
	return ((uint64_t)dip << 32) | ((uint64_t)sport << 16) | (uint64_t)pg;
}
Ptr<RdmaQueuePair> RdmaHw::GetQp(uint32_t dip, uint16_t sport, uint16_t pg){
	uint64_t key = GetQpKey(dip, sport, pg);
	auto it = m_qpMap.find(key);
	if (it != m_qpMap.end())
		return it->second;
	return NULL;
}
Ptr<RdmaQueuePair> RdmaHw::AddQueuePair(uint32_t src, uint32_t dest, uint64_t tag, uint64_t size, uint16_t pg, Ipv4Address sip, Ipv4Address dip, uint16_t sport, uint16_t dport, uint32_t win, uint64_t baseRtt, uint32_t mscclFlowId, Callback<void> notifyAppFinish, Callback<void> notifyAppSent, uint8_t* srcDataPtr, bool autoClose, uint32_t pinnedNic, const RdmaMulticastSpec* mcast){
	// create qp
	Ptr<RdmaQueuePair> qp = CreateObject<RdmaQueuePair>(pg, sip, dip, sport, dport);
	if (mcast){
		// Bound outright, before GetNicIdxOfQp below runs: ResolveNic would check the request
		// against the routes toward `dip`, which is a single receiver and can even be reached
		// over NVLink, while the tree leaves by the NIC facing its root switch.
		if (mcast->memberIps.size() < 2)
			NS_FATAL_ERROR("RdmaHw on node " << m_node->GetId() << ": a multicast qp needs at least two receivers.");
		if (pinnedNic == RdmaQueuePair::NIC_UNPINNED || pinnedNic >= m_nic.size())
			NS_FATAL_ERROR("RdmaHw on node " << m_node->GetId() << ": multicast qp (sport " << sport
				<< ") has no usable NIC (" << pinnedNic << "); it must leave by the NIC facing its tree's root,"
				<< " which the switch JSON pins (needs --nicSel=schedule).");
		qp->m_pinnedNicIdx = pinnedNic;
		qp->m_mcastMemberIps = mcast->memberIps;
		qp->m_mcastAcked.assign(mcast->memberIps.size(), 0);
		qp->m_mcastNakHeld.assign(mcast->memberIps.size(), 0);
		qp->m_mcastNakSeq.assign(mcast->memberIps.size(), 0);
		qp->m_noAck = mcast->noAck;
		m_mcastQpByPort[GetMcastPortKey(sport, pg)] = qp;
		m_mcastStats.qps++;
		m_mcastStats.members += mcast->memberIps.size();
		if (mcast->noAck) m_mcastStats.udQps++;
	}
	// Must be set before the GetNicIdxOfQp below, which is what actually resolves and caches
	// this qp's NIC binding: that call places the qp in a NIC's queue-pair group and seeds
	// m_rate/m_max_rate from the chosen device. NIC_UNPINNED here means "no scheduled NIC",
	// and ResolveNic then takes the next one in this node's round-robin rotation.
	qp->m_requestedNicIdx = pinnedNic;
	qp->SetSrc(src);
	qp->SetDest(dest);
	qp->SetTag(tag);
	qp->SetMscclFlowId(mscclFlowId);
	qp->SetWin(win);
	qp->SetBaseRtt(baseRtt);
	qp->SetVarWin(m_var_win);
	qp->m_pacerAccumulate = m_rateTargeting; // must be set before any PushMessage below
	qp->m_maxMsgsInFlight = m_maxMsgsInFlight;
	qp->m_autoClose = autoClose;
	// size == 0 is used to eagerly establish a persistent connection (see
	// MscclChannel::SetupRdmaSendPeer) with no message queued yet; a non-persistent caller
	// (e.g. RdmaClient) or the first message of a persistent connection instead pushes here.
	if (size != 0){
		qp->PushMessage(size, srcDataPtr, mscclFlowId, notifyAppFinish, notifyAppSent);
	}
	// add qp
	uint32_t nic_idx = GetNicIdxOfQp(qp);

	// std::cout << "src is: " << src << ", dst is: " << dest <<  ", nic_idx: " << nic_idx << ", and the m_nic size is: " << m_nic.size() << std::endl;
	// Assign the qp to specific qbbnetdevice
	m_nic[nic_idx].qpGrp->AddQp(qp);
	uint64_t key = GetQpKey(dip.Get(), sport, pg);
	m_qpMap[key] = qp;
	qp_cnp[key] = 0;
	last_qp_cnp[key] = 0;
	last_qp_rate[key] = 0;

	// set init variables
	DataRate m_bps = m_nic[nic_idx].dev->GetDataRate();
	qp->m_rate = m_bps;
	qp->m_max_rate = m_bps;
	if (m_cc_mode == 1){
		qp->mlx.m_targetRate = m_bps;
	}else if (m_cc_mode == 3){
		qp->hp.m_curRate = m_bps;
		if (m_multipleRate){
			for (uint32_t i = 0; i < IntHeader::maxHop; i++)
				qp->hp.hopState[i].Rc = m_bps;
		}
	}else if (m_cc_mode == 7){
		qp->tmly.m_curRate = m_bps;
	}else if (m_cc_mode == 10){
		qp->hpccPint.m_curRate = m_bps;
	}
	// NVLS settings
	if(nvls_enable == 1) qp->nvls_enable = 1;
	else qp->nvls_enable = 0;
	// Notify Nic
	m_nic[nic_idx].dev->NewQp(qp);
	return qp;
}

void RdmaHw::TriggerTransmit(Ptr<RdmaQueuePair> qp){
	uint32_t nic_idx = GetNicIdxOfQp(qp);
	m_nic[nic_idx].dev->TriggerTransmit();
}

void RdmaHw::DeleteQueuePair(Ptr<RdmaQueuePair> qp){
	// remove qp from the m_qpMap
	uint64_t key = GetQpKey(qp->dip.Get(), qp->sport, qp->m_pg);
	m_qpMap.erase(key);
	if (qp->IsMulticast()) m_mcastQpByPort.erase(GetMcastPortKey(qp->sport, qp->m_pg));
	qp_cnp.erase(key);
	last_qp_cnp.erase(key);
	last_qp_rate.erase(key);
}

Ptr<RdmaRxQueuePair> RdmaHw::GetRxQp(uint32_t sip, uint32_t dip, uint16_t sport, uint16_t dport, uint16_t pg, bool create){
    uint64_t key = ((uint64_t)dip << 32) | ((uint64_t)pg << 16) | (uint64_t)dport;
    #ifdef NS3_MTP
    MtpInterface::explicitCriticalSection cs;
    #endif
    auto it = m_rxQpMap.find(key);
    if (it != m_rxQpMap.end()){
        #ifdef NS3_MTP
        cs.ExitSection();
        #endif
        return it->second;
    }
    if (create){
        // create new rx qp
        Ptr<RdmaRxQueuePair> q = CreateObject<RdmaRxQueuePair>();
        // init the qp
        q->sip = sip;
        q->dip = dip;
        q->sport = sport;
        q->dport = dport;
        q->m_ecn_source.qIndex = pg;
        // store in map
        m_rxQpMap[key] = q;
        #ifdef NS3_MTP
        cs.ExitSection();
        #endif
        return q;
    }
    #ifdef NS3_MTP
    cs.ExitSection();
    #endif
    return NULL;
}

uint32_t RdmaHw::GetNicIdxOfRxQp(Ptr<RdmaRxQueuePair> q){
	// BUG就出现在这里了，首先要判断m_rtTable[q->dip]是否存在，若不存在就去判断m_rtTable_nxthop_nvswitch是否存在，如果都不存在，那么就输出错误
	// auto &v = m_rtTable[q->dip];

	// Same NVSwitch-first rule as the data path (see NicCandidates): the reverse direction of a
	// connection must use the same interconnect the data came in on, or an intra-node transfer's
	// acks would leak onto the fabric.
	{
		const std::vector<int>& v = NicCandidates(q->dip);
		if (v.size() > 0) return v[q->GetHash() % v.size()];
	}
	NS_ASSERT_MSG(false, "We assume at least one NIC is alive");
	return 0;

}
void RdmaHw::DeleteRxQp(uint32_t dip, uint16_t pg, uint16_t dport){
	uint64_t key = ((uint64_t)dip << 32) | ((uint64_t)pg << 16) | (uint64_t)dport;
	m_rxQpMap.erase(key);
}

int RdmaHw::SendPacketComplete(Ptr<Packet> p, CustomHeader &ch)
{
	uint16_t qIndex = ch.udp.pg;
	uint16_t port = ch.udp.sport;
	uint32_t seq = ch.udp.seq;
	// uint8_t cnp = (ch.flags >> qbbHeader::FLAG_CNP) & 1;
	// int i;
	Ptr<RdmaQueuePair> qp = GetQp(ch.dip, port, qIndex);
	if (qp == NULL)
	{
		return 0;
	}
	uint32_t nic_idx = GetNicIdxOfQp(qp);
	Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;
	SendComplete(qp);

	if (m_ack_interval == 0 || qp->m_noAck){
		// No-ack mode: the receiver never sends an Ack back (see
		// ReceiverCheckSeq), so infer completion locally from this node's own
		// send completion instead of waiting for one. A UD multicast qp behaves this way
		// even with acks on for everyone else.
		ch.SetMscclFlowIdPresent(qp->m_emitFlowIdHdr); // same correction as ReceiveUdp; qp is this packet's own sender
		uint32_t payload_size = p->GetSize() - ch.GetSerializedSize();
		qp->Acknowledge(seq + payload_size);
		while (!qp->m_messages.empty() && qp->IsCurMessageFinished()){
			QpCompleteMessage(qp);
		}
		if (qp->m_autoClose && qp->IsFinished()){
			QpComplete(qp);
		}
	}

	// The packet that ended a message is on the wire (see GetNxtPacket). A NIC serializes one
	// packet at a time and a qp keeps to one NIC, so this is that packet.
	if (!qp->m_sentNotify.IsNull()){
		Callback<void> notify = qp->m_sentNotify;
		qp->m_sentNotify = Callback<void>();
		notify();
	}
	return 0;
}

void RdmaHw::SendComplete(Ptr<RdmaQueuePair> qp)
{
	NS_ASSERT(!m_sendCompleteCallback.IsNull());

	m_sendCompleteCallback(qp);
}

int RdmaHw::ReceiveUdp(Ptr<Packet> p, CustomHeader &ch){
	uint8_t ecnbits = ch.GetIpv4EcnBits();

	// TODO find corresponding rx queue pair
	Ptr<RdmaRxQueuePair> rxQp = GetRxQp(ch.dip, ch.sip, ch.udp.dport, ch.udp.sport, ch.udp.pg, true);
	// Must precede every use of ch.GetSerializedSize() below: whether this connection's packets
	// carry a MscclFlowIdHeader is not detectable from the wire, so the parse assumed the field
	// was present and the rx qp is the only thing that knows better. Hence the lookup moved
	// above the payload sizing -- it reads nothing the sizing produces.
	ch.SetMscclFlowIdPresent(rxQp->m_expectFlowIdHdr);
	uint32_t payload_size = p->GetSize() - ch.GetSerializedSize();
	if (ecnbits != 0){
		rxQp->m_ecn_source.ecnbits |= ecnbits;
		rxQp->m_ecn_source.qfb++;
	}
	rxQp->m_ecn_source.total++;

	int x = ReceiverCheckSeq(ch.udp.seq, rxQp, payload_size, ch.udp.ackReq != 0);
	if (!rxQp->m_mergedWith.empty()){
		// An in-switch reduction's summed packet: the same bytes of every contributor's stream, so
		// each contributor's rx qp takes it in step. Nothing can resend one part of a merged packet,
		// so a gap or duplicate is fatal rather than NAKed.
		if (x != 1 && x != 5){
			NS_FATAL_ERROR("RdmaHw on node " << m_node->GetId() << ": in-switch reduced stream from "
				<< Ipv4Address(ch.sip) << " sport " << ch.udp.sport << " delivered seq " << ch.udp.seq << " where seq "
				<< rxQp->ReceiverNextExpectedSeq << " was " << (x == 3 ? "already received" : "expected")
				<< ". In-switch reduction assumes a lossless fabric.");
		}
		for (RdmaRxQueuePair* m : rxQp->m_mergedWith){
			const int y = ReceiverCheckSeq(ch.udp.seq, m, payload_size, ch.udp.ackReq != 0);
			if (y != x){
				NS_FATAL_ERROR("RdmaHw on node " << m_node->GetId() << ": the contributors of an in-switch reduction are out"
					<< " of step: seq " << ch.udp.seq << " arrived on the connection from " << Ipv4Address(ch.sip)
					<< ", but the one from " << Ipv4Address(m->dip) << " sport " << m->dport << " expected seq "
					<< m->ReceiverNextExpectedSeq << ".");
			}
		}
	}

	// rx-flow completion: fire per-packet copy callback and count down bytes. Registered
	// directly on this rx qp (eagerly, at connection setup -- see
	// MscclChannel::SetupRdmaSendPeer), so uniqueness comes for free from the rx-qp lookup
	// above instead of a second, independently-keyed table. No byte-count/completion
	// bookkeeping here; all of that lives in the application layer
	// (MscclChannel::OnBytesArrivedFromPeer).
	if ((x == 1 || x == 5) && rxQp->m_perPktFn) { // in-order delivery
		// extract payload from packet: CopyData writes all bytes (headers+payload)
		// into tmp; payload starts at ch.GetSerializedSize()
		uint32_t headerSize = ch.GetSerializedSize();
		std::vector<uint8_t> tmp(p->GetSize());
		p->CopyData(tmp.data(), p->GetSize());
		rxQp->m_perPktFn(tmp.data() + headerSize, payload_size, ch.udp.seq);
	}

	if (x == 1 || x == 2){ //generate ACK or NACK
		SendRxAck(rxQp, x, ch, ecnbits, ch.sip, ch.udp.sport);
		// An in-switch reduction acks every contributor: each one's window, message slots and
		// completions advance on its own connection's acks.
		for (RdmaRxQueuePair* m : rxQp->m_mergedWith) SendRxAck(m, x, ch, ecnbits, m->dip, m->dport);
	}
	return 0;
}

// The ACK or NACK (x = ReceiverCheckSeq's 1 or 2) of a data packet `ch` that rxQp took, to the
// sender at `senderIp` whose connection's source port is `senderSport`.
void RdmaHw::SendRxAck(Ptr<RdmaRxQueuePair> rxQp, int x, CustomHeader &ch, uint8_t ecnbits, uint32_t senderIp, uint16_t senderSport){
	{
		qbbHeader seqh;
		seqh.SetSeq(rxQp->ReceiverNextExpectedSeq);
		seqh.SetPG(ch.udp.pg);
		seqh.SetSport(ch.udp.dport);
		seqh.SetDport(senderSport);
		seqh.SetIntHeader(ch.udp.ih);
		if (ecnbits)
			seqh.SetCnp();

		Ptr<Packet> newp = Create<Packet>(std::max(60-14-20-(int)seqh.GetSerializedSize(), 0));
		newp->AddHeader(seqh);

		Ipv4Header head;	// Prepare IPv4 header
		head.SetDestination(Ipv4Address(senderIp));
		// A multicast stream's packets all carry one receiver's address, so echoing ch.dip would
		// make every receiver's ack look like that one's; the sender aggregates by source.
		head.SetSource(Ipv4Address(rxQp->m_ackFromSelf ? rxQp->sip : ch.dip));
		head.SetProtocol(x == 1 ? 0xFC : 0xFD); //ack=0xFC nack=0xFD
		head.SetTtl(64);
		head.SetPayloadSize(newp->GetSize());
		head.SetIdentification(rxQp->m_ipid++);
		// GPU receives the packet and generate ACK with NVLS tag
		if(ch.m_tos == 4) head.SetTos(4);

		newp->AddHeader(head);
		AddHeader(newp, 0x800);	// Attach PPP header
		uint32_t sip = senderIp;
		uint32_t sid = (sip >> 8) & 0xffff;
		uint32_t dip = ch.dip;
		uint32_t did = (dip >> 8) & 0xffff;
		(void) sid;
		// send
		uint32_t nic_idx = GetNicIdxOfRxQp(rxQp);
		m_nic[nic_idx].dev->RdmaEnqueueHighPrioQ(newp);
		// 发送给目标 NVSwitch 的报文
		if(did == m_node->GetId() && m_node->GetNodeType() == 2 && ch.m_tos == 4) m_nic[nic_idx].dev->SwitchAsHostSend();
		else m_nic[nic_idx].dev->TriggerTransmit();
	}
}

void RdmaHw::MergeRxQps(const std::vector<Ptr<RdmaRxQueuePair>>& members){
	for (const Ptr<RdmaRxQueuePair>& q : members){
		q->m_mergedWith.clear();
		for (const Ptr<RdmaRxQueuePair>& o : members)
			if (o != q) q->m_mergedWith.push_back(PeekPointer(o));
	}
}

int RdmaHw::ReceiveCnp(Ptr<Packet> p, CustomHeader &ch){
	// QCN on NIC
	// This is a Congestion signal
	// Then, extract data from the congestion packet.
	// We assume, without verify, the packet is destinated to me
	uint32_t qIndex = ch.cnp.qIndex;
	if (qIndex == 1){		//DCTCP
		return 0;
	}
	uint16_t udpport = ch.cnp.fid; // corresponds to the sport
	uint8_t ecnbits = ch.cnp.ecnBits;
	uint16_t qfb = ch.cnp.qfb;
	uint16_t total = ch.cnp.total;

	uint32_t i;
	// get qp
	Ptr<RdmaQueuePair> qp = GetQp(ch.sip, udpport, qIndex);
	if (qp == NULL)
		std::cout << "ERROR: QCN NIC cannot find the flow\n";
	// get nic
	uint32_t nic_idx = GetNicIdxOfQp(qp);
	Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;

	if (qp->m_rate == 0)			//lazy initialization
	{
		qp->m_rate = dev->GetDataRate();
		if (m_cc_mode == 1){
			qp->mlx.m_targetRate = dev->GetDataRate();
		}else if (m_cc_mode == 3){
			qp->hp.m_curRate = dev->GetDataRate();
			if (m_multipleRate){
				for (uint32_t i = 0; i < IntHeader::maxHop; i++)
					qp->hp.hopState[i].Rc = dev->GetDataRate();
			}
		}else if (m_cc_mode == 7){
			qp->tmly.m_curRate = dev->GetDataRate();
		}else if (m_cc_mode == 10){
			qp->hpccPint.m_curRate = dev->GetDataRate();
		}
	}
	return 0;
}

int RdmaHw::ReceiveAck(Ptr<Packet> p, CustomHeader &ch){
	uint16_t qIndex = ch.ack.pg;
	uint16_t port = ch.ack.dport;
	uint64_t seq = ch.ack.seq;
	uint8_t cnp = (ch.ack.flags >> qbbHeader::FLAG_CNP) & 1;


	int i;
	Ptr<RdmaQueuePair> qp = GetQp(ch.sip, port, qIndex);
	if (qp == NULL){
		// A multicast qp is in m_qpMap under one receiver's address only; the others' acks
		// find it by port (see m_mcastQpByPort).
		auto mit = m_mcastQpByPort.find(GetMcastPortKey(port, qIndex));
		if (mit == m_mcastQpByPort.end()) return 0;
		qp = mit->second;
	}

	uint32_t nic_idx = GetNicIdxOfQp(qp);
	Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;
	// Whether to rewind the qp (go-back-N to snd_una). For a unicast, on every NACK. For a
	// multicast, when a receiver that NAKed is the slowest one -- which may be decided by a
	// different receiver's plain ack, the one that leaves the NAKing receiver behind.
	bool rewind = (ch.l3Prot == 0xFD);
	if (m_ack_interval == 0)
		std::cout << "ERROR: shouldn't receive ack\n";
	else {
		const uint64_t ackSeq = m_backto0 ? seq / m_chunk * m_chunk : seq;
		if (qp->IsMulticast()){
			// Sender-side ack aggregation: snd_una becomes the minimum over the receivers.
			const bool isNak = (ch.l3Prot == 0xFD);
			if (!qp->AcknowledgeMember(ch.sip, ackSeq, isNak, rewind)){
				NS_LOG_WARN("RdmaHw on node " << m_node->GetId() << ": ack for multicast qp (sport " << port
					<< ") from " << Ipv4Address(ch.sip) << ", which is not one of its receivers; ignored.");
				return 0;
			}
			if (isNak) m_mcastStats.naks++;
			else m_mcastStats.acks++;
			if (isNak && !rewind) m_mcastStats.naksHeld++;
			if (rewind) m_mcastStats.rewinds++;
		} else {
			qp->Acknowledge(ackSeq);
		}
		while (!qp->m_messages.empty() && qp->IsCurMessageFinished()){
			QpCompleteMessage(qp);
		}
		if (qp->m_autoClose && qp->IsFinished()){
			QpComplete(qp);
		}
	}
	if (rewind) // NACK (or, on a multicast qp, a held NACK whose receiver is now the slowest)
		RecoverQueue(qp);

	// handle cnp
	if (cnp){
		uint64_t key = GetQpKey(qp->dip.Get(), qp->sport, qp->m_pg);
		qp_cnp[key]++; // update for the number of cnp this qp has received
		if (m_cc_mode == 1){ // mlx version
			cnp_received_mlx(qp);
		}
	}

	if (m_cc_mode == 3){
		HandleAckHp(qp, p, ch);
	}else if (m_cc_mode == 7){
		HandleAckTimely(qp, p, ch);
	}else if (m_cc_mode == 8){
		HandleAckDctcp(qp, p, ch);
	}else if (m_cc_mode == 10){
		HandleAckHpPint(qp, p, ch);
	}
	uint32_t sip = ch.sip;
	uint32_t sid = (sip >> 8) & 0xffff;
	uint32_t dip = ch.dip;
	uint32_t did = (dip >> 8) & 0xffff;
	// ACK may advance the on-the-fly window, allowing more packets to send
	if(did == m_node->GetId() && m_node->GetNodeType() == 2) m_nic[nic_idx].dev->SwitchAsHostSend();
	else m_nic[nic_idx].dev->TriggerTransmit();
	//std:://cout << "ack triggere transmitted\n";
	return 0;
}

int RdmaHw::Receive(Ptr<Packet> p, CustomHeader &ch){
	if (ch.l3Prot == 0x11){ // UDP
		ReceiveUdp(p, ch);
	}else if (ch.l3Prot == 0xFF){ // CNP
		ReceiveCnp(p, ch);
	}else if (ch.l3Prot == 0xFD){ // NACK
		ReceiveAck(p, ch);
	}else if (ch.l3Prot == 0xFC){ // ACK
		ReceiveAck(p, ch);
	}
	return 0;
}

// Two independent reasons to acknowledge, mirroring the two cases in which an InfiniBand
// requester sets the BTH AckReq bit.
//
// `ackReq` is the mandatory one: the sender marks the packet that closes a message, and that
// ack is what retires the message. (It also marks the packet that fills its window -- the
// other point at which it cannot continue without an ack; see GetNxtPacket.) Retirement is load-bearing three times over -- it advances
// snd_una (window credit), it frees a slot against m_maxMsgsInFlight (RdmaQueuePair::
// GetSendingMessage returns nullptr once the scan reaches the limit, so the qp goes ineligible
// until something retires), and it fires notifyAppFinish, which is how the collective makes
// progress. A cadence alone cannot cover it: if the cadence exceeds what m_maxMsgsInFlight
// messages are worth, the sender fills every slot before the receiver ever reaches it, nothing
// retires, no further bytes are sent, and so no ack is ever provoked -- a deadlock, not a
// slowdown. This is exactly why the spec makes AckReq-on-last-packet mandatory.
//
// The packet counter is the discretionary one, and its only job is to stop snd_una lagging far
// enough behind snd_nxt inside one long message that the window gates. See AckEveryNPackets.
int RdmaHw::ReceiverCheckSeq(uint64_t seq, Ptr<RdmaRxQueuePair> q, uint32_t size, bool ackReq){
	uint64_t expected = q->ReceiverNextExpectedSeq;
	if (seq == expected){
		q->ReceiverNextExpectedSeq = expected + size;
		if (m_ack_interval == 0 || q->m_noAck){
			// No-ack mode: never generate a periodic Ack; the sender infers
			// completion locally from its own send completion instead.
			return 5;
		}
		q->m_pktsSinceAck++;
		if (ackReq || (m_ackEveryNPkts > 0 && q->m_pktsSinceAck >= m_ackEveryNPkts)){
			q->m_pktsSinceAck = 0;
			return 1; //Generate ACK
		}
		return 5;
	} else if (seq > expected && q->m_noAck) {
		// UD multicast: nothing will resend the missing bytes, so this stream can never complete
		// and the recv step waiting on it hangs (or trips MscclChannel::Close's pending-recv
		// check). Say so where it happens, once per receiver, instead of leaving only the hang.
		if (!q->m_gapReported){
			q->m_gapReported = true;
			RdmaHw::m_mcastStats.udGaps++;
			printf("%lu node %u: UD multicast receive gap from %u.%u.%u.%u sport %u: expected seq %lu, got %lu."
				" UD assumes a lossless fabric, so the lost bytes are never resent.\n",
				(unsigned long) Simulator::Now().GetTimeStep(), m_node->GetId(),
				(q->dip >> 24) & 0xff, (q->dip >> 16) & 0xff, (q->dip >> 8) & 0xff, q->dip & 0xff,
				(unsigned) q->dport, (unsigned long) expected, (unsigned long) seq);
			fflush(stdout);
		}
		return 4; // neither delivered nor acknowledged
	} else if (seq > expected) {
		// Generate NACK
		if (Simulator::Now() >= q->m_nackTimer || q->m_lastNACK != expected){
			q->m_nackTimer = Simulator::Now() + MicroSeconds(m_nack_interval);
			q->m_lastNACK = expected;
			// A NACK carries the cumulative sequence number just as an Ack does, so it
			// resets the coalescing counter for the same reason returning 1 does.
			q->m_pktsSinceAck = 0;
			if (m_backto0){
				q->ReceiverNextExpectedSeq = q->ReceiverNextExpectedSeq / m_chunk*m_chunk;
			}
			return 2;
		}else
			return 4;
	}else {
		// Duplicate.
		return 3;
	}
}
void RdmaHw::AddHeader (Ptr<Packet> p, uint16_t protocolNumber){
	PppHeader ppp;
	ppp.SetProtocol (EtherToPpp (protocolNumber));
	p->AddHeader (ppp);
}
uint16_t RdmaHw::EtherToPpp (uint16_t proto){
	switch(proto){
		case 0x0800: return 0x0021;   //IPv4
		case 0x86DD: return 0x0057;   //IPv6
		default: NS_ASSERT_MSG (false, "PPP Protocol number not defined!");
	}
	return 0;
}

void RdmaHw::RecoverQueue(Ptr<RdmaQueuePair> qp){
	qp->snd_nxt = qp->snd_una;
}

void RdmaHw::QpCompleteMessage(Ptr<RdmaQueuePair> qp){
	qp->FinishMessage();
}

void RdmaHw::QpComplete(Ptr<RdmaQueuePair> qp){
	NS_ASSERT(!m_qpCompleteCallback.IsNull());
	if (m_cc_mode == 1){
		Simulator::Cancel(qp->mlx.m_eventUpdateAlpha);
		Simulator::Cancel(qp->mlx.m_eventDecreaseRate);
		Simulator::Cancel(qp->mlx.m_rpTimer);
	}

	// This callback will log info
	// It may also delete the rxQp on the receiver
	m_qpCompleteCallback(qp);

	// any messages still queued (shouldn't normally happen -- autoClose-triggered teardown
	// only fires once the queue is empty, and an explicit CloseQueuePair call is the
	// caller's responsibility to make only once its own bookkeeping is done) are drained
	// here so their callbacks still fire rather than being silently dropped.
	while (!qp->m_messages.empty()){
		qp->FinishMessage();
	}

	qp->m_closed = true;

	// delete the qp
	DeleteQueuePair(qp);
}

void RdmaHw::CloseQueuePair(Ptr<RdmaQueuePair> qp){
	QpComplete(qp);
}

void RdmaHw::SetLinkDown(Ptr<QbbNetDevice> dev){
	printf("RdmaHw: node:%u a link down\n", m_node->GetId());
}

void RdmaHw::AddTableEntry(Ipv4Address &dstAddr, uint32_t intf_idx, bool is_nvswitch){
	uint32_t dip = dstAddr.Get();
	if(is_nvswitch == false)
		m_rtTable[dip].push_back(intf_idx);
	else {
		m_rtTable_nxthop_nvswitch[dip].push_back(intf_idx);
	}
}

void RdmaHw::ClearTable(){
	m_rtTable.clear();
	m_rtTable_nxthop_nvswitch.clear();
}

void RdmaHw::RedistributeQp(){
	// clear old qpGrp
	for (uint32_t i = 0; i < m_nic.size(); i++){
		if (m_nic[i].dev == NULL)
			continue;
		m_nic[i].qpGrp->Clear();
	}

	// redistribute qp
	for (auto &it : m_qpMap){
		Ptr<RdmaQueuePair> qp = it.second;
		uint32_t nic_idx = GetNicIdxOfQp(qp);
		m_nic[nic_idx].qpGrp->AddQp(qp);
		// Notify Nic
		m_nic[nic_idx].dev->ReassignedQp(qp);
	}
}

Ptr<Packet> RdmaHw::GetNxtPacket(Ptr<RdmaQueuePair> qp){
	const uint64_t bytesLeftInMsg = qp->GetBytesLeft();
	uint64_t payload_size = bytesLeftInMsg;
	if ((uint64_t)m_mtu < payload_size)
		payload_size = m_mtu;
	// AckReq (InfiniBand BTH bit A): does this packet close the message it belongs to?
	// GetBytesLeft is deliberately capped at the *sending* message's end, so a packet never
	// straddles a boundary and this comparison is exact. The receiver must acknowledge such a
	// packet -- that ack is what retires the message, releasing window credit, an in-flight
	// message slot, and the application's completion callback. See ReceiverCheckSeq.
	const bool lastPktOfMsg = (payload_size == bytesLeftInMsg);
	// ...or is it the last packet this qp can send before its window gates? A real requester
	// sets AckReq when it is about to run out of credit, not only at message end: the sender
	// knows it is about to stall, the receiver's coalescing counter does not. Without this,
	// AckEveryNPackets * MTU > window deadlocks inside any message longer than the window --
	// the receiver never counts N packets, the message-closing packet is never sent, and
	// snd_una never moves again. snd_nxt advances below, so on-the-fly plus this packet is
	// exactly what IsWinBound will see next. Acks off: the receiver ignores AckReq and the
	// window never gates, so leave the bit alone and keep no-ack runs bit-identical.
	bool fillsWindow = false;
	if (m_ack_interval != 0 && !qp->m_noAck){
		const uint64_t w = qp->GetWin();
		fillsWindow = w != 0 && qp->GetOnTheFly() + payload_size >= w;
		m_ackReqStats.dataPkts++;
		if (lastPktOfMsg)
			m_ackReqStats.msgEnd++;
		else if (fillsWindow)
			m_ackReqStats.windowFill++;
	}
	// Remember the pacing rate of the message this packet is coming out of, while snd_nxt still
	// points into it. UpdateNextAvail sets the gap that FOLLOWS this packet and runs after the
	// advance below, by which point GetCurRate() no longer names this message -- see the note
	// there. Every other qp->GetCur* call in this function has the same window and is likewise
	// only correct because it happens before the advance.
	qp->lastPktRate = qp->GetCurRate();
	// Likewise before the advance: SendPacketComplete reports the message as sent once this
	// packet, its last, has been serialized.
	if (lastPktOfMsg)
		qp->m_sentNotify = qp->TakeCurNotifySent();
	// source pointer, if any, belongs to the message snd_nxt is currently in -- which is not
	// necessarily the front one, since the qp may be pipelining ahead of the oldest
	// unacknowledged message -- and is indexed relative to that message's own start offset
	// rather than the connection-wide snd_nxt, since each message on a persistent qp can come
	// from a different source buffer (different srcbuf/srcoff per MSCCL Send() call).
	// GetBytesLeft above caps payload_size at that message's end, so a packet never straddles
	// a boundary and this index stays inside the message's buffer.
	uint8_t* curSrcDataPtr = qp->GetCurSrcDataPtr();
	Ptr<Packet> p = (curSrcDataPtr != nullptr)
		? Create<Packet>(curSrcDataPtr + (qp->snd_nxt - qp->GetCurMsgStartSeq()), (uint32_t)payload_size)
		: Create<Packet>((uint32_t)payload_size);
	// carry the qp's msccl flow id as a real header (innermost, right next to the
	// payload) so switches can do custom flow-based forwarding instead of plain
	// ECMP when enabled. Added before SimpleSeqTsHeader so it doesn't shift the
	// fixed byte offsets switches use to reach the INT header.
	//
	// Only on connections that actually have flow ids to carry (see
	// RdmaQueuePair::m_emitFlowIdHdr). A connection the schedule never labels -- every
	// intra-NVSwitch one, and all of them when the feature is off -- puts nothing on the wire,
	// so the ablation compares like with like instead of paying 4 bytes per packet in one arm.
	if (qp->m_emitFlowIdHdr){
		MscclFlowIdHeader mscclFlowIdHeader;
		mscclFlowIdHeader.SetFlowId(qp->GetCurMscclFlowId());
		p->AddHeader(mscclFlowIdHeader);
	}
	// add SimpleSeqTsHeader
	SimpleSeqTsHeader seqTs;
	seqTs.SetSeq (qp->snd_nxt);
	seqTs.SetPG (qp->m_pg);
	seqTs.SetAckReq (lastPktOfMsg || fillsWindow);
	p->AddHeader (seqTs);
	// add udp header
	UdpHeader udpHeader;
	udpHeader.SetDestinationPort (qp->dport);
	udpHeader.SetSourcePort (qp->sport);
	p->AddHeader (udpHeader);
	// add ipv4 header
	Ipv4Header ipHeader;
	ipHeader.SetSource (qp->sip);
	ipHeader.SetDestination (qp->dip);
	ipHeader.SetProtocol (0x11);
	ipHeader.SetPayloadSize (p->GetSize());
	ipHeader.SetTtl (64);
	// nvls <-> ToS, ToS = 1 -> NVLS enable
	if(qp->nvls_enable == 1) ipHeader.SetTos (4);
	else ipHeader.SetTos (0);
	ipHeader.SetIdentification (qp->m_ipid);
	p->AddHeader(ipHeader);
	// add ppp header
	PppHeader ppp;
	ppp.SetProtocol (0x0021); // EtherToPpp(0x800), see point-to-point-net-device.cc
	p->AddHeader (ppp);

	// update state
	qp->snd_nxt += payload_size;
	// std::cout << "current snd_nxt is: " << qp->snd_nxt << ", the window is: " << qp->m_win << std::endl;
	qp->m_ipid++;

	// return
	return p;
}

void RdmaHw::PktSent(Ptr<RdmaQueuePair> qp, Ptr<Packet> pkt, Time interframeGap){
	qp->lastPktSize = pkt->GetSize();
	UpdateNextAvail(qp, interframeGap, pkt->GetSize());
}

void RdmaHw::UpdateNextAvail(Ptr<RdmaQueuePair> qp, Time interframeGap, uint32_t pkt_size){
	DataRate paceRate = m_rateBound ? qp->m_rate : qp->m_max_rate;
	// honor the host-side per-message pacing cap (MSCCL XML "rate", GB/s) if the message whose
	// bytes just went out carries one -- never let this qp outrun the schedule's requested
	// rate. A zero/unset cap leaves the congestion-controlled rate untouched.
	//
	// Read from qp->lastPktRate, stashed by GetNxtPacket, NOT from GetCurRate() here: this runs
	// after GetNxtPacket advanced snd_nxt past the packet, so GetSendingMessage() has already
	// walked on to the NEXT queued message -- and to nothing at all when that packet emptied
	// the backlog. Asking now therefore charged the packet that ENDS a message the following
	// message's rate, and the last packet of the last message the congestion-controlled rate,
	// i.e. line rate. Pipelining hid that at interior boundaries (the next message's rate is
	// the same one within a widened MSCCL segment), but the packet closing a segment got a
	// line-rate gap, permanently: the rate-targeting branch below advances m_nextAvail from
	// its own prior value, so a gap never charged is never recovered. The cost is one packet
	// per segment, so it was invisible in large messages and dominant in small ones -- at one
	// MTU per message every packet was a tail and the XML rate did nothing whatsoever.
	DataRate msgRate = qp->lastPktRate;
	const bool capped = msgRate.GetBitRate() > 0 && msgRate < paceRate;
	if (capped)
		paceRate = msgRate;

	// Diagnostic only -- see RdmaHw::PaceStats. Classify who set the gap that follows this
	// packet. Every bucket now speaks about the message the packet actually came out of, since
	// that is what lastPktRate names.
	if (capped){
		m_paceStats.cappedPkts++;
		m_paceStats.cappedBytes += pkt_size;
		m_paceStats.cappedSeconds += pkt_size * 8.0 / msgRate.GetBitRate();
	} else if (msgRate.GetBitRate() > 0){
		m_paceStats.slackPkts++;
		m_paceStats.slackBytes += pkt_size;
	} else if (qp->GetSendingMessage() == nullptr){
		// Uncapped, and nothing queued behind it. This and noCap are both uncapped traffic
		// (intra-NVSwitch connections, mainly) and differ only in whether more was queued, so
		// on a fully rate-annotated schedule both should now read zero. They are the regression
		// signal for this fix: a nonzero tail count beside a nonzero cappedPkts would mean
		// lastPktRate is not reaching UpdateNextAvail.
		m_paceStats.tailPkts++;
		m_paceStats.tailBytes += pkt_size;
	} else {
		m_paceStats.noCapPkts++;
		m_paceStats.noCapBytes += pkt_size;
	}

	Time sendingTime = interframeGap;
	if (m_exactPacing){
		const double gapNs = pkt_size * 8e9 / paceRate.GetBitRate() + qp->m_paceFractionNs;
		const double wholeNs = std::floor(gapNs);
		qp->m_paceFractionNs = gapNs - wholeNs;
		sendingTime += NanoSeconds(static_cast<uint64_t>(wholeNs));
	} else {
		sendingTime += paceRate.CalculateBytesTxTime(pkt_size);
	}
	if (m_rateTargeting){
		// Token-bucket shaper: advance the qp's next-eligible time from its PRIOR deadline
		// rather than from Now. This is what lets the pace rate be a *target* instead of a
		// mere ceiling -- when the arbiter serves this qp late (busy with a sibling), the
		// lateness is not baked in: m_nextAvail only moves forward by one sendingTime, so the
		// qp stays eligible and catches back up to its target rate. (Legacy reset-to-now, in
		// the else branch, permanently loses any scheduling lateness, drifting below target.)
		// The floor bounds banked credit to m_paceMaxCreditBytes worth of transmission at the
		// current pace rate (the max_burst_sz analog), so a qp idle for a while cannot then
		// burst unboundedly. Wake-from-idle resets m_nextAvail to Now in RdmaQueuePair::
		// PushMessage, so no stale credit crosses an idle gap.
		Time newAvail = qp->m_nextAvail + sendingTime;
		Time floor = Simulator::Now() - paceRate.CalculateBytesTxTime(m_paceMaxCreditBytes);
		if (newAvail < floor)
			newAvail = floor;
		qp->m_nextAvail = newAvail;
	} else {
		qp->m_nextAvail = Simulator::Now() + sendingTime;
	}
}

void RdmaHw::ChangeRate(Ptr<RdmaQueuePair> qp, DataRate new_rate){
	#if 1
	Time sendingTime = qp->m_rate.CalculateBytesTxTime(qp->lastPktSize);
	Time new_sendintTime = new_rate.CalculateBytesTxTime(qp->lastPktSize);
	qp->m_nextAvail = qp->m_nextAvail + new_sendintTime - sendingTime;
	// update nic's next avail event
	uint32_t nic_idx = GetNicIdxOfQp(qp);
	m_nic[nic_idx].dev->UpdateNextAvail(qp->m_nextAvail);
	#endif

	// change to new rate
	qp->m_rate = new_rate;
}

// ---- pacing diagnostic (see RdmaHw::PaceStats) --------------------------------------------
RdmaHw::PaceStats RdmaHw::m_paceStats;

void RdmaHw::NotePacedMessage(uint64_t bytes, DataRate rate){
	if (rate.GetBitRate() == 0){
		m_paceStats.msgsWithoutRate++;
		return;
	}
	m_paceStats.msgsWithRate++;
	m_paceStats.ratedBytes += bytes;
	m_paceStats.ratedSeconds += bytes * 8.0 / rate.GetBitRate();
	// One MTU or less means the message is a single packet, so its rate is expressed entirely
	// in the gap AFTER that packet -- there is no inter-packet gap inside it. That gap is now
	// charged correctly (UpdateNextAvail reads qp->lastPktRate), so such a message is shaped
	// like any other; it is still worth counting, because all of its shaping rides on the one
	// deferral and none of it on the message's own transmission.
	if (bytes <= m_mtu)
		m_paceStats.msgsSinglePkt++;
}

void RdmaHw::PrintPaceStats(std::ostream& os){
	const PaceStats& st = m_paceStats;
	// Restored before returning: this stream is the scratch's own std::cout in every caller.
	const std::ios_base::fmtflags flags = os.flags();
	const std::streamsize prec = os.precision();
	os << std::fixed << std::setprecision(1);
	struct Restore {
		std::ostream& os; std::ios_base::fmtflags f; std::streamsize p;
		~Restore(){ os.flags(f); os.precision(p); }
	} restore{os, flags, prec};
	if (st.msgsWithRate == 0 && st.msgsWithoutRate == 0){
		os << "Pacing diagnostic: no RDMA messages were posted through NotePacedMessage." << std::endl;
		return;
	}
	const uint64_t msgs = st.msgsWithRate + st.msgsWithoutRate;
	const uint64_t pkts = st.cappedPkts + st.slackPkts + st.noCapPkts + st.tailPkts;
	const uint64_t pktBytes = st.cappedBytes + st.slackBytes + st.noCapBytes + st.tailBytes;
	auto pct = [](uint64_t a, uint64_t b){ return b ? 100.0 * a / b : 0.0; };
	auto mb  = [](uint64_t b){ return b / 1048576.0; };

	os << "Pacing diagnostic (MSCCL XML \"rate\" -> host shaper)" << std::endl;
	os << "  messages posted: " << msgs
	   << "  with a rate: " << st.msgsWithRate << " (" << pct(st.msgsWithRate, msgs) << "%)"
	   << "  without: " << st.msgsWithoutRate << std::endl;
	if (st.msgsWithRate > 0){
		os << "    of those, one MTU or less (shaped only by the gap after): " << st.msgsSinglePkt
		   << " (" << pct(st.msgsSinglePkt, st.msgsWithRate) << "%)" << std::endl;
		os << "    requested rate, byte-weighted mean: "
		   << (st.ratedSeconds > 0 ? st.ratedBytes * 8.0 / st.ratedSeconds / 1e9 : 0.0)
		   << " Gbps over " << mb(st.ratedBytes) << " MB" << std::endl;
	}
	os << "  packets paced: " << pkts << " (" << mb(pktBytes) << " MB), gap set by:" << std::endl;
	os << "    the message's cap:      " << st.cappedPkts << " (" << pct(st.cappedPkts, pkts) << "%)"
	   << ", " << mb(st.cappedBytes) << " MB";
	if (st.cappedSeconds > 0)
		os << ", applied cap " << st.cappedBytes * 8.0 / st.cappedSeconds / 1e9 << " Gbps";
	os << std::endl;
	os << "    cc rate (cap slack):    " << st.slackPkts << " (" << pct(st.slackPkts, pkts) << "%)" << std::endl;
	os << "    cc rate (no cap):       " << st.noCapPkts << " (" << pct(st.noCapPkts, pkts) << "%)" << std::endl;
	os << "    cc rate (message tail): " << st.tailPkts << " (" << pct(st.tailPkts, pkts) << "%)" << std::endl;
	os << "  bytes shaped by the XML rate: " << mb(st.cappedBytes) << " of " << mb(pktBytes)
	   << " MB (" << pct(st.cappedBytes, pktBytes) << "%)" << std::endl;
}

// ---- ack-request diagnostic (see RdmaHw::AckReqStats) ---------------------------------------
RdmaHw::AckReqStats RdmaHw::m_ackReqStats;

void RdmaHw::PrintAckReqStats(std::ostream& os){
	const AckReqStats& st = m_ackReqStats;
	if (st.dataPkts == 0){
		os << "Ack requests: none (acks off, or no RDMA data sent)" << std::endl;
		return;
	}
	const std::ios_base::fmtflags flags = os.flags();
	const std::streamsize prec = os.precision();
	os << std::fixed << std::setprecision(2);
	os << "Ack requests (AckReq) over " << st.dataPkts << " data packets: "
	   << st.msgEnd << " closing a message, "
	   << st.windowFill << " filling the window ("
	   << 100.0 * st.windowFill / st.dataPkts << "% of packets)" << std::endl;
	os.flags(flags);
	os.precision(prec);
}

RdmaHw::McastStats RdmaHw::m_mcastStats;

void RdmaHw::PrintMcastStats(std::ostream& os){
	const McastStats& st = m_mcastStats;
	if (st.qps == 0) return; // no multicast in this run: keep its output unchanged
	os << "Multicast transport: " << st.qps << " qp(s) to " << st.members << " receiver(s) in all ("
	   << st.udQps << " UD, " << (st.qps - st.udQps) << " sender-aggregated acks); "
	   << st.acks << " receiver ack(s) and " << st.naks << " NAK(s) reached the senders ("
	   << st.naksHeld << " held for a slower receiver; " << st.rewinds << " go-back-N rewind(s))";
	if (st.udGaps > 0) os << "; " << st.udGaps << " UD receiver(s) LOST packets (unrecoverable)";
	os << std::endl;
}

/**
 * when nic send a packet, update the bytes it has sent
*/
void RdmaHw::UpdateTxBytes(uint32_t port_id, uint64_t bytes){
	tx_bytes[port_id] += bytes;
}
/**
 * output format:
 * time, host_id, port_id, bandwidth
*/
void RdmaHw::PrintHostBW(FILE* bw_output, uint32_t bw_mon_interval){
	for(int i = 0; i < m_nic.size(); ++i){
		if(tx_bytes[i] == last_tx_bytes[i]){
			continue;
		}
		double bw = (tx_bytes[i] - last_tx_bytes[i]) * 8 * 1e6 / (bw_mon_interval); // bit/s
		bw = bw*1.0 / 1e9; // Gbps
		fprintf(bw_output, "%lu, %u, %u, %f\n", Simulator::Now().GetTimeStep(), m_node->GetId(), i, bw);
		fflush(bw_output);
		last_tx_bytes[i] = tx_bytes[i];
	}
}
/**
 * output format:
 * time, src, dst, sport, dport, size, rate
*/
void RdmaHw::PrintQPRate(FILE* rate_output){
	std::unordered_map<uint64_t, Ptr<RdmaQueuePair>>::iterator it = m_qpMap.begin();
	for(; it != m_qpMap.end(); it++){
		Ptr<RdmaQueuePair> qp = it->second;
		uint64_t key = it->first;
		if(qp->m_rate.GetBitRate() == last_qp_rate[key]){
			continue;
		}
		fprintf(rate_output, "%lu, %u, %u, %u, %u, %u, %u\n", Simulator::Now().GetTimeStep(), qp->m_src, qp->m_dest, qp->sport, qp->dport, qp->m_size, qp->m_rate.GetBitRate());
		fflush(rate_output);
		last_qp_rate[key] = qp->m_rate.GetBitRate();
	}
}
/**
 * output format:
 * time, src, dst, sport, dport, size, cnp_number
*/
void RdmaHw::PrintQPCnpNumber(FILE* cnp_output){
	std::unordered_map<uint64_t, Ptr<RdmaQueuePair>>::iterator it = m_qpMap.begin();
	for(; it != m_qpMap.end(); it++){
		Ptr<RdmaQueuePair> qp = it->second;
		uint64_t key = it->first;
		if(qp_cnp[key] != last_qp_cnp[key]){
			fprintf(cnp_output, "%lu, %u, %u, %u, %u, %u, %u\n", Simulator::Now().GetTimeStep(), qp->m_src, qp->m_dest, qp->sport, qp->dport, qp->m_size, qp_cnp[key]);
			fflush(cnp_output);
			last_qp_cnp[key] = qp_cnp[key];
		}
	}
}
#define PRINT_LOG 0
/******************************
 * Mellanox's version of DCQCN
 *****************************/
void RdmaHw::UpdateAlphaMlx(Ptr<RdmaQueuePair> q){
	#if PRINT_LOG
	//printf("%lu alpha update: %08x %08x %u %u %.6lf->", Simulator::Now().GetTimeStep(), q->sip.Get(), q->dip.Get(), q->sport, q->dport, q->mlx.m_alpha);
	#endif
	if (q->mlx.m_alpha_cnp_arrived){
		q->mlx.m_alpha = (1 - m_g)*q->mlx.m_alpha + m_g; 	//binary feedback
	}else {
		q->mlx.m_alpha = (1 - m_g)*q->mlx.m_alpha; 	//binary feedback
	}
	#if PRINT_LOG
	//printf("%.6lf\n", q->mlx.m_alpha);
	#endif
	q->mlx.m_alpha_cnp_arrived = false; // clear the CNP_arrived bit
	ScheduleUpdateAlphaMlx(q);
}
void RdmaHw::ScheduleUpdateAlphaMlx(Ptr<RdmaQueuePair> q){
	q->mlx.m_eventUpdateAlpha = Simulator::Schedule(MicroSeconds(m_alpha_resume_interval), &RdmaHw::UpdateAlphaMlx, this, q);
}

void RdmaHw::cnp_received_mlx(Ptr<RdmaQueuePair> q){
	q->mlx.m_alpha_cnp_arrived = true; // set CNP_arrived bit for alpha update
	q->mlx.m_decrease_cnp_arrived = true; // set CNP_arrived bit for rate decrease
	if (q->mlx.m_first_cnp){
		// init alpha
		q->mlx.m_alpha = 1;
		q->mlx.m_alpha_cnp_arrived = false;
		// schedule alpha update
		ScheduleUpdateAlphaMlx(q);
		// schedule rate decrease
		ScheduleDecreaseRateMlx(q, 1); // add 1 ns to make sure rate decrease is after alpha update
		// set rate on first CNP
		q->mlx.m_targetRate = q->m_rate = m_rateOnFirstCNP * q->m_rate;
		q->mlx.m_first_cnp = false;
	}
}

void RdmaHw::CheckRateDecreaseMlx(Ptr<RdmaQueuePair> q){
	ScheduleDecreaseRateMlx(q, 0);
	if (q->mlx.m_decrease_cnp_arrived){
		#if PRINT_LOG
		printf("%lu rate dec: %08x %08x %u %u (%0.3lf %.3lf)->", Simulator::Now().GetTimeStep(), q->sip.Get(), q->dip.Get(), q->sport, q->dport, q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
		#endif
		bool clamp = true;
		if (!m_EcnClampTgtRate){
			if (q->mlx.m_rpTimeStage == 0)
				clamp = false;
		}
		if (clamp)
			q->mlx.m_targetRate = q->m_rate;
		q->m_rate = std::max(m_minRate, q->m_rate * (1 - q->mlx.m_alpha / 2));
		// reset rate increase related things
		q->mlx.m_rpTimeStage = 0;
		q->mlx.m_decrease_cnp_arrived = false;
		Simulator::Cancel(q->mlx.m_rpTimer);
		q->mlx.m_rpTimer = Simulator::Schedule(MicroSeconds(m_rpgTimeReset), &RdmaHw::RateIncEventTimerMlx, this, q);
		#if PRINT_LOG
		printf("(%.3lf %.3lf)\n", q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
		#endif
	}
}
void RdmaHw::ScheduleDecreaseRateMlx(Ptr<RdmaQueuePair> q, uint32_t delta){
	q->mlx.m_eventDecreaseRate = Simulator::Schedule(MicroSeconds(m_rateDecreaseInterval) + NanoSeconds(delta), &RdmaHw::CheckRateDecreaseMlx, this, q);
}

void RdmaHw::RateIncEventTimerMlx(Ptr<RdmaQueuePair> q){
	q->mlx.m_rpTimer = Simulator::Schedule(MicroSeconds(m_rpgTimeReset), &RdmaHw::RateIncEventTimerMlx, this, q);
	RateIncEventMlx(q);
	q->mlx.m_rpTimeStage++;
}
void RdmaHw::RateIncEventMlx(Ptr<RdmaQueuePair> q){
	// check which increase phase: fast recovery, active increase, hyper increase
	if (q->mlx.m_rpTimeStage < m_rpgThreshold){ // fast recovery
		FastRecoveryMlx(q);
	}else if (q->mlx.m_rpTimeStage == m_rpgThreshold){ // active increase
		ActiveIncreaseMlx(q);
	}else { // hyper increase
		HyperIncreaseMlx(q);
	}
}

void RdmaHw::FastRecoveryMlx(Ptr<RdmaQueuePair> q){
	#if PRINT_LOG
	printf("%lu fast recovery: %08x %08x %u %u (%0.3lf %.3lf)->", Simulator::Now().GetTimeStep(), q->sip.Get(), q->dip.Get(), q->sport, q->dport, q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
	q->m_rate = (q->m_rate / 2) + (q->mlx.m_targetRate / 2);
	#if PRINT_LOG
	printf("(%.3lf %.3lf)\n", q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
}
void RdmaHw::ActiveIncreaseMlx(Ptr<RdmaQueuePair> q){
	#if PRINT_LOG
	printf("%lu active inc: %08x %08x %u %u (%0.3lf %.3lf)->", Simulator::Now().GetTimeStep(), q->sip.Get(), q->dip.Get(), q->sport, q->dport, q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
	// get NIC
	uint32_t nic_idx = GetNicIdxOfQp(q);
	Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;
	// increate rate
	q->mlx.m_targetRate += m_rai;
	if (q->mlx.m_targetRate > dev->GetDataRate())
		q->mlx.m_targetRate = dev->GetDataRate();
	q->m_rate = (q->m_rate / 2) + (q->mlx.m_targetRate / 2);
	#if PRINT_LOG
	printf("(%.3lf %.3lf)\n", q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
}
void RdmaHw::HyperIncreaseMlx(Ptr<RdmaQueuePair> q){
	#if PRINT_LOG
	printf("%lu hyper inc: %08x %08x %u %u (%0.3lf %.3lf)->", Simulator::Now().GetTimeStep(), q->sip.Get(), q->dip.Get(), q->sport, q->dport, q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
	// get NIC
	uint32_t nic_idx = GetNicIdxOfQp(q);
	Ptr<QbbNetDevice> dev = m_nic[nic_idx].dev;
	// increate rate
	q->mlx.m_targetRate += m_rhai;
	if (q->mlx.m_targetRate > dev->GetDataRate())
		q->mlx.m_targetRate = dev->GetDataRate();
	q->m_rate = (q->m_rate / 2) + (q->mlx.m_targetRate / 2);
	#if PRINT_LOG
	printf("(%.3lf %.3lf)\n", q->mlx.m_targetRate.GetBitRate() * 1e-9, q->m_rate.GetBitRate() * 1e-9);
	#endif
}

/***********************
 * High Precision CC
 ***********************/
void RdmaHw::HandleAckHp(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
	uint64_t ack_seq = ch.ack.seq;
	// update rate
	if (ack_seq > qp->hp.m_lastUpdateSeq){ // if full RTT feedback is ready, do full update
		UpdateRateHp(qp, p, ch, false);
	}else{ // do fast react
		FastReactHp(qp, p, ch);
	}
}

void RdmaHw::UpdateRateHp(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch, bool fast_react){
	uint64_t next_seq = qp->snd_nxt;
	bool print = !fast_react || true;
	if (qp->hp.m_lastUpdateSeq == 0){ // first RTT
		qp->hp.m_lastUpdateSeq = next_seq;
		// store INT
		IntHeader &ih = ch.ack.ih;
		NS_ASSERT(ih.nhop <= IntHeader::maxHop);
		for (uint32_t i = 0; i < ih.nhop; i++)
			qp->hp.hop[i] = ih.hop[i];
		#if PRINT_LOG
		if (print){
			printf("%lu %s %08x %08x %u %u [%u,%u,%u]", Simulator::Now().GetTimeStep(), fast_react? "fast" : "update", qp->sip.Get(), qp->dip.Get(), qp->sport, qp->dport, qp->hp.m_lastUpdateSeq, ch.ack.seq, next_seq);
			for (uint32_t i = 0; i < ih.nhop; i++)
				printf(" %u %lu %lu", ih.hop[i].GetQlen(), ih.hop[i].GetBytes(), ih.hop[i].GetTime());
			printf("\n");
		}
		#endif
	}else {
		// check packet INT
		IntHeader &ih = ch.ack.ih;
		if (ih.nhop <= IntHeader::maxHop){
			double max_c = 0;
			bool inStable = false;
			#if PRINT_LOG
			if (print)
				printf("%lu %s %08x %08x %u %u [%u,%u,%u]", Simulator::Now().GetTimeStep(), fast_react? "fast" : "update", qp->sip.Get(), qp->dip.Get(), qp->sport, qp->dport, qp->hp.m_lastUpdateSeq, ch.ack.seq, next_seq);
			#endif
			// check each hop
			double U = 0;
			uint64_t dt = 0;
			bool updated[IntHeader::maxHop] = {false}, updated_any = false;
			NS_ASSERT(ih.nhop <= IntHeader::maxHop);
			for (uint32_t i = 0; i < ih.nhop; i++){
				if (m_sampleFeedback){
					if (ih.hop[i].GetQlen() == 0 && fast_react)
						continue;
				}
				updated[i] = updated_any = true;
				#if PRINT_LOG
				if (print)
					printf(" %u(%u) %lu(%lu) %lu(%lu)", ih.hop[i].GetQlen(), qp->hp.hop[i].GetQlen(), ih.hop[i].GetBytes(), qp->hp.hop[i].GetBytes(), ih.hop[i].GetTime(), qp->hp.hop[i].GetTime());
				#endif
				uint64_t tau = ih.hop[i].GetTimeDelta(qp->hp.hop[i]);;
				double duration = tau * 1e-9;
				double txRate = (ih.hop[i].GetBytesDelta(qp->hp.hop[i])) * 8 / duration;
				double u = txRate / ih.hop[i].GetLineRate() + (double)std::min(ih.hop[i].GetQlen(), qp->hp.hop[i].GetQlen()) * qp->m_max_rate.GetBitRate() / ih.hop[i].GetLineRate() /qp->m_win;
				#if PRINT_LOG
				if (print)
					printf(" %.3lf %.3lf", txRate, u);
				#endif
				if (!m_multipleRate){
					// for aggregate (single R)
					if (u > U){
						U = u;
						dt = tau;
					}
				}else {
					// for per hop (per hop R)
					if (tau > qp->m_baseRtt)
						tau = qp->m_baseRtt;
					qp->hp.hopState[i].u = (qp->hp.hopState[i].u * (qp->m_baseRtt - tau) + u * tau) / double(qp->m_baseRtt);
				}
				qp->hp.hop[i] = ih.hop[i];
			}

			DataRate new_rate;
			int32_t new_incStage;
			DataRate new_rate_per_hop[IntHeader::maxHop];
			int32_t new_incStage_per_hop[IntHeader::maxHop];
			if (!m_multipleRate){
				// for aggregate (single R)
				if (updated_any){
					if (dt > qp->m_baseRtt)
						dt = qp->m_baseRtt;
					qp->hp.u = (qp->hp.u * (qp->m_baseRtt - dt) + U * dt) / double(qp->m_baseRtt);
					max_c = qp->hp.u / m_targetUtil;

					if (max_c >= 1 || qp->hp.m_incStage >= m_miThresh){
						new_rate = qp->hp.m_curRate / max_c + m_rai;
						new_incStage = 0;
					}else{
						new_rate = qp->hp.m_curRate + m_rai;
						new_incStage = qp->hp.m_incStage+1;
					}
					if (new_rate < m_minRate)
						new_rate = m_minRate;
					if (new_rate > qp->m_max_rate)
						new_rate = qp->m_max_rate;
					#if PRINT_LOG
					if (print)
						printf(" u=%.6lf U=%.3lf dt=%u max_c=%.3lf", qp->hp.u, U, dt, max_c);
					#endif
					#if PRINT_LOG
					if (print)
						printf(" rate:%.3lf->%.3lf\n", qp->hp.m_curRate.GetBitRate()*1e-9, new_rate.GetBitRate()*1e-9);
					#endif
				}
			}else{
				// for per hop (per hop R)
				new_rate = qp->m_max_rate;
				for (uint32_t i = 0; i < ih.nhop; i++){
					if (updated[i]){
						double c = qp->hp.hopState[i].u / m_targetUtil;
						if (c >= 1 || qp->hp.hopState[i].incStage >= m_miThresh){
							new_rate_per_hop[i] = qp->hp.hopState[i].Rc / c + m_rai;
							new_incStage_per_hop[i] = 0;
						}else{
							new_rate_per_hop[i] = qp->hp.hopState[i].Rc + m_rai;
							new_incStage_per_hop[i] = qp->hp.hopState[i].incStage+1;
						}
						// bound rate
						if (new_rate_per_hop[i] < m_minRate)
							new_rate_per_hop[i] = m_minRate;
						if (new_rate_per_hop[i] > qp->m_max_rate)
							new_rate_per_hop[i] = qp->m_max_rate;
						// find min new_rate
						if (new_rate_per_hop[i] < new_rate)
							new_rate = new_rate_per_hop[i];
						#if PRINT_LOG
						if (print)
							printf(" [%u]u=%.6lf c=%.3lf", i, qp->hp.hopState[i].u, c);
						#endif
						#if PRINT_LOG
						if (print)
							printf(" %.3lf->%.3lf", qp->hp.hopState[i].Rc.GetBitRate()*1e-9, new_rate.GetBitRate()*1e-9);
						#endif
					}else{
						if (qp->hp.hopState[i].Rc < new_rate)
							new_rate = qp->hp.hopState[i].Rc;
					}
				}
				#if PRINT_LOG
				printf("\n");
				#endif
			}
			if (updated_any)
				ChangeRate(qp, new_rate);
			if (!fast_react){
				if (updated_any){
					qp->hp.m_curRate = new_rate;
					qp->hp.m_incStage = new_incStage;
				}
				if (m_multipleRate){
					// for per hop (per hop R)
					for (uint32_t i = 0; i < ih.nhop; i++){
						if (updated[i]){
							qp->hp.hopState[i].Rc = new_rate_per_hop[i];
							qp->hp.hopState[i].incStage = new_incStage_per_hop[i];
						}
					}
				}
			}
		}
		if (!fast_react){
			if (next_seq > qp->hp.m_lastUpdateSeq)
				qp->hp.m_lastUpdateSeq = next_seq; //+ rand() % 2 * m_mtu;
		}
	}
}

void RdmaHw::FastReactHp(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
	if (m_fast_react)
		UpdateRateHp(qp, p, ch, true);
}

/**********************
 * TIMELY
 *********************/
void RdmaHw::HandleAckTimely(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
	uint64_t ack_seq = ch.ack.seq;
	// update rate
	if (ack_seq > qp->tmly.m_lastUpdateSeq){ // if full RTT feedback is ready, do full update
		UpdateRateTimely(qp, p, ch, false);
	}else{ // do fast react
		FastReactTimely(qp, p, ch);
	}
}
void RdmaHw::UpdateRateTimely(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch, bool us){
	uint64_t next_seq = qp->snd_nxt;
	uint64_t rtt = Simulator::Now().GetTimeStep() - ch.ack.ih.ts;
	bool print = !us;
	if (qp->tmly.m_lastUpdateSeq != 0){ // not first RTT
		int64_t new_rtt_diff = (int64_t)rtt - (int64_t)qp->tmly.lastRtt;
		double rtt_diff = (1 - m_tmly_alpha) * qp->tmly.rttDiff + m_tmly_alpha * new_rtt_diff;
		double gradient = rtt_diff / m_tmly_minRtt;
		bool inc = false;
		double c = 0;
		#if PRINT_LOG
		if (print)
			printf("%lu node:%u rtt:%lu rttDiff:%.0lf gradient:%.3lf rate:%.3lf", Simulator::Now().GetTimeStep(), m_node->GetId(), rtt, rtt_diff, gradient, qp->tmly.m_curRate.GetBitRate() * 1e-9);
		#endif
		if (rtt < m_tmly_TLow){
			inc = true;
		}else if (rtt > m_tmly_THigh){
			c = 1 - m_tmly_beta * (1 - (double)m_tmly_THigh / rtt);
			inc = false;
		}else if (gradient <= 0){
			inc = true;
		}else{
			c = 1 - m_tmly_beta * gradient;
			if (c < 0)
				c = 0;
			inc = false;
		}
		if (inc){
			if (qp->tmly.m_incStage < 5){
				qp->m_rate = qp->tmly.m_curRate + m_rai;
			}else{
				qp->m_rate = qp->tmly.m_curRate + m_rhai;
			}
			if (qp->m_rate > qp->m_max_rate)
				qp->m_rate = qp->m_max_rate;
			if (!us){
				qp->tmly.m_curRate = qp->m_rate;
				qp->tmly.m_incStage++;
				qp->tmly.rttDiff = rtt_diff;
			}
		}else{
			qp->m_rate = std::max(m_minRate, qp->tmly.m_curRate * c);
			if (!us){
				qp->tmly.m_curRate = qp->m_rate;
				qp->tmly.m_incStage = 0;
				qp->tmly.rttDiff = rtt_diff;
			}
		}
		#if PRINT_LOG
		if (print){
			printf(" %c %.3lf\n", inc? '^':'v', qp->m_rate.GetBitRate() * 1e-9);
		}
		#endif
	}
	if (!us && next_seq > qp->tmly.m_lastUpdateSeq){
		qp->tmly.m_lastUpdateSeq = next_seq;
		// update
		qp->tmly.lastRtt = rtt;
	}
}
void RdmaHw::FastReactTimely(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
}

/**********************
 * DCTCP
 *********************/
void RdmaHw::HandleAckDctcp(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
	uint64_t ack_seq = ch.ack.seq;
	uint8_t cnp = (ch.ack.flags >> qbbHeader::FLAG_CNP) & 1;
	bool new_batch = false;

	// update alpha
	qp->dctcp.m_ecnCnt += (cnp > 0);
	if (ack_seq > qp->dctcp.m_lastUpdateSeq){ // if full RTT feedback is ready, do alpha update
		#if PRINT_LOG
		printf("%lu %s %08x %08x %u %u [%u,%u,%u] %.3lf->", Simulator::Now().GetTimeStep(), "alpha", qp->sip.Get(), qp->dip.Get(), qp->sport, qp->dport, qp->dctcp.m_lastUpdateSeq, ch.ack.seq, qp->snd_nxt, qp->dctcp.m_alpha);
		#endif
		new_batch = true;
		if (qp->dctcp.m_lastUpdateSeq == 0){ // first RTT
			qp->dctcp.m_lastUpdateSeq = qp->snd_nxt;
			qp->dctcp.m_batchSizeOfAlpha = qp->snd_nxt / m_mtu + 1;
		}else {
			double frac = std::min(1.0, double(qp->dctcp.m_ecnCnt) / qp->dctcp.m_batchSizeOfAlpha);
			qp->dctcp.m_alpha = (1 - m_g) * qp->dctcp.m_alpha + m_g * frac;
			qp->dctcp.m_lastUpdateSeq = qp->snd_nxt;
			qp->dctcp.m_ecnCnt = 0;
			qp->dctcp.m_batchSizeOfAlpha = (qp->snd_nxt - ack_seq) / m_mtu + 1;
			#if PRINT_LOG
			printf("%.3lf F:%.3lf", qp->dctcp.m_alpha, frac);
			#endif
		}
		#if PRINT_LOG
		printf("\n");
		#endif
	}

	// check cwr exit
	if (qp->dctcp.m_caState == 1){
		if (ack_seq > qp->dctcp.m_highSeq)
			qp->dctcp.m_caState = 0;
	}

	// check if need to reduce rate: ECN and not in CWR
	if (cnp && qp->dctcp.m_caState == 0){
		#if PRINT_LOG
		printf("%lu %s %08x %08x %u %u %.3lf->", Simulator::Now().GetTimeStep(), "rate", qp->sip.Get(), qp->dip.Get(), qp->sport, qp->dport, qp->m_rate.GetBitRate()*1e-9);
		#endif
		qp->m_rate = std::max(m_minRate, qp->m_rate * (1 - qp->dctcp.m_alpha / 2));
		#if PRINT_LOG
		printf("%.3lf\n", qp->m_rate.GetBitRate() * 1e-9);
		#endif
		qp->dctcp.m_caState = 1;
		qp->dctcp.m_highSeq = qp->snd_nxt;
	}

	// additive inc
	if (qp->dctcp.m_caState == 0 && new_batch)
		qp->m_rate = std::min(qp->m_max_rate, qp->m_rate + m_dctcp_rai);
}

/*********************
 * HPCC-PINT
 ********************/
void RdmaHw::SetPintSmplThresh(double p){
       pint_smpl_thresh = (uint32_t)(65536 * p);
}
void RdmaHw::HandleAckHpPint(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch){
       uint64_t ack_seq = ch.ack.seq;
       if (rand() % 65536 >= pint_smpl_thresh)
               return;
       // update rate
       if (ack_seq > qp->hpccPint.m_lastUpdateSeq){ // if full RTT feedback is ready, do full update
               UpdateRateHpPint(qp, p, ch, false);
       }else{ // do fast react
               UpdateRateHpPint(qp, p, ch, true);
       }
}

void RdmaHw::UpdateRateHpPint(Ptr<RdmaQueuePair> qp, Ptr<Packet> p, CustomHeader &ch, bool fast_react){
       uint64_t next_seq = qp->snd_nxt;
       if (qp->hpccPint.m_lastUpdateSeq == 0){ // first RTT
               qp->hpccPint.m_lastUpdateSeq = next_seq;
       }else {
               // check packet INT
               IntHeader &ih = ch.ack.ih;
               double U = Pint::decode_u(ih.GetPower());

               DataRate new_rate;
               int32_t new_incStage;
               double max_c = U / m_targetUtil;

               if (max_c >= 1 || qp->hpccPint.m_incStage >= m_miThresh){
                       new_rate = qp->hpccPint.m_curRate / max_c + m_rai;
                       new_incStage = 0;
               }else{
                       new_rate = qp->hpccPint.m_curRate + m_rai;
                       new_incStage = qp->hpccPint.m_incStage+1;
               }
               if (new_rate < m_minRate)
                       new_rate = m_minRate;
               if (new_rate > qp->m_max_rate)
                       new_rate = qp->m_max_rate;
               ChangeRate(qp, new_rate);
               if (!fast_react){
                       qp->hpccPint.m_curRate = new_rate;
                       qp->hpccPint.m_incStage = new_incStage;
               }
               if (!fast_react){
                       if (next_seq > qp->hpccPint.m_lastUpdateSeq)
                               qp->hpccPint.m_lastUpdateSeq = next_seq; //+ rand() % 2 * m_mtu;
               }
       }
}

}
