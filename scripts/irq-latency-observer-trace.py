#!/usr/bin/env python3
"""Explain captured IRQ observer probes without changing timing qualification.

The trace keeps CPU-local raw cycles, every rejected probe and the original
pre/post decision. The irqsoff and osnoise tracers motivate the separation of boundaries
and interference witnesses; this is an independent offline implementation.
"""
import argparse
from collections import Counter
import csv
import hashlib
import io
import json
from pathlib import Path

import irq_latency_evidence as V
import irq_latency_pairs as P


FIELDS = tuple("role index probe cpu end_cpu outer_begin inner_begin inner_end "
               "outer_end switch_before switch_after sequence_before sequence_after "
               "irq_before irq_after valid".split())
LIMITS = {
    "authority": "DIAGNOSTIC_ONLY",
    "clock_domain": "Raw TSC cycles local to one boot and CPU; no cross-CPU ordering claim.",
    "observer": "Leading plus trailing probe envelope; interior is retained separately.",
    "irq_off": "Probe envelopes are not the workload's complete continuous IF=0 window.",
    "coverage": "Every declared calibration probe; not a continuous execution trace.",
    "unknown_causes": ["host descheduling", "VM exits", "NMI", "SMI", "cache effects"],
    "causal_limit": "Unobserved sources cannot be assigned from elapsed cycles alone.",
    "qualification": "The existing native pre/post oracle is consumed unchanged.",
}


def decompose(probe, cpus):
    """Retain invalid attempts and explain only facts carried by their witnesses."""
    p = {key: V.number(probe, key) for key in FIELDS}
    a, b, c, d = (p[key] for key in ("outer_begin", "inner_begin", "inner_end", "outer_end"))
    reasons = []
    if not (p["cpu"] < cpus and p["cpu"] == p["end_cpu"]):
        reasons.append("CPU_IDENTITY_CHANGED_OR_OUT_OF_RANGE")
    if p["switch_before"] != p["switch_after"]:
        reasons.append("GUEST_SWITCH_WITNESS_CHANGED")
    if p["sequence_after"] != p["sequence_before"] + 1:
        reasons.append("PROBE_SEQUENCE_DISCONTINUITY")
    if p["irq_after"] != p["irq_before"] + 1:
        reasons.append("GUEST_IRQ_WITNESS_NOT_EXACTLY_ONE")
    if not a <= b < c <= d:
        reasons.append("TIMESTAMP_ORDER_INVALID")
    V.require(p["valid"] == int(not reasons), "observer trace probe verdict differs")
    row = dict(p, ineligibility=reasons, segments_cycles=None)
    if not reasons:
        row["segments_cycles"] = {"leading": b - a, "interior": c - b,
                                  "trailing": d - c, "envelope": b - a + d - c,
                                  "whole_probe": d - a}
    return row


