#ifndef COLL_H
#define COLL_H

#include "ns3/core-module.h"
#include "ns3/applications-module.h"
#include "ns3/network-module.h"
#include "ns3/internet-module.h"
#include "ns3/rdma-driver.h"
#include "ns3/node-list.h"
#include "gpu.h"
#include "msccl.h"
#include "utils.h"
#include "msccl-header.h"
#include "fabric-connection.h"
#include "uet-transport.h"

#include <map>
#include <set>
#include <vector>
#include <utility>
#include <unordered_set>
#include <queue>
#include <deque>
#include <tuple>
#include <fstream>
#include <iostream>

// #define FLOW_ID_TEST
// for temporary testing with inserting flow ID here
// to be disabled when such info properly encoded in xml



/*
TODO: model work index for sequences of ops
The `iter` component of the flag tuple is the MSCCL kernel's gridOffset loop -- see
TBState::iter and CollectivesApplication::m_nLoops.
Note: msccl uses (work_index, iter, step) flag for dependency tracking, where step is tracked UNIVERSALLY across all TBs-
if TB1 step0 and TB2 step0 both have same dependiences on TB0 step2, and TB0 steps have no dependencies on other TBs,
then TB1 step0 and TB2 step0 both have universal step id 3.
this is reflected by the flags here and global_step vars. Local step is also used for map keys; sid when used for indexing/key refers to local step
*/
namespace ns3 {
	class CollectivesApplication; // forward decl

	struct TBState {
		int16_t bid;
		int64_t global_step;
		int16_t local_step;
		// Which pipeline iteration (the kernel's gridOffset loop counter) this threadblock is
		// executing. Deliberately per-threadblock rather than per-app: the whole point of the
		// gridOffset loop is that there is no barrier between iterations, so a relay TB may
		// still be forwarding slice 0 while its producer has already moved on to slice 1.
		// Both global_step and local_step restart at 0 on every iteration, mirroring the
		// kernel's `int step = 0` inside the gridOffset loop -- dependence targets in the XML
		// are expressed in that per-iteration step numbering. `flag` stays monotone across the
		// rollover because COMPUTE_FLAG orders (iter, step) lexicographically.
		uint32_t iter;
		int64_t flag;
		// The wire counterpart of `flag`. `flag` publishes a step the moment it completes
		// locally -- for a send that is when the message was handed to the transport, not when
		// its bytes left. `netFlag` publishes it only once the RDMA message has physically
		// drained, and is what netdepid/netdeps are checked against. Monotone in (iter, step)
		// under COMPUTE_FLAG exactly like `flag`, so it needs no special handling across the
		// iteration rollover.
		int64_t netFlag;
		bool busy;
		std::unordered_set<int16_t> tryReschedule; // TBs that should try rescheduling when this TB reaches flag
		std::unordered_set<int16_t> netTryReschedule; // ... and when it reaches netFlag
		TBState(): bid(-1), global_step(0), local_step(0), iter(0), flag(-1), netFlag(-1), busy(false){}
		TBState(int16_t id): bid(id), global_step(0), local_step(0), iter(0),
      flag(-1), netFlag(-1), busy(false){}
	};

/*	struct TransferState{
		int16_t firstPendingDep;
		int16_t nPendingDeps;
		std::unordered_set<int8_t> dependentTBs; // needing retry scheduling
		TransferState(): firstPendingDep(-1), nPendingDeps(-1){}
		TransferState(int16_t firstDep, int16_t nDeps): firstPendingDep(firstDep), nPendingDeps(nDeps){}
	}; */

	struct PendingTransfer{
		int16_t bid;
		int16_t sid; //local sid
		uint32_t receivedBytes;
		uint32_t pendingBytes;
		int8_t op;
		uint16_t srcBuf;
		int16_t srcOffset;
		uint16_t dstBuf;
		int16_t dstOffset;
		// lazily allocated when op==MSCCL_RECV_REDUCE_COPY and correctness check is enabled:
		// holds raw incoming bytes until pendingBytes is reached, then a single ReduceAdd is
		// applied and the buffer freed. Deferring the reduce to completion (rather than doing
		// it per-fragment) avoids splitting a data element across two fragments, since RDMA
		// packet boundaries aren't guaranteed aligned to the element size the way the socket
		// path's Send() fragmentation is.
		uint8_t* scratchBuf;
		// Byte offset of this lane's slice within the transfer's destination range. Zero for a
		// single-lane transfer; with NIC merging a transfer is cut into one contiguous slice per
		// lane (see MscclChannel::LaneSlice) and each lane's bytes land at dstOffset + this.
		uint32_t dstByteShift;
		// Byte offset of the pipeline slice this transfer belongs to, within each msccl chunk
		// (the kernel's `gridOffset`, in bytes). Composes with dstByteShift: bytes land at
		// dstOffset*chunkBytes + gridByteOff + dstByteShift + receivedBytes. Zero when
		// pipelining is off, which is why every buffer address below reduces to the old one.
		uint32_t gridByteOff;
		// Which sub-transfer of the maxAllowedCount loop this is (see
		// CollectivesApplication::m_maxAllowedCount). A step moving `count` chunks is emitted as
		// several messages, and each needs its own lane countdown, so this is part of the key
		// into m_recvLanesLeft. 0 when the step is not split.
		uint16_t part;
		// Fused reductions (rrs / rrcs): arrivals are added into accumBuf (+ dstByteShift) as they
		// land, whole elements at a time (reducedBytes so far; the raw bytes wait in scratchBuf
		// until an element is complete), and the op forwards from there. nullptr otherwise.
		uint8_t* accumBuf = nullptr;
		uint32_t reducedBytes = 0;
		PendingTransfer(): bid(-1), sid(-1), receivedBytes(0), pendingBytes(0), op(-1), srcBuf(3), srcOffset(-1), dstBuf(3), dstOffset(-1), scratchBuf(nullptr), dstByteShift(0), gridByteOff(0), part(0){}
		PendingTransfer(int16_t bId, int16_t sId, uint32_t bytes, int8_t Op, uint16_t srcbuf, uint16_t srcoff, uint16_t dstbuf, int16_t dstoff): bid(bId), sid(sId),
										receivedBytes(0), pendingBytes(bytes), op(Op), srcBuf(srcbuf), srcOffset(srcoff), dstBuf(dstbuf), dstOffset(dstoff), scratchBuf(nullptr), dstByteShift(0), gridByteOff(0), part(0){}
	};

	// bytes that arrived on a peer's connection before a matching Recv()/RecvRedCp() was
	// posted by this node's own step interpreter -- the symmetric counterpart to
	// PendingTransfer for the "data-first" ordering case. Modeled as one continuous,
	// undifferentiated byte stream per peer (like a raw socket stream), not a queue of
	// discretely-sized transfers: nothing about transfer boundaries crosses the wire, so
	// the receiver has no way to know them in advance and doesn't need to -- a future
	// Recv()/RecvRedCp() call simply claims exactly the byte count it locally expects off
	// the front, in FIFO order. If a rank's algorithm XML miscounts elements relative to
	// its peer, the stream desyncs from that point on (silently, exactly as it would on
	// real hardware) rather than being caught by any cross-check here.
	struct UnclaimedBytes{
		uint32_t gotBytes; // bytes arrived from this peer but not yet claimed by a Recv()/RecvRedCp() call
		uint8_t* stagingBuf; // nullptr if correctness check disabled; grows (realloc) as bytes arrive
		UnclaimedBytes(): gotBytes(0), stagingBuf(nullptr){}
	};

