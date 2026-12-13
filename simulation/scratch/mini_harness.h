// Shared harness for the three mini_* benchmark scratches (mini_1gpu_1nic, mini_2gpu_1nic,
// mini_2gpu_2nic). Everything here is the part of dual_plane_hetero.cc /
// rail_optimized_256gpu_dual_plane.cc that has nothing to do with the topology: the command
// line, the RdmaHw defaults, the algorithm/switch-JSON parse, the app install, the
// congestion and per-NIC traces, and the end-of-run report. The three scratches differ only
// in their node/link list (generated from the DSL) and in which schedule they name, so
// copying ~450 lines of identical harness three times would only invite the copies to drift.
//
// This is a header, not a module: ns3's scratch CMakeLists globs *.cc and builds one target
// per file, so a .h here is picked up by whoever includes it and by nothing else. Each
// target therefore gets exactly one copy of the statics below -- no ODR problem, and no
// `inline` gymnastics needed.
//
// Usage from a scratch (see mini_1gpu_1nic.cc):
//     mini::Options opt = mini::Options::For("mini_1g1n", 4);
//     CommandLine cmd; opt.AddTo(cmd); cmd.Parse(argc, argv); opt.Validate();
//     ... build gpunodes / regswtches / nvswtches ...   (QcnEnabled default first)
//     opt.SetRdmaDefaults();
//     RdmaFabricHelper().Build(gpunodes, regswtches, nvswtches);
//     return mini::Run(opt, gpunodes, regswtches, nvswtches);

#ifndef MINI_HARNESS_H
#define MINI_HARNESS_H

#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/internet-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/distributed-ml-module.h"
// explicit rather than relying on the module umbrellas: the per-NIC bandwidth trace reads
// RdmaHw::tx_bytes directly and resolves each link's far end through QbbChannel
#include "ns3/rdma-driver.h"
#include "ns3/rdma-hw.h"
#include "ns3/qbb-channel.h"
#include "ns3/nvswitch-node.h"
#include "ns3/custom-header.h"

#include <sys/stat.h>
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <tuple>
#include <algorithm>
#include <utility>

namespace mini {

using namespace ns3;

// ---- event-driven congestion monitoring ----------------------------------------------
// These are TracedCallbacks fired synchronously from inside existing packet events on the
// switch egress ports (QbbNetDevice's QbbEnqueue/QbbDequeue/QbbDrop/QbbPfc trace sources).
// Because they run as a side effect of events already in the queue, they schedule NOTHING
// of their own -- the simulator's event list, its natural termination, and Simulator::Now()
// (hence the reported algorithm latency/bandwidth) are all completely unaffected.

// running per-(switch id, port ifIndex, priority queue) egress occupancy in bytes,
// reconstructed from enqueue/dequeue deltas so each row carries the exact post-event depth.
static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, int64_t> g_qBytes;

// High-water mark of the same occupancy, kept per port unconditionally. It costs one compare
// per packet and is what makes the peak queue readable without the full per-packet trace: at
// the top of an input sweep the row-by-row CSV runs to many GB, so --qlenRows=0 turns the
// rows off and leaves only this summary.
static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, int64_t> g_qMax;
static bool g_qlenRows = true;

// Per-port egress accounting, keyed (switch id, port ifIndex), fed from the same dequeue hook.
// SwitchNode::m_txBytes already counts bytes per port, but it lumps ACK/NACK/CNP/PFC in with
// the RDMA data, and it's the data split across a leaf's uplinks that says whether ECMP or the
// flow-id rules balanced the load. first/last are the dequeue times of the port's first and
// last data packet, which gives each port its own busy window and gives the run an end time
// independent of the NIC sampler's interval-rounded Simulator::Now().
struct PortStat {
    uint64_t dataBytes = 0;
    uint64_t ctrlBytes = 0;
    uint64_t dataPkts = 0;
    int64_t firstNs = -1;
    int64_t lastNs = -1;
};
static std::map<std::pair<uint32_t, uint32_t>, PortStat> g_portStats;

// What each switch port is attached to. Filled once when the traces are connected.
struct PortInfo {
    uint32_t peerId;
    bool peerIsSwitch;
    uint64_t rateBps;
};
static std::map<std::pair<uint32_t, uint32_t>, PortInfo> g_portInfo;

// QbbEnqueue: fires just before a packet is pushed onto egress queue `qIndex`.
static void OnSwitchEnqueue(FILE* out, uint32_t swId, uint32_t port, Ptr<const Packet> p, uint32_t qIndex) {
    const auto key = std::make_tuple(swId, port, qIndex);
    int64_t& depth = g_qBytes[key];
    depth += p->GetSize();
    int64_t& peak = g_qMax[key];
    if (depth > peak) peak = depth;
    if (g_qlenRows)
        fprintf(out, "%ld,%u,%u,%u,%ld,enq\n", Simulator::Now().GetNanoSeconds(), swId, port, qIndex, depth);
}

// QbbDequeue: fires as a packet leaves egress queue `qIndex` onto the wire.
static void OnSwitchDequeue(FILE* out, uint32_t swId, uint32_t port, Ptr<const Packet> p, uint32_t qIndex) {
    int64_t& depth = g_qBytes[std::make_tuple(swId, port, qIndex)];
    depth -= p->GetSize();
    if (depth < 0) depth = 0; // guard against control pkts (e.g. PFC) not counted on enqueue
    const int64_t now = Simulator::Now().GetNanoSeconds();
    PortStat& ps = g_portStats[std::make_pair(swId, port)];
    // Split by protocol, not queue: the queue index does not identify data. ACK/NACK ride
    // queue 0 alongside PFC/QCN under SwitchNode::AckHighPrio (on by default), and with it
    // off they share the data queue of their priority group. RDMA data is UDP.
    CustomHeader ch(CustomHeader::L2_Header | CustomHeader::L3_Header);
    p->PeekHeader(ch);
    if (ch.l3Prot != 0x11) {
        ps.ctrlBytes += p->GetSize();
    } else {
        ps.dataBytes += p->GetSize();
        ++ps.dataPkts;
        if (ps.firstNs < 0) ps.firstNs = now;
        ps.lastNs = now;
    }
    if (g_qlenRows)
        fprintf(out, "%ld,%u,%u,%u,%ld,deq\n", Simulator::Now().GetNanoSeconds(), swId, port, qIndex, depth);
}

// QbbDrop: fires when admission control / buffer overflow discards a packet.
static void OnSwitchDrop(FILE* out, uint32_t swId, uint32_t port, Ptr<const Packet> p, uint32_t qIndex) {
    fprintf(out, "%ld,%u,%u,%u,%u,drop\n", Simulator::Now().GetNanoSeconds(), swId, port, qIndex, p->GetSize());
}

// QbbPfc: fires on the port that RECEIVES a PFC frame (QbbNetDevice::Receive, l3Prot 0xFE),
// so type 1 = this port was PAUSED by the far end -- i.e. the *neighbour's* ingress is
// congested and this port's transmit is being throttled. type 0 = RESUME. Note the direction:
// "gpu fabric NIC pause" means the leaf paused the GPU, throttling host injection; it does
// NOT mean the GPU sent a pause. q_id and bytes are left blank so PFC rows share the drop
// event schema.
static void OnSwitchPfc(FILE* out, uint32_t swId, uint32_t port, uint32_t type) {
    fprintf(out, "%ld,%u,%u,,,%s\n", Simulator::Now().GetNanoSeconds(), swId, port, type == 1 ? "pause" : "resume");
}

// ---- per-NIC host bandwidth sampling ------------------------------------------------------
// RdmaHw::tx_bytes is a running per-port byte counter fed from QbbNetDevice's transmit path
// (RdmaHw::Setup wires m_rdmaUpdateTxBytes), so sampling it periodically costs the simulation
// nothing and gives each GPU NIC's utilization as a function of time.
//
// On these three topologies it is the measurement that separates the variants. mini_2gpu_1nic
// funnels two GPUs through one host port and mini_2gpu_2nic gives each GPU its own; an
// aggregate byte count cannot tell "the funnel was saturated" from "both ports were busy and
// the limit was in the fabric", and only a time-resolved trace can.
struct NicProbe {
    Ptr<RdmaHw> hw;
    uint32_t nodeId;
    uint32_t port;
    const char* kind;   // "nvlink" (peer is an NVSwitch or a peer GPU) or "fabric" (a leaf)
    uint64_t lastBytes;
};

static void SampleNicBw(FILE* out, std::vector<NicProbe>* probes, Time interval) {
    const int64_t now = Simulator::Now().GetNanoSeconds();
    const double secs = interval.GetSeconds();
    for (NicProbe& p : *probes) {
        uint64_t cur = p.hw->tx_bytes[p.port];
        uint64_t delta = cur - p.lastBytes;
        p.lastBytes = cur;
        // Idle NICs are emitted too, with delta 0. An omitted row would be indistinguishable
        // from a sample that never ran, and idleness is the whole point of this trace.
        fprintf(out, "%ld,%u,%u,%s,%llu,%.4f\n", now, p.nodeId, p.port, p.kind,
                (unsigned long long) delta, delta * 8.0 / secs / 1e9);
    }
    // Guard against keeping the simulation alive forever: a self-rescheduling event is always
    // pending, so Run() would never see an empty queue and never return. IsFinished() is true
    // exactly when nothing else remains -- this event has already been popped -- which in a
    // discrete-event simulator means the run really is over.
    if (!Simulator::IsFinished()) {
        Simulator::Schedule(interval, &SampleNicBw, out, probes, interval);
    }
}

// ---- options -----------------------------------------------------------------------------

struct Options {
    // Set by the scratch, not by the command line: which schedule family this topology's
    // inputs are named after, e.g. "mini_1g1n" -> xml_input/mini_1g1n_<coll>.xml and
    // json_input/mini_1g1n_<coll>.json.
    std::string stem;
    // GPUs in the topology, used only in the banner and to size the default log label.
    uint32_t ranks = 0;

