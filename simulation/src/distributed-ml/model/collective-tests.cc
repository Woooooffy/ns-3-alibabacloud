#include "collective-tests.h"
#include "algo_topology.h"
#include <algorithm>
#include <cstring>
#include <map>
namespace ns3{

	CollectiveTester::CollectiveTester(ApplicationContainer& apps, bool verbose, std::ostream& log,
	                                   const std::vector<int>& passiveGpus)
		: m_apps(apps), m_mode(verbose ? CollectiveLogMode::VERBOSE : CollectiveLogMode::SILENT),
		  m_n_apps(apps.GetN()), m_log(log){
		SetPassiveGpus(passiveGpus);
	}

	CollectiveTester::~CollectiveTester(){}

	bool CollectiveTester::NoteMismatch(int node, size_t index, int32_t expected, int32_t got){
		if (m_mode == CollectiveLogMode::VERBOSE ||
		    (m_mode == CollectiveLogMode::MINIMAL && m_mismatchesLogged < m_maxMismatches)){
			m_log << "Incorrect result on node " << node << " at output " << index
			      << ": expected " << expected << ", got " << got << std::endl;
		}
		++m_mismatchesLogged;
		if (m_mode == CollectiveLogMode::VERBOSE) return true;
		if (m_mode == CollectiveLogMode::MINIMAL && m_mismatchesLogged >= m_maxMismatches){
			m_log << "Stopping verification after " << m_maxMismatches
			      << " mismatches (minimal log mode)." << std::endl;
		}
		// SILENT stops on the first mismatch; MINIMAL once its quota is used up.
		return m_mode == CollectiveLogMode::MINIMAL && m_mismatchesLogged < m_maxMismatches;
	}

	void CollectiveTester::DumpIfVerbose(Ptr<CollectivesApplication> app, DataBuffer* buf){
		if (m_mode == CollectiveLogMode::VERBOSE) app->DumpBuffer(buf, m_log);
	}

	void CollectiveTester::SetPassiveGpus(const std::vector<int>& passiveGpus){
		m_passive.clear();
		for (int idx : passiveGpus){
			NS_ASSERT_MSG(idx >= 0 && idx < m_n_apps, "Passive GPU index " << idx << " out of range [0, " << m_n_apps << ").");
			m_passive.insert(idx);
		}
		ComputeParticipants();
	}

	void CollectiveTester::SetRelayGpus(const std::vector<int>& relayGpus){
		// Drop the previous call's relays out of m_passive before recording the new ones, so
		// reusing one tester across schedules cannot leave a GPU passive because an earlier
		// solve happened to relay through it.
		for (int idx : m_relays) m_passive.erase(idx);
		m_relays.clear();
		for (int idx : relayGpus){
			NS_ASSERT_MSG(idx >= 0 && idx < m_n_apps, "Relay GPU index " << idx << " out of range [0, " << m_n_apps << ").");
			m_relays.insert(idx);
			// A relay is passive by definition -- it owns no participant rank. Folding it into
			// m_passive here rather than making the caller do it is what keeps the two sets from
			// disagreeing, which would put a relay in the middle of the rank numbering.
			m_passive.insert(idx);
		}
		ComputeParticipants();
	}

