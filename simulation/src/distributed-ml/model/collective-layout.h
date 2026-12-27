#ifndef COLLECTIVE_LAYOUT_H
#define COLLECTIVE_LAYOUT_H

#include <map>
#include <string>
#include <vector>

namespace ns3
{
	// Who holds what in a variable-size collective (allgatherv, alltoallv,
	// reduce_scatterv), read from the
	// <xml>.layout.json that TE-CCL's ncclize writes next to the XML.
	//
	// The simulation does not need this: every XML step carries its own buffer offsets. The parser
	// uses it to check the XML's chunk counts and to tell participants from relays, the tester to
	// know what each output must hold, and the programs for the chunk size and requested bytes.
	//
	// Every offset and length is in XML chunks, which are all chunkBytes long; ranks differ only in
	// how many they have.
	struct CollectiveLayout {
		// One piece of a GPU's output. In a reduce_scatterv the output is one block from every
		// participant, all at the same place: blocks that overlap are summed.
		struct Block {
			int src;            // the GPU whose input it comes from
			int srcOff;         // where it starts in src's input
			int dstOff;         // where it lands in this GPU's output
			int chunks;         // its length, never 0
		};
		struct Gpu {
			int inputChunks = 0;
			int outputChunks = 0;
			double sendBytes = 0;       // requested, i.e. without the padding up to whole chunks;
			double recvBytes = 0;       // both include what the GPU sends itself
			std::vector<Block> blocks;  // everything its output must hold, in output order
		};
		double chunkBytes = 0;          // need not be a multiple of the element size
		std::map<int, Gpu> gpus;        // the participants, by GPU id
	};

	// Reads the layout of a `coll` ("allgatherv", "alltoallv" or "reduce_scatterv") from `path`. False, with the
	// reason in `err`, if the file is missing, is for another collective, or contradicts itself.
	bool LoadCollectiveLayout(const std::string& path, const std::string& coll,
		CollectiveLayout& out, std::string& err);
}
#endif
