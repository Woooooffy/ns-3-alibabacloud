#ifndef COLL_TEST_H
#define COLL_TEST_H
#include "collectives.h"
#include <iostream>
#include <fstream>
#include <set>
#include <vector>

namespace ns3{
	class AlgoTopology; // full definition pulled into collective-tests.cc

	enum CollectiveTestResult{
		TEST_OK,
		TEST_FAILED
	};

	// How much a tester writes to its log stream.
	//
	// VERBOSE dumps every source/destination buffer and one line per mismatching element.
	// At large scale (many participants x large per-rank buffers) that is gigabytes of text:
	// it dominates runtime and can exhaust memory in the stream/file layer, so it is only
	// usable for small debug topologies.
	//
	// MINIMAL dumps no buffers and prints at most maxMismatches mismatch lines, then stops
	// scanning (the verdict is already decided) -- enough to see where the first divergence is.
	// SILENT prints nothing but the final one-line verdict.
	enum class CollectiveLogMode{
		SILENT,
		MINIMAL,
		VERBOSE
	};

	// Drives correctness setup/verification for a collective running on top of an
	// ApplicationContainer of CollectivesApplications.
	//
	// Subsets / passive GPUs:
	//   A topology may hold more GPUs than a given collective actually uses. Pass the
	//   node/app indices that sit idle for this run as `passiveGpus`; the tester then
	//   drives only the remaining (active) apps, so a single large topology setup can be
	//   re-used to test many different subsets of participants and algorithms without
	//   rebuilding the network. The passive apps are left untouched (no buffers allocated,
	//   never verified) -- their algorithm XML is simply expected to contain no threadblocks.
	//
	//   Active apps are ordered by ascending app/container index and assigned a contiguous
	//   participant rank 0..P-1. That rank -- not the raw app index -- is what the value
	//   encoding and output-slice ordering key on, matching the convention that an algorithm
	//   XML generated for P participants numbers its buffer slices 0..P-1 in ascending
	//   gpu-id order. With no passive GPUs the rank equals the app index and behavior is
	//   identical to the whole-topology case.
	class CollectiveTester {
		public:
			// verbose=true maps to CollectiveLogMode::VERBOSE, false to SILENT; use SetLogMode
			// for MINIMAL (or to change the mode later).
			CollectiveTester(ApplicationContainer& apps, bool verbose=false, std::ostream& log=std::cout,
			                 const std::vector<int>& passiveGpus = {});
			~CollectiveTester();

			// Redefine which app indices are passive (idle) for subsequent Setup/Verify calls,
			// letting one tester object sweep several subsets over the same topology.
			void SetPassiveGpus(const std::vector<int>& passiveGpus);

			// App indices that RUN the algorithm but hold no slice of the collective: a solver
			// on a partial-participation problem routes chunks through GPUs that are not
			// participants, and those relays execute send/recv steps staging through scratch.
			//
			// They differ from passive GPUs in exactly one way, and it is the way that matters:
			// a passive GPU never touches a buffer, so it needs none, whereas a relay's steps
			// read and write its scratch on every hop. Relays are therefore excluded from the
			// participant ranks (they own no input or output slice, and there is nothing on
			// them to verify) but ARE given buffers by Setup*, sized like everyone else's.
			// Marking a relay merely passive leaves it running steps against an unallocated
			// scratch buffer.
			//
			// Each index is added to the passive set as well, so callers need only one call.
			void SetRelayGpus(const std::vector<int>& relayGpus);

			void SetLogMode(CollectiveLogMode mode){ m_mode = mode; }
			CollectiveLogMode GetLogMode() const { return m_mode; }
			// Mismatch lines printed in MINIMAL mode before verification gives up and returns.
			void SetMaxMismatches(size_t n){ m_maxMismatches = n; }

			// scratch_chunks is the algorithm's declared per-rank s_chunks; <= 0 keeps the legacy
			// behaviour of sizing scratch like the output buffer. Pass it whenever it is known:
			// relay-heavy schedules stage into scratch offsets far beyond the output size.
			void SetupAllgather(size_t input_elts, int n_chunks, int scratch_chunks = 0);
			CollectiveTestResult VerifyAllgather(size_t input_elts, int n_chunks);

			// Topology-driven overloads: n_chunks is read straight from the parsed algorithm
			// (AlgoTopology::GetNInputChunks(), i.e. the per-rank i_chunks) so the chunk count
			// stays a single source of truth shared with the app's ChunkSize configuration and
			// can never drift from the XML. input_elts is still the per-rank input element count.
			void SetupAllgather(AlgoTopology& topo, size_t input_elts);
			CollectiveTestResult VerifyAllgather(AlgoTopology& topo, size_t input_elts);

