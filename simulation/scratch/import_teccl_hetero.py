#!/usr/bin/env python3
"""Copy TE-CCL's heterogeneous case 1 (or, with --case 2, case 2a) schedules into the scratch input
trees, under the names hetero_case1.cc (hetero_case2.cc) reads:

    xml/hetero_case1/a_n1_ag_copy.xml               xml_input/hetero_case1_a_n1_agv_copy.xml
    xml/hetero_case1/a_n1_ag_copy.xml.layout.json   xml_input/hetero_case1_a_n1_agv_copy.xml.layout.json
    xml/hetero_case1/a_n1_ag_copy_switch.json       json_input/hetero_case1_a_n1_agv_copy.json
    xml/hetero_case1/a_n1_rs_innet.xml              xml_input/hetero_case1_a_n1_rsv_innet.xml
    xml/hetero_case1/a_n1_{ag,a2a}_w0.xml           xml_input/hetero_case1_a_n1_{ag,a2a}.xml

copy and nocopy are the AllGatherV solves with and without switch multicast; innet and gpu the
ReduceScatterV ones with and without reduction at the network switches; w0 are the equal-size
AllGather and AllToAll (the equal-size ReduceScatter is left out). An AllToAllV, <network>_a2av[_<variant>].xml, is taken too once there is
one. Every XML also gets its _no_rate twin.

A variable-size schedule's layout is checked against the byte counts the solver saved with the
schedule, and nothing is copied for a solve where they differ: the XML is then from an older one.
The last column is the solver's planned time, for a run at the size given (a variable-size schedule
has its own: --sizeScale=1).

The XMLs are read from <src>/xml/hetero_case<N>, or from --xml-dir.

    ./import_teccl_hetero.py [a_n1 ...] [--case 2] [--src ~/Desktop/TE-CCL] [--xml-dir DIR] [--dest DIR] [--dry-run]
"""
import argparse, json, os, re, shutil, sys

HERE = os.path.dirname(os.path.abspath(__file__))
NETWORKS = {c: [f"{pair}_{net}" for pair in pairs for net in ("n1", "n2", "n2t")] for c, pairs in ((1, "abc"), (2, "a"))}
RATE = re.compile(r'\srate="[^"]*"')
V_TAG = {"ag": "agv", "rs": "rsv"}      # TE-CCL's file names do not mark the variable-size ones
# (collective, variant) as in the XML's name -> the solve's name in Schedules/
SOLVES = {("ag", "copy"): "hierarchical_w1_allgatherv_milp_flat",
          ("ag", "nocopy"): "hierarchical_w1_allgatherv_milp_nocopy_flat",
          ("rs", "innet"): "hierarchical_w1_reduce_scatterv_innet_reversed",
          ("rs", "gpu"): "hierarchical_w1_reduce_scatterv_gpu_reversed",
          ("ag", "w0"): "hierarchical_allgather_milp_holder_flat",
          ("a2a", "w0"): "hierarchical_alltoall_flat"}


def out_name(case, net, coll, variant):
    if variant == "w0":
        return f"hetero_case{case}_{net}_{coll}"
    return f"hetero_case{case}_{net}_{V_TAG.get(coll, coll)}" + (f"_{variant}" if variant else "")


def requested(layout):
    """The layout's requested bytes: per rank for an AllGatherV or ReduceScatterV, row by row for an AllToAllV."""
    if layout["collective"] in ("allgatherv", "reduce_scatterv"):
        return [r["bytes"] for r in layout["per_rank"]]
    return [b for r in layout["per_rank"] for b in r["send_bytes"]]


def saved_bytes(src, case, net, solve, coll):
    """The byte counts the solver saved with the schedule, or None."""
    if not solve:
        return None
    path = os.path.join(src, "Schedules", f"hetero_case{case}_{net}_{solve}_"
                        + {"ag": "agv_counts.txt", "rs": "rsv_counts.txt"}.get(coll, "a2av_matrix.txt"))
    if not os.path.isfile(path):
        return None
    with open(path) as f:
        return [int(x) for x in f.read().replace(",", " ").split()]


