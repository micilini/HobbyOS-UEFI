"""Conservative same-host-CPU causal slices, without a cross-CPU clock claim.

CPU migrations remain visible. A slice is attributable only when both guest
endpoints, its committed offset epoch and its host witnesses share one physical
CPU. Intervals needing a cross-CPU timestamp transformation remain unknown.
"""
from collections import defaultdict
from irq_host_trace_events import require

MASK = (1 << 64) - 1


def union(intervals):
    output = []
    for lo, hi in sorted(intervals):
        if lo >= hi:
            continue
        if output and lo <= output[-1][1]:
            output[-1][1] = max(output[-1][1], hi)
        else:
            output.append([lo, hi])
    return output


def build(events, tid_to_apic, initial_offsets=None):
    offsets = defaultdict(list)
    activity = defaultdict(set)
    for e in events:
        if e["kind"] == "kvm_write_tsc_offset":
            offsets[e["vcpu"]].append(e)
        if e["pid"] in tid_to_apic:
            activity[e["pid"]].add(e["cpu"])
        if e["kind"] == "sched_switch":
            for tid in (e["prev"], e["next"]):
                if tid in tid_to_apic:
                    activity[tid].add(e["cpu"])
    windows = defaultdict(list)
    pending = {}
    for e in events:
        if e["kind"] not in ("kvm_entry", "kvm_exit") or e["pid"] not in tid_to_apic:
            continue
        tid, cpu = e["pid"], e["cpu"]
        require(e["vcpu"] == tid_to_apic[tid], "KVM_APIC_BINDING")
        key = (tid, cpu)
        if e["kind"] == "kvm_entry":
            require(key not in pending, "MISSING_KVM_EXIT")
            pending[key] = e
            continue
        require(key in pending, "MISSING_KVM_ENTRY")
        start = pending.pop(key)
        require(e["tsc"] > start["tsc"], "KVM_LOCAL_ORDER")
        # Only CPU-local offset publication is accepted for this minimal live
        # adapter. Other offset epochs remain explicitly unsupported.
        changes = offsets[e["vcpu"]]
        local = [x for x in changes if x["cpu"] == cpu and x["tsc"] < start["tsc"]]
        if initial_offsets is not None:
            if e["vcpu"] not in initial_offsets or changes:
                continue
            # The continuous stream proves this scalar VMCS offset was already
            # published before the window, with no subsequent writes. Its
            # publication CPU need not be the CPU executing this guest slice.
            epoch = initial_offsets[e["vcpu"]]
        else:
            if not local or any(x["cpu"] != cpu for x in changes):
                continue
            epoch = max(local, key=lambda x: x["tsc"])
        if any(start["tsc"] <= x["tsc"] <= e["tsc"] for x in changes):
            continue
        value = epoch["next"]
        lo, hi = (start["tsc"] + value) & MASK, (e["tsc"] + value) & MASK
        if lo >= hi or "FAILED_VMENTRY" in e["reason"]:
            continue
        windows[tid].append({"guest_begin": lo, "guest_end": hi, "cpu": cpu,
                             "entry": start, "exit": e, "epoch": epoch})
    require(not pending, "TRUNCATED_KVM_WINDOW")
    return {"windows": windows, "activity": activity, "offsets": offsets}


def bounded_window(control, kvm, tid_to_apic, begin, end):
    """Admit complete local windows inside an explicitly gated capture.

    A first exit and a final entry can straddle tracing_on boundaries; they
    never become an interval. Every interior pair remains mandatory. Activity
    on another CPU anywhere in the enlarged control slice denies attribution.
    """
    require(0 <= begin < end, "WINDOW_CONTROL_BOUNDS")
    scoped = [e for e in control if begin < e["byte_end"] <= end]
    offsets = {}
    for apic in tid_to_apic.values():
        changes = [e for e in control if e["kind"] == "kvm_write_tsc_offset" and e["vcpu"] == apic]
        # Event order is needed only within the pre-window stream, and all
        # writes must precede the window. No numerical cross-CPU ordering is
        # used to align the publication timestamp with a probe.
        if changes and all(e["byte_end"] <= begin for e in changes):
            values = [e["next"] for e in changes]
            # Trace drain order alone cannot order concurrent CPU writers.
            # The source-bound KVM vCPU configuration path is single threaded;
            # require the prev/next chain as an independent ordering witness.
            if all(a["next"] == b["previous"] for a,b in zip(changes,changes[1:])):
                offsets[apic] = changes[-1]
    activity = defaultdict(set)
    for e in scoped + kvm:
        if e["pid"] in tid_to_apic:
            activity[e["pid"]].add(e["cpu"])
        if e["kind"] == "sched_switch":
            for tid in (e["prev"],e["next"]):
                if tid in tid_to_apic:
                    activity[tid].add(e["cpu"])
    complete, edges = [], []
    stable = {tid:apic for tid,apic in tid_to_apic.items() if len(activity[tid]) == 1}
    for tid,apic in tid_to_apic.items():
        rows = [e for e in kvm if e["pid"] == tid]
        require(all(e["vcpu"] == apic for e in rows), "KVM_APIC_BINDING")
        if tid not in stable:
            continue
        if rows and rows[0]["kind"] == "kvm_exit":
            edges.append({"edge":"leading-exit-without-entry","event":rows.pop(0)})
        if rows and rows[-1]["kind"] == "kvm_entry":
            edges.append({"edge":"trailing-entry-without-exit","event":rows.pop()})
        require(len(rows) % 2 == 0, "INTERIOR_KVM_EVENT_OMISSION")
        require(all(e["kind"] == ("kvm_entry" if i%2 == 0 else "kvm_exit") for i,e in enumerate(rows)),
                "INTERIOR_KVM_PAIRING")
        complete.extend(rows)
    events = sorted(scoped + complete, key=lambda e:(e["cpu"],e["tsc"]))
    state = build(events, stable, offsets)
    state["activity"] = activity
    return state, events, {"trimmed_capture_edges": edges, "stable_tids": sorted(stable),
        "prior_offset_apics": sorted(offsets), "cross_cpu_alignment_assumed": False,
        "continuous_raw_begin": begin, "continuous_raw_end": end}


