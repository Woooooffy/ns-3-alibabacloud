# `uet`: Ultra Ethernet Transport

This module lets ns-3 code send messages over Ultra Ethernet Transport (UET). The transport and the
switches are not ours: they are the Ultra Ethernet Consortium's own simulator,
[uet-htsim](https://github.com/ultraethernet/uet-htsim), a submodule, with three fixes (below). The module
adds what a collective runtime needs on top: persistent connections, in-order delivery, payloads,
credits, and a clock shared with ns-3.

The collective layer (`src/distributed-ml`) runs schedules over it with `--transport=uet`, on networks
of any shape, with one or several planes.

## Build and check

```bash
git submodule update --init simulation/third_party/uet-htsim
cd simulation
./rebuild.sh            # a new module needs a fresh configure
scratch/uet_check.sh    # ends with ALL PASSED
```

`uet_check.sh` builds `htsim_uec` from the submodule in a temporary directory (without an assert that
stops it on several planes, which it otherwise supports, and with our second fix below), so it needs
`cmake` and `python3`. It makes these checks:

| Case | What it checks |
|---|---|
| `incast` | 8 simultaneous flows with heavy trimming. Every flow must finish exactly as in `htsim_uec`, down to the congestion-control counters. |
| `random`, five networks | Four flows from every host to random others, on two and three tiers, one and two planes, with parallel cables and 2:1 oversubscription. Must match exactly. |
| `random`, `nextpod` on `pod` | The 256-GPU pod network as it is wired. `htsim_uec` cannot build it, so this checks only that everything arrives. |
| `ring`, 1 ps clock | 160 messages, each sent when ns-3 sees the previous one complete. Must also match exactly. |
| `ring`, 1 ns clock | The same at ns-3's normal resolution. The last finish must be within 0.5%. |
| `collective` | NCCL's alltoall through the whole collective layer (`mini_2gpu_2nic --transport=uet`). Its 48 network flows must finish exactly as in `htsim_uec`. |
| `fast-to-slow` and seven more, on `mixed`, `mixedleaf` | One to three flows between NICs of 400 and 800 Gbps. They must fill the slowest link on their way to 95%, and a flow alone must lose nothing. |
| `control` | Small messages across a congested link, with and without priority. With it, none may wait behind a queue. |
| `stress` | Random overlapping messages on 48 connections, on a regular, a lopsided, a two-plane and a mixed-speed network. Every byte must arrive once, intact and in order, and the credit and in-flight limits must hold. |

The numbers differ between Linux and macOS because the C library's random generator does. That is
why the script compares against a program built on the same machine, not against stored numbers.

## Running a collective over UET

```bash
./ns3 run "mini_2gpu_2nic --transport=uet --sched=p2p"     # NCCL's alltoall
./ns3 run "mini_2gpu_2nic --transport=uet"                 # our schedule
./ns3 run "mini_2gpu_2nic --transport=uet --netDeps=0"     # ... without its pacing dependences
./ns3 run "rail_optimized_256gpu_dual_plane --transport=uet --netDeps=0 --qlenRows=0"

scratch/sweep_dual_plane_features.py rail_optimized_256gpu_dual_plane --l2ack 1 \
    --configs=p2p,all,uet-p2p,uet,uet-deps --uet-seeds 3 --start 64KB --end 1MB
```

**Comparing with RDMA.** By default the RDMA side has less switch buffer, a larger window and links that
are up to 1.2% too fast. `sweep_dual_plane_features.py --match-uet` evens that out on
`rail_optimized_256gpu_dual_plane` (`--switchBufferMB=38 --connWindowBytes=445284 --exactTiming=1`).
What stays different is the transport: UET sprays, trims and has congestion control; RDMA hashes each
connection onto one path per plane, is lossless (PFC) and has no congestion control. Without PFC
(`ns3::QbbNetDevice::QbbEnabled=false`) it cannot run: it has no retransmission timer, so a lost last
packet stops the connection.

Programs built on `mini_harness.h` have the option, and so do `rail_optimized_256gpu_dual_plane` and
`dual_plane_hetero`. To add it to another one, see `scratch/uet_options.h`.

Only traffic between servers uses UET. GPUs on the same NVSwitch still talk over the ns-3 model, so the
NVLink side is the same for both transports. The network is read off the ns-3 topology, whatever its
shape, and no switch JSON is needed. GPUs that reach it through a shared NIC share that NIC's ports.

On a network of several planes, a GPU has a port on each, and every connection sprays its packets over
all of them, as the UE specification describes (3.6.16.6.1). There is no choice of plane to make, so
`--nicSel` does not apply.

| Part of a run | Over UET |
|---|---|
| Order of steps, data dependences, `--netDeps`, `--remoteDeps` | Apply |
| `--sendCredits`, `--maxMsgsInFlight`, `--sendOverheadNs`, pipelining, fused steps | Apply. A credit is a 64-byte message on a connection of its own, which switches forward ahead of data (`--creditHighPrio=0`: with it) |
| Flow ids, NIC pins, rates in the schedule | Ignored: UET sprays packets and paces itself |
| Switch multicast, in-switch reduction | The run stops with an error |
| Switch queue, PFC and port traces, and the network side of `--nicBwInterval` | Empty. The report prints UET's own counters, and `--uetLog=1` keeps htsim's log |

The run also stops, saying why, if NICs differ in their number of ports, if the ports of one NIC
differ in speed, if a GPU reaches its NIC over a link slower than the NIC's ports (`testbed_3node`), or
if the schedule joins two GPUs that have no path between them on every plane. It only warns where paths of equal length differ in
speed or delay: UET's congestion control is designed for equal ones.

The result depends on the random choice of paths. At 1 MB per GPU, the seed alone moves it by as
much as 25%, so compare medians over several `--uetSeed` values, never single runs.

## Files

| File | Role |
|---|---|
| [model/uet-network.h](model/uet-network.h) | The interface. Includes nothing of ns-3 or htsim. |
| [model/uet-network.cc](model/uet-network.cc) | The engine: connections, credits, in-order release, the clock. |
| [model/htsim-fabric.h](model/htsim-fabric.h), [.cc](model/htsim-fabric.cc) | The network: switches, queues and links, built from htsim's own parts. |
| [model/uet-fabric.h](model/uet-fabric.h), [.cc](model/uet-fabric.cc) | Runs the engine from ns-3's `Simulator`. |
| [CMakeLists.txt](CMakeLists.txt) | Compiles the part of htsim we need, plus the engine, into ns-3's `uet` library. |
| [../../scratch/uet_workloads.h](../../scratch/uet_workloads.h) | The test traffic. `Ring` is the shortest usage example. |
| [../../scratch/uet_check.cc](../../scratch/uet_check.cc), [.sh](../../scratch/uet_check.sh) | The test program, and the comparison with `htsim_uec`. |

Keep htsim's headers inside `uet-network.cc` and `htsim-fabric.*`. They declare global names such as
`Packet`, `Queue` and `Switch`, which collide with ns-3's.

The collective layer's side is in [../distributed-ml/model](../distributed-ml/model): `uet-transport`
reads the fabric and opens connections, `fabric-connection` is the interface RDMA and UET share, and
`MscclChannel::SetupUetSendPeer` in `collectives.cc` joins the two.

## Using it

```cpp
UetSimulatorClock clock;                // must outlive the network
uet::UetNetwork::Config config;
config.fabric = ...;                    // a uet::FabricSpec
uet::UetNetwork net(config, clock);

uet::Connection* c = net.Connect(src, dst, [](const uint8_t* data, uint32_t bytes) {
    // the next bytes of the stream, at the receiver
});
c->Send(bytes, buffer, [] { /* acknowledged, at the sender */ });
Simulator::Run();
```

- **`FabricSpec`** lists hosts (NICs), switches and cables. `Check()` says why a network cannot be
  simulated.
- **`Connection`** is one-way and lives as long as the network. `Send` may be called at any time,
  including from a callback. The buffer is read as each packet first leaves the NIC and must stay
  valid until then.
- **`SetMaxMessagesInFlight`** and **`EnableCredits`/`GrantCredits`** hold messages back at the sender.
  Both are off by default.
- **`GetStats()`** returns packet, retransmit, NACK and ECN totals over all connections.

Only one `UetNetwork` can be created per process, because htsim keeps its state in static variables.

## What is modelled

- **Unordered reliable delivery (RUD).** Packets are sprayed over many paths, placed in any order and
  selectively retransmitted.
- **In-order release above the transport.** A collective library numbers its messages and consumes
  them in posting order (UE specification 1.1, section 3.4.10.1). So arrived bytes and completions are
  released in posting order, per connection. The packet has already been accepted and acknowledged by
  then, so nothing inside the network changes.
- **Sender-based congestion control (NSCC) only**, like `htsim_uec -sender_cc_only`. Without that
  option, `htsim_uec` also turns on receiver-based control on oversubscribed fabrics.
- **`htsim_uec`'s defaults** for everything else: 4150-byte packets, 64 paths, trimming, and queues of
  one bandwidth-delay product.

- **Several planes** the way `htsim_uec` sets them up. Its congestion window is sized for one port, at
  1.5 times the bandwidth-delay product, so a connection that is alone on two ports fills only about
  70% of them. A GPU with many connections at once is not limited by this.

Not modelled: pinning a flow to a path, multicast, and in-network reduction.

### NICs of different speeds

NICs may differ in speed, such as 400 Gbps hosts next to 800 Gbps ones. The ports of one NIC may not.
The UE specification allows this and says how to set up NSCC for it (1.1, 3.6.13.3), but calls equal
speeds the typical case, and `htsim_uec` has one speed for all. So there is nothing to compare these
results with.

| Setting | Follows |
|---|---|
| Window and gains of a connection | The slower of its two NICs: `BDP = min(sender.linkspeed, receiver.linkspeed) * config_base_rtt` |
| The same once a shorter round trip is measured | Still the slower NIC. Table 3-98 calls `max_wnd` "the scaled version of MaxWnd based on measured RTT"; the pseudocode of `update_base_rtt` has the sender's speed, which is the same only where speeds are equal |
| Queue and ECN thresholds of a switch port | The port's own speed, at most the fastest NIC's. The specification sizes them per pair of NICs (3.6.17), and a port can serve several kinds of pair, so this is our choice |
| Base round trip and target delay | One value for the network to start with, as the specification has it |
| Retransmission timeout | One value for the network, htsim's own |

### The fixes

`src/uet/CMakeLists.txt` compiles a copy of htsim's `uec.cpp` with three fixes, and leaves the submodule
alone. None changes a run that worked before, except that the second drops wrong round-trip samples. If
the submodule moves and a line they replace is gone, configuring stops.

1. When a packet times out, `UecSrc::rtxTimerExpired` queues it for retransmission, which may send it at
   once, and then asks the NIC for a port to send it on. With one port the NIC is busy by then. With
   several it can offer an idle one, and the original code aborts because nothing is queued any more.
2. `UecSrc::processNack` took a round-trip time from a NACK even if its packet had been sent more than
   once, which could bring the base round trip down to 0. Now only a packet sent once counts.
3. Window and gains follow the slower NIC of each connection, as above. Where all NICs are alike, every
   number is the same as before.

## Inside the engine

```
UetNetwork
 └─ Impl                 NICs, clock sync, queue of notices
     ├─ HtsimFabric      the network: one queue and one pipe per cable direction
     │   └─ GraphSwitch (many)    next hops on shortest paths, picked by htsim's hash
     ├─ HtsimState       keeps htsim's random numbers and printing apart from the host program's
     └─ Conn (many)      message queue, credits, in-flight limit
         ├─ UecSrc / UecSink    htsim's sender and receiver
         └─ TrackedPdc          htsim's message layer, plus our hooks
```

- **`Impl`** owns everything. `Configure()` repeats the setup in htsim's `main_uec.cpp`, which has no
  function we could call instead. If the submodule moves, compare the two again and run the check.
- **`HtsimFabric`** stands in for htsim's `FatTreeTopology`, which builds only symmetric fat trees. UET
  itself knows nothing of the topology: it meets the network through path numbers on packets, ECN
  marks, trimmed packets, delay, and the round-trip time it is set up with. `HtsimFabric` provides
  these as `FatTreeTopology` does, down to the order of the random draws, so that results on a fat
  tree are identical. Two choices are its own, as htsim has no rule: a link slower than the hosts'
  gets a proportionally smaller queue, like htsim's degraded links, and the round-trip time is that of
  the longest shortest path.
- **`Conn`** implements `Connection`. Its messages sit in one queue, oldest first: acknowledged, then
  handed to htsim, then waiting for credits or the in-flight limit.
- **`TrackedPdc`** subclasses htsim's message layer (`UecPdcSes`) and overrides the two virtual
  functions that see a packet leave and arrive. It holds early packets until the gap before them fills.
- **`Notice`** is a queued "bytes arrived" or "message completed", waiting to be delivered.
- **`PendingSourcesAccess`** reads htsim's private event list, because htsim can run its next event but
  not say when it is due. It is the only place that bypasses htsim's public interface.

### Two simulators, one clock

ns-3 is in charge. The engine keeps one ns-3 event armed for the time of htsim's next event. When it
fires, the engine runs every htsim event that is due, waits until htsim is idle, and then runs the
callbacks. Neither simulator calls into the other from inside an event.

ns-3 runs at 1 ns here and htsim at 1 ps, so a callback can be up to 1 ns late. Timing inside the
fabric stays exact.

### Life of one message

1. `Conn::Send` queues the message. `Conn::Start` brings htsim up to the present and hands the message
   over once the credits and in-flight limit allow.
2. `Impl::Arm` asks ns-3 to wake the engine at htsim's next event.
3. `Impl::Wake` calls `CatchUp`, which runs every htsim event that is due.
4. `TrackedPdc::getNextPacket` runs as each new packet leaves, and copies its payload.
5. `TrackedPdc::addRecvd` runs as each packet arrives, and queues a notice for any bytes now in order.
6. `Conn::OnAcked` queues a completion once the message and all earlier ones are acknowledged.
7. With htsim idle, `Wake` delivers the notices to the callbacks.