def distribution(values):
    ordered = sorted(values)
    if not ordered:
        return {"count": 0}
    return {"count": len(ordered), "minimum": ordered[0],
            "median_nearest_rank": ordered[(len(ordered) - 1) // 2],
            "p99_nearest_rank": ordered[V.ceildiv(99 * len(ordered), 100) - 1],
            "maximum": ordered[-1]}


def analyze(raw, cpus):
    V.require(1 <= cpus <= 32, "observer trace CPU count")
    V.require({V.number(p, "role") for p in raw["OVERHEAD"]} == {0, 1},
              "observer trace pre/post population")
    before, _ = P.role_result(raw, 0, cpus)
    after, _ = P.role_result(raw, 1, cpus, before)
    probes = [decompose(p, cpus) for p in raw["OVERHEAD"]]
    probes.sort(key=lambda p: (p["role"], p["index"], p["probe"]))
    summaries = []
    for role, clocks in enumerate((before, after)):
        for cpu in range(cpus):
            group = [p for p in probes if p["role"] == role and p["cpu"] == cpu]
            valid = [p for p in group if p["valid"]]
            native = clocks[cpu]
            allowance = 2 * before[cpu]["overhead_max"]
            worst = [p for p in valid if p["segments_cycles"]["envelope"] == native["overhead_max"]]
            exceeded = [p for p in valid if p["segments_cycles"]["envelope"] > allowance]
            stats = {key: distribution([p["segments_cycles"][key] for p in valid])
                     for key in ("leading", "interior", "trailing", "envelope", "whole_probe")}
            V.require(stats["envelope"].get("maximum", 0) == native["overhead_max"] and
                      len(valid) == native["probes"], "observer trace native maximum/population")
            summaries.append({"role": role, "cpu": cpu, "native": native,
                              "attempts_starting_on_cpu": len(group), "eligible": len(valid),
                              "invalid": len(group) - len(valid), "cycles": stats,
                              "unchanged_allowance_cycles": allowance,
                              "exceeding_probe_ids": [[p["index"], p["probe"]] for p in exceeded],
                              "maximum_witnesses": worst})
    reasons = Counter(reason for p in probes for reason in p["ineligibility"])
    clock_errors = sum(bool(row["native"]["clock_errors"]) for row in summaries)
    observer_errors = sum(bool(row["native"]["observer_errors"]) for row in summaries)
    return {"schema": 1, "limits": LIMITS, "cpus": cpus,
            "population": {"attempted": len(probes), "eligible": sum(p["valid"] for p in probes),
                           "invalid": sum(not p["valid"] for p in probes),
                           "invalid_reason_occurrences": dict(sorted(reasons.items())),
                           "cpu_roles": len(summaries), "clock_error_rows": clock_errors,
                           "observer_error_rows": observer_errors},
            "native_calibration_valid": not (clock_errors or observer_errors),
            "timing_acceptance": False, "cpu_roles": summaries, "probes": probes}


def from_serial(serial, cpus):
    encoded = serial if isinstance(serial, bytes) else serial.encode()
    result = analyze(V.records(encoded.decode()), cpus)
    return dict(result, serial_sha256=hashlib.sha256(encoded).hexdigest())


def trace_csv(report):
    """Write all original attempts; blank segment fields mean invalid, never zero."""
    segments = ("leading", "interior", "trailing", "envelope", "whole_probe")
    stream = io.StringIO(newline="")
    writer = csv.writer(stream, lineterminator="\n")
    writer.writerow([*FIELDS, "ineligibility", *[s + "_cycles" for s in segments]])
    for row in report["probes"]:
        writer.writerow([*[row[key] for key in FIELDS], "|".join(row["ineligibility"]),
                         *[(row["segments_cycles"] or {}).get(s, "") for s in segments]])
    return stream.getvalue()


def verify(serial, cpus, directory):
    report = from_serial(serial, cpus)
    directory = Path(directory)
    V.require(json.loads((directory / "observer.json").read_text()) == report,
              "observer trace report changed")
    V.require((directory / "observer.csv").read_bytes() == trace_csv(report).encode(),
              "observer trace CSV changed")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", type=Path)
    parser.add_argument("--cpus", type=int, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path,
                      help="New directory for the complete JSON report and CPU-local CSV trace")
    mode.add_argument("--verify", type=Path, help="Recompute and compare both existing outputs")
    args = parser.parse_args()
    if args.verify:
        report = verify(args.serial.read_bytes(), args.cpus, args.verify)
    else:
        report = from_serial(args.serial.read_bytes(), args.cpus)
        args.output.mkdir(parents=True, exist_ok=False)
        (args.output / "observer.json").write_text(json.dumps(report, sort_keys=True) + "\n")
        (args.output / "observer.csv").write_text(trace_csv(report))
    print(json.dumps({"status": "DIAGNOSTIC_COMPLETE", "population": report["population"],
                      "native_calibration_valid": report["native_calibration_valid"],
                      "timing_acceptance": False}, sort_keys=True))


if __name__ == "__main__":
    main()