    uint64_t inputBytes = (1ull << 20);
    // label distinguishes output files between runs, e.g. --label=with_rate vs --label=no_rate
    std::string label;
    // Collective to run: allgather | alltoall. Spelled the same way as in the big scratches
    // (and as sweep_dual_plane_features.py passes it) so the sweep driver needs no special
    // case, even though the TE-CCL files themselves are named with the short suffix that
    // CollSuffix() maps this to.
    std::string coll = "alltoall";
    int root = 0;            // --coll=reduce only
    // `rate` picks the rate-annotated schedule vs a "_no_rate" ablation of the same solve.
    bool rate = true;
    // Make the per-flow XML "rate" a true target (accumulating token-bucket shaper) rather
    // than just an upper bound, so a flow paced below line rate actually runs at its rate.
    bool rateTargeting = true;
    // Honor the XML netdepid/netdeps wire-ordering dependences. These are what pace a
    // time-indexed (TE-CCL) solve; off releases every buffer-ready send at once. Safe to
    // ablate -- buffer readiness is still enforced by depid/deps.
    bool netDeps = true;
    // Honor the XML remote pacing gates (remotedep/remotedeps on a send, remotenotify on the
    // remote recv that releases it). Independent of netDeps; only 2B and 2C carry any today.
    bool remoteDeps = true;
    // Network-side only: put the schedule's flow id on the wire and install the per-flow
    // forwarding table from the JSON, so switches route by it instead of hashing ECMP. When
    // false the header is not merely ignored, it is never added, so neither arm carries its 4
    // bytes per packet. On these topologies this is the load-bearing knob: the 2:1 leaf taper
    // exists precisely so that spreading a leaf's traffic over BOTH spines is necessary, and
    // ECMP hashing has no reason to split it the way the solve did.
    bool flowId = true;
    // How each connection picks its NIC, independent of --flowId:
    //   schedule -> the NIC the switch JSON dictates (one qp per connection, pinned)
    //   merged   -> NCCL_IB_MERGE_NICS: one qp per NIC, every message split across them
    //   rr       -> one qp per connection, NICs handed out round-robin
    // Note that "schedule" can only bind where a GPU is multi-homed onto the fabric, which of
    // these three is mini_2gpu_2nic alone -- and even there both of a host's NICs reach the
    // same leaf, so all three settings pick an equivalent port. On mini_2gpu_1nic the GPUs do
    // not touch the fabric at all (the one NIC hangs off the root complex), so the JSON's
    // ingress-hop lookup finds nothing and ParseSwitchJson reports 0 connections pinned. That
    // is expected here, not a failure: there is no NIC choice to make.
    std::string nicSel = "schedule";
    // Overrides the derived XML filename (not the path) so an alternative schedule for the
    // same collective can be run without touching the scratch. Empty = derive from stem/coll.
    std::string xmlName = "";
    // A schedule VARIANT of the same topology and collective: solved differently, but against
    // the same fabric, so it is selected by suffixing both input stems rather than by naming
    // files. `--sched=milp` reads xml_input/<stem>_<coll>_milp[_no_rate].xml alongside
    // json_input/<stem>_<coll>_milp.json. Empty = the topology's own default solve.
    //
    // This is what makes a "baseline baseline" possible: the mini_1g1n milp solve fixes
    // strictly one chunk per (src, dst) GPU pair, so it takes exactly one path per pair and
    // makes no multipath decision at all. Run it with every dynamism knob off
    // (--rate=0 --netDeps=0 --flowId=0 --nicSel=merged) and what is left is direct,
    // ECMP-forwarded, unpaced point-to-point traffic -- the floor the ablations are measured
    // against. Note the variant may carry a different nchunksperloop than the default solve
    // (4 vs 8 on mini_1g1n); --inputBytes is a rank's whole input either way, so the bytes
    // per GPU pair -- and hence the comparison -- are unchanged.
    std::string sched = "";
    // A PARTIAL-PARTICIPATION scenario solved against this same topology: the fabric and the
    // scratch are unchanged, but only a subset of the GPUs carries a slice of the collective.
    // `--scenario=2B` inserts the tag between the stem and the collective, so it reads
    // xml_input/<stem>_2B_<coll>[_no_rate].xml and json_input/<stem>_2B_<coll>.json, and it
    // composes with --sched (`--scenario=2B --sched=milp` -> <stem>_2B_<coll>_milp.*).
    //
    // The subsets are picked so the number of flows a leaf must spread over its two
    // equal-cost uplinks is ODD, which makes ECMP's best possible split ceil(K/2):floor(K/2)
    // -- lopsided no matter how good the hash is. That is the baseline the multipath solve is
    // measured against, and it is why the default (lp) solve splits a pair's chunk over
    // several channels while the `milp` variant deliberately keeps one chunk per pair.
    //
    // Which GPUs participate is NOT configured here: it is whichever <gpu> elements of the
    // chosen XML carry threadblocks. This flag only selects the file.
    std::string scenario = "";
    // Period of the per-NIC bandwidth trace, in ns. 0 disables it and costs nothing.
    uint32_t nicBwIntervalNs = 0;
    // The per-packet queue trace is exact but grows with the traffic: one row per enqueue and
    // one per dequeue at every hop. 0 leaves only switch_qlen_max_<label>.csv (the per-port
    // high-water marks, which are tracked either way).
    bool qlenRows = true;
    std::string checkLog = "minimal"; // silent | minimal | verbose
    uint32_t maxMismatches = 10;
    // Run the collective tester. Cheap at these sizes -- 4 or 8 ranks -- which is the point of
    // having mini topologies at all, so unlike the big scratches it defaults ON here.
    bool correctness = true;
    // Algorithm pipelining granularity (the MSCCL kernel's gridOffset loop); 0 disables it.
    // Compared against the size of ONE chunk (inputBytes / nchunksperloop), so at small
    // --inputBytes any sane value leaves the gridOffset and maxAllowedCount loops inert.
    uint32_t protoChunkBytes = 0;
    // Barrier every threadblock at the gridOffset loop boundary (CollectivesApplication's
    // SyncBlocks), so no threadblock starts iteration k+1 until all have finished k. Inert
    // unless --protoChunkBytes puts a chunk over the pipelining threshold. Off by default:
    // the kernel has no such barrier, so this measures what the unsynchronized replay costs
    // a time-indexed schedule's phase rather than modelling the hardware.
    bool syncBlocks = false;
    // Slices a fused receive-and-send step (rcs) forwards each sub-transfer in, each sent once it
    // has wholly landed (CollectivesApplication's FusedSendSlices). 2 is the MSCCL kernel's
    // recvCopySend; 1 is store-and-forward, the same as an r step followed by an s step.
    uint32_t fusedSlices = 2;
    // Transport pipelining depth (NCCL_STEPS analogue): how many messages a qp may have in
    // flight before waiting for a completion. It binds only when --l2Ack is nonzero: with acks
    // off the sender self-acknowledges at send completion and messages retire without a round
    // trip, so no depth of in-flight messages is ever reached.
    uint32_t maxMsgsInFlight = 8;
    // Acknowledgement mode for RdmaHw::L2AckInterval: 0 is no-ack, where the sender infers
    // completion from its own send completion and nothing waits a round trip; nonzero turns
    // acks on. Not a cosmetic knob: it changes the transport under every other setting here,
    // so runs that differ in it are not comparable with each other.
    uint32_t l2AckInterval = 1;
    // Mid-message ack coalescing, in packets (RdmaHw::AckEveryNPackets). Packets closing a
    // message are always acknowledged regardless; the counter exists only to keep the sender's
    // unacknowledged bytes inside its BDP window, since snd_una advances on acks and
    // RdmaQueuePair::IsWinBound gates on snd_nxt - snd_una.
    //
    // It no longer has to be sized around that window: RdmaFabricHelper builds each window as
    // BDP + N*MTU, covering the up-to-(N-1)-packet lag of a coalesced ack, and the sender sets
    // AckReq on the packet that fills its window, so no N can deadlock. What N still sets is the
    // reverse-path ack load. (Against a bare-BDP window, N=8 capped a lone qp at ~55% of a
    // 50 Gbps tapered uplink, and N >= window/MTU deadlocked mid-message.)
    uint32_t ackEveryNPkts = 8;
    // RdmaHw's packet size. Set by the scratch, not by the command line, to the device MTU its
    // generated links carry (the .topo's `rdma Mtu=`): RdmaHw::GetNxtPacket caps a packet's
    // payload at this value whatever the device MTU is, so the two must agree. The mini
    // topologies are 4096 throughout, and so is the testbed (its InfiniBand MTU). It is a
    // field rather than a constant so that a topology with another MTU stays consistent.
    uint32_t mtu = 4096;
    // Per-message send overhead in ns (CollectivesApplication's SendOverhead): each message
    // reaches its qp this long after its send is posted. 0 for the mini topologies. A negative
    // value means "let the scratch derive it", and the scratch must resolve it before Run (see
    // testbed_3node.cc, which moves the host-staging latency off the GPU-host links into it).
    int64_t sendOverheadNs = 0;
    // Per-path send overhead, replacing sendOverheadNs for unicast messages: n x n, row-major,
    // [src * n + dst] in ns, where n is the GPU count and src/dst are GPU node ids (= ranks in
    // these programs). Empty (the default) leaves sendOverheadNs in force. Set by a scratch whose
    // measured per-transfer latency depends on the path (syccl_a100_32gpu.cc), never from the
    // command line.
    std::vector<int64_t> sendOverheadByPeerNs;
    std::string sendOverheadNote;   // one line describing the table, for the run's log
    // Receiver credits per connection lane (CollectivesApplication's SendCredits): the MSCCL
    // kernel's FIFO holds 2 ops. How long after the receiver consumes an op it posts the credit
    // over RDMA (CreditPostDelay; the 64-byte message's trip back is simulated), and how long a
    // direct link's credit takes (P2pCreditDelay). 0 credits leaves only the ack-freed
    // MaxMsgsInFlight window, the model before credits.
    uint32_t sendCredits = 2;
    int64_t creditPostNs = 0;
    int64_t p2pCreditNs = 0;
    // Switches forward credits ahead of data, over RDMA and UET alike (CollectivesApplication's
    // CreditHighPrio). 0 is the model before 2026-12-14: credits in the data's class.
    bool creditHighPrio = true;
    // Reliability of switch-multicast connections (schedules with <tb send="a,b,...">); inert
    // otherwise. agg: every receiver acks, the sender advances on the slowest one. ud: no acks
    // on the multicast connection (unicast keeps them), loss unrecoverable. --l2Ack=0 removes
    // acks everywhere, which makes the two identical -- that is the third, all-lossless point.
    std::string mcast = "agg";
    // What carries traffic between servers. rdma: the ns-3 RoCE model. uet: Ultra Ethernet, simulated
    // by uet-htsim on the same topology (src/uet/README.md); NVLink stays in ns-3. UET sprays packets
    // over every path and paces them itself, so the schedule's flow ids, NIC choices and rates do not
    // apply, and --l2Ack, --ackEveryNPkts and --rateTargeting act on NVLink traffic only. What still
    // applies: the schedule's order and dependences (--netDeps, --remoteDeps), --sendCredits,
    // --maxMsgsInFlight and the pipelining options.
    std::string transport = "rdma";
    uint32_t uetSeed = 13;  // of UET's packet spraying
    bool uetLog = false;    // keep htsim's own log in logs/uet_htsim_<label>.log
    // Debug: drop one copy of the multicast packet with this flow id and sequence number (byte
    // offset on its qp), once, on the last branch of the first switch that copies it. Exercises
    // NAK gating under agg and the loss report under ud. 4294967295 = off.
    uint32_t dbgDropMcastFlow = 0xFFFFFFFFu;
    uint64_t dbgDropMcastSeq = 0;

