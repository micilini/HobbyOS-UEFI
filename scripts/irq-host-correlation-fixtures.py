#!/usr/bin/env python3
"""Causal contract fixtures; synthetic successes never describe the real host."""
import argparse
import copy
import importlib.util
import json
from pathlib import Path


def model():
    spec = importlib.util.spec_from_file_location(
        "host_correlation_model", Path(__file__).with_name("irq-host-correlation-model.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def base():
    identity = dict(vm_id="synthetic-vm", boot_id="synthetic-boot", candidate_id="synthetic-candidate",
                    pid=40, process_start=700, tid=42, thread_start=777, slot=5, apic=12,
                    vcpu=3, kvm_vcpu_id=12, life_begin=100, life_end=5000)
    common = {key: identity[key] for key in ("vm_id", "boot_id", "candidate_id", "thread_start")}
    common.update(target_tid=42, host_cpu=2)
    events = [
        dict(kind="kvm_exit", timestamp=1110, common_pid=42, vcpu_id=12, reason="EXTERNAL_INTERRUPT"),
        dict(kind="sched_switch", timestamp=1120, common_pid=42, prev_pid=42, next_pid=7, blocked=True),
        dict(kind="sched_wakeup", timestamp=1140, common_pid=7, woken_pid=42),
        dict(kind="sched_switch", timestamp=1250, common_pid=7, prev_pid=7, next_pid=42, blocked=False),
        dict(kind="kvm_entry", timestamp=1290, common_pid=42, vcpu_id=12),
    ]
    return dict(schema=1, kind="SYNTHETIC_CORRELATION_FIXTURE", timing_acceptance=False,
        identity=identity,
        probe_binding={key: identity[key] for key in ("vm_id", "boot_id", "candidate_id", "tid", "thread_start")},
        qmp={"pid":40, "process_start":700, "cpu-index":3, "thread-id":42, "apic-id":12},
        guest_cpu=dict(slot=5, apic=12), cpus=8, pre_maximum=60, probe_key=[1, 20, 2], epoch="first",
        probe=dict(role=1, index=20, probe=2, cpu=5, end_cpu=5, outer_begin=1000,
            inner_begin=1100, inner_end=1200, outer_end=1400, switch_before=3, switch_after=3,
            sequence_before=6, sequence_after=7, irq_before=9, irq_after=10, valid=1),
        bridge=dict(clock="x86-tsc", unit="host-cycles", event_uncertainty=0,
            epochs=[dict(id="first", begin=100, end=2000, tid=42, thread_start=777,
                numerator=1, denominator=1, offset=100, uncertainty=0, host_cpus=[2])]),
        capture=dict(begin=800, end=1500, truncated=False, first_sequence=0, next_sequence=5,
                     losses={"2":dict(overrun=0, dropped=0, commit_overrun=0)}),
        events=[dict(common, **event, sequence=index) for index, event in enumerate(events)])


def resequence(case):
    for index, event in enumerate(case["events"]):
        event["sequence"] = index
    case["capture"]["next_sequence"] = len(case["events"])


def run(output=None):
    M = model(); positives = []; negatives = []

    def positive(name, case, expected):
        report = M.correlate(case)
        for key, value in expected.items():
            M.require(report["correlation"][key] == value, "FIXTURE_EXPECTATION:" + name + ":" + key)
        M.require(report["timing_acceptance"] is False and report["authority"] == "SYNTHETIC_ONLY",
                  "FIXTURE_AUTHORITY")
        positives.append(dict(name=name, input_sha256=M.digest(case), report=report))
        return report

    original = base()
    prior = positive("overlap-is-union", original, dict(
        covered_host_cycles_lower_bound=180, scheduler_proven_overlap=[[1140, 1250]],
        kvm_proven_overlap=[[1110, 1290]], unattributed_host_cycles_upper_bound=120, over_allowance=True))
    M.require(prior["original"]["probe"]["segments_cycles"] == dict(
        leading=100, interior=100, trailing=200, envelope=300, whole_probe=400), "ORIGINAL_SEGMENTS")
    M.require(prior["correlation"]["scheduler_markers"][0]["whole_pair_inside_envelope"],
              "SWITCH_IN_OTHER_COMMON_PID")
    positives.append(dict(name="switch-in-other-common-pid-and-distinct-apic-slot-index", input_sha256=M.digest(original)))
    c = base(); c["events"] = [c["events"][0], c["events"][-1]]; resequence(c)
    positive("kvm-without-task-switch", c, dict(covered_host_cycles_lower_bound=180, scheduler_proven_overlap=[]))
    c = base(); c["events"] = c["events"][1:4]; resequence(c)
    positive("sleep-wake-return", c, dict(covered_host_cycles_lower_bound=110, kvm_proven_overlap=[]))
    c = base(); c["events"].pop(2); c["events"][1]["blocked"] = False; resequence(c)
    positive("switch-markers-do-not-charge-context-switch-overhead", c,
             dict(covered_host_cycles_lower_bound=180, scheduler_proven_overlap=[]))
    c = base(); c["bridge"]["epochs"][0]["host_cpus"] = [2,3]
    c["capture"]["losses"]["3"] = dict(overrun=0, dropped=0, commit_overrun=0)
    for e in c["events"][3:]: e["host_cpu"] = 3
    positive("migration-with-explicit-bridge-coverage", c, dict(migration=[[2,3]], covered_host_cycles_lower_bound=180))
    c = base(); epoch = c["bridge"]["epochs"][0]
    c["bridge"]["epochs"] = [dict(epoch, id="previous", begin=0, end=100, offset=-500, numerator=3),
                               dict(epoch, numerator=2, denominator=1, offset=7)]
    for key in ("outer_begin", "inner_begin", "inner_end", "outer_end"):
        c["probe"][key] = (c["probe"][key]-100)*2+7
    positive("offset-and-scale-selected-by-epoch", c, dict(covered_host_cycles_lower_bound=180))
    c = base(); c["bridge"]["epochs"][0]["uncertainty"] = 10
    c["bridge"]["event_uncertainty"] = 5
    positive("bounded-uncertainty-is-not-subtracted-from-native-probe", c,
             dict(covered_host_cycles_lower_bound=170, unattributed_host_cycles_upper_bound=170))
    c = base(); c["events"] = [c["events"][0],c["events"][-1]]
    c["events"][0]["timestamp"] = 1020; c["events"][1]["timestamp"] = 1080; resequence(c)
    positive("interior-only-event-does-not-explain-envelope", c, dict(covered_host_cycles_lower_bound=0))
    c = base(); c["probe"].update(switch_after=4,valid=0)
    r = M.correlate(c)
    M.require(r["status"] == "ORIGINAL_PROBE_INELIGIBLE" and r["correlation"] is None and
              r["original"]["probe"]["switch_after"] == 4, "INVALID_PROBE_MUST_REMAIN")
    positives.append(dict(name="invalid-original-retained", input_sha256=M.digest(c)))

    def negative(name, edit, expected, verify=False):
        c = base(); edit(c)
        try:
            M.verify(c, prior) if verify else M.correlate(c)
        except ValueError as error:
            M.require(str(error) == expected, "WRONG_REJECTION:" + name + ":" + str(error))
            negatives.append(dict(name=name, reason=str(error), input_sha256=M.digest(c)))
        else:
            raise ValueError("NEGATIVE_ACCEPTED:" + name)

    negative("missing-switch-out", lambda c: c["events"].__delitem__(1), "EVENT_SEQUENCE_GAP_OR_DUPLICATE")
    def missing_out(c):
        c["events"] = [c["events"][0],c["events"][3],c["events"][4]]; resequence(c)
    negative("renumbered-missing-switch-out", missing_out, "MISSING_SWITCH_OUT")
    negative("duplicate-event", lambda c: c["events"].insert(2,copy.deepcopy(c["events"][1])), "EVENT_SEQUENCE_GAP_OR_DUPLICATE")
    negative("truncated-buffer", lambda c: c["capture"].update(truncated=True), "TRACE_TRUNCATED")
    negative("lost-events", lambda c: c["capture"]["losses"]["2"].update(overrun=1), "TRACE_LOSS")
    negative("missing-loss-statistics", lambda c: c["capture"]["losses"].clear(), "LOSS_COVERAGE")
    negative("missing-endpoint-coverage", lambda c: c["capture"].update(begin=950), "TRACE_WINDOW")
    negative("reused-tid", lambda c: c["events"][3].update(thread_start=778), "EVENT_TID_REUSE_OR_WRONG_VCPU")
    negative("wrong-kvm-vcpu", lambda c: c["events"][0].update(vcpu_id=3), "KVM_VCPU_IDENTITY")
    negative("wrong-qmp-thread", lambda c: c["qmp"].update({"thread-id":43}), "QMP_IDENTITY")
    negative("wrong-guest-apic", lambda c: c["guest_cpu"].update(apic=5), "GUEST_APIC_IDENTITY")
    def mismatched_kvm_apic(c):
        c["identity"]["kvm_vcpu_id"] = 3
        for e in c["events"]:
            if "vcpu_id" in e: e["vcpu_id"] = 3
    negative("consistent-kvm-id-still-must-match-guest-apic", mismatched_kvm_apic, "KVM_GUEST_APIC_IDENTITY")
    def late_wake(c):
        c["bridge"]["epochs"][0]["host_cpus"] = [2,3]
        c["capture"]["losses"]["3"] = dict(overrun=0,dropped=0,commit_overrun=0)
        c["events"][2].update(timestamp=1260)
        for e in c["events"][3:]: e["host_cpu"] = 3
    negative("wake-after-return-on-another-cpu", late_wake, "WAKE_RETURN_ORDER")
    negative("uncomparable-clock", lambda c: c["bridge"].update(clock="local"), "INCOMPARABLE_CLOCK")
    negative("unknown-scale", lambda c: c["bridge"]["epochs"][0].update(numerator=0), "INVALID_SCALE")
    negative("unbounded-alignment", lambda c: c["bridge"]["epochs"][0].update(uncertainty=None), "UNBOUNDED_ALIGNMENT")
    negative("uncertainty-wider-than-segment", lambda c: c["bridge"]["epochs"][0].update(uncertainty=60), "ALIGNMENT_WIDER_THAN_SEGMENT")
    negative("unknown-epoch", lambda c: c.update(epoch="absent"), "UNKNOWN_EPOCH")
    negative("probe-crosses-epoch", lambda c: c["bridge"]["epochs"][0].update(end=1200), "EPOCH_COVERAGE")
    negative("epoch-from-reused-thread", lambda c: c["bridge"]["epochs"][0].update(thread_start=778), "EPOCH_LIFETIME")
    negative("migration-without-clock-coverage", lambda c: c["events"][3].update(host_cpu=3), "LOSS_COVERAGE")
    def missing_cpu_bridge(c):
        c["events"][3]["host_cpu"]=3
        c["capture"]["losses"]["3"]=dict(overrun=0,dropped=0,commit_overrun=0)
    negative("migration-clock-bound-missing", missing_cpu_bridge, "HOST_CPU_ALIGNMENT_MISSING")
    negative("mixed-boot-events", lambda c: c["events"][0].update(boot_id="another-boot"), "EVENT_BOOT_IDENTITY")
    negative("mixed-probe-boots", lambda c: c["probe_binding"].update(boot_id="another-boot"), "PROBE_BOOT_IDENTITY")
    negative("mixed-probe-index", lambda c: c["probe"].update(index=21), "PROBE_IDENTITY")
    def unpaired(c):
        c["events"].pop(); resequence(c)
    negative("missing-final-kvm-boundary", unpaired, "UNPAIRED_FINAL_EVENT")
    negative("promote-diagnostic-to-timing", lambda c: c.update(timing_acceptance=True), "AUTHORITY_ESCALATION")
    negative("synthetic-is-not-live-proof", lambda c: c.update(kind="LIVE_CAPTURE"), "LIVE_BRIDGE_NOT_IMPLEMENTED")
    negative("endpoint-change-invalidates-old-attribution", lambda c: c["probe"].update(outer_end=1410), "CORRELATION_CHANGED", True)
    negative("offset-change-invalidates-old-attribution", lambda c: c["bridge"]["epochs"][0].update(offset=101), "CORRELATION_CHANGED", True)
    def change_identity(c):
        c["identity"]["boot_id"]="changed"; c["probe_binding"]["boot_id"]="changed"
        for e in c["events"]: e["boot_id"]="changed"
    negative("identity-change-invalidates-old-attribution", change_identity, "CORRELATION_CHANGED", True)
    result = dict(status="PASS_SYNTHETIC_CONTRACT", positive_controls=positives, negative_controls=negatives,
                  real_host_causality=False, timing_acceptance=False, new_qemu_boots=0)
    if output:
        output.mkdir(exist_ok=False)
        (output/"base.json").write_text(json.dumps(original,indent=2)+"\n")
        (output/"base-report.json").write_text(json.dumps(prior,indent=2)+"\n")
        (output/"result.json").write_text(json.dumps(result,indent=2)+"\n")
    return result


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path)
    args=parser.parse_args(); result=run(args.output)
    print(json.dumps({"status":result["status"], "positives":len(result["positive_controls"]),
        "negatives":len(result["negative_controls"]), "real_host_causality":False,
        "timing_acceptance":False, "new_qemu_boots":0}))
