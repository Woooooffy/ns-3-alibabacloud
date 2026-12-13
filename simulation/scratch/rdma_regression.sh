#!/usr/bin/env bash
# Checks that a change to the collective layer left the RDMA path exactly as it was. Runs the same
# cases in this tree and in a baseline tree, and compares everything a run writes: its report, the
# time and queue depth at every packet entering or leaving a switch port, PFC and drop events, and
# the bytes each GPU NIC sends per interval, NVLink included. Any difference at all is a failure.
#
#   scratch/rdma_regression.sh <baseline tree>
#
# To make the baseline, here the last commit before src/distributed-ml/model/fabric-connection.h:
#
#   git worktree add --detach ../ns3-baseline f5395c1
#   cd ../ns3-baseline
#   git submodule update --init simulation/third_party/uet-htsim
#   simulation/rebuild.sh
#
# Build both trees with the same profile.
#
# Where a default has changed on purpose since the baseline, NEW_DEFAULTS puts it back in this tree
# only, as ns-3's NS_ATTRIBUTE_DEFAULT. From a baseline before 2026-12-14:
#   NEW_DEFAULTS="ns3::CollectivesApplication::CreditHighPrio=false" scratch/rdma_regression.sh ...
set -uo pipefail

new="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
[[ $# == 1 ]] || { sed -n '2,21s/^# \{0,1\}//p' "${BASH_SOURCE[0]}" >&2; exit 2; }
old="$(cd "$1" && pwd -P)" || exit 2
[[ -d "$old/simulation" ]] && old="$old/simulation"
[[ "$old" != "$new" ]] || { echo "The baseline is this tree itself." >&2; exit 2; }

binary() { # <tree> <scratch name>
    find "$1/build/scratch" -maxdepth 1 -type f -perm -u+x \
        \( -name "ns3*-$2" -o -name "ns3*-$2-*" \) 2>/dev/null | head -1
}

# A forgotten rebuild would compare the old code with itself and pass.
for tree in "$old" "$new"; do
    lib="$(find "$tree/build/lib" -name '*distributed-ml*' ! -name '*test*' 2>/dev/null | head -1)"
    [[ -n "$lib" ]] || { echo "$tree is not built." >&2; exit 2; }
    stale="$(find "$tree/src/distributed-ml/model" "$tree/src/point-to-point/model" \
        \( -name '*.cc' -o -name '*.h' \) -newer "$lib" | head -1)"
    [[ -z "$stale" ]] || echo "WARNING: $stale is newer than its library; is $tree rebuilt?" >&2
    echo "$([[ $tree == "$old" ]] && echo baseline || echo "this    "): $(git -C "$tree" log -1 --format='%h %s')$(
        [[ -z "$(git -C "$tree" status --porcelain -uno -- src)" ]] || echo ' + uncommitted changes in src')"
done

limit="${LIMIT:-1800}" # seconds one run may take; a lost or looping packet can keep a run going for ever
work="$(mktemp -d)"
label="rdma_regression_$$"
cleanup() { rm -rf "$work"; rm -f "$old/scratch/logs/"*"$label"* "$new/scratch/logs/"*"$label"*; }
trap cleanup EXIT

run() { # <tree> <output directory> <scratch name> <options>: everything the run wrote, without paths
    local tree=$1 out=$2 bin; shift 2
    bin="$(binary "$tree" "$1")"; shift
    rm -rf "$out"; mkdir -p "$out"
    [[ -n "$bin" ]] || { echo "not built" >"$out/stderr"; return 1; }
    NS_ATTRIBUTE_DEFAULT="$([[ $tree == "$new" ]] && echo "${NEW_DEFAULTS:-}")" \
        perl -e 'alarm shift; exec @ARGV' "$limit" "$bin" --label="$label" "$@" >"$out/stdout.raw" 2>"$out/stderr"
    local code=$?
    [[ $code != 142 ]] || echo "still running after $limit s" >>"$out/stderr" # 128 + SIGALRM
    sed "s|$tree|<tree>|g" "$out/stdout.raw" >"$out/stdout"
    rm -f "$out/stdout.raw"
    mv "$tree/scratch/logs/"*"$label"* "$out/" 2>/dev/null
    return $code
}

same() { diff -rq -x stderr "$1" "$2" >"$work/diff"; }

passed=0 failed=0 skipped=0
check() { # <scratch name> <options>
    local name="$*" pid code_old code_new
    run "$old" "$work/old" "$@" & pid=$!
    run "$new" "$work/new" "$@"; code_new=$?
    wait $pid; code_old=$?
    if [[ $code_old != 0 ]] || grep -q ' incorrect\.' "$work/old/stdout"; then
        # Nothing to hold the new code to.
        echo "SKIPPED   $name: the baseline itself $([[ $code_old != 0 ]] && echo fails || echo 'gives a wrong result')"
        tail -2 "$work/old/stderr" | sed 's/^/            /'
        ((skipped++)); return
    fi
    local rows; rows="$(cat "$work/old/switch_qlen_$label.csv" 2>/dev/null | wc -l)"
    if [[ $code_new == 0 && $rows -gt 1 ]] && same "$work/old" "$work/new"; then
        echo "IDENTICAL $name ($((rows - 1)) packet events, $(sed -n 's/^Total simulated time: //p' "$work/new/stdout"))"
        ((passed++)); return
    fi
    ((failed++))
    echo "DIFFERENT $name"
    if [[ $code_new != 0 ]]; then
        echo "            this tree exits with $code_new"; tail -3 "$work/new/stderr" | sed 's/^/            /'; return
    elif [[ $rows -le 1 ]]; then
        echo "            no packet crossed a switch, so this compares nothing"; return
    fi
    sed "s|$work/||g; s|_$label||g; s/^/            /" "$work/diff"
    diff "$work/old/stdout" "$work/new/stdout" | head -8 | sed 's/^/            /'
    run "$old" "$work/again" "$@"
    same "$work/old" "$work/again" || echo "            (the baseline does not repeat itself either)"
}

trace="--nicBwInterval=100"

# The comparison must be able to fail: sending each message 1 ns later has to show in the packet
# times. (Not only in the report, which prints the setting.)
control="mini_1gpu_1nic $trace --sched=p2p --flowId=0 --nicSel=merged"
run "$new" "$work/old" $control && run "$new" "$work/new" $control --sendOverheadNs=1 ||
    { echo "$control does not run:" >&2; tail -3 "$work/old/stderr" >&2; exit 2; }
if cmp -s "$work"/{old,new}/"switch_qlen_$label.csv"; then
    echo "The packet trace missed a deliberate 1 ns change, so its results mean nothing." >&2; exit 1
fi

# Unicast: plain, without credits, with a send overhead, without acks, unpaced over ECMP, pipelined.
check mini_1gpu_1nic $trace
check mini_1gpu_1nic $trace --sendCredits=0
check mini_1gpu_1nic $trace --sendOverheadNs=500
check mini_1gpu_1nic $trace --l2Ack=0
check mini_1gpu_1nic $trace --sched=p2p --flowId=0 --nicSel=merged
check mini_1gpu_1nic $trace --inputBytes=8388608 --protoChunkBytes=262144
# NVSwitch peers; cross-GPU gates.
check mini_2gpu_1nic $trace
check mini_2gpu_1nic $trace --scenario=2C --inputBytes=1572864
check mini_2gpu_2nic $trace
# Several lanes per connection: each message split over two NICs.
check dual_plane_hetero --nicBwInterval=1000 --inputBytes=1572864 --nicSel=merged --flowId=0 \
    --xml=dual_plane_clustered_ncclalltoall.xml
# Switch multicast, with aggregated acks and without acks.
check mini_1gpu_1nic $trace --coll=allgather --sched=milp
check mini_1gpu_1nic $trace --coll=allgather --sched=milp --mcast=ud
check mini_2gpu_2nic $trace --coll=allgather --sched=milp
# Fused receive-and-send steps, alone and with multicast; in-switch reduction.
check forestcoll_a100_16gpu $trace --coll=allgather --sched=forestcoll
check forestcoll_a100_16gpu $trace --coll=allgather --sched=forestcoll-innet --flowId=1 --nicSel=schedule
check forestcoll_a100_16gpu $trace --coll=reduce_scatter --sched=forestcoll-innet --flowId=1 \
    --nicSel=schedule --inputBytes=16777216

echo "$passed identical, $failed different, $skipped skipped"
[[ $failed == 0 && $passed -gt 0 ]]
