#include "fabric-connection.h"

#include "ns3/rdma-hw.h"
#include "ns3/simulator.h"

namespace ns3 {

	RdmaConnection::RdmaConnection(Ptr<RdmaDriver> driver, Ptr<RdmaQueuePair> qp): m_driver(driver), m_qp(qp){}

	void RdmaConnection::Send(const FabricMessage& msg, bool deferWake){
		m_qp->PushMessage(msg.bytes, msg.data, msg.flowId, msg.onSent, Callback<void>(), msg.rate, msg.credits);
		// Diagnostic only: record what the schedule asked for at the moment it is asked
		// for, so a run can report whether its rates were applied, ignored, or (for a
		// message of a single MTU) not expressible at all. See RdmaHw::PaceStats.
		if (!msg.control) m_driver->m_rdma->NotePacedMessage(msg.bytes, msg.rate);
		if (deferWake) WakeLater();
		else Wake();
	}

	void RdmaConnection::EnableCredits(uint32_t initial){
		m_qp->m_creditGated = true;
		m_qp->GrantCredits(initial);
	}

	void RdmaConnection::GrantCredits(uint32_t n){
		m_qp->GrantCredits(n);
		WakeLater();
	}

	void RdmaConnection::Close(){
		m_driver->CloseQueuePair(m_qp);
	}

	void RdmaConnection::Wake(){
		m_driver->m_rdma->TriggerTransmit(m_qp);
	}

	void RdmaConnection::WakeLater(){
		Simulator::ScheduleNow(&RdmaConnection::Wake, Ptr<RdmaConnection>(this));
	}

} // namespace ns3
