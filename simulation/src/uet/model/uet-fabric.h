#ifndef UET_FABRIC_H
#define UET_FABRIC_H

#include "ns3/uet-network.h"

namespace ns3
{

/**
 * Drives a uet::UetNetwork from ns-3's Simulator.
 *
 * htsim counts picoseconds and ns-3, as configured here, nanoseconds, so htsim's events are run at
 * the first ns-3 tick after they are due: what the collective layer sees is up to 1 ns late, and
 * what it then sends leaves that much later. Inside the fabric timing stays exact.
 */
class UetSimulatorClock : public uet::HostClock
{
  public:
    uint64_t NowPs() const override;
    void ScheduleAtPs(uint64_t ps, std::function<void()> fn) override;
};

} // namespace ns3

#endif /* UET_FABRIC_H */
