"""Place only the owned QEMU threads for the declared host experiment.

The guest, quotas, scheduling policy and all other processes remain untouched.
Every mutation is recorded before and after; failure leaves the native runner
responsible for terminating its own VM. Observations never prove continuous
residence or grant timing acceptance.
"""
import hashlib
import json
import os
from pathlib import Path
import time

import host_tickless_boot as B
import irq_latency_host_authority as H


def identity(plan):
    return hashlib.sha256((json.dumps(plan, sort_keys=True, separators=(",", ":")) + "\n").encode()).hexdigest()


def lifetime(raw):
    return int(raw.split(" (", 1)[0]), int(raw.rsplit(") ", 1)[1].split()[19])


def host_configuration():
    row = B.snapshot()
    row["config"] = {k: row["config"][k] for k in
                     ("CONFIG_NO_HZ_FULL", "CONFIG_CPU_ISOLATION", "CONFIG_RCU_NOCB_CPU")}
    return row


def admission(plan, row, config):
    """Measure the declared guest CPU set, not the housekeeping collector mask."""
    from irq_latency_authority import capacity
    B.readiness(plan, config)
    B.require(row['host_boot_id'] == config['boot_id'] and row['vm_pid'] is None and
              not row['qemu_processes'], 'PLACEMENT_PREFLIGHT_HOST_IDENTITY')
    selected = sorted(B.cpus(plan['experiment_cpus']))
    usable, rate = capacity(selected, row['online'], row['cgroup'])
    B.require(usable == set(selected) and rate >= 8, 'PLACEMENT_PREFLIGHT_CAPACITY')
    B.require(row['kvm_open'] == 'PASS', 'PLACEMENT_PREFLIGHT_KVM')
    return {'status':'HOST_ENVIRONMENT_ADMITTED', 'selected_cpus':selected, 'capacity':str(rate),
            'collector_affinity':row['affinity'], 'timing_acceptance':False,
            'scope':'Cgroup allowance for the declared set; actual QMP thread placement still required'}


def owned(pid, vm_id, expected_lifetime=None):
    base = Path("/proc") / str(pid)
    B.require(base.stat().st_uid == os.getuid() != 0, "PLACEMENT_OWNER_REQUIRED")
    argv = [v.decode() for v in (base / "cmdline").read_bytes().split(b"\0") if v]
    B.require(Path(argv[0]).name == "qemu-system-x86_64" and argv.count("-uuid") == 1 and
              argv[argv.index("-uuid") + 1] == vm_id, "PLACEMENT_VM_IDENTITY")
    current = lifetime((base / "stat").read_text())
    B.require(expected_lifetime is None or current == expected_lifetime, "PLACEMENT_VM_RECYCLED")
    return current


def annotate(row, plan, application):
    config = host_configuration()
    B.readiness(plan, config)
    B.require(lifetime(row["process_stat_begin"]) == lifetime(row["process_stat_end"]) ==
              tuple(application["vm_lifetime"]), "PLACEMENT_VM_RECYCLED")
    B.require(row["qmp_identity"]["uuid"] == application["vm_id"], "PLACEMENT_VM_IDENTITY")
    B.assignment(plan, row)
    row.update(placement_changed=True, host_placement={
        "contract": "ISOLATED_HOST_DIAGNOSTIC", "plan_sha256": identity(plan),
        "vm_lifetime": application["vm_lifetime"],
        "applied_monotonic_ns": application["completed_ns"],
        "host_configuration": config})
    return row


def verify_application(plan, application, rows):
    """Bind point observations to the one recorded, owned mutation interval."""
    B.require(application['status'] == 'OWNED_QEMU_ASSIGNMENT_APPLIED' and
              application['timing_acceptance'] is False and
              application['plan_sha256'] == identity(plan), 'PLACEMENT_APPLICATION_IDENTITY')
    B.readiness(plan, application['host_configuration'])
    before, after = application['before'], application['after']
    B.require(application['host_configuration']['boot_id'] == before['host_boot_id'] ==
              after['host_boot_id'] == rows[0]['host_boot_id'], 'PLACEMENT_APPLICATION_HOST_EPOCH')
    B.require(before['qmp_identity']['cpus'] == after['qmp_identity']['cpus'] and
              before['qmp_identity']['uuid'] == after['qmp_identity']['uuid'] == application['vm_id'],
              'PLACEMENT_APPLICATION_VM')
    B.require(lifetime(before['process_stat_begin']) == lifetime(before['process_stat_end']) ==
              tuple(application['vm_lifetime']), 'PLACEMENT_APPLICATION_LIFETIME')
    B.require(before['collection_end_ns'] < application['started_ns'] < application['completed_ns'] <
              after['collection_begin_ns'] and application['completed_ns'] < rows[0]['collection_begin_ns'],
              'PLACEMENT_APPLICATION_CHRONOLOGY')
    expected = {c['thread-id']: [sorted(B.cpus(plan['experiment_cpus']))[c['cpu-index']]]
                for c in before['qmp_identity']['cpus']}
    threads = {t['tid']: t for t in before['threads']}
    B.require(len(threads) == len(before['threads']) == len(application['changes']) and
              {c['tid'] for c in application['changes']} == set(threads), 'PLACEMENT_CHANGE_COVERAGE')
    previous = application['started_ns']
    for change in application['changes']:
        thread = threads[change['tid']]
        target = expected.get(change['tid'], sorted(B.cpus(plan['housekeeping_cpus'])))
        B.require(change['before'] == thread['affinity'] and change['requested'] == change['after'] == target and
                  tuple(change['lifetime']) == lifetime(thread['stat_begin']) == lifetime(thread['stat']),
                  'PLACEMENT_CHANGE_READBACK')
        B.require(previous <= change['started_ns'] < change['finished_ns'] <= application['completed_ns'],
                  'PLACEMENT_CHANGE_CHRONOLOGY')
        previous = change['finished_ns']
    baseline = B.assignment(plan, after)
    for row in rows:
        B.require(B.assignment(plan, row) == baseline and
                  row['host_placement']['applied_monotonic_ns'] == application['completed_ns'] and
                  row['host_placement']['plan_sha256'] == identity(plan) and
                  row['host_placement']['vm_lifetime'] == application['vm_lifetime'],
                  'PLACEMENT_OBSERVATION_BINDING')
    return {'status': 'PASS', 'changes': len(application['changes']),
            'scope': 'OWNED_QEMU_THREADS_ONLY', 'timing_acceptance': False}