	// Forwarding state of one sub-transfer of a fused receive-and-send op (rcs), from the moment
	// it is posted until its last slice has been handed to the send qps.
	//
	// It models the MSCCL kernel's prims.recvCopySend (prims_simple.h genericOp): the op's
	// elements are cut into at most SlicePerChunk slices, and slice k is forwarded only once the
	// WHOLE of slice k has landed -- store-and-forward per slice, cut-through across slices. The
	// bytes land in the op's dst exactly as for a plain recv, and the forward is sent from there:
	// RdmaHw reads a message's source pointer when it builds each packet, by which time the slice
	// is in place.
	//
	// The receive and the send can be striped over different numbers of lanes. Arrivals are
	// tracked per receive lane (each lane fills its contiguous slice of the transfer in order), and
	// each send lane forwards its own contiguous range in order, one piece per slice it overlaps,
	// so the downstream receiver's lane-i FIFO sees exactly its slice of the transfer.
	struct FusedForward{
		int16_t sendPeer = -1;
		uint32_t totalBytes = 0;
		uint32_t nElems = 0;
		uint16_t dstBuf = 0;
		int16_t dstOffset = -1;
		uint32_t gridByteOff = 0;
		uint32_t iter = 0;
		uint32_t mscclFlowId = 0;
		double rateGBps = 0.0;
		std::vector<uint32_t> sliceEnds;   // exclusive byte end of each non-empty slice, ascending
		std::vector<uint32_t> recvLanded;  // per receive lane: bytes of its slice landed so far
		std::vector<uint32_t> sendFwd;     // per send lane: transfer byte offset forwarded up to
		std::vector<Ptr<FabricConnection>>* lanes = nullptr; // the send connection's lanes
		// Where the forwarded bytes are read from: nullptr = the op's dst (rcs); rrcs's dst, which
		// holds src (+) arrival; or rrs's private buffer (src (+) arrival, stored nowhere else).
		uint8_t* fwdBase = nullptr;
	};

	// One message waiting out the SendOverhead before it reaches its connection. Bundled because
	// ns-3's MakeEvent takes at most six arguments after the object.
	struct DeferredLanePush{
		Ptr<FabricConnection> conn;
		uint32_t bytes;
		uint8_t* srcDataPtr;
		uint32_t mscclFlowId;
		DataRate paceRate;
		int16_t bid;
		int16_t sid;
		uint32_t iter;
		uint16_t part;
		int16_t sendpeer;
		uint32_t nElems;
		uint32_t creditCost;
	};

	// How a connection picks the NIC it is bound to. Deliberately an explicit three-way choice
	// rather than a bool: NIC selection used to be a side effect of whether the switch JSON was
	// parsed, which fused it with custom flow-id forwarding and made the two impossible to
	// ablate separately.
	// Unscoped with a fixed underlying type, matching DataType::Type: ns-3's EnumValue and
	// MakeEnumChecker both take int, so a scoped enum would not convert.
	enum NicSelection : uint8_t {
		// Follow the NIC the schedule dictates (switch JSON -> GPU::PushPeerNic). One qp per
		// connection, pinned to the plane whose switches hold that connection's flow rules.
		// Requires a switch JSON parsed with pinNics enabled.
		NIC_SCHEDULED,
		// NCCL_IB_MERGE_NICS: fuse the NICs reaching a peer into one logical device, open one qp
		// per NIC, and split every message across them (>1 qp per connection).
		NIC_MERGED,
		// One qp per connection, NICs handed out by RdmaHw's node-global round-robin rotation.
		// Flow-level round robin -- the unmerged baseline.
		NIC_ROUND_ROBIN
	};

	// How a switch-multicast connection (a `<tb send="a,b,...">`) is made reliable. The data path
	// is the same either way -- one qp per tree, copied to every receiver by the switches.
	enum MulticastTransport : uint8_t {
		// Every receiver acks as on a unicast; the sender keeps one cumulative ack per receiver
		// and advances on their minimum, acting on a NAK only from the slowest receiver. This is
		// the aggregation rule of in-switch designs such as Cepheus, run at the sender instead,
		// so the sender's NIC sees every receiver's ack rather than one merged stream.
		MCAST_ACK_AGGREGATION,
		// Unreliable datagram (InfiniBand UD multicast; Khalilov et al., SC 2024): no acks on
		// this connection at either end, completion at transmit, and loss is unrecoverable --
		// it assumes a lossless fabric. Unicast connections keep acks unless L2AckInterval is
		// 0, which turns acks off everywhere.
		MCAST_UD
	};

	// Ceiling on lanes per RDMA connection (see CollectivesApplication::GetRdmaLaneCount).
	// Mirrors NCCL_IB_MAX_DEVS_PER_NIC: a merged virtual device fuses at most this many
	// physical ports, so a connection over one never needs more parallel qps than this.
	#define MSCCL_MAX_RDMA_LANES 4

	// a single on-wire fragment of a Send(), queued for pacing onto the NIC.
	// the packet is fully constructed at Send() time so source data is captured
	// before any concurrent receive operations can overwrite the source buffer.
	struct PendingFragment{
		Ptr<Packet> packet; // fully constructed, header already attached
		Ptr<Socket> sock;   // channel-specific socket to send through
		PendingFragment(Ptr<Packet> pkt, Ptr<Socket> s) : packet(pkt), sock(s) {}
	};

	// helper class for channel modeling
	class MscclChannel {
		public:
			MscclChannel();
			MscclChannel(int id, Ptr<CollectivesApplication> app);
			~MscclChannel();
			void ConnectSendPeer(int peerId);
			// The receiving side of an in-switch reduction (see m_mergedGroups).
			void AddMergedRecv(const std::vector<int16_t>& contributors);
			bool IsMergedContributor(int16_t peer) const { return m_mergedFifoKey.count(peer) > 0; }
			// A contributor's connection into this channel's merged FIFO; once every contributor's
			// rx qp is in, RdmaHw steps them together (RdmaHw::MergeRxQps).
			void RegisterMergedRxQp(int16_t contributor, Ptr<RdmaRxQueuePair> rxQp);
			void SetupRecvPeer(int peerId);
			//void SetupListener();
			//void OnNewConnection(Ptr<Socket> newSock, const Address& from);
			//bool CanAcceptConnection(Ptr<Socket> sock, const Address& from);
			void SendCallback(Ptr<Socket> sock, uint32_t bytes);
			void RecvCallback(Ptr<Socket> sock);

