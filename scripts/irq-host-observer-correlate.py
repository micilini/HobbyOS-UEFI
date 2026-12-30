#!/usr/bin/env python3
"""Bind native guest probes to a complete owned trace, with local-only authority."""
import argparse
from collections import Counter
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import sys
import memory_evidence as E
import irq_host_trace_events as T
import irq_host_local_correlation as C


def read(path):
    return json.loads(path.read_text())


def module(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), Path(__file__).with_name(name + ".py"))
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def stream_coverage(events, before, after, cpus):
    T.loss_check(before, after, cpus)
    counts = Counter(e["cpu"] for e in events)
    for cpu in cpus:
        def field(text, name):
            found = re.search(r"^" + re.escape(name) + r":\s*(\d+)$", text, re.M)
            E.require(found is not None, "missing raw record count")
            return int(found[1])
        E.require(field(after["cpu"+str(cpu)],"read events") - field(before["cpu"+str(cpu)],"read events") == counts[cpu],
                  "raw event stream omits or duplicates kernel records")
        E.require(field(after["cpu"+str(cpu)],"entries") == 0, "owned trace not fully drained")
    return counts


def analyze(native, capture, contract):
    guest = module("irq-latency-observer-trace").from_serial((native / "qemu-serial.log").read_bytes(), 8)
    original = read(native / "result.json")
    boot, launch = read(native / "boot-receipt.json"), read(native / "launch.json")
    candidate = read(native / "candidate.json")
    E.require(E.verify_candidate(candidate, read(native / "build-receipt.json")) == original["candidate_id"],
              "native candidate binding")
    for key in ("vm_id", "boot_id", "candidate_id", "launch_id"):
        E.require(original[key] == boot[key] == launch[key], "native identity: " + key)
    receipt, start = read(capture / "capture.json"), read(capture / "start.json")
    E.require(receipt["trace_enabled"] and receipt["stop_cause"] is None and
              receipt["global_configuration_unchanged"] and receipt["instance_removed"], "incomplete or unsafe capture")
    configuration = read(capture / "configuration.json")
    E.require("[x86-tsc]" in configuration["trace_clock"] and configuration["current_tracer"].strip() == "nop",
              "wrong trace clock/tracer")
    for name, digest in contract["format_sha256"].items():
        E.require(E.sha(capture / "formats" / name / "format") == digest, "trace format contract differs")
    raw = gzip.open(capture / "host-trace.txt.gz", "rt").read()
    E.require(len(raw.encode()) == receipt["raw_bytes"], "raw trace byte count")
    events = T.parse(raw)
    before, after = read(capture / "stats-before.json"), read(capture / "stats-after.json")
    counts = stream_coverage(events,before,after,contract["host_cpus"])
    window_events, window_records = {}, {}
    if receipt.get("windowed_capture"):
        filters = read(capture / "event-filters.json")
        E.require(filters["syscalls/sys_enter_ioctl"].strip() == contract["ioctl_filter"], "unproven configuration filter")
        windows = read(capture / "windows.json")
        E.require(windows["instance_removed"] and len(windows["records"]) == 2, "incomplete calibration windows")
        for row in windows["records"]:
            role = row["role"]
            E.require(role in (0,1) and role not in window_records and
                      row["stop_cause"] == "JOINED_CALIBRATION_REPORT", "incomplete or duplicate window")
            data = gzip.open(capture / f"kvm-window-{role}.txt.gz", "rt").read()
            E.require(len(data.encode()) == row["raw_bytes"], "KVM window raw byte count")
            decoded = T.parse(data)
            E.require(all(e["kind"] in ("kvm_entry","kvm_exit") for e in decoded), "unexpected window event")
            stream_coverage(decoded,row["stats_before"],row["stats_after"],contract["host_cpus"])
            window_events[role], window_records[role] = decoded,row
        E.require(sum(r["raw_bytes"] for r in window_records.values()) == receipt["window_raw_bytes"], "window byte totals")
    identity = read(capture / "qmp-identity.json")
    E.require(identity["vm_id"] == original["vm_id"] and len(identity["cpus"]) == 8, "QMP VM binding")
    cpus = identity["cpus"]
    tids = {r["thread-id"] for r in cpus}
    E.require(len(tids) == len({r["cpu-index"] for r in cpus}) == len({r["apic-id"] for r in cpus}) == 8,
              "ambiguous vCPU identity")
    for row in cpus:
        E.require(int(row["proc-stat"].split("(",1)[0]) == row["thread-id"] and
                  int(row["proc-identity"]["Tgid"]) == boot["pid"], "QMP thread/process binding")
    ancestry = T.descendants(events, start["seed_pid"], {boot["pid"], *tids})
    owned = {start["seed_pid"]}
    changed = True
    while changed:
        changed = False
        for e in events:
            if e["kind"] == "sched_process_fork" and e["parent"] in owned and e["child"] not in owned:
                owned.add(e["child"]); changed = True
    creates = [e for e in events if e["pid"] in owned and e["kind"] == "sys_enter_ioctl" and e["cmd"] == 0xAE01]
    E.require(len(creates) == 1, "initial VM creation not uniquely captured")
    source_ids = [e["arg"] for e in events if e["pid"] in owned and e["kind"] == "sys_enter_ioctl" and e["cmd"] == 0xAE41]
    E.require(sorted(source_ids) == sorted(r["apic-id"] for r in cpus), "initial vCPU creation coverage")
    host = read(native / "host-before.json")
    cpuinfo = host["cpuinfo"]
    flags = re.findall(r"^flags\s*:\s*(.*)$", cpuinfo, re.M)
    scale = T.unit_scale(events, owned, bool(flags) and all("constant_tsc" in f.split() for f in flags))
    all_kvm = events + [e for rows in window_events.values() for e in rows]
    E.require(not any(e["pid"] in tids and e["kind"] == "kvm_exit" and
                      e["reason"].split()[0] in ("RDTSC", "RDTSCP", "VMON", "VMLAUNCH", "VMRESUME", "VMPTRLD") for e in all_kvm), "trapped or nested guest counter")
    serial = (native / "qemu-serial.log").read_text()
    guest_cpus = {int(a): int(b) for a,b in re.findall(r"\[CPU_STATE\]\[READY\] slot=(\d+) apic=(\d+)", serial)}
    E.require(set(guest_cpus) == set(range(8)), "guest slot/APIC coverage")
    by_apic = {r["apic-id"]: r for r in cpus}
    E.require(set(guest_cpus.values()) == set(by_apic), "guest/QMP APIC relation")
    tid_to_apic = {r["thread-id"]: r["apic-id"] for r in cpus}
    coverage = None
    if window_events:
        row = window_records[1]
        state, correlation_events, coverage = C.bounded_window(events,window_events[1],tid_to_apic,
            row["continuous_raw_begin"],row["continuous_raw_end"])
    else:
        state, correlation_events = C.build(events, tid_to_apic), events
    allowance = {r["cpu"]:r["unchanged_allowance_cycles"] for r in guest["cpu_roles"] if r["role"] == 1}
    correlations = []
    for probe in guest["probes"]:
        if not probe["valid"] or probe["role"] != 1 or probe["segments_cycles"]["envelope"] <= allowance[probe["cpu"]]:
            continue
        apic = guest_cpus[probe["cpu"]]
        cpu = by_apic[apic]
        row = C.correlate(probe, allowance[probe["cpu"]], cpu["thread-id"], state, correlation_events)
        row.update(vm_id=original["vm_id"],boot_id=original["boot_id"],candidate_id=original["candidate_id"],
                   guest_slot=probe["cpu"],apic=apic,vcpu_index=cpu["cpu-index"],
                   thread_start_ticks=int(cpu["proc-stat"].rsplit(")",1)[1].split()[19]))
        correlations.append(row)
    statuses = Counter(r["status"] for r in correlations)
    status = ("NOT_REPRODUCED_IN_FINITE_DIAGNOSTIC" if not correlations else
              "CAUSAL_INTERFERENCE_OBSERVED" if statuses["CAUSAL_INTERSECTION"] else
              "BLOCKED_CROSS_DOMAIN_ALIGNMENT" if statuses["INSUFFICIENT_LOCAL_ALIGNMENT"] else
              "UNRESOLVED_WITH_COMPLETE_TRACE")
    files = [native / name for name in ("qemu-serial.log", "boot-receipt.json", "launch.json", "result.json", "host-before.json")]
    files += [capture / name for name in ("host-trace.txt.gz", "capture.json", "configuration.json", "qmp-identity.json", "stats-before.json", "stats-after.json")]
    if window_events:
        files += [capture / name for name in ("windows.json","window-configuration.json","event-filters.json","kvm-window-0.txt.gz","kvm-window-1.txt.gz")]
    return {"schema":1,"status":status,"vm_id":original["vm_id"],"boot_id":original["boot_id"],
        "candidate_id":original["candidate_id"],"native_calibration_valid":guest["native_calibration_valid"],
        "guest_population":guest["population"],"host_event_count":len(events),"host_events_by_cpu":dict(counts),
        "window_event_counts":{str(k):len(v) for k,v in window_events.items()},"window_coverage":coverage,
        "source_hashes":{str(p):E.sha(p) for p in files},"scale_proof":scale,"ancestry":ancestry,
        "host_cpus_by_tid":{str(t):sorted(s) for t,s in state["activity"].items()},
        "post_exceedances":len(correlations),"correlation_statuses":dict(statuses),"correlations":correlations,
        "observer":guest,"timing_acceptance":False,"product_status":"BLOCKED_TIMING_AUTHORITY",
        "limits":["Only single-host-CPU captured thread residency over the complete enlarged calibration window receives causal attribution in this adapter.",
                  "Read-only cross-CPU brackets are retained separately and not extrapolated into live guest authority.",
                  "Marker intervals are not charged as the architectural switch-out duration.",
                  "No original sample, allowance or qualification decision is changed."]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--capture", type=Path, required=True)
    parser.add_argument("--contract", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = analyze(args.native, args.capture, read(args.contract))
    with args.output.open("x") as stream:
        json.dump(result,stream,sort_keys=True);stream.write("\n")
    print(json.dumps({k:v for k,v in result.items() if k not in ("observer","correlations","source_hashes")}))
