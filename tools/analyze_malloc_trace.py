#!/usr/bin/env python3
"""Analyze the binary format produced by harness/malloc_trace.c.

This is a diagnostic parser for controlled harness runs. It intentionally
reports allocation order/address facts without claiming nginx equivalence.
"""

import argparse
import collections
import json
import struct

FMT = "<c7xQQQQQI4x"
SIZE = struct.calcsize(FMT)
ALLOC_OPS = set("MCPAE")


def load_events(path):
    data = open(path, "rb").read()
    events = []
    for off in range(0, len(data) - (len(data) % SIZE), SIZE):
        op, seq, ptr, size, aux, caller, tid = struct.unpack_from(FMT, data, off)
        events.append(
            {
                "op": op.decode("ascii"),
                "seq": seq,
                "ptr": ptr,
                "size": size,
                "aux": aux,
                "caller": caller,
                "tid": tid,
            }
        )
    return events


def load_modules(path):
    modules = []
    try:
        lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    except OSError:
        return modules
    for line in lines:
        parts = line.split()
        if len(parts) >= 6 and "x" in parts[1]:
            start, end = [int(x, 16) for x in parts[0].split("-", 1)]
            modules.append((start, end, parts[-1]))
    return modules


def module_name(addr, modules):
    for start, end, path in modules:
        if start <= addr < end:
            if "libimagequant" in path:
                return "libimagequant"
            if "libgd.so" in path:
                return "libgd"
            if "libpng" in path:
                return "libpng"
            if "libc.so" in path:
                return "libc"
            if "ld-linux" in path:
                return "ld-linux"
            if "gd_memory_sequence" in path:
                return "harness"
            return path.rsplit("/", 1)[-1]
    return "unknown"


def build_lifetimes(events):
    """Pair frees with the most recent live allocation at the same address.

    malloc aggressively reuses addresses. Keying only by address conflates
    unrelated allocation generations, especially in multi-request harnesses.
    """
    lifetimes = []
    live_by_ptr = {}
    next_id = 1

    def add_alloc(event):
        nonlocal next_id
        item = {"id": next_id, "alloc": dict(event), "free": None}
        next_id += 1
        lifetimes.append(item)
        live_by_ptr.setdefault(event["ptr"], []).append(item)
        return item

    def close_alloc(ptr, free_event):
        stack = live_by_ptr.get(ptr)
        if not stack:
            return
        item = stack.pop()
        item["free"] = dict(free_event)

    for event in events:
        op = event["op"]
        if op in ALLOC_OPS:
            add_alloc(event)
        elif op == "R":
            close_alloc(event["aux"], event)
            add_alloc(event)
        elif op == "F":
            close_alloc(event["ptr"], event)
    return lifetimes


