#!/usr/bin/env python3
"""Reconstruct direct tcache insertion/removal observations from malloc traces.

This is a diagnostic approximation for controlled harness traces. It models
per-thread glibc 2.43 tcache bins and uses the pointer returned by each
allocation to remove cache entries when reuse is observable. It does not model
invisible smallbin/unsorted-bin-to-tcache prefill, thread-exit cache flushing,
alignment padding, or arena coalescing. Direct small-bin insertion/removal is
LIFO in this model, but that is not a global allocator reuse ordering once
hidden prefill is considered. The real glibc flushes thread caches at thread
exit; omitting that behavior is a simulator limitation. Divergences may expose
unmodeled allocator state rather than proving a particular hidden state.

Realloc events are especially approximate. The usual moved _int_realloc path
allocates through _int_malloc and releases the old chunk through
_int_free_chunk, bypassing direct tcache consumption/insertion, while the
fallback path in __libc_realloc allocates through __libc_malloc and can consume
tcache entries. The trace does not distinguish those paths. In-place realloc
can also preserve a physical chunk larger than the normalized new request when
the shrink or expansion remainder is too small to split. More generally, traces
record requested sizes rather than physical chunk sizes, while tcache selection
uses physical chunk sizes.
"""

import argparse
import collections
import math
import sys

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from analyze_malloc_trace import load_events, load_modules, module_name

MALLOC_ALIGNMENT = 16
SIZE_SZ = 8
MINSIZE = 32
SMALL_BINS = 64
MAX_SMALL_CHUNK = 63 * MALLOC_ALIGNMENT + MINSIZE  # 1040 on 64-bit
DEFAULT_TCACHE_MAX_BYTES = MAX_SMALL_CHUNK + 1
ALLOC_OPS = set("MCPAE")


def request2size(size):
    return max(MINSIZE, (size + SIZE_SZ + MALLOC_ALIGNMENT - 1) & ~(MALLOC_ALIGNMENT - 1))


def large_csize2tidx(nb):
    # clz(MAX_SMALL_CHUNK)-clz(nb), using 64-bit words. Equivalently, the
    # power-of-two range index relative to the maximum small chunk.
    return SMALL_BINS + nb.bit_length() - MAX_SMALL_CHUNK.bit_length()


def tcache_index(nb):
    small_idx = (nb - MINSIZE) // MALLOC_ALIGNMENT
    if small_idx < SMALL_BINS:
        return small_idx, False
    return large_csize2tidx(nb), True


def parse_sizes(value):
    if not value:
        return set()
    return {int(x) for x in value.split(",") if x}


def adjusted_size(event, malloc_exact, calloc1_exact, calloc_total_exact, shift_add):
    size = event["size"]
    if event["op"] == "M" and size in malloc_exact:
        return size + shift_add
    if event["op"] == "C":
        nmemb = event["aux"]
        elem = size // nmemb if nmemb else 0
        if nmemb == 1 and elem in calloc1_exact:
            return size + shift_add
        if size in calloc_total_exact:
            return size + shift_add
    return size


def insert_large(entries, item):
    # Large-bin tcache entries are sorted by ascending chunk size. A new entry
    # is inserted before earlier entries of equal size, making same-size reuse
    # LIFO even though the aggregate bin is count-limited across sizes.
    pos = 0
    while pos < len(entries) and entries[pos]["nb"] < item["nb"]:
        pos += 1
    entries.insert(pos, item)