			// Alltoall: each participant's input is split into P contiguous partitions (one per
			// participant rank); partition d is destined for rank d. After the collective, output
			// partition s holds the data rank s sent to this rank. input_elts is the per-rank input
			// size and equals the per-rank output size. Requires n_chunks % P == 0 so the chunks
			// divide evenly among the P destination partitions.
			// scratch_chunks as in SetupAllgather above.
			void SetupAlltoall(size_t input_elts, int n_chunks, int scratch_chunks = 0);
			CollectiveTestResult VerifyAlltoall(size_t input_elts, int n_chunks);

			// Topology-driven overloads; see the allgather pair above. For alltoall the parsed
			// i_chunks equals nchunksperloop, so GetNInputChunks() is exactly the per-rank chunk
			// count the setup/verify split into P destination partitions.
			void SetupAlltoall(AlgoTopology& topo, size_t input_elts);
			CollectiveTestResult VerifyAlltoall(AlgoTopology& topo, size_t input_elts);

			// Allgatherv, alltoallv and reduce_scatterv, one pair for all: the parsed layout (AlgoTopology::GetLayout)
			// says which block of whose input every piece of an output must hold. Every input
			// element has a value of its own, so a block that is missing, misplaced, from the wrong
			// GPU or, in a sum, counted twice shows. chunk_elts is the app's ChunkSize. Buffers are exactly the XML's i_chunks,
			// o_chunks and s_chunks, on relays too. SetPassiveGpus and SetRelayGpus play no part.
			void SetupV(AlgoTopology& topo, size_t chunk_elts);
			CollectiveTestResult VerifyV(AlgoTopology& topo, size_t chunk_elts);
			// What SetupV allocates over all GPUs, in elements.
			static size_t BufferEltsV(AlgoTopology& topo, size_t chunk_elts);

			// ReduceScatter: each participant's input is P shards of n_chunks / P chunks; shard s
			// is owned by rank s, which ends with the element-wise SUM of every rank's shard s in
			// its output. Reduce(root): every rank's whole input is summed into the root's output.
			// The owner's own contribution is seeded into its output here (the simulator does not
			// run <copy>, as for allgather). Values are distinct per rank, so a contribution
			// counted twice or missed changes the sum. Every rank must participate.
			void SetupReduceScatter(size_t input_elts, int n_chunks, int scratch_chunks = 0);
			CollectiveTestResult VerifyReduceScatter(size_t input_elts, int n_chunks);
			void SetupReduceScatter(AlgoTopology& topo, size_t input_elts);
			CollectiveTestResult VerifyReduceScatter(AlgoTopology& topo, size_t input_elts);
			void SetupReduce(size_t input_elts, int n_chunks, int root, int scratch_chunks = 0);
			CollectiveTestResult VerifyReduce(size_t input_elts, int n_chunks, int root);
			void SetupReduce(AlgoTopology& topo, size_t input_elts, int root);
			CollectiveTestResult VerifyReduce(AlgoTopology& topo, size_t input_elts, int root);
		private:
			// (re)builds m_participants / m_nParticipants from m_passive; called by ctor and setter
			void ComputeParticipants();

			// Records one mismatching element, logging it if the current mode still wants output.
			// Returns false when the scan should stop early: the run is already known to be
			// incorrect, so outside VERBOSE there is nothing to gain from checking the rest.
			bool NoteMismatch(int node, size_t index, int32_t expected, int32_t got);
			// Dumps a buffer only in VERBOSE mode (a full dump is what makes large runs unusable).
			void DumpIfVerbose(Ptr<CollectivesApplication> app, DataBuffer* buf);

			ApplicationContainer& m_apps;
			CollectiveLogMode m_mode;
			size_t m_maxMismatches = 10;
			size_t m_mismatchesLogged = 0;       // reset at the start of each Verify* call
			int m_n_apps;
			std::ostream& m_log;
			std::set<int> m_passive;             // app indices sitting idle this run
			std::set<int> m_relays;              // passive, but still need buffers -- see SetRelayGpus
			// Gives every relay the same buffers a participant gets (zeroed input and output,
			// scratch sized to the algorithm's s_chunks) so its staging steps have somewhere to
			// land. Called at the end of each Setup*, after the participant loop.
			void AllocateRelayBuffers(size_t input_elts, size_t output_elts, size_t scratch_elts);
			std::vector<int> m_participants;     // active app indices, ascending; vector index == participant rank
			int m_nParticipants;
	}; // collective tester
}// namespace ns3
#endif