def apply(plan, pid, vm_id, output):
    """One bounded assignment, never an affinity retry or global host change."""
    output = Path(output)
    B.require(not output.exists(), "PLACEMENT_RECEIPT_EXISTS")
    config = host_configuration()
    B.readiness(plan, config)
    vm_lifetime = owned(pid, vm_id)
    before = H.snapshot(8, pid, allow_transient_auxiliary=True)
    B.require(before["qmp_identity"]["uuid"] == vm_id, "PLACEMENT_VM_IDENTITY")
    cpus = before["qmp_identity"]["cpus"]
    B.require(len(cpus) == 8 and {c["cpu-index"] for c in cpus} == set(range(8)) and
              len({c["thread-id"] for c in cpus}) == 8, "PLACEMENT_VCPU_INVENTORY")
    chosen = sorted(B.cpus(plan["experiment_cpus"]))
    support = sorted(B.cpus(plan["housekeeping_cpus"]))
    assignments = {c["thread-id"]: [chosen[c["cpu-index"]]] for c in cpus}
    # Main/support threads move first. Future support workers normally inherit
    # the main thread's mask; each later snapshot rejects a contrary observation.
    threads = sorted(before["threads"], key=lambda t: (t["tid"] in assignments, t["tid"]))
    receipt = {"schema": 1, "vm_id": vm_id, "vm_lifetime": list(vm_lifetime),
               "plan_sha256": identity(plan), "host_configuration": config,
               "before": before, "changes": [], "started_ns": time.monotonic_ns(),
               "timing_acceptance": False, "status": "APPLYING"}
    with output.with_suffix('.initial.json').open('x') as stream:
        json.dump(receipt, stream, indent=2)
        stream.write('\n'); stream.flush(); os.fsync(stream.fileno())

    def journal(kind, change):
        with output.with_suffix('.journal.jsonl').open('a') as stream:
            stream.write(json.dumps({'kind': kind, **change}, sort_keys=True) + '\n')
            stream.flush(); os.fsync(stream.fileno())

    try:
        for thread in threads:
            owned(pid, vm_id, vm_lifetime)
            tid = thread["tid"]
            base = Path("/proc") / str(pid) / "task" / str(tid)
            current = lifetime((base / "stat").read_text())
            B.require(current == lifetime(thread["stat"]) == lifetime(thread["stat_begin"]),
                      "PLACEMENT_THREAD_RECYCLED")
            status = dict(line.split(":", 1) for line in (base / "status").read_text().splitlines() if ":" in line)
            B.require(int(status["Tgid"]) == pid and base.stat().st_uid == os.getuid(),
                      "PLACEMENT_THREAD_OWNER")
            target = assignments.get(tid, support)
            old = sorted(os.sched_getaffinity(tid))
            policy, priority = os.sched_getscheduler(tid), os.getpriority(os.PRIO_PROCESS, tid)
            change = {"tid": tid, "lifetime": list(current), "before": old, "requested": target,
                      "policy": policy, "nice": priority, "started_ns": time.monotonic_ns()}
            receipt["changes"].append(change)
            journal('INTENT', change)
            os.sched_setaffinity(tid, target)
            change.update(after=sorted(os.sched_getaffinity(tid)), finished_ns=time.monotonic_ns())
            journal('READBACK', change)
            B.require(change["after"] == target and lifetime((base / "stat").read_text()) == current,
                      "PLACEMENT_READBACK")
            B.require(os.sched_getscheduler(tid) == policy and os.getpriority(os.PRIO_PROCESS, tid) == priority,
                      "PLACEMENT_POLICY_CHANGED")
        receipt["completed_ns"] = time.monotonic_ns()
        after = H.snapshot(8, pid, allow_transient_auxiliary=True)
        receipt["after"] = annotate(after, plan, receipt)
        receipt["status"] = "OWNED_QEMU_ASSIGNMENT_APPLIED"
        return receipt
    except BaseException as error:
        receipt.update(status="PLACEMENT_FAILED", error=repr(error),
                       cleanup_owner="Native runner terminates only its own VM")
        raise
    finally:
        with output.open("x") as stream:
            json.dump(receipt, stream, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