def analyze(trace_path, maps_path, row_size):
    events = load_events(trace_path)
    modules = load_modules(maps_path)
    rows = [
        event
        for event in events
        if event["op"] == "C" and event["size"] == row_size
    ]
    if not rows:
        raise SystemExit(f"no calloc({row_size}) row candidates found")

    lifetimes = build_lifetimes(events)
    row_alloc_ids = set()
    row_key_to_id = {}
    for item in lifetimes:
        alloc = item["alloc"]
        if alloc["op"] == "C" and alloc["size"] == row_size:
            row_alloc_ids.add(item["id"])
            row_key_to_id[(alloc["seq"], alloc["ptr"])] = item["id"]
    row_ids = {
        row_key_to_id[(event["seq"], event["ptr"])]
        for event in rows
        if (event["seq"], event["ptr"]) in row_key_to_id
    }
    row_items = [item for item in lifetimes if item["id"] in row_ids]
    if not row_items or any(item["free"] is None for item in row_items):
        raise SystemExit("row lifetime pairing failed or rows still live at process end")
    first_row_free = min(item["free"]["seq"] for item in row_items)
    last_row_free = max(item["free"]["seq"] for item in row_items)
    row_start = min(event["ptr"] for event in rows)
    row_end = max(event["ptr"] + row_size for event in rows)
    row_last_seq = rows[-1]["seq"]

    def classify(item):
        free = item["free"]
        if free is None:
            return "live_end"
        if free["seq"] < first_row_free:
            return "freed_before_rows_free"
        if free["seq"] <= last_row_free:
            return "freed_during_rows_free"
        return "freed_after_rows_free"

    near_rows = []
    for item in lifetimes:
        alloc = item["alloc"]
        if alloc["seq"] > row_last_seq and row_end <= alloc["ptr"] < row_end + 1024 * 1024:
            near_rows.append(
                {
                    "seq": alloc["seq"],
                    "ptr": alloc["ptr"],
                    "rel_row_end": alloc["ptr"] - row_end,
                    "size": alloc["size"],
                    "module": module_name(alloc["caller"], modules),
                    "caller": alloc["caller"],
                    "class": classify(item),
                    "free_seq": item["free"]["seq"] if item["free"] else None,
                    "tid": alloc["tid"],
                    "alloc_id": item["id"],
                }
            )

    spacing = collections.Counter(
        rows[index + 1]["ptr"] - rows[index]["ptr"] for index in range(len(rows) - 1)
    )

    summary = {
        "events": len(events),
        "row_size": row_size,
        "row_count": len(rows),
        "row_alloc_seq_first": rows[0]["seq"],
        "row_alloc_seq_last": rows[-1]["seq"],
        "row_free_seq_first": first_row_free,
        "row_free_seq_last": last_row_free,
        "row_start_hex": hex(row_start),
        "row_end_hex": hex(row_end),
        "row_span_bytes": row_end - row_start,
        "row_spacing": {str(k): v for k, v in spacing.items()},
        "postrow_within_1mib_count": len(near_rows),
        "postrow_class_counts": dict(collections.Counter(x["class"] for x in near_rows)),
        "postrow_module_counts": dict(collections.Counter(x["module"] for x in near_rows)),
        "postrow_class_module_size_counts": [
            {
                "count": count,
                "class": cls,
                "module": module,
                "size": size,
            }
            for (cls, module, size), count in collections.Counter(
                (x["class"], x["module"], x["size"]) for x in near_rows
            ).most_common()
        ],
        "postrow_live_sorted": sorted(
            (x for x in near_rows if x["class"] == "live_end"),
            key=lambda x: x["ptr"],
        ),
        "postrow_first_events": sorted(near_rows, key=lambda x: x["seq"])[:180],
    }
    return summary


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("trace")
    parser.add_argument("maps")
    parser.add_argument("row_size", type=int)
    parser.add_argument("--json-out")
    args = parser.parse_args()

    summary = analyze(args.trace, args.maps, args.row_size)
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as output:
            json.dump(summary, output, indent=2)
            output.write("\n")

    print(f"events={summary['events']} rows={summary['row_count']} row_span={summary['row_span_bytes']}")
    print(
        "row_seq={}-{} row_free_seq={}-{}".format(
            summary["row_alloc_seq_first"],
            summary["row_alloc_seq_last"],
            summary["row_free_seq_first"],
            summary["row_free_seq_last"],
        )
    )
    print(f"postrow_within_1mib={summary['postrow_within_1mib_count']}")
    print(f"postrow_classes={summary['postrow_class_counts']}")
    print(f"postrow_modules={summary['postrow_module_counts']}")
    print("postrow_class_module_size:")
    for item in summary["postrow_class_module_size_counts"][:30]:
        print(
            "  count={count} class={class} module={module} size={size}".format(
                **item
            )
        )
    print("postrow_live_first20:")
    for item in summary["postrow_live_sorted"][:20]:
        print(
            "  seq={seq} rel=0x{rel_row_end:x} size={size} module={module} caller=0x{caller:x}".format(
                **item
            )
        )


if __name__ == "__main__":
    main()
