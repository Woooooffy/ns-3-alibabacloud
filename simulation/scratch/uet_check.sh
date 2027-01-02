#!/usr/bin/env bash
# Checks the UET engine: against htsim_uec, the UEC's own program, built from the same submodule,
# and with random traffic for the things the collective layer relies on (see uet_check.cc). Then
# checks a whole collective run over UET (mini_2gpu_2nic --transport=uet) against htsim_uec too.
#
#   ./ns3 build uet_check mini_2gpu_2nic && scratch/uet_check.sh
#
# Pass the binary as $1 if it is not where ./ns3 puts it. Build ns-3 without -march=native for the
# exact comparison: different instructions can round htsim's floating point differently.
set -euo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
built() { find "$sim/build/scratch" -maxdepth 1 -type f -perm -u+x -name "ns3*$1*" | head -1; }
bin="${1:-$(built uet_check)}"
[[ -x "$bin" ]] || { echo "No uet_check binary; run ./ns3 build uet_check first." >&2; exit 2; }

work="$(mktemp -d)"
label="uet_check_$$"
trap 'rm -rf "$work"; rm -f "$sim/scratch/logs/"*"$label"*' EXIT

echo "building htsim_uec ..."
cp -R "$sim/third_party/uet-htsim/htsim/sim" "$work/htsim" # its build writes into its sources
# Its main() sets up several planes in full, but then stops at an assert whose own comment says it can be
# removed "if all the planes have the same tiers", as they do here. And it gets the one fix of ours that
# changes its results, which takes the round-trip time of a NACK only if its packet was sent once (fix 2
# in src/uet/CMakeLists.txt). Nothing else is touched.
python3 - "$work/htsim/datacenter/main_uec.cpp" "$work/htsim/uec.cpp" <<'PY'
import re, sys
source = open(sys.argv[1]).read()
source, n = re.subn(r"(you can remove this check\." + '"' + r" << endl;\n\s*)assert\(false\);", r"\1", source)
assert n == 1, "main_uec.cpp has changed: look for the multi-plane check"
open(sys.argv[1], "w").write(source)
source = open(sys.argv[2]).read()
for old, new in (("if (update_base_rtt_on_nack) {",
                  "auto nack_rtx = _rtx_times.find(seqno);\n"
                  "    bool nack_ts_valid = nack_rtx != _rtx_times.end() && nack_rtx->second == 0;\n"
                  "    if (update_base_rtt_on_nack && nack_ts_valid) {"),
                 ("if(raw_rtt >= _base_rtt) {", "if(nack_ts_valid && raw_rtt >= _base_rtt) {")):
    assert source.count(old) == 1, "uec.cpp has changed: look for the NACK's round-trip time"
    source = source.replace(old, new)
open(sys.argv[2], "w").write(source)
PY
cmake -S "$work/htsim" -B "$work/build" -DCMAKE_BUILD_TYPE=Release >"$work/cmake.log" 2>&1 &&
    cmake --build "$work/build" --target htsim_uec -j 8 >>"$work/cmake.log" 2>&1 ||
    { tail -20 "$work/cmake.log" >&2; exit 2; }

failed=0

# against_stock <our htsim log> <exact|near>: runs $work/t.cm on $work/t.topo in htsim_uec and compares
against_stock() {
    local planes; planes="$(sed -n 's/^# planes //p' "$work/t.topo")"
    local gbps; gbps="$(awk '/Downlink_speed_Gbps/ {print $2; exit}' "$work/t.topo")"
    # in $work, because it leaves an idmap.txt where it runs
    (cd "$work" && build/datacenter/htsim_uec -sender_cc_only -linkspeed "$gbps"000 -end 100000 \
        -planes "${planes:-1}" \
        -topo "$work/t.topo" -tm "$work/t.cm" -o "$work/htsim.dat") >"$work/stock.log" 2>&1
    python3 - "$work/stock.log" "$1" "$2" <<'PY' || failed=1
import re, sys

def finishes(path):
    """flow id -> everything htsim prints when it finishes: time, packets and NSCC's counters"""
    found = {}
    for line in open(path):
        m = re.search(r"flowId (\d+) .*?finished at ((\S+) .*)", line)
        if m:
            found[int(m[1])] = (float(m[3]), m[2].strip())
    return found

stock, ours = finishes(sys.argv[1]), finishes(sys.argv[2])
if not stock or stock.keys() != ours.keys():
    sys.exit(f"  FAIL: htsim_uec finished {len(stock)} flows, ns-3 {len(ours)}")
same = sum(stock[f] == ours[f] for f in stock)
off = max(abs(stock[f][0] - ours[f][0]) for f in stock)
end, our_end = (max(t for t, _ in x.values()) for x in (stock, ours))
ok = same == len(stock) if sys.argv[3] == "exact" else abs(our_end - end) < 0.005 * end
print(f"  {'PASS' if ok else 'FAIL'}: {same}/{len(stock)} flows identical to htsim_uec, "
      f"largest difference {off:.3f} us, last finish {our_end} vs {end} us")
sys.exit(not ok)
PY
}

