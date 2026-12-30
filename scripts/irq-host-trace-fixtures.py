#!/usr/bin/env python3
"""Raw transport and clock-bracket controls; no VM is created."""
import copy
import json
import irq_host_trace_events as T


def run():
    positives, negatives = [], []
    def line(pid, cpu, tsc, name, body):
        return f"worker-{pid} [{cpu:03d}] d..2. {tsc}: {name}: {body}\n"
    def reject(name, call, reason):
        try:
            call()
        except ValueError as error:
            T.require(str(error) == reason, "WRONG_NEGATIVE:" + name + ":" + str(error))
            negatives.append({"name": name, "reason": reason})
        else:
            raise ValueError("NEGATIVE_ACCEPTED:" + name)
    incoming = line(7, 2, 1000, "sched_switch", "prev_comm=other prev_pid=7 prev_prio=120 prev_state=R ==> next_comm=vcpu next_pid=42 next_prio=120")
    parsed = T.parse(incoming)
    T.require(parsed[0]["pid"] == 7 and parsed[0]["next"] == 42, "INCOMING_CONTEXT")
    positives.append("incoming-switch-under-another-common-pid")
    offset = line(42, 2, 900, "kvm_write_tsc_offset", "vcpu=12 prev=0 next=18446744073709551516")
    entry = line(42, 2, 1100, "kvm_entry", "vcpu 12, rip 0xffffffff80100000 intr_info 0x00000000 error_code 0x00000000")
    exit_line = line(42, 2, 1200, "kvm_exit", "vcpu 12 reason EXTERNAL_INTERRUPT rip 0xffffffff80100004 info1 0x0000000000000000")
    T.require([e["vcpu"] for e in T.parse(offset + entry + exit_line)] == [12,12,12], "APIC_PARSE")
    positives.append("unsigned-offset-and-real-kvm-fields")
    fork = line(40, 1, 100, "sched_process_fork", "comm=parent pid=40 child_comm=child child_pid=41")
    fork += line(41, 3, 200, "sched_process_fork", "comm=child pid=41 child_comm=vcpu child_pid=42")
    T.descendants(T.parse(fork), 40, [42])
    positives.append("pre-exec-descendant-chain-across-cpus")
    stats = {"cpu0":"entries: 0\noverrun: 0\ncommit overrun: 0\ndropped events: 0\n"}
    T.loss_check(stats, stats, [0]); positives.append("complete-zero-loss-statistics")
    rows = [dict(kind="bracket",before_cpu=0,after_cpu=0,before_aux=0,after_aux=0,
                 read_bytes=8,target_cpu=1,begin=100,remote=115,end=120),
            dict(kind="bracket",before_cpu=0,after_cpu=0,before_aux=0,after_aux=0,
                 read_bytes=8,target_cpu=1,begin=200,remote=205,end=220)]
    result = T.brackets(rows, [0,1])
    T.require(result["bounds"][1] == {"source":0,"target":1,"lower":-5,"upper":5}, "CAUSAL_BOUND_INTERSECTION")
    positives.append("independent-causal-bound-intersection")
    c = copy.deepcopy(rows);c.append(dict(rows[0],after_cpu=1))
    T.require(len(T.brackets(c,[0,1])["invalid"])==1,"MIGRATION_NOT_DISCARDED")
    positives.append("migrated-bracket-retained-as-invalid")
    c = copy.deepcopy(rows);c.append(dict(rows[0],before_aux=1,after_aux=1))
    T.require(len(T.brackets(c,[0,1])["invalid"])==1,"AUX_CPU_MISMATCH_NOT_RETAINED")
    positives.append("stable-aux-disagrees-with-getcpu")
    T.unit_scale([], {42}, True); positives.append("constant-tsc-initial-source-path")
    actual = "python3-42 [005] ..... 449745022437356: sys_ioctl(fd: 3, cmd: 0x5401, arg: 0x7ffd41d4fee0)\n"
    actual += "python3-42 [005] ..... 449745022450452: sys_ioctl -> 0xffffffffffffffe7\n"
    decoded = T.parse(actual)
    T.require(decoded[0]["cmd"] == 0x5401 and decoded[1]["return"] == 0xffffffffffffffe7,
              "ACTUAL_SYSCALL_PRINTER")
    positives.append("actual-kernel-syscall-custom-printer")
    small = "qemu-42 [002] ..... 100: sys_ioctl(fd: 3, cmd: 0xae01, arg: 0)\n"
    require_small = T.parse(small)[0]
    T.require(require_small["cmd"] == 0xae01 and require_small["arg"] == 0, "SMALL_SYSCALL_ARGUMENT")
    positives.append("source-verified-small-decimal-syscall-arguments")
    reject("changed-syscall-display",lambda:T.parse(actual.replace("fd: 3", "descriptor: 3")),"UNSUPPORTED_EVENT_DISPLAY")
    reject("decimal-clock",lambda:T.parse(incoming.replace("1000:","1.000:")),"UNSUPPORTED_TRACE_LINE_OR_CLOCK")
    reject("truncated-last-line",lambda:T.parse(incoming[:-1]),"TRUNCATED_TRACE_LINE")
    reject("duplicate-event",lambda:T.parse(incoming+incoming),"DUPLICATE_OR_REVERSED_CPU_EVENT")
    reject("lost-buffer-marker",lambda:T.parse("CPU: 2 [LOST 4 EVENTS]\n"),"TRACE_LOSS_MARKER")
    reject("mismatched-switch-context",lambda:T.parse(incoming.replace("worker-7 ","worker-8 ")),"SCHED_SWITCH_CONTEXT")
    reject("changed-offset-format",lambda:T.parse(offset.replace("next=", "new=")),"EVENT_FORMAT_MISMATCH:kvm_write_tsc_offset")
    reject("undeclared-event",lambda:T.parse(incoming.replace("sched_switch:","other_event:")),"UNDECLARED_EVENT:other_event")
    reject("missing-parent",lambda:T.descendants(T.parse(fork),99,[42]),"MISSING_ANCESTRY_OR_PID_REUSE")
    duplicate = fork + line(41,3,300,"sched_process_fork","comm=child pid=41 child_comm=vcpu child_pid=42")
    reject("pid-reuse",lambda:T.descendants(T.parse(duplicate),40,[42]),"MISSING_ANCESTRY_OR_PID_REUSE")
    reject("missing-cpu-statistics",lambda:T.loss_check(stats,stats,[0,1]),"LOSS_CPU_COVERAGE")
    damaged={"cpu0":stats["cpu0"].replace("overrun: 0","overrun: 1",1)}
    reject("overrun",lambda:T.loss_check(stats,damaged,[0]),"TRACE_BUFFER_LOSS")
    reject("missing-loss-field",lambda:T.loss_check(stats,{"cpu0":"overrun: 0\n"},[0]),"MISSING_LOSS_STATISTIC")
    reject("disconnected-clock-cpu",lambda:T.brackets(rows,[0,1,2]),"DISCONNECTED_CLOCK_BRACKETS")
    bad=copy.deepcopy(rows);bad[1]["remote"]+=100
    reject("contradictory-clock-bracket",lambda:T.brackets(bad,[0,1]),"INCONSISTENT_CLOCK_BRACKETS")
    reject("missing-constant-tsc",lambda:T.unit_scale([],{42},False),"UNPROVEN_INITIAL_TSC_SCALE")
    request=T.parse(line(42,2,100,"sys_enter_ioctl","fd: 0x00000010, cmd: 0x0000aea2, arg: 0x00000001"))
    reject("unproven-scale-change",lambda:T.unit_scale(request,{42},True),"UNPROVEN_TSC_SCALE_CHANGE")
    nested=T.parse(exit_line.replace("EXTERNAL_INTERRUPT", "VMLAUNCH"))
    reject("nested-domain",lambda:T.unit_scale(nested,{42},True),"NESTED_TSC_DOMAIN")
    return {"status":"PASS_RAW_TRACE_FIXTURES","positive_controls":positives,
            "negative_controls":negatives,"new_qemu_boots":0,"timing_acceptance":False}


if __name__ == "__main__":
    print(json.dumps(run(),sort_keys=True))
