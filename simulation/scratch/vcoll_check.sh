#!/usr/bin/env bash
# Checks AllGatherV and AllToAllV: small hand-written schedules, broken copies of them that must be
# refused or caught, and TE-CCL's heterogeneous case 1 schedules. Build mini_1gpu_1nic and
# hetero_case1 first, and run import_teccl_hetero.py for the last part.
#
#   scratch/vcoll_check.sh [--full]
#
# --full also times every hetero schedule at its solved size, without the data check; compare with
# the planned times import_teccl_hetero.py prints. That the fixed-size collectives are untouched is
# rdma_regression.sh's job.
set -uo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
in="$sim/scratch/xml_input" json="$sim/scratch/json_input" logs="$sim/scratch/logs"
full=0
case "${1:-}" in "") ;; --full) full=1 ;; *) sed -n '2,10s/^# \{0,1\}//p' "${BASH_SOURCE[0]}" >&2; exit 2 ;; esac

tag="vcheck$$"      # in the name of every file this script or its runs write
out="$(mktemp)"
cleanup() { rm -f "${out:?}" "${in:?}/"*"${tag:?}"* "${json:?}/"*"${tag:?}"* "${logs:?}/"*"${tag:?}"*; }
trap cleanup EXIT

run() { # <scratch name> <options>: its whole output in $out
    local bin
    bin="$(find "$sim/build/scratch" -maxdepth 1 -type f -perm -u+x \
        \( -name "ns3*-$1" -o -name "ns3*-$1-*" \) 2>/dev/null | head -1)"
    [[ -n "$bin" ]] || { echo "$1 is not built." >&2; exit 2; }
    shift
    # The outer redirection hides bash's own "Abort trap", which every refused run ends in.
    { "$bin" --label="$tag" --qlenRows=0 "$@" >"$out" 2>&1; } 2>/dev/null
}
passed=0 failed=0 skipped=0
ok() { echo "ok       $1"; ((passed++)); }
bad() { echo "FAILED   $1"; tail -5 "$out" | sed 's/^/             /'; ((failed++)); }
time_of() { sed -n 's/^Total simulated time: \([0-9]*\).*/\1/p' "$out"; }

verified() { # <what> <collective> <scratch name> <options>
    local what=$1 coll=$2; shift 2
    if run "$@" --coll="$coll" && grep -q "^$coll verified\." "$out"; then ok "$what: verified, $(time_of) ns"
    else bad "$what: not verified"; fi
}

mini="mini_1gpu_1nic --flowId=0 --nicSel=merged"
# A rank that takes no part; ranks that only receive; a relay that is no participant.
verified "alltoallv, silent rank" alltoallv $mini --sched=skew
verified "alltoallv, receive-only ranks" alltoallv $mini --sched=bip
verified "allgatherv, relay" allgatherv $mini --sched=relay
verified "alltoallv, scaled up" alltoallv $mini --sched=skew --sizeScale=3.3
verified "allgatherv, one element per chunk" allgatherv $mini --sched=relay --sizeScale=1e-9