# compare <case> <how closely: exact|near> <uet_check options>
compare() {
    local name=$1 how=$2; shift 2
    "$bin" --case="$name" "$@" --log="$work/ours.log" --writeTopo="$work/t.topo" \
        --writeTraffic="$work/t.cm" || failed=1
    against_stock "$work/ours.log" "$how"
}

compare incast exact
compare single exact --fabric=dualmini
for fabric in mini bundled threetier dualmini dual; do
    for seed in 1 2; do compare random exact --fabric=$fabric --seed=$seed; done
done
compare ring exact --ps=1
compare ring near

# The 256-GPU pod network as it is wired, which htsim_uec cannot build.
"$bin" --case=random --fabric=pod || failed=1
"$bin" --case=nextpod --fabric=pod || failed=1

# The same small messages with and without priority; with it, none may wait behind a queue.
"$bin" --case=control || failed=1
"$bin" --case=control --prioritised=1 || failed=1

# NICs of 400 and 800 Gbps, which htsim_uec cannot build either.
for fabric in mixed mixedleaf; do
    for case in fast-to-slow slow-to-fast fast-to-fast slow-to-slow slow-fill-fast both-to-slow \
                both-to-fast slow-incast; do
        "$bin" --case=$case --fabric=$fabric || failed=1
    done
    for seed in 1 2; do "$bin" --case=random --fabric=$fabric --seed=$seed || failed=1; done
done

for limits in "--credits=0 --maxInFlight=0" "--credits=2 --maxInFlight=8" \
              "--credits=1 --maxInFlight=1" "--credits=0 --maxInFlight=3"; do
    for seed in 1 2 3 4; do
        # shellcheck disable=SC2086 # $limits is several options
        for fabric in mini uneven dualmini mixedleaf; do
            "$bin" --case=stress --seed=$seed $limits --fabric=$fabric || failed=1
        done
    done
done

# NCCL's alltoall through the collective layer. Its sends all start at time 0 with no dependences, so
# with credits off htsim_uec can be given the same flows, and every one must finish the same. The
# fabric is the one the cases above ran on, read off the ns-3 topology this time.
mini="$(built mini_2gpu_2nic)"
if [[ -x "$mini" ]]; then
    # htsim_uec creates and starts flows in one order; here connections open by channel and sends are
    # posted by threadblock. Sort the threadblocks so that both orders agree.
    python3 - "$sim/scratch/xml_input/mini_2g2n_a2a_p2p.xml" "$work/ordered.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET
tree = ET.parse(sys.argv[1])
for gpu in tree.getroot().findall("gpu"):
    tbs = gpu.findall("tb")
    for tb in tbs:
        gpu.remove(tb)
    tbs.sort(key=lambda tb: (tb.get("send") == "-1", int(tb.get("chan")), int(tb.get("send"))))
    for i, tb in enumerate(tbs):
        tb.set("id", str(i))
        gpu.append(tb)
tree.write(sys.argv[2])
PY
    xml="$(python3 -c 'import os, sys; print(os.path.relpath(*map(os.path.realpath, sys.argv[1:])))' \
        "$work/ordered.xml" "$sim/scratch/xml_input")"
    bytes=1048576
    "$mini" --transport=uet --xml="$xml" --sendCredits=0 --inputBytes=$bytes --uetLog=1 --label="$label" \
        >"$work/mini.out" 2>"$work/mini.err" && grep -q "alltoall verified" "$work/mini.out" &&
        echo "PASS collective | $(grep '^Total simulated' "$work/mini.out")" ||
        { echo "FAIL collective:"; tail -2 "$work/mini.err"; failed=1; }
    python3 - "$sim/scratch/logs/uet_htsim_$label.log" $((bytes / 8)) >"$work/t.cm" <<'PY'
import re, sys
flows = sorted((int(m[3]), m[1], m[2]) for m in
               (re.search(r"Uec_(\d+)_(\d+) flowId (\d+) .*finished at", line) for line in open(sys.argv[1])) if m)
print(f"Nodes 8\nConnections {len(flows)}\nTriggers 0")
for flow, src, dst in flows:
    print(f"{src}->{dst} id {flow} start 0 size {sys.argv[2]}")
PY
    against_stock "$sim/scratch/logs/uet_htsim_$label.log" exact
else
    echo "SKIPPED collective: mini_2gpu_2nic is not built"
fi

[[ $failed == 0 ]] && echo "ALL PASSED" || { echo "SOME CHECKS FAILED"; exit 1; }
