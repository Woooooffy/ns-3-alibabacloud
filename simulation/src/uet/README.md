# `uet`: Ultra Ethernet Transport

This module lets ns-3 code send messages over Ultra Ethernet Transport (UET). The transport and the
switches are not ours: they are the Ultra Ethernet Consortium's own simulator,
[uet-htsim](https://github.com/ultraethernet/uet-htsim), used unmodified as a submodule. The module
adds what a collective runtime needs on top: persistent connections, in-order delivery, payloads,
credits, and a clock shared with ns-3.

**Status:** the module works on its own and is checked against uet-htsim's `htsim_uec` program. The
collective layer (`src/distributed-ml`) does not use it yet.

## Build and check

```bash
git submodule update --init simulation/third_party/uet-htsim
cd simulation
./rebuild.sh            # a new module needs a fresh configure
scratch/uet_check.sh    # ends with ALL PASSED
```

`uet_check.sh` builds `htsim_uec` from the submodule in a temporary directory, so it needs `cmake`
and `python3`. It makes two kinds of check:

| Case | What it checks |
|---|---|
| `incast` | 8 simultaneous flows with heavy trimming. Every flow must finish exactly as in `htsim_uec`, down to the congestion-control counters. |
| `ring`, 1 ps clock | 160 messages, each sent when ns-3 sees the previous one complete. Must also match exactly. |
| `ring`, 1 ns clock | The same at ns-3's normal resolution. The last finish must be within 0.5%. |
| `stress` | Random overlapping messages on 48 connections. Every byte must arrive once, intact and in order, and the credit and in-flight limits must hold. |

The numbers differ between Linux and macOS because the C library's random generator does. That is
why the script compares against a program built on the same machine, not against stored numbers.

## Files

| File | Role |
|---|---|
| [model/uet-network.h](model/uet-network.h) | The interface. Includes nothing of ns-3 or htsim. |
| [model/uet-network.cc](model/uet-network.cc) | The engine. The only file that includes htsim. |
| [model/uet-fabric.h](model/uet-fabric.h), [.cc](model/uet-fabric.cc) | Runs the engine from ns-3's `Simulator`. |
| [CMakeLists.txt](CMakeLists.txt) | Compiles the part of htsim we need, plus the engine, into ns-3's `uet` library. |
| [../../scratch/uet_workloads.h](../../scratch/uet_workloads.h) | The test traffic. `Ring` is the shortest usage example. |
| [../../scratch/uet_check.cc](../../scratch/uet_check.cc), [.sh](../../scratch/uet_check.sh) | The test program, and the comparison with `htsim_uec`. |

Keep htsim's headers inside `uet-network.cc`. They declare global names such as `Packet`, `Queue` and
`Switch`, which collide with ns-3's.

## Using it

```cpp
UetSimulatorClock clock;                // must outlive the network
uet::UetNetwork::Config config;
config.topology = ...;                  // a uet::LeafSpineSpec
uet::UetNetwork net(config, clock);

uet::Connection* c = net.Connect(src, dst, [](const uint8_t* data, uint32_t bytes) {
    // the next bytes of the stream, at the receiver
});
c->Send(bytes, buffer, [] { /* acknowledged, at the sender */ });
Simulator::Run();
```

- **`LeafSpineSpec`** describes a two-tier fabric. `Check()` says why htsim cannot build a given one,
  for example when uplinks and host links run at different speeds.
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

Not modelled: pinning a flow to a path, multicast, and in-network reduction.

## Inside the engine

```
UetNetwork
 └─ Impl                 fabric, NICs, clock sync, queue of notices
     ├─ HtsimState       keeps htsim's random numbers and printing apart from the host program's
     └─ Conn (many)      message queue, credits, in-flight limit
         ├─ UecSrc / UecSink    htsim's sender and receiver
         └─ TrackedPdc          htsim's message layer, plus our hooks
```

- **`Impl`** owns everything. `Configure()` repeats the setup in htsim's `main_uec.cpp`, which has no
  function we could call instead. If the submodule moves, compare the two again and run the check.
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
