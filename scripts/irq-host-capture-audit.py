#!/usr/bin/env python3
"""Replay bounded trace transport failures without promoting them to causality."""
import argparse
from collections import Counter
import gzip
import hashlib
import json
from pathlib import Path
import re
import irq_host_trace_events as T


def read(path):
    return json.loads(path.read_text())


def scan(path):
    digest = hashlib.sha256()
    raw_bytes = 0
    counts, cpus, exits, ports, errors_by_reason = Counter(), Counter(), Counter(), Counter(), Counter()
    bounds, last, offsets = {}, {}, []
    errors = []
    error_count = 0
    with gzip.open(path, "rb") as source:
        for number, raw in enumerate(source, 1):
            digest.update(raw)
            raw_bytes += len(raw)
            try:
                rows = T.parse(raw.decode("ascii"))
                for event in rows:
                    cpu, stamp = event["cpu"], event["tsc"]
                    T.require(cpu not in last or stamp > last[cpu], "DUPLICATE_OR_REVERSED_CPU_EVENT")
                    last[cpu] = stamp
                    bounds.setdefault(str(cpu), [stamp, stamp])[1] = stamp
                    counts[event["kind"]] += 1
                    cpus[cpu] += 1
                    if event["kind"] == "kvm_exit":
                        exits[event["reason"]] += 1
                        if event["reason"] == "IO_INSTRUCTION":
                            match = re.search(r"info1 0x([0-9a-f]+)", event["body"])
                            if match:
                                ports[(int(match[1],16) >> 16) & 0xffff] += 1
                    elif event["kind"] == "kvm_write_tsc_offset":
                        offsets.append(dict(event,line=number,byte_end=raw_bytes))
            except (ValueError, UnicodeError) as error:
                error_count += 1
                errors_by_reason[str(error)] += 1
                if len(errors) < 16:
                    errors.append({"line": number, "reason": str(error), "raw_sha256": hashlib.sha256(raw).hexdigest()})
    return {"compressed_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "raw_sha256": digest.hexdigest(), "raw_bytes": raw_bytes,
        "event_counts": dict(counts), "records_by_cpu": dict(cpus),
        "host_tsc_bounds_by_cpu": bounds, "exit_reasons": dict(exits),
        "io_ports": dict(ports), "offset_events": offsets,
        "decoder_error_count": error_count, "decoder_errors_by_reason": dict(errors_by_reason),
        "first_decoder_errors": errors}


def statistics(before, after, scanned):
    rows = []
    for cpu in sorted(after):
        def fields(value):
            return {k:int(v) for k,v in re.findall(r"^([^:\n]+):\s*(\d+)$", value, re.M)}
        a,b = fields(before[cpu]),fields(after[cpu])
        index = int(cpu[3:])
        losses = {name:b[name]-a[name] for name in ("overrun","commit overrun","dropped events")}
        rows.append({"cpu":index,"losses":losses,"unread":b["entries"],
            "read_events":b["read events"]-a["read events"],
            "decoded_records":scanned["records_by_cpu"].get(index,0)})
    return rows


def audit(capture):
    receipt = read(capture / "capture.json")
    result = {"schema":1,"collector_stop_cause":receipt["stop_cause"],"streams":[],
        "global_configuration_unchanged":receipt["global_configuration_unchanged"],
        "owned_instance_removed":receipt["instance_removed"],
        "causal_attribution":False,"timing_acceptance":False}
    if not receipt["trace_enabled"]:
        return dict(result,status="UNTRACED_CONTROL")
    continuous = scan(capture / "host-trace.txt.gz")
    T.require(continuous["raw_bytes"] == receipt["raw_bytes"], "CONTINUOUS_RAW_BYTES")
    continuous.update(name="continuous",statistics=statistics(read(capture / "stats-before.json"),
        read(capture / "stats-after.json"),continuous))
    result["streams"].append(continuous)
    if receipt.get("windowed_capture"):
        windows=read(capture / "windows.json")
        for row in windows["records"]:
            stream=scan(capture / f'kvm-window-{row["role"]}.txt.gz')
            T.require(stream["raw_bytes"]==row["raw_bytes"],"WINDOW_RAW_BYTES")
            stream.update(name=f'calibration-{row["role"]}',stop_cause=row["stop_cause"],
                statistics=statistics(row["stats_before"],row["stats_after"],stream))
            result["streams"].append(stream)
    result["losses"] = sum(sum(r["losses"].values()) for s in result["streams"] for r in s["statistics"])
    result["raw_records_match_read_events"] = all(r["decoded_records"]==r["read_events"] for s in result["streams"] for r in s["statistics"])
    result["decoder_errors"] = sum(s["decoder_error_count"] for s in result["streams"])
    result["status"] = "BLOCKED_TRACE_COVERAGE" if (receipt["stop_cause"] or result["losses"] or
        result["decoder_errors"] or not result["raw_records_match_read_events"]) else "TRANSPORT_ONLY_NO_CAUSAL_CLAIM"
    return result


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    result=audit(args.capture)
    with args.output.open("x") as stream:
        json.dump(result,stream,sort_keys=True);stream.write("\n")
    print(json.dumps({k:v for k,v in result.items() if k!="streams"}))