	void CollectiveTester::AllocateRelayBuffers(size_t input_elts, size_t output_elts, size_t scratch_elts){
		for (int idx : m_relays){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(idx));
			// Zeroed, not value-encoded: a relay contributes nothing of its own, and anything it
			// forwards is written into scratch by an incoming step before it is read back out.
			// Its input and output exist only so that a step naming 'i' or 'o' (a solver emits
			// nop steps against them) has a valid buffer to point at.
			app->AllocBuffer(input_elts, app->GetSrcBuffer());
			app->AllocBuffer(output_elts, app->GetDstBuffer());
			app->AllocBuffer(scratch_elts, app->GetScratchBuffer());
			memset(app->GetSrcBuffer()->dataBuffer, 0, input_elts * sizeof(int32_t));
			memset(app->GetDstBuffer()->dataBuffer, 0, output_elts * sizeof(int32_t));
			memset(app->GetScratchBuffer()->dataBuffer, 0, scratch_elts * sizeof(int32_t));
		}
	}

	void CollectiveTester::ComputeParticipants(){
		m_participants.clear();
		for (int i = 0; i < m_n_apps; ++i){
			if (m_passive.find(i) == m_passive.end()) m_participants.push_back(i);
		}
		m_nParticipants = (int) m_participants.size();
	}

	void CollectiveTester::SetupAllgather(size_t input_elts, int n_chunks, int scratch_chunks){
		NS_ASSERT_MSG((input_elts % n_chunks) == 0, "Input element count not multiple of number of chunks.");
		int n_per_chunk = input_elts / n_chunks;
		int P = m_nParticipants;
		size_t output_elts = input_elts * P;
		// see the note in SetupAlltoall: s_chunks, when known, is the authority on scratch size
		size_t scratch_elts = output_elts;
		if (scratch_chunks > 0) scratch_elts = std::max(scratch_elts, (size_t) scratch_chunks * n_per_chunk);
		// r is the participant rank (0..P-1); the raw app index is m_participants[r].
		// Data is keyed by rank so it lands in the algorithm's rank-indexed output slice.
		for (int r = 0; r < P; ++r){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[r]));
			app->AllocBuffer(input_elts, app->GetSrcBuffer());
			app->AllocBuffer(output_elts, app->GetDstBuffer());
			memset(app->GetDstBuffer()->dataBuffer, 0, output_elts * sizeof(int32_t));
			app->AllocBuffer(scratch_elts, app->GetScratchBuffer());
			int* ptr = (int*) app->GetSrcBuffer()->dataBuffer;
			int* outptr = (int*) app->GetDstBuffer()->dataBuffer;
			for (int c = 0; c < n_chunks; ++c){
				int chunk = c * n_per_chunk;
				int val = r * 16 * 16 * 16 * 16 + c * 16 * 16 * 16;
				for (int j = 0; j < n_per_chunk; ++j){
					ptr[chunk + j] = val + j;
					// TODO properly handle copy
					// self slice lives at output offset r * input_elts (== r * n_chunks * n_per_chunk)
					outptr[r * n_chunks * n_per_chunk + chunk + j] = val + j;
				}
			}
			DumpIfVerbose(app, app->GetSrcBuffer());
		}
		AllocateRelayBuffers(input_elts, output_elts, scratch_elts);
	}

	CollectiveTestResult CollectiveTester::VerifyAllgather(size_t input_elts, int n_chunks){
		NS_ASSERT_MSG((input_elts % n_chunks) == 0, "Input element count not multiple of number of chunks.");
		int n_per_chunk = input_elts / n_chunks;
		int P = m_nParticipants;

		bool correct = true;
		bool keepScanning = true;
		m_mismatchesLogged = 0;

		for (int r = 0; r < P && keepScanning; ++r){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[r]));
			DataBuffer* buf = app->GetDstBuffer();
			// correctness check
			int32_t* ptr = (int32_t*) buf->dataBuffer;
			if (buf->len != 1ULL * n_per_chunk * n_chunks * P){
				correct = false;
				if (m_mode != CollectiveLogMode::SILENT) m_log << "Incorrect result on node " << m_participants[r] << ": expected output length " << n_per_chunk * n_chunks * P << ", got " << buf->len << std::endl;
			}
			else{
				for (int n = 0; n < P && keepScanning; ++n){
					int node = n * n_chunks * n_per_chunk;
					int node_base = n * 16 * 16 * 16 * 16;
					for (int c = 0; c < n_chunks && keepScanning; ++c){
							int chunk = node + c * n_per_chunk;
							int chunk_base = node_base + c * 16 * 16 * 16;
						for (int j = 0; j < n_per_chunk; ++j){
							if (ptr[chunk + j] != chunk_base + j){
								correct = false;
								if (!NoteMismatch(m_participants[r], chunk + j, chunk_base + j, ptr[chunk + j])){
									keepScanning = false;
									break;
								}
							}
						}
					}
				}
			}
			DumpIfVerbose(app, buf);
		}
		// Unconditional logging
		if (correct){
			m_log << "Allgather result verified." << std::endl;
			return CollectiveTestResult::TEST_OK;
		}
		else m_log << "Allgather incorrect." << std::endl;
		return CollectiveTestResult::TEST_FAILED;
	}

	// Relay app indices for a tester whose ApplicationContainer came from
	// CollectivesApplicationHelper::Install(AlgoTopology&). That helper installs on
	// GetActiveGpuIds() in ascending order, so an app's container index is its gpu id's
	// position in that list -- which is the translation from the topology's gpu ids to the
	// app indices SetRelayGpus takes. Doing it here rather than in every caller is what makes
	// relay handling automatic on the topo-driven path: a solve that routes through a
	// non-participant would otherwise silently misnumber every participant rank.
	static std::vector<int> RelayAppIndices(AlgoTopology& topo){
		const std::vector<int>& active = topo.GetActiveGpuIds();
		std::vector<int> idx;
		for (int gpuId : topo.GetRelayGpuIds()){
			auto it = std::find(active.begin(), active.end(), gpuId);
			if (it != active.end()) idx.push_back((int)(it - active.begin()));
		}
		return idx;
	}

	void CollectiveTester::SetupAllgather(AlgoTopology& topo, size_t input_elts){
		SetRelayGpus(RelayAppIndices(topo));
		SetupAllgather(input_elts, topo.GetNInputChunks(), topo.GetNScratchChunks());
	}

	CollectiveTestResult CollectiveTester::VerifyAllgather(AlgoTopology& topo, size_t input_elts){
		return VerifyAllgather(input_elts, topo.GetNInputChunks());
	}

	void CollectiveTester::SetupAlltoall(size_t input_elts, int n_chunks, int scratch_chunks){
		int P = m_nParticipants;
		NS_ASSERT_MSG((input_elts % n_chunks) == 0, "Input element count not multiple of number of chunks.");
		NS_ASSERT_MSG((n_chunks % P) == 0, "Chunk count not multiple of number of participants; cannot split evenly per destination.");
		int n_per_chunk = input_elts / n_chunks;
		int chunks_per_dest = n_chunks / P;         // chunks in each destination partition
		int partition_size = chunks_per_dest * n_per_chunk; // == input_elts / P
		// input == output size for alltoall
		size_t output_elts = input_elts;
		// Scratch is sized from the algorithm's declared s_chunks when the caller supplies it
		// (topo-driven path). Algorithms that relay through scratch — a ring alltoall, say —
		// declare far more scratch chunks than a rank's input holds, and the old input-sized
		// default made those steps write past the end of the buffer.
		size_t scratch_elts = input_elts;
		if (scratch_chunks > 0) scratch_elts = std::max(scratch_elts, (size_t) scratch_chunks * n_per_chunk);
		// src = participant rank of the sender. Its input is split into P partitions; partition
		// d holds the data destined for rank d, encoded (src, d, chunk, elem) so the receiver can
		// verify both who sent it and which partition it belongs to.
		for (int src = 0; src < P; ++src){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[src]));
			app->AllocBuffer(input_elts, app->GetSrcBuffer());
			app->AllocBuffer(output_elts, app->GetDstBuffer());
			memset(app->GetDstBuffer()->dataBuffer, 0, output_elts * sizeof(int32_t));
			app->AllocBuffer(scratch_elts, app->GetScratchBuffer());
			int* ptr = (int*) app->GetSrcBuffer()->dataBuffer;
			int* outptr = (int*) app->GetDstBuffer()->dataBuffer;
			for (int d = 0; d < P; ++d){
				int part = d * partition_size;
				int part_base = src * 16 * 16 * 16 * 16 + d * 16 * 16 * 16;
				for (int c = 0; c < chunks_per_dest; ++c){
					int chunk = part + c * n_per_chunk;
					int chunk_base = part_base + c * 16 * 16;
					for (int j = 0; j < n_per_chunk; ++j){
						ptr[chunk + j] = chunk_base + j;
						// TODO properly handle copy
						// self partition (d == src) stays local: pre-seed our own output slot src
						if (d == src) outptr[src * partition_size + c * n_per_chunk + j] = chunk_base + j;
					}
				}
			}
			DumpIfVerbose(app, app->GetSrcBuffer());
		}
		AllocateRelayBuffers(input_elts, output_elts, scratch_elts);
	}

	CollectiveTestResult CollectiveTester::VerifyAlltoall(size_t input_elts, int n_chunks){
		int P = m_nParticipants;
		NS_ASSERT_MSG((input_elts % n_chunks) == 0, "Input element count not multiple of number of chunks.");
		NS_ASSERT_MSG((n_chunks % P) == 0, "Chunk count not multiple of number of participants; cannot split evenly per destination.");
		int n_per_chunk = input_elts / n_chunks;
		int chunks_per_dest = n_chunks / P;
		int partition_size = chunks_per_dest * n_per_chunk;

		bool correct = true;
		bool keepScanning = true;
		m_mismatchesLogged = 0;

		// dst is the participant rank of the receiver being checked. Its output partition s must
		// hold what rank s placed in ITS partition d==dst, i.e. value keyed (src=s, dest=dst, ...).
		for (int dst = 0; dst < P && keepScanning; ++dst){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[dst]));
			DataBuffer* buf = app->GetDstBuffer();
			int32_t* ptr = (int32_t*) buf->dataBuffer;
			if (buf->len != 1ULL * input_elts){
				correct = false;
				if (m_mode != CollectiveLogMode::SILENT) m_log << "Incorrect result on node " << m_participants[dst] << ": expected output length " << input_elts << ", got " << buf->len << std::endl;
			}
			else{
				for (int s = 0; s < P && keepScanning; ++s){
					int part = s * partition_size;
					int part_base = s * 16 * 16 * 16 * 16 + dst * 16 * 16 * 16;
					for (int c = 0; c < chunks_per_dest && keepScanning; ++c){
						int chunk = part + c * n_per_chunk;
						int chunk_base = part_base + c * 16 * 16;
						for (int j = 0; j < n_per_chunk; ++j){
							if (ptr[chunk + j] != chunk_base + j){
								correct = false;
								if (!NoteMismatch(m_participants[dst], chunk + j, chunk_base + j, ptr[chunk + j])){
									keepScanning = false;
									break;
								}
							}
						}
					}
				}
			}
			DumpIfVerbose(app, buf);
		}
		// Unconditional logging
		if (correct){
			m_log << "Alltoall result verified." << std::endl;
			return CollectiveTestResult::TEST_OK;
		}
		else m_log << "Alltoall incorrect." << std::endl;
		return CollectiveTestResult::TEST_FAILED;
	}

	void CollectiveTester::SetupAlltoall(AlgoTopology& topo, size_t input_elts){
		SetRelayGpus(RelayAppIndices(topo));
		SetupAlltoall(input_elts, topo.GetNInputChunks(), topo.GetNScratchChunks());
	}

	CollectiveTestResult CollectiveTester::VerifyAlltoall(AlgoTopology& topo, size_t input_elts){
		return VerifyAlltoall(input_elts, topo.GetNInputChunks());
	}

	static size_t ScratchChunksOf(AlgoTopology& topo, int gpuId){
		return (size_t) DynamicCast<GPU, Node>(topo.GetGpuNode(gpuId))->GetAlgo()->nScratchChunks;
	}

	// Where each GPU's input starts, in chunks, when all inputs are laid end to end.
	static std::map<int, size_t> InputStarts(const CollectiveLayout& layout){
		std::map<int, size_t> starts;
		size_t at = 0;
		for (const auto& [id, g] : layout.gpus){
			starts[id] = at;
			at += g.inputChunks;
		}
		return starts;
	}

	// The value of input element k in the order InputStarts gives: k + 1 through MurmurHash3's 32-bit
	// finalizer, which is one-to-one and keeps 0 at 0. So values are distinct and never 0 (what an
	// output is cleared to) below 2^32 elements; beyond that they repeat, 16 GB apart. Hashed because
	// a reduction sums them: with plain numbers two misplaced blocks could cancel out.
	static inline uint32_t ValueV(size_t k){
		uint32_t h = (uint32_t)(k + 1);
		h ^= h >> 16; h *= 0x85ebca6b;
		h ^= h >> 13; h *= 0xc2b2ae35;
		return h ^ (h >> 16);
	}

	size_t CollectiveTester::BufferEltsV(AlgoTopology& topo, size_t chunk_elts){
		size_t chunks = 0;
		for (int id : topo.GetActiveGpuIds()){
			auto it = topo.GetLayout()->gpus.find(id);
			if (it != topo.GetLayout()->gpus.end()) chunks += (size_t) it->second.inputChunks + it->second.outputChunks;
			chunks += ScratchChunksOf(topo, id);
		}
		return chunks * chunk_elts;
	}

	void CollectiveTester::SetupV(AlgoTopology& topo, size_t chunk_elts){
		const CollectiveLayout& layout = *topo.GetLayout();
		const std::map<int, size_t> starts = InputStarts(layout);
		for (int a = 0; a < m_n_apps; ++a){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(a));
			// By node, not by app index: a participant with nothing to exchange has no app.
			const int id = (int) app->GetNode()->GetId();
			auto it = layout.gpus.find(id);
			const CollectiveLayout::Gpu gpu = it == layout.gpus.end() ? CollectiveLayout::Gpu{} : it->second;
			auto alloc = [&](size_t chunks, DataBuffer* buf){
				app->AllocBuffer(chunks * chunk_elts, buf);
				if (chunks) memset(buf->dataBuffer, 0, chunks * chunk_elts * sizeof(int32_t));
			};
			alloc(gpu.inputChunks, app->GetSrcBuffer());
			alloc(gpu.outputChunks, app->GetDstBuffer());
			alloc(ScratchChunksOf(topo, id), app->GetScratchBuffer());

			int32_t* in = (int32_t*) app->GetSrcBuffer()->dataBuffer;
			int32_t* out = (int32_t*) app->GetDstBuffer()->dataBuffer;
			const size_t inputElts = gpu.inputChunks * chunk_elts;
			for (size_t k = 0; k < inputElts; ++k) in[k] = (int32_t) ValueV(starts.at(id) * chunk_elts + k);
			// What a GPU sends itself: a <copy> in the XML, which the simulator does not run.
			for (const CollectiveLayout::Block& b : gpu.blocks)
				if (b.src == id)
					memcpy(out + b.dstOff * chunk_elts, in + b.srcOff * chunk_elts, b.chunks * chunk_elts * sizeof(int32_t));
			DumpIfVerbose(app, app->GetSrcBuffer());
		}
	}

	CollectiveTestResult CollectiveTester::VerifyV(AlgoTopology& topo, size_t chunk_elts){
		const CollectiveLayout& layout = *topo.GetLayout();
		const std::map<int, size_t> starts = InputStarts(layout);
		bool correct = true, keepScanning = true;
		m_mismatchesLogged = 0;
		for (int a = 0; a < m_n_apps && keepScanning; ++a){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(a));
			const int id = (int) app->GetNode()->GetId();
			auto it = layout.gpus.find(id);
			if (it == layout.gpus.end()) continue;   // a relay has no output
			const int32_t* out = (const int32_t*) app->GetDstBuffer()->dataBuffer;
			// Unsigned: a reduction's sums wrap, as the simulated ones do.
			std::vector<uint32_t> want(it->second.outputChunks * chunk_elts, 0);
			for (const CollectiveLayout::Block& b : it->second.blocks){
				const size_t at = b.dstOff * chunk_elts;
				const size_t from = (starts.at(b.src) + b.srcOff) * chunk_elts;
				const size_t n = b.chunks * chunk_elts;
				for (size_t k = 0; k < n; ++k) want[at + k] += ValueV(from + k);
			}
			for (size_t k = 0; k < want.size() && keepScanning; ++k){
				if (out[k] == (int32_t) want[k]) continue;
				correct = false;
				keepScanning = NoteMismatch(id, k, (int32_t) want[k], out[k]);
			}
			DumpIfVerbose(app, app->GetDstBuffer());
		}
		m_log << topo.GetCollName() << (correct ? " result verified." : " incorrect.") << std::endl;
		return correct ? CollectiveTestResult::TEST_OK : CollectiveTestResult::TEST_FAILED;
	}

	// Reductions: rank r's input element e of chunk c holds ReduceValue(r, c * n_per_chunk + e).
	static inline int32_t ReduceValue(int r, size_t k){ return (int32_t)(131 * r + 7 * k + 1); }

	// Sum over every participant rank of ReduceValue(q, k).
	static inline int32_t ReduceSum(int P, size_t k){
		return (int32_t)(131LL * P * (P - 1) / 2 + (long long) P * (7LL * k + 1));
	}

	void CollectiveTester::SetupReduceScatter(size_t input_elts, int n_chunks, int scratch_chunks){
		int P = m_nParticipants;
		NS_ASSERT_MSG(m_relays.empty() && P == m_n_apps, "ReduceScatter check needs every rank to participate");
		NS_ASSERT_MSG((input_elts % n_chunks) == 0 && (n_chunks % P) == 0,
		              "ReduceScatter input must be P shards of whole chunks");
		size_t n_per_chunk = input_elts / n_chunks;
		size_t shard_elts = input_elts / P;
		size_t scratch_elts = std::max(shard_elts, (size_t) std::max(scratch_chunks, 0) * n_per_chunk);
		for (int r = 0; r < P; ++r){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[r]));
			app->AllocBuffer(input_elts, app->GetSrcBuffer());
			app->AllocBuffer(shard_elts, app->GetDstBuffer());
			app->AllocBuffer(scratch_elts, app->GetScratchBuffer());
			int32_t* in = (int32_t*) app->GetSrcBuffer()->dataBuffer;
			int32_t* out = (int32_t*) app->GetDstBuffer()->dataBuffer;
			for (size_t k = 0; k < input_elts; ++k) in[k] = ReduceValue(r, k);
			for (size_t k = 0; k < shard_elts; ++k) out[k] = in[r * shard_elts + k];   // the <copy>
			memset(app->GetScratchBuffer()->dataBuffer, 0, scratch_elts * sizeof(int32_t));
			DumpIfVerbose(app, app->GetSrcBuffer());
		}
	}

	CollectiveTestResult CollectiveTester::VerifyReduceScatter(size_t input_elts, int n_chunks){
		int P = m_nParticipants;
		size_t shard_elts = input_elts / P;
		bool correct = true, keepScanning = true;
		m_mismatchesLogged = 0;
		for (int r = 0; r < P && keepScanning; ++r){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[r]));
			DataBuffer* buf = app->GetDstBuffer();
			int32_t* out = (int32_t*) buf->dataBuffer;
			for (size_t k = 0; k < shard_elts; ++k){
				int32_t want = ReduceSum(P, r * shard_elts + k);
				if (out[k] != want){
					correct = false;
					if (!NoteMismatch(m_participants[r], k, want, out[k])){ keepScanning = false; break; }
				}
			}
			DumpIfVerbose(app, buf);
		}
		if (correct){
			m_log << "ReduceScatter result verified." << std::endl;
			return CollectiveTestResult::TEST_OK;
		}
		m_log << "ReduceScatter incorrect." << std::endl;
		return CollectiveTestResult::TEST_FAILED;
	}

	void CollectiveTester::SetupReduceScatter(AlgoTopology& topo, size_t input_elts){
		SetRelayGpus(RelayAppIndices(topo));
		SetupReduceScatter(input_elts, topo.GetNInputChunks(), topo.GetNScratchChunks());
	}

	CollectiveTestResult CollectiveTester::VerifyReduceScatter(AlgoTopology& topo, size_t input_elts){
		return VerifyReduceScatter(input_elts, topo.GetNInputChunks());
	}

	void CollectiveTester::SetupReduce(size_t input_elts, int n_chunks, int root, int scratch_chunks){
		int P = m_nParticipants;
		NS_ASSERT_MSG(m_relays.empty() && P == m_n_apps, "Reduce check needs every rank to participate");
		NS_ASSERT_MSG(root >= 0 && root < P, "Reduce root " << root << " out of range");
		size_t n_per_chunk = input_elts / n_chunks;
		size_t scratch_elts = std::max(input_elts, (size_t) std::max(scratch_chunks, 0) * n_per_chunk);
		for (int r = 0; r < P; ++r){
			Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[r]));
			app->AllocBuffer(input_elts, app->GetSrcBuffer());
			app->AllocBuffer(input_elts, app->GetDstBuffer());
			app->AllocBuffer(scratch_elts, app->GetScratchBuffer());
			int32_t* in = (int32_t*) app->GetSrcBuffer()->dataBuffer;
			int32_t* out = (int32_t*) app->GetDstBuffer()->dataBuffer;
			for (size_t k = 0; k < input_elts; ++k){
				in[k] = ReduceValue(r, k);
				out[k] = r == root ? in[k] : 0;                                         // the <copy>
			}
			memset(app->GetScratchBuffer()->dataBuffer, 0, scratch_elts * sizeof(int32_t));
		}
	}

	CollectiveTestResult CollectiveTester::VerifyReduce(size_t input_elts, int n_chunks, int root){
		int P = m_nParticipants;
		bool correct = true;
		m_mismatchesLogged = 0;
		Ptr<CollectivesApplication> app = DynamicCast<CollectivesApplication>(m_apps.Get(m_participants[root]));
		int32_t* out = (int32_t*) app->GetDstBuffer()->dataBuffer;
		for (size_t k = 0; k < input_elts; ++k){
			int32_t want = ReduceSum(P, k);
			if (out[k] != want){
				correct = false;
				if (!NoteMismatch(m_participants[root], k, want, out[k])) break;
			}
		}
		if (correct){
			m_log << "Reduce result verified." << std::endl;
			return CollectiveTestResult::TEST_OK;
		}
		m_log << "Reduce incorrect." << std::endl;
		return CollectiveTestResult::TEST_FAILED;
	}

	void CollectiveTester::SetupReduce(AlgoTopology& topo, size_t input_elts, int root){
		SetRelayGpus(RelayAppIndices(topo));
		SetupReduce(input_elts, topo.GetNInputChunks(), root, topo.GetNScratchChunks());
	}

	CollectiveTestResult CollectiveTester::VerifyReduce(AlgoTopology& topo, size_t input_elts, int root){
		return VerifyReduce(input_elts, topo.GetNInputChunks(), root);
	}
}
