#ifndef SWITCH_NODE_H
#define SWITCH_NODE_H

#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <ns3/node.h>
#include "qbb-net-device.h"
#include "switch-mmu.h"
#include "pint.h"

namespace ns3 {

class Packet;

class SwitchNode : public Node{
	static const uint32_t pCnt = 1025;	// Number of ports used
	static const uint32_t qCnt = 8;	// Number of queues/priorities used
	uint32_t m_ecmpSeed;
	uint32_t m_ecmpSalt;	// the EcmpSeed attribute: the run's seed, shared by all switches
	std::unordered_map<uint32_t, std::vector<int> > m_rtTable; // map from ip address (u32) to possible ECMP port (index of dev)
	std::set<uint32_t> active_ports;	// record active ports in switch

	bool m_customFlowForwarding; // when true, UDP data packets matching m_flowForwardingTable bypass ECMP
	// msccl flow id -> the candidate out ports toward that rule's next hop. A rule names a
	// neighbor *node*, not a link, so in a fat tree where several parallel ports reach the same
	// neighbor (e.g. a leaf's multiple uplinks to one spine) every one of them satisfies the
	// rule; the port is picked per flow by FlowHash, exactly as ECMP picks among nexthops.
	std::unordered_map<uint32_t, std::vector<uint32_t> > m_flowForwardingTable;
	// Flow ids whose rule means "copy to EVERY port in the list" (a switch-multicast branch
	// point, from a format-2 switch JSON) rather than "pick one of these parallel ports".
	std::unordered_set<uint32_t> m_replicateFlows;
	// A multicast packet's copies share one ingress charge, as a shared-buffer switch holds one
	// cell for all of them: packet uid (Packet::Copy keeps it) -> copies still queued. The last
	// copy to leave releases the ingress bytes (SwitchNotifyDequeue).
	std::unordered_map<uint64_t, uint32_t> m_mcastIngressRefs;
	// In-switch reduction (a format-2 switch JSON's "reduce" block): this switch sums `expected`
	// streams of the flow, one arriving on each of `inPorts`, packet by packet, and forwards the
	// sum by the flow's ordinary rule. Packets of the streams are paired by sequence number: every
	// contributor's connection carries only the tree's bytes, cut into the same packets, so packet
	// k of each starts at the same byte offset.
	struct ReduceRule {
		uint32_t expected;
		std::vector<uint32_t> inPorts;
	};
	std::unordered_map<uint32_t, ReduceRule> m_reduceRules;
	// A partly summed packet: the parts that have arrived for one (flow id, sequence number).
	// Held in the switch's aggregation memory, outside the MMU: a contributor runs at most a window
	// ahead of the slowest one, since every ack it gets is for the merged stream.
	struct ReduceSlot {
		std::vector<uint8_t> bytes;       // the first part's packet, payload summed with later parts'
		std::vector<uint32_t> portsSeen;  // ingress ports that delivered a part
		uint32_t lastInDev = 0;
		uint32_t payloadOffset = 0;
		bool ackReq = false;              // any part's AckReq: every contributor needs that ack
		uint8_t ecn = 0;
	};
	std::map<std::pair<uint32_t, uint64_t>, ReduceSlot> m_reduceSlots;
	uint64_t m_reduceSlotBytes = 0;
	// Debug: drop one copy of one multicast packet (see ReplicateToPorts). NO_FLOW_ID = off.
	uint32_t m_debugDropMcastFlowId;
	uint64_t m_debugDropMcastSeq;
	// Packets that arrived carrying a flow id while custom forwarding was on, split by whether
	// a rule matched. A miss is not an error -- it just means this switch is not on the path the
	// schedule chose for that flow, so the packet takes ECMP -- but a large miss count means the
	// schedule is largely not in force, which is otherwise invisible from the outside. The usual
	// cause is the sender injecting on a NIC/plane whose switches hold none of the flow's rules
	// (see RdmaQueuePair::m_pinnedNicIdx).
	uint64_t m_flowRuleHits = 0;
	uint64_t m_flowRuleMisses = 0;

	// monitor of PFC
	uint32_t m_bytes[pCnt][pCnt][qCnt]; // m_bytes[inDev][outDev][qidx] is the bytes from inDev enqueued for outDev at qidx
	
	uint64_t m_txBytes[pCnt]; // counter of tx bytes

	uint32_t m_lastPktSize[pCnt];
	uint64_t m_lastPktTs[pCnt]; // ns
	double m_u[pCnt];

protected:
	bool m_ecnEnabled;
	uint32_t m_ccMode;
	uint64_t m_maxRtt;