    static Options For(const std::string& stem, uint32_t ranks) {
        Options o;
        o.stem = stem;
        o.ranks = ranks;
        o.label = stem;
        return o;
    }

    void AddTo(CommandLine& cmd) {
        cmd.AddValue("inputBytes", "Total input size in bytes (one rank's whole input)", inputBytes);
        cmd.AddValue("label", "Suffix for the congestion-monitor output CSVs", label);
        cmd.AddValue("coll", "Collective to run: allgather | alltoall | reduce_scatter | reduce", coll);
        cmd.AddValue("root", "Root rank of --coll=reduce", root);
        cmd.AddValue("rate", "Use the rate-annotated XML (false = the _no_rate ablation)", rate);
        cmd.AddValue("rateTargeting", "Treat per-flow XML rates as targets, not just caps", rateTargeting);
        cmd.AddValue("flowId", "Network only: carry msccl flow ids and install per-flow switch forwarding from the JSON (does not affect NIC selection)", flowId);
        cmd.AddValue("xml", "XML schedule filename inside scratch/xml_input, overriding the one derived from --coll/--rate (empty = derive)", xmlName);
        cmd.AddValue("sched", "Schedule variant suffix applied to BOTH input stems, e.g. milp -> <stem>_<coll>_milp[_no_rate].xml and <stem>_<coll>_milp.json (empty = the topology's default solve)", sched);
        cmd.AddValue("scenario", "Partial-participation scenario tag inserted before the collective in BOTH input stems, e.g. 2B -> <stem>_2B_<coll>[_milp][_no_rate].xml and <stem>_2B_<coll>[_milp].json (empty = the whole-topology solve)", scenario);
        cmd.AddValue("nicSel", "NIC selection: schedule (switch JSON pins the NIC) | merged (NCCL-style merged NIC, one qp per NIC) | rr (one qp per connection, round-robin NICs)", nicSel);
        cmd.AddValue("netDeps", "Honor the XML netdepid/netdeps network dependences and the p-suffixed epoch-pacing depids (false = release every buffer-ready send immediately)", netDeps);
        cmd.AddValue("remoteDeps", "Honor the XML remotedep/remotenotify cross-GPU pacing gates, independently of netDeps (false = no notification is sent or waited on)", remoteDeps);
        cmd.AddValue("qlenRows", "Write the per-packet switch queue trace (0 = only the per-port peak summary)", qlenRows);
        cmd.AddValue("nicBwInterval", "Sample every GPU NIC's transmitted bytes this often, in ns (0 = off)", nicBwIntervalNs);
        cmd.AddValue("checkLog", "Correctness-check logging: silent | minimal | verbose", checkLog);
        cmd.AddValue("maxMismatches", "Mismatch lines to print before giving up (minimal mode)", maxMismatches);
        cmd.AddValue("correctness", "Run the collective correctness check (cheap at these sizes, so on by default)", correctness);
        cmd.AddValue("protoChunkBytes", "Pipelining granularity in bytes; 0 disables pipelining", protoChunkBytes);
        cmd.AddValue("sendOverheadNs", "Per-message send overhead in ns: each message reaches the NIC this long after its send is posted (concurrently for messages posted together; ACKs never pay it). Negative = the scratch's derived value, where it has one", sendOverheadNs);
        cmd.AddValue("sendCredits", "Ops a connection lane may have outstanding until its receiver consumes them (MSCCL's FIFO: 2); 0 = no such limit", sendCredits);
        cmd.AddValue("creditPostNs", "With --sendCredits, RDMA: ns from the receiver consuming an op to its posting the 64-byte credit message (whose network trip is simulated)", creditPostNs);
        cmd.AddValue("creditHighPrio", "With --sendCredits: switches forward credits ahead of data (0 = in the data's class)", creditHighPrio);
        cmd.AddValue("p2pCreditNs", "With --sendCredits, direct links: ns from the receiver consuming an op to the sender seeing the credit", p2pCreditNs);
        cmd.AddValue("fusedSlices", "Slices an rcs step forwards each sub-transfer in, each once fully landed (2 = MSCCL kernel, 1 = store-and-forward)", fusedSlices);
        cmd.AddValue("syncBlocks", "Barrier all threadblocks at each gridOffset iteration boundary (inert unless --protoChunkBytes makes nLoops > 1)", syncBlocks);
        cmd.AddValue("maxMsgsInFlight", "Messages a qp may have in flight at once", maxMsgsInFlight);
        cmd.AddValue("l2Ack", "Ack mode: 0 = no-ack (sender self-acknowledges at send completion), nonzero = acks on", l2AckInterval);
        cmd.AddValue("ackEveryNPkts", "Mid-message ack coalescing in packets; message-closing packets are acked regardless (0 = only those)", ackEveryNPkts);
        cmd.AddValue("transport", "Between servers: rdma (the ns-3 RoCE model) | uet (Ultra Ethernet, simulated by uet-htsim; flow ids, NIC choices and rates do not apply)", transport);
        cmd.AddValue("uetSeed", "With --transport=uet: seed of the packet spraying", uetSeed);
        cmd.AddValue("uetLog", "With --transport=uet: keep htsim's own log in logs/uet_htsim_<label>.log", uetLog);
        cmd.AddValue("mcast", "Switch-multicast reliability: agg (receivers ack, sender takes the minimum) | ud (no acks on multicast connections)", mcast);
        cmd.AddValue("dbgDropMcastFlow", "Debug: flow id of a multicast packet to drop once on one branch (4294967295 = off)", dbgDropMcastFlow);
        cmd.AddValue("dbgDropMcastSeq", "Debug: sequence number (byte offset on its qp) of that packet; not its qp's last packet", dbgDropMcastSeq);
    }

