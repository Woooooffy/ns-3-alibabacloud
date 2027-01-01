#include "collectives.h"
#include "ns3/switch-node.h"

#include <sstream>
#include <iomanip>
#include <functional>
#include <algorithm>

#define MSCCL_MAX_ITER 65536
// L2 overhead (e.g. PPP/eth header) added by the NetDevice on top of our packet,
// reserved when sizing fragments and used to keep fragment pacing from
// outrunning the device's actual transmission time
#define MSCCL_L2_OVERHEAD_BYTES 14

// RDMA-fabric transport constants: sport is allocated once per (channel, peer) connection,
// at bootstrap (see MscclChannel::SetupRdmaSendPeer), and reused for every subsequent
// Send() to that peer -- a persistent qp/connection per (channel,peer), mirroring how real
// NCCL keeps one long-lived connection per channel rather than opening a new one per
// message. This also gives RdmaHw's per-connection byte sequencing (ReceiverCheckSeq) a
// stable ordering guarantee to rely on. dport/pg are fixed since uniqueness only needs to
// hold on sport.
#define MSCCL_RDMA_SPORT_BASE 20000
#define MSCCL_RDMA_DPORT 21000
#define MSCCL_RDMA_PG 3
// The switches' strict-priority class, which ACKs use too: ahead of all data, never paused.
#define MSCCL_RDMA_CONTROL_PG 0
// One SendCredits credit on the wire: NCCL's clear-to-send, an inline RDMA write of one
// ncclIbSendFifo element (net_ib.cc, ncclIbPostFifo), 64 bytes.
#define MSCCL_CREDIT_BYTES 64

// The MSCCL runtime's gridOffset chunk at NCCL's default 4 MiB Simple buffer: 512 KiB per step
// (buffSize/NCCL_STEPS) x MSCCL_CHUNKSTEPS = 4. Used only where a fused op's slice floor needs a
// chunk size and pipelining is off (ProtoChunkBytes = 0); see MscclChannel::FusedSliceEnds.
#define MSCCL_DEFAULT_PROTO_CHUNK_BYTES (2u << 20)

// flags are a 3-tuple of (workindex, gridoffset_iter, step) and it follows a lexicographical order. a threadblock is ahead of another iff its flag is ahead
#define COMPUTE_FLAG(__WORKINDEX__,__GRIDOFFSET_ITER__,__STEP__) \
 	 MSCCL_MAX_ITER*MSCCL_MAX_NUM_STEPS*(uint64_t)__WORKINDEX__ + ((uint64_t)__GRIDOFFSET_ITER__ * MSCCL_MAX_NUM_STEPS + (uint64_t)__STEP__)

#define GET_WORKINDEX_FROM_FLAG(__FLAG__) \
  	(__FLAG__) / (MSCCL_MAX_ITER*MSCCL_MAX_NUM_STEPS)

namespace ns3 {

	NS_LOG_COMPONENT_DEFINE("CollectivesApplication");

	NS_OBJECT_ENSURE_REGISTERED(CollectivesApplication);
	MscclChannel::MscclChannel(){}
	MscclChannel::MscclChannel(int id, Ptr<CollectivesApplication> app): m_id(id), m_dataType(app->GetDataType()), m_socketType(app->GetSocketTypeId()), m_app(app){}
	MscclChannel::~MscclChannel(){}

/*	void MscclChannel::SetupListener() {
		m_listenSocket = Socket::CreateSocket(m_app->GetNode(), PacketSocketFactory::GetTypeId());
    // Accept callback: first decide whether to accept the connection
    m_listenSocket->SetAcceptCallback(
        MakeCallback(&MscclChannel::CanAcceptConnection, this),
        MakeCallback(&MscclChannel::OnNewConnection, this)
    );
		PacketSocketAddress addr;
    InetSocketAddress localAddr(Ipv4Address::GetAny(), m_app->GetPort());
    m_listenSocket->Bind(localAddr);
    m_listenSocket->Listen();
	} */

	#ifdef FLOW_ID_TEST
	uint32_t MscclChannel::GetFlowId(int srcId, int dstId){
		std::pair<int, int> key(srcId, dstId);
		if (m_flowIds == nullptr){
			NS_FATAL_ERROR("Flow id table not set in FLOW_ID_TEST mode.");
		}
		if (auto search = m_flowIds->find(key); search != m_flowIds->end()){
			return search->second;
		}
		// m_flowIds[key] = m_flowId_counter;
		// m_flowId_counter++;
		// return m_flowIds[key];
		NS_FATAL_ERROR("Flow Id not found for " << srcId << " to " << dstId << ".");
	}

	void MscclChannel::SetFlowIdTable(std::map<std::pair<int, int>, uint32_t>* table){
		m_flowIds = table;
	}
	#endif

	void MscclChannel::AddMergedRecv(const std::vector<int16_t>& contributors){
		const int16_t key = contributors.front();
		for (int16_t c : contributors){
			auto [it, fresh] = m_mergedFifoKey.emplace(c, key);
			if (!fresh && it->second != key){
				NS_FATAL_ERROR("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": GPU " << c
					<< " contributes to two different in-switch reductions received on this channel, so their streams"
					<< " would share its connection.");
			}
		}
		m_mergedGroups[key] = contributors;
	}