def remove_exact(entries, ptr, nb):
    for index, item in enumerate(entries):
        if item["ptr"] == ptr and item["nb"] == nb:
            return entries.pop(index)
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("trace")
    parser.add_argument("maps")
    parser.add_argument("width", type=int)
    parser.add_argument("--malloc-exact", default="")
    parser.add_argument("--calloc1-exact", default="")
    parser.add_argument("--calloc-total-exact", default="")
    parser.add_argument("--shift-add", type=int, default=2048)
    parser.add_argument("--tcache-count", type=int, default=16)
    parser.add_argument("--tcache-max", type=int, default=DEFAULT_TCACHE_MAX_BYTES)
    args = parser.parse_args()

    malloc_exact = parse_sizes(args.malloc_exact)
    calloc1_exact = parse_sizes(args.calloc1_exact)
    calloc_total_exact = parse_sizes(args.calloc_total_exact)

    events = load_events(args.trace)
    modules = load_modules(args.maps)
    target_nb = request2size(args.width)
    target_idx, target_large = tcache_index(target_nb)

    # tid -> idx -> list of entries. Directly inserted small-bin entries are
    # modeled LIFO. Large bins are sorted by size and exact-size retrieval is
    # required in glibc 2.43.
    caches = collections.defaultdict(lambda: collections.defaultdict(list))
    live = {}
    diagnostics = collections.Counter()
    target_events = []
    target_rows = []
    first_row_free = None

    def occupancy(tid, idx):
        return len(caches[tid][idx])

    def remove_cached_for_alloc(tid, idx, nb, ptr, is_large):
        entries = caches[tid][idx]
        if not entries:
            return None, False

        if is_large:
            # Large-bin retrieval scans the size-sorted list and succeeds only
            # for exact chunk-size equality. Entries of other sizes in a
            # nonempty bin are not a model mismatch because glibc falls through
            # without consuming them.
            exact_index = None
            for index, item in enumerate(entries):
                if item["nb"] >= nb:
                    exact_index = index
                    break
            if exact_index is None or entries[exact_index]["nb"] != nb:
                return None, False
            hit = entries[exact_index]
        else:
            # Directly inserted small-bin entries are LIFO in this model.
            # Hidden smallbin/unsorted prefill is intentionally not modeled.
            hit = entries[0]

        if hit["ptr"] == ptr and hit["nb"] == nb:
            entries.remove(hit)
            return hit, False

        # A mismatch means the direct-free-only model is missing state such as
        # hidden small-bin prefill, thread shutdown flushing, aligned-allocation
        # selection, or events outside the interposer's coverage.
        diagnostics["alloc_returned_ptr_not_in_nonempty_cache"] += 1
        return None, True

    for event in events:
        op = event["op"]
        tid = event["tid"]
        if op in ALLOC_OPS:
            size = adjusted_size(event, malloc_exact, calloc1_exact,
                                 calloc_total_exact, args.shift_add)
            nb = request2size(size)
            idx, is_large = tcache_index(nb)
            if nb < args.tcache_max:
                remove_cached_for_alloc(tid, idx, nb, event["ptr"], is_large)
            live[event["ptr"]] = {
                "ptr": event["ptr"],
                "nb": nb,
                "idx": idx,
                "large": is_large,
                "size": size,
                "orig_size": event["size"],
                "op": op,
                "alloc_seq": event["seq"],
                "alloc_tid": tid,
                "module": module_name(event["caller"], modules),
            }
        elif op == "R":
            # In-place realloc does not free the old chunk. In glibc 2.43 a
            # moved non-mmapped realloc releases the old generation through
            # _int_free_chunk(), bypassing the tcache fast path. Therefore the
            # old chunk must leave the live set but must not be inserted here.
            old_ptr = event["aux"]
            moved = event["ptr"] != old_ptr
            if moved:
                live.pop(old_ptr, None)
            size = event["size"]
            nb = request2size(size)
            idx, is_large = tcache_index(nb)
            # Do not remove a cached entry for the destination. The common
            # _int_realloc path allocates through _int_malloc, bypassing the
            # direct tcache lookup. The fallback path can use __libc_malloc,
            # but the trace does not distinguish it, so this is a conservative
            # direct-insertion model rather than an exact realloc model.
            live[event["ptr"]] = {
                "ptr": event["ptr"], "nb": nb, "idx": idx, "large": is_large,
                "size": size, "orig_size": event["size"], "op": op,
                "alloc_seq": event["seq"], "alloc_tid": tid,
                "module": module_name(event["caller"], modules),
            }
        elif op == "F":
            item = live.pop(event["ptr"], None)
            if not item:
                diagnostics["free_without_live_alloc"] += 1
                continue
            idx = item["idx"]
            nb = item["nb"]
            inserted = False
            if nb < args.tcache_max:
                entries = caches[tid][idx]
                if len(entries) < args.tcache_count:
                    inserted = True
                    cached = dict(item)
                    cached.update({"free_seq": event["seq"], "free_tid": tid})
                    if item["large"]:
                        insert_large(entries, cached)
                    else:
                        entries.insert(0, cached)
                else:
                    diagnostics["free_bypassed_full_cache"] += 1
            if nb == target_nb:
                if item["op"] == "C" and item["orig_size"] == args.width and item["module"] == "libgd":
                    target_rows.append(dict(item, free_seq=event["seq"], inserted=inserted))
                    if first_row_free is None:
                        first_row_free = event["seq"]
                target_events.append(dict(item, free_seq=event["seq"], inserted=inserted,
                                          occupancy_after=occupancy(tid, idx)))

    main_tid = None
    if target_rows:
        counts = collections.Counter(row["alloc_tid"] for row in target_rows)
        main_tid = counts.most_common(1)[0][0]

    print("target_width=%d target_chunk=%d target_idx=%d large=%s" %
          (args.width, target_nb, target_idx, target_large))
    print("target_rows=%d first_row_free=%s main_tid=%s" %
          (len(target_rows), first_row_free, main_tid))
    print("diagnostics=%s" % dict(diagnostics))
    if main_tid is not None:
        entries = caches[main_tid][target_idx]
        print("final_target_bin_occupancy=%d" % len(entries))
        print("final_target_bin_entries_newest_order:")
        ordered = entries if target_large else entries
        for pos, item in enumerate(ordered[:24], 1):
            print("  pos=%d ptr=0x%x nb=%d op=%s orig=%d alloc_seq=%d free_seq=%d module=%s" %
                  (pos, item["ptr"], item["nb"], item["op"], item["orig_size"],
                   item["alloc_seq"], item["free_seq"], item["module"]))
    print("target_class_frees_around_first_row_free:")
    for item in target_events:
        if first_row_free is None or item["free_seq"] < first_row_free + 30:
            print("  ptr=0x%x nb=%d op=%s orig=%d aseq=%d fseq=%d inserted=%s occ=%d module=%s" %
                  (item["ptr"], item["nb"], item["op"], item["orig_size"],
                   item["alloc_seq"], item["free_seq"], item["inserted"],
                   item["occupancy_after"], item["module"]))


if __name__ == "__main__":
    main()
