#include "algo_topology.h"
#ifdef HAVE_LIBXML2
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xmlreader.h>
#endif
#include "json.hpp"
#include "ns3/switch-node.h"
#include "ns3/qbb-channel.h"
#include "ns3/global-value.h"
#include "ns3/boolean.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <vector>
#include <map>
#include <set>
#include <utility>

namespace ns3
{
	NS_LOG_COMPONENT_DEFINE("AlgoTopo");

	// Opt-in (--MscclInPlace=1): honour an XML's inplace="1". Off, every XML runs as written, as
	// before; many older inputs are raw ncclize files that say inplace="1" without meaning it.
	static GlobalValue g_mscclInPlace("MscclInPlace",
		"Run XMLs marked inplace=\"1\" in place (allgather, reduce_scatter): references to the "
		"input/output alias are redirected to the output side",
		BooleanValue(false), MakeBooleanChecker());
	#ifdef HAVE_LIBXML2
	#define XML_GET_PROP_STR(node, prop, out)                    \
  do {                                                       \
    xmlChar* v = xmlGetProp(node, BAD_CAST prop);            \
    if (!v) return AlgoParseResult::XML_PARSE_ERROR;                         \
    out = (const char*)v;                                    \
  } while (0)

	#define XML_GET_PROP_INT(node, prop, out)                    \
  do {                                                       \
    xmlChar* v = xmlGetProp(node, BAD_CAST prop);            \
    if (!v) return AlgoParseResult::XML_PARSE_ERROR;                         \
    out = atoi((const char*)v);                              \
    xmlFree(v);                                              \
  } while (0)
	#else

	#define XML_GET_PROP_STR(node, prop, out) \
	do { \
		NS_FATAL_ERROR("XML support not enabled"); \
	} while (0)

	#define XML_GET_PROP_INT(node, prop, out) \
	do { \
		NS_FATAL_ERROR("XML support not enabled"); \
	} while (0)
	#endif

	// See the declaration: keeps json.hpp out of algo_topology.h.
	struct AlgoTopology::JsonDoc {
		const nlohmann::json& root;
	};

	AlgoTopology::AlgoTopology(){}

	AlgoTopology::AlgoTopology(NodeContainer& gpuNodes): m_gpuNodes(gpuNodes){}

	AlgoTopology::AlgoTopology(NodeContainer& gpuNodes, NodeContainer& switchNodes): m_gpuNodes(gpuNodes), m_switchNodes(switchNodes){}

	AlgoTopology::~AlgoTopology(){}

	int AlgoTopology::GetNGpuNodes(){
		return m_gpuNodes.GetN();
	}

	Ptr<Node> AlgoTopology::GetGpuNode(int i){
		// ns3 native .Geti() does not perform bound check
		if (i < 0 || (uint32_t) i >= m_gpuNodes.GetN()){
			NS_LOG_ERROR("Accessing out-of-range index " << i << " on AlgoTopology with " << m_gpuNodes.GetN() << " gpu nodes.");
			return nullptr;
		}
		return m_gpuNodes.Get(i);
	}

	int AlgoTopology::GetNSwitchNodes(){
		return m_switchNodes.GetN();
	}

	Ptr<Node> AlgoTopology::GetSwitchNode(int i){
		if (i < 0 || (uint32_t) i >= m_switchNodes.GetN()){
			NS_LOG_ERROR("Accessing out-of-range index " << i << " on AlgoTopology with " << m_switchNodes.GetN() << " switch nodes.");
			return nullptr;
		}
		return m_switchNodes.Get(i);
	}