def correlate(probe, allowance, tid, state, events):
    original = {"probe": probe, "allowance_guest_cycles": allowance}
    result = {"original": original, "tid": tid, "timing_acceptance": False,
              "same_cpu_only": True, "status": "INSUFFICIENT_LOCAL_ALIGNMENT",
              "covered_cycles_lower_bound": 0, "unattributed_cycles_upper_bound": None,
              "host_events": [], "segments": []}
    if not probe["valid"]:
        result["status"] = "ORIGINAL_PROBE_INELIGIBLE"
        return result
    result["unattributed_cycles_upper_bound"] = probe["segments_cycles"]["envelope"]
    # Requiring the complete captured lifetime to stay on one host CPU avoids
    # assigning a timestamp to the wrong residency epoch from numeric overlap.
    # This is a limit on causal claims, never a filter on guest timing samples.
    if len(state["activity"][tid]) != 1:
        result["reason"] = "HOST_MIGRATION_NEEDS_SEPARATE_BOUNDED_BRIDGE"
        result["host_cpus"] = sorted(state["activity"][tid])
        return result
    windows = state["windows"][tid]
    selected = []
    for key in ("outer_begin", "inner_begin", "inner_end", "outer_end"):
        matches = [w for w in windows if w["guest_begin"] <= probe[key] <= w["guest_end"]]
        if len(matches) != 1:
            result["reason"] = "ENDPOINT_NOT_UNIQUELY_IN_A_GUEST_WINDOW"
            return result
        selected.append(matches[0])
    cpu = selected[0]["cpu"]
    if len({w["cpu"] for w in selected}) != 1 or len({w["epoch"]["line"] for w in selected}) != 1:
        result["reason"] = "PROBE_CROSSES_CPU_OR_OFFSET_EPOCH"
        return result
    epoch = selected[0]["epoch"]
    endpoints = [(probe[k] - epoch["next"]) & MASK for k in
                 ("outer_begin", "inner_begin", "inner_end", "outer_end")]
    a, b, c, d = endpoints
    require(a <= b < c <= d, "LOCAL_ENDPOINT_ORDER")
    relevant = [e for e in events if e["cpu"] == cpu and a <= e["tsc"] <= d]
    # Pair every full outside-guest interval in the captured thread lifetime.
    kvm, scheduler, markers = [], [], []
    outside = None
    switched = None
    wake = None
    for e in events:
        if e["kind"] == "kvm_exit" and e["pid"] == tid:
            outside = e
        elif e["kind"] == "kvm_entry" and e["pid"] == tid:
            if outside is not None and outside["cpu"] == e["cpu"] == cpu:
                kvm.append([outside["tsc"], e["tsc"]])
            outside = None
        elif e["kind"] == "sched_switch" and e["cpu"] == cpu:
            if e["prev"] == tid:
                switched, wake = e, None
            elif e["next"] == tid and switched is not None:
                markers.append({"out": switched, "in": e})
                if wake is not None:
                    scheduler.append([wake["tsc"], e["tsc"]])
                switched, wake = None, None
        elif e["kind"] == "sched_wakeup" and e["target"] == tid and e["cpu"] == cpu:
            if switched is not None and switched["state"] in ("S", "D", "I") and e["pid"] != tid:
                wake = e
    covered = []
    for label, lo, hi in (("leading", a, b), ("trailing", c, d)):
        k = union((max(lo,x),min(hi,y)) for x,y in kvm)
        s = union((max(lo,x),min(hi,y)) for x,y in scheduler)
        both = union(k+s)
        covered.extend(both)
        pairs = [m for m in markers if lo <= m["out"]["tsc"] < m["in"]["tsc"] <= hi]
        result["segments"].append({"name": label, "raw_host_cycle_bounds": [lo,hi],
            "kvm_proven_intervals": k, "scheduler_proven_intervals": s,
            "scheduler_pairs_entirely_inside": pairs, "covered_union": both,
            "scheduler_marker_limit": "The switch-out marker precedes the actual switch. Its whole duration is not charged."})
    covered = union(covered)
    count = sum(y-x for x,y in covered)
    result.update(status="CAUSAL_INTERSECTION" if count else "UNATTRIBUTED_WITH_LOCAL_TRACE",
                  covered_cycles_lower_bound=count,
                  unattributed_cycles_upper_bound=probe["segments_cycles"]["envelope"]-count,
                  host_cpu=cpu, endpoint_host_cycles=endpoints, offset_epoch=epoch,
                  guest_execution_windows=selected, host_events=relevant,
                  bridge={"scale_numerator":1,"scale_denominator":1,"offset":epoch["next"],
                          "clock":"x86-tsc","same_physical_cpu":cpu,
                          "arithmetic_alignment_error_cycles":0,
                          "cross_cpu_error_assumed_zero":False,
                          "limit":"Exact counter-domain identity on one physical CPU and unchanged offset epoch; not a claim of a perfect clock or absence of unobserved hardware discontinuities."})
    return result
