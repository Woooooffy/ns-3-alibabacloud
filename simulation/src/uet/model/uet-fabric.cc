#include "uet-fabric.h"

#include "ns3/nstime.h"
#include "ns3/simulator.h"

#include <utility>

namespace ns3
{

uint64_t
UetSimulatorClock::NowPs() const
{
    return static_cast<uint64_t>(Simulator::Now().GetPicoSeconds());
}

void
UetSimulatorClock::ScheduleAtPs(uint64_t ps, std::function<void()> fn)
{
    Time due = PicoSeconds(ps);
    if (static_cast<uint64_t>(due.GetPicoSeconds()) < ps)
    {
        due += TimeStep(1); // PicoSeconds() rounded down to the simulator's resolution
    }
    Simulator::Schedule(due - Simulator::Now(), [fn = std::move(fn)]() { fn(); });
}

} // namespace ns3