			inline void PushPendingSend(Ptr<Socket> sendpeer, PendingTransfer send);
			void Send(int16_t bid, int16_t sid, int16_t sendPeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId = MSCCL_FLOW_ID_NONE, double rateGBps = 0.0, uint32_t gridByteOff = 0, uint32_t iter = 0, uint16_t part = 0);
			void Recv(int16_t bid, int16_t sid, int16_t recvPeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t gridByteOff = 0, uint16_t part = 0);
			// Fused receive-and-forward (XML type "rcs", the kernel's prims.recvCopySend): receives
			// nElems from recvpeer into (dstbuf, dstoff) like Recv(), and forwards them to sendpeer
			// slice by slice as each slice lands (see FusedForward). Completes, like a recv, once
			// every byte has landed -- by which point every slice has been handed to the send qps;
			// its netFlag and network gate fire once the forwarded bytes have drained. RDMA send
			// peers only (unicast or multicast); InterpretAlgo rejects anything else.
			void RecvCpSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part);
			// Fused receive-reduce-forward, the kernel's prims.recvReduceSend ("rrs": src (+) arrival
			// is forwarded, nothing stored) and recvReduceCopySend ("rrcs": dst = src (+) arrival,
			// and forwarded). Sliced and forwarded exactly as rcs (FusedForward); the reduction
			// itself costs no time, as for rrc and re.
			void RecvRedSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part);
			// rrc: dst = src (+) arrival (the kernel's recvReduceCopy). src is copied into dst when the
			// step posts (its dependencies are met by then), and the arrival is added on landing.
			void RecvRedCp(int16_t bid, int16_t sid, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t gridByteOff = 0, uint16_t part = 0, uint16_t srcbuf = 3, int16_t srcoff = -1);
			void RecvRedCpSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part);
			#ifdef FLOW_ID_TEST
			uint32_t GetFlowId(int src, int dst);
			void SetFlowIdTable(std::map<std::pair<int, int>, uint32_t>* table);
			#endif

			// RDMA-fabric transport (gpu<->switch/nvswitch peers), as opposed to the
			// p2p PacketSocket path above (gpu<->gpu direct peers)
			void SendRdma(int16_t bid, int16_t sid, int16_t sendpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part);
			// eagerly establishes this channel's persistent RDMA connection to `peer` --
			// called once per (channel,peer) from CollectivesApplication::SetupRdmaPeers,
			// deferred one tick past Bootstrap() so every node's m_channels already exists
			// (see CollectivesApplication::Bootstrap()). Creates the peer's persistent qp and
			// force-creates the peer's RdmaRxQueuePair for this connection, hanging a callback
			// directly off it (RdmaRxQueuePair::m_perPktFn) -- that callback forwards straight
			// into OnBytesArrivedFromPeer, ignoring RdmaHw's wire-level sequence number entirely
			// (see OnBytesArrivedFromPeer's comment).
			void SetupRdmaSendPeer(int16_t peer);
			// The same over UET, for a peer CollectivesApplication::UsesUet names: one UET connection
			// for the data, and with SendCredits one back for the credits.
			void SetupUetSendPeer(int16_t peer);
			// The switch-multicast counterpart, for the multicast threadblock `bid`: ONE qp for the
			// whole tree (its packets carry the tree's flow id and the switches copy them), and an
			// rx qp on every receiver hanging this sender's bytes on that receiver's FIFO for us.
			// Called once per (channel, receiver set) from SetupRdmaPeers.
			void SetupRdmaGroupSendPeer(int16_t bid);
			// Brackets the maxAllowedCount sub-transfers of one send step, so the step-level
			// effects that fire when its bytes are off the wire -- the network gate and the
			// netFlag -- happen once, after every sub-transfer of every lane has drained, rather
			// than once per sub-transfer. Begin plants a sentinel on the countdown so it cannot
			// reach zero while parts are still being issued; End removes it, and whichever of
			// End or the last completion gets there last fires the step's effects. A step with
			// no sub-transfers at all (count 0) is therefore completed by End directly.
			void BeginSendStep(int16_t bid, int16_t sid, uint32_t iter);
			void EndSendStep(int16_t bid, int16_t sid, uint32_t iter);
			// Drops one outstanding lane (or the issuing sentinel) from a send step, firing the
			// step's gate and netFlag when the last one goes.
			void NoteSendLaneComplete(int16_t bid, int16_t sid, uint32_t iter);
			// bound as the RdmaDriver::AddQueuePair completion callback
			// `iter` is the pipeline iteration this message was posted under, bound at post time
			// because a send step completes immediately and the threadblock may have advanced
			// well past it by the time the bytes actually drain.
			void OnRdmaSendComplete(int16_t bid, int16_t sid, uint32_t iter, int16_t sendpeer, uint32_t nElems);
			// One message of NVLink sub-transfer (bid, sid, part) has left this GPU, or an op's
			// issuing sentinel is dropped; the last one completes the sub-transfer (m_nvlinkLeft).
			void NoteNvlinkSent(int16_t bid, int16_t sid, uint16_t part);

			void Close();
		private:
			// shared per-fragment matching logic for both transports (called directly from
			// RecvCallback for sockets, and from the perPktFn lambda registered in
			// SetupRdmaSendPeer for RDMA): matches incoming bytes against `peer`'s
			// locally-posted Recv()/RecvRedCp() order (m_pendingRecvQueue) using a purely
			// local write-offset accumulator (PendingTransfer::receivedBytes) -- no fragment
			// offset or transfer-size info from the sender is used or needed. Stages bytes in
			// m_unclaimedBytes if no matching Recv()/RecvRedCp() has been posted yet, and
			// completes the step once a transfer's full locally-expected byte count has
			// arrived.
			// `lane` identifies which of the peer's parallel connections these bytes arrived on.
			// With NIC merging a peer opens one qp per NIC, each carrying a fixed contiguous
			// slice of every transfer, so each lane is its own independent in-order byte stream
			// and gets its own pending-recv queue and unclaimed-byte staging area. Lane indices
			// are assigned in the same order on both ends (SetupRdmaSendPeer creates the sender's
			// qp and registers the receiver's callback for lane i in the same iteration), which
			// is what makes "lane i carries slice i" agree across the connection.
			void OnBytesArrivedFromPeer(int16_t peer, uint8_t lane, const uint8_t* payload, uint32_t fragSize);
			// Byte range of `lane` when `totalBytes` is cut into `nLanes` contiguous slices.
			// Cuts on element boundaries so no slice splits a data element, and is a pure
			// function of (totalBytes, nLanes, lane) so both ends compute the same split from
			// their own copy of the algorithm without exchanging anything.
			void LaneSlice(uint32_t totalBytes, uint8_t nLanes, uint8_t lane, uint32_t& offset, uint32_t& size) const;
			// Counts down a step's lanes; drives StepCompletionCallback (recv) / the network
			// gate (send) only once the last lane of that step has completed.
			void NoteRecvLaneComplete(int16_t bid, int16_t sid, uint16_t part);
			// shared body of Recv()/RecvRedCp(): claims bytes already sitting in
			// m_unclaimedBytes for `recvPeer` if any (a full or partial claim, in FIFO byte
			// order), else registers a new pending recv (m_pendingRecvQueue) to be matched by
			// a future arrival.
			void ClaimOrRegisterPendingRecv(int16_t bid, int16_t sid, int16_t recvPeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, int8_t op, uint32_t gridByteOff, uint16_t part, uint8_t* accum = nullptr);
			// The send connection's lanes for threadblock `bid` sending to `sendpeer` (a unicast
			// peer, or MSCCL_PEER_MULTICAST for the threadblock's tree). Fatal if none was set up.
			std::vector<Ptr<FabricConnection>>& ResolveSendLanes(int16_t bid, int16_t sendpeer);
			// Sends one message of `bytes` on lane `conn`. Completion is reported to
			// OnRdmaSendComplete(bid, sid, iter, sendpeer, nElems); the caller accounts for it on
			// m_sendLanesLeft.
			// deferWake: see FabricConnection::Send.
			// With a SendOverhead, the message reaches the connection that long after this call
			// (see PushLaneMessageNow): every RDMA message, plain send or rcs forward, passes here
			// once.
			// creditCost is how many of the connection's SendCredits the message takes: 1 for the
			// first message of an op on its lane, 0 for an rcs op's later slices (see SendCredits).
			void PushLaneMessage(Ptr<FabricConnection> conn, uint32_t bytes, uint8_t* srcDataPtr, uint32_t mscclFlowId, DataRate paceRate, int16_t bid, int16_t sid, uint32_t iter, uint16_t part, int16_t sendpeer, uint32_t nElems, uint32_t creditCost, bool deferWake = false);
			void PushLaneMessageNow(Ptr<FabricConnection> conn, uint32_t bytes, uint8_t* srcDataPtr, uint32_t mscclFlowId, DataRate paceRate, int16_t bid, int16_t sid, uint32_t iter, uint16_t part, int16_t sendpeer, uint32_t nElems, uint32_t creditCost, bool deferWake);
			// SendCredits, receiving side: this channel has consumed one op's slice on `lane` from
			// `peer`. Over RDMA it posts a credit on its connection back to `peer` CreditPostDelay
			// later (PostCredit); over a direct link, `peer`'s channel gets the credit
			// P2pCreditDelay later (GrantSocketCredit). A no-op with credits off, for a byte count
			// of 0 (nothing was sent for it), and for a UD multicast tree (no credit qp).
			void ConsumedFromPeer(int16_t peer, uint8_t lane, uint32_t bytes);
			// SendCredits, receiving side: one credit, a MSCCL_CREDIT_BYTES message, on `conn`.
			void PostCredit(Ptr<FabricConnection> conn);
			// SendCredits, sending side, at connection setup: gives `peer` its credit qp back to
			// this channel for lane `lane`, and hangs this end's rx qp for it on OnCreditBytes.
			// `dataConn` is the connection the credits gate: the unicast lane's, or, with
			// memberIdx >= 0, the multicast tree `group`'s, whose receiver `peer` is at index
			// memberIdx.
			void SetupCreditReturn(int16_t peer, uint8_t lane, Ptr<FabricConnection> dataConn, int memberIdx, const std::vector<int16_t>& group);
			// SendCredits, sending side: `bytes` of credit messages arrived from `peer` on lane
			// `lane`'s credit qp. Runs inside RdmaHw's receive callback.
			void OnCreditBytes(int16_t peer, uint8_t lane, uint32_t bytes);
			// SendCredits, sending side, direct-link path: one credit back from `peer`; releases
			// the sends parked on it (m_sockParked).
			void GrantSocketCredit(int16_t peer);
			void PushDeferredLaneMessage(DeferredLanePush m); // PushLaneMessageNow, after the overhead
			// rcs: `lane`'s slice of sub-transfer (bid, sid, part) now has `landedBytes` in place.
			// Forwards every slice that has fully landed, and when the last one is forwarded drops
			// the sub-transfer's sentinel on the send countdown. Called wherever received bytes land,
			// always before the matching NoteRecvLaneComplete.
			void NoteFusedProgress(int16_t bid, int16_t sid, uint16_t part, uint8_t lane, uint32_t landedBytes);
			// Byte ends of the slices one fused op of `nElems` elements is cut into; see the
			// definition for the kernel's rule.
			std::vector<uint32_t> FusedSliceEnds(uint32_t nElems) const;

			int16_t m_id;
			DataType::Type m_dataType;
			TypeId m_socketType;
			Ptr<CollectivesApplication> m_app;
			Ptr<Socket> m_listenSocket;
			std::map<int16_t, Ptr<Socket>> m_sendPeerSockets;
			std::map<Ptr<Socket>, int16_t> m_recvSocketPeers;
			// posted via Recv()/RecvRedCp(), dst known, awaiting bytes; per peer, FIFO in the
			// order this node's own step interpreter posted them -- matches real hardware's
			// per-connection step ordering (destination is never derived from wire content)
			std::map<std::pair<int16_t, uint8_t>, std::queue<PendingTransfer>> m_pendingRecvQueue;
			// bytes that arrived before a matching Recv()/RecvRedCp() was posted; per peer, one
			// continuous unclaimed byte stream (symmetric early-arrival counterpart to
			// m_pendingRecvQueue) -- see UnclaimedBytes for why this isn't chunked by transfer.
			std::map<std::pair<int16_t, uint8_t>, UnclaimedBytes> m_unclaimedBytes;
			std::map<Ptr<Socket>, std::queue<PendingTransfer>> m_pendingSends;
			// persistent per-peer RDMA connection, established once in SetupRdmaSendPeer. One qp
			// per lane, in lane order: index i is pinned to the i'th NIC that reaches the peer,
			// mirroring how a merged multi-port device stripes its qps over its ports.
			std::map<int16_t, std::vector<Ptr<FabricConnection>>> m_connByPeer;
			// The peers of m_connByPeer reached without leaving the host: NVLink through an
			// NVSwitch, or PCIe through a root complex, the peers NCCL's P2P transport serves. A
			// send step to one ends when its last byte has left this GPU, not on posting: see
			// SendRdma. (A direct GPU-GPU link takes the socket path, which already does this.)
			std::set<int16_t> m_nvlinkPeers;
			// Per sub-transfer (bid, sid, part) to such a peer, messages that have not left yet.
			// Needs no iteration in the key: the step, so its threadblock, waits for it.
			std::map<std::tuple<int16_t, int16_t, uint16_t>, uint16_t> m_nvlinkLeft;
			// Switch-multicast connections, keyed by receiver set (ascending, as in
			// mscclThreadBlock::sendPeers). Always one lane: a tree leaves by one NIC.
			std::map<std::vector<int16_t>, std::vector<Ptr<FabricConnection>>> m_connByGroup;
			// SendCredits, RDMA. Sending side: what a credit arriving from (receiver, lane) gates,
			// one entry per receiver FIFO this channel feeds (a receiver keeps one FIFO per sender
			// lane, whichever connection fills it: see SetupCreditReturn). conn is null for a UD
			// tree's receiver, whose credits are not returned; the entry is there so that another
			// connection into the same FIFO is caught.
			struct CreditSink {
				Ptr<FabricConnection> conn; // the data connection the credits gate
				int memberIdx = -1;         // receiver index in `group`, or -1 for a unicast lane
				std::vector<int16_t> group; // the multicast tree, when memberIdx >= 0
				uint32_t bytesIn = 0;       // credit bytes received, short of a whole credit
			};
			std::map<std::pair<int16_t, uint8_t>, CreditSink> m_creditSinks;
			// Per RC multicast tree, credits each receiver has returned so far (beyond the initial
			// SendCredits). The tree's qp is granted the minimum, as its acks are aggregated.
			std::map<std::vector<int16_t>, std::vector<uint64_t>> m_groupCreditsReturned;
			// Receiving side: the connection this channel returns credits on, per (sender, lane).
			// Created by the sender's SetupCreditReturn on this node's RdmaHw; closed in Close().
			std::map<std::pair<int16_t, uint8_t>, Ptr<FabricConnection>> m_creditConnToSender;
			// In-switch reductions this channel receives (<tb recv="c1,c2,...">). The switches sum
			// the contributors' streams, so each summed packet arrives on one contributor's
			// connection -- whichever completed it -- and stands for the same bytes of all of them.
			// Every contributor's arrivals therefore feed ONE FIFO, filed under the lowest
			// contributor (m_mergedFifoKey: contributor -> that key), and its consumption returns a
			// credit to every contributor (m_mergedGroups: key -> contributors). The tree owns each
			// contributor's connection on this channel (the parser checks it), so nothing else
			// shares the FIFO.
			std::map<int16_t, int16_t> m_mergedFifoKey;
			std::map<int16_t, std::vector<int16_t>> m_mergedGroups;
			std::map<int16_t, std::map<int16_t, Ptr<RdmaRxQueuePair>>> m_mergedRxQps; // key -> contributor -> rx qp
			// SendCredits, direct-link (socket) path, sending side, per receiving peer: credit costs
			// of the sends posted so far, credits the receiver has returned, and the sends waiting
			// for one, each with its fragments (already built, in posting order).
			struct ParkedSocketSend {
				uint64_t creditSeq;
				Ptr<NetDevice> dev;
				std::queue<PendingFragment> frags;
			};
			std::map<int16_t, uint64_t> m_sockCreditsQueued;
			std::map<int16_t, uint64_t> m_sockCreditsReturned;
			std::map<int16_t, std::deque<ParkedSocketSend>> m_sockParked;
			// lanes still outstanding for a (bid, sid) step, recv side and send side.
			// m_recvLanesLeft is safe to key on (bid, sid) alone under pipelining: a threadblock
			// stays busy until its recv completes, so it can never have the same step
			// outstanding for two iterations at once.
			//
			// (m_recvLanesLeft's third key element is the sub-transfer index, since a split step
			// posts one recv per part and each needs its own countdown.)
			//
			// m_sendLanesLeft is not, hence the iteration in its key. A network send step completes
			// the moment the message is posted, and an NVLink one before its acks are in, so a threadblock can wrap around and re-post the same
			// (bid, sid) for the next iteration while the previous iteration's lanes are still
			// draining. Sharing one counter between them makes the second seed overwrite the
			// first, and the surplus completions then find no entry and each fire a step
			// completion of their own -- over-advancing netFlag past what has actually drained,
			// and releasing netdep waiters early.
			std::map<std::tuple<int16_t, int16_t, uint16_t>, uint8_t> m_recvLanesLeft;
			// uint16_t, not uint8_t: a fused op's step counts one message per slice per lane per
			// sub-transfer on top of the lanes, which a byte could overflow.
			std::map<std::tuple<int16_t, int16_t, uint32_t>, uint16_t> m_sendLanesLeft;
			// rcs sub-transfers still forwarding, keyed (bid, sid, part). Safe without the iteration
			// for the same reason as m_recvLanesLeft: the op completes on its receive side, so its
			// threadblock stays busy until the entry is gone.
			std::map<std::tuple<int16_t, int16_t, uint16_t>, FusedForward> m_fusedFwd;
			// rrs forwarding buffers; RdmaHw reads a message's bytes as it builds packets, so they
			// live until the channel closes.
			std::vector<uint8_t*> m_fusedRedBufs;
			// rcs / rrs / rrcs: post the forwarding state, then the receive (accum = where a
			// reduction's arrivals are added and the forward is read from; nullptr for rcs).
			void PostFused(int8_t op, int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint8_t* accum, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part);
			#ifdef FLOW_ID_TEST
			std::map<std::pair<int, int>, uint32_t>* m_flowIds;
			uint32_t m_flowId_counter = 0;
			#endif
	};


	// application
	class CollectivesApplication : public Application {

		public:
			static TypeId GetTypeId();
			CollectivesApplication();
			~CollectivesApplication();
			void SetAlgo(mscclAlgorithm* algo);
			void SetCurrChunkSize(uint32_t chunksize);
			Address GetPeerAddr(int16_t peerId, int id);
			Ptr<NetDevice> GetSendDevicePeer(int16_t peerId, int id);
			Ptr<NetDevice> GetRecvDevicePeer(int16_t peerId, int id);
			int GetPort();
			DataType::Type GetDataType();
		  TypeId GetSocketTypeId();
			void StepCompletionCallback(int16_t bid, int16_t sid);
			// One more completion for step (bid, sid), now being issued, to wait for (m_stepPartsLeft).
			void AddStepPart(int16_t bid, int16_t sid);
			// Opens the network gate declared by transfer (bid, sid), if it declares one. Called
			// from MscclChannel::OnRdmaSendComplete, i.e. when that step's RDMA message actually
			// completes on the qp -- the CQE a proxy thread could really reap. No-op for a step
			// with netGate == MSCCL_GATE_NONE.
			void OpenGateForStep(int16_t bid, int16_t sid, uint32_t iter);
			// Called when threadblock `bid`'s oldest outstanding network transfer has physically
			// drained. Advances that threadblock's netFlag to the value recorded for that step at
			// dispatch time and wakes anything parked on a netdepid/netdeps referring to it.
			void NoteNetworkStepComplete(int16_t bid);
			// Receives one remote pacing notification (XML remotenotify on `fromRank`'s recv) for
			// pipeline pass `iter`, and wakes any threadblock parked on a remotedep it satisfies.
			// Called by the notifying GPU's app, delayed by the modeled notification latency.
			void DeliverRemoteNotify(int16_t fromRank, uint32_t iter);
			DataBuffer* GetSrcBuffer();
			DataBuffer* GetDstBuffer();
			DataBuffer* GetScratchBuffer();
			void AllocBuffer(size_t size, DataBuffer* buf);
			void* GetBufferPtrRawBytes(uint16_t buf, size_t byte_offset);
			// `offset` is in whole msccl chunks; `gridByteOff` is the byte offset of the current
			// pipeline slice within that chunk (the kernel's gridOffset). Address is
			// offset*chunkBytes + gridByteOff.
			void* GetBufferPtr(uint16_t buf, int16_t offset, uint32_t gridByteOff = 0);
			void DumpBuffer(DataBuffer* buf, std::ostream& log);
			void SetCorrectnessCheck(bool enable);
			bool GetCorrectnessCheck() const;
			// queue fragments for transmission on the given (possibly shared) device,
			// pacing them onto the wire one at a time at the device's data rate
			void QueueFragmentsForDevice(Ptr<NetDevice> dev, std::queue<PendingFragment> frags);
			// RDMA-fabric helpers
			bool IsRdmaPeer(int16_t peer);
			Ptr<RdmaDriver> GetRdmaDriver();
			// Run this GPU's connections to other servers over `uet`. Every GPU of a run must be given
			// the same one, before the application starts; without it everything runs over RDMA.
			void SetUetTransport(Ptr<UetTransport> uet) { m_uet = uet; }
			Ptr<UetTransport> GetUetTransport() const { return m_uet; }
			// Whether the connection to `peer` runs over UET: peers reached through an NVSwitch stay
			// on the ns-3 RDMA path, which is what models NVLink here.
			bool UsesUet(int16_t peer);
			Ipv4Address GetMyIp();
			Ipv4Address GetPeerIp(int16_t peer);
			uint32_t GetPeerWin(int16_t peer);
			uint64_t GetPeerBaseRtt(int16_t peer);
			MscclChannel* GetChannel(int16_t chanId); // lets a sender reach into the peer's matching channel directly
			// hands out a node-global, monotonically increasing counter for RDMA sport
			// allocation (see MscclChannel::SetupRdmaSendPeer). Must be shared across every
			// MscclChannel on this node, not scoped per channel -- the sport is the only field
			// that makes RdmaHw's (senderIp,senderSport,pg) rx-qp key unique, and two channels
			// both connecting to the same peer would otherwise allocate the same sport and
			// collide on that key.
			uint16_t AllocateRdmaSport();
			// How many parallel RDMA connections ("lanes") this node opens to `peer`, i.e. how
			// many of its NICs a transfer to that peer is striped over. 1 unless NIC merging is
			// on. Modeled on NCCL's merged virtual device: NCCL_IB_MERGE_NICS fuses the ports of
			// one physical NIC into a single logical device, creates one qp per port, and splits
			// every message proportionally across them, rather than giving each connection a
			// single port. Cached, and computed as the min of the two ends' NIC counts so both
			// ends derive the same number without exchanging it.
			uint8_t GetRdmaLaneCount(int16_t peer);
			// True if the parsed switch JSON pinned this node's connection to `peer` (any
			// channel) to a specific NIC. GetRdmaLaneCount used to consult this to stop a pinned
			// connection from also being merged; NicSelection makes those mutually exclusive by
			// construction, so this is now only a diagnostic ("did the JSON actually pin me?").
			bool HasScheduledNicToward(int16_t peer);
			NicSelection GetNicSelection() const { return m_nicSelection; }
			// Whether the RDMA connection (peer, chan) should put a MscclFlowIdHeader on the
			// wire: true only when network flow ids are enabled AND this connection's schedule
			// steps actually name any. Cached per (peer, chan).
			//
			// In most schedules this is exactly "this connection crosses the fabric": flow-id-bearing
			// and intra-NVSwitch connections are disjoint, and no connection mixes labelled with
			// unlabelled steps -- so intra-node RDMA never carries the header. A schedule that did mix
			// them would round up to "emit on all of this connection's steps", which stays correct:
			// unlabelled steps send MSCCL_FLOW_ID_NONE and switches fall through to ECMP.
			//
			// Where it is not, a fabric connection with no flow ids gets the header all the same, with
			// MSCCL_FLOW_ID_NONE in it: see NeedsFlowIdHeader in collectives.cc.
			bool ConnectionCarriesFlowIds(int16_t peer, int16_t chan);
			bool GetNetworkFlowIds() const { return m_networkFlowIds; }
			uint32_t GetFusedSendSlices() const { return m_fusedSendSlices; }
			Time GetSendOverhead() const { return m_sendOverhead; }
			// The overhead a message to `peer` pays: the per-peer table's entry when one is set
			// (SetSendOverheadByPeer), else the SendOverhead attribute. Multicast sends (no single
			// peer) take the attribute.
			Time GetSendOverhead(int16_t peer) const {
				return (peer >= 0 && (size_t) peer < m_sendOverheadByPeer.size()) ? m_sendOverheadByPeer[peer] : m_sendOverhead;
			}
			// Per-destination send overhead, indexed by peer rank, replacing the SendOverhead
			// attribute for unicast messages: for a fabric whose measured per-transfer latency
			// depends on the path (e.g. syccl_a100_32gpu: NVLink, same leaf, across the spine).
			// Empty (the default) leaves the attribute in force for every peer.
			void SetSendOverheadByPeer(const std::vector<Time>& byPeer) { m_sendOverheadByPeer = byPeer; }
			uint32_t GetSendCredits() const { return m_sendCredits; }
			Time GetCreditPostDelay() const { return m_creditPostDelay; }
			bool GetCreditHighPrio() const { return m_creditHighPrio; }
			uint32_t GetConnWindowBytes() const { return m_connWindowBytes; }
			Time GetP2pCreditDelay() const { return m_p2pCreditDelay; }
			uint32_t GetProtoChunkBytes() const { return m_protoChunkBytes; }
			bool GetHonorNetDeps() const { return m_honorNetDeps; }
			bool GetHonorRemoteDeps() const { return m_honorRemoteDeps; }
			bool GetHonorNvlinkDeps() const { return m_honorNvlinkDeps; }
			MulticastTransport GetMulticastTransport() const { return m_mcastTransport; }
			// The receiver set of multicast threadblock `bid` (mscclThreadBlock::sendPeers), or
			// empty if it is not one.
			std::vector<int16_t> GetSendGroup(int16_t bid) const;
			// When this rank's most recent step completed. After Simulator::Run() it is the
			// rank's collective finish time; the max over ranks is the collective's runtime,
			// unlike Simulator::Now(), which also counts whatever event ran last (a periodic
			// trace sampler, trailing acks).
			Time GetLastStepTime() const { return m_lastStepTime; }
			// Whether every threadblock on this rank ran all of its steps in every iteration, i.e.
			// the collective finished here. Simulator::Run() also returns when the event queue
			// merely drains -- which is what a deadlocked transfer or a gate that never opens does
			// -- so a scratch must ask this before trusting GetLastStepTime, which then reads as a
			// plausible (or zero) time. On false, `why` (if given) names the first unfinished
			// threadblock and where it is parked. StopApplication makes the same check, fatally,
			// but it only runs if something schedules a stop, and the sweep's scratches do not.
			bool IsComplete(std::string* why = nullptr) const;
			#ifdef FLOW_ID_TEST
			// void SetFlowIdTableForChannel(std::map<std::pair<int, int>, uint32_t>*, int channel);
			// void SetFlowIdTableForAllChannels(std::map<std::pair<int, int>, uint32_t>* table);
			void StoreFlowIdTable(std::map<std::pair<int, int>, uint32_t>* table);
			#endif

		protected:
  		void StartApplication() override;
  		void StopApplication() override;
			// inline TransferState* GetTransferState(int16_t bid, int16_t sid);
			Time GetLocalOpDelay(int8_t op);
			void NonTransferHandler(int16_t bid, int16_t sid, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t nElems, int8_t op, uint32_t gridByteOff); // add some fixed delay
			// Number of sub-transfers step (bid,sid) is split into by the count loop, and the
			// chunk offset / element count of sub-transfer `part`. See m_maxAllowedCount.
			uint16_t StepPartCount(const mscclTransfer* tran) const;
			void StepPart(const mscclTransfer* tran, uint32_t iter, uint16_t part, uint16_t& chunkOff, uint32_t& nElems) const;
			void RunStep(int16_t bid, int16_t sid);
			void TryScheduleNextStep(int16_t bid);
			// Marks `gate` open (idempotently) and re-runs every threadblock parked on it.
			void OpenGate(int16_t gate, uint32_t iter);
			// Rolls a threadblock over to its next gridOffset iteration: iter++, both step
			// counters back to 0. Split out of StepCompletionCallback because the barrier
			// release path below performs the same rollover on another threadblock's behalf.
			void AdvanceIteration(int16_t bid);
			// Grid-wide barrier at the gridOffset loop boundary. See the definition in
			// collectives.cc for what it models and why it is off by default.
			bool SyncBlocks(int16_t bid);
			void ReleaseIterBarrier();
			// Derives m_sliceElems / m_nLoops from m_protoChunkBytes and m_currChunkSize, and
			// rejects schedules whose features the pipelining model does not cover yet.
			void DerivePipelining();
			void InterpretAlgo();
			void Bootstrap();
			// establishes every channel's persistent RDMA send-peer connections. Deferred one
			// tick past Bootstrap() (via Simulator::ScheduleNow) so it only runs once every
			// node's own Bootstrap() has already constructed its m_channels map -- reaching
			// into a peer's channel here is otherwise a race across nodes. See
			// MscclChannel::SetupRdmaSendPeer for the per-(channel,peer) setup itself.
			void SetupRdmaPeers();
			void SendNextFragment(Ptr<NetDevice> dev);
			static Time GetTxTime(Ptr<NetDevice> dev, uint32_t bytes);
		private:
			DataType::Type m_dataType;
			mscclAlgorithm* m_algo;
			TypeId m_socket_tid;
			std::map<int16_t, TBState> m_TBStates; // maps tbId to last completed step
			// std::map<std::pair<int8_t, int16_t>, TransferState> m_transferStates; // transfer (tbId, sId) -> pending dependences info
			uint32_t m_currChunkSize;
			uint32_t m_currWorkId = 0;
			// Pipelining (the MSCCL kernel's gridOffset loop). A schedule's chunk is not shipped
			// as one message: the kernel replays the *entire* threadblock schedule once per
			// `chunkSize`-sized slice of it, with no barrier between replays, so a relay
			// threadblock starts forwarding slice 0 while its producer is still pushing slice 1.
			//
			// m_protoChunkBytes is the NCCL transport's per-iteration granularity, i.e.
			// (buffSize/NCCL_STEPS)*chunkSteps -- roughly 1-2 MiB for the SIMPLE protocol at
			// NCCL's default 4 MiB buffer. 0 disables pipelining entirely (m_nLoops == 1), which
			// reproduces the pre-pipelining behaviour byte for byte and is the default so that
			// existing scenarios keep their results until they opt in.
			//
			// m_sliceElems / m_nLoops are derived from it against m_currChunkSize in
			// InterpretAlgo. Every rank derives them from the same three globally-agreed inputs,
			// so they agree without any handshake -- the same property MscclChannel::LaneSlice
			// already relies on.
			//
			// Not modeled yet: send-side flow control. On real hardware a producer threadblock
			// cannot run arbitrarily far ahead of its consumer, because the NCCL transport's
			// ring buffer only holds NCCL_STEPS outstanding steps and the prims send blocks for
			// a credit once it is full. Here a network send step completes the instant the message is
			// handed to the RDMA engine (see MscclChannel::SendRdma), so a producer can post
			// every iteration back to back. That makes injection no more aggressive than the
			// unpipelined case -- which posts the whole chunk at once regardless -- but it does
			// mean the sender is not throttled by the receiver the way it would be in practice.
			uint32_t m_protoChunkBytes = 0;
			uint32_t m_sliceElems = 0; // elements of a chunk covered by one iteration
			uint32_t m_nLoops = 1;     // number of gridOffset iterations
			// The kernel's maxAllowedCount: how many of a step's `count` chunks one sub-transfer
			// may carry. A step moving more than this is emitted as several messages, matching
			// the kernel's `for (c = 0; c < count; c += maxAllowedCount)` loop. Derived in
			// DerivePipelining as chunkEffectiveSize/sizePerMscclChunk, i.e. how many whole
			// chunks fit the transport's staging buffer, so it collapses to 1 in exactly the
			// regime where m_nLoops > 1. 0 means "no cap" and is what ProtoChunkBytes == 0
			// selects, leaving a step a single message exactly as before.
			uint32_t m_maxAllowedCount = 0;
			// Sub-transfers of a step still outstanding, for steps the count loop split. Seeded
			// by RunStep before it issues any of them and counted down by StepCompletionCallback,
			// which only advances the threadblock once the last one lands -- the kernel likewise
			// publishes a step's flag after the whole count loop, not per iteration of it. Absent
			// for an unsplit step, which is the common case.
			std::map<std::pair<int16_t, int16_t>, uint16_t> m_stepPartsLeft;
			// SyncBlocks attribute: barrier every threadblock at the gridOffset loop boundary
			// instead of letting each roll over the instant its own last step lands. Off by
			// default, which is the pre-existing (and kernel-faithful) overlapping behaviour.
			bool m_syncBlocks = false;
			// FusedSendSlices attribute: how many slices a fused receive-and-send op (rcs) forwards
			// one sub-transfer in. 2 is the MSCCL kernel's SlicePerChunk (ProtoSimple<2, 2>); 1 is
			// store-and-forward of the whole sub-transfer. See MscclChannel::FusedSliceEnds.
			uint32_t m_fusedSendSlices = 2;
			// SendOverhead attribute: how long after a send is posted its message reaches the NIC's
			// qp, per message (every lane of every sub-transfer, and every rcs forward). A latency,
			// not an occupancy: messages posted together wait it concurrently, the step itself
			// does not wait it out (an NVLink send's does), and ACKs never pay it. 0, the default, is the
			// unchanged behaviour. For a host-staged fabric (GPUDirect off), it carries the
			// per-message staging cost that would otherwise sit on the GPU-host link as a delay,
			// where every packet and every ACK would pay it.
			Time m_sendOverhead = Seconds(0);
			// SetSendOverheadByPeer's table (empty: the attribute applies to every peer).
			std::vector<Time> m_sendOverheadByPeer;
			// SendCredits / CreditPostDelay / P2pCreditDelay attributes: how many ops each
			// connection lane may have outstanding before its receiver has consumed them, and how
			// long after the receiver consumes one it posts the credit (RDMA: a message on its
			// credit qp, which then crosses the network) or the credit reaches the sender (direct
			// link). 0 credits is the earlier behaviour (only the ack-freed MaxMsgsInFlight window).
			uint32_t m_sendCredits = 2;
			Time m_creditPostDelay = Seconds(0);
			bool m_creditHighPrio = true;    // CreditHighPrio attribute
			uint32_t m_connWindowBytes = 0;  // ConnWindowBytes attribute
			Time m_p2pCreditDelay = Seconds(0);
			// Threadblocks that must reach the barrier before it releases: those with at least
			// one step, since a zero-step threadblock never completes a step and so could never
			// arrive. Computed once in InterpretAlgo.
			uint32_t m_iterBarrierParticipants = 0;
			// Threadblocks currently parked at the barrier, in arrival order. Never grows past
			// m_iterBarrierParticipants: the last arrival releases the whole set and clears it,
			// so one vector serves every boundary in turn -- a threadblock cannot reach barrier
			// k+1 without having been released from barrier k.
			std::vector<int16_t> m_iterBarrierParked;
			// Elements this iteration covers (the kernel's `nelem`): m_sliceElems, except on the
			// final iteration where the chunk may not divide evenly.
			uint32_t SliceElemsForIter(uint32_t iter) const;
			// Byte offset of `iter`'s slice within a chunk (the kernel's `gridOffset`, in bytes).
			uint32_t GridByteOffsetForIter(uint32_t iter) const;
			bool m_correctnessCheck = false;
			int m_port = 5000;
			std::map<int, MscclChannel> m_channels;
			// per-device fragment pacing state; shared across MscclChannels whose
			// sockets resolve to the same underlying NetDevice
			std::map<Ptr<NetDevice>, std::queue<PendingFragment>> m_pendingFragments;
			std::map<Ptr<NetDevice>, bool> m_sendInFlight;
			// std::map<int16_t, Address> m_peerAddr;
			// std::map<int16_t, Ptr<NetDevice>> m_deviceFromPeer;
			// std::map<std::pair<uint8_t, int16_t>, PendingTransfer> m_pendingRecvs;
			// std::map<Ptr<Socket>, std::queue<PendingTransfer>> m_pendingSends;
			DataBuffer m_srcBuf;
			DataBuffer m_dstBuf;
			DataBuffer m_scratchBuf;
			// Per-threadblock FIFO of the netFlag value each in-flight network transfer will
			// publish when it drains. Pushed at dispatch (RunStep), where the step's (iter,
			// global_step) is still current, and popped on completion -- which can be much later,
			// by which time the threadblock has moved on and that pair is no longer recoverable.
			// A FIFO rather than a map because a threadblock's messages complete in issue order:
			// they share one qp (or, with NIC merging, a fixed set of qps that each drain their
			// slice of every message in order).
			std::map<int16_t, std::queue<int64_t>> m_pendingNetFlag;
			Ptr<UetTransport> m_uet; // null: everything over RDMA
			uint16_t m_rdmaSportCounter = 0; // node-global; see AllocateRdmaSport
			// NicSelection attribute; see GetRdmaLaneCount and MscclChannel::SetupRdmaSendPeer
			NicSelection m_nicSelection = NIC_SCHEDULED;
			std::map<int16_t, uint8_t> m_rdmaLaneCount; // memoized GetRdmaLaneCount
			bool m_networkFlowIds = true;    // NetworkFlowIds attribute; see ConnectionCarriesFlowIds
			std::map<std::pair<int16_t, int16_t>, bool> m_connFlowIds; // memoized ConnectionCarriesFlowIds
			bool m_honorNetDeps = true;      // HonorNetDeps attribute; see TryScheduleNextStep
			// HonorRemoteDeps attribute. Independent of HonorNetDeps: when off, remotenotify sends
			// nothing and remotedep waits on nothing, so the run is identical to one on a
			// schedule without remote gates.
			bool m_honorRemoteDeps = true;
			// HonorNvlinkDeps attribute. Off by default, unlike the two above, so that a run that does
			// not ask for the NVLink order is the run of the same schedule without the gates.
			bool m_honorNvlinkDeps = false;
			// MulticastTransport attribute: how switch-multicast connections get reliability.
			MulticastTransport m_mcastTransport = MCAST_ACK_AGGREGATION;
			// RemoteNotifyDelay attribute: latency of one notification. Negative (the default)
			// means half the notifier->waiter base RTT, i.e. one-way propagation plus
			// serialization of the path, as if the notification were a tiny RDMA write.
			Time m_remoteNotifyDelay = NanoSeconds(-1);
			// Remote gate state, keyed (pipeline pass, notifying rank). Keyed by pass because the
			// ordinals restart every pass, exactly like the other dependences: a notifier already
			// in pass k+1 must not satisfy a waiter still in pass k. Maps rather than vectors
			// because a notification may arrive before this app has sized anything.
			std::map<std::pair<uint32_t, int16_t>, uint32_t> m_remoteNotifyCount;
			std::map<std::pair<uint32_t, int16_t>, std::unordered_set<int16_t>> m_remoteWaiters;
			// Fires one notification per remotenotify rank of step (bid, sid), for pass `iter`.
			void SendRemoteNotifies(int16_t bid, int16_t sid, uint32_t iter);
			Time m_lastStepTime;             // see GetLastStepTime
			// Network gate state (see mscclTransfer::netGate/netWait), indexed [iter][gate]. Both
			// vectors are sized at InterpretAlgo from m_nLoops and mscclAlgorithm::maxNetGate, so
			// there is no MSCCL_MAX_GATES to tune.
			//
			// A gate is one-shot *within an iteration* and never closes; each iteration gets its
			// own independent set. That is the natural lift of what a gate means -- slice k of a
			// waiting op is held until slice k of the opening op is off the wire -- and it
			// matches how netdepid/netdeps and data dependences already resolve against the
			// waiter's own iteration. Flat, un-keyed gates would leave every iteration after the
			// first finding its gates already open, running completely unpaced.
			//
			// The level-triggered property OpenGate relies on survives the lift: a parked
			// threadblock is by definition not busy, and a threadblock's iteration only advances
			// in StepCompletionCallback, so it cannot change iteration while parked. A gate must
			// still never be cleared mid-run.
			std::vector<std::vector<uint8_t>> m_gateOpen;                       // [iter][gate] -> open?
			std::vector<std::vector<std::unordered_set<int16_t>>> m_gateWaiters; // [iter][gate] -> parked tbs
			#ifdef FLOW_ID_TEST
			std::map<std::pair<int, int>, uint32_t>* m_flowIds;
			#endif
	};
} // namespace ns3
#endif