    // TE-CCL names its outputs with a short collective tag; the scratches and the sweep
    // driver speak the long name. One place to translate, so neither side has to know about
    // the other's spelling.
    std::string CollSuffix() const {
        if (coll == "allgather") return "ag";
        if (coll == "reduce_scatter") return "rs";
        if (coll == "reduce") return "red";
        return "a2a";
    }
    bool IsAllgather() const { return coll == "allgather"; }

    void Validate() {
        // Traces in logs/ are keyed by label, and two scenarios of the same scratch would
        // otherwise overwrite each other's. The sweep driver always passes --label, so this
        // only affects hand-run invocations -- which is exactly where the collision would be
        // silent and confusing.
        if (!scenario.empty() && label == stem) label = stem + "_" + scenario;
        if (nicSel != "schedule" && nicSel != "merged" && nicSel != "rr")
            NS_FATAL_ERROR("Unknown --nicSel value '" << nicSel << "' (expected schedule|merged|rr).");
        if (coll != "allgather" && coll != "alltoall" && coll != "reduce_scatter" && coll != "reduce")
            NS_FATAL_ERROR("Unknown --coll value '" << coll << "' (expected allgather|alltoall|reduce_scatter|reduce).");
        if (mcast != "agg" && mcast != "ud")
            NS_FATAL_ERROR("Unknown --mcast value '" << mcast << "' (expected agg|ud).");
        if (checkLog != "silent" && checkLog != "minimal" && checkLog != "verbose")
            NS_FATAL_ERROR("Unknown --checkLog value '" << checkLog << "' (expected silent|minimal|verbose).");
        if (transport != "rdma" && transport != "uet")
            NS_FATAL_ERROR("Unknown --transport value '" << transport << "' (expected rdma|uet).");
        if (transport == "uet") {
            flowId = false;  // nothing would read them, and no switch JSON is needed
            nicSel = "rr";   // one lane per connection; UetTransport gives each GPU one port
        }
        g_qlenRows = qlenRows;
    }