# Every broken copy has to stop the run, for the reason given.
refused() { # <what> <message> <collective> <XML> <options>
    local what=$1 message=$2 coll=$3 xml=$4; shift 4
    if run $mini --coll="$coll" --xml="$xml" "$@"; then bad "$what: ran"
    elif grep -q -- "$message" "$out"; then ok "$what: refused"
    else bad "$what: stopped for another reason"; fi
}
copy="$tag.xml"
broken() { # <schedule> <sed script for the XML> [<sed script for the layout>]: writes $copy
    sed -E "$2" "$in/$1.xml" >"$in/$copy"
    sed -E "${3:-}" "$in/$1.xml.layout.json" >"$in/$copy.layout.json"
    if cmp -s "$in/$1.xml" "$in/$copy" && cmp -s "$in/$1.xml.layout.json" "$in/$copy.layout.json"; then
        echo "The broken copy of $1 is not broken; its sed script no longer matches." >&2; exit 2
    fi
}
skew=mini_1g1n_a2av_skew bip=mini_1g1n_a2av_bip relay=mini_1g1n_agv_relay
cp "$in/$skew.xml" "$in/${tag}_nolayout.xml"
refused "no layout" "cannot open" alltoallv "${tag}_nolayout.xml"
broken $skew 's/i_chunks="4"/i_chunks="5"/'
refused "wrong chunk count" "not from one solve" alltoallv "$copy"
broken $skew 's/chunkbytes="1000000"/chunkbytes="1000004"/'
refused "wrong chunk size" "not from one solve" alltoallv "$copy"
broken $skew '' 's/"collective": "alltoallv"/"collective": "allgatherv"/'
refused "another collective's layout" "it is the layout of" alltoallv "$copy"
broken $relay 's/(type="s" srcbuf="o" srcoff=)"3"/\1"4"/'
refused "send past the end of a buffer" "past the end of its buffer" allgatherv "$copy"
broken $relay '/<gpu id="2"/,/<\/gpu>/{/tb|step/d;}'
refused "participant without threadblocks" "no threadblock" allgatherv "$copy"
broken $relay 's/coll="allgatherv"/coll="reduce_scatterv"/'
refused "reduce_scatterv" "reduce_scatterv is not supported" allgatherv "$copy"
refused "--coll of another collective" "is an alltoallv" allgatherv "$skew.xml"
refused "--inputBytes" "takes no --inputBytes" alltoallv "$skew.xml" --inputBytes=4096
refused "--sizeScale=0" "must be positive" alltoallv "$skew.xml" --sizeScale=0

# Well-formed, but two chunks trade places: only the data check can tell.
broken $bip '/<gpu id="1"/,/<\/gpu>/{/send="3"/,/<\/tb>/{s/srcoff="1"/srcoff="X"/;s/srcoff="2"/srcoff="1"/;s/srcoff="X"/srcoff="2"/;};}'
if run $mini --coll=alltoallv --xml="$copy" && grep -q '^alltoallv incorrect\.' "$out"; then ok "swapped chunks: caught"
else bad "swapped chunks: not caught"; fi

# Case 1c's ranks all have the same size, so its AllGatherV is an AllGather too. Run as one, through
# the fixed-size code, it must put the same bytes on every port and take the same time.
hetero="hetero_case1 --sizeScale=0.015625"
twin=hetero_case1_c_n1_agv_copy
if [[ -f "$in/$twin.xml" ]]; then
    util="$logs/switch_port_util_$tag.csv"
    sed -E '1,/<algo/{s/coll="allgatherv"/coll="allgather"/;s/ chunkbytes="[^"]*"//;}' "$in/$twin.xml" \
        >"$in/hetero_case1_c_n1_ag_$tag.xml"
    cp "$json/$twin.json" "$json/hetero_case1_c_n1_ag_$tag.json"
    run $hetero --scenario=c_n1 --coll=allgatherv --sched=copy; t_v="$(time_of)"
    cp "$util" "$util.v"
    # 20 chunks of 2671875 / 64 bytes, to whole elements.
    run hetero_case1 --scenario=c_n1 --coll=allgather --sched="$tag" --inputBytes=834960; t_fixed="$(time_of)"
    if [[ -n "$t_v" && "$t_v" == "$t_fixed" ]] && cmp -s "$util.v" "$util"; then ok "1c as allgatherv and as allgather: both $t_v ns"
    else bad "1c takes $t_v ns as allgatherv, $t_fixed ns as allgather (or their port traffic differs)"; fi
else
    echo "SKIPPED  1c as allgatherv and as allgather: no $twin.xml"; ((skipped++))
fi

for net in {a,b,c}_{n1,n2,n2t}; do
    for sched in copy nocopy; do
        if [[ ! -f "$in/hetero_case1_${net}_agv_$sched.xml" ]]; then
            echo "SKIPPED  $net $sched: not imported"; ((skipped++)); continue
        fi
        verified "$net $sched at 1/64" allgatherv $hetero --scenario=$net --sched=$sched
        [[ $full == 1 ]] || continue
        if run hetero_case1 --scenario=$net --coll=allgatherv --sched=$sched --correctness=0; then
            ok "$net $sched: $(time_of) ns, $(sed -n 's/^allgatherv algorithm bandwidth: //p' "$out")"
        else bad "$net $sched at full size"; fi
    done
done

echo "$passed ok, $failed failed, $skipped skipped"
[[ $failed == 0 ]]
