#!/usr/bin/env python3
"""Causal controls for complete observer traces and unchanged native decisions."""
import argparse
import copy
import importlib.util
import json
from pathlib import Path
import tempfile

import irq_latency_evidence as V


def module():
    path = Path(__file__).with_name("irq-latency-observer-trace.py")
    spec = importlib.util.spec_from_file_location("observer_trace", path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def run(serial, cpus):
    trace = module()
    raw = V.records(serial.decode())
    positive = trace.from_serial(serial, cpus)
    controls = []
    base = dict(role=0, index=0, probe=0, cpu=0, end_cpu=0,
                outer_begin=100, inner_begin=120, inner_end=180, outer_end=200,
                switch_before=3, switch_after=3, sequence_before=6, sequence_after=7,
                irq_before=9, irq_after=10, valid=1)
    for name, changes, expected in (
        ("exact-boundaries", {}, (20, 60, 20, 40, 100)),
        ("leading-delay-retained", {"outer_begin": 90}, (30, 60, 20, 50, 110)),
        ("trailing-delay-retained", {"outer_end": 220}, (20, 60, 40, 60, 120)),
        ("interior-delay-is-separate", {"inner_end": 210, "outer_end": 230}, (20, 90, 20, 40, 130)),
        ("large-integers-exact", {key: base[key] + 2**63 for key in
                                    ("outer_begin", "inner_begin", "inner_end", "outer_end")},
         (20, 60, 20, 40, 100)),
    ):
        p = dict(base, **changes)
        actual = trace.decompose({k: str(v) for k, v in p.items()}, cpus)
        V.require(tuple(actual["segments_cycles"].values()) == expected, "trace fixture " + name)
        controls.append(name)
    invalid = dict(base, switch_after=4, valid=0)
    actual = trace.decompose({k: str(v) for k, v in invalid.items()}, cpus)
    V.require(actual["segments_cycles"] is None and
              actual["ineligibility"] == ["GUEST_SWITCH_WITNESS_CHANGED"], "invalid trace retention")
    controls.append("invalid-witness-retained")
    mutations = []

    def rejected(name, operation):
        try:
            operation()
        except ValueError as error:
            mutations.append({"name": name, "status": "REJECTED", "reason": str(error)})
        else:
            raise ValueError("observer trace negative accepted: " + name)

    def edit(name, operation):
        changed = copy.deepcopy(raw)
        operation(changed)
        rejected(name, lambda: trace.analyze(changed, cpus))

    good = next(i for i, p in enumerate(raw["OVERHEAD"]) if p["valid"] == "1")
    edit("missing-probe", lambda r: r["OVERHEAD"].pop())
    edit("duplicate-probe", lambda r: r["OVERHEAD"].append(dict(r["OVERHEAD"][0])))
    edit("invented-probe-validity", lambda r: r["OVERHEAD"][good].update(valid="0"))
    edit("CPU-identity-lost", lambda r: r["OVERHEAD"][good].update(end_cpu=str(cpus)))
    for field in ("switch_after", "sequence_after", "irq_after"):
        edit("changed-" + field, lambda r, key=field: r["OVERHEAD"][good].update(
            {key: str(int(r["OVERHEAD"][good][key]) + 1)}))
    for field in ("conversion_hz", "overhead_max", "series_valid"):
        edit("forged-" + field, lambda r, key=field: r["TIMEBASE"][0].update(
            {key: str(int(r["TIMEBASE"][0][key]) + 1)}))
    rejected("wrong-CPU-population", lambda: trace.analyze(raw, cpus + 1))
    lines = serial.decode().splitlines()
    i = next(i for i, line in enumerate(lines) if line.startswith("[IRQ_LATENCY]"))
    lines[i] = lines[i][:-1] + ("1" if lines[i][-1] == "0" else "0")
    rejected("raw-CRC-corruption", lambda: trace.from_serial("\n".join(lines).encode(), cpus))
    with tempfile.TemporaryDirectory(prefix="observer-trace-controls-") as temporary:
        directory = Path(temporary)
        report = directory / "observer.json"
        csv = directory / "observer.csv"
        report.write_text(json.dumps(positive))
        csv.write_text(trace.trace_csv(positive))
        V.require(trace.verify(serial, cpus, directory) == positive, "trace output positive")
        controls.append("complete-output-replay")
        changed = copy.deepcopy(positive)
        changed["probes"].pop()
        report.write_text(json.dumps(changed))
        rejected("output-population-truncated", lambda: trace.verify(serial, cpus, directory))
        report.write_text(json.dumps(positive))
        csv.write_text("\n".join(csv.read_text().splitlines()[:-1]) + "\n")
        rejected("CSV-population-truncated", lambda: trace.verify(serial, cpus, directory))
    return {"status": "PASS", "positive_controls": controls, "negatives": mutations,
            "serial_sha256": positive["serial_sha256"], "new_qemu_boots": 0,
            "native_calibration_valid": positive["native_calibration_valid"],
            "timing_acceptance": False}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", type=Path)
    parser.add_argument("--cpus", type=int, required=True)
    args = parser.parse_args()
    print(json.dumps(run(args.serial.read_bytes(), args.cpus), sort_keys=True))
