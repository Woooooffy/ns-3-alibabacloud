#!/usr/bin/env bash
# Checks the UET engine: against htsim_uec, the UEC's own program, built from the same submodule,
# and with random traffic for the things the collective layer relies on (see uet_check.cc).
#
#   ./ns3 build uet_check && scratch/uet_check.sh
#
# Pass the binary as $1 if it is not where ./ns3 puts it. Build ns-3 without -march=native for the
# exact comparison: different instructions can round htsim's floating point differently.
set -euo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
bin="${1:-$(find "$sim/build/scratch" -maxdepth 1 -type f -perm -u+x -name 'ns3*uet_check*' | head -1)}"
[[ -x "$bin" ]] || { echo "No uet_check binary; run ./ns3 build uet_check first." >&2; exit 2; }

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

echo "building htsim_uec ..."
cp -R "$sim/third_party/uet-htsim/htsim/sim" "$work/htsim" # its build writes into its sources
cmake -S "$work/htsim" -B "$work/build" -DCMAKE_BUILD_TYPE=Release >"$work/cmake.log" 2>&1 &&
    cmake --build "$work/build" --target htsim_uec -j 8 >>"$work/cmake.log" 2>&1 ||
    { tail -20 "$work/cmake.log" >&2; exit 2; }

failed=0

# compare <case> <how closely: exact|near> <uet_check options>
compare() {
    local name=$1 how=$2; shift 2
    "$bin" --case="$name" "$@" --log="$work/ours.log" --writeTopo="$work/t.topo" \
        --writeTraffic="$work/t.cm" || failed=1
    # in $work, because it leaves an idmap.txt where it runs
    (cd "$work" && build/datacenter/htsim_uec -sender_cc_only -linkspeed 100000 -end 100000 \
        -topo "$work/t.topo" -tm "$work/t.cm" -o "$work/htsim.dat") >"$work/stock.log" 2>&1
    python3 - "$work/stock.log" "$work/ours.log" "$how" <<'PY' || failed=1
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

compare incast exact
compare ring exact --ps=1
compare ring near

for limits in "--credits=0 --maxInFlight=0" "--credits=2 --maxInFlight=8" \
              "--credits=1 --maxInFlight=1" "--credits=0 --maxInFlight=3"; do
    for seed in 1 2 3 4; do
        # shellcheck disable=SC2086
        "$bin" --case=stress --seed=$seed $limits || failed=1
    done
done

[[ $failed == 0 ]] && echo "ALL PASSED" || { echo "SOME CHECKS FAILED"; exit 1; }