	void MscclChannel::RegisterMergedRxQp(int16_t contributor, Ptr<RdmaRxQueuePair> rxQp){
		const int16_t key = m_mergedFifoKey.at(contributor);
		std::map<int16_t, Ptr<RdmaRxQueuePair>>& got = m_mergedRxQps[key];
		got[contributor] = rxQp;
		const std::vector<int16_t>& members = m_mergedGroups.at(key);
		if (got.size() < members.size()) return;
		std::vector<Ptr<RdmaRxQueuePair>> qps;
		for (int16_t c : members) qps.push_back(got.at(c));
		m_app->GetRdmaDriver()->m_rdma->MergeRxQps(qps);
		NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": in-switch reduction of "
			<< members.size() << " contributors (FIFO of " << key << ") receives in step");
	}

	void MscclChannel::ConnectSendPeer(int peerId){
		Ptr<Socket> sock = Socket::CreateSocket(m_app->GetNode(), m_socketType);
		PacketSocketAddress addr;
		addr.SetSingleDevice(m_app->GetSendDevicePeer(peerId, m_id)->GetIfIndex());
		addr.SetPhysicalAddress(m_app->GetPeerAddr(peerId, m_id));
		addr.SetProtocol(COLLECTIVES_PROTOCOL);

		sock->Bind(addr);
		sock->Connect(addr);
		// sock->SetRecvCallback(MakeCallback(&MscclChannel::RecvCallback, this));
		sock->SetDataSentCallback(MakeCallback(&MscclChannel::SendCallback, this));
		m_sendPeerSockets[peerId] = sock;
	}

	void MscclChannel::SetupRecvPeer(int peerId) {
		Ptr<Socket> sock = Socket::CreateSocket(m_app->GetNode(), m_socketType);
		PacketSocketAddress addr;
		addr.SetSingleDevice(m_app->GetRecvDevicePeer(peerId, m_id)->GetIfIndex());
		addr.SetProtocol(COLLECTIVES_PROTOCOL);
		sock->Bind(addr);
		m_recvSocketPeers[sock] = peerId;
		sock->SetRecvCallback(MakeCallback(&MscclChannel::RecvCallback, this));
		// sock->SetDataSentCallback(MakeCallback(&MscclChannel::SendCallback, this));
	}

	void MscclChannel::SendCallback(Ptr<Socket> sock, uint32_t bytes){
		NS_LOG_FUNCTION(this);
		uint32_t sendSize = bytes;
		std::queue<PendingTransfer>& sendQueue = m_pendingSends.at(sock);
		NS_LOG_DEBUG("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": SendCallback bytes=" << bytes << " queueSize=" << sendQueue.size() << (sendQueue.empty() ? " EMPTY" : " frontPending=" + std::to_string(sendQueue.front().pendingBytes)));
		while (sendSize > 0 && !sendQueue.empty()){
			auto& cur = sendQueue.front();
			uint32_t take = std::min(sendSize, cur.pendingBytes);
			cur.pendingBytes -= take;
			sendSize -= take;
			if (cur.pendingBytes == 0){
				// logical packet fully sent
				NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": send step complete bid=" << (int)cur.bid << " sid=" << cur.sid);
				sendQueue.pop();
				// send should always be last op
				Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, m_app, cur.bid, cur.sid);
			}
		}
		if (sendSize > 0){
			NS_LOG_WARN("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": SendCallback has " << sendSize << " unaccounted bytes (queue empty). Leftover bytes lost.");
		}
	}

	static void ReduceAdd(void* dst, const void* src, uint32_t bytes, DataType::Type dtype){
		switch (dtype){
			case DataType::INT32: {
				int32_t* d = static_cast<int32_t*>(dst);
				const int32_t* s = static_cast<const int32_t*>(src);
				for (uint32_t i = 0; i < bytes / sizeof(int32_t); ++i) d[i] += s[i];
				break;
			}
			case DataType::INT16: {
				int16_t* d = static_cast<int16_t*>(dst);
				const int16_t* s = static_cast<const int16_t*>(src);
				for (uint32_t i = 0; i < bytes / sizeof(int16_t); ++i) d[i] += s[i];
				break;
			}
			case DataType::FLOAT32: {
				float* d = static_cast<float*>(dst);
				const float* s = static_cast<const float*>(src);
				for (uint32_t i = 0; i < bytes / sizeof(float); ++i) d[i] += s[i];
				break;
			}
			case DataType::FLOAT64: {
				double* d = static_cast<double*>(dst);
				const double* s = static_cast<const double*>(src);
				for (uint32_t i = 0; i < bytes / sizeof(double); ++i) d[i] += s[i];
				break;
			}
			default:
				NS_FATAL_ERROR("Unsupported data type for reduction");
		}
	}

	void MscclChannel::RecvCallback(Ptr<Socket> sock){
		NS_LOG_FUNCTION(this);
		while (sock->GetRxAvailable() > 0){
			Address from;
      Ptr<Packet> packet = sock->RecvFrom(from);
			uint32_t recvSize = packet->GetSize();
			MscclHeader hdr;
			if (recvSize >= hdr.GetSerializedSize()){
				packet->RemoveHeader(hdr);
				recvSize = packet->GetSize();
			}
			else NS_FATAL_ERROR("Received packet with incomplete header");
			uint8_t* tmp = (uint8_t*) malloc(recvSize);
			packet->CopyData(tmp, recvSize);
			// peer
			uint16_t peerId = static_cast<uint16_t>(m_recvSocketPeers.at(sock));
			if (peerId != hdr.GetSrcGpu() || m_app->GetNode()->GetId() != hdr.GetDstGpu()){
					// debug prints for now
					// TODO: forwarding not yet handled
				// happens rn because all sockets on the node receives and forwards up.
				// to be fixed
				NS_LOG_DEBUG("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": discarding packet from " << hdr.GetSrcGpu() << " to " << hdr.GetDstGpu() << ", expected peer " << peerId << ". fragOff=" << hdr.GetFragByteOffset() << " totalBytes=" << hdr.GetBytes());
				free(tmp);
				continue;
			}
			if (m_id != hdr.GetChannel()){
				// expected to happen sometimes
				// TODO: handle multiple links channel-socket-device assignments
				NS_LOG_DEBUG("Node " << m_app->GetNode()->GetId() << ": discarding packet for channel " << hdr.GetChannel() << " on channel " << (int)m_id << ". src=" << hdr.GetSrcGpu() << " fragOff=" << hdr.GetFragByteOffset() << " totalBytes=" << hdr.GetBytes());
				free(tmp);
				continue;
			}
			// optional debug cross-check only: the wire-carried dst buf/offset is never used
			// to decide where bytes go (see OnBytesArrivedFromPeer) -- it's compared here only
			// to surface a send/recv order or count mismatch between ranks' algorithm XML,
			// exactly the class of bug real hardware would silently misdeliver on.
			int16_t peerIdSigned = static_cast<int16_t>(peerId);
			auto sockLaneKey = std::make_pair(peerIdSigned, (uint8_t) 0);
			if (!m_pendingRecvQueue[sockLaneKey].empty()){
				const PendingTransfer& front = m_pendingRecvQueue[sockLaneKey].front();
				if (front.dstBuf != hdr.GetDstBuf() || front.dstOffset != (int16_t)hdr.GetDstOff()){
					NS_LOG_WARN("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id
						<< ": wire-carried dst=(" << hdr.GetDstBuf() << "," << hdr.GetDstOff()
						<< ") disagrees with locally-posted recv dst=(" << front.dstBuf << "," << front.dstOffset
						<< ") from peer " << peerId << " -- possible algorithm XML order/count mismatch.");
				}
			}
			// the p2p socket transport is always a single stream, i.e. lane 0
			OnBytesArrivedFromPeer(static_cast<int16_t>(peerId), 0, tmp, recvSize);
			free(tmp);
		}
	}

	// shared per-fragment matching logic for both transports (called directly from
	// RecvCallback for sockets, and from the perPktFn lambda registered in
	// SetupRdmaSendPeer for RDMA): matches incoming bytes against `peer`'s locally-posted
	// Recv()/RecvRedCp() order using a purely local write-offset accumulator
	// (PendingTransfer::receivedBytes) -- no fragment offset or transfer-size info from the
	// sender is used or needed. Stages bytes in m_unclaimedBytes if no matching
	// Recv()/RecvRedCp() has been posted yet.
	void MscclChannel::OnBytesArrivedFromPeer(int16_t peer, uint8_t lane, const uint8_t* payload, uint32_t fragSize){
		if (!m_mergedFifoKey.empty()){
			auto merged = m_mergedFifoKey.find(peer);
			if (merged != m_mergedFifoKey.end()) peer = merged->second;
		}
		auto laneKey = std::make_pair(peer, lane);
		auto& pendingQ = m_pendingRecvQueue[laneKey];
		if (!pendingQ.empty()){
			PendingTransfer& cur = pendingQ.front();
			const bool fusedRed = cur.op == MSCCL_RECV_REDUCE_SEND || cur.op == MSCCL_RECV_REDUCE_COPY_SEND;
			if (fusedRed){
				// Add whole elements as they complete (a fragment need not end on one), so the
				// forward below only ever reads finished sums.
				const uint32_t got = cur.receivedBytes + fragSize;
				const uint32_t elem = DataType::GetSizeBytes(m_dataType);
				const uint32_t upTo = got >= cur.pendingBytes ? cur.pendingBytes : got / elem * elem;
				if (m_app->GetCorrectnessCheck()){
					if (cur.scratchBuf == nullptr) cur.scratchBuf = (uint8_t*) malloc(cur.pendingBytes);
					memcpy(cur.scratchBuf + cur.receivedBytes, payload, fragSize);
					if (upTo > cur.reducedBytes)
						ReduceAdd(cur.accumBuf + cur.dstByteShift + cur.reducedBytes, cur.scratchBuf + cur.reducedBytes,
							upTo - cur.reducedBytes, m_dataType);
				}
				cur.reducedBytes = std::max(cur.reducedBytes, upTo);
			} else if (m_app->GetCorrectnessCheck()){
				if (cur.op == MSCCL_RECV_REDUCE_COPY){
					if (cur.scratchBuf == nullptr) cur.scratchBuf = (uint8_t*) malloc(cur.pendingBytes);
					memcpy(cur.scratchBuf + cur.receivedBytes, payload, fragSize);
				} else {
					uint8_t* dst = (uint8_t*) m_app->GetBufferPtr(cur.dstBuf, cur.dstOffset, cur.gridByteOff);
					memcpy(dst + cur.dstByteShift + cur.receivedBytes, payload, fragSize);
				}
			}
			cur.receivedBytes += fragSize;
			NS_LOG_DEBUG("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": recv frag from peer "
				<< peer << " lane " << (int)lane << " dst=(" << cur.dstBuf << "," << cur.dstOffset << ") fragBytes=" << fragSize
				<< " accum=" << cur.receivedBytes << "/" << cur.pendingBytes);
			// A fused op forwards whatever slices this fragment completed. The bytes are already in
			// dst (copied above), and this runs before the completion below, so by the time the op
			// completes its last slice has been handed to the send qps.
			if (cur.op == MSCCL_RECV_COPY_SEND && cur.receivedBytes <= cur.pendingBytes)
				NoteFusedProgress(cur.bid, cur.sid, cur.part, lane, cur.receivedBytes);
			if (fusedRed && cur.receivedBytes <= cur.pendingBytes)
				NoteFusedProgress(cur.bid, cur.sid, cur.part, lane, cur.reducedBytes);
			if (cur.receivedBytes < cur.pendingBytes) return;
			if (cur.receivedBytes > cur.pendingBytes){
				NS_FATAL_ERROR("Node " << m_app->GetNode()->GetId() << ": accumulator overshot for peer " << peer
					<< " dst=(" << cur.dstBuf << "," << cur.dstOffset << "): got " << cur.receivedBytes
					<< " expected " << cur.pendingBytes << ". Possible scheduling bug or duplicate packet.");
			}
			PendingTransfer done = cur; // copy out before pop invalidates the reference
			pendingQ.pop();
			ConsumedFromPeer(peer, lane, done.pendingBytes);
			if (m_app->GetCorrectnessCheck() && done.op == MSCCL_RECV_REDUCE_COPY){
				uint8_t* dst = (uint8_t*) m_app->GetBufferPtr(done.dstBuf, done.dstOffset, done.gridByteOff);
				ReduceAdd(dst + done.dstByteShift, done.scratchBuf, done.pendingBytes, m_dataType);
				free(done.scratchBuf);
			}
			if (fusedRed && done.scratchBuf) free(done.scratchBuf);
			NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id
				<< ": transfer complete from peer " << peer << " dst=(" << done.dstBuf << "," << done.dstOffset
				<< ") totalBytes=" << done.pendingBytes << " at t=" << Simulator::Now().GetNanoSeconds());
			// The step is done only when every lane's slice has landed; with one lane this is
			// an immediate fire, exactly as before.
			NoteRecvLaneComplete(done.bid, done.sid, done.part);
			return;
		}
		// early arrival: no Recv()/RecvRedCp() posted for this peer yet -- accumulate into
		// the unclaimed byte stream; a future Recv()/RecvRedCp() call will carve off exactly
		// the bytes it locally expects from the front, in FIFO order. Nothing about transfer
		// boundaries crosses the wire, so none is needed here.
		UnclaimedBytes& unclaimed = m_unclaimedBytes[laneKey];
		if (m_app->GetCorrectnessCheck()){
			unclaimed.stagingBuf = (uint8_t*) realloc(unclaimed.stagingBuf, unclaimed.gotBytes + fragSize);
			memcpy(unclaimed.stagingBuf + unclaimed.gotBytes, payload, fragSize);
		}
		unclaimed.gotBytes += fragSize;
	}

	// shared body of Recv()/RecvRedCp(): claims bytes already sitting in m_unclaimedBytes
	// for `recvPeer` if any (a full or partial claim, in FIFO byte order), else registers a
	// new pending recv to be matched by a future arrival.
	void MscclChannel::ClaimOrRegisterPendingRecv(int16_t bid, int16_t sid, int16_t recvPeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, int8_t op, uint32_t gridByteOff, uint16_t part, uint8_t* accum){
		const bool fusedRed = op == MSCCL_RECV_REDUCE_SEND || op == MSCCL_RECV_REDUCE_COPY_SEND;
		if (dstoff < 0 && !fusedRed) NS_FATAL_ERROR("Invalid offset");
		uint32_t bytes = nElems * DataType::GetSizeBytes(m_dataType);

		// One posted recv per lane. The sender cut this transfer into the same contiguous
		// slices (LaneSlice is a pure function of the byte count, and both ends derive the
		// byte count from their own copy of the algorithm), and sends slice i on lane i, so
		// matching lane i's stream against lane i's slice reassembles the transfer with no
		// per-fragment placement information on the wire. The step completes when the last
		// lane's slice does.
		// Keyed by sub-transfer as well as step: a step the count loop split posts one recv per
		// part, and each part must complete on its own so StepCompletionCallback's part counter
		// sees exactly one completion from each.
		const uint8_t nLanes = m_app->GetRdmaLaneCount(recvPeer);
		m_recvLanesLeft[std::make_tuple(bid, sid, part)] = nLanes;

		for (uint8_t lane = 0; lane < nLanes; ++lane){
			uint32_t laneOff = 0, laneBytes = 0;
			LaneSlice(bytes, nLanes, lane, laneOff, laneBytes);
			UnclaimedBytes& unclaimed = m_unclaimedBytes[std::make_pair(recvPeer, lane)];

			if (unclaimed.gotBytes >= laneBytes){
				// fully available: claim the front `laneBytes` worth, leave any remainder (e.g. the
				// start of a later transfer that also arrived early) for the next claim
				if (m_app->GetCorrectnessCheck() && unclaimed.stagingBuf){
					if (fusedRed) ReduceAdd(accum + laneOff, unclaimed.stagingBuf, laneBytes, m_dataType);
					else {
						uint8_t* dst = (uint8_t*) m_app->GetBufferPtr(dstbuf, dstoff, gridByteOff) + laneOff;
						if (op == MSCCL_RECV_REDUCE_COPY) ReduceAdd(dst, unclaimed.stagingBuf, laneBytes, m_dataType);
						else memcpy(dst, unclaimed.stagingBuf, laneBytes);
					}
				}
				uint32_t remaining = unclaimed.gotBytes - laneBytes;
				if (m_app->GetCorrectnessCheck() && unclaimed.stagingBuf){
					if (remaining > 0){
						memmove(unclaimed.stagingBuf, unclaimed.stagingBuf + laneBytes, remaining);
						unclaimed.stagingBuf = (uint8_t*) realloc(unclaimed.stagingBuf, remaining);
					} else {
						free(unclaimed.stagingBuf);
						unclaimed.stagingBuf = nullptr;
					}
				}
				unclaimed.gotBytes = remaining;
				ConsumedFromPeer(recvPeer, lane, laneBytes);
				// An empty lane carries nothing to forward, and may be claimed after the forward has
				// already finished (and its state gone) on the lanes before it.
				if ((op == MSCCL_RECV_COPY_SEND || fusedRed) && laneBytes > 0) NoteFusedProgress(bid, sid, part, lane, laneBytes);
				NoteRecvLaneComplete(bid, sid, part);
				continue;
			}

			PendingTransfer pt(bid, sid, laneBytes, op, 0, -1, dstbuf, dstoff);
			pt.dstByteShift = laneOff;
			pt.gridByteOff = gridByteOff;
			pt.part = part;
			pt.accumBuf = accum;
			if (unclaimed.gotBytes > 0 && fusedRed){
				// already streaming in: add the whole elements that arrived, keep the rest raw
				pt.receivedBytes = unclaimed.gotBytes;
				const uint32_t elem = DataType::GetSizeBytes(m_dataType);
				pt.reducedBytes = unclaimed.gotBytes / elem * elem;
				if (m_app->GetCorrectnessCheck()){
					pt.scratchBuf = (uint8_t*) malloc(laneBytes);
					if (unclaimed.stagingBuf){
						memcpy(pt.scratchBuf, unclaimed.stagingBuf, unclaimed.gotBytes);
						ReduceAdd(accum + laneOff, pt.scratchBuf, pt.reducedBytes, m_dataType);
					}
				}
				free(unclaimed.stagingBuf);
				unclaimed.stagingBuf = nullptr;
				unclaimed.gotBytes = 0;
				NoteFusedProgress(bid, sid, part, lane, pt.reducedBytes);
			} else if (unclaimed.gotBytes > 0){
				// still streaming in: promote to a pending transfer, carrying over what already
				// arrived, so future fragments from this peer (now matched via m_pendingRecvQueue)
				// land at the now-known destination
				pt.receivedBytes = unclaimed.gotBytes;
				if (op == MSCCL_RECV_REDUCE_COPY){
					pt.scratchBuf = (uint8_t*) malloc(laneBytes);
					if (unclaimed.stagingBuf) memcpy(pt.scratchBuf, unclaimed.stagingBuf, unclaimed.gotBytes);
				} else if (m_app->GetCorrectnessCheck() && unclaimed.stagingBuf){
					uint8_t* dst = (uint8_t*) m_app->GetBufferPtr(dstbuf, dstoff, gridByteOff) + laneOff;
					memcpy(dst, unclaimed.stagingBuf, unclaimed.gotBytes);
				}
				free(unclaimed.stagingBuf);
				unclaimed.stagingBuf = nullptr;
				unclaimed.gotBytes = 0;
				if (op == MSCCL_RECV_COPY_SEND) NoteFusedProgress(bid, sid, part, lane, pt.receivedBytes);
			}
			m_pendingRecvQueue[std::make_pair(recvPeer, lane)].push(pt);
		}
	}

	// One sub-transfer of a step's recv completes once every lane's slice of it has landed. The
	// counter is seeded per (step, sub-transfer) by ClaimOrRegisterPendingRecv; arrivals
	// decrement it without knowing the lane count, since the entry already carries it. Each
	// sub-transfer reports its own completion, and StepCompletionCallback's part counter is what
	// holds the threadblock until every one of them has.
	void MscclChannel::NoteRecvLaneComplete(int16_t bid, int16_t sid, uint16_t part){
		auto key = std::make_tuple(bid, sid, part);
		auto it = m_recvLanesLeft.find(key);
		if (it == m_recvLanesLeft.end()){
			// No counter seeded: this transfer was never posted through
			// ClaimOrRegisterPendingRecv. Treat it as single-lane and complete it directly.
			Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, m_app, bid, sid);
			return;
		}
		if (--(it->second) > 0) return;
		m_recvLanesLeft.erase(it);
		Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, m_app, bid, sid);
	}

	void MscclChannel::PushPendingSend(Ptr<Socket> sock, PendingTransfer send){
		m_pendingSends[sock].push(send);
	}

	void MscclChannel::Send(int16_t bid, int16_t sid, int16_t sendpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		if (sendpeer == MSCCL_PEER_MULTICAST){
			// Switch multicast is RDMA-only: there is no socket-path equivalent of a tree.
			SendRdma(bid, sid, sendpeer, nElems, srcbuf, srcoff, dstbuf, dstoff, mscclFlowId, rateGBps, gridByteOff, iter, part);
			return;
		}
		if (sendpeer < 0){
			NS_FATAL_ERROR("Send peer is negative in Send");
		}
		if (dstoff < 0){
			NS_FATAL_ERROR("Invalid dst offset in Send");
		}
		if (m_app->IsRdmaPeer(sendpeer)){
			SendRdma(bid, sid, sendpeer, nElems, srcbuf, srcoff, dstbuf, dstoff, mscclFlowId, rateGBps, gridByteOff, iter, part);
			return;
		}
		// gpu<->gpu p2p (socket) path: the host-side "rate" is ignored here, since this
		// direct link is paced by the device data rate (see SendNextFragment), not by the
		// schedule; only RDMA fabric transfers honor the XML rate.
		uint32_t totalBytes = nElems * DataType::GetSizeBytes(m_dataType);
		Ptr<Socket> sock = m_sendPeerSockets.at(sendpeer);
		int flowId = 0;
		#ifdef FLOW_ID_TEST
			flowId = GetFlowId(m_app->GetNode()->GetId(), sendpeer);
		#endif

		Ptr<NetDevice> dev = m_app->GetSendDevicePeer(sendpeer, m_id);
		uint32_t mtu = dev->GetMtu();
		MscclHeader templateHdr(m_app->GetNode()->GetId(), static_cast<uint16_t>(sendpeer), static_cast<uint16_t>(m_id), dstbuf, static_cast<uint16_t>(dstoff), totalBytes, flowId);
		uint32_t headerSize = templateHdr.GetSerializedSize();
		uint32_t maxPayload = mtu - headerSize - MSCCL_L2_OVERHEAD_BYTES;
		// round down to a multiple of the element size so fragment boundaries
		// never split an element; otherwise ReduceAdd misaligns across fragments
		uint32_t elemSize = DataType::GetSizeBytes(m_dataType);
		maxPayload -= maxPayload % elemSize;

		const uint8_t* srcData = m_app->GetCorrectnessCheck()
		    ? (const uint8_t*) m_app->GetBufferPtr(srcbuf, srcoff, gridByteOff)
		    : nullptr;

		std::queue<PendingFragment> frags;
		uint32_t totalWireBytes = 0;
		uint32_t offset = 0;
		while (offset < totalBytes){
			uint32_t fragPayload = std::min(maxPayload, totalBytes - offset);
			Ptr<Packet> pkt = srcData
			    ? Create<ns3::Packet>(srcData + offset, fragPayload)
			    : Create<ns3::Packet>(fragPayload);
			MscclHeader fragHdr(m_app->GetNode()->GetId(), static_cast<uint16_t>(sendpeer), static_cast<uint16_t>(m_id), dstbuf, static_cast<uint16_t>(dstoff), totalBytes, flowId, offset);
			pkt->AddHeader(fragHdr);
			totalWireBytes += pkt->GetSize();
			frags.emplace(pkt, sock);
			offset += fragPayload;
		}

		PendingTransfer send(bid, sid, totalWireBytes, MSCCL_SEND, srcbuf, srcoff, dstbuf, dstoff);
		m_pendingSends[sock].push(send);

		// SendCredits on a direct link (NCCL's P2P transport): the sender writes straight into the
		// receiver's FIFO, and its threadblock waits in waitPeer until the receiver has consumed
		// enough of it. Here the op's fragments wait instead, and since a socket send step
		// completes only when its bytes have gone (SendCallback), its threadblock waits with them.
		// One credit per op of more than 0 bytes, as on the RDMA path.
		if (m_app->GetSendCredits() > 0 && totalBytes > 0){
			const uint64_t seq = ++m_sockCreditsQueued[sendpeer];
			if (seq > m_app->GetSendCredits() + m_sockCreditsReturned[sendpeer]){
				m_sockParked[sendpeer].push_back(ParkedSocketSend{seq, dev, std::move(frags)});
				return;
			}
		}
		// pacing happens per physical device, since multiple channels may share one
		m_app->QueueFragmentsForDevice(dev, std::move(frags));
	}

	// Whether what `sender` sends to GPU `peer` on NIC `nic` leaves its host. It stays if the NIC leads
	// to the peer itself or to an NVSwitch that the peer is on too. An NVSwitchNode alone does not settle it: it can also be
	// the root complex a GPU reaches its network NIC through (mini_2gpu_1nic).
	static bool LeavesHost(Ptr<CollectivesApplication> sender, int16_t peer, uint32_t nic){
		auto farEnd = [](Ptr<NetDevice> dev) -> Ptr<Node> {
			Ptr<Channel> link = dev->GetChannel();
			if (!link || link->GetNDevices() != 2) return nullptr;
			return link->GetDevice(link->GetDevice(0) == dev ? 1 : 0)->GetNode();
		};
		Ptr<Node> peerNode = NodeList::GetNode(static_cast<uint32_t>(peer));
		Ptr<Node> hop = farEnd(sender->GetRdmaDriver()->m_rdma->m_nic[nic].dev);
		if (DynamicCast<SwitchNode>(hop)) return true;
		if (hop == peerNode) return false; // a direct GPU-GPU link
		for (uint32_t i = 0; i < hop->GetNDevices(); ++i)
			if (farEnd(hop->GetDevice(i)) == peerNode) return false;
		return true;
	}

	// Whether `qp`, from `sender` to GPU `peer`, carries a MscclFlowIdHeader even with no flow id to
	// put in it: with flow ids on, every connection does that leaves its host. A switch that forwards
	// by flow id reads one from every data packet, as nothing on the wire says whether the header is
	// there. Without it, payload bytes are taken for a flow id, and the packet follows that flow's
	// rule: zeros, as in a credit, name flow 0. With it, MSCCL_FLOW_ID_NONE sends the packet by ECMP.
	static bool NeedsFlowIdHeader(Ptr<CollectivesApplication> sender, int16_t peer, Ptr<RdmaQueuePair> qp){
		return sender->GetNetworkFlowIds()
			&& LeavesHost(sender, peer, sender->GetRdmaDriver()->m_rdma->GetNicIdxOfQp(qp));
	}

	// eagerly establishes this channel's persistent RDMA connection to `peer`: allocates
	// this connection's sport once (for its whole lifetime, not per Send() call -- the
	// receiver's ReceiverCheckSeq relies on all of this connection's bytes sharing one
	// sequence space to guarantee in-order delivery), force-creates the peer's rx qp and
	// hangs the byte-arrival callback on it once, and creates the persistent qp itself with
	// no message queued yet (autoClose=false, so idling between Send() calls never tears it
	// down -- see RdmaQueuePair::m_autoClose).
	void MscclChannel::SetupRdmaSendPeer(int16_t peer){
		Ptr<Node> peerNode = NodeList::GetNode(static_cast<uint32_t>(peer));
		Ptr<CollectivesApplication> peerApp =
			DynamicCast<CollectivesApplication>(peerNode->GetApplication(0));
		MscclChannel* peerChan = peerApp->GetChannel(m_id);
		int16_t myId = static_cast<int16_t>(m_app->GetNode()->GetId());

		// One lane per NIC this connection is striped over: 1 normally, or one per equal-cost
		// NIC when NIC merging is on (see CollectivesApplication::GetRdmaLaneCount). Both ends
		// compute the same count from the same rule, so lane i here is lane i there.
		const uint8_t nLanes = m_app->GetRdmaLaneCount(peer);

		// The NIC the schedule dictates, consulted only in NIC_SCHEDULED mode. On a multi-homed
		// fabric that choice picks the network plane, and a connection injected on the wrong
		// plane meets no flow rules at all along its path, silently reverting to ECMP.
		//
		// The other two modes ignore the pin even when a switch JSON has published one, which is
		// what lets NIC selection be ablated against an unchanged network configuration: the
		// same JSON can install switch forwarding rules while the host picks NICs some other way.
		uint32_t scheduledNic = RdmaQueuePair::NIC_UNPINNED;
		if (m_app->GetNicSelection() == NIC_SCHEDULED){
			DynamicCast<GPU>(m_app->GetNode())->GetPeerNic(peer, m_id, scheduledNic);
		}

		// Whether this connection has flow ids to put on the wire. One decision for the whole
		// connection, taken here so the sender can stamp the receiver's matching bit below rather
		// than have both ends derive it and risk disagreeing.
		const bool emitFlowIdHdr = m_app->ConnectionCarriesFlowIds(peer, m_id);

		// NICs reaching this peer, in ifIndex order. Lane i takes nics[i], the same
		// "devIndex = qpIndex % ndevs" striping a merged device uses over its ports.
		std::vector<int> nics;
		m_app->GetRdmaDriver()->m_rdma->GetNicsToward(m_app->GetPeerIp(peer), nics);

		std::vector<Ptr<FabricConnection>>& lanes = m_connByPeer[peer];
		lanes.clear();
		for (uint8_t lane = 0; lane < nLanes; ++lane){
			// node-global (not per-channel) -- see CollectivesApplication::AllocateRdmaSport for why
			uint16_t sport = static_cast<uint16_t>(MSCCL_RDMA_SPORT_BASE + m_app->AllocateRdmaSport());

			// Force-create (rather than wait for the first packet to lazily create) the peer's
			// RdmaRxQueuePair for this connection and hang the byte-arrival callback directly off
			// it -- this piggybacks on RdmaHw's own (senderIp,senderSport,pg) rx-qp key instead of
			// deriving a second, independent key, so uniqueness is guaranteed by construction as
			// long as sport is unique (see AllocateRdmaSport). Parameter mapping mirrors
			// RdmaHw::ReceiveUdp's GetRxQp(ch.dip, ch.sip, ch.udp.dport, ch.udp.sport, ch.udp.pg,
			// true) call from the sender's side of that connection: this node is "ch.sip"/"dip",
			// the peer is "ch.dip"/"sip", MSCCL_RDMA_DPORT is "ch.udp.dport"/"sport", and this
			// connection's freshly allocated sport is "ch.udp.sport"/"dport".
			// perPktFn forwards straight into the shared matching logic -- RdmaHw's wire-level
			// sequence number is deliberately ignored; the receiver derives everything it needs
			// (write offset, transfer boundaries) from its own local accumulators instead (see
			// OnBytesArrivedFromPeer). Binding `lane` here is what ties the receiver's slice of
			// each transfer to the sender's: this qp carries slice `lane`, so its arrivals are
			// matched against the receiver's lane-`lane` queue and land at that slice's offset.
			Ptr<RdmaRxQueuePair> rxQp = peerApp->GetRdmaDriver()->m_rdma->GetRxQp(
				m_app->GetPeerIp(peer).Get(), m_app->GetMyIp().Get(), MSCCL_RDMA_DPORT, sport, MSCCL_RDMA_PG, true);
			rxQp->m_perPktFn = [peerChan, myId, lane](const uint8_t* payload, uint32_t sz, uint64_t /*seqOffset*/){
				peerChan->OnBytesArrivedFromPeer(myId, lane, payload, sz);
			};
			// A contributor to an in-switch reduction the peer receives on this channel: its rx qp
			// joins the tree's other contributors' (the peer checks a merge has one lane).
			if (peerChan->IsMergedContributor(myId)) peerChan->RegisterMergedRxQp(myId, rxQp);

			uint32_t pinnedNic = (nLanes > 1)
				? (lane < nics.size() ? (uint32_t) nics[lane] : RdmaQueuePair::NIC_UNPINNED)
				: scheduledNic;

			NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id
				<< ": established persistent rx qp (sport=" << sport << ") for peer " << peer
				<< " lane " << (int)lane << "/" << (int)nLanes
				<< " at t=" << Simulator::Now().GetNanoSeconds());

			Ptr<RdmaQueuePair> qp = m_app->GetRdmaDriver()->AddQueuePair(
				m_app->GetNode()->GetId(), static_cast<uint32_t>(peer), /* tag */ 0, /* size */ 0, MSCCL_RDMA_PG,
				m_app->GetMyIp(), m_app->GetPeerIp(peer), sport, MSCCL_RDMA_DPORT,
				m_app->GetPeerWin(peer), m_app->GetPeerBaseRtt(peer), MSCCL_FLOW_ID_NONE, Callback<void>(), Callback<void>(),
				nullptr, /* autoClose */ false, pinnedNic);
			if (m_app->GetConnWindowBytes() > 0
				&& LeavesHost(m_app, peer, m_app->GetRdmaDriver()->m_rdma->GetNicIdxOfQp(qp))){
				qp->SetWin(std::max(1u, m_app->GetConnWindowBytes() / nLanes));
			}
			qp->m_emitFlowIdHdr = emitFlowIdHdr || NeedsFlowIdHeader(m_app, peer, qp);
			// Set from the sending side, alongside m_perPktFn and for the same reason: the
			// receiver cannot tell from the wire whether these packets carry a MscclFlowIdHeader
			// (there is no in-band marker), and it needs to know to size the payload correctly.
			// Stamping it here rather than recomputing it there makes disagreement impossible.
			rxQp->m_expectFlowIdHdr = qp->m_emitFlowIdHdr;
			if (!LeavesHost(m_app, peer, m_app->GetRdmaDriver()->m_rdma->GetNicIdxOfQp(qp))) m_nvlinkPeers.insert(peer);
			Ptr<FabricConnection> conn = Create<RdmaConnection>(m_app->GetRdmaDriver(), qp);
			if (m_app->GetSendCredits() > 0){
				conn->EnableCredits(m_app->GetSendCredits());
				SetupCreditReturn(peer, lane, conn, -1, {});
			}
			lanes.push_back(conn);
		}
	}

	void MscclChannel::SetupUetSendPeer(int16_t peer){
		Ptr<UetTransport> uet = m_app->GetUetTransport();
		Ptr<Node> peerNode = NodeList::GetNode(static_cast<uint32_t>(peer));
		Ptr<CollectivesApplication> peerApp =
			DynamicCast<CollectivesApplication>(peerNode->GetApplication(0));
		MscclChannel* peerChan = peerApp->GetChannel(m_id);
		const int16_t myId = static_cast<int16_t>(m_app->GetNode()->GetId());
		const uint8_t lane = 0; // see GetRdmaLaneCount

		Ptr<FabricConnection> conn = uet->Connect(m_app->GetNode(), peerNode,
			m_app->GetRdmaDriver()->m_rdma->m_maxMsgsInFlight,
			[peerChan, myId, lane](const uint8_t* payload, uint32_t sz){
				peerChan->OnBytesArrivedFromPeer(myId, lane, payload, sz);
			});
		m_connByPeer[peer] = std::vector<Ptr<FabricConnection>>{conn};
		if (m_app->GetSendCredits() == 0) return;
		conn->EnableCredits(m_app->GetSendCredits());
		// The credits' way back, as in SetupCreditReturn: a connection of the receiver's own.
		m_creditSinks[std::make_pair(peer, lane)].conn = conn;
		peerChan->m_creditConnToSender[std::make_pair(myId, lane)] = uet->Connect(peerNode, m_app->GetNode(),
			peerApp->GetRdmaDriver()->m_rdma->m_maxMsgsInFlight,
			[this, peer, lane](const uint8_t* /*payload*/, uint32_t sz){
				OnCreditBytes(peer, lane, sz);
			}, m_app->GetCreditHighPrio());
	}

	// One persistent qp for a whole multicast tree. What differs from SetupRdmaSendPeer:
	//   - one rx qp per RECEIVER, all keyed by this one sport, each delivering into that
	//     receiver's FIFO for this sender -- the receivers cannot tell a tree from a unicast;
	//   - always one lane, on the NIC facing the tree's root (GPU::GetGroupNic, from the switch
	//     JSON), because the tree is one stream leaving by one link;
	//   - the packets always carry the flow id: it is the only thing telling a switch to copy;
	//   - window and base RTT are the largest over the receivers, since with aggregated acks the
	//     qp advances at the pace of the farthest one;
	//   - `dip` is the first receiver's address. It only labels the packets: the switches forward
	//     them by flow id, and receivers accept them whatever it says.
	void MscclChannel::SetupRdmaGroupSendPeer(int16_t bid){
		const std::vector<int16_t> group = m_app->GetSendGroup(bid);
		if (group.size() < 2 || m_connByGroup.count(group)) return;
		const int16_t myId = static_cast<int16_t>(m_app->GetNode()->GetId());
		const bool ud = (m_app->GetMulticastTransport() == MCAST_UD);
		const uint16_t sport = static_cast<uint16_t>(MSCCL_RDMA_SPORT_BASE + m_app->AllocateRdmaSport());

		RdmaMulticastSpec spec;
		spec.noAck = ud;
		uint32_t win = 0;
		uint64_t baseRtt = 0;
		for (int16_t member : group){
			if (!m_app->IsRdmaPeer(member)){
				NS_FATAL_ERROR("Node " << myId << " chan " << (int)m_id << " TB " << bid << ": multicast receiver "
					<< member << " is not an RDMA fabric peer of this GPU, so no switch can reach it.");
			}
			Ptr<Node> peerNode = NodeList::GetNode(static_cast<uint32_t>(member));
			Ptr<CollectivesApplication> peerApp =
				DynamicCast<CollectivesApplication>(peerNode->GetApplication(0));
			MscclChannel* peerChan = peerApp->GetChannel(m_id);
			// Same parameter mapping as SetupRdmaSendPeer: this receiver is "sip", we are "dip".
			Ptr<RdmaRxQueuePair> rxQp = peerApp->GetRdmaDriver()->m_rdma->GetRxQp(
				m_app->GetPeerIp(member).Get(), m_app->GetMyIp().Get(), MSCCL_RDMA_DPORT, sport, MSCCL_RDMA_PG, true);
			rxQp->m_perPktFn = [peerChan, myId](const uint8_t* payload, uint32_t sz, uint64_t /*seqOffset*/){
				peerChan->OnBytesArrivedFromPeer(myId, 0, payload, sz);
			};
			rxQp->m_expectFlowIdHdr = true;
			rxQp->m_noAck = ud;
			rxQp->m_ackFromSelf = !ud;
			spec.memberIps.push_back(m_app->GetPeerIp(member).Get());
			win = std::max(win, m_app->GetPeerWin(member));
			baseRtt = std::max(baseRtt, m_app->GetPeerBaseRtt(member));
		}

		uint32_t nic = RdmaQueuePair::NIC_UNPINNED;
		DynamicCast<GPU>(m_app->GetNode())->GetGroupNic(group, m_id, nic);
		Ptr<RdmaQueuePair> qp = m_app->GetRdmaDriver()->AddQueuePair(
			m_app->GetNode()->GetId(), static_cast<uint32_t>(group[0]), /* tag */ 0, /* size */ 0, MSCCL_RDMA_PG,
			m_app->GetMyIp(), m_app->GetPeerIp(group[0]), sport, MSCCL_RDMA_DPORT,
			win, baseRtt, MSCCL_FLOW_ID_NONE, Callback<void>(), Callback<void>(),
			nullptr, /* autoClose */ false, nic, &spec);
		qp->m_emitFlowIdHdr = true;
		Ptr<FabricConnection> conn = Create<RdmaConnection>(m_app->GetRdmaDriver(), qp);
		m_connByGroup[group] = std::vector<Ptr<FabricConnection>>{conn};
		// SendCredits follow the tree's acks. With aggregated acks every receiver returns its own
		// credits and the tree may start an op once the slowest receiver's have covered it, as
		// its window advances on the slowest receiver's ack. UD has no acks and no credits: the
		// tree is not gated, and its receivers return nothing.
		if (m_app->GetSendCredits() > 0){
			if (!ud){
				conn->EnableCredits(m_app->GetSendCredits());
				m_groupCreditsReturned[group].assign(group.size(), 0);
			}
			for (size_t i = 0; i < group.size(); ++i)
				SetupCreditReturn(group[i], 0, ud ? nullptr : conn, static_cast<int>(i), group);
		}

		NS_LOG_INFO("Node " << myId << " chan " << (int)m_id << ": established multicast qp (sport=" << sport
			<< ", " << (ud ? "UD" : "aggregated acks") << ") for TB " << bid << " to " << group.size()
			<< " receivers on NIC " << nic);
	}

	// Cuts on element boundaries, spreading any remainder one element at a time over the low
	// lanes, so every lane's slice is a whole number of elements and the slices tile the
	// transfer exactly. Depends only on its arguments, so sender and receiver agree without
	// exchanging anything -- the same property the peer-keyed FIFO matching already relies on.
	void MscclChannel::LaneSlice(uint32_t totalBytes, uint8_t nLanes, uint8_t lane, uint32_t& offset, uint32_t& size) const {
		uint32_t elemSize = DataType::GetSizeBytes(m_dataType);
		uint32_t nElems = totalBytes / elemSize;
		uint32_t base = nElems / nLanes, rem = nElems % nLanes;
		uint32_t startElem = (uint32_t) lane * base + std::min<uint32_t>(lane, rem);
		uint32_t myElems = base + (lane < rem ? 1 : 0);
		offset = startElem * elemSize;
		size = myElems * elemSize;
	}

	// See the declaration: the sentinel keeps the step's lane countdown off zero while its
	// sub-transfers are being issued, so the step-level effects fire exactly once, after the
	// last lane of the last sub-transfer.
	void MscclChannel::BeginSendStep(int16_t bid, int16_t sid, uint32_t iter){
		m_sendLanesLeft[std::make_tuple(bid, sid, iter)] = 1;
	}

	void MscclChannel::EndSendStep(int16_t bid, int16_t sid, uint32_t iter){
		NoteSendLaneComplete(bid, sid, iter);
	}

	// Drops one outstanding lane (or the issuing sentinel) from a send step and, when the last
	// one goes, publishes the two things that mean "this step's bytes are off the wire": its
	// network gate opens and its netFlag advances. Both are step-level, so they must not fire
	// per lane or per sub-transfer.
	void MscclChannel::NoteSendLaneComplete(int16_t bid, int16_t sid, uint32_t iter){
		auto key = std::make_tuple(bid, sid, iter);
		auto it = m_sendLanesLeft.find(key);
		if (it == m_sendLanesLeft.end()) return; // not a tracked step
		if (--(it->second) > 0) return;
		m_sendLanesLeft.erase(it);
		// The gate id is looked up from the transfer rather than bound onto the callback, since
		// bid and sid identify it uniquely.
		m_app->OpenGateForStep(bid, sid, iter);
		// Releases any threadblock parked on a netdepid/netdeps naming this step.
		m_app->NoteNetworkStepComplete(bid);
	}

	std::vector<Ptr<FabricConnection>>& MscclChannel::ResolveSendLanes(int16_t bid, int16_t sendpeer){
		if (sendpeer == MSCCL_PEER_MULTICAST){
			auto g = m_connByGroup.find(m_app->GetSendGroup(bid));
			if (g == m_connByGroup.end()){
				NS_FATAL_ERROR("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << " TB " << bid
					<< ": multicast send but no multicast qp was established (SetupRdmaGroupSendPeer).");
			}
			return g->second;
		}
		auto it = m_connByPeer.find(sendpeer);
		if (it == m_connByPeer.end()){
			NS_FATAL_ERROR("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id
				<< ": SendRdma to peer " << sendpeer << " but no persistent qp was established -- "
				<< "peer " << sendpeer << " is missing from this channel's sendPeerInfo in the algorithm XML.");
		}
		return it->second;
	}

	// SendCredits. The sender charges one credit per op per lane (SendRdma, an rcs op's first
	// slice on the lane, and a socket Send), the receiver returns one per op per lane it consumes,
	// both only for a lane slice of more than 0 bytes. Both ends cut every op with the same
	// LaneSlice and consume a connection's ops in posting order, so the two counts stay in step.
	//
	// The way back mirrors NCCL. Over RDMA the receiver's proxy, once the GPU has freed the slot,
	// posts the next receive and writes a 64-byte clear-to-send into the sender's FIFO, on the
	// connection's own QP: here, CreditPostDelay after the
	// recv completes, a MSCCL_CREDIT_BYTES message on the receiver's credit qp for this
	// connection lane, scheduled and routed like any data. Over a direct link (P2P), the receiver
	// GPU's head update is a store the sender's GPU polls: here, P2pCreditDelay later, straight
	// to the sender's channel.
	void MscclChannel::ConsumedFromPeer(int16_t peer, uint8_t lane, uint32_t bytes){
		if (bytes == 0 || m_app->GetSendCredits() == 0 || peer < 0) return;
		if (!m_mergedGroups.empty()){
			// A merged FIFO's op consumed one op of every contributor's connection.
			auto group = m_mergedGroups.find(peer);
			if (group != m_mergedGroups.end()){
				for (int16_t c : group->second){
					auto it = m_creditConnToSender.find(std::make_pair(c, lane));
					if (it == m_creditConnToSender.end()) continue;
					Simulator::Schedule(m_app->GetCreditPostDelay(), &MscclChannel::PostCredit, this, it->second);
				}
				return;
			}
		}
		if (!m_app->IsRdmaPeer(peer)){
			Ptr<CollectivesApplication> peerApp =
				DynamicCast<CollectivesApplication>(NodeList::GetNode(static_cast<uint32_t>(peer))->GetApplication(0));
			const int16_t me = static_cast<int16_t>(m_app->GetNode()->GetId());
			Simulator::Schedule(m_app->GetP2pCreditDelay(), &MscclChannel::GrantSocketCredit, peerApp->GetChannel(m_id), me);
			return;
		}
		auto it = m_creditConnToSender.find(std::make_pair(peer, lane));
		if (it == m_creditConnToSender.end()) return; // a UD tree's receiver
		// Always a later event, even at 0 delay: this runs inside RdmaHw's receive callback.
		Simulator::Schedule(m_app->GetCreditPostDelay(), &MscclChannel::PostCredit, this, it->second);
	}

	void MscclChannel::PostCredit(Ptr<FabricConnection> conn){
		FabricMessage credit;
		credit.bytes = MSCCL_CREDIT_BYTES;
		credit.control = true;
		conn->Send(credit);
	}

	// NCCL returns the clear-to-send on the reverse direction of the data QP. A simulated qp is
	// one-way, so the receiver gets a qp of its own back to this sender, one per connection lane:
	// in the control class with CreditHighPrio and the data's otherwise, with a sport of the
	// receiver's own (its node-global counter, so the (sender ip, sport, pg) rx-qp key stays
	// unique), on the receiver's NIC for the lane as the data qp picks it. Acked like data. No flow id routes credits: they go by ECMP, which
	// with flow ids on takes a header saying so (NeedsFlowIdHeader).
	//
	// A receiver keeps one FIFO per sender lane, whichever connection fills it: a tree's bytes
	// land on the same lane-0 FIFO as a unicast connection's from the same sender (see
	// SetupRdmaGroupSendPeer). Its credits then could not say which connection they free, so
	// two connections into one FIFO are refused with credits on.
	void MscclChannel::SetupCreditReturn(int16_t peer, uint8_t lane, Ptr<FabricConnection> dataConn, int memberIdx, const std::vector<int16_t>& group){
		const int16_t myId = static_cast<int16_t>(m_app->GetNode()->GetId());
		const auto key = std::make_pair(peer, lane);
		if (m_creditSinks.count(key)){
			NS_FATAL_ERROR("Node " << myId << " chan " << (int)m_id << ": two connections feed receiver " << peer
				<< "'s lane-" << (int)lane << " FIFO for this sender (a multicast tree and a unicast connection, or "
				"two trees, on one channel), so SendCredits cannot tell their ops apart. Run with SendCredits=0.");
		}
		CreditSink& sink = m_creditSinks[key];
		sink.conn = dataConn;
		sink.memberIdx = memberIdx;
		sink.group = group;
		if (!dataConn) return; // UD tree: nothing comes back

		Ptr<CollectivesApplication> peerApp =
			DynamicCast<CollectivesApplication>(NodeList::GetNode(static_cast<uint32_t>(peer))->GetApplication(0));
		MscclChannel* peerChan = peerApp->GetChannel(m_id);
		const uint16_t sport = static_cast<uint16_t>(MSCCL_RDMA_SPORT_BASE + peerApp->AllocateRdmaSport());
		const uint16_t pg = peerApp->GetCreditHighPrio() ? MSCCL_RDMA_CONTROL_PG : MSCCL_RDMA_PG;
		const Ipv4Address peerIp = peerApp->GetMyIp();       // the credit qp's source
		const Ipv4Address myIpAtPeer = peerApp->GetPeerIp(myId); // ...and destination

		// This end's rx qp, with SetupRdmaSendPeer's parameter mapping and the roles swapped.
		Ptr<RdmaRxQueuePair> rxQp = m_app->GetRdmaDriver()->m_rdma->GetRxQp(
			myIpAtPeer.Get(), peerIp.Get(), MSCCL_RDMA_DPORT, sport, pg, true);
		rxQp->m_perPktFn = [this, peer, lane](const uint8_t* /*payload*/, uint32_t sz, uint64_t /*seqOffset*/){
			OnCreditBytes(peer, lane, sz);
		};

		// The receiver's NIC for this lane, by the data qp's rule from the receiver's side.
		uint32_t nic = RdmaQueuePair::NIC_UNPINNED;
		const uint8_t nLanes = (memberIdx < 0) ? peerApp->GetRdmaLaneCount(myId) : 1;
		if (nLanes > 1){
			std::vector<int> nics;
			peerApp->GetRdmaDriver()->m_rdma->GetNicsToward(myIpAtPeer, nics);
			if (lane < nics.size()) nic = static_cast<uint32_t>(nics[lane]);
		} else if (peerApp->GetNicSelection() == NIC_SCHEDULED){
			DynamicCast<GPU>(peerApp->GetNode())->GetPeerNic(myId, m_id, nic);
		}

		Ptr<RdmaQueuePair> creditQp = peerApp->GetRdmaDriver()->AddQueuePair(
			static_cast<uint32_t>(peer), static_cast<uint32_t>(myId), /* tag */ 0, /* size */ 0, pg,
			peerIp, myIpAtPeer, sport, MSCCL_RDMA_DPORT,
			peerApp->GetPeerWin(myId), peerApp->GetPeerBaseRtt(myId), MSCCL_FLOW_ID_NONE, Callback<void>(), Callback<void>(),
			nullptr, /* autoClose */ false, nic);
		creditQp->m_emitFlowIdHdr = NeedsFlowIdHeader(peerApp, myId, creditQp);
		rxQp->m_expectFlowIdHdr = creditQp->m_emitFlowIdHdr;
		peerChan->m_creditConnToSender[std::make_pair(myId, lane)] =
			Create<RdmaConnection>(peerApp->GetRdmaDriver(), creditQp);

		NS_LOG_INFO("Node " << peer << " chan " << (int)m_id << ": established credit qp (sport=" << sport
			<< ") back to sender " << myId << " lane " << (int)lane
			<< (memberIdx >= 0 ? " (multicast receiver)" : ""));
	}

	void MscclChannel::OnCreditBytes(int16_t peer, uint8_t lane, uint32_t bytes){
		CreditSink& sink = m_creditSinks.at(std::make_pair(peer, lane));
		sink.bytesIn += bytes;
		const uint32_t n = sink.bytesIn / MSCCL_CREDIT_BYTES;
		sink.bytesIn %= MSCCL_CREDIT_BYTES;
		if (n == 0) return;
		if (sink.memberIdx < 0){
			sink.conn->GrantCredits(n);
		} else {
			std::vector<uint64_t>& back = m_groupCreditsReturned.at(sink.group);
			const uint64_t before = *std::min_element(back.begin(), back.end());
			back[sink.memberIdx] += n;
			const uint64_t after = *std::min_element(back.begin(), back.end());
			if (after == before) return;
			sink.conn->GrantCredits(static_cast<uint32_t>(after - before));
		}
	}

	void MscclChannel::GrantSocketCredit(int16_t peer){
		const uint64_t granted = m_app->GetSendCredits() + ++m_sockCreditsReturned[peer];
		std::deque<ParkedSocketSend>& parked = m_sockParked[peer];
		while (!parked.empty() && parked.front().creditSeq <= granted){
			m_app->QueueFragmentsForDevice(parked.front().dev, std::move(parked.front().frags));
			parked.pop_front();
		}
	}

	// The per-message send overhead (SendOverhead attribute, or the per-peer table that replaces
	// it; CollectivesApplication::GetSendOverhead(peer)) is charged here, the one place every
	// RDMA message passes: the message reaches its qp that long after the send was posted. The
	// network send step still completes on posting (SendRdma), so a threadblock posts its next send
	// at once and messages posted together wait out the overhead concurrently, as the hardware's
	// staging and proxy work does; nothing but data messages pays it, ACKs included. Messages
	// posted in order reach a qp in order: same delay, and same-time events run FIFO.
	void MscclChannel::PushLaneMessage(Ptr<FabricConnection> conn, uint32_t bytes, uint8_t* srcDataPtr, uint32_t mscclFlowId, DataRate paceRate, int16_t bid, int16_t sid, uint32_t iter, uint16_t part, int16_t sendpeer, uint32_t nElems, uint32_t creditCost, bool deferWake){
		const Time overhead = m_app->GetSendOverhead(sendpeer);
		if (overhead.IsStrictlyPositive()){
			// A later event, so the wake-up no longer runs inside RdmaHw's receive callback and
			// needs no deferral of its own.
			Simulator::Schedule(overhead, &MscclChannel::PushDeferredLaneMessage, this,
				DeferredLanePush{conn, bytes, srcDataPtr, mscclFlowId, paceRate, bid, sid, iter, part, sendpeer, nElems, creditCost});
			return;
		}
		PushLaneMessageNow(conn, bytes, srcDataPtr, mscclFlowId, paceRate, bid, sid, iter, part, sendpeer, nElems, creditCost, deferWake);
	}

	void MscclChannel::PushDeferredLaneMessage(DeferredLanePush m){
		PushLaneMessageNow(m.conn, m.bytes, m.srcDataPtr, m.mscclFlowId, m.paceRate, m.bid, m.sid, m.iter,
			m.part, m.sendpeer, m.nElems, m.creditCost, /* deferWake */ false);
	}

	void MscclChannel::PushLaneMessageNow(Ptr<FabricConnection> conn, uint32_t bytes, uint8_t* srcDataPtr, uint32_t mscclFlowId, DataRate paceRate, int16_t bid, int16_t sid, uint32_t iter, uint16_t part, int16_t sendpeer, uint32_t nElems, uint32_t creditCost, bool deferWake){
		FabricMessage msg;
		msg.bytes = bytes;
		msg.data = srcDataPtr;
		// ns-3's Callback<void> can't wrap a capturing lambda here (FunctorCallbackImpl
		// requires operator!= on the functor, which closures don't have), so bind the
		// context onto a member-function Callback one argument at a time instead.
		msg.onSent = MakeCallback(&MscclChannel::OnRdmaSendComplete, this)
			.Bind(bid).Bind(sid).Bind(iter).Bind(sendpeer).Bind(nElems);
		if (m_nvlinkPeers.count(sendpeer)){
			msg.onWire = MakeCallback(&MscclChannel::NoteNvlinkSent, this).Bind(bid).Bind(sid).Bind(part);
		}
		msg.credits = creditCost;
		msg.flowId = mscclFlowId;
		msg.rate = paceRate;
		conn->Send(msg, deferWake);
	}

	void MscclChannel::SendRdma(int16_t bid, int16_t sid, int16_t sendpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		uint32_t totalBytes = nElems * DataType::GetSizeBytes(m_dataType);

		std::vector<Ptr<FabricConnection>>& lanes = ResolveSendLanes(bid, sendpeer);
		const uint8_t nLanes = static_cast<uint8_t>(lanes.size());

		// srcDataPtr goes with the message so RdmaHw can resolve it BEFORE the first
		// GetNxtPacket call for this message -- otherwise the first packet of the transfer
		// would embed zero bytes instead of real data.
		uint8_t* srcDataPtr = m_app->GetCorrectnessCheck()
			? (uint8_t*)m_app->GetBufferPtr(srcbuf, srcoff, gridByteOff) : nullptr;

		// host-side pacing cap: XML "rate" is in GB/s (gigabytes/s); DataRate is in bits/s,
		// so convert bytes->bits. 0 (unspecified) maps to DataRate(0), i.e. no cap, and the
		// qp paces at its congestion-controlled rate (see RdmaHw::UpdateNextAvail).
		//
		// Divided across lanes, and deliberately NOT across the count loop's sub-transfers. The
		// two split a step for opposite reasons: lanes carry their slices *concurrently* over
		// different NICs, so each must be given its share or the connection would run at nLanes
		// times the requested rate; sub-transfers are queued back to back on the *same* qp and
		// drain one after another, so each must carry the full per-lane rate or the step would
		// take nParts times as long as the schedule asked for. Splitting a step into more
		// messages must not change how fast its bytes leave the NIC.
		DataRate paceRate = rateGBps > 0.0 ? DataRate((uint64_t)(rateGBps * 8e9 / nLanes)) : DataRate(0);

		// The step's gate and netFlag fire only once every lane of every sub-transfer has
		// physically drained, so add this sub-transfer's lanes to the step-level countdown that
		// BeginSendStep opened. Empty lanes (a sub-transfer of fewer elements than lanes) are
		// excluded: a zero-byte message is never acked, so it would never fire its completion
		// and the step would hang. Accumulating rather than assigning is what lets several
		// sub-transfers share one countdown; the sentinel BeginSendStep planted keeps it off
		// zero until EndSendStep says every sub-transfer has been issued.
		uint8_t activeLanes = 0;
		for (uint8_t lane = 0; lane < nLanes; ++lane){
			uint32_t off = 0, sz = 0;
			LaneSlice(totalBytes, nLanes, lane, off, sz);
			if (sz > 0) ++activeLanes;
		}
		m_sendLanesLeft[std::make_tuple(bid, sid, iter)] += activeLanes;
		const bool endsOnWire = activeLanes > 0 && m_nvlinkPeers.count(sendpeer) > 0;
		if (endsOnWire) m_nvlinkLeft[std::make_tuple(bid, sid, part)] = activeLanes;

		for (uint8_t lane = 0; lane < nLanes; ++lane){
			uint32_t laneOff = 0, laneBytes = 0;
			LaneSlice(totalBytes, nLanes, lane, laneOff, laneBytes);
			if (laneBytes == 0) continue;
			PushLaneMessage(lanes[lane], laneBytes, srcDataPtr ? srcDataPtr + laneOff : nullptr,
				mscclFlowId, paceRate, bid, sid, iter, part, sendpeer, nElems, /* creditCost */ 1);
		}

		NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": RDMA send to "
			<< sendpeer << " totalBytes=" << totalBytes << " over " << (int)nLanes << " lane(s)"
			<< " bid=" << (int)bid << " sid=" << sid << " iter=" << iter << " part=" << part
			<< " rateGBps=" << rateGBps << " at t=" << Simulator::Now().GetNanoSeconds());

		// When the send step completes follows the kernel's send (msccl-executor-nccl,
		// prims_simple.h: genericOp, then postPeer), which returns once its threads have stored
		// the data in the connection's buffer. It waits neither for the receiver nor for an ack.
		//
		// To a peer over the network that buffer is local, and a proxy sends it later. So the step
		// completes as soon as the message is handed to the RDMA engine and says nothing about the
		// wire. OnRdmaSendComplete fires later; it does not drive step completion, but it is where
		// this step's network gate (if any) opens -- that is the whole point of gates (see
		// mscclTransfer::netGate/netWait).
		//
		// To a peer on this host the buffer is the peer's own memory: the stores cross the NVLink
		// themselves, and the threadblock is busy until the last one is issued. So the step
		// completes when the last byte has left this GPU (NoteNvlinkSent), and a depid on it orders
		// the link. The kernel's fence before it posts may also hold it until the bytes have
		// arrived; NVIDIA does not document that, so the flight time is not charged.
		if (endsOnWire) return;
		Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, m_app, bid, sid);
	}

	void MscclChannel::NoteNvlinkSent(int16_t bid, int16_t sid, uint16_t part){
		auto it = m_nvlinkLeft.find(std::make_tuple(bid, sid, part));
		if (it == m_nvlinkLeft.end()){
			NS_FATAL_ERROR("BUG: node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << " TB " << bid
				<< " step " << sid << " part " << part << ": an NVLink send ended that no step is waiting for.");
		}
		if (--(it->second) > 0) return;
		m_nvlinkLeft.erase(it);
		Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, m_app, bid, sid);
	}

	void MscclChannel::OnRdmaSendComplete(int16_t bid, int16_t sid, uint32_t iter, int16_t sendpeer, uint32_t nElems){
		// The send step itself already completed in SendRdma, when the message was handed to
		// the RDMA engine; this fires later, on message completion (snd_una >= startSeq+size),
		// and does not drive step completion. It is instead where the two things that genuinely
		// mean "the bytes are gone" happen: this step's network gate opens, and its netFlag is
		// published. Message completion is the only signal a real proxy thread can reap.
		NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id
			<< ": RDMA send to " << sendpeer << " physically drained (sender side)"
			<< " bid=" << (int)bid << " sid=" << sid << " iter=" << iter
			<< " nElems=" << nElems
			<< " at t=" << Simulator::Now().GetNanoSeconds());
		// Fires once per lane per sub-transfer, but "off the wire" means all of them, so the
		// step-level effects are left to NoteSendLaneComplete's countdown. That counter is keyed
		// by iteration as well as step: this threadblock may already have re-posted the same
		// (bid, sid) for a later slice while these lanes were still in flight, and a shared
		// counter would let that re-post's seed swallow this step's remaining completions.
		NoteSendLaneComplete(bid, sid, iter);
	}

	void MscclChannel::Recv(int16_t bid, int16_t sid, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t gridByteOff, uint16_t part){
		ClaimOrRegisterPendingRecv(bid, sid, recvpeer, nElems, dstbuf, dstoff, MSCCL_RECV, gridByteOff, part);
	}

	// The slices of one fused op, as the MSCCL kernel cuts them. prims.recvCopySend is genericOp
	// under ProtoSimple<SlicePerChunk = MSCCL_CHUNKSTEPS/MSCCL_SLICESTEPS = 2, StepPerSlice = 2>
	// (msccl-executor-nccl, prims_simple.h), which walks an op of n elements as
	//   sliceSize = max(divUp(n, 16*SlicePerChunk)*16, stepSize*StepPerSlice/32)
	// for at most SlicePerChunk slices, the last one short or empty. stepSize*StepPerSlice is
	// one slice of a full gridOffset chunk, i.e. chunkEffectiveSize/SlicePerChunk, so the floor is
	// ProtoChunkBytes/(32*SlicePerChunk): 32 KiB at the testbed's 2 MiB. With pipelining off
	// (ProtoChunkBytes = 0) there is no chunk to take it from, so the floor uses the MSCCL runtime's
	// own chunk at NCCL's default buffer. Empty slices are dropped: the kernel posts them, but a
	// zero-byte RDMA message is never acknowledged, so it would never complete here.
	//
	// SlicePerChunk is the FusedSendSlices attribute; 1 gives a single slice, i.e. the whole
	// sub-transfer is received before any of it is forwarded.
	std::vector<uint32_t> MscclChannel::FusedSliceEnds(uint32_t nElems) const {
		const uint64_t elemSize = DataType::GetSizeBytes(m_dataType);
		const uint64_t nSlices = std::max<uint32_t>(1, m_app->GetFusedSendSlices());
		const uint64_t chunkBytes = m_app->GetProtoChunkBytes() > 0
			? m_app->GetProtoChunkBytes() : MSCCL_DEFAULT_PROTO_CHUNK_BYTES;
		const uint64_t floorElems = std::max<uint64_t>(1, chunkBytes / (32 * nSlices) / elemSize);
		const uint64_t sliceElems = std::max<uint64_t>(
			((uint64_t) nElems + 16 * nSlices - 1) / (16 * nSlices) * 16, floorElems);
		std::vector<uint32_t> ends;
		for (uint64_t start = 0; start < nElems; start += sliceElems){
			ends.push_back((uint32_t)(std::min<uint64_t>(start + sliceElems, nElems) * elemSize));
		}
		// sliceElems * nSlices >= nElems by construction; a violation would strand bytes unforwarded.
		NS_ASSERT_MSG(ends.size() <= nSlices, "fused op cut into " << ends.size() << " slices, more than " << nSlices);
		return ends;
	}

	void MscclChannel::RecvCpSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		if (dstoff < 0) NS_FATAL_ERROR("Invalid dst offset in RecvCpSend");
		PostFused(MSCCL_RECV_COPY_SEND, bid, sid, sendpeer, recvpeer, nElems, dstbuf, dstoff, nullptr, mscclFlowId, rateGBps, gridByteOff, iter, part);
	}

	void MscclChannel::RecvRedSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		if (srcoff < 0) NS_FATAL_ERROR("Invalid src offset in RecvRedSend");
		// src (+) arrival is forwarded and stored nowhere: it is built in a buffer of its own.
		uint8_t* acc = nullptr;
		if (m_app->GetCorrectnessCheck() && nElems > 0){
			const uint32_t bytes = nElems * DataType::GetSizeBytes(m_dataType);
			acc = (uint8_t*) malloc(bytes);
			memcpy(acc, m_app->GetBufferPtr(srcbuf, srcoff, gridByteOff), bytes);
			m_fusedRedBufs.push_back(acc);
		}
		PostFused(MSCCL_RECV_REDUCE_SEND, bid, sid, sendpeer, recvpeer, nElems, srcbuf, srcoff, acc, mscclFlowId, rateGBps, gridByteOff, iter, part);
	}

	void MscclChannel::RecvRedCpSend(int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		if (srcoff < 0 || dstoff < 0) NS_FATAL_ERROR("Invalid offset in RecvRedCpSend");
		uint8_t* acc = nullptr;
		if (m_app->GetCorrectnessCheck() && nElems > 0){
			acc = (uint8_t*) m_app->GetBufferPtr(dstbuf, dstoff, gridByteOff);
			const uint8_t* src = (const uint8_t*) m_app->GetBufferPtr(srcbuf, srcoff, gridByteOff);
			if (src != acc) memmove(acc, src, nElems * DataType::GetSizeBytes(m_dataType));
		}
		PostFused(MSCCL_RECV_REDUCE_COPY_SEND, bid, sid, sendpeer, recvpeer, nElems, dstbuf, dstoff, acc, mscclFlowId, rateGBps, gridByteOff, iter, part);
	}

	void MscclChannel::PostFused(int8_t op, int16_t bid, int16_t sid, int16_t sendpeer, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint8_t* accum, uint32_t mscclFlowId, double rateGBps, uint32_t gridByteOff, uint32_t iter, uint16_t part){
		if (nElems == 0){
			// Nothing to forward, so no state and no sentinel: the receive completes at once.
			ClaimOrRegisterPendingRecv(bid, sid, recvpeer, nElems, dstbuf, dstoff, op, gridByteOff, part, accum);
			return;
		}
		auto key = std::make_tuple(bid, sid, part);
		if (m_fusedFwd.count(key)){
			NS_FATAL_ERROR("BUG: node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << " TB " << bid
				<< " step " << sid << " part " << part << ": rcs posted while its previous post is still forwarding.");
		}
		FusedForward& st = m_fusedFwd[key];
		st.sendPeer = sendpeer;
		st.nElems = nElems;
		st.totalBytes = nElems * DataType::GetSizeBytes(m_dataType);
		st.dstBuf = dstbuf;
		st.dstOffset = dstoff;
		st.gridByteOff = gridByteOff;
		st.iter = iter;
		st.mscclFlowId = mscclFlowId;
		st.rateGBps = rateGBps;
		st.sliceEnds = FusedSliceEnds(nElems);
		st.lanes = &ResolveSendLanes(bid, sendpeer);
		st.fwdBase = accum;
		// Same lane count ClaimOrRegisterPendingRecv stripes the receive over.
		st.recvLanded.assign(m_app->GetRdmaLaneCount(recvpeer), 0);
		const uint8_t nSend = static_cast<uint8_t>(st.lanes->size());
		st.sendFwd.resize(nSend);
		for (uint8_t j = 0; j < nSend; ++j){
			uint32_t off = 0, sz = 0;
			LaneSlice(st.totalBytes, nSend, j, off, sz);
			st.sendFwd[j] = off;
		}
		// This sub-transfer's sentinel on the step's send countdown. RunStep closes its own
		// sentinel (EndSendStep) as soon as every part has been posted, which for a plain send is
		// after its lanes were counted; a fused op has forwarded nothing yet at that point, so
		// without this the step's netFlag and gate would fire before a byte had left. Dropped by
		// NoteFusedProgress once the last slice is on the send qps.
		m_sendLanesLeft[std::make_tuple(bid, sid, iter)] += 1;
		// Over NVLink the op lasts until its forwarded bytes have left as well (see SendRdma), so its
		// send side is one more part of the step, with a sentinel until the last slice is forwarded.
		if (m_nvlinkPeers.count(sendpeer)){
			m_app->AddStepPart(bid, sid);
			m_nvlinkLeft[key] = 1;
		}

		NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": rcs posted bid=" << (int)bid
			<< " sid=" << sid << " part=" << part << " iter=" << iter << " " << recvpeer << " -> " << sendpeer
			<< " totalBytes=" << st.totalBytes << " in " << st.sliceEnds.size() << " slice(s), "
			<< (int)st.recvLanded.size() << " recv / " << (int)nSend << " send lane(s)"
			<< " at t=" << Simulator::Now().GetNanoSeconds());

		// The receive itself is an ordinary one into (dstbuf, dstoff), or for a reduction into
		// accum: bytes that already arrived are claimed (and forwarded) inside this call, the rest
		// as they come.
		ClaimOrRegisterPendingRecv(bid, sid, recvpeer, nElems, dstbuf, dstoff, op, gridByteOff, part, accum);
	}

	void MscclChannel::NoteFusedProgress(int16_t bid, int16_t sid, uint16_t part, uint8_t lane, uint32_t landedBytes){
		auto it = m_fusedFwd.find(std::make_tuple(bid, sid, part));
		if (it == m_fusedFwd.end()){
			NS_FATAL_ERROR("BUG: node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << " TB " << bid
				<< " step " << sid << " part " << part << ": rcs bytes landed with no forwarding state.");
		}
		FusedForward& st = it->second;
		const uint8_t nRecv = static_cast<uint8_t>(st.recvLanded.size());
		const uint8_t nSend = static_cast<uint8_t>(st.lanes->size());
		if (lane >= nRecv){
			NS_FATAL_ERROR("BUG: rcs bytes landed on lane " << (int)lane << " of a " << (int)nRecv << "-lane receive.");
		}
		st.recvLanded[lane] = std::max(st.recvLanded[lane], landedBytes);

		// Whether every byte of [a, b) of the transfer has landed. Receive lane i fills its slice
		// [off_i, off_i + sz_i) from the front, so it covers the part of [a, b) it holds once its
		// landed count reaches that part's end.
		auto landed = [&](uint32_t a, uint32_t b){
			for (uint8_t i = 0; i < nRecv; ++i){
				uint32_t off = 0, sz = 0;
				LaneSlice(st.totalBytes, nRecv, i, off, sz);
				const uint32_t hi = std::min(b, off + sz);
				if (std::max(a, off) < hi && off + st.recvLanded[i] < hi) return false;
			}
			return true;
		};

		// Same rate split as SendRdma: lanes run concurrently, so each carries its share. Slices
		// queue back to back on one lane, so each carries the lane's full share.
		const DataRate paceRate = st.rateGBps > 0.0 ? DataRate((uint64_t)(st.rateGBps * 8e9 / nSend)) : DataRate(0);
		uint8_t* base = !m_app->GetCorrectnessCheck() ? nullptr
			: st.fwdBase ? st.fwdBase : (uint8_t*) m_app->GetBufferPtr(st.dstBuf, st.dstOffset, st.gridByteOff);
		const auto sendKey = std::make_tuple(bid, sid, st.iter);

		const bool overNvlink = m_nvlinkPeers.count(st.sendPeer) > 0;

		bool allForwarded = true;
		for (uint8_t j = 0; j < nSend; ++j){
			uint32_t sOff = 0, sSz = 0;
			LaneSlice(st.totalBytes, nSend, j, sOff, sSz);
			const uint32_t sEnd = sOff + sSz;
			size_t k = 0;
			// Lane j forwards its range in order, one piece per slice it overlaps, each piece only
			// once its WHOLE slice has landed (the kernel waits for the full slice before copying).
			while (st.sendFwd[j] < sEnd){
				const uint32_t pos = st.sendFwd[j];
				while (st.sliceEnds[k] <= pos) ++k; // in range: the last end is totalBytes >= sEnd > pos
				const uint32_t sliceStart = (k == 0) ? 0 : st.sliceEnds[k - 1];
				if (!landed(sliceStart, st.sliceEnds[k])) break;
				const uint32_t pieceEnd = std::min(st.sliceEnds[k], sEnd);
				m_sendLanesLeft[sendKey] += 1; // retired by OnRdmaSendComplete when it drains
				if (overNvlink) m_nvlinkLeft[it->first] += 1; // retired by NoteNvlinkSent
				// The op's first piece on this lane takes the op's credit; its later slices share it.
				PushLaneMessage((*st.lanes)[j], pieceEnd - pos, base ? base + pos : nullptr,
					st.mscclFlowId, paceRate, bid, sid, st.iter, part, st.sendPeer, st.nElems,
					/* creditCost */ pos == sOff ? 1 : 0, /* deferWake */ true);
				NS_LOG_INFO("Node " << m_app->GetNode()->GetId() << " chan " << (int)m_id << ": rcs forward to "
					<< st.sendPeer << " bid=" << (int)bid << " sid=" << sid << " part=" << part << " iter=" << st.iter
					<< " slice " << k << " lane " << (int)j << " bytes [" << pos << "," << pieceEnd << ")/" << st.totalBytes
					<< " rateGBps=" << st.rateGBps << " at t=" << Simulator::Now().GetNanoSeconds());
				st.sendFwd[j] = pieceEnd;
			}
			if (st.sendFwd[j] < sEnd) allForwarded = false;
		}
		if (!allForwarded) return;
		const uint32_t iter = st.iter;
		m_fusedFwd.erase(it);
		NoteSendLaneComplete(bid, sid, iter); // this sub-transfer's sentinels (see PostFused)
		if (overNvlink) NoteNvlinkSent(bid, sid, part);
	}

	void MscclChannel::RecvRedCp(int16_t bid, int16_t sid, int16_t recvpeer, uint32_t nElems, uint16_t dstbuf, int16_t dstoff, uint32_t gridByteOff, uint16_t part, uint16_t srcbuf, int16_t srcoff){
		// dst = src (+) arrival. src is final when the step posts (its dependencies are met), so
		// it is copied into dst now and the arrival added on landing. A src that is dst (in-place
		// accumulation) or a dst already seeded with src (the tester's <copy>) is left as is.
		if (m_app->GetCorrectnessCheck() && srcoff >= 0 && nElems > 0){
			uint8_t* dst = (uint8_t*) m_app->GetBufferPtr(dstbuf, dstoff, gridByteOff);
			const uint8_t* src = (const uint8_t*) m_app->GetBufferPtr(srcbuf, srcoff, gridByteOff);
			if (src != dst) memmove(dst, src, nElems * DataType::GetSizeBytes(m_dataType));
		}
		ClaimOrRegisterPendingRecv(bid, sid, recvpeer, nElems, dstbuf, dstoff, MSCCL_RECV_REDUCE_COPY, gridByteOff, part);
	}

	void MscclChannel::Close(){
		// check for unfinished sends
		for (auto& sendQueue : m_pendingSends){
			if (!sendQueue.second.empty()){
				NS_FATAL_ERROR("BUG: has pending send on node " << m_app->GetNode()->GetId() << " channel " << m_id << " at application close.");
			}
		}
		// unfinished recvs
		for (auto& recvQueue : m_pendingRecvQueue){
			if (!recvQueue.second.empty()){
				NS_FATAL_ERROR("BUG: has pending recv from peer " << recvQueue.first.first << " lane " << (int)recvQueue.first.second << " on node " << m_app->GetNode()->GetId() << " channel " << (int)m_id << " at application close.");
			}
		}
		for (auto& unclaimed : m_unclaimedBytes){
			if (unclaimed.second.gotBytes > 0){
				NS_FATAL_ERROR("BUG: has " << unclaimed.second.gotBytes << " unclaimed bytes from peer " << unclaimed.first.first << " lane " << (int)unclaimed.first.second << " on node " << m_app->GetNode()->GetId() << " channel " << (int)m_id << " at application close.");
			}
		}
		// rcs sub-transfers that never forwarded their last slice
		if (!m_fusedFwd.empty()){
			const auto& k = m_fusedFwd.begin()->first;
			NS_FATAL_ERROR("BUG: has " << m_fusedFwd.size() << " rcs sub-transfer(s) still forwarding on node "
				<< m_app->GetNode()->GetId() << " channel " << (int)m_id << " at application close (first: TB "
				<< std::get<0>(k) << " step " << std::get<1>(k) << " part " << std::get<2>(k) << ").");
		}
		if (!m_nvlinkLeft.empty()){
			NS_FATAL_ERROR("BUG: has " << m_nvlinkLeft.size() << " NVLink sub-transfer(s) not fully sent on node "
				<< m_app->GetNode()->GetId() << " channel " << (int)m_id << " at application close.");
		}
		for (uint8_t* b : m_fusedRedBufs) free(b);
		m_fusedRedBufs.clear();
		// socket close
		if (m_listenSocket) m_listenSocket->Close();
		for (auto& pair: m_sendPeerSockets){
			pair.second->Close();
		}
		for (auto& pair: m_recvSocketPeers){
			pair.first->Close();
		}
		// tear down persistent RDMA connections
		for (auto& pair: m_connByGroup){
			for (Ptr<FabricConnection>& conn : pair.second) conn->Close();
		}
		for (auto& pair: m_connByPeer){
			for (Ptr<FabricConnection>& conn : pair.second) conn->Close();
		}
		for (auto& pair: m_creditConnToSender){
			pair.second->Close();
		}
	}

	//////////////////////////////////////////////
	TypeId CollectivesApplication::GetTypeId()
	{
		static TypeId tid =
			TypeId("ns3::CollectivesApplication")
				.SetParent<Application>()
				.SetGroupName("Applications")
				.AddConstructor<CollectivesApplication>()
				.AddAttribute(
					"DataType",
					"Element datatype used in the collective operation",
					EnumValue(DataType::INT32),
					MakeEnumAccessor(&CollectivesApplication::m_dataType),
					MakeEnumChecker(
						DataType::FLOAT32, "FLOAT32",
						DataType::FLOAT64, "FLOAT64",
						DataType::INT32,   "INT32",
						DataType::INT16,   "INT16"))
				.AddAttribute(
					"Protocol",
					"The type of protocol to use. This should be a subclass of ns3::SocketFactory",
					TypeIdValue(PacketSocketFactory::GetTypeId()),
					MakeTypeIdAccessor(&CollectivesApplication::m_socket_tid),
					MakeTypeIdChecker())
				.AddAttribute(
					"ChunkSize", "Number of elements in a chunk",
				UintegerValue(1024),
				MakeUintegerAccessor(&CollectivesApplication::m_currChunkSize),
				MakeUintegerChecker<uint32_t>())
				.AddAttribute(
					"ProtoChunkBytes",
					"Pipelining granularity, in bytes: how much of one msccl chunk the schedule "
					"moves per replay, mirroring the MSCCL kernel's gridOffset loop. This is the "
					"NCCL transport's (buffSize/NCCL_STEPS)*chunkSteps -- about 1-2 MiB for the "
					"SIMPLE protocol at NCCL's default 4 MiB buffer. A chunk larger than this is "
					"split into ceil(chunkBytes/this) iterations that overlap across threadblocks, "
					"so a relay starts forwarding slice 0 while its producer is still on slice 1. "
					"0 disables pipelining (one iteration over the whole chunk), which is the "
					"pre-pipelining behaviour and the default.",
					UintegerValue(0),
					MakeUintegerAccessor(&CollectivesApplication::m_protoChunkBytes),
					MakeUintegerChecker<uint32_t>())
				.AddAttribute(
					"SyncBlocks",
					"Barrier every threadblock at the gridOffset loop boundary: no threadblock "
					"starts pipeline iteration k+1 until all of them have finished iteration k. "
					"Off by default, which is the kernel-faithful behaviour -- the MSCCL kernel "
					"has no such barrier, and the overlap it gives up is the whole point of the "
					"loop. Turn it on to measure what that overlap costs in schedule phase: a "
					"time-indexed solve is congestion-free only while every threadblock is in "
					"the same epoch, and nothing in the XML's netdeps or per-flow rates spans an "
					"iteration boundary, so drift accumulates across replays. Inert unless "
					"ProtoChunkBytes puts a chunk over the pipelining threshold (m_nLoops > 1).\n"
					"Scope is one GPU -- this is a grid-wide barrier, not a device-to-device one. "
					"Cross-GPU phase is still held only by the netdeps.",
					BooleanValue(false),
					MakeBooleanAccessor(&CollectivesApplication::m_syncBlocks),
					MakeBooleanChecker())
				.AddAttribute(
					"SendOverhead",
					"Per-message send overhead: how long after a send is posted its message reaches "
					"the NIC's queue pair, for every RDMA message (each lane of each sub-transfer, and "
					"each rcs forward). A latency, not an occupancy: messages posted together wait it "
					"concurrently, a network send step still completes on posting (an NVLink one when "
					"its last byte has left the GPU), and ACKs never pay it. "
					"Use it for a host-staged fabric (GPUDirect off) instead of a GPU-host link delay, "
					"which every packet and every ACK would pay. 0 (the default) changes nothing.",
					TimeValue(Seconds(0)),
					MakeTimeAccessor(&CollectivesApplication::m_sendOverhead),
					MakeTimeChecker(Seconds(0)))
				.AddAttribute(
					"SendCredits",
					"Ops each connection lane may have outstanding before the receiver has consumed "
					"them: the MSCCL kernel's FIFO, NCCL_STEPS = 8 steps of which every op takes "
					"SlicePerChunk x StepPerSlice = 4 (empty slices are padded out), so 2. The receiver "
					"returns a credit once its recv of an op completes (posted, and its bytes landed); "
					"an ACK does not free one. An rcs op's slices share their op's credit. RDMA: the "
					"credit is a 64-byte message on a qp of the receiver's own back to the sender, "
					"posted CreditPostDelay after the recv completes, as NCCL's clear-to-send "
					"(CreditHighPrio sets its class); the gate is at the sender's qp, after the SendOverhead, "
					"and a network send step still completes on posting (an NVLink one once its bytes, "
					"which wait for the credit, have left the GPU). A multicast tree with aggregated "
					"acks starts an op once its slowest receiver has returned the credit; a UD tree "
					"is not gated. Direct link: the credit reaches the sender P2pCreditDelay after the "
					"recv completes, and the op's fragments, so its send step, wait for it. 0 turns "
					"credits off (only the ack-freed MaxMsgsInFlight window).",
					UintegerValue(2),
					MakeUintegerAccessor(&CollectivesApplication::m_sendCredits),
					MakeUintegerChecker<uint32_t>())
				.AddAttribute(
					"CreditPostDelay",
					"With SendCredits, RDMA: how long after the receiver's recv of an op completes it "
					"posts the credit message (on hardware: the receiving GPU frees the slot, the "
					"proxy sees it and posts the receive with its clear-to-send). The network trip "
					"after that is simulated. Depends on the transport: host-staged receives pay a "
					"proxy round on the host, GPUDirect ones less.",
					TimeValue(Seconds(0)),
					MakeTimeAccessor(&CollectivesApplication::m_creditPostDelay),
					MakeTimeChecker(Seconds(0)))
				.AddAttribute(
					"CreditHighPrio",
					"With SendCredits: switches forward credits ahead of all data, as Meta's clusters do "
					"with NCCL's clear-to-send (Gangidi et al., SIGCOMM '24, 5.2.2). At the sending NIC "
					"a credit still takes its turn among the node's connections. False puts credits in "
					"the data's class, as stock NCCL does.",
					BooleanValue(true),
					MakeBooleanAccessor(&CollectivesApplication::m_creditHighPrio),
					MakeBooleanChecker())
				.AddAttribute(
					"ConnWindowBytes",
					"RDMA: the unacknowledged bytes a connection that leaves its server may have in all, shared "
					"equally by its lanes. 0: every lane has its path's bandwidth-delay product and an ack's lag "
					"(RdmaFabricHelper), so a connection striped over two planes has twice as much. UET's window "
					"is per connection, at most 1.5 times the bandwidth-delay product of one port. NVLink and "
					"multicast connections keep their own windows.",
					UintegerValue(0),
					MakeUintegerAccessor(&CollectivesApplication::m_connWindowBytes),
					MakeUintegerChecker<uint32_t>())
				.AddAttribute(
					"P2pCreditDelay",
					"With SendCredits, direct links: how long after the receiver's recv of an op "
					"completes the sender sees the credit (on hardware: the receiving GPU's head "
					"store, read by the sender's GPU over NVLink/PCIe).",
					TimeValue(Seconds(0)),
					MakeTimeAccessor(&CollectivesApplication::m_p2pCreditDelay),
					MakeTimeChecker(Seconds(0)))
				.AddAttribute(
					"FusedSendSlices",
					"How many slices a fused receive-and-send op (XML type rcs) forwards one "
					"sub-transfer in; each slice is forwarded once the whole of it has landed. "
					"2, the default, is the MSCCL kernel's prims.recvCopySend (ProtoSimple<2, 2>): "
					"slices of max(ceil(n/32)*16 elements, ProtoChunkBytes/64), i.e. about half a "
					"sub-transfer, at least 32 KiB at 2 MiB pipelining. 1 receives the whole "
					"sub-transfer before forwarding any of it (store-and-forward), as a separate "
					"r step followed by an s step would.",
					UintegerValue(2),
					MakeUintegerAccessor(&CollectivesApplication::m_fusedSendSlices),
					MakeUintegerChecker<uint32_t>(1))
				.AddAttribute(
					"CorrectnessCheck",
					"When true, perform actual memcpy and reduce operations for correctness verification. "
					"Set false for large-chunk simulation where data values are irrelevant.",
					BooleanValue(false),
					MakeBooleanAccessor(&CollectivesApplication::m_correctnessCheck),
					MakeBooleanChecker())
				.AddAttribute(
					"NicSelection",
					"How each RDMA connection picks its NIC. SCHEDULED follows the NIC the switch "
					"JSON dictates (one qp per connection, pinned to one plane; requires a switch "
					"JSON parsed with NIC pinning enabled). MERGED models NCCL's merged virtual "
					"device (NCCL_IB_MERGE_NICS): fuse the NICs reaching a peer into one logical "
					"device, one qp per NIC, every message split across them. ROUND_ROBIN gives "
					"each connection one qp and hands out NICs by RdmaHw's node-global rotation. "
					"Independent of NetworkFlowIds -- the switch's forwarding mode and the host's "
					"NIC choice are separate knobs.\n"
					"Defaults to SCHEDULED, which reproduces the pre-split behaviour exactly: when "
					"no switch JSON pinned this connection, GetPeerNic reports nothing and RdmaHw "
					"falls back to its round-robin rotation anyway.",
					EnumValue(NIC_SCHEDULED),
					MakeEnumAccessor(&CollectivesApplication::m_nicSelection),
					MakeEnumChecker(
						NIC_SCHEDULED, "SCHEDULED",
						NIC_MERGED, "MERGED",
						NIC_ROUND_ROBIN, "ROUND_ROBIN"))
				.AddAttribute(
					"NetworkFlowIds",
					"Put the schedule's per-step msccl flow id on the wire (MscclFlowIdHeader), so "
					"switches configured with CustomFlowForwarding route by it instead of hashing "
					"ECMP. When false the header is not added at all -- not merely ignored -- so "
					"neither arm of the comparison pays for it. Only connections whose schedule "
					"steps actually name flow ids carry it either way, which keeps it off the "
					"intra-NVSwitch path. Does NOT affect NIC selection; see NicSelection.\n"
					"Defaults true, matching the pre-split behaviour of emitting the header "
					"unconditionally; switches still ignore it unless CustomFlowForwarding is on.",
					BooleanValue(true),
					MakeBooleanAccessor(&CollectivesApplication::m_networkFlowIds),
					MakeBooleanChecker())
				.AddAttribute(
					"MulticastTransport",
					"Reliability of switch-multicast connections (<tb send=\"a,b,...\">); unicast "
					"connections are unaffected. AGG: every receiver acks and the sender advances on the "
					"minimum, acting on a NAK only from the slowest receiver (ack aggregation at the "
					"sender). UD: no acks on the multicast connection, completion at transmit, loss "
					"unrecoverable (assumes a lossless fabric). With L2AckInterval=0 the two coincide.",
					EnumValue(MCAST_ACK_AGGREGATION),
					MakeEnumAccessor(&CollectivesApplication::m_mcastTransport),
					MakeEnumChecker(
						MCAST_ACK_AGGREGATION, "AGG",
						MCAST_UD, "UD"))
				.AddAttribute(
					"HonorNetDeps",
					"Honor the XML netdepid/netdeps network dependences: hold a step until the "
					"named step of the named threadblock has physically drained onto the wire, or, "
					"if it is a receive, until its bytes have landed. "
					"These are what pace a time-indexed (TE-CCL) solve -- with them off, every "
					"send whose buffer is ready fires immediately and a congestion-free schedule "
					"is released as one burst. Also covers recv-sourced epoch-pacing gates, which "
					"ride depid/deps but are marked with a 'p' suffix (depid=\"2p\"): with this "
					"off they are skipped too, so no epoch gate survives the ablation. Off is an "
					"ablation, not a correctness hazard: buffer readiness is enforced separately "
					"by the unsuffixed depid/deps. Does not affect the netgate/netwait "
					"mechanism, which is a separate knob.",
					BooleanValue(true),
					MakeBooleanAccessor(&CollectivesApplication::m_honorNetDeps),
					MakeBooleanChecker())
				.AddAttribute(
					"HonorRemoteDeps",
					"Honor the XML remote pacing gates: a send carrying remotedep=k remotedeps=i "
					"is held until this GPU has received i notifications from GPU k in the current "
					"pipeline pass, each one fired when a recv carrying remotenotify naming this "
					"GPU completes on GPU k. These pin a send the local clocks (netdeps, pacing "
					"depids) cannot, to a delivery at its destination. Independent of HonorNetDeps. "
					"A send carrying a remotedep may also carry a local fallback (netdepid, or a "
					"'p'-suffixed depid) for runtimes without remote gates; exactly one is honored: "
					"the remotedep when this is on, else the fallback (subject to HonorNetDeps). "
					"When off, no notification is sent and none is waited on.",
					BooleanValue(true),
					MakeBooleanAccessor(&CollectivesApplication::m_honorRemoteDeps),
					MakeBooleanChecker())
				.AddAttribute(
					"HonorNvlinkDeps",
					"Honor the XML NVLink ordering gates (nvdepid/nvdeps): hold a send until the named "
					"send of the same GPU has completed, which for an NVLink peer is when its bytes are "
					"on the link. They keep a GPU's NVLink sends near the order the schedule planned. "
					"Independent of HonorNetDeps and HonorRemoteDeps. Off by default: a run without the "
					"schedule's enforcement, or over UET, must not be shaped by them. Never needed for "
					"correct data, which depid/deps alone ensure.",
					BooleanValue(false),
					MakeBooleanAccessor(&CollectivesApplication::m_honorNvlinkDeps),
					MakeBooleanChecker())
				.AddAttribute(
					"RemoteNotifyDelay",
					"Latency of one remote pacing notification, from the notifying recv's "
					"completion to its arrival at the waiting GPU. Negative (the default) uses half "
					"the pair's base RTT: one-way propagation plus serialization, as for a tiny "
					"RDMA write. The notification is not put on the wire, so it takes no bandwidth.",
					TimeValue(NanoSeconds(-1)),
					MakeTimeAccessor(&CollectivesApplication::m_remoteNotifyDelay),
					MakeTimeChecker());
		return tid;
	}


	CollectivesApplication::CollectivesApplication(): Application(){}

	CollectivesApplication::~CollectivesApplication(){
		free(m_srcBuf.dataBuffer);
		free(m_dstBuf.dataBuffer);
		free(m_scratchBuf.dataBuffer);
	}

	void CollectivesApplication::SetAlgo(mscclAlgorithm* algo){
		m_algo = algo;
	}

	void CollectivesApplication::SetCurrChunkSize(uint32_t chunksize){
		m_currChunkSize = chunksize;
	}

	void CollectivesApplication::SetCorrectnessCheck(bool enable){
		m_correctnessCheck = enable;
	}

	bool CollectivesApplication::GetCorrectnessCheck() const {
		return m_correctnessCheck;
	}

	Address CollectivesApplication::GetPeerAddr(int16_t peer, int ind){
		// TODO fix hard coding node downcast type
		return DynamicCast<GPU>(GetNode())->GetPeerAddr(peer, ind);
	}

	Ptr<NetDevice> CollectivesApplication::GetSendDevicePeer(int16_t peer, int ind){
		// TODO same as above
		return DynamicCast<GPU>(GetNode())->GetSendDevicePeer(peer, ind);
	}

	Ptr<NetDevice> CollectivesApplication::GetRecvDevicePeer(int16_t peer, int ind){
		// TODO same as above
		return DynamicCast<GPU>(GetNode())->GetRecvDevicePeer(peer, ind);
	}

	int CollectivesApplication::GetPort(){
		return m_port;
	}

	// Lanes = parallel RDMA connections to `peer`, i.e. how many NICs a transfer is striped
	// over. This models NCCL's merged virtual device: with NCCL_IB_MERGE_NICS the ports of one
	// physical NIC are fused into a single logical device, one qp is created per port
	// ("devIndex = qpIndex % ndevs"), and every message is split proportionally across them --
	// as opposed to the unmerged case, where a connection gets exactly one port.
	//
	// Both ends must agree, and there is no handshake to carry the number, so it is derived:
	// the min of the two ends' equal-cost NIC counts is symmetric, so each end computes the
	// same value from the same two inputs.
	uint8_t CollectivesApplication::GetRdmaLaneCount(int16_t peer){
		auto cached = m_rdmaLaneCount.find(peer);
		if (cached != m_rdmaLaneCount.end()) return cached->second;

		uint8_t lanes = 1;
		// Only NIC_MERGED opens more than one lane. NIC_SCHEDULED and NIC_ROUND_ROBIN both give a
		// connection exactly one qp; they differ only in which NIC that qp lands on, which is
		// SetupRdmaSendPeer's decision, not this one.
		//
		// There is deliberately no schedule-pin check here any more. It used to exist because
		// pinning and merging could both be active at once -- pinning was a side effect of
		// parsing the switch JSON rather than a mode -- and a pin on one end only would desync
		// the lane counts. NicSelection is now a single mutually-exclusive choice made
		// identically on every node, so the two can no longer overlap.
		// A UET connection is one lane whatever the mode: its transport spreads each message over
		// the NIC's ports by itself.
		if (m_nicSelection == NIC_MERGED && IsRdmaPeer(peer) && !UsesUet(peer)){
			Ptr<Node> peerNode = NodeList::GetNode(static_cast<uint32_t>(peer));
			Ptr<CollectivesApplication> peerApp =
				DynamicCast<CollectivesApplication>(peerNode->GetApplication(0));
			std::vector<int> mine, theirs;
			GetRdmaDriver()->m_rdma->GetNicsToward(GetPeerIp(peer), mine);
			peerApp->GetRdmaDriver()->m_rdma->GetNicsToward(GetMyIp(), theirs);
			size_t n = std::min(mine.size(), theirs.size());
			if (n > MSCCL_MAX_RDMA_LANES) n = MSCCL_MAX_RDMA_LANES;
			if (n > 1) lanes = static_cast<uint8_t>(n);
		}
		m_rdmaLaneCount[peer] = lanes;
		return lanes;
	}

	// True if this node's connection to `peer` on `chan` should carry MscclFlowIdHeader.
	//
	// The unit is the connection, not the step, because the receiver has to agree and it can
	// only resolve an arriving packet down to its rx qp -- never to a step. There is also no
	// spare in-band bit to mark presence with (see CustomHeader::SetMscclFlowIdPresent), so a
	// per-step decision would be undecodable. Every schedule checked partitions cleanly anyway:
	// a connection's steps either all name flow ids or none do, and the ones that do are exactly
	// the fabric-crossing connections, so the intra-NVSwitch path drops out with no special case.
	bool CollectivesApplication::ConnectionCarriesFlowIds(int16_t peer, int16_t chan){
		if (!m_networkFlowIds) return false;
		auto key = std::make_pair(peer, chan);
		auto cached = m_connFlowIds.find(key);
		if (cached != m_connFlowIds.end()) return cached->second;

		bool carries = false;
		for (int bid = 0; bid < m_algo->nBlocks && !carries; ++bid){
			mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
			if (tb->sendpeer != peer || tb->channelId != chan) continue;
			for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
				if (tb->transfers[sid].mscclFlowId != MSCCL_FLOW_ID_NONE){ carries = true; break; }
			}
		}
		m_connFlowIds[key] = carries;
		return carries;
	}

	// True if AlgoTopology::ParseSwitchJson pinned this node's connection to `peer` on any
	// channel (see GPU::PushPeerNic).
	bool CollectivesApplication::HasScheduledNicToward(int16_t peer){
		Ptr<GPU> self = DynamicCast<GPU>(GetNode());
		uint32_t pinned = RdmaQueuePair::NIC_UNPINNED;
		for (int c = 0; c < m_algo->nChannels; ++c){
			if (self->GetPeerNic(peer, c, pinned)) return true;
		}
		return false;
	}

	std::vector<int16_t> CollectivesApplication::GetSendGroup(int16_t bid) const {
		const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
		if (tb->nSendPeers < 2) return {};
		return tb->sendPeers;
	}

	bool CollectivesApplication::IsRdmaPeer(int16_t peer){
		return DynamicCast<GPU>(GetNode())->HasPeerIpAddr(peer);
	}

	bool CollectivesApplication::UsesUet(int16_t peer){
		if (!m_uet || !IsRdmaPeer(peer)) return false;
		std::vector<int> nics;
		GetRdmaDriver()->m_rdma->GetNicsToward(GetPeerIp(peer), nics);
		return LeavesHost(this, peer, static_cast<uint32_t>(nics.at(0)));
	}

	Ptr<RdmaDriver> CollectivesApplication::GetRdmaDriver(){
		return GetNode()->GetObject<RdmaDriver>();
	}

	Ipv4Address CollectivesApplication::GetMyIp(){
		return DynamicCast<GPU>(GetNode())->GetMyIp();
	}

	Ipv4Address CollectivesApplication::GetPeerIp(int16_t peer){
		return DynamicCast<GPU>(GetNode())->GetPeerIpAddr(peer);
	}
	uint32_t CollectivesApplication::GetPeerWin(int16_t peer){
		return DynamicCast<GPU>(GetNode())->GetPeerWin(peer);
	}
	uint64_t CollectivesApplication::GetPeerBaseRtt(int16_t peer){
		return DynamicCast<GPU>(GetNode())->GetPeerBaseRtt(peer);
	}

	MscclChannel* CollectivesApplication::GetChannel(int16_t chanId){
		return &m_channels.at(chanId);
	}

	uint16_t CollectivesApplication::AllocateRdmaSport(){
		return m_rdmaSportCounter++;
	}

	DataType::Type CollectivesApplication::GetDataType(){
		return m_dataType;
	}

	TypeId CollectivesApplication::GetSocketTypeId(){
		return m_socket_tid;
	}