	uint32_t m_ackHighPrio; // set high priority for ACK/NACK

private:
	int GetOutDev(Ptr<const Packet>, CustomHeader &ch);
	void SendToDev(Ptr<Packet>p, CustomHeader &ch);
	void ReplicateToPorts(Ptr<Packet> p, CustomHeader &ch, const std::vector<uint32_t>& ports);
	// One part of an in-switch reduction: false while the slot still waits for parts (the packet
	// is absorbed), true with `p` replaced by the summed packet when this part completes it.
	bool AbsorbReducePart(Ptr<Packet>& p, CustomHeader &ch, const ReduceRule& rule);
	// ingressCharged: a multicast copy whose ingress bytes ReplicateToPorts already charged once
	// for the whole packet; only its egress is admitted here. False if the copy was dropped.
	bool EnqueueOut(Ptr<Packet> p, CustomHeader &ch, int idx, bool ingressCharged = false);
	uint32_t QueueIndex(const CustomHeader &ch) const;
	static uint32_t EcmpHash(const uint8_t* key, size_t len, uint32_t seed);
	uint32_t FlowHash(const CustomHeader &ch) const; // 5-tuple hash shared by ECMP and flow forwarding
	void CheckAndSendPfc(uint32_t inDev, uint32_t qIndex);
	void CheckAndSendResume(uint32_t inDev, uint32_t qIndex);
public:
	Ptr<SwitchMmu> m_mmu;

	static TypeId GetTypeId (void);
	SwitchNode();
	void SetEcmpSeed(uint32_t seed);
	void AddTableEntry(Ipv4Address &dstAddr, uint32_t intf_idx);
	void ClearTable();
	// replicate=false: `ports` are parallel links toward one next hop, one picked per flow.
	// replicate=true: a multicast branch point, the packet goes out every port.
	void AddFlowForwardingRule(uint32_t flowId, const std::vector<uint32_t>& ports, bool replicate = false);
	// An in-switch reduction point for `flowId` (see ReduceRule). Needs the flow's forwarding rule too.
	void AddFlowReduceRule(uint32_t flowId, const std::vector<uint32_t>& inPorts, uint32_t expected);
	// Whether any switch holds a reduce rule for `flowId`: the receiving GPU checks it at start, since
	// without one every contributor's stream would reach it separately.
	static bool IsReducedFlow(uint32_t flowId);
	// Adds `bytes` bytes of elements at src into dst, in the collective's data type. Set by the
	// application when it checks data; unset, payloads are not summed (they carry no data then).
	static std::function<void(uint8_t* dst, const uint8_t* src, uint32_t bytes)> s_reduceAdd;
	struct ReduceStats {
		uint64_t merged = 0;        // summed packets forwarded
		uint64_t partsAbsorbed = 0; // parts held until their slot completed
		uint64_t peakSlots = 0;     // most partly summed packets held by one switch at once
		uint64_t peakSlotBytes = 0; // ...and their bytes
	};
	static ReduceStats s_reduceStats;
	// One line summarizing every switch's reductions, and any slot still waiting (a bug: a stream
	// that never sent its part). Prints nothing when no switch reduces.
	static void PrintReduceStats(std::ostream& os);
	uint64_t GetFlowRuleHits() const { return m_flowRuleHits; }
	uint64_t GetFlowRuleMisses() const { return m_flowRuleMisses; }
	bool SwitchReceiveFromDevice(Ptr<NetDevice> device, Ptr<Packet> packet, CustomHeader &ch);
	void SwitchNotifyDequeue(uint32_t ifIndex, uint32_t qIndex, Ptr<Packet> p);

	// for approximate calc in PINT
	int logres_shift(int b, int l);
	int log2apprx(int x, int b, int m, int l); // given x of at most b bits, use most significant m bits of x, calc the result in l bits
	
	// for monitor
	uint64_t last_txBytes[pCnt]; // last sampling of the counter of tx bytes
	uint64_t last_port_qlen[pCnt]; // last sampling of the port length
	
	/**
	 * outoput format:
	 * time, sw_id, port_id, q_id, qlen, port_len
	 */
	void PrintSwitchQlen(FILE* qlen_output);
	/**
	 * outoput format:
	 * time, sw_id, port_id, txBytes
	 */
	void PrintSwitchBw(FILE* bw_output, uint32_t bw_mon_interval);
};

} /* namespace ns3 */

#endif /* SWITCH_NODE_H */
