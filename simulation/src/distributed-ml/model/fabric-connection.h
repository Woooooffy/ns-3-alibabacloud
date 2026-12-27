#ifndef FABRIC_CONNECTION_H
#define FABRIC_CONNECTION_H

#include "ns3/callback.h"
#include "ns3/data-rate.h"
#include "ns3/ptr.h"
#include "ns3/rdma-driver.h"
#include "ns3/simple-ref-count.h"

#include "msccl.h"

#include <cstdint>

namespace ns3 {

	// One message on a FabricConnection.
	struct FabricMessage{
		uint32_t bytes = 0;           // at least 1: an empty message is never acknowledged
		// Read as each packet is built, so it must stay valid until onSent. Null without the
		// correctness check: the message then has a size and no contents.
		uint8_t* data = nullptr;
		Callback<void> onSent;        // the whole message has been acknowledged
		// The message's last byte has left this node, arrived or not. RDMA only: UET, which never
		// carries NVLink traffic, refuses a message that asks for it.
		Callback<void> onWire;
		uint32_t credits = 0;         // receiver credits it takes, once EnableCredits was called
		// What the schedule asks of the network. A transport that cannot honour these ignores them.
		uint32_t flowId = MSCCL_FLOW_ID_NONE; // the switches' forwarding key
		DataRate rate = DataRate(0);  // 0: as fast as the transport allows
		// A message of the runtime's own (a credit), left out of the report on the schedule's rates.
		bool control = false;
	};

	// The sending end of one persistent, one-way connection between two GPUs over the network: all
	// the collective layer knows of the transport once a connection is set up. Messages are sent in
	// posting order, and the receiver gets their bytes in that order too, through the function its
	// end was given at setup (MscclChannel::OnBytesArrivedFromPeer, or OnCreditBytes for credits).
	class FabricConnection : public SimpleRefCount<FabricConnection>{
		public:
			virtual ~FabricConnection() = default;

			// deferWake: start sending in a separate event at the same instant, not inside this
			// call. Needed when called from a receive callback, where a packet sent at once would
			// overtake the ACK of the one just received. On hardware the GPU's copy comes well after
			// the NIC's ACK.
			virtual void Send(const FabricMessage& msg, bool deferWake = false) = 0;
			// From now on a message starts only once the credits granted cover it and all before it.
			virtual void EnableCredits(uint32_t initial) = 0;
			// May be called from a receive callback: what it releases starts in a separate event.
			virtual void GrantCredits(uint32_t n) = 0;
			virtual void Close() = 0;
	};

	// A FabricConnection over RoCE: one queue pair of this node's RdmaHw.
	class RdmaConnection : public FabricConnection{
		public:
			// `driver` is the driver of the sending node, on which `qp` was created.
			RdmaConnection(Ptr<RdmaDriver> driver, Ptr<RdmaQueuePair> qp);

			void Send(const FabricMessage& msg, bool deferWake) override;
			void EnableCredits(uint32_t initial) override;
			void GrantCredits(uint32_t n) override;
			void Close() override;

		private:
			// Pushing a message or granting a credit only updates the queue pair. If it had gone
			// idle, the NIC must be told to look at it again, or the message would wait for ever.
			void Wake();
			void WakeLater();

			Ptr<RdmaDriver> m_driver;
			Ptr<RdmaQueuePair> m_qp;
	};

} // namespace ns3

#endif /* FABRIC_CONNECTION_H */