/*	inline TransferState* CollectivesApplication::GetTransferState(int16_t bid, int16_t sid){
		return &m_transferStates[std::make_pair(bid, sid)];
	}*/

	DataBuffer* CollectivesApplication::GetSrcBuffer(){
		return &m_srcBuf;
	}

	DataBuffer* CollectivesApplication::GetDstBuffer(){
		return &m_dstBuf;
	}

	DataBuffer* CollectivesApplication::GetScratchBuffer(){
		return &m_scratchBuf;
	}

	void CollectivesApplication::AllocBuffer(size_t size, DataBuffer* buf){
		size_t bytes = size * DataType::GetSizeBytes(m_dataType);
		buf->dataBuffer = malloc(bytes);
		buf->len = size;
	}

	Time CollectivesApplication::GetLocalOpDelay(int8_t op){
		// TODO: add realistic delay
		return MilliSeconds(0);
	}

	void CollectivesApplication::NonTransferHandler(int16_t bid, int16_t sid, uint16_t srcbuf, int16_t srcoff, uint16_t dstbuf, int16_t dstoff, uint32_t nElems, int8_t op, uint32_t gridByteOff){
		uint32_t bytes = nElems * DataType::GetSizeBytes(m_dataType);
		switch (op){
			case MSCCL_LOCAL_COPY:
				if (m_correctnessCheck)
					memcpy(GetBufferPtr(dstbuf, dstoff, gridByteOff), GetBufferPtr(srcbuf, srcoff, gridByteOff), bytes);
				break;
			case MSCCL_REDUCE:
				// `re`: dst += src, the executor's reduce with dst as an operand. The parser fuses
				// consecutive `re` steps of one threadblock with the same dst into ONE transfer
				// (numReductions sources, their offsets in reductionSrcOffsets starting at
				// reductionPointer); every source is added at this sub-transfer's slice offset.
				if (m_correctnessCheck){
					mscclThreadBlock* tb = &(m_algo->mscclTBs[bid]);
					mscclTransfer* tran = &tb->transfers[sid];
					const int16_t sliceOff = srcoff - tran->srcoffset;
					const int16_t n = tran->numReductions > 0 ? tran->numReductions : 1;
					for (int16_t r = 0; r < n; ++r){
						const int16_t off = (tran->numReductions > 0
							? tb->reductionSrcOffsets[tran->reductionPointer + r] : tran->srcoffset) + sliceOff;
						ReduceAdd(GetBufferPtr(dstbuf, dstoff, gridByteOff), GetBufferPtr(srcbuf, off, gridByteOff), bytes, m_dataType);
					}
				}
				break;
			default:
				NS_FATAL_ERROR("Not implemented.");
		}
		// TODO: add some fixed delay for different ops
		Simulator::Schedule(GetLocalOpDelay(op), &CollectivesApplication::StepCompletionCallback, this, bid, sid);
	}

	void CollectivesApplication::RunStep(int16_t bid, int16_t sid){
		// TODO: add realistic packet size modeling
		mscclThreadBlock* tb = &(m_algo->mscclTBs[bid]);
		int16_t chanId = tb->channelId;
		MscclChannel* chan = &m_channels[chanId];
		mscclTransfer* tran = &tb->transfers[sid];
		// Signed: a multicast threadblock's sendpeer is MSCCL_PEER_MULTICAST (-2), which a
		// uint16_t would turn into 65534 and route down the socket path.
		int16_t sendPeer = tb->sendpeer;
		// An in-switch reduction receives on the FIFO filed under its lowest contributor (see
		// MscclChannel::m_mergedFifoKey).
		uint16_t recvPeer = tb->nRecvPeers > 1 ? tb->recvPeers[0] : tb->recvpeer;
		const uint32_t iter = m_TBStates[bid].iter;
		const uint32_t gridByteOff = GridByteOffsetForIter(iter);
		uint16_t srcbuf = tran->srcbuffer;
		uint16_t dstbuf = tran->dstbuffer;
		int16_t srcoff = tran->srcoffset;
		int16_t dstoff = tran->dstoffset;

		// The kernel runs the whole schedule once per pipeline slice (gridOffset) and, within a
		// step, once per group of maxAllowedCount chunks. This step therefore moves the current
		// slice of up to maxAllowedCount chunks per sub-transfer, `nParts` sub-transfers in all.
		const uint16_t nParts = StepPartCount(tran);

		const bool sendBearing =
			tran->type == MSCCL_SEND || tran->type == MSCCL_RECV_COPY_SEND ||
			tran->type == MSCCL_RECV_REDUCE_SEND || tran->type == MSCCL_RECV_REDUCE_COPY_SEND;
		const bool rdmaSend = sendBearing && (tb->nSendPeers > 1 || IsRdmaPeer(sendPeer));

		// Send-bearing ops produce a network completion later (MscclChannel::OnRdmaSendComplete).
		// Capture the flag it should publish now, while (iter, global_step) still describe this
		// step -- global_step is already the value StepCompletionCallback will publish as this
		// step's `flag`, so netFlag and flag stay on the same numbering. One entry per step, not
		// per sub-transfer: BeginSendStep/EndSendStep collapse the sub-transfers' completions
		// into the single step-level event that pops it.
		if (rdmaSend){
			m_pendingNetFlag[bid].push(COMPUTE_FLAG(m_currWorkId, iter, m_TBStates[bid].global_step));
			chan->BeginSendStep(bid, sid, iter);
		}

		// Reductions advance the step counter by their fused count once for the whole step, not
		// once per sub-transfer -- the kernel's `if (c == 0) step += (numReductions-1)`.
		if (tran->type == MSCCL_REDUCE){
			m_TBStates[bid].global_step += tran->numReductions - 1;
		}

		// Seeded before anything is issued, so a sub-transfer that completes synchronously (a
		// recv whose bytes already arrived claims them inline) cannot drive the counter to zero
		// while later sub-transfers are still being posted.
		if (nParts > 1) m_stepPartsLeft[std::make_pair(bid, sid)] = nParts;

		if (nParts == 0){
			// count == 0: the kernel's loop body never runs. Nothing to move, so the step is
			// done; EndSendStep below still retires the netFlag entry pushed above.
			Simulator::ScheduleNow(&CollectivesApplication::StepCompletionCallback, this, bid, sid);
		}

		for (uint16_t part = 0; part < nParts; ++part){
			uint16_t chunkOff = 0;
			uint32_t nElems = 0;
			StepPart(tran, iter, part, chunkOff, nElems);
			int16_t partSrcOff = (int16_t)(srcoff + chunkOff);
			int16_t partDstOff = (int16_t)(dstoff + chunkOff);
			switch (tran->type){
				case MSCCL_SEND:
					chan->Send(bid, sid, sendPeer, nElems, srcbuf, partSrcOff, dstbuf, partDstOff, tran->mscclFlowId, tran->rate, gridByteOff, iter, part);
					break;
				case MSCCL_RECV:
					chan->Recv(bid, sid, recvPeer, nElems, dstbuf, partDstOff, gridByteOff, part);
					break;
				case MSCCL_RECV_COPY_SEND:
					chan->RecvCpSend(bid, sid, sendPeer, static_cast<int16_t>(recvPeer), nElems, dstbuf, partDstOff,
						tran->mscclFlowId, tran->rate, gridByteOff, iter, part);
					break;
				case MSCCL_RECV_REDUCE_SEND:
					chan->RecvRedSend(bid, sid, sendPeer, static_cast<int16_t>(recvPeer), nElems, srcbuf, partSrcOff,
						tran->mscclFlowId, tran->rate, gridByteOff, iter, part);
					break;
				case MSCCL_RECV_REDUCE_COPY:
					chan->RecvRedCp(bid, sid, recvPeer, nElems, dstbuf, partDstOff, gridByteOff, part, srcbuf, partSrcOff);
					break;
				case MSCCL_RECV_REDUCE_COPY_SEND:
					chan->RecvRedCpSend(bid, sid, sendPeer, static_cast<int16_t>(recvPeer), nElems, srcbuf, partSrcOff, dstbuf, partDstOff,
						tran->mscclFlowId, tran->rate, gridByteOff, iter, part);
					break;
				case MSCCL_LOCAL_COPY:
					NonTransferHandler(bid, sid, srcbuf, partSrcOff, dstbuf, partDstOff, nElems, MSCCL_LOCAL_COPY, gridByteOff);
					break;
				case MSCCL_REDUCE:
					NonTransferHandler(bid, sid, srcbuf, partSrcOff, dstbuf, partDstOff, nElems, MSCCL_REDUCE, gridByteOff);
					break;
				default:
					// Returning here would skip EndSendStep and strand the step's lane sentinel,
					// hanging the threadblock rather than merely skipping the op. nop steps never
					// reach this (the parser drops them), so an unhandled type is a real gap.
					NS_FATAL_ERROR("Node " << GetNode()->GetId() << " TB " << (int)bid << " step " << sid
						<< ": unhandled transfer type " << (int)tran->type << ".");
			}
		}

		if (rdmaSend) chan->EndSendStep(bid, sid, iter);
	}

	void CollectivesApplication::OpenGate(int16_t gate, uint32_t iter){
		if (m_gateOpen[iter][gate]) return; // idempotent; a gate never closes within its iteration
		NS_LOG_DEBUG("GPU " << GetNode()->GetId() << " opening gate " << gate
			<< " for iter " << iter
			<< " (" << m_gateWaiters[iter][gate].size() << " waiter(s))"
			<< " t=" << Simulator::Now().GetNanoSeconds());
		m_gateOpen[iter][gate] = 1;
		// Waking a busy threadblock is safe to drop: TryScheduleNextStep is a no-op while a step
		// is in flight, but m_gateOpen is an absorbing latch re-read on every entry, and
		// StepCompletionCallback unconditionally re-calls TryScheduleNextStep when it clears
		// busy. That level-triggered property is why a gate must never be cleared mid-run.
		for (int16_t bid : m_gateWaiters[iter][gate]){
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, bid);
		}
		m_gateWaiters[iter][gate].clear();
	}

	void CollectivesApplication::NoteNetworkStepComplete(int16_t bid){
		auto it = m_pendingNetFlag.find(bid);
		if (it == m_pendingNetFlag.end() || it->second.empty()){
			// A completion with nothing recorded means a send was dispatched down a path RunStep
			// did not account for; anything waiting on it would hang, so say so loudly.
			NS_LOG_WARN("GPU " << GetNode()->GetId() << " TB=" << (int)bid
				<< ": network completion with no pending netFlag recorded. A netdepid on this "
				<< "threadblock would never be satisfied.");
			return;
		}
		int64_t done = it->second.front();
		it->second.pop();
		TBState* tbState = &m_TBStates[bid];
		// Monotone by construction (messages drain in issue order), but clamp anyway: a
		// non-monotone netFlag would let an already-satisfied waiter block again.
		if (done > tbState->netFlag) tbState->netFlag = done;
		NS_LOG_DEBUG("GPU " << GetNode()->GetId() << " TB=" << (int)bid
			<< " netFlag -> " << tbState->netFlag
			<< " t=" << Simulator::Now().GetNanoSeconds());
		for (int16_t waiter : tbState->netTryReschedule){
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, waiter);
		}
		tbState->netTryReschedule.clear();
	}

	void CollectivesApplication::SendRemoteNotifies(int16_t bid, int16_t sid, uint32_t iter){
		const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
		const mscclTransfer* tran = &tb->transfers[sid];
		const int16_t me = static_cast<int16_t>(GetNode()->GetId());
		for (int16_t k = 0; k < tran->numRemoteNotify; ++k){
			int16_t waiter = tb->remoteNotifyRank[tran->remoteNotifyPointer + k];
			Ptr<CollectivesApplication> waiterApp = DynamicCast<CollectivesApplication>(
				NodeList::GetNode(static_cast<uint32_t>(waiter))->GetApplication(0));
			if (!waiterApp){
				NS_FATAL_ERROR("Node " << me << " TB " << (int)bid << " step " << sid
					<< " notifies GPU " << waiter << ", which has no CollectivesApplication.");
			}
			Time delay = m_remoteNotifyDelay.IsNegative()
				? NanoSeconds(GetPeerBaseRtt(waiter) / 2) : m_remoteNotifyDelay;
			NS_LOG_DEBUG("GPU " << me << " TB=" << (int)bid << " sid=" << sid
				<< " remote notify -> GPU " << waiter << " iter=" << iter
				<< " delay=" << delay.GetNanoSeconds() << "ns t=" << Simulator::Now().GetNanoSeconds());
			Simulator::Schedule(delay, &CollectivesApplication::DeliverRemoteNotify,
				PeekPointer(waiterApp), me, iter);
		}
	}

	void CollectivesApplication::DeliverRemoteNotify(int16_t fromRank, uint32_t iter){
		auto key = std::make_pair(iter, fromRank);
		++m_remoteNotifyCount[key];
		NS_LOG_DEBUG("GPU " << GetNode()->GetId() << " remote notification #" << m_remoteNotifyCount[key]
			<< " from GPU " << fromRank << " iter=" << iter
			<< " t=" << Simulator::Now().GetNanoSeconds());
		auto w = m_remoteWaiters.find(key);
		if (w == m_remoteWaiters.end()) return;
		for (int16_t bid : w->second){
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, bid);
		}
		m_remoteWaiters.erase(w);
	}

	void CollectivesApplication::OpenGateForStep(int16_t bid, int16_t sid, uint32_t iter){
		int16_t gate = m_algo->mscclTBs[bid].transfers[sid].netGate;
		if (gate == MSCCL_GATE_NONE) return;
		OpenGate(gate, iter);
	}

	void CollectivesApplication::TryScheduleNextStep(int16_t bid){
		mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
		TBState* tbState = &m_TBStates[bid];
		uint32_t nodeId = GetNode()->GetId();
		NS_LOG_DEBUG("GPU " << nodeId << " TryScheduleNextStep TB=" << (int)bid
			<< " iter=" << tbState->iter
			<< " local_step=" << tbState->local_step
			<< " global_step=" << tbState->global_step
			<< " flag=" << tbState->flag
			<< " busy=" << tbState->busy
			<< " t=" << Simulator::Now().GetNanoSeconds());
		if (tbState->busy) return; // already scheduled next step
		int16_t sid = tbState->local_step; // sid is local step
		if (sid == tb->nsteps) return; // no more steps
		//TransferState* tState = GetTransferState(bid, sid);
		mscclTransfer* tran = &tb->transfers[sid];
		// Network gate check. This must come BEFORE the data-dependency block below, which
		// mutates state on its success path (`tbState->global_step += nDeps - 1`): a gate check
		// placed after it that returns would leave global_step bumped, and the retry would bump
		// it again, silently corrupting every downstream flag comparison on this threadblock.
		if (tran->netWait != MSCCL_GATE_NONE && !m_gateOpen[tbState->iter][tran->netWait]){
			NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
				<< " BLOCKED on gate " << tran->netWait
				<< " t=" << Simulator::Now().GetNanoSeconds());
			m_gateWaiters[tbState->iter][tran->netWait].insert(bid);
			return;
		}
		// Network-dependence check (XML netdepid/netdeps). Same placement rationale as the gate
		// check above: it must precede the data-dependency block, which mutates global_step on
		// its success path. This is what paces a time-indexed schedule -- without it every send
		// whose *buffer* is ready fires immediately, and a solve that was congestion-free by
		// construction is released as one simultaneous burst -- which is exactly what the
		// HonorNetDeps attribute ablates. Skipping is safe for correctness: these express wire
		// ordering only, and buffer readiness is still enforced by the depid/deps block below.
		//
		// One pacing gate per send, never two. The generator emits a LOCAL fallback (netdepid, or
		// a 'p'-suffixed depid) alongside a remotedep, for runtimes that ignore remote gates. The
		// fallback always lands earlier -- it is the best-effort clock that could not pin the send
		// -- so when the remote gate is honored it is the one that decides, and the fallback is
		// dropped. Unsuffixed depids are data dependences and are never dropped.
		const bool remoteGated = m_honorRemoteDeps && tran->remoteDepRank != MSCCL_REMOTEDEP_NONE;
		if (m_honorNetDeps && !remoteGated && tran->netDepBid != MSCCL_NETDEP_NONE){
			TBState* netDepTB = &m_TBStates[tran->netDepBid];
			// Same per-iteration step numbering as the data dependences below: the target names a
			// step within this threadblock's own iteration, and COMPUTE_FLAG orders (iter, step)
			// lexicographically so a producer already in a later iteration satisfies it for free.
			int64_t needFlag = COMPUTE_FLAG(m_currWorkId, tbState->iter, tran->netDepStep);
			// A receive has no network completion of its own here: it is over when its bytes have
			// landed, which is when its step flag moves, the flag a depid waits on.
			const int64_t haveFlag = tran->netDepOnRecv ? netDepTB->flag : netDepTB->netFlag;
			if (needFlag > haveFlag){
				NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
					<< " BLOCKED on network completion of TB=" << (int)tran->netDepBid
					<< " step=" << tran->netDepStep
					<< " needFlag=" << needFlag << " haveFlag=" << haveFlag
					<< " t=" << Simulator::Now().GetNanoSeconds());
				(tran->netDepOnRecv ? netDepTB->tryReschedule : netDepTB->netTryReschedule).insert(bid);
				return;
			}
		}
		// NVLink ordering gate (XML nvdepid/nvdeps). Same placement rationale. The producer is an
		// NVLink send, whose step flag moves when its bytes are on the link, so this waits on the
		// same flag as depid below; only the switch differs.
		if (m_honorNvlinkDeps && tran->nvDepBid != MSCCL_NVDEP_NONE){
			TBState* nvDepTB = &m_TBStates[tran->nvDepBid];
			const int64_t needFlag = COMPUTE_FLAG(m_currWorkId, tbState->iter, tran->nvDepStep);
			if (needFlag > nvDepTB->flag){
				NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
					<< " BLOCKED on NVLink send of TB=" << (int)tran->nvDepBid
					<< " step=" << tran->nvDepStep
					<< " needFlag=" << needFlag << " flag=" << nvDepTB->flag
					<< " t=" << Simulator::Now().GetNanoSeconds());
				nvDepTB->tryReschedule.insert(bid);
				return;
			}
		}
		// Remote pacing gate (XML remotedep/remotedeps). Same placement rationale again: it
		// returns before the data-dependency block mutates global_step. Level-triggered like the
		// gates: the count only grows within a pass, and DeliverRemoteNotify re-runs this check.
		if (m_honorRemoteDeps && tran->remoteDepRank != MSCCL_REMOTEDEP_NONE){
			auto key = std::make_pair(tbState->iter, tran->remoteDepRank);
			auto got = m_remoteNotifyCount.find(key);
			uint32_t have = (got == m_remoteNotifyCount.end()) ? 0 : got->second;
			if (have < (uint32_t) tran->remoteDepOrdinal){
				NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
					<< " BLOCKED on remote notification #" << tran->remoteDepOrdinal
					<< " from GPU " << tran->remoteDepRank << " (have " << have << ")"
					<< " iter=" << tbState->iter
					<< " t=" << Simulator::Now().GetNanoSeconds());
				m_remoteWaiters[key].insert(bid);
				return;
			}
		}
		// int16_t nDeps = tState->nPendingDeps;
		int16_t nDeps = tran->numDependences;
		// int16_t firstDepId = tState->firstPendingDep;
		int16_t firstDepId = tran->depencePointer;
		if (nDeps > 0) {
			for (int dep = firstDepId; dep < firstDepId + nDeps; ++dep){
				int16_t depbid = tb->dependentBid[dep];
				int16_t depsid = tb->dependentStep[dep]; // depsid is global step
				// An epoch-pacing depid ("2p") is a wire-ordering gate that happens to ride the
				// depid carrier, so it is ablated together with netdepid/netdeps, and yields to
				// an honored remotedep like the netdep fallback above. Skipping only the CHECK is
				// enough: the global_step bump below still counts this slot.
				if ((!m_honorNetDeps || remoteGated) && tb->dependentPacing[dep]) continue;
				// The goal flag names the dependence's step *in this threadblock's own
				// iteration* -- exactly the kernel's COMPUTE_FLAG(workIndex, iter, dependentStep).
				// Flags are monotone in (iter, step), so a producer that has already run ahead
				// into a later iteration clears every earlier iteration's goal for free; that is
				// what lets iterations overlap instead of barriering.
				int64_t depflag = COMPUTE_FLAG(m_currWorkId, tbState->iter, depsid);
				TBState* depTB = &m_TBStates[depbid];
				if (depflag > depTB->flag) {
					NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
						<< " BLOCKED on depTB=" << (int)depbid
						<< " depsid=" << depsid
						<< " depflag=" << depflag
						<< " depTB->flag=" << depTB->flag
						<< " t=" << Simulator::Now().GetNanoSeconds());
					// tell depTB to try reschedule when its flag changes
					depTB->tryReschedule.insert(bid);
					return; // cannot schedule
				}
				NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
					<< " dep satisfied: depTB=" << (int)depbid
					<< " depsid=" << depsid
					<< " depflag=" << depflag
					<< " depTB->flag=" << depTB->flag
					<< " t=" << Simulator::Now().GetNanoSeconds());
				// no need to re-check previous deps next time
				// commented out for correct global_step update
				// tState->firstPendingDep++;
				// tState->nPendingDeps--;
			}
			tbState->global_step += nDeps - 1; // tracks step, don't update flag until completion of step

		}
		NS_LOG_DEBUG("GPU " << nodeId << " TB=" << (int)bid << " sid=" << sid
			<< " DISPATCHING RunStep t=" << Simulator::Now().GetNanoSeconds());
		Simulator::ScheduleNow(&CollectivesApplication::RunStep, this, bid, sid);
		m_TBStates[bid].busy = true; // set flag to prevent multiple schedulings
	}

	void CollectivesApplication::AddStepPart(int16_t bid, int16_t sid){
		m_stepPartsLeft.emplace(std::make_pair(bid, sid), 1).first->second += 1;
	}

	void CollectivesApplication::StepCompletionCallback(int16_t bid, int16_t sid){
		// TransferState* tState = GetTransferState(bid, sid);
		// mscclTransfer* trans = &m_algo->mscclTBs[bid].transfers[sid];
		// A step the count loop split lands here once per sub-transfer; the threadblock may only
		// advance after the last of them, which is what the kernel does too -- it publishes the
		// step's flag after the whole loop, not once per iteration of it.
		auto partKey = std::make_pair(bid, sid);
		auto partIt = m_stepPartsLeft.find(partKey);
		if (partIt != m_stepPartsLeft.end()){
			if (--(partIt->second) > 0) return;
			m_stepPartsLeft.erase(partIt);
		}
		m_lastStepTime = Simulator::Now();
		// update TBState
		TBState* tbState = &m_TBStates[bid];
		// Remote notifications fire on the whole step's completion (every part and lane has
		// landed), under the pass the step belonged to -- tbState->iter has not rolled over yet.
		if (m_honorRemoteDeps && m_algo->mscclTBs[bid].transfers[sid].numRemoteNotify > 0)
			SendRemoteNotifies(bid, sid, tbState->iter);
		tbState->busy = false;
		tbState->local_step++;
		// Publish the flag for the step that just finished, i.e. still under the iteration it
		// belonged to -- the rollover below must not be visible to a waiter until the next
		// iteration's steps actually start completing.
		tbState->flag = (uint64_t) COMPUTE_FLAG(m_currWorkId, tbState->iter, tbState->global_step); // flag update
		tbState->global_step++;
		// End of the schedule: replay it on the next pipeline slice. By default there is no
		// barrier here -- this threadblock moves on the instant its own last step lands, which
		// is where the pipelining overlap comes from. SyncBlocks() is the opt-in barrier that
		// takes that overlap away again; COMMENT OUT ITS CALL BELOW to make the boundary
		// unconditionally free-running, which is the pre-barrier code exactly.
		const bool atBoundary = (tbState->local_step == (int16_t) m_algo->mscclTBs[bid].nsteps
			&& tbState->iter + 1 < m_nLoops);
		const bool parked = atBoundary && SyncBlocks(bid);
		if (!parked){
			if (atBoundary) AdvanceIteration(bid);
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, bid);
		}
		// Waiters on the flag this step just published are woken whether or not this
		// threadblock parked. It must be this way round: a parked threadblock is holding the
		// barrier open, so if it also sat on threadblocks it has already satisfied, none of
		// them could reach the barrier and nothing would ever release it.
		for (int16_t depTB : tbState->tryReschedule){
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, depTB);
		}
		tbState->tryReschedule.clear();
	}

	// Rolls one threadblock over to the next gridOffset iteration. Both step counters restart
	// at 0, mirroring the kernel's `int step = 0` at the top of the loop, since XML dependence
	// targets are numbered within an iteration. `flag` stays monotone across the rollover
	// because COMPUTE_FLAG orders (iter, step) lexicographically.
	void CollectivesApplication::AdvanceIteration(int16_t bid){
		TBState* tbState = &m_TBStates[bid];
		tbState->iter++;
		tbState->local_step = 0;
		tbState->global_step = 0;
	}

	// Grid-wide barrier at the gridOffset loop boundary, off unless the SyncBlocks attribute
	// is set. Returns true when `bid` has been parked and must NOT be rescheduled by its
	// caller; the release path does that instead.
	//
	// What it models, and why it is worth having as a knob. The kernel has no such barrier,
	// and the schedules here are time-indexed solves: a chunk's traffic is congestion-free
	// only while every threadblock is in the same epoch of the same pass. Both of the
	// mechanisms that hold that phase together are scoped inside one iteration -- data and
	// network dependences resolve against COMPUTE_FLAG(work, *this tb's own iter*, step), and
	// gates are m_gateOpen[iter][gate] -- and they bound a *consumer* from running ahead
	// without ever holding a *producer* back. So across m_nLoops replays the threadblocks
	// drift, the epochs smear into each other, and a receiver that the solve sized at exactly
	// its line rate is offered more than that. Barriering the boundary re-imposes the phase at
	// the cost of the overlap, which makes the difference between the two runs a measurement
	// of what that drift costs rather than an argument about it.
	//
	// Scope is one GPU. This is the grid-wide barrier a `__syncthreads()`-style sync at the
	// top of the loop would give, not a device-to-device one: there is no cross-GPU barrier in
	// the kernel to model, and cross-GPU phase remains held only by the netdeps.
	//
	// Liveness: parking cannot deadlock. A threadblock only parks after publishing every flag
	// of its own iteration, so no peer waiting on this iteration is left blocked; and netFlags
	// and gates are published from the RDMA completion path (OnRdmaSendComplete), which runs
	// on messages already in flight and is entirely independent of whether their threadblock
	// is parked. The barrier therefore only withdraws satisfaction that came from running
	// *ahead* into a later iteration -- it never blocks anything within an iteration.
	bool CollectivesApplication::SyncBlocks(int16_t bid){
		if (!m_syncBlocks) return false;
		m_iterBarrierParked.push_back(bid);
		NS_LOG_DEBUG("GPU " << GetNode()->GetId() << " TB=" << (int)bid
			<< " arrived at iteration barrier (" << m_iterBarrierParked.size() << "/"
			<< m_iterBarrierParticipants << ") leaving iter=" << m_TBStates[bid].iter
			<< " t=" << Simulator::Now().GetNanoSeconds());
		if (m_iterBarrierParked.size() < m_iterBarrierParticipants) return true;
		ReleaseIterBarrier();
		return true;
	}

	// Last arrival at the barrier releases the whole set: every threadblock, the last arrival
	// included, is rolled over here rather than by its own caller, so all m_iterBarrierParticipants
	// leave the boundary through one path and in one order.
	void CollectivesApplication::ReleaseIterBarrier(){
		// Release in threadblock order, not arrival order. Arrival order is deterministic but
		// incidental -- it depends on how the event queue happened to break ties -- and the
		// order threadblocks resume in decides the order their first sends of the new
		// iteration are pushed onto the shared per-peer qps, which the receiver then claims in
		// FIFO. Sorting keeps a rerun reproducible against unrelated event-order changes.
		std::sort(m_iterBarrierParked.begin(), m_iterBarrierParked.end());
		NS_LOG_DEBUG("GPU " << GetNode()->GetId() << ": iteration barrier releasing "
			<< m_iterBarrierParked.size() << " threadblock(s) at t="
			<< Simulator::Now().GetNanoSeconds());
		for (int16_t bid : m_iterBarrierParked){
			AdvanceIteration(bid);
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, bid);
		}
		m_iterBarrierParked.clear();
	}

	// Splits a chunk into the pipeline slices the kernel's gridOffset loop walks. Mirrors
	// mscclSetupCount: nLoops = ceil(nBytes / (nChunksPerLoop * chunkEffectiveSize)), which
	// with sizePerMscclChunk = nBytes/nChunksPerLoop is just ceil(chunkBytes / protoChunkBytes).
	//
	// Also derives maxAllowedCount, the cap on how many chunks one sub-transfer of the count
	// loop may carry, from the same comparison mscclSetupCount uses:
	// max(1, chunkEffectiveSize / sizePerMscclChunk). That shared comparison is what makes the
	// two loops mutually exclusive -- a chunk large enough to need several iterations is by the
	// same token too large for maxAllowedCount to exceed 1 -- which is the invariant asserted
	// at the end of this function and relied on by StepPart.
	void CollectivesApplication::DerivePipelining(){
		const uint32_t elemSize = DataType::GetSizeBytes(m_dataType);
		// mscclSetupCount's maxAllowedCount = max(1, chunkEffectiveSize / sizePerMscclChunk),
		// capped below MSCCL_MAX_COUNT: how many whole chunks fit the transport's staging
		// buffer, and so how many a single sub-transfer may carry. 0 means "no cap", which is
		// what disabling pipelining selects -- a step then stays one message, exactly as before.
		const uint64_t chunkBytes = (uint64_t) m_currChunkSize * elemSize;
		if (m_protoChunkBytes == 0 || chunkBytes == 0){
			m_maxAllowedCount = 0;
		} else {
			m_maxAllowedCount = std::max<uint32_t>(1, (uint32_t)(m_protoChunkBytes / chunkBytes));
			m_maxAllowedCount = std::min<uint32_t>(m_maxAllowedCount, MSCCL_MAX_COUNT - 1);
		}
		if (m_protoChunkBytes == 0){
			m_sliceElems = m_currChunkSize;
			m_nLoops = 1;
		} else {
			m_sliceElems = std::max(1u, m_protoChunkBytes / elemSize);
			if (m_sliceElems >= m_currChunkSize){
				m_sliceElems = m_currChunkSize;
				m_nLoops = 1;
			} else {
				m_nLoops = (m_currChunkSize + m_sliceElems - 1) / m_sliceElems;
			}
		}
		NS_LOG_INFO("GPU " << GetNode()->GetId() << ": pipelining chunk of " << m_currChunkSize
			<< " elems into " << m_nLoops << " iteration(s) of " << m_sliceElems << " elems"
			<< ", maxAllowedCount=" << m_maxAllowedCount
			<< " (protoChunkBytes=" << m_protoChunkBytes << ")");

		// The two loops are mutually exclusive by construction, which is what makes a
		// sub-transfer's contiguity assumption safe (see StepPart): a chunk too big for the
		// staging buffer forces nLoops > 1, and the same comparison forces maxAllowedCount to 1,
		// so a sub-transfer is then a single chunk's slice at its own strided offset. Assert it
		// rather than trust it -- if it ever failed, bytes would be placed wrongly and silently.
		if (m_nLoops > 1 && m_maxAllowedCount != 1){
			NS_FATAL_ERROR("Node " << GetNode()->GetId() << ": nLoops=" << m_nLoops
				<< " with maxAllowedCount=" << m_maxAllowedCount << ". These must not both exceed 1:"
				<< " a multi-chunk sub-transfer is emitted as one contiguous run, which is only"
				<< " equivalent to the per-chunk slices when a slice is a whole chunk.");
		}
	}

	void CollectivesApplication::InterpretAlgo(){
		if (!m_algo->isValid){
			NS_FATAL_ERROR("No valid algorithm found.");
		}
		if (m_uet){
			for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
				const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
				if (tb->nSendPeers < 2 && tb->nRecvPeers < 2) continue;
				NS_FATAL_ERROR("Node " << GetNode()->GetId() << " TB " << bid << " is a switch multicast or receives an"
					" in-switch reduction. UET has neither: its switches only forward. Use a unicast schedule, or RDMA.");
			}
		}
		// Switch-multicast threadblocks (send="a,b,...") run only where the pieces they rely on are
		// in force. Each check names the knob, since every failure here would otherwise surface as
		// a hang or a run that silently delivered to one receiver.
		{
			int16_t mcastBid = -1;
			for (int16_t bid = 0; bid < m_algo->nBlocks && mcastBid < 0; ++bid){
				if (m_algo->mscclTBs[bid].nSendPeers > 1) mcastBid = bid;
			}
			if (mcastBid >= 0){
				const std::string where = "Node " + std::to_string(GetNode()->GetId()) + " TB "
					+ std::to_string(mcastBid) + " is a switch multicast, ";
				if (!m_networkFlowIds){
					NS_FATAL_ERROR(where << "which needs NetworkFlowIds (--flowId=1): the flow id is the only"
						<< " thing that tells a switch to copy the packet to every branch.");
				}
				if (m_nicSelection != NIC_SCHEDULED){
					NS_FATAL_ERROR(where << "which needs NicSelection=SCHEDULED (--nicSel=schedule): a tree"
						<< " leaves by the NIC facing its root, which only the switch JSON names, and its"
						<< " receivers must see it as a single lane.");
				}
				Ptr<RdmaHw> rdma = GetRdmaDriver()->m_rdma;
				if (m_mcastTransport == MCAST_ACK_AGGREGATION && rdma->m_ack_interval != 0 && rdma->m_cc_mode != 12){
					// With acks on, every receiver's ack runs the congestion-control handler on the one
					// tree qp, and none of the modes was written for N receivers driving one rate.
					NS_FATAL_ERROR(where << "with aggregated acks under congestion-control mode " << rdma->m_cc_mode
						<< "; only CcMode 12 (no congestion control) is supported for multicast.");
				}
				static bool s_noted = false;
				if (!s_noted && m_mcastTransport == MCAST_ACK_AGGREGATION && rdma->m_ack_interval == 0){
					s_noted = true;
					NS_LOG_UNCOND("Multicast: L2AckInterval=0 turns acks off everywhere, so the aggregated-ack"
						" transport has nothing to aggregate and behaves exactly like UD (--mcast=ud).");
				}
			}
		}
		// In-switch reductions (recv="c1,c2,..."): the switches must hold the trees, sum in this run's
		// data type, and see every contributor's stream cut into the same packets on one lane.
		{
			int16_t mergeBid = -1;
			for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
				const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
				if (tb->nRecvPeers < 2) continue;
				if (mergeBid < 0) mergeBid = bid;
				const std::string where = "Node " + std::to_string(GetNode()->GetId()) + " TB " + std::to_string(bid)
					+ " receives an in-switch reduction, ";
				for (int16_t i = 0; i < tb->nRecvPeers; ++i){
					if (!IsRdmaPeer(tb->recvPeers[i]))
						NS_FATAL_ERROR(where << "but contributor " << tb->recvPeers[i] << " is not an RDMA fabric peer, so no switch can merge its stream.");
				}
				for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
					const mscclTransfer& t = tb->transfers[sid];
					if (t.type != MSCCL_RECV && t.type != MSCCL_RECV_REDUCE_COPY) continue;
					if (!SwitchNode::IsReducedFlow(t.mscclFlowId)){
						NS_FATAL_ERROR(where << "but no switch reduces its flow " << t.mscclFlowId << ": load the schedule's"
							<< " format-2 switch JSON with flow forwarding on (--flowId=1). Without it every contributor's"
							<< " stream would reach this GPU separately.");
					}
				}
			}
			if (mergeBid >= 0){
				const std::string where = "Node " + std::to_string(GetNode()->GetId()) + " TB "
					+ std::to_string(mergeBid) + " receives an in-switch reduction, ";
				if (!m_networkFlowIds){
					NS_FATAL_ERROR(where << "which needs NetworkFlowIds (--flowId=1): the flow id is what the switches sum on.");
				}
				if (m_nicSelection != NIC_SCHEDULED){
					NS_FATAL_ERROR(where << "which needs NicSelection=SCHEDULED (--nicSel=schedule): every contributor's stream"
						<< " must enter at its leg's first switch, on one lane, so the switches can pair its packets with the others'.");
				}
				Ptr<RdmaHw> rdma = GetRdmaDriver()->m_rdma;
				if (rdma->m_ack_interval != 0 && rdma->m_cc_mode != 12){
					// Each contributor's rate would be driven by acks and INT for the merged packets,
					// which carry one contributor's path; no mode was written for that.
					NS_FATAL_ERROR(where << "under congestion-control mode " << rdma->m_cc_mode
						<< "; only CcMode 12 (no congestion control) is supported for in-switch reduction.");
				}
				if (rdma->m_mtu % DataType::GetSizeBytes(m_dataType) != 0){
					NS_FATAL_ERROR(where << "but the RDMA MTU (" << rdma->m_mtu << " bytes) is not a whole number of "
						<< DataType::GetSizeBytes(m_dataType) << "-byte elements, so a switch would sum split elements.");
				}
				if (m_correctnessCheck && !SwitchNode::s_reduceAdd){
					const DataType::Type dtype = m_dataType;
					SwitchNode::s_reduceAdd = [dtype](uint8_t* dst, const uint8_t* src, uint32_t bytes){
						ReduceAdd(dst, src, bytes, dtype);
					};
				}
			}
		}
		DerivePipelining();
		// rcs forwards over RDMA only: the socket path completes a send per message from
		// SendCallback, which would race the fused op's receive-side completion. Every peer is RDMA
		// in the current topologies; this makes the constraint fail at start rather than mid-run.
		for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
			const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
			for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
				const uint8_t t = tb->transfers[sid].type;
				if (t != MSCCL_RECV_COPY_SEND && t != MSCCL_RECV_REDUCE_SEND && t != MSCCL_RECV_REDUCE_COPY_SEND) continue;
				if (tb->nSendPeers < 2 && (tb->sendpeer < 0 || !IsRdmaPeer(tb->sendpeer))){
					NS_FATAL_ERROR("Node " << GetNode()->GetId() << " TB " << (int)bid << " step " << sid
						<< " is a fused receive-and-send (rcs/rrs/rrcs) whose sendpeer (" << tb->sendpeer << ") is not an RDMA peer;"
						<< " fused forwarding is implemented on the RDMA path only.");
				}
			}
		}
		Bootstrap();

		// Network gates (see mscclTransfer::netGate/netWait): one independent gate set per
		// pipeline iteration, each sized from the highest gate id the parser saw on this GPU.
		// maxNetGate is -1 when the schedule uses no gates, which leaves every inner vector
		// empty and the gate check in TryScheduleNextStep unreachable.
		m_gateOpen.assign(m_nLoops, std::vector<uint8_t>(m_algo->maxNetGate + 1, 0));
		m_gateWaiters.assign(m_nLoops,
			std::vector<std::unordered_set<int16_t>>(m_algo->maxNetGate + 1));
		// Gates are opened only on the RDMA path (MscclChannel::OnRdmaSendComplete), so a gate
		// on a socket-path op would never open and would hang the run. Peer classification is
		// already known here -- RdmaFabricHelper populates the peer ip table at topology-build
		// time -- so this fails at app start, before any simulation time passes. Every peer is
		// RDMA in the current topologies; this exists to make the constraint explicit.
		if (m_algo->maxNetGate != MSCCL_GATE_NONE){
			for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
				mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
				for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
					mscclTransfer* tran = &tb->transfers[sid];
					if (tran->netGate == MSCCL_GATE_NONE && tran->netWait == MSCCL_GATE_NONE) continue;
					if (tb->nSendPeers < 2 && (tb->sendpeer < 0 || !IsRdmaPeer(tb->sendpeer))){
						NS_FATAL_ERROR("Node " << GetNode()->GetId() << " TB " << (int)bid << " step " << sid
							<< " carries a network gate (netGate=" << tran->netGate << ", netWait=" << tran->netWait
							<< ") but its sendpeer (" << tb->sendpeer << ") is not an RDMA peer. Gates are only"
							<< " opened on the RDMA path, so this schedule would hang.");
					}
				}
			}
		}

		// Barrier roster (SyncBlocks). A zero-step threadblock never completes a step, so it
		// could never arrive at the boundary; counting it would hang the barrier on the first
		// release. Fixed for the run: nBlocks and nsteps do not change once the XML is parsed.
		m_iterBarrierParticipants = 0;
		for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
			if (m_algo->mscclTBs[bid].nsteps > 0) ++m_iterBarrierParticipants;
		}
		m_iterBarrierParked.reserve(m_iterBarrierParticipants);

		for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
			// mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
			m_TBStates.emplace(bid, TBState(bid)); // built TBStates
			/* for (int16_t local_step = 0; local_step < tb->nsteps; ++local_step){
				mscclTransfer* trans = &tb->transfers[local_step];
				int nDeps = trans->numDependences;
				TransferState* tState = GetTransferState(bid, local_step);
				tState->firstPendingDep = trans->depencePointer;
				tState->nPendingDeps = nDeps;
				if (nDeps > 0) {
					for (int dep = trans->depencePointer; dep < trans->depencePointer + nDeps; ++dep){
						int16_t depbid = tb->dependentBid[dep];
						int16_t depsid = tb->dependentStep[dep]; // depsid is global step
						tState->dependentTBs.insert(depbid);
					}
				}
				// m_transferStates.emplace(std::make_pair(bid, local_step), TransferState(trans->depencePointer, trans->numDependences));
			} // build transferStates */
			// try scheduling first step for every TB
			Simulator::ScheduleNow(&CollectivesApplication::TryScheduleNextStep, this, bid);
		}
	}



	void CollectivesApplication::Bootstrap(){
		for (int i = 0; i < m_algo->nChannels; ++i){
			mscclChannelInfo* chanInfo = &(m_algo->mscclChannels[i]);
			m_channels.emplace(i, MscclChannel(i, this));
			MscclChannel* chan = &m_channels[i];
			#ifdef FLOW_ID_TEST
			chan->SetFlowIdTable(m_flowIds);
			#endif
			//chan->SetupListener();
			// RDMA peers are bootstrapped by RdmaHw/RdmaDriver and complete via
			// OnRdmaSendComplete, so they have no PacketSocket device/address
			// registered and must skip socket setup here.
			for (int r = 0; r < chanInfo->nRecvPeers; ++r){
				int16_t peer = chanInfo->recvPeerInfo[r].peer;
				if (!IsRdmaPeer(peer)) chan->SetupRecvPeer(peer);
			}
			// Before any SetupRdmaPeers runs (those are ScheduleNow'd below, on every node), so a
			// contributor's connection setup finds this channel's merged FIFOs in place.
			for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
				const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
				if (tb->channelId == i && tb->nRecvPeers > 1)
					chan->AddMergedRecv(tb->recvPeers);
			}
			for (int s = 0; s < chanInfo->nSendPeers; ++s){
				int16_t peer = chanInfo->sendPeerInfo[s].peer;
				if (!IsRdmaPeer(peer)) chan->ConnectSendPeer(peer);
			}
		}
		// RDMA peers must be set up after every node's m_channels above has been
		// constructed (SetupRdmaSendPeer reaches into peerApp->GetChannel(m_id)), which is
		// only guaranteed once every node's own synchronous Bootstrap() has run -- see
		// SetupRdmaPeers for why deferring via ScheduleNow makes this safe across nodes.
		Simulator::ScheduleNow(&CollectivesApplication::SetupRdmaPeers, this);
	}

	void CollectivesApplication::SetupRdmaPeers(){
		for (int i = 0; i < m_algo->nChannels; ++i){
			mscclChannelInfo* chanInfo = &(m_algo->mscclChannels[i]);
			MscclChannel* chan = &m_channels[i];
			for (int s = 0; s < chanInfo->nSendPeers; ++s){
				int16_t peer = chanInfo->sendPeerInfo[s].peer;
				if (UsesUet(peer)) chan->SetupUetSendPeer(peer);
				else if (IsRdmaPeer(peer)) chan->SetupRdmaSendPeer(peer);
			}
		}
		// Multicast threadblocks are not in the channels' send-peer summaries (there is no one
		// peer to file them under), so they are found from the threadblocks themselves.
		for (int16_t bid = 0; bid < m_algo->nBlocks; ++bid){
			const mscclThreadBlock* tb = &m_algo->mscclTBs[bid];
			if (tb->nSendPeers > 1) m_channels[tb->channelId].SetupRdmaGroupSendPeer(bid);
		}
	}

	Time CollectivesApplication::GetTxTime(Ptr<NetDevice> dev, uint32_t bytes){
		DataRateValue drValue;
		if (dev->GetAttributeFailSafe("DataRate", drValue)){
			return drValue.Get().CalculateBytesTxTime(bytes);
		}
		// Some devices (e.g. SwitchedEthernetHostDevice) store DataRate on the
		// channel rather than on the device itself
		Ptr<Channel> ch = dev->GetChannel();
		if (ch && ch->GetAttributeFailSafe("DataRate", drValue)){
			return drValue.Get().CalculateBytesTxTime(bytes);
		}
		return Time(0);
	}

	void CollectivesApplication::QueueFragmentsForDevice(Ptr<NetDevice> dev, std::queue<PendingFragment> frags){
		std::queue<PendingFragment>& fragQueue = m_pendingFragments[dev];
		while (!frags.empty()){
			fragQueue.push(std::move(frags.front()));
			frags.pop();
		}
		// kick off pacing if this device isn't already draining its fragment queue
		if (!m_sendInFlight[dev]){
			m_sendInFlight[dev] = true;
			SendNextFragment(dev);
		}
	}

	void CollectivesApplication::SendNextFragment(Ptr<NetDevice> dev){
		std::queue<PendingFragment>& fragQueue = m_pendingFragments.at(dev);
		if (fragQueue.empty()){
			m_sendInFlight[dev] = false;
			return;
		}
		PendingFragment frag = fragQueue.front();
		fragQueue.pop();

		// capture size before sock->Send, which may let the device add its own header
		uint32_t wireSize = frag.packet->GetSize();

		int result = frag.sock->Send(frag.packet, 0);
		if (result < 0){
			NS_FATAL_ERROR("Node " << GetNode()->GetId()
				<< ": sock->Send() failed (returned " << result << ")"
				<< " wireSize=" << wireSize
				<< " txAvail=" << frag.sock->GetTxAvailable());
		}

		if (!fragQueue.empty()){
			// pad by the same L2 overhead margin used to size fragments in Send(), so our
			// pacing never runs ahead of the device's actual transmission time (which
			// includes link-layer headers we don't account for in wireSize). Otherwise
			// the small per-fragment drift accumulates across the simulation and
			// eventually overflows the device's TX queue.
			Simulator::Schedule(GetTxTime(dev, wireSize + MSCCL_L2_OVERHEAD_BYTES), &CollectivesApplication::SendNextFragment, this, dev);
		} else {
			m_sendInFlight[dev] = false;
		}
	}

	#ifdef FLOW_ID_TEST
	/*
	void CollectivesApplication::SetFlowIdTableForChannel(std::map<std::pair<int, int>, uint32_t>* table, int channel){
		m_channels[channel].SetFlowIdTable(table);
	}
	void CollectivesApplication::SetFlowIdTableForAllChannels(std::map<std::pair<int, int>, uint32_t>* table){
		for (auto cur = m_channels.begin(); cur != m_channels.end(); ++cur){
			cur->second.SetFlowIdTable(table);
		}
	}*/
	void CollectivesApplication::StoreFlowIdTable(std::map<std::pair<int, int>, uint32_t>* table){
		m_flowIds = table;
	}
	#endif

	void* CollectivesApplication::GetBufferPtrRawBytes(uint16_t buf, size_t offset){
		DataBuffer buffer;
		switch (buf){
			case MSCCL_INPUT_BUFFER:
				buffer = m_srcBuf;
				break;
			case MSCCL_OUTPUT_BUFFER:
				buffer = m_dstBuf;
				break;
			case MSCCL_SCRATCH_BUFFER:
				buffer = m_scratchBuf;
				break;
			default:
				NS_FATAL_ERROR("Unrecognized buffer type");
		}
		if (offset > buffer.len * DataType::GetSizeBytes(m_dataType))
			NS_FATAL_ERROR("Invalid offset: buf=" << buf << " offset=" << offset << " bytes, buffer holds "
				<< (buffer.len * DataType::GetSizeBytes(m_dataType)) << " bytes ("
				<< buffer.len << " elems, chunk=" << m_currChunkSize
				<< " elems). The buffer is smaller than the algorithm's declared chunk count.");
		return ((uint8_t*)buffer.dataBuffer) + offset;
	}

	// The kernel also rounds realChunkSize up to a multiple of the threadblock's vector width
	// ((nthreads-WARP_SIZE)*sizeof(uint64_t)/sizeof(T)); that is a GPU load/store alignment
	// concern with no bearing on how many bytes cross the wire, so it is not modeled.
	uint32_t CollectivesApplication::SliceElemsForIter(uint32_t iter) const {
		uint32_t gridOff = iter * m_sliceElems;
		if (gridOff >= m_currChunkSize) return 0;
		return std::min(m_sliceElems, m_currChunkSize - gridOff);
	}

	// The kernel's `for (c = 0; c < count; c += maxAllowedCount)`: a step moving `count` chunks
	// is emitted as this many sub-transfers.
	uint16_t CollectivesApplication::StepPartCount(const mscclTransfer* tran) const {
		uint16_t count = (uint16_t) tran->count;
		if (m_maxAllowedCount == 0 || count <= m_maxAllowedCount) return count == 0 ? 0 : 1;
		return (uint16_t)((count + m_maxAllowedCount - 1) / m_maxAllowedCount);
	}

	// Geometry of sub-transfer `part`, mirroring the kernel body of that loop:
	//   c          = part * maxAllowedCount
	//   thisCount  = min(maxAllowedCount, count - c)
	//   srcOffset  = gridOffset + (t->srcOffset + c) * sizePerMscclChunk
	//   thisNelem  = nelem * thisCount
	// `chunkOff` is the c to add to the step's srcoffset/dstoffset; the caller turns that into a
	// byte address through GetBufferPtr, which already multiplies by the chunk size and adds the
	// slice's gridOffset. Sending thisNelem contiguous elements from there is only equivalent to
	// the union of the per-chunk slices when nelem == the whole chunk -- which is exactly when
	// maxAllowedCount > 1, since anything smaller forces it to 1 and thisCount with it.
	void CollectivesApplication::StepPart(const mscclTransfer* tran, uint32_t iter, uint16_t part,
	                                      uint16_t& chunkOff, uint32_t& nElems) const {
		uint16_t count = (uint16_t) tran->count;
		uint16_t cap = (m_maxAllowedCount == 0) ? count : (uint16_t) m_maxAllowedCount;
		uint16_t c = (uint16_t)(part * cap);
		uint16_t thisCount = (uint16_t) std::min<uint32_t>(cap, count - c);
		chunkOff = c;
		nElems = (uint32_t) thisCount * SliceElemsForIter(iter);
	}

	uint32_t CollectivesApplication::GridByteOffsetForIter(uint32_t iter) const {
		return iter * m_sliceElems * DataType::GetSizeBytes(m_dataType);
	}

	void* CollectivesApplication::GetBufferPtr(uint16_t buf, int16_t offset, uint32_t gridByteOff){
		return GetBufferPtrRawBytes(buf, (size_t) offset * m_currChunkSize * (DataType::GetSizeBytes(m_dataType)) + gridByteOff);
	}

	void CollectivesApplication::DumpBuffer(DataBuffer* buf, std::ostream& log_txt){
		void* data = buf->dataBuffer;
		size_t count = buf->len;
		log_txt << "On Node " << GetNode() << ":\n";
		log_txt << "Dumping " << std::dec << count << " elements\n";
    log_txt << std::hex << std::setfill('0');

    for (size_t i = 0; i < count; ++i) {

        log_txt << "Index " << std::dec << i << " | ";

        switch (m_dataType) {

        case DataType::INT16: {
            const int16_t* ptr = static_cast<const int16_t*>(data);
            int16_t val = ptr[i];
            log_txt << "INT16 | Addr: "
                    << static_cast<const void*>(&ptr[i])
                    << " | Val: " << std::dec << val
                    << " | Hex: 0x"
                    << std::setw(4) << std::hex
                    << static_cast<uint16_t>(val)
                    << "\n";
            break;
        }

        case DataType::INT32: {
            const int32_t* ptr = static_cast<const int32_t*>(data);
            int32_t val = ptr[i];
            log_txt << "INT32 | Addr: "
                    << static_cast<const void*>(&ptr[i])
                    << " | Val: " << std::dec << val
                    << " | Hex: 0x"
                    << std::setw(8) <<std::hex
                    << static_cast<uint32_t>(val)
                    << "\n";
            break;
        }

        case DataType::FLOAT32: {
            const float* ptr = static_cast<const float*>(data);
            float val = ptr[i];

            uint32_t bits;
            std::memcpy(&bits, &val, sizeof(bits));

            log_txt << "FLOAT32 | Addr: "
                    << static_cast<const void*>(&ptr[i])
                    << " | Val: " << std::dec << val
                    << " | Hex: 0x"
                    << std::hex << std::setw(8) << bits
                    << "\n";
            break;
        }

        case DataType::FLOAT64: {
            const double* ptr = static_cast<const double*>(data);
            double val = ptr[i];

            uint64_t bits;
            std::memcpy(&bits, &val, sizeof(bits));

            log_txt << "FLOAT64 | Addr: "
                    << static_cast<const void*>(&ptr[i])
                    << " | Val: " << std::dec << val
                    << " | Hex: 0x"
                    << std::hex << std::setw(16) << bits
                    << "\n";
            break;
        }
        }
    }

    log_txt << "---- End Dump ----\n";
	}


	void CollectivesApplication::StartApplication(){
		InterpretAlgo();
	}

	void CollectivesApplication::StopApplication(){
		// channels cleanup
		for (auto& pair : m_channels){
			pair.second.Close();
		}
		// tb states checks
		std::string why;
		if (!IsComplete(&why))
			NS_FATAL_ERROR("BUG: " << why);
	}

	bool CollectivesApplication::IsComplete(std::string* why) const{
		// A depid naming a threadblock the GPU does not have still gets a TBState (the lookup in
		// TryScheduleNextStep creates it); it reads as a threadblock with no steps, as the zeroed
		// slot of the old fixed-size array did.
		static const mscclThreadBlock noBlock{};
		for (const auto& pair : m_TBStates){
			const mscclThreadBlock* tb = pair.first >= 0 && pair.first < m_algo->nBlocks
				? &m_algo->mscclTBs[pair.first] : &noBlock;
			if (pair.second.busy || pair.second.local_step < tb->nsteps || pair.second.iter + 1 < m_nLoops){
				if (!why) return false;
				// Name the gate too when the tb is parked on one: a gate that never opens drains
				// the event queue and returns a plausible-looking wrong answer otherwise.
				std::ostringstream gateInfo;
				// busy means a transfer was posted and never retired -- the transport stalled
				// under it (e.g. a window that filled with no ack coming), as opposed to the
				// schedule never releasing the step. The two want very different fixes.
				if (pair.second.busy)
					gateInfo << " Busy: a posted transfer never completed, so the transport stalled under it.";
				if (pair.second.local_step < tb->nsteps){
					int16_t netWait = tb->transfers[pair.second.local_step].netWait;
					if (netWait != MSCCL_GATE_NONE){
						gateInfo << " Parked on gate " << netWait << " for iter " << pair.second.iter
							<< " (open=" << (int)m_gateOpen[pair.second.iter][netWait] << ").";
					}
					const mscclTransfer* cur = &tb->transfers[pair.second.local_step];
					if (m_honorRemoteDeps && cur->remoteDepRank != MSCCL_REMOTEDEP_NONE){
						auto got = m_remoteNotifyCount.find(std::make_pair(pair.second.iter, cur->remoteDepRank));
						gateInfo << " Remote gate: needs notification #" << cur->remoteDepOrdinal
							<< " from GPU " << cur->remoteDepRank << " for iter " << pair.second.iter
							<< ", has " << (got == m_remoteNotifyCount.end() ? 0 : got->second) << ".";
					}
				}
				// With SyncBlocks on, one threadblock that cannot finish its iteration hangs
				// every other one at the boundary, so most of these reports would be innocent
				// bystanders. Say which is which.
				if (!m_iterBarrierParked.empty()){
					const bool atBarrier = std::find(m_iterBarrierParked.begin(),
						m_iterBarrierParked.end(), pair.first) != m_iterBarrierParked.end();
					gateInfo << (atBarrier ? " Parked at the SyncBlocks iteration barrier"
					                       : " Did NOT reach the SyncBlocks iteration barrier")
						<< " (" << m_iterBarrierParked.size() << "/" << m_iterBarrierParticipants
						<< " arrived), so look at the threadblocks that never arrived.";
				}
				std::ostringstream msg;
				msg << "TB " << pair.first << " on node " << GetNode()->GetId() << " not finished at application close. Has " << tb->nsteps << " steps, at step " << pair.second.local_step << " of iteration " << pair.second.iter << "/" << m_nLoops << "." << gateInfo.str();
				*why = msg.str();
				return false;
			}
		}
		return true;
	}

} // namespace ns3