def planned(src, case, net, solve, xml, is_v):
    """The solver's finish time and the flag that gives a run the solved size."""
    path = os.path.join(src, "Schedules", f"hetero_case{case}_{net}_{solve}.json") if solve else ""
    if not os.path.isfile(path):
        return "planned time unknown"
    with open(path) as f:
        sched = json.load(f)
    text = f"planned {sched['4-Collective_Finish_Time'] * 1e9:,.0f} ns"
    if not is_v:
        # One XML chunk is one chunk of the schedule, given in GB of 1e9 bytes.
        chunks = int(re.search(r'\bi_chunks="(\d+)"', xml)[1])
        text += f" at --inputBytes={round(sched['9-Chunk_Size'] * 1e9 * chunks)}"
    return text


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("networks", nargs="*", help="default: all of the case's: " + " ".join(NETWORKS[1]))
    ap.add_argument("--case", type=int, choices=sorted(NETWORKS), default=1)
    ap.add_argument("--src", default=os.path.expanduser("~/Desktop/TE-CCL"), help="TE-CCL checkout")
    ap.add_argument("--xml-dir", help="where the XMLs are (default: <src>/xml/hetero_case<N>)")
    ap.add_argument("--dest", default=HERE, help="where xml_input/ and json_input/ are (default: here)")
    ap.add_argument("--dry-run", action="store_true", help="check and list, copy nothing")
    args = ap.parse_args()
    networks = NETWORKS[args.case]
    for net in args.networks:
        if net not in networks:
            ap.error(f"unknown network {net!r}; pick from {' '.join(networks)}")

    xml_src = args.xml_dir or os.path.join(args.src, "xml", f"hetero_case{args.case}")
    if not os.path.isdir(xml_src):
        sys.exit(f"no {xml_src}")
    copied, bad = 0, 0
    for net in args.networks or networks:
        for f in sorted(os.listdir(xml_src)):
            m = re.fullmatch(re.escape(net) + r"_(ag|a2av|a2a|rs)(?:_(\w+))?\.xml", f)
            if not m or f.endswith("_rs_w0.xml"):
                continue
            coll, variant = m[1], m[2] or ""
            path = os.path.join(xml_src, f)
            out = out_name(args.case, net, coll, variant)
            solve = SOLVES.get((coll, variant))
            with open(path) as fh:
                xml = fh.read()
            is_v = re.search(r'\bcoll="(\w+)"', xml)[1] in ("allgatherv", "alltoallv", "reduce_scatterv")
            note, problem = "", None
            switch = path[:-len(".xml")] + "_switch.json"
            if not os.path.isfile(switch):
                problem = f"no {os.path.basename(switch)}"
            if is_v and not problem:
                if not os.path.isfile(path + ".layout.json"):
                    problem = "no .layout.json"
                else:
                    with open(path + ".layout.json") as fh:
                        layout = json.load(fh)
                    saved = saved_bytes(args.src, args.case, net, solve, coll)
                    if saved is None:
                        note = "  (no saved byte counts to check the layout against)"
                    elif saved != requested(layout):
                        problem = "its layout is not the saved solve's bytes; lower the schedule again"
            if problem:
                bad += 1
                print(f"{f:22s} NOT COPIED: {problem}")
                continue
            print(f"{f:22s} -> {out:32s} " + planned(args.src, args.case, net, solve, xml, is_v) + note)
            copied += 1
            if args.dry_run:
                continue
            xml_dir, json_dir = os.path.join(args.dest, "xml_input"), os.path.join(args.dest, "json_input")
            os.makedirs(xml_dir, exist_ok=True)
            os.makedirs(json_dir, exist_ok=True)
            for suffix, text in (("", xml), ("_no_rate", RATE.sub("", xml))):
                dst = os.path.join(xml_dir, out + suffix + ".xml")
                with open(dst, "w") as fh:
                    fh.write(text)
                if is_v:
                    shutil.copyfile(path + ".layout.json", dst + ".layout.json")
            shutil.copyfile(switch, os.path.join(json_dir, out + ".json"))
    print(f"{copied} schedule(s) " + ("would be copied" if args.dry_run else "copied") + (f", {bad} not" if bad else ""))
    return 1 if bad or not copied else 0


if __name__ == "__main__":
    sys.exit(main())