    // Must run after the links are installed (so the helpers' own Mtu/DataRate are already
    // fixed) and before RdmaFabricHelper::Build, which is what instantiates RdmaHw.
    void SetRdmaDefaults() const {
        Config::SetDefault("ns3::RdmaHw::CcMode", UintegerValue(12));
        Config::SetDefault("ns3::RdmaHw::RateTargeting", BooleanValue(rateTargeting));
        Config::SetDefault("ns3::RdmaHw::L2AckInterval", UintegerValue(l2AckInterval));
        Config::SetDefault("ns3::RdmaHw::AckEveryNPackets", UintegerValue(ackEveryNPkts));
        // Go-back-N rewind quantum, meaningful only under L2BackToZero, which is off.
        Config::SetDefault("ns3::RdmaHw::L2BackToZero", BooleanValue(false));
        Config::SetDefault("ns3::RdmaHw::L2ChunkSize", UintegerValue(0));
        // Stated rather than inherited: with CcMode 12 matching no congestion-control branch
        // in RdmaHw, the per-peer window stays at the BDP RdmaFabricHelper computed, and
        // pacing comes entirely from the schedule's own rates.
        Config::SetDefault("ns3::RdmaHw::VarWin", BooleanValue(false));
        Config::SetDefault("ns3::RdmaHw::Mtu", UintegerValue(mtu));
        Config::SetDefault("ns3::RdmaHw::MaxMsgsInFlight", UintegerValue(maxMsgsInFlight));
    }
};

// ---- the run ------------------------------------------------------------------------------

static int Run(const Options& opt, NodeContainer gpunodes, NodeContainer regswtches,
               NodeContainer nvswtches) {
    // The switch JSON's switch_id_map (0..N -> TE-CCL ids) matches the regswtches declaration
    // order in each scratch, which is the order the DSL emitted; one JSON per schedule, shared
    // by the rate and _no_rate XMLs since routing is identical between them.
    // --sched names a variant solve of the same topology/collective and suffixes both stems;
    // an explicit --xml still overrides the XML half, so the two can be combined.
    const std::string STEM = opt.stem
                           + (opt.scenario.empty() ? "" : "_" + opt.scenario)
                           + "_" + opt.CollSuffix()
                           + (opt.sched.empty() ? "" : "_" + opt.sched);
    const std::string XML_NAME = opt.xmlName.empty()
        ? STEM + (opt.rate ? "" : "_no_rate") + ".xml"
        : opt.xmlName;
    std::string XML_ALGO = ns3::SystemPath::Append(ns3::SystemPath::FindSelfDirectory(),
                                                   "../../scratch/xml_input/" + XML_NAME);
    std::string SWITCH_JSON = ns3::SystemPath::Append(ns3::SystemPath::FindSelfDirectory(),
                                                      "../../scratch/json_input/" + STEM + ".json");

    // All output files go to simulation/scratch/logs. FindSelfDirectory() resolves to
    // simulation/build/scratch, so "../../scratch/logs" hops back up to the source tree.
    const std::string LOG_DIR = ns3::SystemPath::Append(ns3::SystemPath::FindSelfDirectory(), "../../scratch/logs");
    ns3::SystemPath::MakeDirectories(LOG_DIR); // no-op if it already exists

    const std::string LOG_FILE = ns3::SystemPath::Append(LOG_DIR, opt.label + ".txt");

    constexpr DataType::Type dtype = DataType::INT32;
    const uint64_t INPUT_BYTES = opt.inputBytes;

    AlgoTopology topo(gpunodes, regswtches);
    AlgoParseResult result = topo.ParseAlgoXml(XML_ALGO.c_str());
    // Fatal, not a log line: a failed parse leaves the topology empty and the failure would
    // otherwise surface far downstream (zero input chunks) with NS_LOG_ERROR off by default.
    if (result != AlgoParseResult::ALGO_PARSE_SUCCESS)
        NS_FATAL_ERROR("Encountered issue in parsing XML algorithm " << XML_ALGO << ", error code " << result);
    // The JSON feeds two independent consumers, so it is parsed whenever EITHER wants it, with
    // each effect switched on separately. --flowId=0 --nicSel=schedule is a real configuration:
    // plain ECMP switches, but each connection still injected on the NIC the schedule chose.
    const bool pinNics = (opt.nicSel == "schedule");
    if (opt.flowId || pinNics) {
        // A missing file is a configuration mistake with one overwhelmingly likely cause, so
        // it gets its own message instead of "error code 1". Not every schedule HAS a switch
        // JSON: a p2p (NCCL) solve pins no NICs and stamps no flow ids, so there is nothing
        // for one to say -- and --nicSel defaults to "schedule", which asks for it anyway.
        // That combination is the trap, and the generic parse error gave no hint of the fix.
        {
            std::ifstream probe(SWITCH_JSON.c_str());
            if (!probe.good()) {
                std::string why = opt.flowId && pinNics ? "--flowId=1 and --nicSel=schedule both need one"
                                : opt.flowId            ? "--flowId=1 needs one"
                                                        : "--nicSel=schedule needs one";
                NS_FATAL_ERROR("No switch JSON at " << SWITCH_JSON << ".\n"
                    << "  " << why << ", but this schedule ships without it"
                    << (opt.sched.empty() ? "." : " (--sched=" + opt.sched + ").")
                    << "\n  A p2p/NCCL schedule never has one: it pins no NICs and stamps no flow ids.\n"
                    << "  Re-run with --flowId=0 --nicSel=merged (or rr), which is what the sweep's\n"
                    << "  p2p config passes. Leaving either knob on would route this run by a\n"
                    << "  schedule that does not exist.");
            }
        }
        AlgoParseResult switchResult = topo.ParseSwitchJson(SWITCH_JSON.c_str(), opt.flowId, pinNics);
        // Fatal for the same reason the XML parse above is: ParseSwitchJson returns on the
        // first bad entry, leaving flow forwarding half-installed (CustomFlowForwarding on,
        // table mostly empty), and the run then silently falls back to ECMP everywhere.
        if (switchResult != AlgoParseResult::ALGO_PARSE_SUCCESS)
            NS_FATAL_ERROR("Encountered issue in parsing switch JSON " << SWITCH_JSON << ", error code " << switchResult);
    }

    static std::ofstream logtxt;
    logtxt.open(LOG_FILE);
    if (!logtxt.is_open()) NS_FATAL_ERROR("Failed to open " << LOG_FILE);
    chmod(LOG_FILE.c_str(), 0666);

    // Chunk count and participant set come straight from the parsed algorithm, so ChunkSize
    // and the tester can never drift from the XML, and swapping XMLs needs no source edit.
    const int N_CHUNKS = topo.GetNInputChunks();
    // The collective's rank count is the DATA participants, not everything that runs: a
    // partial-participation solve may route through idle GPUs, and those relays carry no
    // slice of their own. Counting them here would inflate the algbw denominator by the
    // bytes of ranks that never had any.
    const int N_NODES = (int) topo.GetDataGpuIds().size();
    const int N_RELAYS = (int) topo.GetRelayGpuIds().size();
    if (N_NODES <= 0)
        NS_FATAL_ERROR("Parsed algorithm has no GPU with input chunks; check " << XML_ALGO << ".");
    if ((int) topo.GetActiveGpuIds().size() < (int) gpunodes.GetN() || N_RELAYS > 0) {
        std::cout << "Participants: " << N_NODES << " of " << gpunodes.GetN() << " GPUs carry data";
        if (N_RELAYS) std::cout << ", " << N_RELAYS << " relay only";
        std::cout << " (schedule " << XML_NAME << ")" << std::endl;
    }
    // Fatal rather than NS_ASSERT: these two are configuration mistakes, and an assert is
    // compiled out of an optimized build -- which is the build a sweep runs.
    if (N_CHUNKS <= 0)
        NS_FATAL_ERROR("Parsed algorithm reports zero input chunks; check " << XML_ALGO << ".");
    const int CHUNK_SIZE = (INPUT_BYTES / N_CHUNKS) / DataType::GetSizeBytes(dtype);
    // A chunk of zero elements moves no bytes and makes the whole run vacuous, which at these
    // chunk counts (8, 32, 48) is an easy mistake to make: anything below 4 bytes per chunk
    // rounds away entirely, and the run then reports a suspiciously fast time for no traffic.
    if (CHUNK_SIZE <= 0)
        NS_FATAL_ERROR("--inputBytes=" << INPUT_BYTES << " over " << N_CHUNKS
            << " chunks rounds to a zero-element chunk; raise it to at least "
            << (uint64_t) N_CHUNKS * DataType::GetSizeBytes(dtype) << " bytes.");

    // install apps
    CollectivesApplicationHelper app_helper;
    app_helper.SetAttribute("DataType", EnumValue(dtype));
    app_helper.SetAttribute("ChunkSize", UintegerValue(CHUNK_SIZE));
    app_helper.SetAttribute("CorrectnessCheck", BooleanValue(opt.correctness));
    app_helper.SetAttribute("ProtoChunkBytes", UintegerValue(opt.protoChunkBytes));
    app_helper.SetAttribute("SyncBlocks", BooleanValue(opt.syncBlocks));
    app_helper.SetAttribute("FusedSendSlices", UintegerValue(opt.fusedSlices));
    if (opt.sendOverheadNs < 0)
        NS_FATAL_ERROR("--sendOverheadNs=" << opt.sendOverheadNs << " was never resolved: this scratch "
            "derives no send overhead, so give a value >= 0.");
    app_helper.SetAttribute("SendOverhead", TimeValue(NanoSeconds(opt.sendOverheadNs)));
    if (opt.creditPostNs < 0 || opt.p2pCreditNs < 0)
        NS_FATAL_ERROR("--creditPostNs=" << opt.creditPostNs << " and --p2pCreditNs=" << opt.p2pCreditNs
            << " must be >= 0.");
    app_helper.SetAttribute("SendCredits", UintegerValue(opt.sendCredits));
    app_helper.SetAttribute("CreditPostDelay", TimeValue(NanoSeconds(opt.creditPostNs)));
    // Set only to turn it off, so that an NS_ATTRIBUTE_DEFAULT still reaches a run without the flag.
    if (!opt.creditHighPrio) app_helper.SetAttribute("CreditHighPrio", BooleanValue(false));
    app_helper.SetAttribute("P2pCreditDelay", TimeValue(NanoSeconds(opt.p2pCreditNs)));
    app_helper.SetAttribute("NicSelection", StringValue(
        opt.nicSel == "schedule" ? "SCHEDULED" : (opt.nicSel == "merged" ? "MERGED" : "ROUND_ROBIN")));
    app_helper.SetAttribute("NetworkFlowIds", BooleanValue(opt.flowId));
    app_helper.SetAttribute("HonorNetDeps", BooleanValue(opt.netDeps));
    app_helper.SetAttribute("HonorRemoteDeps", BooleanValue(opt.remoteDeps));
    app_helper.SetAttribute("MulticastTransport", StringValue(opt.mcast == "ud" ? "UD" : "AGG"));
    // Set per switch rather than through Config::SetDefault: the scratches create their
    // switches before SetRdmaDefaults runs, so a default would come too late.
    if (opt.dbgDropMcastFlow != 0xFFFFFFFFu) {
        for (uint32_t i = 0; i < regswtches.GetN(); ++i) {
            regswtches.Get(i)->SetAttribute("DebugDropMcastFlowId", UintegerValue(opt.dbgDropMcastFlow));
            regswtches.Get(i)->SetAttribute("DebugDropMcastSeq", UintegerValue(opt.dbgDropMcastSeq));
        }
    }
    ApplicationContainer apps = app_helper.Install<GPU>(topo);
    if (!opt.sendOverheadByPeerNs.empty()) {
        const uint32_t n = gpunodes.GetN();
        if (opt.sendOverheadByPeerNs.size() != (size_t) n * n)
            NS_FATAL_ERROR("sendOverheadByPeerNs has " << opt.sendOverheadByPeerNs.size() << " entries for "
                << n << " GPUs; it must be n x n.");
        for (uint32_t i = 0; i < apps.GetN(); ++i) {
            Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(apps.Get(i));
            const uint32_t src = app->GetNode()->GetId();
            if (src >= n) NS_FATAL_ERROR("GPU node id " << src << " is not below the GPU count " << n);
            std::vector<Time> row(n);
            for (uint32_t d = 0; d < n; ++d) {
                const int64_t v = opt.sendOverheadByPeerNs[(size_t) src * n + d];
                if (v < 0) NS_FATAL_ERROR("sendOverheadByPeerNs[" << src << "][" << d << "] = " << v << " < 0");
                row[d] = NanoSeconds(v);
            }
            app->SetSendOverheadByPeer(row);
        }
    }

    Ptr<UetTransport> uetTransport;
    if (opt.transport == "uet") {
        UetTransport::Config uetConfig;
        uetConfig.seed = opt.uetSeed;
        if (opt.uetLog)
            uetConfig.logPath = ns3::SystemPath::Append(LOG_DIR, "uet_htsim_" + opt.label + ".log");
        uetTransport = Create<UetTransport>(gpunodes, uetConfig);
        for (uint32_t i = 0; i < apps.GetN(); ++i)
            DynamicCast<CollectivesApplication>(apps.Get(i))->SetUetTransport(uetTransport);
    }

    // The ctor's `verbose` flag only seeds the log mode; SetLogMode below is what governs.
    CollectiveTester tester(apps, false, logtxt);
    CollectiveLogMode logMode = CollectiveLogMode::MINIMAL;
    if (opt.checkLog == "silent") logMode = CollectiveLogMode::SILENT;
    else if (opt.checkLog == "verbose") logMode = CollectiveLogMode::VERBOSE;
    tester.SetLogMode(logMode);
    tester.SetMaxMismatches(opt.maxMismatches);
    const bool isAllgather = opt.IsAllgather();
    if (opt.correctness) {
        if (isAllgather)                    tester.SetupAllgather(topo, CHUNK_SIZE * N_CHUNKS);
        else if (opt.coll == "reduce_scatter") tester.SetupReduceScatter(topo, CHUNK_SIZE * N_CHUNKS);
        else if (opt.coll == "reduce")      tester.SetupReduce(topo, CHUNK_SIZE * N_CHUNKS, opt.root);
        else                                tester.SetupAlltoall(topo, CHUNK_SIZE * N_CHUNKS);
    } else {
        NS_LOG_UNCOND("Skipping correctness check.");
    }

    // ---- congestion monitoring: event-driven switch egress queue / drop / PFC traces ----
    // Connect to the QbbNetDevice trace sources on every switch egress port. These fire
    // synchronously from within packet events, so they add no simulator events and leave the
    // reported latency/bandwidth (Simulator::Now()) untouched. Each qlen row is emitted on an
    // actual enqueue/dequeue, giving an exact, unsampled occupancy trace.
    std::string qlenPath = ns3::SystemPath::Append(LOG_DIR, "switch_qlen_" + opt.label + ".csv");
    std::string eventPath = ns3::SystemPath::Append(LOG_DIR, "switch_events_" + opt.label + ".csv");
    FILE* qlenOut = fopen(qlenPath.c_str(), "w");
    FILE* eventOut = fopen(eventPath.c_str(), "w");
    if (!qlenOut || !eventOut) NS_FATAL_ERROR("Failed to open congestion-monitor output files.");
    fprintf(qlenOut, "time_ns,sw_id,port_id,q_id,qlen_bytes,op\n");
    // node_id: GPUs are the first ids, then the regswtches (leaves/spines); drops carry a
    // size, PFC pause/resume leave bytes/q_id blank.
    fprintf(eventOut, "time_ns,node_id,port_id,q_id,bytes,op\n");

    for (uint32_t s = 0; s < regswtches.GetN(); ++s) {
        Ptr<Node> sw = regswtches.Get(s);
        uint32_t swId = sw->GetId();
        for (uint32_t d = 0; d < sw->GetNDevices(); ++d) {
            Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(sw->GetDevice(d));
            if (!dev) continue; // skip any non-Qbb (e.g. loopback) device
            uint32_t port = dev->GetIfIndex();
            if (Ptr<QbbChannel> ch = DynamicCast<QbbChannel>(dev->GetChannel())) {
                Ptr<NetDevice> other = (ch->GetDevice(0) == dev) ? ch->GetDevice(1) : ch->GetDevice(0);
                g_portInfo[std::make_pair(swId, port)] = PortInfo{
                    other->GetNode()->GetId(), (bool) DynamicCast<SwitchNode>(other->GetNode()),
                    dev->GetDataRate().GetBitRate()};
            }
            dev->TraceConnectWithoutContext("QbbEnqueue", MakeBoundCallback(&OnSwitchEnqueue, qlenOut, swId, port));
            dev->TraceConnectWithoutContext("QbbDequeue", MakeBoundCallback(&OnSwitchDequeue, qlenOut, swId, port));
            dev->TraceConnectWithoutContext("QbbDrop",    MakeBoundCallback(&OnSwitchDrop, eventOut, swId, port));
            dev->TraceConnectWithoutContext("QbbPfc",     MakeBoundCallback(&OnSwitchPfc, eventOut, swId, port));
        }
    }

    // The QbbPfc trace fires on the device that RECEIVES a PAUSE, and a switch backpressures a
    // congested ingress link by pausing the sender on the far end -- which for leaf <-> host
    // links is a NIC, not a switch. Connect the drop/PFC traces on the GPU NICs too.
    // Queue-occupancy (enqueue/dequeue) stays switch-only, since host egress is just the GPU
    // injecting and isn't the congestion of interest.
    for (uint32_t g = 0; g < gpunodes.GetN(); ++g) {
        Ptr<Node> gpu = gpunodes.Get(g);
        uint32_t gpuId = gpu->GetId();
        for (uint32_t d = 0; d < gpu->GetNDevices(); ++d) {
            Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(gpu->GetDevice(d));
            if (!dev) continue;
            uint32_t port = dev->GetIfIndex();
            dev->TraceConnectWithoutContext("QbbDrop", MakeBoundCallback(&OnSwitchDrop, eventOut, gpuId, port));
            dev->TraceConnectWithoutContext("QbbPfc",  MakeBoundCallback(&OnSwitchPfc, eventOut, gpuId, port));
        }
    }

    // ---- per-NIC host bandwidth trace (opt-in via --nicBwInterval) ----
    // Probes are built after RdmaFabricHelper::Build, which is what creates each GPU's
    // RdmaDriver/RdmaHw and sizes RdmaHw::tx_bytes to the node's device count.
    static std::vector<NicProbe> nicProbes;
    FILE* nicOut = nullptr;
    if (opt.nicBwIntervalNs > 0) {
        std::string nicPath = ns3::SystemPath::Append(LOG_DIR, "host_nic_bw_" + opt.label + ".csv");
        nicOut = fopen(nicPath.c_str(), "w");
        if (!nicOut) NS_FATAL_ERROR("Failed to open the per-NIC bandwidth output file.");
        fprintf(nicOut, "time_ns,node_id,port_id,kind,bytes,gbps\n");
        for (uint32_t g = 0; g < gpunodes.GetN(); ++g) {
            Ptr<Node> gpu = gpunodes.Get(g);
            Ptr<RdmaDriver> drv = gpu->GetObject<RdmaDriver>();
            if (!drv) continue;
            for (uint32_t d = 0; d < gpu->GetNDevices(); ++d) {
                Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(gpu->GetDevice(d));
                if (!dev) continue;
                // Classify by what the link actually reaches rather than by device index, so
                // the trace stays correct if a topology's Install order ever changes. Anything
                // that is not a programmable switch is host-internal: an NVSwitch, a PCIe root
                // complex (which the DSL folds to NVSwitchNode), or a peer GPU across a
                // direct NVLink bridge.
                Ptr<QbbChannel> ch = DynamicCast<QbbChannel>(dev->GetChannel());
                if (!ch) continue;
                Ptr<NetDevice> other = (ch->GetDevice(0) == dev) ? ch->GetDevice(1) : ch->GetDevice(0);
                const char* kind = DynamicCast<SwitchNode>(other->GetNode()) ? "fabric" : "nvlink";
                nicProbes.push_back(NicProbe{drv->m_rdma, gpu->GetId(), dev->GetIfIndex(), kind, 0});
            }
        }
        Time iv = NanoSeconds(opt.nicBwIntervalNs);
        Simulator::Schedule(iv, &SampleNicBw, nicOut, &nicProbes, iv);
        std::cout << "Per-NIC bandwidth trace: " << nicPath
                  << " (every " << opt.nicBwIntervalNs << " ns, " << nicProbes.size() << " NICs)" << std::endl;
    }

    Simulator::Run();
    fclose(qlenOut);
    fclose(eventOut);

    // Per-port peak egress occupancy, always written. It is the whole of the queue record when
    // --qlenRows=0, and a cheap cross-check of the row trace when it is on.
    std::string qmaxPath = ns3::SystemPath::Append(LOG_DIR, "switch_qlen_max_" + opt.label + ".csv");
    if (FILE* qmaxOut = fopen(qmaxPath.c_str(), "w")) {
        fprintf(qmaxOut, "sw_id,port_id,q_id,max_qlen_bytes\n");
        for (const auto& kv : g_qMax) {
            fprintf(qmaxOut, "%u,%u,%u,%ld\n", std::get<0>(kv.first), std::get<1>(kv.first),
                    std::get<2>(kv.first), kv.second);
        }
        fclose(qmaxOut);
    }
    if (nicOut) fclose(nicOut);

    // Per-port egress utilization, always written; one row per switch port including idle ones,
    // since an unused uplink is the imbalance. busy_ns is the time the port's data needed at
    // line rate, so busy_ns / fabric_end is its utilization over the run and the largest busy_ns
    // anywhere is the lower bound the network put on the run. fabric_end is the last data dequeue
    // anywhere, not Simulator::Now(), which the NIC sampler rounds up to its interval.
    std::string portPath = ns3::SystemPath::Append(LOG_DIR, "switch_port_util_" + opt.label + ".csv");
    int64_t fabricEnd = 0;
    for (const auto& kv : g_portStats) fabricEnd = std::max(fabricEnd, kv.second.lastNs);
    struct Busiest { uint32_t sw = 0, port = 0, peer = 0; double busyNs = 0; } busiest;
    std::vector<uint64_t> s2sBytes; // data bytes on every switch->switch port
    if (FILE* portOut = fopen(portPath.c_str(), "w")) {
        fprintf(portOut, "sw_id,port_id,peer_id,peer_kind,rate_gbps,data_bytes,ctrl_bytes,data_pkts,"
                         "first_ns,last_ns,busy_ns,util_run,util_active\n");
        for (const auto& kv : g_portInfo) {
            const PortInfo& pi = kv.second;
            const auto it = g_portStats.find(kv.first);
            const PortStat ps = (it == g_portStats.end()) ? PortStat() : it->second;
            const double busyNs = pi.rateBps ? ps.dataBytes * 8.0 / pi.rateBps * 1e9 : 0;
            // Dequeue times mark a packet's start on the wire, so the window gets the average
            // packet's serialization time added back to cover the last one.
            const double windowNs = ps.dataPkts
                ? (ps.lastNs - ps.firstNs) + busyNs / ps.dataPkts : 0;
            fprintf(portOut, "%u,%u,%u,%s,%.3f,%llu,%llu,%llu,%ld,%ld,%.1f,%.4f,%.4f\n",
                    kv.first.first, kv.first.second, pi.peerId, pi.peerIsSwitch ? "switch" : "host",
                    pi.rateBps / 1e9, (unsigned long long) ps.dataBytes,
                    (unsigned long long) ps.ctrlBytes, (unsigned long long) ps.dataPkts,
                    ps.firstNs, ps.lastNs, busyNs,
                    fabricEnd ? busyNs / fabricEnd : 0.0, windowNs ? busyNs / windowNs : 0.0);
            if (pi.peerIsSwitch) s2sBytes.push_back(ps.dataBytes);
            if (busyNs > busiest.busyNs)
                busiest = Busiest{kv.first.first, kv.first.second, pi.peerId, busyNs};
        }
        fclose(portOut);
    }

    std::cout << "Topology: " << opt.stem << " (" << opt.ranks << " GPUs, "
              << regswtches.GetN() << " switches, " << nvswtches.GetN() << " host switches)" << std::endl;
    if (uetTransport) {
        std::cout << "Transport between servers: UET, simulated by uet-htsim (the schedule's flow ids, "
                     "NIC choices and rates do not apply)" << std::endl;
    } else {
        std::cout << "NIC selection: " << (opt.nicSel == "schedule" ? "schedule-pinned (one qp per connection)"
            : (opt.nicSel == "merged" ? "merged NIC (one qp per NIC, message split across them)"
                                      : "round-robin (one qp per connection)")) << std::endl;
        std::cout << "Network flow ids: " << (opt.flowId ? "on (custom headers + per-flow switch forwarding)"
                                                         : "off (no header on the wire, plain ECMP)") << std::endl;
    }
    std::cout << "Network deps (netdepid/netdeps): " << (opt.netDeps ? "honored" : "skipped") << std::endl;
    std::cout << "Remote deps (remotedep/remotenotify): " << (opt.remoteDeps ? "honored" : "skipped") << std::endl;
    if (!opt.sendOverheadByPeerNs.empty())
        std::cout << "Send overhead: per path (on posting, before the NIC; ACKs exempt): " << opt.sendOverheadNote << std::endl;
    else
        std::cout << "Send overhead: " << opt.sendOverheadNs << " ns per message"
                  << (opt.sendOverheadNs ? " (on posting, before the NIC; ACKs exempt)" : " (none)") << std::endl;
    BooleanValue creditHighPrio;
    apps.Get(0)->GetAttribute("CreditHighPrio", creditHighPrio);
    if (opt.sendCredits)
        std::cout << "Send credits: " << opt.sendCredits << " ops per connection lane; RDMA credit posted "
                  << opt.creditPostNs << " ns after the receiver consumes an op (64 B, "
                  << (creditHighPrio.Get() ? "ahead of data at switches" : "data class") << "), direct-link "
                  << "credit back after " << opt.p2pCreditNs << " ns" << std::endl;
    else
        std::cout << "Send credits: none (only the ack-freed in-flight window)" << std::endl;
    std::cout << "Algorithm XML: " << XML_ALGO << std::endl;
    if (!uetTransport) {
        std::cout << "Switch queue trace: " << (opt.qlenRows ? qlenPath : std::string("(rows off)")) << std::endl;
        std::cout << "Switch peak-queue summary: " << qmaxPath << std::endl;
        std::cout << "Switch drop/PFC trace: " << eventPath << std::endl;
    }
    // The collective's runtime is when its last step completed on any rank. Simulator::Now() is
    // the last event of any kind, which with --nicBwInterval is the sampler tick after the run
    // ended, so it overstates the runtime by up to one interval. Both are printed; the sweep
    // reads "Total simulated time", and algbw uses the same number.
    Time simTime;
    for (uint32_t i = 0; i < apps.GetN(); ++i) {
        if (Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(apps.Get(i))) {
            // Run() also returns when the event queue merely drains, which is what a deadlocked
            // transfer does. Without this the run would print a plausible -- or zero -- time and
            // exit 0, and a sweep would record it as a real point. See IsComplete.
            std::string why;
            if (!app->IsComplete(&why))
                NS_FATAL_ERROR("Collective did not complete before the event queue drained: " << why);
            simTime = std::max(simTime, app->GetLastStepTime());
        }
    }
    std::cout << "Total simulated time: " << simTime.GetNanoSeconds() << " nanoseconds" << std::endl;
    std::cout << "Simulator end (last event of any kind): " << Simulator::Now().GetNanoSeconds()
              << " nanoseconds" << std::endl;

    if (uetTransport) {
        // The ns-3 switches are idle: the traces above hold nothing, and a packet in them would mean
        // a connection that should run over UET does not.
        uint64_t strays = 0;
        for (const auto& kv : g_portStats) strays += kv.second.dataBytes + kv.second.ctrlBytes;
        if (strays > 0)
            NS_FATAL_ERROR("BUG: " << strays << " bytes crossed ns-3's switches in a UET run.");
        uetTransport->PrintReport(std::cout);
    } else {
        std::cout << "Switch port utilization: " << portPath << std::endl;
        std::cout << "Fabric end (last switch data dequeue): " << fabricEnd << " ns" << std::endl;
        if (!s2sBytes.empty()) {
            uint64_t sum = 0, mx = 0, mn = UINT64_MAX;
            for (uint64_t b : s2sBytes) { sum += b; mx = std::max(mx, b); mn = std::min(mn, b); }
            const double mean = (double) sum / s2sBytes.size();
            std::cout << "Switch-to-switch data bytes over " << s2sBytes.size() << " ports: min "
                      << mn << " / mean " << (uint64_t) mean << " / max " << mx
                      << " (max/mean " << (mean > 0 ? mx / mean : 0.0) << ")" << std::endl;
        }
        if (busiest.busyNs > 0) {
            std::cout << "Busiest switch port: sw " << busiest.sw << " port " << busiest.port
                      << " -> node " << busiest.peer << ", " << (uint64_t) busiest.busyNs
                      << " ns of data at line rate (" << 100.0 * busiest.busyNs / fabricEnd
                      << "% of fabric end)" << std::endl;
        }
    }

    // How much of the traffic the switch JSON actually steered. A miss means a flow-id-carrying
    // packet reached a switch holding no rule for it and fell back to ECMP, i.e. the schedule
    // was not in force for that packet.
    if (opt.flowId) {
        uint64_t hits = 0, misses = 0;
        for (uint32_t s = 0; s < regswtches.GetN(); ++s) {
            Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(regswtches.Get(s));
            if (!sw) continue;
            hits += sw->GetFlowRuleHits();
            misses += sw->GetFlowRuleMisses();
        }
        const uint64_t total = hits + misses;
        std::cout << "Flow-forwarding rule coverage: " << hits << " hit / " << misses << " miss";
        if (total) std::cout << " (" << (100.0 * hits / total) << "% of flow-id packets steered by the schedule)";
        std::cout << std::endl;
    }

    // The same question for the other half of the schedule: --rate selects a rate-annotated
    // XML, but a cap that never reaches the shaper, one that never binds, and one the shaper
    // cannot express (a message of a single MTU has no inter-packet gap to stretch) all
    // produce runs indistinguishable from --rate=0. This says which of those happened.
    if (!uetTransport) {
        RdmaHw::PrintPaceStats(std::cout);
        RdmaHw::PrintAckReqStats(std::cout);
    }
    RdmaHw::PrintMcastStats(std::cout); // prints nothing unless the schedule multicasts
    SwitchNode::PrintReduceStats(std::cout); // prints nothing unless a switch reduces

    // algorithm bandwidth: total data moved per rank / time
    const std::string collName = opt.coll;
    std::cout << collName << " algorithm bandwidth: "
              << (double) INPUT_BYTES * N_NODES / simTime.GetSeconds() / 1e9 << " GB/s" << std::endl;
    if (opt.correctness) {
        CollectiveTestResult res =
              isAllgather                    ? tester.VerifyAllgather(topo, CHUNK_SIZE * N_CHUNKS)
            : opt.coll == "reduce_scatter"   ? tester.VerifyReduceScatter(topo, CHUNK_SIZE * N_CHUNKS)
            : opt.coll == "reduce"           ? tester.VerifyReduce(topo, CHUNK_SIZE * N_CHUNKS, opt.root)
            :                                  tester.VerifyAlltoall(topo, CHUNK_SIZE * N_CHUNKS);
        if (res == CollectiveTestResult::TEST_OK) std::cout << collName << " verified." << std::endl;
        else std::cout << collName << " incorrect." << std::endl;
    }

    Simulator::Destroy();
    NS_LOG_UNCOND("Done simulation");
    return 0;
}

} // namespace mini

#endif // MINI_HARNESS_H
