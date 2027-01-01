// File copied from msccl/src/include/msccl.h
#ifndef MSCCL_H_
#define MSCCL_H_

#include <stdint.h>
#include <ostream>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>
namespace ns3 {
// The four schedule bounds below (steps, threadblocks, threadblocks per channel, channels) are
// limits the XML parser enforces, not storage: every per-GPU and per-threadblock array is sized
// from the schedule as it is parsed (see mscclAlgorithm::mscclTBs). They stay fixed because
// emitters check their output against them, and MSCCL_MAX_NUM_STEPS is also the stride of the
// runtime's step flags (COMPUTE_FLAG in collectives.cc).
// 1536: OptCCL AllToAll on rail_optimized_256gpu_dual_plane at K = 32 chunks per pair puts
// 1210 steps in one threadblock.
#define MSCCL_MAX_NUM_STEPS 1536
// A rail-optimized 256-GPU allgather puts up to 76 threadblocks (one per peer it talks
// to) on a single channel, so this is 128 rather than the upstream 32. TE-CCL's ncclize caps a
// GPU at this many threadblocks per channel per direction (--max-tbs-per-channel) and spreads
// further peers over further channels, so MAXCHANNELS is what grows with a schedule's peer count.
#define MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL 128
// Not an SM count: the real runtime stores the id in a plain int, so there is no narrower
// hardware ceiling to mirror here. One threadblock per connection means the count grows with
// peers x channels -- OptCCL AllToAll on rail_optimized_256gpu_dual_plane at K = 32 needs 1109 per
// GPU, and on pod_tapered_256gpu, where a GPU has one NIC, 3165 already at K = 8. So 32768, the most
// an int16_t id can number: per-GPU state is sized from the schedule (mscclAlgorithm::mscclTBs), and
// only the parser's blockExists array and its scan are this long. Far above a real executor (msccl's
// 32 x 32 = 1024): a schedule that needs it can only be simulated. The static_assert below keeps
// MAXCHANNELS*MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL at least this large, so the per-channel cap never
// binds before the total.
#define MSCCL_MAX_NUM_THREAD_BLOCKS 32768
// Threadblock ids are STORED as int16_t -- in mscclThreadBlock::dependentBid, and in the bid /
// depbid locals threaded through collectives.cc -- which covers exactly the 0..32767 range
// MSCCL_MAX_NUM_THREAD_BLOCKS allows; the static_assert below keeps that honest if either bound
// ever changes.
#define MSCCL_MAX_THREAD_BLOCK_ID (MSCCL_MAX_NUM_THREAD_BLOCKS - 1)
#define MSCCL_MAX_NUM_ALGOS 4
#define MSCCL_MAX_COUNT 72 // make sure this does not overflow wrt the size of mscclWorkElem::mscclMaxAllowCount
#define MSCCL_MAX_REDUCE_FUSION 16

#define MSCCL_SLICESTEPS (NCCL_STEPS/4)
#define MSCCL_CHUNKSTEPS (NCCL_STEPS/2)

// 512: ForestColl's writer (to_xml) gives every tree its own channel on each GPU pair, so its
// channel count grows with the trees a pair carries: 193 on forestcoll_a100_16gpu at its
// optimal k = 13, and 478 for the in-network trees on rail_optimized_256gpu_dual_plane (intra-
// server pairs carry up to 394 trees). Channel state is sized from the schedule (see
// mscclAlgorithm::mscclChannels), so the bound costs nothing until a schedule uses it; ids are
// int16_t (mscclThreadBlock::channelId). OptCCL AllToAll there at K = 32, spread by ncclize's
// 128-threadblocks-per-channel cap, uses 6.
#define MAXCHANNELS 512

static_assert(MAXCHANNELS*MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL >= MSCCL_MAX_NUM_THREAD_BLOCKS);
static_assert(MAXCHANNELS - 1 <= INT16_MAX, "channel ids are stored as int16_t");
static_assert(MSCCL_MAX_THREAD_BLOCK_ID <= INT16_MAX, "threadblock ids are stored as int16_t");
// static_assert(MSCCL_MAX_NUM_STEPS <= 256, "MSCCL interpreter doesn't allow for more than nthreads dependences");

#define MSCCL_INPUT_BUFFER 0
#define MSCCL_OUTPUT_BUFFER 1
#define MSCCL_SCRATCH_BUFFER 2

// sentinel for mscclTransfer::mscclFlowId meaning "no flow id assigned"
#define MSCCL_FLOW_ID_NONE 0xFFFFFFFFu

// Switch multicast (TE-CCL ncclize multicast_output_design.md): `<tb send="2,3">` is ONE send
// stream that the fabric replicates to every listed receiver. Such a threadblock stores its
// receivers in mscclThreadBlock::sendPeers and carries this sentinel in `sendpeer`, so every
// code path that treats `sendpeer` as a single node id rejects it (it is < 0) instead of
// silently sending to the first receiver only.
//
// The receiving mirror is an in-switch reduction (TE-CCL reduction_design.md 8.3): `<tb recv="2,3">`
// takes ONE stream that the switches summed from every listed contributor. Such a threadblock stores
// its contributors in mscclThreadBlock::recvPeers and carries this same sentinel in `recvpeer`.
#define MSCCL_PEER_MULTICAST (-2)
// Receivers one multicast threadblock may list. Bounds a fan-out to every other GPU of a
// 257-GPU topology; the parser rejects a longer list rather than truncating it.
#define MSCCL_MAX_MULTICAST_PEERS 256

#define MSCCL_SEND 0
#define MSCCL_RECV 1
#define MSCCL_RECV_COPY_SEND 2
#define MSCCL_RECV_REDUCE_SEND 3
#define MSCCL_RECV_REDUCE_COPY 4
#define MSCCL_RECV_REDUCE_COPY_SEND 5
#define MSCCL_LOCAL_COPY 6
#define MSCCL_REDUCE 7
#define MSCCL_RES_ADD 8

enum CollectiveType {
	ALLREDUCE,
	ALLGATHER,
	REDUCE,
	BROADCAST,
	ALLTOALL,
	REDUCESCATTER,
	CUSTOM,
	ALLGATHERV,
	ALLTOALLV,
	REDUCESCATTERV
};

static_assert(UINT8_MAX > MSCCL_MAX_COUNT, "mscclMaxAllowedCount datatype must be smaller than the allowed datatype");
struct mscclWorkElem {
  uint8_t mscclMaxAllowedCount; // this is used in mscclAlgorithm to find the maximum number of counts that can be sent at the same time.
  int8_t mscclAlgoIndex; // identifies which msccl algorithm to use
  uint32_t workIndex;
};

struct mscclWorkInfo {
  int8_t mscclAlgoIndex; // identifies which msccl algorithm to use
};

// TODO: compress this by a lot!
struct mscclTransfer {
  int16_t srcoffset;
  int16_t dstoffset;
  uint8_t srcbuffer; // follow MSCCL_THIS_INPUT/MSCCL_THIS_OUTPUT macros
  uint8_t dstbuffer; // follow MSCCL_THIS_INPUT/MSCCL_THIS_OUTPUT macros
  int16_t depencePointer; // index to the first dependence
  int16_t numDependences; // depencePointer+numDependences indicate the last dependence
  int8_t has_dependence;
  int16_t numReductions; // number of reductions with the same dst
  int16_t reductionPointer; // where the reduction starts
  uint8_t type;
  uint8_t count;
  // app-level msccl flow id for this step's RDMA transfer, used by switches for
  // custom flow-based forwarding instead of plain ECMP. MSCCL_FLOW_ID_NONE if
  // the XML algorithm didn't assign one to this step.
  uint32_t mscclFlowId;
  // host-side pacing rate for this step's RDMA transfer, in GB/s (gigabytes per
  // second), as specified by the XML "rate" attribute. 0 means unspecified/no cap.
  // Ignored for gpu<->gpu p2p (socket) transfers; for RDMA transfers it caps the
  // rate at which this step's fragments are paced onto the wire.
  double rate;
  // Network gates (XML "netgate"/"netwait"). A gate is a node-local one-shot latch that
  // expresses *wire* ordering, as opposed to depid/deps which express *buffer readiness*.
  // netGate names the gate this op opens when its RDMA message completes on the qp (the
  // CQE an RC verb actually gives you); netWait names the gate this op blocks on -- it is
  // not posted until that gate is open. Both are -1 when unused, and both are only valid
  // on RDMA send-bearing ops. Gates never close; a gate has exactly one owner.
  int16_t netGate;
  int16_t netWait;
  // Network dependence (XML "netdepid"/"netdeps"): this op may not start until step
  // `netDepStep` of threadblock `netDepBid` -- on this same GPU -- is over: for a send, its bytes
  // have physically drained onto the wire, i.e. its RDMA message completed on the qp; for a step
  // that only receives (netDepOnRecv), they have landed. Both -1 when unused.
  //
  // This is the *wire* counterpart of depid/deps, which express buffer readiness: a send step
  // "completes" for depid purposes the moment it is posted to the transport, long before its
  // bytes are gone. A time-indexed solver (TE-CCL) relies on the wire meaning -- it separates
  // flows into epochs so that concurrent link demand never exceeds capacity, and only network
  // completion marks an epoch boundary. Dropping these turns a congestion-free schedule into
  // an unthrottled release of every flow at once.
  int16_t netDepBid;
  int16_t netDepStep;
  // The step named is a receive, so the gate opens with its completion flag rather than with a
  // network completion. Set by the parser's validation, once every step's type is known.
  bool netDepOnRecv;
  // NVLink ordering gate (XML "nvdepid"/"nvdeps"): this send may not start until step `nvDepStep`
  // of threadblock `nvDepBid`, a send of this same GPU, has completed. Both -1 when unused. It is
  // checked against the ordinary step flag, as depid is, because a send step to an NVLink peer ends
  // when its bytes are on the link. It has its own name because it orders bandwidth, not data:
  // depid is obeyed by every run, this one only while the HonorNvlinkDeps attribute is on.
  int16_t nvDepBid;
  int16_t nvDepStep;
  // Remote (cross-GPU) pacing gate (XML "remotedep"/"remotedeps"): this send may not start until
  // this GPU has received `remoteDepOrdinal` notifications from GPU `remoteDepRank` in the
  // current pipeline pass. Both -1 when unused. Addressed by rank and count rather than by
  // (threadblock, step) because the producer lives on another GPU. Honored only while the
  // HonorRemoteDeps attribute is on.
  int16_t remoteDepRank;
  int16_t remoteDepOrdinal;
  // The notifying side (XML "remotenotify", a comma-separated rank list on a recv): when this
  // step completes, one notification goes to each listed rank. The ranks live in
  // mscclThreadBlock::remoteNotifyRank[remoteNotifyPointer .. +numRemoteNotify).
  int16_t remoteNotifyPointer;
  int16_t numRemoteNotify;
};

// Sentinel for netGate/netWait: this op neither opens nor waits on a gate.
#define MSCCL_GATE_NONE ((int16_t)-1)
// Sentinel for netDepBid/netDepStep: this op has no network dependence.
#define MSCCL_NETDEP_NONE ((int16_t)-1)
// Sentinel for nvDepBid/nvDepStep: this op has no NVLink ordering gate.
#define MSCCL_NVDEP_NONE ((int16_t)-1)
// Sentinel for remoteDepRank/remoteDepOrdinal: this op waits on no remote notification.
#define MSCCL_REMOTEDEP_NONE ((int16_t)-1)
// Suffix on an XML depid value marking it as an epoch-pacing gate (see
// mscclThreadBlock::dependentPacing). A stock MSCCL runtime reads the id with atoi/strtol, which
// stops at the suffix, so it keeps enforcing the gate as an ordinary dependence.
#define MSCCL_PACING_DEPID_SUFFIX 'p'
// Largest gate id a schedule may use. Not a capacity the runtime preallocates -- gate state is
// sized per node from the highest id actually seen -- just a bound that keeps a typo'd id from
// allocating a large gate vector on every node. Six gates per GPU is the measured need.
#define MSCCL_MAX_GATE_ID 4095

// print method
inline std::ostream& operator<<(std::ostream& os, const mscclTransfer& t) {
  os << "mscclTransfer { "
     << "srcoffset=" << t.srcoffset
     << ", dstoffset=" << t.dstoffset
     << ", srcbuffer=" << static_cast<int>(t.srcbuffer)
     << ", dstbuffer=" << static_cast<int>(t.dstbuffer)
     << ", has_dependence=" << static_cast<int>(t.has_dependence);

  if (t.has_dependence) {
    os << ", dependences=["
       << t.depencePointer << ".."
       << (t.depencePointer + t.numDependences - 1)
       << "]";
  }

  os << ", numReductions=" << t.numReductions;
  if (t.numReductions > 0) {
    os << ", reductionRange=["
       << t.reductionPointer << ".."
       << (t.reductionPointer + t.numReductions - 1)
       << "]";
  }

  os << ", type=" << static_cast<int>(t.type)
     << ", count=" << static_cast<int>(t.count);

  if (t.mscclFlowId != MSCCL_FLOW_ID_NONE) {
    os << ", mscclFlowId=" << t.mscclFlowId;
  }

  if (t.netGate != MSCCL_GATE_NONE) {
    os << ", netGate=" << t.netGate;
  }
  if (t.netWait != MSCCL_GATE_NONE) {
    os << ", netWait=" << t.netWait;
  }
  if (t.netDepBid != MSCCL_NETDEP_NONE) {
    os << ", netDep=(tb " << t.netDepBid << ", step " << t.netDepStep << ")";
  }
  if (t.nvDepBid != MSCCL_NVDEP_NONE) {
    os << ", nvDep=(tb " << t.nvDepBid << ", step " << t.nvDepStep << ")";
  }
  if (t.remoteDepRank != MSCCL_REMOTEDEP_NONE) {
    os << ", remoteDep=(gpu " << t.remoteDepRank << ", #" << t.remoteDepOrdinal << ")";
  }
  if (t.numRemoteNotify > 0) {
    os << ", remoteNotify=" << t.numRemoteNotify << " rank(s)";
  }

  os << " }";

  return os;
}

struct mscclThreadBlock {
  // The single receiver of a unicast threadblock, -1 for none, or MSCCL_PEER_MULTICAST when
  // the XML lists several (see sendPeers).
  int16_t sendpeer;
  int16_t recvpeer;
  // Every receiver of this threadblock's sends, ascending: 0 entries for no sender, 1 for a
  // unicast (== sendpeer), >= 2 for a switch multicast. The full set is the identity of a
  // multicast connection, the way `sendpeer` is the identity of a unicast one. nSendPeers ==
  // sendPeers.size(), at most MSCCL_MAX_MULTICAST_PEERS.
  int16_t nSendPeers;
  std::vector<int16_t> sendPeers;
  // Every contributor of this threadblock's receives, ascending: 0 entries for no receive, 1 for a
  // unicast (== recvpeer), >= 2 for an in-switch reduction, whose one merged stream sums them all.
  int16_t nRecvPeers;
  std::vector<int16_t> recvPeers;
  uint16_t nsteps;
  int16_t channelId; // associated channel (0..MAXCHANNELS-1). -1 indicates a threadblock with only local copies
  // The per-step arrays below are sized by the parser from this threadblock's <step> count (an
  // upper bound on transfers, dependences and reductions alike), not by MSCCL_MAX_NUM_STEPS.
  // Only indices below the counts the transfers record (nsteps, depencePointer +
  // numDependences, ...) are meaningful.
  // step is used to index into this array. transfers[step] is the addr to transfer.
  std::vector<int16_t> dependentBid; // -1 if not dependent on any threadblock
  std::vector<int16_t> dependentStep;
  // 1 if this dependence is an epoch-PACING gate rather than a data dependence (XML depid with
  // the MSCCL_PACING_DEPID_SUFFIX, e.g. depid="2p"). A recv-sourced pacing gate rides depid/deps
  // because the runtime edge is identical -- "wait until that recv has landed" -- but it orders
  // the wire, not buffer readiness, so it belongs to the netDeps ablation: enforced only while
  // HonorNetDeps is on. The slot counts toward numDependences either way, so global step
  // numbering does not depend on the knob.
  std::vector<int8_t> dependentPacing;
  // Waiter ranks of every remotenotify in this threadblock, packed; see
  // mscclTransfer::remoteNotifyPointer. At most MSCCL_MAX_NUM_STEPS entries.
  std::vector<int16_t> remoteNotifyRank;
  std::vector<int16_t> reductionSrcOffsets; // in case there are multiple reductions with the same dst
  std::vector<struct mscclTransfer> transfers;
  int64_t pad;
};

// Keeps MSCCL_MAX_THREAD_BLOCK_ID honest if dependentBid is ever widened or narrowed: the parse
// guard must reject exactly the ids this field cannot hold, no more and no less.
static_assert(MSCCL_MAX_THREAD_BLOCK_ID <=
                  std::numeric_limits<
                      decltype(mscclThreadBlock::dependentBid)::value_type>::max(),
              "MSCCL_MAX_THREAD_BLOCK_ID exceeds the type threadblock ids are stored in");

// print method
inline std::ostream& operator<<(std::ostream& os, const mscclThreadBlock& tb) {
  os << "mscclThreadBlock { "
     << "sendpeer=" << tb.sendpeer;
  if (tb.nSendPeers > 1) {
    os << " (multicast to";
    for (int16_t i = 0; i < tb.nSendPeers; ++i) os << (i ? "," : " ") << tb.sendPeers[i];
    os << ")";
  }
  os << ", recvpeer=" << tb.recvpeer;
  if (tb.nRecvPeers > 1) {
    os << " (in-switch reduction of";
    for (int16_t i = 0; i < tb.nRecvPeers; ++i) os << (i ? "," : " ") << tb.recvPeers[i];
    os << ")";
  }
  os
     << ", nsteps=" << tb.nsteps
     << ", channelId=" << static_cast<int>(tb.channelId)
     << " }\n";

  for (uint16_t step = 0; step < tb.nsteps; ++step) {
    os << "  [" << step << "] "
      << ", redSrcOff=" << tb.reductionSrcOffsets[step]
       << "\n";
    os << "    transfer: " << tb.transfers[step] << "\n";
  }
  return os;
}

struct mscclChannelPeerInfo {
  // nchunksForPeer[i][j] represents the number of times chunks are sent in counts of j-1 for threadblock i. we do not keep counts of 0.
  int peer;
  int nchunksForPeer[MSCCL_MAX_COUNT];
  int nCountExists;
  int counts[MSCCL_MAX_COUNT];
};

// print
inline std::ostream& operator<<(std::ostream& os, const mscclChannelPeerInfo& info) {
  os << "mscclChannelPeerInfo {\n";
  os << "  peer = " << info.peer << "\n";
  os << "  nCountExists = " << info.nCountExists << "\n";

  for (int i = 0; i < info.nCountExists; ++i) {
    int count = info.counts[i];  // j-1 semantics
    os << "  count = " << count << " (chunk size = " << (count + 1) << "): ";

    os << "[";
    bool first = true;
    for (int tb = 0; tb < MSCCL_MAX_COUNT; ++tb) {
      int n = info.nchunksForPeer[tb];
      if (n > 0) {
        if (!first) os << ", ";
        os << "tb" << tb << "=" << n;
        first = false;
      }
    }
    os << "]\n";
  }

  os << "}";

  return os;
}

struct mscclChannelInfo {
  // Entries [0, nSendPeers) are the channel's unicast send peers. The parser keeps one more entry
  // at the back, the one the threadblock being parsed accumulates into, so size() is nSendPeers + 1
  // (at most MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL + 1). Likewise for the receive side.
  std::vector<struct mscclChannelPeerInfo> sendPeerInfo;
  int nSendPeers;
  std::vector<struct mscclChannelPeerInfo> recvPeerInfo;
  int nRecvPeers;
};

// print
inline std::ostream& operator<<(std::ostream& os, const mscclChannelInfo& info) {
  os << "mscclChannelInfo {\n";

  os << "  SendPeers (" << info.nSendPeers << "):\n";
  for (int i = 0; i < info.nSendPeers; ++i) {
    os << "    [" << i << "] ";
    os << info.sendPeerInfo[i] << "\n";
  }

  os << "  RecvPeers (" << info.nRecvPeers << "):\n";
  for (int i = 0; i < info.nRecvPeers; ++i) {
    os << "    [" << i << "] ";
    os << info.recvPeerInfo[i] << "\n";
  }

  os << "}";

  return os;
}

struct mscclFlag {
  uint64_t flag;
  uint64_t align[3]; // To avoid false sharing
};

// gpuId is the one that is in comm->rank
struct mscclAlgorithm {
#define MSCCL_MAX_ALGO_NAME 63
  // name of the algorithm in the XML
  char name[MSCCL_MAX_ALGO_NAME+1];
  // a flag to specify if the MSCCL algorithm is a valid one
  bool isValid;
  // the type of collective this algorithm is
  CollectiveType collectiveType;
  // inPlace collective
  int inPlace;
  // number of gpus in the group
  int ngpus;
  // max(#chunks in input, #chunks in output)
  int nchunksPerLoop;
  // the protocol that the algorithm needs to use
  int protocol;
  // the range of size in which this algorithm is performant
  int64_t minBytes; int64_t maxBytes;
  // bid is used as an index into this array; nBlocks entries, sized from the schedule by the parser
  // (it used to be a fixed MAXCHANNELS*128 threadblocks of MSCCL_MAX_NUM_STEPS steps each: 114.9 MB
  // on every GPU node whatever XML it ran).
  std::vector<struct mscclThreadBlock> mscclTBs;
  // number of channels needed by MSCCL algorithm
  int nChannels;
  // number of necessary threadblock
  int nBlocks;
  // number of threads in a threadblock
  int nThreads;
  // the arrays in this struct can be inferred from mscclTB. they are created to use NCCL API easily
  // At least nChannels entries (at most MAXCHANNELS), one per channel any threadblock uses.
  std::vector<struct mscclChannelInfo> mscclChannels;
  // number of scratch chunks that MSCCL will use
  int nScratchChunks;
  int8_t needsProxy;
  // highest gate id any of this GPU's transfers declares via netGate/netWait, or -1 if the
  // schedule uses no gates. The runtime sizes its gate vectors from this, so there is no
  // compile-time maximum to keep in sync with the emitter.
  int16_t maxNetGate;
};

// print

inline std::ostream& operator<<(std::ostream& os, const mscclAlgorithm& algo) {
  os << "mscclAlgorithm {\n";

  os << "  name           = \"" << algo.name << "\"\n";
  os << "  isValid        = " << algo.isValid << "\n";
  os << "  collectiveType = " << static_cast<int>(algo.collectiveType) << "\n";
  os << "  inPlace        = " << algo.inPlace << "\n";
  os << "  ngpus          = " << algo.ngpus << "\n";
  os << "  nchunksPerLoop = " << algo.nchunksPerLoop << "\n";
  os << "  protocol       = " << algo.protocol << "\n";
  os << "  minBytes       = " << algo.minBytes << "\n";
  os << "  maxBytes       = " << algo.maxBytes << "\n";
  os << "  nThreads       = " << algo.nThreads << "\n";
  os << "  nScratchChunks = " << algo.nScratchChunks << "\n";
  os << "  needsProxy     = " << static_cast<int>(algo.needsProxy) << "\n";

  os << "\n  ThreadBlocks (" << algo.nBlocks << "):\n";
  for (int bid = 0; bid < algo.nBlocks; ++bid) {
    os << "    [bid " << bid << "]\n";
    os << algo.mscclTBs[bid] << "\n";
  }

  os << "\n  Channels (" << algo.nChannels << "):\n";
  for (int ch = 0; ch < algo.nChannels; ++ch) {
    os << "    [channel " << ch << "]\n";
    os << algo.mscclChannels[ch] << "\n";
  }

  os << "}";

  return os;
}


// Only related MSCCL algorithm elements necessary for a threadblock
struct mscclSharedMemoryInfo {
  struct mscclThreadBlock mscclTB;
  volatile struct mscclFlag* flags;
  void* scratchBuffer;
  int nchunksPerLoop;
  int8_t needsFence;
  uint32_t workIndex;
};

// All MSCCL algorithm info that will be in ncclDevComm
struct mscclDevCommInfo {
  struct mscclAlgorithm mscclAlgos[MSCCL_MAX_NUM_ALGOS];
  int8_t needsFence; // a global flag to indicate whether we need to have a fence for any of the MSCCL algos
  // allocate enough MSCCL flags (MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL * MAXCHANNELS) to synchronize across thread blocks
  struct mscclFlag* flags;
  // declaration for scratchBuffer. This is only to be accessed by the host
  void* scratchBuffer;
};

struct mscclRegistration {
  int algoIndex;
  int64_t minBytes;
  int64_t maxBytes;
  int protocol;
};

// All MSCCL algorithm info that will be in ncclComm
struct mscclHostCommInfo {
  int numberOfMSCCLAlgorithms;
  mscclDevCommInfo mscclDevComm;
  size_t scratchBufferSize;

  // registered algorithms
  struct mscclRegistration *mscclRegistrations;
  int nMscclRegistrations;

  int inMSCCLConnectionSetupPhase;
  uint32_t workIndex;
  int flagsNeedReset;
};
}
#endif
