#include "collective-layout.h"
#include "json.hpp"
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ns3
{
	namespace {
		// Thrown for a layout that contradicts itself; LoadCollectiveLayout turns it into `err`.
		void Require(bool ok, const std::string& what){
			if (!ok) throw std::runtime_error(what);
		}

		std::vector<int> Counts(const nlohmann::json& entry, const char* key, size_t n){
			std::vector<int> v = entry.at(key).get<std::vector<int>>();
			Require(v.size() == n, std::string(key) + " has " + std::to_string(v.size()) + " entries for "
				+ std::to_string(n) + " ranks");
			for (int c : v) Require(c >= 0, std::string(key) + " has a negative entry");
			return v;
		}

		int Sum(const std::vector<int>& v){
			int s = 0;
			for (int c : v) s += c;
			return s;
		}

		// Blocks lie back to back in rank order.
		void RequireDispls(const std::vector<int>& counts, const std::vector<int>& displs, const char* key){
			int at = 0;
			for (size_t i = 0; i < counts.size(); ++i){
				Require(displs[i] == at, std::string(key) + " is not the running sum of its counts");
				at += counts[i];
			}
		}

		// The chunks must hold the bytes asked for. Half a byte of slack: chunk_bytes may be fractional.
		void RequireFits(double bytes, int chunks, double chunkBytes){
			Require(bytes >= 0 && bytes <= chunks * chunkBytes + 0.5, std::to_string((long long) bytes)
				+ " bytes do not fit in " + std::to_string(chunks) + " chunk(s)");
		}
	}

	bool LoadCollectiveLayout(const std::string& path, const std::string& coll,
		CollectiveLayout& out, std::string& err){
		std::ifstream in(path);
		if (!in.is_open()){
			err = "cannot open " + path + ", which every " + coll
				+ " XML needs; ncclize writes it next to the XML, so copy both";
			return false;
		}
		out = CollectiveLayout{};
		try {
			nlohmann::json root;
			in >> root;
			const std::string named = root.at("collective").get<std::string>();
			Require(named == coll, "it is the layout of an " + named + ", not an " + coll);
			out.chunkBytes = root.at("chunk_bytes").get<double>();
			Require(out.chunkBytes > 0, "chunk_bytes is not positive");

			const nlohmann::json& ranks = root.at("per_rank");
			const size_t n = ranks.size();
			Require(ranks.is_array() && n > 0, "per_rank is empty");
			std::vector<int> ids;       // position in per_rank -> GPU id
			for (const auto& r : ranks){
				const int id = r.at("rank").get<int>();
				Require(id >= 0 && out.gpus.emplace(id, CollectiveLayout::Gpu{}).second,
					"rank " + std::to_string(id) + " is negative or listed twice");
				ids.push_back(id);
			}

			if (coll == "allgatherv" || coll == "reduce_scatterv"){
				// Mirror images: a rank's shard is its input in one and its output in the other, and
				// the whole buffer the reverse.
				const bool reduce = coll == "reduce_scatterv";
				std::vector<int> counts;
				double total = 0;
				for (const auto& r : ranks){
					counts.push_back(r.at("chunks").get<int>());
					const double bytes = r.at("bytes").get<double>();
					Require(counts.back() >= 0, "a rank has a negative chunk count");
					RequireFits(bytes, counts.back(), out.chunkBytes);
					total += bytes;
				}
				const std::vector<int> displs = Counts(root, "displs", n);
				RequireDispls(counts, displs, "displs");
				for (size_t d = 0; d < n; ++d){
					CollectiveLayout::Gpu& g = out.gpus[ids[d]];
					g.inputChunks = reduce ? Sum(counts) : counts[d];
					g.outputChunks = reduce ? counts[d] : Sum(counts);
					const double shard = ranks[d].at("bytes").get<double>();
					g.sendBytes = reduce ? total : shard;
					g.recvBytes = reduce ? shard : total;
					for (size_t s = 0; s < n; ++s){
						if (reduce && counts[d]) g.blocks.push_back({ids[s], displs[d], 0, counts[d]});
						if (!reduce && counts[s]) g.blocks.push_back({ids[s], 0, displs[s], counts[s]});
					}
				}
			} else if (coll == "alltoallv"){
				std::vector<std::vector<int>> send, sendAt;
				for (const auto& r : ranks){
					send.push_back(Counts(r, "send_chunks", n));
					sendAt.push_back(Counts(r, "send_displs", n));
					RequireDispls(send.back(), sendAt.back(), "send_displs");
				}
				for (size_t d = 0; d < n; ++d){
					const std::vector<int> recv = Counts(ranks[d], "recv_chunks", n);
					const std::vector<int> recvAt = Counts(ranks[d], "recv_displs", n);
					RequireDispls(recv, recvAt, "recv_displs");
					const std::vector<double> recvBytes = ranks[d].at("recv_bytes").get<std::vector<double>>();
					Require(recvBytes.size() == n, "recv_bytes has the wrong length");
					CollectiveLayout::Gpu& g = out.gpus[ids[d]];
					g.inputChunks = Sum(send[d]);
					g.outputChunks = Sum(recv);
					for (size_t s = 0; s < n; ++s){
						const std::string pair = std::to_string(ids[s]) + " to " + std::to_string(ids[d]);
						Require(send[s][d] == recv[s], "rank " + pair + ": the sender counts "
							+ std::to_string(send[s][d]) + " chunk(s), the receiver " + std::to_string(recv[s]));
						Require(ranks[s].at("send_bytes").at(d).get<double>() == recvBytes[s],
							"rank " + pair + ": the sender and the receiver disagree on the bytes");
						RequireFits(recvBytes[s], recv[s], out.chunkBytes);
						out.gpus[ids[s]].sendBytes += recvBytes[s];
						g.recvBytes += recvBytes[s];
						if (recv[s]) g.blocks.push_back({ids[s], sendAt[s][d], recvAt[s], recv[s]});
					}
				}
			} else {
				Require(false, "no reader for this collective");
			}
		} catch (const std::exception& e){
			err = path + ": " + e.what();
			return false;
		}
		return true;
	}
}