	AlgoParseResult mscclGetBufferType(const char* str, uint8_t* output){
  	if (strcmp(str, "i") == 0){
    	*output = MSCCL_INPUT_BUFFER;
  	} else if (strcmp(str, "o") == 0) {
    	*output = MSCCL_OUTPUT_BUFFER;
  	} else if (strcmp(str, "s") == 0) {
    	*output = MSCCL_SCRATCH_BUFFER;
  	} else {
    NS_LOG_WARN("type of buffer is not supported: " << str);
    	return AlgoParseResult::INVALID_USE_ERROR;
  	}
  	return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	AlgoParseResult mscclCheckBufferBounds(int bufferType, int offset, int nInputChunks, int nOutputChunks, int nScratchChunks, int cnt){
		// The last chunk touched. Only variable-size collectives pass a cnt; the rest check the first
		// chunk alone, as they always have. -1 is "no offset".
		const int last = offset < 0 ? offset : offset + cnt - 1;
  	if (bufferType == MSCCL_INPUT_BUFFER){
    	if (offset < -1 || last >= nInputChunks){
      	NS_LOG_WARN("Incorrect offset set for input buffer: offset: " << offset << ", maximum allowed: " << nInputChunks);
      return AlgoParseResult::INVALID_USE_ERROR;
    }
  	} else if (bufferType == MSCCL_OUTPUT_BUFFER){
    	if (offset < -1 || last >= nOutputChunks){
      	NS_LOG_WARN("Incorrect offset set for output buffer: offset: " << offset << ", maximum allowed: " << nOutputChunks);
      	return AlgoParseResult::INVALID_USE_ERROR;
   		}
  	} else if (bufferType == MSCCL_SCRATCH_BUFFER){
    	if (offset < -1 || last >= nScratchChunks){
      	NS_LOG_WARN("Incorrect offset set for scratch buffer: offset: " << offset << ", maximum allowed: " << nScratchChunks);
      	return AlgoParseResult::INVALID_USE_ERROR;
    	}
  	}
  	return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	#ifdef HAVE_LIBXML2
	// Refuses a variable-size collective's XML. On stderr because an optimized build compiles out
	// NS_LOG_UNCOND too, which would leave only "error code 4".
	static AlgoParseResult RefuseXml(const std::string& why){
		std::cerr << "Algorithm XML: " << why << std::endl;
		return AlgoParseResult::INVALID_USE_ERROR;
	}

	// Strict integer list for the <tb> send/recv attributes: comma-separated, each token a whole
	// base-10 integer (surrounding blanks allowed), no empty tokens. These used to go through
	// atoi, which reads a multicast's send="2,3" as 2 and silently drops every other receiver --
	// the run then hangs on the receivers that never get their bytes.
	static bool ParseIntList(const char* text, std::vector<int>& out){
		out.clear();
		const std::string s(text);
		size_t start = 0;
		while (true){
			const size_t comma = s.find(',', start);
			const std::string tok = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
			const char* b = tok.c_str();
			char* end = nullptr;
			const long v = strtol(b, &end, 10);
			if (end == b) return false; // empty token or not a number
			while (*end == ' ' || *end == '\t') ++end;
			if (*end != '\0') return false;
			out.push_back((int) v);
			if (comma == std::string::npos) break;
			start = comma + 1;
		}
		return !out.empty();
	}

	// Post-parse validation of one GPU's network gates (see mscclTransfer::netGate/netWait).
	// Gates are node-local, so this runs once per <gpu> after all of its threadblocks are read.
	// Also records mscclAlgo->maxNetGate, which is what the runtime sizes its gate vectors from.
	static AlgoParseResult ValidateNetGates(struct mscclAlgorithm* algo, int gpuId){
		algo->maxNetGate = MSCCL_GATE_NONE;
		// gate id -> the (bid, sid) that declares it. A gate has exactly one owner; two owners
		// would make "the gate is open" mean whichever message completed first.
		std::map<int16_t, std::pair<int, int>> owner;
		for (int bid = 0; bid < algo->nBlocks; ++bid){
			struct mscclThreadBlock* tb = &algo->mscclTBs[bid];
			for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
				int16_t gate = tb->transfers[sid].netGate;
				if (gate == MSCCL_GATE_NONE) continue;
				auto existing = owner.find(gate);
				if (existing != owner.end()){
					NS_LOG_WARN("MSCCL: gate " << gate << " on GPU (" << gpuId << ") is declared by two ops: tb "
						<< existing->second.first << " step " << existing->second.second << " and tb " << bid
						<< " step " << sid << ". A gate must have exactly one owner.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				owner[gate] = {bid, (int)sid};
				if (gate > algo->maxNetGate) algo->maxNetGate = gate;
			}
		}

		// Every gate waited on must be owned by some op, or the waiter hangs forever.
		for (int bid = 0; bid < algo->nBlocks; ++bid){
			struct mscclThreadBlock* tb = &algo->mscclTBs[bid];
			for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
				int16_t gate = tb->transfers[sid].netWait;
				if (gate == MSCCL_GATE_NONE) continue;
				if (owner.find(gate) == owner.end()){
					NS_LOG_WARN("MSCCL: tb " << bid << " step " << sid << " on GPU (" << gpuId << ") waits on gate "
						<< gate << ", which no op declares via netgate. The threadblock would never run.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (gate > algo->maxNetGate) algo->maxNetGate = gate;
			}
		}

		if (owner.empty()) return AlgoParseResult::ALGO_PARSE_SUCCESS;

		// The runtime allocates its gate vectors densely up to maxNetGate, so a typo'd id would
		// otherwise cost real memory on every node. Nothing needs ids this large: one gate per
		// wave boundary per GPU is single digits in practice.
		if (algo->maxNetGate > MSCCL_MAX_GATE_ID){
			NS_LOG_WARN("MSCCL: gate id " << algo->maxNetGate << " on GPU (" << gpuId << ") exceeds the largest supported gate id (" << MSCCL_MAX_GATE_ID << ").");
			return AlgoParseResult::INVALID_USE_ERROR;
		}

		// Cycle check over intra-tb step order plus wait->owner edges. Rather than a DFS over
		// the edge set, replay the schedule under gate ordering alone: advance every tb as far
		// as its gates allow, opening a gate once its owning step is passed, until no tb moves.
		// A cycle is exactly the case where some tb is still parked once nothing can progress --
		// and the stall point names the tb and gate, which a DFS would not.
		std::set<int16_t> open;
		std::vector<uint16_t> ptr(algo->nBlocks, 0);
		bool progress = true;
		while (progress){
			progress = false;
			for (int bid = 0; bid < algo->nBlocks; ++bid){
				struct mscclThreadBlock* tb = &algo->mscclTBs[bid];
				while (ptr[bid] < tb->nsteps){
					struct mscclTransfer* tran = &tb->transfers[ptr[bid]];
					if (tran->netWait != MSCCL_GATE_NONE && open.find(tran->netWait) == open.end()) break;
					if (tran->netGate != MSCCL_GATE_NONE) open.insert(tran->netGate);
					ptr[bid]++;
					progress = true;
				}
			}
		}
		for (int bid = 0; bid < algo->nBlocks; ++bid){
			struct mscclThreadBlock* tb = &algo->mscclTBs[bid];
			if (ptr[bid] < tb->nsteps){
				NS_LOG_WARN("MSCCL: gate cycle on GPU (" << gpuId << "): tb " << bid << " is stuck at step "
					<< ptr[bid] << " waiting on gate " << tb->transfers[ptr[bid]].netWait
					<< ", which can never open. The schedule would deadlock silently.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
		}
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}
	#endif

	// Post-parse validation of one GPU's network dependences (see mscclTransfer::netDepBid).
	// Every reference must name a real step of a real threadblock on this same GPU, and that
	// step must be a transfer: a send, which ends with its network completion, or a receive,
	// which ends when its bytes land (netDepOnRecv). A local copy or reduction paces nothing.
	//
	// netdeps is a step in the runtime's GLOBAL numbering, the one depid/deps and the published
	// flags use (CollectivesApplication::TryScheduleNextStep / StepCompletionCallback): every XML
	// step counts, including the nops the parser folds into the next transfer as extra
	// dependences and the `re` steps it fuses into one. So it names transfer i exactly when it
	// equals that transfer's global step, computed here with the runtime's own increments.
	// Without nops or fused reductions the two numberings coincide.
	// Each transfer's global step, in order. Every transfer advances the count by at least one, so
	// the list is strictly increasing.
	static std::vector<int16_t> GlobalStepsOfTransfers(const struct mscclThreadBlock* tb){
		std::vector<int16_t> out(tb->nsteps);
		int32_t g = -1;
		for (uint16_t i = 0; i < tb->nsteps; ++i){
			const struct mscclTransfer& t = tb->transfers[i];
			g += 1 + (t.numDependences > 0 ? t.numDependences - 1 : 0)
				+ (t.type == MSCCL_REDUCE && t.numReductions > 0 ? t.numReductions - 1 : 0);
			out[i] = (int16_t) g;
		}
		return out;
	}
	// The transfer whose global step is `step`, or -1 if a folded nop or fused re holds it.
	static int TransferAtGlobalStep(const std::vector<int16_t>& globalSteps, int16_t step){
		auto it = std::lower_bound(globalSteps.begin(), globalSteps.end(), step);
		return (it != globalSteps.end() && *it == step) ? (int) (it - globalSteps.begin()) : -1;
	}
	// The same holds for an NVLink ordering gate (mscclTransfer::nvDepBid), whose nvdeps counts
	// steps the same way.
	static AlgoParseResult ValidateSendGates(struct mscclAlgorithm* algo, int gpuId){
		// Computed once per threadblock that is depended on: the count is a running sum, and a
		// 1000-step threadblock can be the target of a thousand dependences.
		std::vector<std::vector<int16_t>> globalSteps(algo->nBlocks);
		std::vector<bool> haveGlobalSteps(algo->nBlocks, false);
		// Whether (depBid, depStep) names a send of this GPU, or a receive if `onRecv` is given,
		// which then says which of the two it is; says what is wrong if not.
		auto namesSend = [&](int bid, uint16_t sid, const char* what, int16_t depBid, int16_t depStep, bool* onRecv){
			if (depBid < 0 || depBid >= algo->nBlocks){
				NS_LOG_WARN("MSCCL: tb " << bid << " step " << sid << " on GPU (" << gpuId
					<< ") has " << what << " on threadblock " << depBid
					<< ", which does not exist on this GPU (" << algo->nBlocks << " threadblocks).");
				return false;
			}
			struct mscclThreadBlock* dep = &algo->mscclTBs[depBid];
			if (!haveGlobalSteps[depBid]){
				globalSteps[depBid] = GlobalStepsOfTransfers(dep);
				haveGlobalSteps[depBid] = true;
			}
			const int depSid = (depStep < 0) ? -1 : TransferAtGlobalStep(globalSteps[depBid], depStep);
			if (depSid < 0){
				NS_LOG_WARN("MSCCL: tb " << bid << " step " << sid << " on GPU (" << gpuId
					<< ") has " << what << " on step " << depStep << " of threadblock "
					<< depBid << ", which is not one of its " << dep->nsteps << " transfers' steps"
					<< " (counting the nop and fused re steps folded into them).");
				return false;
			}
			// Only send-bearing ops signal network completion (MscclChannel::OnRdmaSendComplete);
			// a step that receives and sends counts as a send.
			uint8_t t = dep->transfers[depSid].type;
			const bool sends = (t == MSCCL_SEND || t == MSCCL_RECV_COPY_SEND
				|| t == MSCCL_RECV_REDUCE_SEND || t == MSCCL_RECV_REDUCE_COPY_SEND);
			const bool receives = (t == MSCCL_RECV || t == MSCCL_RECV_REDUCE_COPY);
			if (onRecv) *onRecv = receives;
			if (sends || (onRecv && receives)) return true;
			NS_LOG_WARN("MSCCL: tb " << bid << " step " << sid << " on GPU (" << gpuId
				<< ") has " << what << " on tb " << depBid << " step " << depStep
				<< ", which is not a send" << (onRecv ? " or a receive" : "") << " (type " << (int) t << ").");
			return false;
		};
		for (int bid = 0; bid < algo->nBlocks; ++bid){
			struct mscclThreadBlock* tb = &algo->mscclTBs[bid];
			for (uint16_t sid = 0; sid < tb->nsteps; ++sid){
				struct mscclTransfer* tran = &tb->transfers[sid];
				if (tran->netDepBid != MSCCL_NETDEP_NONE
					&& !namesSend(bid, sid, "a network dependence", tran->netDepBid, tran->netDepStep, &tran->netDepOnRecv))
					return AlgoParseResult::INVALID_USE_ERROR;
				if (tran->nvDepBid != MSCCL_NVDEP_NONE
					&& !namesSend(bid, sid, "an NVLink ordering gate", tran->nvDepBid, tran->nvDepStep, nullptr))
					return AlgoParseResult::INVALID_USE_ERROR;
			}
		}
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	AlgoParseResult AlgoTopology::ParseAlgoXml(const char* file_path){
		// NOTE: entire method makes use of libxml2-dev being installed
		#ifdef HAVE_LIBXML2
		// A re-parse replaces the algorithm wholesale, so stale endpoints from a previous XML
		// must not survive to be joined against the next switch JSON.
		m_flowEndpoints.clear();
		m_nNetDeps = 0;
		m_nNvlinkDeps = 0;
		m_nPacingDeps = 0;
		m_nRemoteDeps = 0;
		m_nRemoteNotifies = 0;
		m_remoteWaits.clear();
		std::map<std::pair<int, int>, int> remoteNotifiesPerPair; // (notifier, waiter) -> per pass
		std::set<std::string> unknownStepAttrs;
		m_nSendSteps = 0;
		m_nMulticastBlocks = 0;
		m_nMulticastSendSteps = 0;
		m_nMergeBlocks = 0;
		m_nMergeRecvSteps = 0;
		m_reduceTrees.clear();
		std::map<uint32_t, std::set<std::pair<uint32_t, int>>> flowSenders; // flow id -> (sending GPU, channel)
		// Per-connection traffic, keyed (sender, receiver, channel), collected over every GPU so
		// the two ends of each connection can be compared once all are parsed. The runtime
		// matches arriving bytes to posted recvs by position on (sender, channel) alone, so a
		// count disagreement silently misplaces data rather than failing. For a multicast that
		// check is the only thing standing between a malformed XML and a hang, so it is fatal
		// there; for unicast it is reported but left non-fatal, as it always has been.
		struct SendUse {
			int bid; std::vector<int16_t> group; int steps; long cnt; uint32_t flowId;
			std::set<uint32_t> flowIds; int stepsWithId; // every send step's id, for in-switch reductions
		};
		struct RecvUse {
			int steps = 0; long cnt = 0; std::set<uint32_t> flowIds;
			int tbs = 0;                   // receiving threadblocks on this connection
			int mergedBid = -1;            // the in-switch reduction's tb, if one receives on it
			std::vector<int16_t> merged;   // ...and its contributor set
		};
		std::map<std::tuple<int, int, int>, std::vector<SendUse>> sendUses;
		std::map<std::tuple<int, int, int>, RecvUse> recvUses;
		int nRanks = GetNGpuNodes();
		// Streamed rather than read whole: the reader holds the <algo> element (attributes only)
		// and one <gpu> subtree at a time, expanded in full when the loop below reaches it and
		// freed as the reader moves to its next sibling. The per-GPU code walks that subtree as it
		// walked the whole document's, in the same order. A whole-file DOM costs about 21x the
		// file (23.5 GB for a 1.1 GB schedule); this costs one GPU's share of it.
		std::unique_ptr<xmlTextReader, void (*)(xmlTextReaderPtr)> reader(
			xmlReaderForFile(file_path, NULL, 0), xmlFreeTextReader);
		if (!reader) return AlgoParseResult::FILE_READ_ERROR;
		xmlTextReaderPtr rd = reader.get();
		int readRc;
		while ((readRc = xmlTextReaderRead(rd)) == 1 && xmlTextReaderNodeType(rd) != XML_READER_TYPE_ELEMENT) {}
		if (readRc != 1) return AlgoParseResult::FILE_READ_ERROR;

  	xmlNodePtr root = xmlTextReaderCurrentNode(rd);
  	if (!root || xmlStrcmp(root->name, BAD_CAST "algo") != 0)
    	return AlgoParseResult::XML_PARSE_ERROR;

	  /* ---- Parse shared algo attributes ---- */
  	const char* name;
		//const char* protocol;
  	XML_GET_PROP_STR(root, "name", name);
		//XML_GET_PROP_STR(root, "proto", protocol);
		int ngpus;
  	XML_GET_PROP_INT(root, "ngpus", ngpus);
  	if (ngpus != nRanks) return AlgoParseResult::XML_PARSE_ERROR;
		int nChannels;
		int nChunksPerLoop;
  	XML_GET_PROP_INT(root, "nchannels", nChannels);
  	XML_GET_PROP_INT(root, "nchunksperloop", nChunksPerLoop);
		// Every channel's state is held per GPU, up to MAXCHANNELS (see mscclAlgorithm::mscclChannels).
		if (nChannels < 0 || nChannels > MAXCHANNELS){
			NS_LOG_WARN("MSCCL: nchannels (" << nChannels << ") must be between 0 and " << MAXCHANNELS << ".");
			return AlgoParseResult::INVALID_USE_ERROR;
		}
		// Reset per-parse algorithm summary captured for the topo-driven helper/tester paths.
		m_nChannels = nChannels;
		m_nChunksPerLoop = nChunksPerLoop;
		m_nInputChunks = 0;
		m_layout.reset();
		m_nScratchChunks = 0;
		m_activeGpuIds.clear();
		m_dataGpuIds.clear();
		m_relayGpuIds.clear();
		const char*  collectiveType;
		CollectiveType collType;
		XML_GET_PROP_STR(root, "coll", collectiveType);
		m_collName = collectiveType;
		//int inputNChunksMultiplier = 1;
  	//int outputNChunksMultiplier = 1;
  	if (strcmp(collectiveType, "allreduce") == 0){
    	collType = CollectiveType::ALLREDUCE;
	  } else if (strcmp(collectiveType, "allgather") == 0){
			collType = CollectiveType::ALLGATHER;
	 //   inputNChunksMultiplier = nRanks;
  	} else if (strcmp(collectiveType, "reduce") == 0){
  		collType = CollectiveType::REDUCE;
	  } else if (strcmp(collectiveType, "broadcast") == 0){
			collType = CollectiveType::BROADCAST;
	  } else if (strcmp(collectiveType, "alltoall") == 0){
			collType = CollectiveType::ALLTOALL;
	  } else if (strcmp(collectiveType, "reduce_scatter") == 0 || strcmp(collectiveType, "reducescatter") == 0){
			// "reducescatter" is the executor's spelling (msccl_parser.cc parses only that one);
			// "reduce_scatter" is ncclize's. Both name the same collective.
 			collType = CollectiveType::REDUCESCATTER;
		//	outputNChunksMultiplier = nRanks;
	  } else if (strcmp(collectiveType, "custom") == 0){
			collType = CollectiveType::CUSTOM;
	  } else if (strcmp(collectiveType, "allgatherv") == 0){
			collType = CollectiveType::ALLGATHERV;
	  } else if (strcmp(collectiveType, "alltoallv") == 0){
			collType = CollectiveType::ALLTOALLV;
	  } else if (strcmp(collectiveType, "reduce_scatterv") == 0){
			collType = CollectiveType::REDUCESCATTERV;
	  } else {
			NS_LOG_WARN("MSCCL: collective type " << collectiveType << " is not supported.");
    	return AlgoParseResult::INVALID_USE_ERROR;
  	}

		// A variable-size collective: every chunk has `chunkbytes` bytes and each GPU its own number of
		// them, which the layout file next to the XML describes.
		if (collType == CollectiveType::ALLGATHERV || collType == CollectiveType::ALLTOALLV
			|| collType == CollectiveType::REDUCESCATTERV){
			CollectiveLayout layout;
			std::string err;
			if (!LoadCollectiveLayout(std::string(file_path) + ".layout.json", m_collName, layout, err)) return RefuseXml(err);
			xmlChar* v = xmlGetProp(root, BAD_CAST "chunkbytes");
			if (!v) return RefuseXml(m_collName + " without a chunkbytes attribute.");
			const double chunkBytes = strtod((const char*) v, nullptr);
			xmlFree(v);
			if (chunkBytes != layout.chunkBytes){
				std::ostringstream o;
				o << "its chunks are " << chunkBytes << " bytes, its layout's " << layout.chunkBytes << "; the two files are not from one solve.";
				return RefuseXml(o.str());
			}
			m_layout = std::move(layout);
		}
		std::set<int> gpusInXml;

		// In place (inplace="1" and --MscclInPlace=1; see g_mscclInPlace): the executor makes the output and the
		// input one buffer. An AllGather's input chunk j is output chunk rank*C + j; a
		// ReduceScatter's output chunk j is input chunk rank*C + j (C = nchunksperloop / ngpus).
		// The parser redirects every step's reference to such a cell to the OUTPUT side of the
		// alias, so the run, the buffers and the tester are those of an out-of-place call; the
		// tester already seeds each rank's own output cells with its input. Timing is unaffected:
		// only local buffer names change.
		bool inPlace = false;
		{
			BooleanValue on;
			g_mscclInPlace.GetValue(on);
			xmlChar* v = on.Get() ? xmlGetProp(root, BAD_CAST "inplace") : nullptr;
			if (v){ inPlace = atoi((const char*) v) == 1; xmlFree(v); }
		}
		if (inPlace && collType != CollectiveType::ALLGATHER && collType != CollectiveType::REDUCESCATTER){
			NS_LOG_WARN("MSCCL: in-place " << collectiveType << " is not supported (only allgather and reduce_scatter).");
			return AlgoParseResult::INVALID_USE_ERROR;
		}
		const int perRank = nChunksPerLoop / ngpus;
		// rank's cell (buf, off .. off+cnt) -> its output-side alias; false if it straddles one.
		auto alias = [&](int rank, uint8_t& buf, int& off, int cnt) -> bool {
			if (!inPlace || buf != MSCCL_INPUT_BUFFER) return true;
			if (collType == CollectiveType::ALLGATHER){
				buf = MSCCL_OUTPUT_BUFFER;
				off += rank * perRank;
				return true;
			}
			const int lo = rank * perRank, hi = lo + perRank;
			if (off >= lo && off + cnt <= hi){
				buf = MSCCL_OUTPUT_BUFFER;
				off -= lo;
				return true;
			}
			return off + cnt <= lo || off >= hi;
		};

  	/* ---- Iterate over <gpu> nodes ---- */
		// Each turn moves the reader to the next <gpu> child of <algo> -- past the previous one's
		// subtree, which that frees -- and expands it. Anything else at depth 1 is skipped, as the
		// DOM walk skipped it.
  	for (xmlNodePtr gpu = nullptr;;) {
			readRc = gpu ? xmlTextReaderNext(rd) : xmlTextReaderRead(rd);
			while (readRc == 1 && !(xmlTextReaderNodeType(rd) == XML_READER_TYPE_ELEMENT && xmlTextReaderDepth(rd) == 1
				&& xmlStrcmp(xmlTextReaderConstName(rd), BAD_CAST "gpu") == 0))
				readRc = xmlTextReaderRead(rd);
			if (readRc < 0) return AlgoParseResult::FILE_READ_ERROR;
			if (readRc == 0) break;
			gpu = xmlTextReaderExpand(rd);
			if (!gpu) return AlgoParseResult::FILE_READ_ERROR;

    	int gpuId, iChunks, oChunks, sChunks;
    	XML_GET_PROP_INT(gpu, "id", gpuId);
    	XML_GET_PROP_INT(gpu, "i_chunks", iChunks);
		// An in-place AllGather may declare no input chunks (its input lives in its output, as
		// ForestColl writes it); its per-rank input is still C chunks, not a relay's none.
		if (inPlace && collType == CollectiveType::ALLGATHER && iChunks == 0) iChunks = perRank;
    	XML_GET_PROP_INT(gpu, "o_chunks", oChunks);
    	XML_GET_PROP_INT(gpu, "s_chunks", sChunks);
			gpusInXml.insert(gpuId);
			if (m_layout){
				auto it = m_layout->gpus.find(gpuId);
				const int wantIn = it == m_layout->gpus.end() ? 0 : it->second.inputChunks;
				const int wantOut = it == m_layout->gpus.end() ? 0 : it->second.outputChunks;
				if (iChunks != wantIn || oChunks != wantOut){
					std::ostringstream o;
					o << "GPU " << gpuId << " has i_chunks " << iChunks << " and o_chunks " << oChunks << ", its layout "
						<< wantIn << " and " << wantOut << "; the two files are not from one solve.";
					return RefuseXml(o.str());
				}
			}

			Ptr<GPU> gpuNode = DynamicCast<GPU, Node>(GetGpuNode(gpuId));
			if (!gpuNode) return AlgoParseResult::INVALID_USE_ERROR;
			if (gpuNode->GetId() != static_cast<uint32_t>(gpuId)) NS_FATAL_ERROR("Node Id mismatch; double check node initialization order.");

			struct mscclAlgorithm* mscclAlgo = gpuNode->GetAlgo();
			// Value-initialized: every scalar is 0, as the memset of the fixed-size struct left them,
			// and the schedule-sized arrays start empty and are grown below.
			*mscclAlgo = mscclAlgorithm{};
			mscclAlgo->mscclChannels.resize(nChannels);
			{
				int nTbs = 0;
				for (xmlNodePtr tb = gpu->children; tb; tb = tb->next)
					if (tb->type == XML_ELEMENT_NODE && xmlStrcmp(tb->name, BAD_CAST "tb") == 0) ++nTbs;
				mscclAlgo->mscclTBs.reserve(std::min(nTbs, MSCCL_MAX_NUM_THREAD_BLOCKS));
			}
  		mscclAlgo->isValid = false;
    	mscclAlgo->nScratchChunks = sChunks;
			mscclAlgo->ngpus=ngpus;
			mscclAlgo->nChannels= nChannels;
			mscclAlgo->nchunksPerLoop=nChunksPerLoop;
	  	strncpy(mscclAlgo->name, name, MSCCL_MAX_ALGO_NAME);
			mscclAlgo->collectiveType = collType;

			// static: MSCCL_MAX_NUM_THREAD_BLOCKS ints (128 KB) would sit on the stack once per GPU parsed
			static int blockExists[MSCCL_MAX_NUM_THREAD_BLOCKS];
      memset(blockExists, 0, sizeof(blockExists));

    	/* ---- Iterate over <tb> ---- */
    	for (xmlNodePtr tb = gpu->children; tb; tb = tb->next) {
      	if (tb->type != XML_ELEMENT_NODE) continue;
      	if (xmlStrcmp(tb->name, BAD_CAST "tb") != 0) continue;
				int bid, recvpeer, sendpeer, channelId;
        XML_GET_PROP_INT(tb, "id", bid);
        // send may list several receivers (switch multicast), and recv several contributors (an
        // in-switch reduction, the mirror: the switches sum the contributors' streams into one).
        // Both are parsed strictly -- see ParseIntList for what atoi used to do to "2,3".
        std::vector<int> sendPeerList;
        std::vector<int> recvPeerList;
        {
          xmlChar* recvProp = xmlGetProp(tb, BAD_CAST "recv");
          xmlChar* sendProp = xmlGetProp(tb, BAD_CAST "send");
          if (!recvProp || !sendProp){
            if (recvProp) xmlFree(recvProp);
            if (sendProp) xmlFree(sendProp);
            return AlgoParseResult::XML_PARSE_ERROR;
          }
          const std::string recvRaw((const char*)recvProp), sendRaw((const char*)sendProp);
          xmlFree(recvProp);
          xmlFree(sendProp);
          std::vector<int>& recvList = recvPeerList;
          if (!ParseIntList(recvRaw.c_str(), recvList)){
            NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " has recv=\"" << recvRaw
              << "\"; expected one rank, -1, or a comma-separated list of contributor ranks (in-switch reduction).");
            return AlgoParseResult::INVALID_USE_ERROR;
          }
          if (!ParseIntList(sendRaw.c_str(), sendPeerList)){
            NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " has send=\"" << sendRaw
              << "\"; expected one rank, -1, or a comma-separated list of receiver ranks (multicast).");
            return AlgoParseResult::INVALID_USE_ERROR;
          }
          if (recvList.size() == 1){
            recvpeer = recvList[0];
          } else {
            // An in-switch reduction: one merged stream from every listed contributor. Validated
            // in full here, as a multicast's receivers are below, since the single-peer checks
            // further down cannot see the list.
            std::sort(recvList.begin(), recvList.end());
            for (size_t i = 0; i < recvList.size(); ++i){
              const int p = recvList[i];
              if (p < 0 || p >= ngpus || p == gpuId || (i > 0 && p == recvList[i - 1])){
                NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " has recv=\"" << recvRaw
                  << "\"; an in-switch reduction's contributors must be distinct ranks of other GPUs in [0, " << ngpus << ").");
                return AlgoParseResult::INVALID_USE_ERROR;
              }
            }
            if (recvList.size() > MSCCL_MAX_MULTICAST_PEERS){
              NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " merges "
                << recvList.size() << " contributors; at most " << MSCCL_MAX_MULTICAST_PEERS << " are supported.");
              return AlgoParseResult::INVALID_USE_ERROR;
            }
            if (sendRaw != "-1"){
              // A merged receive is a pure receive: forwarding the sum (rrs/rcs on a merged
              // stream) is not something ncclize emits, and nothing here would model it.
              NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " has recv=\"" << recvRaw
                << "\" and send=\"" << sendRaw << "\"; an in-switch reduction's threadblock must have send=\"-1\".");
              return AlgoParseResult::INVALID_USE_ERROR;
            }
            recvpeer = MSCCL_PEER_MULTICAST;
          }
          if (sendPeerList.size() == 1){
            sendpeer = sendPeerList[0];
          } else {
            // A multicast: every receiver must be a real, distinct, other GPU. The single-peer
            // checks below cannot see the list, so it is validated here in full.
            std::sort(sendPeerList.begin(), sendPeerList.end());
            for (size_t i = 0; i < sendPeerList.size(); ++i){
              const int p = sendPeerList[i];
              if (p < 0 || p >= ngpus || p == gpuId || (i > 0 && p == sendPeerList[i - 1])){
                NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " has send=\"" << sendRaw
                  << "\"; a multicast's receivers must be distinct ranks of other GPUs in [0, " << ngpus << ").");
                return AlgoParseResult::INVALID_USE_ERROR;
              }
            }
            if (sendPeerList.size() > MSCCL_MAX_MULTICAST_PEERS){
              NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " multicasts to "
                << sendPeerList.size() << " receivers; at most " << MSCCL_MAX_MULTICAST_PEERS << " are supported.");
              return AlgoParseResult::INVALID_USE_ERROR;
            }
            sendpeer = MSCCL_PEER_MULTICAST;
          }
        }
        XML_GET_PROP_INT(tb, "chan", channelId);
        if (bid < 0){
          NS_LOG_WARN("MSCCL: bid must be not negative. bid " << bid);
          return AlgoParseResult::INVALID_USE_ERROR;
        }
				if (bid >= MSCCL_MAX_NUM_THREAD_BLOCKS){
					NS_LOG_WARN("MSCCL: too many thread blocks are requested. Max thread blocks: " << MSCCL_MAX_NUM_THREAD_BLOCKS);
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				// MSCCL_MAX_THREAD_BLOCK_ID is MSCCL_MAX_NUM_THREAD_BLOCKS - 1 (see msccl.h), so this
				// is currently redundant with the bound above; kept as a separate check since the two
				// aren't guaranteed to stay numerically identical if either is retuned independently.
				if (bid > MSCCL_MAX_THREAD_BLOCK_ID){
					NS_LOG_WARN("MSCCL: thread block id (" << bid << ") on GPU (" << gpuId << ") exceeds the largest representable id (" << MSCCL_MAX_THREAD_BLOCK_ID << ").");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (blockExists[bid]){
					NS_LOG_WARN("MSCCL: duplicate thread block id " << bid << "for MSCCL.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				blockExists[bid] = 1;
				if (bid >= (int) mscclAlgo->mscclTBs.size()) mscclAlgo->mscclTBs.resize(bid + 1);

				if (recvpeer == gpuId || sendpeer == gpuId){
					NS_LOG_WARN("MSCCL: peer (" << recvpeer << ", " << sendpeer << ") and gpu id (" << gpuId << ") must be different.");
					return INVALID_USE_ERROR;
				}
				struct mscclThreadBlock* sTB = &mscclAlgo->mscclTBs[bid];
				sTB->nsteps = 0;
				{
					// Every per-step array is indexed by a counter that moves at most once per <step>,
					// so the step count bounds them all (remoteNotifyRank, packed, grows as it fills).
					size_t nXmlSteps = 0;
					for (xmlNodePtr c = tb->children; c; c = c->next)
						if (c->type == XML_ELEMENT_NODE && xmlStrcmp(c->name, BAD_CAST "step") == 0) ++nXmlSteps;
					sTB->transfers.assign(nXmlSteps, mscclTransfer{});
					sTB->dependentBid.assign(nXmlSteps, 0);
					sTB->dependentStep.assign(nXmlSteps, 0);
					sTB->dependentPacing.assign(nXmlSteps, 0);
					sTB->reductionSrcOffsets.assign(nXmlSteps, 0);
				}
				if ((recvpeer < -1 && recvPeerList.size() == 1) || (sendpeer < -1 && sendPeerList.size() == 1)){
					NS_LOG_WARN("MSCCL: wrong recvpeer (" << recvpeer << ") or sendpeer (" << sendpeer << ") in threadblock (" << bid << ") on gpu (" << gpuId << ").");
					return INVALID_USE_ERROR;
				}

				if (recvpeer == gpuId || sendpeer == gpuId){
					NS_LOG_WARN("MSCCL: recvpeer (%d) or sendpeer (%d) for threadblock %d cannot be gpu (" << gpuId << ").");
					return INVALID_USE_ERROR;
				}

				if (recvpeer >= ngpus || sendpeer >= ngpus) {
					NS_LOG_WARN("MSCCL: recvpeer (" << recvpeer <<  ") or sendpeer (" << sendpeer << ") must be -1 or between 0 and ngpus (" << ngpus << ").");
					return INVALID_USE_ERROR;
				}

				sTB->recvpeer = recvpeer;
				sTB->sendpeer = sendpeer;
				// Receiver set, ascending: empty, one unicast peer, or a multicast's full list.
				std::vector<int16_t> tbPeers;
				if (sendpeer >= 0) tbPeers.push_back((int16_t) sendpeer);
				else if (sendpeer == MSCCL_PEER_MULTICAST)
					for (int p : sendPeerList) tbPeers.push_back((int16_t) p);
				sTB->nSendPeers = (int16_t) tbPeers.size();
				sTB->sendPeers = tbPeers;
				const bool isMulticast = (sendpeer == MSCCL_PEER_MULTICAST);
				if (isMulticast) ++m_nMulticastBlocks;
				// Contributor set, ascending: empty, one unicast peer, or an in-switch reduction's list.
				std::vector<int16_t> tbRecvPeers;
				if (recvpeer >= 0) tbRecvPeers.push_back((int16_t) recvpeer);
				else if (recvpeer == MSCCL_PEER_MULTICAST)
					for (int p : recvPeerList) tbRecvPeers.push_back((int16_t) p);
				sTB->nRecvPeers = (int16_t) tbRecvPeers.size();
				sTB->recvPeers = tbRecvPeers;
				const bool isMerge = (recvpeer == MSCCL_PEER_MULTICAST);
				if (isMerge) ++m_nMergeBlocks;
				// Per-threadblock tallies for the cross-GPU connection check after the parse.
				int tbSendSteps = 0, tbRecvSteps = 0;
				long tbSendCnt = 0, tbRecvCnt = 0;
				uint32_t tbSendFlowId = MSCCL_FLOW_ID_NONE;
				bool tbSendFlowIdsAgree = true;
				std::set<uint32_t> tbSendFlowIdSet;
				int tbSendStepsWithId = 0;
				std::set<uint32_t> tbRecvFlowIds;
				bool tbMergeFlowIdMissing = false;
				if (channelId < 0 || channelId >= MAXCHANNELS){
					NS_LOG_WARN("MSCCL: threadblock (" << bid << ") on GPU (" << gpuId << ") has an invalid channel (" << channelId << ").");
					return INVALID_USE_ERROR;
				}
				sTB->channelId = channelId;

				// setting the summary of the msccl aglorithm in msccl channels
				// A threadblock may name a channel at or past nchannels (below MAXCHANNELS); it gets its
				// own entry, as it had one in the fixed-size array.
				if (sTB->channelId >= (int) mscclAlgo->mscclChannels.size()) mscclAlgo->mscclChannels.resize(sTB->channelId + 1);
				mscclChannelInfo* mscclChannel = &mscclAlgo->mscclChannels[sTB->channelId];
				// The entry this threadblock accumulates into (see mscclChannelInfo).
				if ((int) mscclChannel->sendPeerInfo.size() <= mscclChannel->nSendPeers)
					mscclChannel->sendPeerInfo.resize(mscclChannel->nSendPeers + 1);
				if ((int) mscclChannel->recvPeerInfo.size() <= mscclChannel->nRecvPeers)
					mscclChannel->recvPeerInfo.resize(mscclChannel->nRecvPeers + 1);

				int numDependences = 0;
				int oldDependencePointer = 0; // inidcator of where the dependences started for nop

				int oldReductionDstBuffer = -1; // Indicator of last reduction buffer name; -1 means that last one wasn't a compatible reduction
				int oldReductionDstOffset = -1; // Indicator of last reduction buffer index
				int oldReductionSrcBuffer = -1; //
				int numReductions = 0;

				int numTransfers = 0;
				int numRemoteNotifyEntries = 0; // packed into sTB->remoteNotifyRank

      		/* ---- Iterate over <step> ---- */
				for (xmlNodePtr stepNode = tb->children; stepNode; stepNode = stepNode->next) {
					if (stepNode->type != XML_ELEMENT_NODE) continue;
					if (xmlStrcmp(stepNode->name, BAD_CAST "step") != 0) continue;
					// An attribute this parser does not read is dropped without a trace, which is
					// how remotedep went unenforced in every 2C run. Name each one once per parse.
					for (xmlAttrPtr attr = stepNode->properties; attr; attr = attr->next){
						static const std::set<std::string> known = {
							"s", "type", "srcbuf", "srcoff", "dstbuf", "dstoff", "cnt", "depid", "deps",
							"hasdep", "mscclflowid", "rate", "netgate", "netwait", "netdepid", "netdeps",
							"nvdepid", "nvdeps",
							"remotedep", "remotedeps", "remotenotify"};
						std::string attrName((const char*)attr->name);
						if (!known.count(attrName) && unknownStepAttrs.insert(attrName).second){
							NS_LOG_UNCOND("Algorithm XML: WARNING -- step attribute \"" << attrName
								<< "\" (first seen on GPU " << gpuId << " tb " << bid << ") is not read by "
								<< "this simulator and will be IGNORED.");
						}
					}


					int s, srcoffset, dstoffset, depend_bid, depend_step, has_dependence, count;
					const char* srcbuffer, * dstbuffer, * type;
					XML_GET_PROP_INT(stepNode, "s", s);

					XML_GET_PROP_INT(stepNode, "srcoff", srcoffset);
					XML_GET_PROP_STR(stepNode, "srcbuf", srcbuffer);
					XML_GET_PROP_INT(stepNode, "dstoff", dstoffset);
					XML_GET_PROP_STR(stepNode, "dstbuf", dstbuffer);

					XML_GET_PROP_INT(stepNode, "cnt", count);
					XML_GET_PROP_STR(stepNode, "type", type);
					// depid is read by hand rather than with XML_GET_PROP_INT: an epoch-pacing gate
					// carries MSCCL_PACING_DEPID_SUFFIX ("2p"), which atoi would silently drop,
					// turning a netDeps-ablated gate back into an always-on data dependence.
					bool depend_pacing = false;
					{
						xmlChar* depidProp = xmlGetProp(stepNode, BAD_CAST "depid");
						if (!depidProp) return AlgoParseResult::XML_PARSE_ERROR;
						char* end = nullptr;
						depend_bid = (int) strtol((const char*)depidProp, &end, 10);
						const bool empty = (end == (char*)depidProp);
						if (!empty && *end == MSCCL_PACING_DEPID_SUFFIX){
							depend_pacing = true;
							++end;
						}
						const bool trailing = (*end != '\0');
						std::string raw((const char*)depidProp);
						xmlFree(depidProp);
						if (empty || trailing || (depend_pacing && depend_bid < 0)){
							NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
								<< gpuId << ") has depid=\"" << raw << "\"; expected an integer, optionally "
								<< "suffixed with '" << MSCCL_PACING_DEPID_SUFFIX << "' on a real (>= 0) "
								<< "threadblock id to mark an epoch-pacing gate.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
					}
					XML_GET_PROP_INT(stepNode, "deps", depend_step);
					XML_GET_PROP_INT(stepNode, "hasdep", has_dependence);

					// optional: not every step carries a flow id (e.g. recv steps in
					// the example XML), so this attribute is read leniently instead
					// of via XML_GET_PROP_INT, which fails the whole parse if missing
					uint32_t mscclFlowId = MSCCL_FLOW_ID_NONE;
					{
						xmlChar* flowIdProp = xmlGetProp(stepNode, BAD_CAST "mscclflowid");
						if (flowIdProp) {
							mscclFlowId = (uint32_t) atoi((const char*)flowIdProp);
							xmlFree(flowIdProp);
						}
					}

					// optional host-side pacing rate in GB/s (see mscclTransfer::rate);
					// read leniently like mscclflowid since not every step carries one
					double rate = 0.0;
					{
						xmlChar* rateProp = xmlGetProp(stepNode, BAD_CAST "rate");
						if (rateProp) {
							rate = atof((const char*)rateProp);
							xmlFree(rateProp);
						}
					}

					// optional network gates (see mscclTransfer::netGate/netWait), read leniently
					// like mscclflowid/rate so every existing XML parses unchanged with both -1
					int16_t netGate = MSCCL_GATE_NONE;
					int16_t netWait = MSCCL_GATE_NONE;
					{
						xmlChar* gateProp = xmlGetProp(stepNode, BAD_CAST "netgate");
						if (gateProp) {
							netGate = (int16_t) atoi((const char*)gateProp);
							xmlFree(gateProp);
						}
						xmlChar* waitProp = xmlGetProp(stepNode, BAD_CAST "netwait");
						if (waitProp) {
							netWait = (int16_t) atoi((const char*)waitProp);
							xmlFree(waitProp);
						}
					}

					// Network dependence (see mscclTransfer::netDepBid). Read leniently like the
					// attributes above, but counted: an emitter that names these differently, or a
					// runtime that stops honoring them, silently converts a congestion-free
					// schedule into "release every flow at t=0" with no other symptom than the
					// congestion it then measures. The parse summary below is what makes that
					// visible.
					int16_t netDepBid = MSCCL_NETDEP_NONE;
					int16_t netDepStep = MSCCL_NETDEP_NONE;
					{
						xmlChar* ndBidProp = xmlGetProp(stepNode, BAD_CAST "netdepid");
						xmlChar* ndStepProp = xmlGetProp(stepNode, BAD_CAST "netdeps");
						if (ndBidProp) netDepBid = (int16_t) atoi((const char*)ndBidProp);
						if (ndStepProp) netDepStep = (int16_t) atoi((const char*)ndStepProp);
						if (ndBidProp) xmlFree(ndBidProp);
						if (ndStepProp) xmlFree(ndStepProp);
						// Half a dependence is always a bug: one of the pair was renamed, or the
						// emitter wrote an id with no step. Silently ignoring it would reintroduce
						// exactly the failure this counter exists to catch.
						if ((netDepBid >= 0) != (netDepStep >= 0)){
							NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
								<< gpuId << ") has netdepid=" << netDepBid << " but netdeps=" << netDepStep
								<< " -- both must be present together.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						if (netDepBid >= 0){
							if (netDepBid > MSCCL_MAX_THREAD_BLOCK_ID){
								NS_LOG_WARN("MSCCL: netdepid (" << netDepBid << ") at step " << s
									<< " of threadblock (" << bid << ") on GPU (" << gpuId
									<< ") exceeds the largest representable thread block id ("
									<< MSCCL_MAX_THREAD_BLOCK_ID << ").");
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							++m_nNetDeps;
						}
					}
					// NVLink ordering gate (see mscclTransfer::nvDepBid), as strict about half a pair.
					int16_t nvDepBid = MSCCL_NVDEP_NONE;
					int16_t nvDepStep = MSCCL_NVDEP_NONE;
					{
						xmlChar* nvBidProp = xmlGetProp(stepNode, BAD_CAST "nvdepid");
						xmlChar* nvStepProp = xmlGetProp(stepNode, BAD_CAST "nvdeps");
						const int depBid = nvBidProp ? atoi((const char*)nvBidProp) : MSCCL_NVDEP_NONE;
						const int depStep = nvStepProp ? atoi((const char*)nvStepProp) : MSCCL_NVDEP_NONE;
						if (nvBidProp) xmlFree(nvBidProp);
						if (nvStepProp) xmlFree(nvStepProp);
						if ((depBid >= 0) != (depStep >= 0) || depBid > MSCCL_MAX_THREAD_BLOCK_ID
							|| depStep > INT16_MAX){
							NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
								<< gpuId << ") has nvdepid=" << depBid << " and nvdeps=" << depStep
								<< "; expected both or neither, with a threadblock id of at most "
								<< MSCCL_MAX_THREAD_BLOCK_ID << ".");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						if (depBid >= 0){
							nvDepBid = (int16_t) depBid;
							nvDepStep = (int16_t) depStep;
							++m_nNvlinkDeps;
						}
					}
					// Remote pacing gate (see mscclTransfer::remoteDepRank). Read leniently like the
					// other optional attributes, but validated strictly: a half-written gate, or a
					// notification aimed at a rank that cannot be waiting, is an emitter bug that
					// would otherwise hang or silently unpace the run.
					int16_t remoteDepRank = MSCCL_REMOTEDEP_NONE;
					int16_t remoteDepOrdinal = MSCCL_REMOTEDEP_NONE;
					std::vector<int16_t> remoteNotify;
					{
						xmlChar* rdProp = xmlGetProp(stepNode, BAD_CAST "remotedep");
						xmlChar* rdsProp = xmlGetProp(stepNode, BAD_CAST "remotedeps");
						const bool hasRd = rdProp != nullptr, hasRds = rdsProp != nullptr;
						if (rdProp){ remoteDepRank = (int16_t) atoi((const char*)rdProp); xmlFree(rdProp); }
						if (rdsProp){ remoteDepOrdinal = (int16_t) atoi((const char*)rdsProp); xmlFree(rdsProp); }
						if (hasRd != hasRds){
							NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
								<< gpuId << ") has only one of remotedep/remotedeps -- both must be present together.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						if (hasRd && (remoteDepRank < 0 || remoteDepRank >= ngpus || remoteDepRank == gpuId
							|| remoteDepOrdinal < 1)){
							NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
								<< gpuId << ") has remotedep=" << remoteDepRank << " remotedeps=" << remoteDepOrdinal
								<< "; the rank must be another GPU in [0, " << ngpus << ") and the ordinal >= 1.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						xmlChar* rnProp = xmlGetProp(stepNode, BAD_CAST "remotenotify");
						if (rnProp){
							std::string list((const char*)rnProp);
							xmlFree(rnProp);
							std::stringstream ss(list);
							std::string tok;
							while (std::getline(ss, tok, ',')){
								char* end = nullptr;
								long r = strtol(tok.c_str(), &end, 10);
								if (tok.empty() || *end != '\0' || r < 0 || r >= ngpus || r == gpuId
									|| std::find(remoteNotify.begin(), remoteNotify.end(), (int16_t) r) != remoteNotify.end()){
									NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU ("
										<< gpuId << ") has remotenotify=\"" << list << "\"; expected distinct ranks of "
										<< "other GPUs in [0, " << ngpus << "), comma-separated.");
									return AlgoParseResult::INVALID_USE_ERROR;
								}
								remoteNotify.push_back((int16_t) r);
							}
						}
					}
					if (netGate < MSCCL_GATE_NONE || netWait < MSCCL_GATE_NONE){
						NS_LOG_WARN("MSCCL: netgate/netwait must be >= -1, but step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId << ") has netgate=" << netGate << " netwait=" << netWait << ".");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					// Self-deadlock: the op would be waiting on the gate only it can open.
					if (netGate != MSCCL_GATE_NONE && netGate == netWait){
						NS_LOG_WARN("MSCCL: step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId << ") both opens and waits on gate " << netGate << " -- self-deadlock.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					if (s >= MSCCL_MAX_NUM_STEPS){
						NS_LOG_WARN("MSCCL: too many steps are requested. Max number of steps: " << MSCCL_MAX_NUM_STEPS << ", requested: " << s+1  << ". ");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (s < 0){
						NS_LOG_WARN("MSCCL: step must be positive: step " << s);
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					int hasSend = 0;
					int hasRecv = 0;
					int checkSrc = 0;
					int checkDst = 0;
					int transferType = -1; // -1 indicate a nop
					if (strcmp(type, "s") == 0){
						transferType = MSCCL_SEND;
						hasSend = 1;
						checkSrc = 1;
					} else if (strcmp(type, "r") == 0) {
						transferType = MSCCL_RECV;
						hasRecv = 1;
						checkDst = 1;
					} else if (strcmp(type, "rcs") == 0) {
						transferType = MSCCL_RECV_COPY_SEND;
						hasSend = 1;
						hasRecv = 1;
						checkDst = 1;
					} else if (strcmp(type, "rrs") == 0) {
						transferType = MSCCL_RECV_REDUCE_SEND;
						hasSend = 1;
						hasRecv = 1;
						checkSrc = 1;
					} else if (strcmp(type, "rrc") == 0) {
						transferType = MSCCL_RECV_REDUCE_COPY;
						hasRecv = 1;
					} else if (strcmp(type, "rrcs") == 0) {
						transferType = MSCCL_RECV_REDUCE_COPY_SEND;
						hasRecv = 1;
						hasSend = 1;
						checkSrc = 1;
						checkDst = 1;
					} else if (strcmp(type, "cpy") == 0) {
						transferType = MSCCL_LOCAL_COPY;
						checkSrc = 1;
						checkDst = 1;
					} else if (strcmp(type, "re") == 0) {
						transferType = MSCCL_REDUCE;
						checkSrc = 1;
						checkDst = 1;
					} else if (strcmp(type, "ra") == 0) {
						transferType = MSCCL_RES_ADD;
						checkSrc = 1;
						checkDst = 1;
					} else if (strcmp(type, "nop") == 0) {
						transferType = -1;
					} else {
						NS_LOG_WARN("MSCCL: type of transfer is not supported: " << type);
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					if (isMerge && hasSend){
						NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " step " << s << " is a \""
							<< type << "\" in an in-switch reduction's threadblock, which may only receive the merged"
							<< " stream (r, rrc) and reduce locally.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (netGate != MSCCL_GATE_NONE || netWait != MSCCL_GATE_NONE){
						// nop steps never become transfers (see the `transferType != -1` guard below),
						// so a gate attribute on one would be silently discarded pacing.
						if (transferType == -1){
							NS_LOG_WARN("MSCCL: netgate/netwait on a nop step (step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId << ")). Nops carry no transfer, so the gate would be discarded.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						// Gates model the network, and only the RDMA path opens them: a gate on a
						// non-sending op could never open (or never be observed), hanging the run.
						if (!hasSend){
							NS_LOG_WARN("MSCCL: netgate/netwait on a non-sending step (type \"" << type << "\", step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId << ")). Gates are valid only on send-bearing ops.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
					}

					if (nvDepBid != MSCCL_NVDEP_NONE && !hasSend){
						NS_LOG_WARN("MSCCL: nvdepid on a non-sending step (type \"" << type << "\", step " << s
							<< " of threadblock (" << bid << ") on GPU (" << gpuId << ")). It orders sends only.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (remoteDepRank != MSCCL_REMOTEDEP_NONE && (transferType == -1 || !hasSend)){
						NS_LOG_WARN("MSCCL: remotedep on a non-sending step (type \"" << type << "\", step " << s
							<< " of threadblock (" << bid << ") on GPU (" << gpuId << ")). Remote gates hold sends only.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					// A notification means "this GPU has taken delivery", which is the completion of a
					// pure receive. A fused recv-send completes on the send side, so it is rejected
					// rather than given a meaning the emitter did not intend.
					if (!remoteNotify.empty() && (transferType == -1 || !hasRecv || hasSend)){
						NS_LOG_WARN("MSCCL: remotenotify on step " << s << " of threadblock (" << bid << ") on GPU ("
							<< gpuId << ") of type \"" << type << "\"; only pure receives (r, rrc) may notify.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					if (depend_bid >= 0) {
						// Same ceiling as the tb id itself -- this is the field it is stored in.
						if (depend_bid > MSCCL_MAX_THREAD_BLOCK_ID){
							NS_LOG_WARN("MSCCL: depid (" << depend_bid << ") at step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId << ") exceeds the largest representable thread block id (" << MSCCL_MAX_THREAD_BLOCK_ID << ").");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						// numDependences counts every step carrying a depid, including the nops the
						// emitter inserts to express multi-dependency ops, so it is bounded by the step
						// count only when the s values are distinct -- which the parser never checks.
						if (numDependences >= MSCCL_MAX_NUM_STEPS){
							NS_LOG_WARN("MSCCL: too many dependences in threadblock (" << bid << ") on GPU (" << gpuId << "). Max: " << MSCCL_MAX_NUM_STEPS);
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						sTB->dependentBid[numDependences] = depend_bid;
						sTB->dependentStep[numDependences] = depend_step;
						sTB->dependentPacing[numDependences] = depend_pacing ? 1 : 0;
						if (depend_pacing) ++m_nPacingDeps;
						numDependences++;
					}

					uint8_t srcbufferInt = 0;
					uint8_t dstbufferInt = 0;
					AlgoParseResult res;
					res = mscclGetBufferType(srcbuffer, &srcbufferInt);
					if (res != AlgoParseResult::ALGO_PARSE_SUCCESS) return res;
					res = mscclGetBufferType(dstbuffer, &dstbufferInt);
					if (res != AlgoParseResult::ALGO_PARSE_SUCCESS) return res;
					if (!alias(gpuId, srcbufferInt, srcoffset, count) || !alias(gpuId, dstbufferInt, dstoffset, count)){
						NS_LOG_WARN("MSCCL: in place, step " << s << " of threadblock (" << bid << ") on GPU (" << gpuId
							<< ") covers its own input shard only in part; split the step.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					int continuationOfReductions = 0;
					// Analyze to see if this is in the same list of reductions for them to be chained
					if (transferType == MSCCL_REDUCE) {
						if (oldReductionDstBuffer == dstbufferInt && oldReductionDstOffset == dstoffset && oldReductionSrcBuffer == srcbufferInt && depend_bid == -1){
							numTransfers--; // reuse the same transfer
							continuationOfReductions = 1;
						} else {
							oldReductionDstBuffer = -1;
							oldReductionDstOffset = -1;
						}
					}


					if (transferType != -1) {
						// Distinct s values below MSCCL_MAX_NUM_STEPS already imply this; repeated ones do not.
						if (numTransfers >= MSCCL_MAX_NUM_STEPS){
							NS_LOG_WARN("MSCCL: threadblock (" << bid << ") on GPU (" << gpuId << ") has more than "
								<< MSCCL_MAX_NUM_STEPS << " transfers.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						struct mscclTransfer* msccltran = &sTB->transfers[numTransfers];
						msccltran->type = transferType;
						msccltran->srcoffset = srcoffset;
						msccltran->srcbuffer = srcbufferInt;
						msccltran->srcoffset = srcoffset;
						msccltran->dstbuffer = dstbufferInt;
						msccltran->dstoffset = dstoffset;
						msccltran->mscclFlowId = mscclFlowId;
						msccltran->rate = rate;
						// mscclAlgo is zeroed at parse start, so these must be written on every
						// transfer -- otherwise an absent attribute would read as gate 0.
						msccltran->netGate = netGate;
						msccltran->netWait = netWait;
						msccltran->netDepBid = netDepBid;
						msccltran->netDepStep = netDepStep;
						msccltran->netDepOnRecv = false;	// ValidateSendGates
						msccltran->nvDepBid = nvDepBid;
						msccltran->nvDepStep = nvDepStep;
						msccltran->remoteDepRank = remoteDepRank;
						msccltran->remoteDepOrdinal = remoteDepOrdinal;
						msccltran->remoteNotifyPointer = (int16_t) numRemoteNotifyEntries;
						msccltran->numRemoteNotify = (int16_t) remoteNotify.size();
						if (numRemoteNotifyEntries + (int) remoteNotify.size() > MSCCL_MAX_NUM_STEPS){
							NS_LOG_WARN("MSCCL: too many remotenotify entries in threadblock (" << bid << ") on GPU ("
								<< gpuId << "). Max: " << MSCCL_MAX_NUM_STEPS);
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						for (int16_t waiter : remoteNotify){
							sTB->remoteNotifyRank.push_back(waiter);
							++numRemoteNotifyEntries;
							++remoteNotifiesPerPair[std::make_pair(gpuId, (int) waiter)];
							++m_nRemoteNotifies;
						}
						if (remoteDepRank != MSCCL_REMOTEDEP_NONE){
							m_remoteWaits.push_back(RemoteWait{gpuId, remoteDepRank, remoteDepOrdinal, bid, s});
							++m_nRemoteDeps;
						}

						if (count < 0 || count >= MSCCL_MAX_COUNT){
							NS_LOG_WARN("MSCCL: count (" << count << ") must be positive and less than " << MSCCL_MAX_COUNT);
								return AlgoParseResult::INVALID_USE_ERROR;
						}
						msccltran->count = count;

						if (hasSend){
							++m_nSendSteps;
							if (tbPeers.empty()){
								NS_LOG_WARN("MSCCL: there is a send in threadblock (" << bid << ") on GPU (" << gpuId << ") without a sendpeer.");
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							++tbSendSteps;
							tbSendCnt += count;
							if (isMulticast){
								++m_nMulticastSendSteps;
								// One tree per threadblock, hence one flow id: it is the id the
								// switches replicate on, so a step without one, or a second id in
								// the same threadblock, names a route the tables do not hold.
								if (tbSendSteps == 1) tbSendFlowId = mscclFlowId;
								else if (mscclFlowId != tbSendFlowId) tbSendFlowIdsAgree = false;
							}
							// Record the flow's endpoints for ParseSwitchJson's benefit. Only the send
							// side is recorded: the peer's matching recv step repeats this same flow
							// id, and taking it from there would name the receiver as the sender.
							// A flow id names exactly one route (sender + receiver set), which is
							// what lets a switch forward on the id alone; an id reused for another
							// route would install one route's rules for the other's packets. The
							// same route on several channels (replicas) is legitimate and, as
							// before, the last channel seen is the one recorded.
							// The exception is an in-switch reduction, whose contributors all send to its one
							// receiver under the tree's one id: senders that differ but share a single
							// receiver are tallied here and matched against the merged receives once every
							// GPU is parsed.
							if (mscclFlowId != MSCCL_FLOW_ID_NONE){
								auto prev = m_flowEndpoints.find(mscclFlowId);
								const bool mayMerge = prev != m_flowEndpoints.end() && prev->second.peers == tbPeers
									&& tbPeers.size() == 1;
								if (tbPeers.size() == 1) flowSenders[mscclFlowId].emplace((uint32_t) gpuId, (int) channelId);
								tbSendFlowIdSet.insert(mscclFlowId);
								++tbSendStepsWithId;
								if (prev != m_flowEndpoints.end() && !mayMerge
									&& (prev->second.srcGpu != (uint32_t) gpuId || prev->second.peers != tbPeers)){
									NS_LOG_UNCOND("Algorithm XML: mscclflowid " << mscclFlowId << " is used by GPU "
										<< prev->second.srcGpu << " and by GPU " << gpuId << " tb " << bid
										<< " for different routes (sender or receiver set differ). A flow id must name"
										<< " one route, since switches forward on the id alone.");
									return AlgoParseResult::INVALID_USE_ERROR;
								}
								if (prev == m_flowEndpoints.end() || prev->second.srcGpu == (uint32_t) gpuId){
									std::set<int> chans;
									if (prev != m_flowEndpoints.end()) chans = prev->second.chans;
									chans.insert(channelId);
									m_flowEndpoints[mscclFlowId] = FlowEndpoints{
										(uint32_t) gpuId, (int16_t) sendpeer, channelId, tbPeers, chans};
								}
							}
							// The channel's send-peer summary describes unicast connections only; a
							// multicast has no single peer to file it under (see the commit below).
							if (sendpeer >= 0){
								if (mscclChannel->nSendPeers >= MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL){
									NS_LOG_WARN("MSCCL: too many sends per channel. Max allowed " << MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL);
									return AlgoParseResult::INVALID_USE_ERROR;
								}

								struct mscclChannelPeerInfo* sendPeerInfo = &mscclChannel->sendPeerInfo[mscclChannel->nSendPeers];
								sendPeerInfo->nchunksForPeer[count-1]++;
								// mscclChannel->nchunksForSendPeer[mscclChannel->nsendPeers][count-1]++;
							}
						}
						if (hasRecv){
							if (recvpeer < 0 && !isMerge){
								NS_LOG_WARN("MSCCL: there is a recv in threadblock (" << bid << ") on GPU (" << gpuId <<") without a recvpeer.");
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							if (mscclChannel->nRecvPeers >= MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL){
								NS_LOG_WARN("MSCCL: too many recvs per channel. Max allowed "<< MSCCL_MAX_NUM_THREAD_BLOCKS_PER_CHANNEL);
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							++tbRecvSteps;
							tbRecvCnt += count;
							if (mscclFlowId != MSCCL_FLOW_ID_NONE) tbRecvFlowIds.insert(mscclFlowId);
							if (isMerge){
								++m_nMergeRecvSteps;
								if (mscclFlowId == MSCCL_FLOW_ID_NONE) tbMergeFlowIdMissing = true;
							}
							// The channel's recv-peer summary describes unicast connections only, as its
							// send-peer one does: a merged stream has no single peer to file it under.
							if (!isMerge){
								struct mscclChannelPeerInfo* recvPeerInfo = &mscclChannel->recvPeerInfo[mscclChannel->nRecvPeers];
								recvPeerInfo->nchunksForPeer[count-1]++;
							}
							// mscclChannel->nchunksForRecvPeer[mscclChannel->nrecvPeers][count-1]++;
						}

						const int boundsCnt = m_layout ? count : 1;
						auto stepName = [&]{
							return "GPU " + std::to_string(gpuId) + " tb " + std::to_string(bid) + " step " + std::to_string(s) + " ";
						};
						if (checkSrc) {
							res = mscclCheckBufferBounds(msccltran->srcbuffer, msccltran->srcoffset, iChunks, oChunks, sChunks, boundsCnt);
							if (res != AlgoParseResult::ALGO_PARSE_SUCCESS)
								return m_layout ? RefuseXml(stepName() + "reads past the end of its buffer.") : res;
						}
						if (checkDst) {
							res = mscclCheckBufferBounds(msccltran->dstbuffer, msccltran->dstoffset, iChunks, oChunks, sChunks, boundsCnt);
							if (res != AlgoParseResult::ALGO_PARSE_SUCCESS)
								return m_layout ? RefuseXml(stepName() + "writes past the end of its buffer.") : res;
						}

						if (!continuationOfReductions){
							msccltran->depencePointer = oldDependencePointer;
							msccltran->numDependences = numDependences - oldDependencePointer;
							if (msccltran->numDependences > 0 && depend_bid < 0){
								NS_LOG_WARN("MSCCL: when there is a chain of dependences, the last reduction must be a part of the first immediate instruction. Detected for GPU " << gpuId << ", threadblock " << bid << ", and step " << s << ". XML will be ignored.");
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							oldDependencePointer = numDependences;
						}

						// reduction related pointers
						if (transferType != MSCCL_REDUCE){
							oldReductionDstBuffer = -1;
							oldReductionDstOffset = -1;
							oldReductionSrcBuffer = -1;
						} else {
							if (oldReductionDstBuffer == -1) { // if this is the first reduction
								msccltran->reductionPointer = numReductions;
							}
							sTB->reductionSrcOffsets[numReductions] = msccltran->srcoffset;
							numReductions++;
							msccltran->numReductions = numReductions - msccltran->reductionPointer;

							if (has_dependence || numReductions == MSCCL_MAX_REDUCE_FUSION){
								oldReductionDstBuffer = -1;
								oldReductionDstOffset = -1;
							} else {
								oldReductionDstBuffer = msccltran->dstbuffer;
								oldReductionDstOffset = msccltran->dstoffset;
								oldReductionSrcBuffer = msccltran->srcbuffer;
							}
						}


						if (has_dependence != 0 && has_dependence != 1){
							NS_LOG_WARN("MSCCL: has_dependence needs to be 0 or 1, but it was " << has_dependence);
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						msccltran->has_dependence = has_dependence;

						numTransfers++;
						sTB->nsteps = numTransfers;
					}
				} // stepNode
				if (isMulticast && tbSendSteps > 0 && (!tbSendFlowIdsAgree || tbSendFlowId == MSCCL_FLOW_ID_NONE)){
					NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " multicasts, but its send steps "
						<< (tbSendFlowIdsAgree ? "carry no mscclflowid" : "carry different mscclflowids")
						<< ". Every send of a multicast threadblock must carry its tree's one flow id: that id is"
						<< " what the switches replicate on.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (tbSendSteps > 0){
					for (int16_t p : tbPeers)
						sendUses[std::make_tuple(gpuId, (int) p, channelId)].push_back(
							SendUse{bid, tbPeers, tbSendSteps, tbSendCnt, tbSendFlowId, tbSendFlowIdSet, tbSendStepsWithId});
				}
				if (isMerge && tbRecvSteps > 0){
					// One reduce tree per threadblock, hence one flow id: it is the id the switches
					// sum on, so a receive without one, or a second id, names a tree no switch holds.
					if (tbMergeFlowIdMissing || tbRecvFlowIds.size() != 1){
						NS_LOG_UNCOND("Algorithm XML: GPU " << gpuId << " tb " << bid << " is an in-switch reduction, but its"
							<< " receive steps " << (tbMergeFlowIdMissing ? "include one with no mscclflowid" : "carry different mscclflowids")
							<< ". Every receive of a merged threadblock must carry its reduce tree's one flow id: that id is"
							<< " what the switches sum on.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					const uint32_t fid = *tbRecvFlowIds.begin();
					auto [it, fresh] = m_reduceTrees.emplace(fid, ReduceTreeUse{gpuId, tbRecvPeers, channelId, {}});
					if (!fresh && (it->second.dstGpu != gpuId || it->second.contributors != tbRecvPeers || it->second.chan != channelId)){
						NS_LOG_UNCOND("Algorithm XML: mscclflowid " << fid << " is the in-switch reduction of GPU " << it->second.dstGpu
							<< " tb receiving on channel " << it->second.chan << " and also of GPU " << gpuId << " tb " << bid
							<< " on channel " << (int) channelId << ", with " << (it->second.contributors == tbRecvPeers ? "the same" : "different")
							<< " contributors. A reduce tree's flow id names one receiver, one contributor set and one channel: a switch"
							<< " pairs the contributors' packets by (flow id, sequence number), which two connections would share.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
				}
				if (tbRecvSteps > 0 && recvpeer >= 0){
					RecvUse& r = recvUses[std::make_tuple(recvpeer, gpuId, channelId)];
					r.steps += tbRecvSteps;
					r.cnt += tbRecvCnt;
					r.flowIds.insert(tbRecvFlowIds.begin(), tbRecvFlowIds.end());
					++r.tbs;
				}
				if (tbRecvSteps > 0 && isMerge){
					// Every contributor's connection to this GPU on this channel carries the merged
					// stream, so each is tallied as receiving every merged step.
					for (int16_t c : tbRecvPeers){
						RecvUse& r = recvUses[std::make_tuple((int) c, gpuId, channelId)];
						r.steps += tbRecvSteps;
						r.cnt += tbRecvCnt;
						r.flowIds.insert(tbRecvFlowIds.begin(), tbRecvFlowIds.end());
						++r.tbs;
						r.mergedBid = bid;
						r.merged = tbRecvPeers;
					}
				}
				// channel info calculation
				for (int c = 0; c < MSCCL_MAX_COUNT; c++){
					struct mscclChannelPeerInfo* sendPeer = &mscclChannel->sendPeerInfo[mscclChannel->nSendPeers];
					if (sendPeer->nchunksForPeer[c] > 0){
						sendPeer->counts[sendPeer->nCountExists] = c;
						sendPeer->nCountExists++;
					}
					struct mscclChannelPeerInfo* recvPeer = &mscclChannel->recvPeerInfo[mscclChannel->nRecvPeers];
					if (recvPeer->nchunksForPeer[c] > 0){
						recvPeer->counts[recvPeer->nCountExists] = c;
						recvPeer->nCountExists++;
					}
				}

				if (sTB->sendpeer >= 0){
					mscclChannel->sendPeerInfo[mscclChannel->nSendPeers].peer = sTB->sendpeer;
					mscclChannel->nSendPeers++;
				}
				if (sTB->recvpeer >= 0){
					mscclChannel->recvPeerInfo[mscclChannel->nRecvPeers].peer = sTB->recvpeer;
					mscclChannel->nRecvPeers++;
				}
			} // threadBlock

			// make sure that threblocks are in order. Something like 0, 2, 3 is not allowed.
			if (blockExists[0] == 1){
				mscclAlgo->nBlocks = 1;
			}
			for (int i = 1; i < MSCCL_MAX_NUM_THREAD_BLOCKS; i++){
				if (blockExists[i] == 1 && blockExists[i-1] == 0){
					NS_LOG_WARN("MSCCL: threadblock " << i << " is missing.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (blockExists[i] == 1){
					mscclAlgo->nBlocks = i+1;
				}
			}

			{
				AlgoParseResult gateRes = ValidateNetGates(mscclAlgo, gpuId);
				if (gateRes != AlgoParseResult::ALGO_PARSE_SUCCESS) return gateRes;
				AlgoParseResult sendGateRes = ValidateSendGates(mscclAlgo, gpuId);
				if (sendGateRes != AlgoParseResult::ALGO_PARSE_SUCCESS) return sendGateRes;
			}

			mscclAlgo->isValid = true;

			// A GPU that carries at least one threadblock is ACTIVE: it runs steps, so it needs
			// an application installed. Active splits two ways, and the split matters:
			//
			//   DATA participant (i_chunks > 0) -- contributes and receives a slice of the
			//     collective. These are the ranks the collective is defined over, so it is
			//     their count, not the active count, that the buffer layout is numbered by.
			//   RELAY (i_chunks == 0) -- carries no slice of its own and only forwards through
			//     scratch. A solver picks these up on a partial-participation problem: asked
			//     to move data between a subset of the GPUs it will happily route a chunk
			//     through an idle one, so a relay is a non-participant that nonetheless runs.
			//
			// Lumping the two together silently corrupted every partial solve: m_nInputChunks
			// took whichever GPU happened to be parsed last (0 if that was a relay, which then
			// looks like an empty algorithm), and the tester numbered its participant ranks
			// over relays too, so every rank's output slice landed at the wrong offset.
			if (mscclAlgo->nBlocks > 0){
				m_activeGpuIds.push_back(gpuId);
				if (m_layout){
					// A variable-size rank may have nothing to send and still be a participant.
					(m_layout->gpus.count(gpuId) ? m_dataGpuIds : m_relayGpuIds).push_back(gpuId);
				} else if (iChunks > 0){
					m_dataGpuIds.push_back(gpuId);
					// Symmetric collectives give every data rank the same i_chunks; warn if that
					// assumption is violated rather than silently pick one. Relays are exempt --
					// i_chunks 0 is what MAKES them relays, not a disagreement.
					if (m_nInputChunks != 0 && m_nInputChunks != iChunks){
						NS_LOG_WARN("MSCCL: GPU " << gpuId << " has i_chunks " << iChunks
							<< " differing from earlier data GPUs (" << m_nInputChunks
							<< "); topo-driven tester setup assumes a uniform per-rank input size.");
					}
					m_nInputChunks = iChunks;
				} else {
					m_relayGpuIds.push_back(gpuId);
				}
				// Scratch, unlike i_chunks, legitimately varies per rank (a rank that relays more
				// traffic stages more chunks), so take the maximum: the tester allocates one
				// uniform scratch buffer and it must cover the hungriest rank's offsets.
				if (sChunks > m_nScratchChunks) m_nScratchChunks = sChunks;
			}
    } // gpu
		// A participant without threadblocks gets no application, so nothing later would notice bytes
		// it should have sent or received.
		if (m_layout){
			std::set<int> exchanges;    // GPUs with bytes to or from another GPU
			for (const auto& [id, g] : m_layout->gpus){
				if (!gpusInXml.count(id)) return RefuseXml("GPU " + std::to_string(id) + " is in the layout but not in the XML.");
				for (const auto& b : g.blocks)
					if (b.src != id) exchanges.insert({id, b.src});
			}
			for (int id : m_activeGpuIds) exchanges.erase(id);
			if (!exchanges.empty())
				return RefuseXml("GPU " + std::to_string(*exchanges.begin()) + " has data to exchange but no threadblock.");
		}
		// Remote gates cross GPUs, so they can only be checked once every GPU is parsed. A
		// waiter asking for the i-th notification from a rank that sends it fewer than i per pass
		// would park forever -- and the event queue would simply drain, which reads as a finished
		// run with a wrong time rather than as a hang.
		for (const RemoteWait& w : m_remoteWaits){
			auto it = remoteNotifiesPerPair.find(std::make_pair((int) w.notifier, w.waiter));
			const int sent = (it == remoteNotifiesPerPair.end()) ? 0 : it->second;
			if (sent < w.ordinal){
				NS_LOG_UNCOND("Algorithm XML: GPU " << w.waiter << " tb " << w.bid << " step " << w.s
					<< " waits for notification #" << w.ordinal << " from GPU " << w.notifier
					<< ", but GPU " << w.notifier << " sends it only " << sent << " per pass (remotenotify).");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
		}

		// In-switch reductions, now that every GPU is parsed: a flow id sent by several GPUs must be
		// a reduce tree whose merged receive lists exactly those senders, and every contributor of a
		// tree must send under its id, on its channel, to its receiver. A reduce tree is then no
		// longer a one-sender route, so it leaves m_flowEndpoints for m_reduceTrees.
		for (const auto& [fid, senders] : flowSenders){
			std::set<uint32_t> srcs;
			for (const auto& sc : senders) srcs.insert(sc.first);
			if (srcs.size() < 2 || m_reduceTrees.count(fid)) continue;
			auto ep = m_flowEndpoints.find(fid);
			NS_LOG_UNCOND("Algorithm XML: mscclflowid " << fid << " is sent by " << srcs.size() << " GPUs (first GPU "
				<< *srcs.begin() << ", last GPU " << *srcs.rbegin() << ") to GPU " << (ep != m_flowEndpoints.end() ? ep->second.peer : -1)
				<< ", which receives no in-switch reduction under it (a <tb recv=\"c1,c2,...\">). A flow id must name"
				<< " one route, since switches forward on the id alone.");
			return AlgoParseResult::INVALID_USE_ERROR;
		}
		for (auto& [fid, tree] : m_reduceTrees){
			auto sit = flowSenders.find(fid);
			std::vector<int16_t> sent;
			bool offChannel = false;
			if (sit != flowSenders.end()){
				for (const auto& [g, ch] : sit->second){
					if (sent.empty() || sent.back() != (int16_t) g) sent.push_back((int16_t) g);
					offChannel |= (ch != tree.chan);
				}
			}
			auto ep = m_flowEndpoints.find(fid);
			std::ostringstream tag;
			tag << "Algorithm XML: GPU " << tree.dstGpu << " receives the in-switch reduction of mscclflowid " << fid
			    << " from {";
			for (size_t i = 0; i < tree.contributors.size(); ++i) tag << (i ? "," : "") << tree.contributors[i];
			tag << "} on channel " << tree.chan;
			if (sent != tree.contributors){
				NS_LOG_UNCOND(tag.str() << ", but " << sent.size() << " GPU(s) send under that id. Every contributor must send"
					<< " its partial under the tree's flow id, and no other GPU may.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			if (ep == m_flowEndpoints.end() || ep->second.peers != std::vector<int16_t>{(int16_t) tree.dstGpu}){
				NS_LOG_UNCOND(tag.str() << ", but its contributors send that id to another GPU.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			if (offChannel){
				NS_LOG_UNCOND(tag.str() << ", but a contributor sends that id on another channel too. The switches pair"
					<< " the contributors' packets by (flow id, sequence number), which two connections would share.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			m_flowEndpoints.erase(ep);
		}

		// Both ends of every connection, compared now that every GPU is parsed (see sendUses).
		{
			auto groupStr = [](const std::vector<int16_t>& g){
				std::ostringstream o;
				for (size_t i = 0; i < g.size(); ++i) o << (i ? "," : "") << g[i];
				return o.str();
			};
			int unicastMismatches = 0;
			std::string firstUnicastMismatch;
			for (const auto& [key, uses] : sendUses){
				const auto& [src, dst, chan] = key;
				bool multicast = false;
				int steps = 0;
				long cnt = 0;
				for (const SendUse& u : uses){
					multicast |= (u.group.size() > 1);
					steps += u.steps;
					cnt += u.cnt;
				}
				auto rit = recvUses.find(key);
				const RecvUse none{};
				const RecvUse& r = (rit == recvUses.end()) ? none : rit->second;
				std::ostringstream where;
				where << "GPU " << src << " -> GPU " << dst << " on channel " << chan;
				if (!r.merged.empty()){
					// A contributor's connection into an in-switch reduction. Fatal, as for a multicast:
					// the switches pair the contributors' streams packet by packet, so a second stream on
					// one of them, or a count that differs, misaligns every packet after it.
					std::ostringstream tbs;
					for (size_t i = 0; i < uses.size(); ++i)
						tbs << (i ? ", " : "") << "tb " << uses[i].bid << " send=\"" << groupStr(uses[i].group) << "\"";
					if (multicast || uses.size() > 1 || r.tbs > 1){
						NS_LOG_UNCOND("Algorithm XML: " << where.str() << " carries GPU " << dst << " tb " << r.mergedBid
							<< "'s in-switch reduction of {" << groupStr(r.merged) << "}, and also " << (r.tbs > 1
							? std::to_string(r.tbs - 1) + " other receiving threadblock(s)" : "other sends (" + tbs.str() + ")")
							<< ". A reduce tree must be the only stream on each of its contributors' connections.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (r.steps != steps || r.cnt != cnt || uses[0].stepsWithId != steps || uses[0].flowIds != r.flowIds){
						NS_LOG_UNCOND("Algorithm XML: " << where.str() << ": GPU " << src << " tb " << uses[0].bid << " sends "
							<< steps << " step(s) / " << cnt << " chunk(s) (" << uses[0].stepsWithId << " with a flow id), but GPU "
							<< dst << " tb " << r.mergedBid << " merges " << r.steps << " step(s) / " << r.cnt << " chunk(s) from {"
							<< groupStr(r.merged) << "}" << (uses[0].flowIds != r.flowIds ? " under another flow id" : "")
							<< ". Every contributor must send, op for op and under the tree's flow id, what the merged receive takes.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					continue;
				}
				if (multicast){
					// A tree must own its connection. The receiver matches arrivals per (sender,
					// channel) in post order, so a second stream on it -- a unicast along one of the
					// tree's branches, or another tree -- would interleave with the tree's bytes.
					// TE-CCL's channel allocator guarantees this (multicast_output_design.md 4.4).
					if (uses.size() > 1){
						std::ostringstream tbs;
						for (size_t i = 0; i < uses.size(); ++i)
							tbs << (i ? ", " : "") << "tb " << uses[i].bid << " send=\"" << groupStr(uses[i].group) << "\"";
						NS_LOG_UNCOND("Algorithm XML: " << where.str() << " is used by " << uses.size()
							<< " threadblocks (" << tbs.str() << "), at least one a multicast. A multicast tree"
							<< " must be the only stream on each of its connections.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (r.steps != steps || r.cnt != cnt){
						NS_LOG_UNCOND("Algorithm XML: " << where.str() << ": GPU " << src << " tb " << uses[0].bid
							<< " multicasts " << steps << " step(s) / " << cnt << " chunk(s) to {" << groupStr(uses[0].group)
							<< "}, but GPU " << dst << " posts " << r.steps << " recv step(s) / " << r.cnt
							<< " chunk(s) from it. Every receiver of a tree must post one matching recv per send.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					for (uint32_t fid : r.flowIds){
						if (fid != uses[0].flowId){
							NS_LOG_UNCOND("Algorithm XML: " << where.str() << ": GPU " << dst << " receives with mscclflowid "
								<< fid << ", but the tree it belongs to (GPU " << src << " tb " << uses[0].bid
								<< ") sends with " << uses[0].flowId << ".");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
					}
				} else if (r.steps != steps || r.cnt != cnt){
					if (unicastMismatches++ == 0){
						std::ostringstream o;
						o << where.str() << ": " << steps << " send step(s) / " << cnt << " chunk(s) vs "
						  << r.steps << " recv step(s) / " << r.cnt << " chunk(s)";
						firstUnicastMismatch = o.str();
					}
				}
			}
			for (const auto& [key, r] : recvUses){
				if (sendUses.count(key)) continue;
				const auto& [src, dst, chan] = key;
				if (!r.merged.empty()){
					NS_LOG_UNCOND("Algorithm XML: GPU " << dst << " tb " << r.mergedBid << " merges {" << groupStr(r.merged)
						<< "} on channel " << chan << ", but contributor GPU " << src << " sends nothing to it there.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (unicastMismatches++ == 0){
					std::ostringstream o;
					o << "GPU " << src << " -> GPU " << dst << " on channel " << chan << ": 0 send steps vs "
					  << r.steps << " recv step(s)";
					firstUnicastMismatch = o.str();
				}
			}
			if (unicastMismatches > 0){
				NS_LOG_UNCOND("Algorithm XML: WARNING -- " << unicastMismatches << " unicast connection(s) whose"
					<< " send and recv steps disagree, e.g. " << firstUnicastMismatch << ". Arrivals are matched"
					<< " by position, so such a connection misplaces data or hangs.");
			}
			if (m_nMulticastBlocks > 0){
				NS_LOG_UNCOND("Algorithm XML: " << m_nMulticastBlocks << " switch-multicast threadblock(s) carrying "
					<< m_nMulticastSendSteps << " send step(s); every receiver posts a matching recv stream.");
			}
			if (m_nMergeBlocks > 0){
				NS_LOG_UNCOND("Algorithm XML: " << m_nMergeBlocks << " in-switch reduction threadblock(s) taking "
					<< m_nMergeRecvSteps << " merged receive step(s) over " << m_reduceTrees.size()
					<< " reduce tree(s); every contributor sends a matching stream.");
			}
		}

		std::sort(m_activeGpuIds.begin(), m_activeGpuIds.end());
		std::sort(m_dataGpuIds.begin(), m_dataGpuIds.end());
		std::sort(m_relayGpuIds.begin(), m_relayGpuIds.end());
		if (!m_relayGpuIds.empty()){
			std::ostringstream relayOss;
			for (size_t i = 0; i < m_relayGpuIds.size(); ++i)
				relayOss << (i ? ", " : "") << m_relayGpuIds[i];
			NS_LOG_UNCOND("MSCCL: " << m_dataGpuIds.size() << " data GPUs, plus "
				<< m_relayGpuIds.size() << " relay GPU(s) carrying threadblocks but no input "
				<< "chunks (" << relayOss.str() << "). Relays run their steps but hold no slice "
				<< "of the collective, so they are excluded from participant ranks.");
		}

		// Unconditional, like the switch-JSON summary. A schedule from a time-indexed solver is
		// congestion-free only because its network dependences separate flows into epochs; if
		// this reports 0 while the XML is full of them, the attribute names have drifted and the
		// run will release every flow at once -- which looks like a congested fabric rather than
		// like a parse bug, and is very expensive to diagnose from the other end.
		NS_LOG_UNCOND("Algorithm XML: honoring " << m_nNetDeps << " network dependence(s) and "
			<< m_nPacingDeps << " epoch-pacing depid(s) over " << m_nSendSteps << " send step(s); "
			<< m_nRemoteDeps << " remote gate(s) fed by " << m_nRemoteNotifies << " remote notification(s)"
			<< " (enforced only with HonorRemoteDeps)."
			<< (m_nNetDeps == 0 && m_nSendSteps > 0
				? " NOTE: no netdepid/netdeps found -- every send is released as soon as its data"
				  " dependences allow, so a time-indexed schedule will not be paced as solved."
				: ""));
		if (m_nNvlinkDeps > 0){
			NS_LOG_UNCOND("Algorithm XML: " << m_nNvlinkDeps << " NVLink ordering gate(s) (nvdepid/nvdeps), "
				"enforced only with HonorNvlinkDeps.");
		}

		return ALGO_PARSE_SUCCESS;
	#else
	NS_FATAL_ERROR("libxml2 support not enabled");
	#endif
 	} // ParseAlgoXml

	// Collects every port on `sw` that reaches `target`, so a switch JSON rule -- which names a
	// next-hop *node*, not a link -- can be validated and installed against all of them. Returns
	// false only in the case actually worth warning about: the algorithm dictates a next hop that
	// this switch has no link to at all. Multiple ports toward one neighbor is not an error but
	// the normal fat-tree case (parallel leaf uplinks to the same spine); all of them are handed
	// back and SwitchNode picks per flow, since any of them realizes the dictated path.
	// Lazily maps out every qbb port of `node` by the neighbor it reaches, on first touch.
	// Called for switches (to validate/resolve a rule's out port) and for GPUs (to find which
	// of a multi-homed sender's NICs faces a given leaf) -- the walk is identical for both.
	std::map<uint32_t, std::vector<uint32_t>>& AlgoTopology::SwitchPortCache(Ptr<Node> node){
		uint32_t swId = node->GetId();
		auto cached = m_switchPortCache.find(swId);
		if (cached != m_switchPortCache.end()) return cached->second;

		std::map<uint32_t, std::vector<uint32_t>>& neighbors = m_switchPortCache[swId];
		for (uint32_t i = 0; i < node->GetNDevices(); ++i){
			Ptr<NetDevice> dev = node->GetDevice(i);
			Ptr<QbbChannel> channel = DynamicCast<QbbChannel>(dev->GetChannel());
			if (!channel) continue;
			Ptr<NetDevice> other = (channel->GetDevice(0) == dev) ? channel->GetDevice(1) : channel->GetDevice(0);
			neighbors[other->GetNode()->GetId()].push_back(dev->GetIfIndex());
		}
		return neighbors;
	}

	bool AlgoTopology::ResolveOutPorts(Ptr<SwitchNode> sw, Ptr<Node> target, std::vector<uint32_t>& outIfIndices){
		std::map<uint32_t, std::vector<uint32_t>>& neighbors = SwitchPortCache(sw);
		auto portIt = neighbors.find(target->GetId());
		if (portIt == neighbors.end() || portIt->second.empty()) return false;
		outIfIndices = portIt->second;
		return true;
	}

	// Reverse of ResolveOutPorts: which neighbor does this switch's port `ifIndex` reach?
	// Doubles as the existence check for a JSON-supplied port -- a false return means the
	// index names no qbb port on this switch, so nothing could be forwarded out of it.
	bool AlgoTopology::ResolvePortNeighbor(Ptr<SwitchNode> sw, uint32_t ifIndex, uint32_t& neighborNodeId){
		for (const auto& [neighbor, ports] : SwitchPortCache(sw)){
			if (std::find(ports.begin(), ports.end(), ifIndex) != ports.end()){
				neighborNodeId = neighbor;
				return true;
			}
		}
		return false;
	}

	// The switch JSON pins each flow to a path but says nothing about which NIC the *sender*
	// should inject on, and on a multi-homed fabric (e.g. dual-plane, one NIC per plane) that
	// choice decides the whole path: inject on the wrong plane and every switch along it misses
	// the flow's rules entirely and falls back to ECMP, so the schedule is silently ignored.
	// The intended NIC is recoverable, though -- it is the sender's port facing this flow's
	// *ingress* switch, i.e. whichever switch in the flow's rule set neighbors the sender. This
	// runs per rule and simply notices when `sw` is that switch.
	void AlgoTopology::ResolveScheduledNics(Ptr<SwitchNode> sw, uint32_t flowId){
		auto ep = m_flowEndpoints.find(flowId);
		if (ep == m_flowEndpoints.end()) return; // rule for a flow the XML never sends

		Ptr<Node> srcGpu = GetGpuNode((int) ep->second.srcGpu);
		if (!srcGpu) return;
		std::map<uint32_t, std::vector<uint32_t>>& gpuPorts = SwitchPortCache(srcGpu);
		auto facing = gpuPorts.find(sw->GetId());
		if (facing == gpuPorts.end() || facing->second.empty()) return; // not the ingress hop

		// Multiple NICs from one GPU to one leaf would make "the" scheduled NIC ambiguous; no
		// topology built so far does that, and taking the first keeps the flow on the dictated
		// path either way (both ports reach the same switch).
		uint32_t nic = facing->second.front();
		// A route spread over several channels (ncclize --max-steps-per-tb) carries one flow id on
		// each of their connections: every one of them must enter on the flow's NIC.
		for (int chan : ep->second.chans){
		ConnectionKey key{ep->second.srcGpu, ep->second.peer, chan,
			ep->second.peer == MSCCL_PEER_MULTICAST ? ep->second.peers : std::vector<int16_t>()};
		auto [it, inserted] = m_scheduledNic.emplace(key, nic);
		if (!inserted && it->second != nic && m_scheduledNicConflicts.insert(key).second){
			// RdmaHw binds a qp to one NIC for its lifetime, and MSCCL opens exactly one qp per
			// (peer, channel), so a schedule that spreads one connection's flows across NICs
			// cannot be realized. Report it and leave the connection unpinned (see
			// PublishScheduledNics) rather than honoring whichever flow happened to parse first.
			NS_LOG_WARN("Switch JSON: gpu " << ep->second.srcGpu << " -> peer " << ep->second.peer
				<< " on channel " << ep->second.chan << " has flows entering the fabric on two "
				<< "different NICs (ifIndex " << it->second << " and " << nic << "). One RDMA "
				<< "connection can only use one NIC, so this connection will keep RdmaHw's ECMP "
				<< "hashing instead. Re-solve with the plane held constant per (src, dst, channel).");
		}
		}
	}

	void AlgoTopology::PublishScheduledNics(){
		uint32_t pinned = 0, pinnedMulticast = 0;
		for (const auto& [key, nic] : m_scheduledNic){
			if (m_scheduledNicConflicts.count(key)) continue;
			Ptr<GPU> gpu = DynamicCast<GPU, Node>(GetGpuNode((int) key.srcGpu));
			if (!gpu) continue;
			if (key.peer == MSCCL_PEER_MULTICAST){
				gpu->PushGroupNic(key.group, key.chan, nic);
				++pinnedMulticast;
				continue;
			}
			gpu->PushPeerNic(key.peer, key.chan, nic);
			++pinned;
		}
		// Separate line, so the unicast summary below reads exactly as it always has.
		if (pinnedMulticast > 0){
			NS_LOG_UNCOND("Switch JSON: pinned the tree-root NIC on " << pinnedMulticast
				<< " multicast connection(s).");
		}
		// Unconditional (not NS_LOG_INFO): silently pinning nothing -- the failure mode when the
		// XML and JSON disagree about flow ids -- is indistinguishable from a working run except
		// by the performance it quietly fails to deliver.
		NS_LOG_UNCOND("Switch JSON: pinned the scheduled egress NIC on " << pinned
			<< " RDMA connection(s); " << m_scheduledNicConflicts.size()
			<< " left unpinned due to conflicting plane assignments.");
	}

	AlgoParseResult AlgoTopology::ParseSwitchJson(const char* file_path,
			bool installSwitchRules, bool pinNics){
		std::ifstream in(file_path);
		if (!in.is_open()) return AlgoParseResult::FILE_READ_ERROR;

		// As in ParseAlgoXml, a re-parse replaces the routing wholesale.
		m_scheduledNic.clear();
		m_scheduledNicConflicts.clear();

		nlohmann::json root;
		try {
			in >> root;

			// "format": 2 (TE-CCL's multicast-aware ncclize) changes what a port LIST means --
			// replicate to every port, where format 1's port array means "spread over these
			// parallel links" -- so the version decides the reading and an unknown one is refused.
			int format = 1;
			if (root.contains("format")){
				if (!root["format"].is_number_integer()){
					NS_LOG_UNCOND("Switch JSON: \"format\" in " << file_path << " is not an integer.");
					return AlgoParseResult::JSON_PARSE_ERROR;
				}
				format = root["format"].get<int>();
			}
			if (format != 1 && format != 2){
				NS_LOG_UNCOND("Switch JSON: " << file_path << " is format " << format
					<< "; this simulator reads formats 1 and 2.");
				return AlgoParseResult::JSON_PARSE_ERROR;
			}

			if (!root.contains("switches") || !root["switches"].is_object()){
				NS_LOG_WARN("Switch JSON: missing top-level \"switches\" object in " << file_path);
				return AlgoParseResult::JSON_PARSE_ERROR;
			}

			if (format == 2) return ParseSwitchJsonFormat2(JsonDoc{root}, file_path, installSwitchRules, pinNics);

			// Format 1 names one next hop per (switch, flow), so it cannot express a tree.
			if (m_nMulticastBlocks > 0){
				NS_LOG_UNCOND("Switch JSON: the algorithm XML has " << m_nMulticastBlocks << " multicast "
					<< "threadblock(s), but " << file_path << " is format 1, which cannot say where a switch "
					<< "replicates. Regenerate it with the multicast-aware ncclize (format 2).");
				return AlgoParseResult::INVALID_USE_ERROR;
			}

			for (auto& [switchIdStr, flows] : root["switches"].items()){
				int switchId = std::stoi(switchIdStr);
				Ptr<Node> swNodeBase = GetSwitchNode(switchId);
				if (!swNodeBase) return AlgoParseResult::INVALID_USE_ERROR;
				Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(swNodeBase);
				if (!sw){
					NS_LOG_WARN("Switch JSON: node " << switchId << " is not a SwitchNode");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				// Gated, but the rest of the loop still runs when it is off: the same walk records
				// each flow's ingress NIC, which is what pinNics publishes below. That is the
				// whole point of the split -- one parse can feed either side, or both.
				if (installSwitchRules) sw->SetAttribute("CustomFlowForwarding", BooleanValue(true));

				for (auto& [flowIdStr, entry] : flows.items()){
					uint32_t flowId = static_cast<uint32_t>(std::stoul(flowIdStr));
					int srcGpu = entry.value("src_gpu", -1);
					int dstGpu = entry.value("dst_gpu", -1);
					int step = entry.value("step", -1);

					// "port" is the authoritative forwarding field: this switch's own outgoing
					// device index(es). When present it alone decides where the flow goes, and
					// next_hop/next_hop_type become documentation -- cross-checked and warned
					// about below, but never allowed to override the port. Giving an array
					// spreads one flow across several parallel links (SwitchNode then picks per
					// flow), which is how a leaf's multiple uplinks to one spine get used.
					// When "port" is absent -- every JSON written so far -- fall back to
					// resolving next_hop to all ports that reach the named neighbor.
					const bool hasPort = entry.contains("port");
					// "ports" is format 2's replicate list; read here as a spread list it would
					// quietly deliver a multicast to one receiver. The file forgot its version.
					if (entry.contains("ports")){
						NS_LOG_UNCOND("Switch JSON: switch " << switchId << ", flow " << flowId << " has a format-2 "
							<< "\"ports\" list, but " << file_path << " does not declare \"format\": 2.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					// Both next_hop fields are optional once "port" carries the decision; a
					// missing or unresolvable next_hop then only weakens the cross-check.
					std::string nextHopType = entry.value("next_hop_type", std::string());
					int nextHop = entry.value("next_hop", -1);
					Ptr<Node> target;
					if (nextHopType == "gpu"){
						target = GetGpuNode(nextHop);
					} else if (nextHopType == "switch"){
						target = GetSwitchNode(nextHop);
					} else if (!nextHopType.empty()){
						NS_LOG_WARN("Switch JSON: unknown next_hop_type \"" << nextHopType << "\" for switch " << switchId << ", flow " << flowId);
						if (!hasPort) return AlgoParseResult::INVALID_USE_ERROR;
					} else if (!hasPort){
						NS_LOG_WARN("Switch JSON: switch " << switchId << ", flow " << flowId << " has neither \"port\" nor \"next_hop_type\" -- no way to decide an out port");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (!target && !nextHopType.empty()){
						NS_LOG_WARN("Switch JSON: switch " << switchId << ", flow " << flowId << ": next_hop " << nextHop << " (" << nextHopType << ") is not a known node");
						if (!hasPort) return AlgoParseResult::INVALID_USE_ERROR;
					}

					std::vector<uint32_t> outIfIndices;
					if (hasPort){
						const nlohmann::json& portField = entry.at("port");
						if (portField.is_array()){
							for (const auto& portVal : portField) outIfIndices.push_back(portVal.get<uint32_t>());
						} else {
							outIfIndices.push_back(portField.get<uint32_t>());
						}
						if (outIfIndices.empty()){
							NS_LOG_WARN("Switch JSON: switch " << switchId << ", flow " << flowId << " has an empty \"port\" list");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
						// A port index that names no qbb port on this switch stays fatal even
						// though next_hop is not: there is no link to forward the flow out of,
						// so unlike a stale next_hop this cannot be downgraded to a warning.
						for (uint32_t ifIndex : outIfIndices){
							uint32_t neighborId = 0;
							if (!ResolvePortNeighbor(sw, ifIndex, neighborId)){
								NS_LOG_WARN("Switch JSON: switch " << switchId << ", flow " << flowId << ": port " << ifIndex << " is not a qbb port on this switch (it has " << sw->GetNDevices() << " device(s)). Check that the generator numbers ports by ns-3 device index.");
								return AlgoParseResult::INVALID_USE_ERROR;
							}
							if (target && neighborId != target->GetId()){
								NS_LOG_WARN("Switch JSON: switch " << switchId << ", flow " << flowId << ": port " << ifIndex << " reaches node " << neighborId << ", not the declared next_hop " << nextHop << " (" << nextHopType << ", node " << target->GetId() << "). Forwarding follows the port; next_hop looks stale.");
							}
						}
					} else if (!ResolveOutPorts(sw, target, outIfIndices)){
						NS_LOG_WARN("Switch JSON: switch " << switchId << " has no link toward next_hop " << nextHop << " (" << nextHopType << ") for flow " << flowId);
						return AlgoParseResult::INVALID_USE_ERROR;
					}

					// Independently gated: the rule is the network-side effect, ResolveScheduledNics
					// the host-side one. Both still need the port resolution above, so the parse
					// runs in full either way and only the two publications are switched off.
					if (installSwitchRules) sw->AddFlowForwardingRule(flowId, outIfIndices);
					if (pinNics) ResolveScheduledNics(sw, flowId);
					std::ostringstream portList;
					for (size_t p = 0; p < outIfIndices.size(); ++p){
						if (p) portList << ",";
						portList << outIfIndices[p];
					}
					NS_LOG_INFO("Switch " << switchId << ": flow " << flowId << " (gpu " << srcGpu << " -> gpu " << dstGpu << ", step " << step << ") -> port(s) " << portList.str());
				}
			}
		} catch (const std::exception& e) {
			NS_LOG_WARN("Switch JSON: error parsing " << file_path << ": " << e.what());
			return AlgoParseResult::JSON_PARSE_ERROR;
		}

		// Only after every rule has been seen: a conflicting connection may not reveal itself
		// until its second flow, so publishing incrementally could pin one that later conflicts.
		if (pinNics) PublishScheduledNics();
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	// Format 2 (see TE-CCL teccl/ncclize/multicast_output_design.md section 5):
	//
	//   "flows":    flow id -> {src_gpu, branches: [{dst_gpu, switches: [TE-CCL ids]}]}, the route
	//               each id names. A unicast is the one-branch case.
	//   "switches": JSON switch index -> flow id -> {ports: [...], next_hops: [...]}. "ports" is
	//               authoritative and a packet goes out EVERY listed port; "next_hops" is the
	//               matching debug list, cross-checked and warned about like format 1's next_hop.
	//
	// Beyond reading it, this checks the file against the two things it can disagree with: the
	// XML (each flow id has the same sender and receiver set in both), and the ns-3 wiring
	// (following each tree's ports from its root reaches exactly its receivers). The generator
	// runs the same table check, but only against its own model of the topology, and a port
	// numbering slip on either side would otherwise surface only as a hang. Throws on a
	// malformed value; ParseSwitchJson's catch turns that into JSON_PARSE_ERROR.
	AlgoParseResult AlgoTopology::ParseSwitchJsonFormat2(const JsonDoc& doc, const char* file_path,
			bool installSwitchRules, bool pinNics){
		const nlohmann::json& root = doc.root;
		const int nGpus = GetNGpuNodes();
		auto setStr = [](const std::vector<int16_t>& g){
			std::ostringstream o;
			for (size_t i = 0; i < g.size(); ++i) o << (i ? "," : "") << g[i];
			return o.str();
		};

		if (!root.contains("flows") || !root["flows"].is_object()){
			NS_LOG_UNCOND("Switch JSON: " << file_path << " is format 2 but has no \"flows\" object.");
			return AlgoParseResult::JSON_PARSE_ERROR;
		}

		// TE-CCL node id -> JSON switch index, which is how a tree's root (named by TE-CCL id in
		// "flows") is found among the programmed switches.
		std::map<int, int> tecclToSwitchIdx;
		if (root.contains("switch_id_map")){
			for (const auto& [idxStr, teccl] : root["switch_id_map"].items()){
				if (!tecclToSwitchIdx.emplace(teccl.get<int>(), std::stoi(idxStr)).second){
					NS_LOG_UNCOND("Switch JSON: switch_id_map maps two switch indices to TE-CCL node "
						<< teccl.get<int>() << ".");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
			}
		}

		// ---- routes ----
		std::map<uint32_t, JsonFlow> flows;
		for (const auto& [fidStr, f] : root["flows"].items()){
			const uint32_t fid = static_cast<uint32_t>(std::stoul(fidStr));
			if (f.contains("legs")){
				// An in-switch reduction (TE-CCL reduction_design.md 8.3.1): every contributor's leg to
				// the one receiver, merged by the switches where the legs meet.
				if (!f.contains("dst_gpu") || !f["legs"].is_array() || f["legs"].size() < 2){
					NS_LOG_UNCOND("Switch JSON: flows[" << fid << "] is an in-switch reduction (\"legs\"), which needs"
						<< " dst_gpu and at least two legs.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				const int dst = f["dst_gpu"].get<int>();
				JsonFlow jf{-1, {(int16_t) dst}, -1, {}};
				for (const auto& leg : f["legs"]){
					const int src = leg.at("src_gpu").get<int>();
					const nlohmann::json& sws = leg.at("switches");
					if (!sws.is_array() || sws.empty()){
						NS_LOG_UNCOND("Switch JSON: flows[" << fid << "]'s leg from GPU " << src << " lists no switches; a"
							<< " merged stream can only meet another in a switch.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					std::vector<int> path;
					for (const auto& sw : sws) path.push_back(sw.get<int>());
					jf.legs.emplace_back((int16_t) src, path);
				}
				std::sort(jf.legs.begin(), jf.legs.end());
				bool bad = dst < 0 || dst >= nGpus;
				for (size_t i = 0; i < jf.legs.size(); ++i){
					const int src = jf.legs[i].first;
					bad |= src < 0 || src >= nGpus || src == dst || (i > 0 && src == jf.legs[i - 1].first);
				}
				if (bad){
					NS_LOG_UNCOND("Switch JSON: flows[" << fid << "] (an in-switch reduction to GPU " << dst << ") must name a"
						<< " receiver and distinct other contributors among the " << nGpus << " GPUs.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				flows[fid] = jf;
				continue;
			}
			if (!f.contains("src_gpu") || !f.contains("branches") || !f["branches"].is_array() || f["branches"].empty()){
				NS_LOG_UNCOND("Switch JSON: flows[" << fid << "] needs src_gpu and a non-empty branches list.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			JsonFlow jf{f["src_gpu"].get<int>(), {}, -1};
			for (const auto& b : f["branches"]){
				const int dst = b.at("dst_gpu").get<int>();
				const nlohmann::json& sws = b.at("switches");
				// A unicast whose route crosses no programmable switch (an NVLink-only pair: ncclize
				// b560f5e lists every flow id it assigns) has nothing to program, and is kept only so
				// the XML's flow id is known. A multicast branch always starts at its tree's root.
				if (sws.is_array() && sws.empty() && f["branches"].size() == 1){
					jf.dsts.push_back((int16_t) dst);
					continue;
				}
				if (!sws.is_array() || sws.empty()){
					NS_LOG_UNCOND("Switch JSON: flows[" << fid << "]'s branch to GPU " << dst << " lists no switches.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				const int first = sws[0].get<int>();
				if (jf.rootTecclId == -1) jf.rootTecclId = first;
				else if (first != jf.rootTecclId){
					// One send stream leaves the GPU on one link, so every branch starts at the
					// same switch; two roots would mean two streams, i.e. not one multicast.
					NS_LOG_UNCOND("Switch JSON: flows[" << fid << "]'s branches start at different switches ("
						<< jf.rootTecclId << " and " << first << "); a tree has one root.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				jf.dsts.push_back((int16_t) dst);
			}
			std::sort(jf.dsts.begin(), jf.dsts.end());
			bool bad = jf.srcGpu < 0 || jf.srcGpu >= nGpus;
			for (size_t i = 0; i < jf.dsts.size(); ++i){
				bad |= jf.dsts[i] < 0 || jf.dsts[i] >= nGpus || jf.dsts[i] == jf.srcGpu
				    || (i > 0 && jf.dsts[i] == jf.dsts[i - 1]);
			}
			if (bad){
				NS_LOG_UNCOND("Switch JSON: flows[" << fid << "] (GPU " << jf.srcGpu << " -> {" << setStr(jf.dsts)
					<< "}) must name a sender and distinct other receivers among the " << nGpus << " GPUs.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			flows[fid] = jf;
		}

		// ---- the routes must be the XML's ----
		int xmlOnly = 0, jsonOnly = 0;
		for (const auto& [fid, ep] : m_flowEndpoints){
			auto it = flows.find(fid);
			if (it == flows.end()){
				if (ep.peers.size() > 1){
					NS_LOG_UNCOND("Switch JSON: the XML multicasts flow " << fid << " (GPU " << ep.srcGpu << " -> {"
						<< setStr(ep.peers) << "}), but " << file_path << " has no route for it.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				++xmlOnly;
				continue;
			}
			if (it->second.srcGpu != (int) ep.srcGpu || it->second.dsts != ep.peers){
				NS_LOG_UNCOND("Switch JSON: flow " << fid << " is GPU " << ep.srcGpu << " -> {" << setStr(ep.peers)
					<< "} in the XML but GPU " << it->second.srcGpu << " -> {" << setStr(it->second.dsts)
					<< "} in " << file_path << ". The two files are from different solves.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
		}
		for (auto& [fid, tree] : m_reduceTrees){
			auto it = flows.find(fid);
			std::ostringstream xmlSide;
			xmlSide << "GPU " << tree.dstGpu << " <- {" << setStr(tree.contributors) << "}";
			if (it == flows.end()){
				NS_LOG_UNCOND("Switch JSON: the XML reduces flow " << fid << " in the switches (" << xmlSide.str()
					<< "), but " << file_path << " has no route for it.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			std::vector<int16_t> srcs;
			for (const auto& leg : it->second.legs) srcs.push_back(leg.first);
			if (!it->second.IsReduce() || it->second.dsts[0] != tree.dstGpu || srcs != tree.contributors){
				NS_LOG_UNCOND("Switch JSON: flow " << fid << " is the in-switch reduction " << xmlSide.str() << " in the XML but "
					<< (it->second.IsReduce() ? "GPU " + std::to_string(it->second.dsts[0]) + " <- {" + setStr(srcs) + "}"
					                          : std::string("not a reduction (no \"legs\")"))
					<< " in " << file_path << ". The two files are from different solves.");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			tree.routed = true;
		}
		for (const auto& [fid, jf] : flows) if (!m_flowEndpoints.count(fid) && !m_reduceTrees.count(fid)) ++jsonOnly;

		// ---- per-switch entries ----
		std::map<uint32_t, std::map<int, std::vector<uint32_t>>> rules; // flow -> switch index -> ports
		std::map<uint32_t, std::map<int, JsonReduce>> reduceRules;     // flow -> switch index -> merge
		uint32_t nRules = 0, nReplicating = 0, nReducing = 0;
		for (const auto& [switchIdStr, entries] : root["switches"].items()){
			const int switchId = std::stoi(switchIdStr);
			Ptr<Node> swNodeBase = GetSwitchNode(switchId);
			if (!swNodeBase) return AlgoParseResult::INVALID_USE_ERROR;
			Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(swNodeBase);
			if (!sw){
				NS_LOG_WARN("Switch JSON: node " << switchId << " is not a SwitchNode");
				return AlgoParseResult::INVALID_USE_ERROR;
			}
			if (installSwitchRules) sw->SetAttribute("CustomFlowForwarding", BooleanValue(true));

			for (const auto& [fidStr, entry] : entries.items()){
				const uint32_t fid = static_cast<uint32_t>(std::stoul(fidStr));
				std::ostringstream where;
				where << "Switch JSON: switch " << switchId << ", flow " << fid;
				auto fit = flows.find(fid);
				if (fit == flows.end()){
					NS_LOG_UNCOND(where.str() << " has a forwarding entry but no route in \"flows\".");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (entry.contains("port")){
					NS_LOG_UNCOND(where.str() << " uses format 1's \"port\"; a format-2 entry carries \"ports\".");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (!entry.contains("ports") || !entry["ports"].is_array() || entry["ports"].empty()){
					NS_LOG_UNCOND(where.str() << " needs a non-empty \"ports\" list.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				std::vector<uint32_t> ports;
				for (const auto& p : entry["ports"]) ports.push_back(p.get<uint32_t>());
				if (std::set<uint32_t>(ports.begin(), ports.end()).size() != ports.size()){
					NS_LOG_UNCOND(where.str() << " lists a port twice, which would send two copies down one link.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				const bool replicate = ports.size() > 1;
				// Format 2 has no "spread over parallel links" reading: several ports always means
				// copies, which a one-receiver route cannot want.
				if (replicate && fit->second.IsReduce()){
					NS_LOG_UNCOND(where.str() << " is an in-switch reduction toward GPU " << fit->second.dsts[0] << " but lists "
						<< ports.size() << " ports; a reduction's stream leaves every switch by one.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (replicate && fit->second.dsts.size() < 2){
					NS_LOG_UNCOND(where.str() << " is a unicast (GPU " << fit->second.srcGpu << " -> GPU "
						<< fit->second.dsts[0] << ") but lists " << ports.size() << " ports; in format 2 that "
						<< "would replicate it.");
					return AlgoParseResult::INVALID_USE_ERROR;
				}
				if (entry.contains("reduce")){
					if (!fit->second.IsReduce()){
						NS_LOG_UNCOND(where.str() << " has a \"reduce\" block, but the flow is not an in-switch reduction.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					const nlohmann::json& rb = entry["reduce"];
					JsonReduce red{rb.at("expected").get<uint32_t>(), {}};
					for (const auto& p : rb.at("in_ports")) red.inPorts.push_back(p.get<uint32_t>());
					if (red.expected < 2 || red.inPorts.size() != red.expected
						|| std::set<uint32_t>(red.inPorts.begin(), red.inPorts.end()).size() != red.inPorts.size()){
						NS_LOG_UNCOND(where.str() << "'s reduce block expects " << red.expected << " stream(s) on "
							<< red.inPorts.size() << " in_port(s); it must sum at least two, one per distinct in_port.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					for (uint32_t p : red.inPorts){
						uint32_t nbr = 0;
						if (!ResolvePortNeighbor(sw, p, nbr)){
							NS_LOG_UNCOND(where.str() << "'s reduce block names in_port " << p << ", which is not a qbb port on this switch.");
							return AlgoParseResult::INVALID_USE_ERROR;
						}
					}
					reduceRules[fid][switchId] = red;
					if (installSwitchRules) sw->AddFlowReduceRule(fid, red.inPorts, red.expected);
					++nReducing;
				}

				const nlohmann::json* hops = nullptr;
				if (entry.contains("next_hops")){
					if (entry["next_hops"].is_array() && entry["next_hops"].size() == ports.size()) hops = &entry["next_hops"];
					else NS_LOG_WARN(where.str() << ": next_hops does not pair up with ports; not cross-checked.");
				}
				for (size_t i = 0; i < ports.size(); ++i){
					uint32_t neighborId = 0;
					if (!ResolvePortNeighbor(sw, ports[i], neighborId)){
						NS_LOG_UNCOND(where.str() << ": port " << ports[i] << " is not a qbb port on this switch (it has "
							<< sw->GetNDevices() << " device(s)). Check that the generator numbers ports by ns-3 device index.");
						return AlgoParseResult::INVALID_USE_ERROR;
					}
					if (!hops) continue;
					const nlohmann::json& hop = (*hops)[i];
					const std::string type = hop.value("type", std::string());
					const int id = hop.value("id", -1);
					Ptr<Node> target = type == "gpu" ? GetGpuNode(id) : type == "switch" ? GetSwitchNode(id) : nullptr;
					if (!target || target->GetId() != neighborId){
						NS_LOG_WARN(where.str() << ": port " << ports[i] << " reaches node " << neighborId
							<< ", not the declared next hop " << type << " " << id << ". Forwarding follows the port.");
					}
				}

				rules[fid][switchId] = ports;
				if (installSwitchRules) sw->AddFlowForwardingRule(fid, ports, replicate);
				++nRules;
				if (replicate) ++nReplicating;
				// A unicast's egress NIC is found exactly as in format 1. A tree's is taken from its
				// root below: several of its switches can neighbor the sender (a tree that comes
				// back through the sender's other plane), and only the root is where it enters.
				if (pinNics && fit->second.dsts.size() == 1) ResolveScheduledNics(sw, fid);
				NS_LOG_INFO(where.str() << " (gpu " << fit->second.srcGpu << " -> {" << setStr(fit->second.dsts)
					<< "}) -> " << (replicate ? "replicate to" : "port") << " " << ports.size() << " port(s)");
			}
		}

		// ---- every tree, walked over the real wiring ----
		int nTrees = 0, nReduceTrees = 0;
		std::map<size_t, int> fanout, fanin;
		for (const auto& [fid, jf] : flows){
			if (jf.IsReduce()){
				AlgoParseResult res = CheckReduceTree(fid, jf, tecclToSwitchIdx, rules, reduceRules, pinNics);
				if (res != AlgoParseResult::ALGO_PARSE_SUCCESS) return res;
				++nReduceTrees;
				++fanin[jf.legs.size()];
				continue;
			}
			if (jf.dsts.size() < 2) continue;
			AlgoParseResult res = CheckMulticastTree(fid, jf, tecclToSwitchIdx, rules);
			if (res != AlgoParseResult::ALGO_PARSE_SUCCESS) return res;
			++nTrees;
			++fanout[jf.dsts.size()];
			if (pinNics){
				Ptr<SwitchNode> rootSw = DynamicCast<SwitchNode>(GetSwitchNode(tecclToSwitchIdx.at(jf.rootTecclId)));
				ResolveScheduledNics(rootSw, fid);
			}
		}

		std::ostringstream fan;
		for (const auto& [n, k] : fanout) fan << (fan.tellp() > 0 ? ", " : "") << k << " to " << n;
		NS_LOG_UNCOND("Switch JSON (format 2): " << flows.size() << " route(s), " << nTrees << " multicast tree(s)"
			<< (nTrees ? " (" + fan.str() + " receivers)" : std::string()) << "; " << nRules << " forwarding rule(s), "
			<< nReplicating << " replicating" << (installSwitchRules ? "" : " -- parsed but NOT installed (flow forwarding off)")
			<< ". Every tree reaches exactly its receivers over the topology's wiring.");
		if (nReduceTrees > 0){
			std::ostringstream fin;
			for (const auto& [n, k] : fanin) fin << (fin.tellp() > 0 ? ", " : "") << k << " of " << n;
			NS_LOG_UNCOND("Switch JSON (format 2): " << nReduceTrees << " in-switch reduction tree(s) (" << fin.str()
				<< " contributors), merged by " << nReducing << " reduce block(s)"
				<< (installSwitchRules ? "" : " -- parsed but NOT installed (flow forwarding off)")
				<< ". Every leg reaches its receiver, and every merge point sums exactly the streams that meet there.");
		}
		if (xmlOnly || jsonOnly){
			NS_LOG_UNCOND("Switch JSON: WARNING -- " << xmlOnly << " flow id(s) sent in the XML have no route in the JSON"
				<< " (those take ECMP), and " << jsonOnly << " route(s) in the JSON are never sent by the XML.");
		}
		if (pinNics) PublishScheduledNics();
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	AlgoParseResult AlgoTopology::CheckMulticastTree(uint32_t flowId, const JsonFlow& flow,
			const std::map<int, int>& tecclToSwitchIdx,
			const std::map<uint32_t, std::map<int, std::vector<uint32_t>>>& rules){
		auto setStr = [](const std::vector<int16_t>& g){
			std::ostringstream o;
			for (size_t i = 0; i < g.size(); ++i) o << (i ? "," : "") << g[i];
			return o.str();
		};
		auto fail = [&](const std::string& why){
			NS_LOG_UNCOND("Switch JSON: multicast flow " << flowId << " (GPU " << flow.srcGpu << " -> {"
				<< setStr(flow.dsts) << "}) " << why);
			return AlgoParseResult::INVALID_USE_ERROR;
		};

		auto rootIt = tecclToSwitchIdx.find(flow.rootTecclId);
		if (rootIt == tecclToSwitchIdx.end())
			return fail("starts at TE-CCL node " + std::to_string(flow.rootTecclId)
				+ ", which switch_id_map does not list, so no programmed switch begins the tree.");
		const int rootIdx = rootIt->second;
		auto flowRules = rules.find(flowId);
		if (flowRules == rules.end() || !flowRules->second.count(rootIdx))
			return fail("has no forwarding entry on its root switch " + std::to_string(rootIdx) + ".");
		Ptr<Node> src = GetGpuNode(flow.srcGpu);
		Ptr<Node> rootNode = GetSwitchNode(rootIdx);
		if (!src || !rootNode || !SwitchPortCache(src).count(rootNode->GetId()))
			return fail("starts at switch " + std::to_string(rootIdx) + ", which GPU "
				+ std::to_string(flow.srcGpu) + " has no link to.");

		// ns-3 node id -> GPU rank / JSON switch index, to classify what each port reaches.
		std::map<uint32_t, int> gpuOfNode, switchOfNode;
		for (int i = 0; i < GetNGpuNodes(); ++i) gpuOfNode[GetGpuNode(i)->GetId()] = i;
		for (int i = 0; i < GetNSwitchNodes(); ++i) switchOfNode[GetSwitchNode(i)->GetId()] = i;

		std::vector<int16_t> reached;
		std::set<int> visited;
		std::vector<int> pending{rootIdx};
		while (!pending.empty()){
			const int idx = pending.back();
			pending.pop_back();
			if (!visited.insert(idx).second)
				return fail("reaches switch " + std::to_string(idx) + " twice: two branches merge or loop, "
					+ "which would deliver duplicate packets.");
			Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(GetSwitchNode(idx));
			for (uint32_t port : flowRules->second.at(idx)){
				uint32_t nbr = 0;
				if (!ResolvePortNeighbor(sw, port, nbr))
					return fail("uses port " + std::to_string(port) + " of switch " + std::to_string(idx) + ", which is not a qbb port.");
				auto g = gpuOfNode.find(nbr);
				if (g != gpuOfNode.end()){
					reached.push_back((int16_t) g->second);
					continue;
				}
				auto s = switchOfNode.find(nbr);
				if (s == switchOfNode.end())
					return fail("leaves switch " + std::to_string(idx) + " by port " + std::to_string(port)
						+ " toward node " + std::to_string(nbr) + ", which is neither a GPU nor a programmable switch "
						+ "(an NVSwitch, say, forwards by destination address and would deliver to one receiver at most).");
				if (!flowRules->second.count(s->second))
					return fail("continues from switch " + std::to_string(idx) + " to switch " + std::to_string(s->second)
						+ ", which has no entry for the flow and so would not forward it along the tree.");
				pending.push_back(s->second);
			}
		}

		std::sort(reached.begin(), reached.end());
		for (size_t i = 1; i < reached.size(); ++i){
			if (reached[i] == reached[i - 1])
				return fail("delivers to GPU " + std::to_string(reached[i]) + " more than once.");
		}
		if (reached != flow.dsts)
			return fail("reaches {" + setStr(reached) + "} when followed port by port, not its receivers.");
		for (const auto& [idx, ports] : flowRules->second){
			if (!visited.count(idx)){
				NS_LOG_UNCOND("Switch JSON: WARNING -- multicast flow " << flowId << " has an entry on switch " << idx
					<< " that its tree never reaches from the root; it is installed but unused.");
			}
		}
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

	// An in-switch reduction's legs, followed port by port over the ns-3 wiring from each
	// contributor's NIC to the receiver. Beyond reaching the receiver, what is checked is where the
	// switches will merge: a switch at which n >= 2 of the tree's streams arrive (from n distinct
	// predecessors -- the union of the legs is an in-tree, so that is the number of streams) must
	// sum exactly n, on the ports those streams actually arrive on, and a switch where only one
	// arrives must not wait for a second. The arrival port is the far end of the link the
	// predecessor sends on, which on parallel links is exactly one of several ports facing it.
	// Pins each contributor's NIC (its port facing its leg's first switch) as a unicast's is pinned.
	AlgoParseResult AlgoTopology::CheckReduceTree(uint32_t flowId, const JsonFlow& flow,
			const std::map<int, int>& tecclToSwitchIdx,
			const std::map<uint32_t, std::map<int, std::vector<uint32_t>>>& rules,
			const std::map<uint32_t, std::map<int, JsonReduce>>& reduceRules, bool pinNics){
		const int dst = flow.dsts[0];
		auto fail = [&](const std::string& why){
			NS_LOG_UNCOND("Switch JSON: in-switch reduction flow " << flowId << " (to GPU " << dst << ") " << why);
			return AlgoParseResult::INVALID_USE_ERROR;
		};
		auto treeIt = m_reduceTrees.find(flowId);
		const int chan = (treeIt != m_reduceTrees.end()) ? treeIt->second.chan : -1;
		auto flowRules = rules.find(flowId);
		static const std::map<int, JsonReduce> noReduce;
		auto rrIt = reduceRules.find(flowId);
		const std::map<int, JsonReduce>& reduces = (rrIt == reduceRules.end()) ? noReduce : rrIt->second;

		std::map<uint32_t, int> gpuOfNode, switchOfNode;
		for (int i = 0; i < GetNGpuNodes(); ++i) gpuOfNode[GetGpuNode(i)->GetId()] = i;
		for (int i = 0; i < GetNSwitchNodes(); ++i) switchOfNode[GetSwitchNode(i)->GetId()] = i;
		// The far end of `node`'s port `ifIndex`: the neighbor's node id and its port.
		auto farEnd = [](Ptr<Node> node, uint32_t ifIndex, uint32_t& nbrNode, uint32_t& nbrPort) -> bool {
			if (ifIndex >= node->GetNDevices()) return false;
			Ptr<NetDevice> dev = node->GetDevice(ifIndex);
			Ptr<QbbChannel> channel = DynamicCast<QbbChannel>(dev->GetChannel());
			if (!channel) return false;
			Ptr<NetDevice> other = (channel->GetDevice(0) == dev) ? channel->GetDevice(1) : channel->GetDevice(0);
			nbrNode = other->GetNode()->GetId();
			nbrPort = other->GetIfIndex();
			return true;
		};

		// switch index -> predecessor node id -> the port of the switch its stream arrives on
		std::map<int, std::map<uint32_t, uint32_t>> arrivals;
		for (const auto& [src, path] : flow.legs){
			const std::string leg = "'s leg from GPU " + std::to_string(src);
			auto rootIt = tecclToSwitchIdx.find(path[0]);
			if (rootIt == tecclToSwitchIdx.end())
				return fail(leg + " starts at TE-CCL node " + std::to_string(path[0]) + ", which switch_id_map does not list.");
			int idx = rootIt->second;
			Ptr<Node> srcNode = GetGpuNode(src);
			std::map<uint32_t, std::vector<uint32_t>>& srcPorts = SwitchPortCache(srcNode);
			auto facing = srcPorts.find(GetSwitchNode(idx)->GetId());
			if (facing == srcPorts.end() || facing->second.empty())
				return fail(leg + " starts at switch " + std::to_string(idx) + ", which GPU " + std::to_string(src) + " has no link to.");
			// The NIC a unicast pin takes (ResolveScheduledNics: the first port facing the switch).
			const uint32_t nic = facing->second.front();
			uint32_t nbrNode = 0, arrivePort = 0;
			farEnd(srcNode, nic, nbrNode, arrivePort);
			uint32_t pred = srcNode->GetId();
			std::set<int> seen;
			while (true){
				if (!seen.insert(idx).second)
					return fail(leg + " passes switch " + std::to_string(idx) + " twice.");
				auto [ait, fresh] = arrivals[idx].emplace(pred, arrivePort);
				if (!fresh && ait->second != arrivePort)
					return fail(leg + " reaches switch " + std::to_string(idx) + " from node " + std::to_string(pred)
						+ " on port " + std::to_string(arrivePort) + ", where another leg arrives from it on port "
						+ std::to_string(ait->second) + ".");
				if (flowRules == rules.end() || !flowRules->second.count(idx))
					return fail(leg + " reaches switch " + std::to_string(idx) + ", which has no entry for the flow and so"
						+ " would not forward it along the tree.");
				const uint32_t port = flowRules->second.at(idx).front();
				Ptr<Node> swNode = GetSwitchNode(idx);
				if (!farEnd(swNode, port, nbrNode, arrivePort))
					return fail("uses port " + std::to_string(port) + " of switch " + std::to_string(idx) + ", which is not a qbb port.");
				auto g = gpuOfNode.find(nbrNode);
				if (g != gpuOfNode.end()){
					if (g->second != dst)
						return fail(leg + " is delivered to GPU " + std::to_string(g->second) + " by switch "
							+ std::to_string(idx) + ", not to the receiver.");
					break;
				}
				auto sIt = switchOfNode.find(nbrNode);
				if (sIt == switchOfNode.end())
					return fail(leg + " leaves switch " + std::to_string(idx) + " by port " + std::to_string(port)
						+ " toward node " + std::to_string(nbrNode) + ", which is neither a GPU nor a programmable switch,"
						+ " and so cannot merge or be told where the merged stream goes.");
				pred = swNode->GetId();
				idx = sIt->second;
			}
			if (pinNics && treeIt != m_reduceTrees.end()){
				ConnectionKey key{(uint32_t) src, (int16_t) dst, chan, {}};
				auto [it, inserted] = m_scheduledNic.emplace(key, nic);
				if (!inserted && it->second != nic && m_scheduledNicConflicts.insert(key).second){
					NS_LOG_WARN("Switch JSON: gpu " << src << " -> peer " << dst << " on channel " << chan << " has flows"
						<< " entering the fabric on two different NICs (ifIndex " << it->second << " and " << nic << ").");
				}
			}
		}

		for (const auto& [idx, preds] : arrivals){
			auto red = reduces.find(idx);
			if (preds.size() < 2){
				if (red != reduces.end())
					return fail("has a reduce block on switch " + std::to_string(idx) + ", where only one of its streams"
						+ " arrives: the switch would wait forever for a second.");
				continue;
			}
			if (red == reduces.end())
				return fail("has " + std::to_string(preds.size()) + " streams meeting at switch " + std::to_string(idx)
					+ ", which has no reduce block to sum them (each would continue on its own).");
			std::set<uint32_t> want(red->second.inPorts.begin(), red->second.inPorts.end()), got;
			for (const auto& [pred, port] : preds) got.insert(port);
			if (red->second.expected != preds.size() || got != want){
				std::ostringstream o;
				o << "merges at switch " << idx << " the " << preds.size() << " streams arriving on ports {";
				bool first = true;
				for (uint32_t p : got){ o << (first ? "" : ",") << p; first = false; }
				o << "}, but its reduce block expects " << red->second.expected << " on in_ports {";
				first = true;
				for (uint32_t p : want){ o << (first ? "" : ",") << p; first = false; }
				o << "}. Check that the generator numbers ports by ns-3 device index.";
				return fail(o.str());
			}
		}
		for (const auto& [idx, red] : reduces){
			if (!arrivals.count(idx))
				return fail("has a reduce block on switch " + std::to_string(idx) + ", which none of its legs crosses.");
		}
		for (const auto& [idx, ports] : flowRules->second){
			if (!arrivals.count(idx)){
				NS_LOG_UNCOND("Switch JSON: WARNING -- in-switch reduction flow " << flowId << " has an entry on switch " << idx
					<< " that none of its legs crosses; it is installed but unused.");
			}
		}
		return AlgoParseResult::ALGO_PARSE_SUCCESS;
	}

} // namespace ns3
