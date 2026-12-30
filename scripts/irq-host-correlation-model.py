#!/usr/bin/env python3
"""Exercise bounded host/guest correlation before admitting a live capture.

This is an offline contract model, not a live tracefs decoder or a producer of
clock-bridge evidence. Its only admitted inputs are explicitly synthetic. A
separate live adapter must prove identity, raw event coverage and clock epochs;
passing these fixtures cannot supply that proof or timing acceptance.
"""
import argparse
import hashlib
import importlib.util
import json
from fractions import Fraction
from pathlib import Path


def observer_module():
    spec = importlib.util.spec_from_file_location(
        "host_correlation_observer", Path(__file__).with_name("irq-latency-observer-trace.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def integer(value, reason, minimum=0):
    require(type(value) is int and value >= minimum, reason)
    return value


def union(intervals):
    result = []
    for lo, hi in sorted(intervals):
        if lo >= hi:
            continue
        if result and lo <= result[-1][1]:
            result[-1][1] = max(result[-1][1], hi)
        else:
            result.append([lo, hi])
    return result


def length(intervals):
    return sum(hi - lo for lo, hi in union(intervals))


def intersection(left, right):
    return union((max(a, c), min(b, d)) for a, b in left for c, d in right)


def endpoint_bounds(guest, epoch):
    """Inverse of guest = host * numerator / denominator + offset.

    The supplied uncertainty includes scale rounding and alignment error. This
    arithmetic does not measure that uncertainty or establish an actual epoch.
    """
    n = integer(epoch["numerator"], "INVALID_SCALE", 1)
    d = integer(epoch["denominator"], "INVALID_SCALE", 1)
    require(type(epoch["offset"]) is int, "INVALID_OFFSET")
    error = integer(epoch["uncertainty"], "UNBOUNDED_ALIGNMENT")
    exact = Fraction((guest - epoch["offset"]) * d, n)
    lo = exact.numerator // exact.denominator - error
    hi = -(-exact.numerator // exact.denominator) + error
    return [lo, hi]


def correlate(case):
    require(case.get("timing_acceptance") is False, "AUTHORITY_ESCALATION")
    require(case.get("schema") == 1 and case.get("kind") == "SYNTHETIC_CORRELATION_FIXTURE",
            "LIVE_BRIDGE_NOT_IMPLEMENTED")
    identity = case["identity"]
    require(case["probe_binding"] == {key: identity[key] for key in
            ("vm_id", "boot_id", "candidate_id", "tid", "thread_start")}, "PROBE_BOOT_IDENTITY")
    require(all(identity[key] for key in ("vm_id", "boot_id", "candidate_id")), "EMPTY_IDENTITY")
    for key in ("pid", "process_start", "tid", "thread_start"):
        integer(identity[key], "INVALID_PROCESS_LIFETIME", 1)
    for key in ("slot", "apic", "vcpu", "kvm_vcpu_id"):
        integer(identity[key], "INVALID_VCPU_IDENTITY")
    require(identity["life_begin"] < identity["life_end"], "INVALID_PROCESS_LIFETIME")
    require(case["qmp"] == {"pid": identity["pid"], "process_start": identity["process_start"],
            "cpu-index": identity["vcpu"], "thread-id": identity["tid"], "apic-id": identity["apic"]},
            "QMP_IDENTITY")
    require(case["guest_cpu"] == {"slot": identity["slot"], "apic": identity["apic"]},
            "GUEST_APIC_IDENTITY")
    require(identity["kvm_vcpu_id"] == identity["apic"], "KVM_GUEST_APIC_IDENTITY")
    p = observer_module().decompose({k: str(v) for k, v in case["probe"].items()}, case["cpus"])
    require(case["probe_key"] == [p[k] for k in ("role", "index", "probe")], "PROBE_IDENTITY")
    require(p["cpu"] == identity["slot"], "PROBE_VCPU_IDENTITY")
    original = {"probe": p, "allowance_guest_cycles":
                2 * integer(case["pre_maximum"], "INVALID_ALLOWANCE", 1)}
    if not p["valid"]:
        return {"status": "ORIGINAL_PROBE_INELIGIBLE", "original": original,
                "input_sha256": digest(case), "timing_acceptance": False,
                "correlation": None, "authority": "SYNTHETIC_ONLY"}
    bridge = case["bridge"]
    require(bridge["clock"] == "x86-tsc" and bridge["unit"] == "host-cycles", "INCOMPARABLE_CLOCK")
    epochs = bridge["epochs"]
    require(epochs and len({e["id"] for e in epochs}) == len(epochs), "DUPLICATE_EPOCH")
    for index, epoch in enumerate(epochs):
        require(epoch["begin"] < epoch["end"] and (not index or epochs[index-1]["end"] <= epoch["begin"]),
                "EPOCH_ORDER")
        require(epoch["tid"] == identity["tid"] and epoch["thread_start"] == identity["thread_start"],
                "EPOCH_LIFETIME")
    selected = [e for e in epochs if e["id"] == case["epoch"]]
    require(len(selected) == 1, "UNKNOWN_EPOCH")
    epoch = selected[0]
    bounds = [endpoint_bounds(p[k], epoch) for k in ("outer_begin", "inner_begin", "inner_end", "outer_end")]
    require(epoch["begin"] <= bounds[0][0] and bounds[-1][1] < epoch["end"], "EPOCH_COVERAGE")
    require(identity["life_begin"] <= bounds[0][0] and bounds[-1][1] < identity["life_end"], "PROBE_LIFETIME")
    possible = union([(bounds[0][0], bounds[1][1]), (bounds[2][0], bounds[3][1])])
    certain = union([(bounds[0][1], bounds[1][0]), (bounds[2][1], bounds[3][0])])
    require(len(certain) == 2, "ALIGNMENT_WIDER_THAN_SEGMENT")
    capture = case["capture"]
    require(capture["begin"] <= bounds[0][0] and bounds[-1][1] < capture["end"], "TRACE_WINDOW")
    require(not capture["truncated"], "TRACE_TRUNCATED")
    events = case["events"]
    require([e["sequence"] for e in events] == list(range(capture["first_sequence"], capture["next_sequence"])),
            "EVENT_SEQUENCE_GAP_OR_DUPLICATE")
    used_cpus = set(epoch["host_cpus"]) | {e["host_cpu"] for e in events}
    losses = capture["losses"]
    require(set(losses) == {str(cpu) for cpu in used_cpus}, "LOSS_COVERAGE")
    require(all(type(v) is int and v == 0 for row in losses.values() for v in row.values()) and
            all(set(row) == {"overrun", "dropped", "commit_overrun"} for row in losses.values()), "TRACE_LOSS")
    last = {}; off = None; outside = None; wake = None
    scheduler = []; kvm = []; scheduler_markers = []; migration = []
    event_error = integer(bridge["event_uncertainty"], "EVENT_ALIGNMENT_UNKNOWN")
    for event in events:
        require(event["vm_id"] == identity["vm_id"] and event["boot_id"] == identity["boot_id"] and
                event["candidate_id"] == identity["candidate_id"], "EVENT_BOOT_IDENTITY")
        require(event["target_tid"] == identity["tid"] and event["thread_start"] == identity["thread_start"],
                "EVENT_TID_REUSE_OR_WRONG_VCPU")
        cpu = integer(event["host_cpu"], "INVALID_HOST_CPU")
        t = integer(event["timestamp"], "INVALID_EVENT_TIMESTAMP")
        require(identity["life_begin"] <= t < identity["life_end"], "EVENT_LIFETIME")
        require(capture["begin"] <= t < capture["end"], "EVENT_OUTSIDE_CAPTURE")
        require(epoch["begin"] <= t < epoch["end"], "EVENT_EPOCH_COVERAGE")
        require(cpu in epoch["host_cpus"], "HOST_CPU_ALIGNMENT_MISSING")
        require(cpu not in last or t > last[cpu], "LOCAL_EVENT_ORDER")
        last[cpu] = t
        kind = event["kind"]
        if kind == "sched_switch":
            require(event["common_pid"] == event["prev_pid"], "SWITCH_CONTEXT")
            outgoing = event["prev_pid"] == identity["tid"]
            incoming = event["next_pid"] == identity["tid"]
            require(outgoing != incoming, "UNRELATED_OR_SELF_SWITCH")
            if outgoing:
                require(off is None, "MISSING_SWITCH_IN")
                off, wake = event, None
            else:
                require(off is not None, "MISSING_SWITCH_OUT")
                require(t > off["timestamp"], "CROSS_CPU_EVENT_ORDER")
                markers = [off["timestamp"] - event_error, t + event_error]
                scheduler_markers.append({"events": [off["sequence"], event["sequence"]],
                    "marker_interval": markers, "switch_out_host_cpu": off["host_cpu"],
                    "switch_in_host_cpu": cpu,
                    "whole_pair_inside_envelope": any(a <= markers[0] and markers[1] <= b for a, b in certain),
                    "limit": "Switch-out tracepoint precedes the actual switch; its full interval is not charged as off-CPU."})
                if off["host_cpu"] != cpu:
                    migration.append([off["host_cpu"], cpu])
                # A normalized wake witness must come after the task has slept,
                # from another task, before its matched return. The live adapter
                # must verify this semantic boundary against the host producer.
                if wake is not None:
                    require(t > wake["timestamp"], "WAKE_RETURN_ORDER")
                    scheduler.append([wake["timestamp"] + event_error, t - event_error])
                off, wake = None, None
        elif kind == "sched_wakeup":
            require(off is not None and off["blocked"] and event["common_pid"] != identity["tid"] and
                    event["woken_pid"] == identity["tid"] and t > off["timestamp"] and wake is None,
                    "WAKE_WITHOUT_BLOCKED_INTERVAL")
            wake = event
        elif kind in ("kvm_exit", "kvm_entry"):
            require(event["common_pid"] == identity["tid"] and event["vcpu_id"] == identity["kvm_vcpu_id"],
                    "KVM_VCPU_IDENTITY")
            require(off is None, "KVM_WHILE_OFF_CPU")
            if kind == "kvm_exit":
                require(outside is None, "MISSING_KVM_ENTRY")
                require(isinstance(event["reason"], str) and event["reason"], "MISSING_EXIT_REASON")
                outside = event
            else:
                require(outside is not None, "MISSING_KVM_EXIT")
                require(t > outside["timestamp"], "KVM_EVENT_ORDER")
                kvm.append([outside["timestamp"] + event_error, t - event_error])
                outside = None
        else:
            raise ValueError("UNKNOWN_EVENT")
    require(off is None and outside is None, "UNPAIRED_FINAL_EVENT")
    scheduled_coverage = intersection(scheduler, certain)
    kvm_coverage = intersection(kvm, certain)
    covered = union(scheduled_coverage + kvm_coverage)
    status = "SYNTHETIC_INTERSECTION" if covered else "SYNTHETIC_UNATTRIBUTED"
    return {"status": status, "authority": "SYNTHETIC_ONLY", "timing_acceptance": False,
            "input_sha256": digest(case), "identity": identity, "original": original,
            "clock_epoch": epoch, "endpoint_bounds_host_cycles": bounds,
            "original_host_events": events, "coverage": capture,
            "correlation": {"envelope_possible": possible, "envelope_certain": certain,
                "scheduler_markers": scheduler_markers, "migration": migration,
                "scheduler_proven_overlap": scheduled_coverage, "kvm_proven_overlap": kvm_coverage,
                "covered_union": covered, "covered_host_cycles_lower_bound": length(covered),
                "unattributed_host_cycles_upper_bound": length(possible) - length(covered),
                "over_allowance": p["segments_cycles"]["envelope"] > original["allowance_guest_cycles"]}}


def verify(case, report):
    require(correlate(case) == report, "CORRELATION_CHANGED")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--verify", type=Path)
    args = parser.parse_args()
    case = json.loads(args.fixture.read_text())
    if args.verify:
        verify(case, json.loads(args.verify.read_text()))
    else:
        print(json.dumps(correlate(case), sort_keys=True))


if __name__ == "__main__":
    main()
