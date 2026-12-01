#!/usr/bin/env python3
"""Validate ordinal-harness trace premises for one controlled trace.

This is diagnostic evidence for the fixed-geometry harness traces. It reports
request-size and event-order facts only; it does not prove physical chunk
identity, hidden allocator state, or equivalence with nginx.
"""

import argparse
import sys

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from analyze_malloc_trace import build_lifetimes, load_events, load_modules, module_name
from simulate_tcache_trace import ALLOC_OPS, adjusted_size, parse_sizes, request2size, tcache_index


def adjusted_nb(event, malloc_exact, shift_add):
    return request2size(adjusted_size(event, malloc_exact, set(), set(), shift_add))


def same_eligible_bin(nb, target_idx, tcache_max_bytes):
    return nb < tcache_max_bytes and tcache_index(nb)[0] == target_idx


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("trace")
    parser.add_argument("maps")
    parser.add_argument("width", type=int)
    parser.add_argument("--malloc-exact", default="")
    parser.add_argument("--shift-add", type=int, default=2048)
    parser.add_argument("--tcache-max-bytes", type=int, required=True,
                        help="internal tcache_max_bytes threshold, not the user tunable input")
    args = parser.parse_args()

    malloc_exact = parse_sizes(args.malloc_exact)
    events = load_events(args.trace)
    modules = load_modules(args.maps)
    lifetimes = build_lifetimes(events)

    target_nb = request2size(args.width)
    target_idx, target_large = tcache_index(target_nb)

    rows = []
    for item in lifetimes:
        alloc = item["alloc"]
        if (alloc["op"] == "C" and alloc["size"] == args.width
                and module_name(alloc["caller"], modules) == "libgd"
                and item["free"] is not None):
            rows.append(item)
    rows.sort(key=lambda item: item["alloc"]["seq"])

    if len(rows) != args.width:
        raise SystemExit(f"expected {args.width} libgd row lifetimes, found {len(rows)}")

    alloc_order_matches_free_order = all(
        rows[index]["free"]["seq"] < rows[index + 1]["free"]["seq"]
        for index in range(len(rows) - 1)
    )
    last_row_alloc = max(item["alloc"]["seq"] for item in rows)
    first_row_free = min(item["free"]["seq"] for item in rows)
    last_row_free = max(item["free"]["seq"] for item in rows)

    high_start = len(rows) - 1
    while high_start > 0 and rows[high_start]["alloc"]["ptr"] - rows[high_start - 1]["alloc"]["ptr"] == target_nb:
        high_start -= 1
    high_ordinal = high_start + 1
    contiguous_suffix_rows = len(rows) - high_start

    interval_allocs = []
    for event in events:
        if not (last_row_alloc < event["seq"] < first_row_free):
            continue
        if event["op"] not in ALLOC_OPS:
            continue
        nb = adjusted_nb(event, malloc_exact, args.shift_add)
        if same_eligible_bin(nb, target_idx, args.tcache_max_bytes):
            interval_allocs.append((event, nb))

    row_ids = {id(item) for item in rows}
    interval_nonrow_frees = []
    for item in lifetimes:
        free = item["free"]
        if free is None or not (last_row_alloc < free["seq"] < first_row_free):
            continue
        alloc = item["alloc"]
        nb = adjusted_nb(alloc, malloc_exact, args.shift_add)
        if id(item) not in row_ids and same_eligible_bin(nb, target_idx, args.tcache_max_bytes):
            interval_nonrow_frees.append((item, nb))

    realloc_events = [event for event in events if event["op"] == "R"]
    interval_realloc_events = [
        event for event in realloc_events
        if last_row_alloc < event["seq"] < first_row_free
    ]

    baseline_nonrow_frees = []
    for item in lifetimes:
        free = item["free"]
        if free is None or free["seq"] >= first_row_free or id(item) in row_ids:
            continue
        alloc = item["alloc"]
        nb = adjusted_nb(alloc, malloc_exact, args.shift_add)
        if not same_eligible_bin(nb, target_idx, args.tcache_max_bytes):
            continue
        same_nb_allocs_after = []
        for event in events:
            if not (free["seq"] < event["seq"] < first_row_free):
                continue
            if event["op"] not in ALLOC_OPS:
                continue
            if adjusted_nb(event, malloc_exact, args.shift_add) == nb:
                same_nb_allocs_after.append(event)
        baseline_nonrow_frees.append((item, nb, same_nb_allocs_after))

    prefill = []
    for item in lifetimes:
        alloc = item["alloc"]
        if (alloc["op"] == "C" and alloc["size"] == args.width
                and module_name(alloc["caller"], modules) == "harness"):
            prefill.append(item)
    prefill.sort(key=lambda item: item["alloc"]["seq"])

    print(f"trace={args.trace}")
    print(f"maps={args.maps}")
    print(f"width={args.width} target_nb={target_nb} target_idx={target_idx} large={str(target_large).lower()}")
    print(f"tcache_max_bytes={args.tcache_max_bytes} malloc_exact={args.malloc_exact or '-'} shift_add={args.shift_add}")
    print(f"row_lifetimes={len(rows)} alloc_order_matches_free_order={str(alloc_order_matches_free_order).lower()}")
    print(f"row_alloc_seq_first={rows[0]['alloc']['seq']} row_alloc_seq_last={last_row_alloc}")
    print(f"row_free_seq_first={first_row_free} row_free_seq_last={last_row_free}")
    print(f"first_high_contiguous_row_ordinal={high_ordinal} contiguous_suffix_rows={contiguous_suffix_rows}")
    print(f"eligible_bin_allocs_between_last_row_alloc_and_first_row_free={len(interval_allocs)}")
    print(f"eligible_nonrow_frees_between_last_row_alloc_and_first_row_free={len(interval_nonrow_frees)}")
    print(f"realloc_events_total={len(realloc_events)} realloc_events_in_interval={len(interval_realloc_events)}")
    print(f"eligible_nonrow_frees_before_first_row_free={len(baseline_nonrow_frees)}")
    for item, nb, same_nb_allocs_after in baseline_nonrow_frees:
        alloc = item["alloc"]
        print(
            "  baseline_free ptr=0x%x op=%s requested=%d normalized=%d alloc_seq=%d free_seq=%d "
            "module=%s same_normalized_size_allocs_before_first_row_free=%d"
            % (
                alloc["ptr"], alloc["op"], alloc["size"], nb,
                alloc["seq"], item["free"]["seq"],
                module_name(alloc["caller"], modules), len(same_nb_allocs_after),
            )
        )
    print(f"harness_prefill_lifetimes={len(prefill)}")
    if prefill:
        print(f"prefill_alloc_seq_first={prefill[0]['alloc']['seq']} prefill_alloc_seq_last={prefill[-1]['alloc']['seq']}")
        free_seqs = [item["free"]["seq"] for item in prefill if item["free"] is not None]
        if free_seqs:
            print(f"prefill_free_seq_first={min(free_seqs)} prefill_free_seq_last={max(free_seqs)}")
    print("first_row_positions:")
    for index, item in enumerate(rows[:12], 1):
        gap = ""
        if index > 1:
            gap = f" gap_from_previous={rows[index - 1]['alloc']['ptr'] - rows[index - 2]['alloc']['ptr']}"
        print(f"  ordinal={index} ptr=0x{item['alloc']['ptr']:x} alloc_seq={item['alloc']['seq']} free_seq={item['free']['seq']}{gap}")
    if interval_allocs or interval_nonrow_frees:
        print("interval_hits:")
        for event, nb in interval_allocs:
            print(f"  alloc seq={event['seq']} op={event['op']} requested={event['size']} normalized={nb} module={module_name(event['caller'], modules)}")
        for item, nb in interval_nonrow_frees:
            alloc = item["alloc"]
            print(f"  free seq={item['free']['seq']} alloc_seq={alloc['seq']} op={alloc['op']} requested={alloc['size']} normalized={nb} module={module_name(alloc['caller'], modules)}")
    print("note=request-size/event-order evidence only; physical chunk sizes, hidden allocator operations, and nginx equivalence are not established")


if __name__ == "__main__":
    main()
