"""Strict x86-tsc ftrace text decoding and read-only clock-bracket arithmetic."""
import re


def require(value, reason):
    if not value:
        raise ValueError(reason)


LINE = re.compile(r"^\s*(?P<comm>.+)-(?P<pid>\d+)\s+(?:\(\s*\d+\)\s+)?"
                  r"\[(?P<cpu>\d+)\]\s+(?P<flags>\S+)\s+(?P<tsc>\d+):\s+"
                  r"(?P<display>.*)$")


def parse(text):
    require(not text or text.endswith("\n"), "TRUNCATED_TRACE_LINE")
    events = []
    last = {}
    byte_end = 0
    for line_number, line in enumerate(text.splitlines(), 1):
        byte_end += len(line.encode()) + 1
        if not line or line.startswith("#"):
            continue
        require("LOST" not in line, "TRACE_LOSS_MARKER")
        match = LINE.fullmatch(line)
        require(match is not None, "UNSUPPORTED_TRACE_LINE_OR_CLOCK")
        display = match["display"]
        ordinary = re.fullmatch(r"([a-zA-Z0-9_:]+):\s*(.*)", display)
        syscall = re.fullmatch(r"sys_ioctl\(fd: (0x[0-9a-f]+|[0-9]+), cmd: (0x[0-9a-f]+|[0-9]+), arg: (0x[0-9a-f]+|[0-9]+)\)", display)
        syscall_exit = re.fullmatch(r"sys_ioctl -> (0x[0-9a-f]+)", display)
        if ordinary:
            kind, body = ordinary[1].split(":")[-1], ordinary[2]
        elif syscall:
            # trace_syscalls.c installs a custom textual printer. Its output
            # differs from the event format file's generic print fmt string.
            kind = "sys_enter_ioctl"
            body = "fd: 0x%x, cmd: 0x%x, arg: 0x%x" % tuple(int(syscall[i], 0) for i in (1,2,3))
        elif syscall_exit:
            kind, body = "sys_exit_ioctl", syscall_exit[1]
        else:
            raise ValueError("UNSUPPORTED_EVENT_DISPLAY")
        e = {"line": line_number, "pid": int(match["pid"]), "cpu": int(match["cpu"]),
             "byte_end": byte_end,
             "tsc": int(match["tsc"]), "kind": kind,
             "flags": match["flags"], "body": body, "raw": line}
        require(e["cpu"] not in last or e["tsc"] > last[e["cpu"]], "DUPLICATE_OR_REVERSED_CPU_EVENT")
        last[e["cpu"]] = e["tsc"]
        body = e["body"]
        kind = e["kind"]
        def fields(pattern):
            m = re.fullmatch(pattern, body)
            require(m is not None, "EVENT_FORMAT_MISMATCH:" + kind)
            return m
        if kind == "kvm_write_tsc_offset":
            m = fields(r"vcpu=(\d+) prev=(\d+) next=(\d+)")
            e.update(vcpu=int(m[1]), previous=int(m[2]), next=int(m[3]))
        elif kind in ("kvm_entry", "kvm_exit"):
            m = re.match(r"vcpu (\d+)(?:, rip | reason )", body)
            require(m is not None, "EVENT_FORMAT_MISMATCH:" + kind)
            e["vcpu"] = int(m[1])
            if kind == "kvm_exit":
                e["reason"] = body.split(" reason ", 1)[1].split(" rip ", 1)[0]
        elif kind == "sched_switch":
            m = fields(r"prev_comm=.* prev_pid=(\d+) prev_prio=(-?\d+) prev_state=(\S+) ==> "
                       r"next_comm=.* next_pid=(\d+) next_prio=(-?\d+)")
            e.update(prev=int(m[1]), next=int(m[4]), state=m[3])
            require(e["pid"] == e["prev"], "SCHED_SWITCH_CONTEXT")
        elif kind in ("sched_wakeup", "sched_waking"):
            m = fields(r"comm=.* pid=(\d+) prio=(-?\d+) target_cpu=(\d+)")
            e.update(target=int(m[1]), target_cpu=int(m[3]))
        elif kind == "sched_process_fork":
            m = fields(r"comm=.* pid=(\d+) child_comm=.* child_pid=(\d+)")
            e.update(parent=int(m[1]), child=int(m[2]))
        elif kind in ("sched_process_exit", "sched_process_free"):
            m = fields(r"comm=.* pid=(\d+) prio=(-?\d+)(?: group_dead=(?:true|false))?")
            e["target"] = int(m[1])
        elif kind == "sys_enter_ioctl":
            m = fields(r"fd: 0x([0-9a-f]+), cmd: 0x([0-9a-f]+), arg: 0x([0-9a-f]+)")
            e.update(fd=int(m[1], 16), cmd=int(m[2], 16), arg=int(m[3], 16))
        elif kind == "sys_exit_ioctl":
            m = fields(r"0x([0-9a-f]+)")
            e["return"] = int(m[1], 16)
        elif kind not in ("kvm_track_tsc", "kvm_pvclock_update"):
            raise ValueError("UNDECLARED_EVENT:" + kind)
        events.append(e)
    return events


def loss_check(before, after, cpus):
    expected = {"cpu" + str(cpu) for cpu in cpus}
    require(set(before) == set(after) == expected, "LOSS_CPU_COVERAGE")
    for cpu in expected:
        for text in (before[cpu], after[cpu]):
            fields = dict(re.findall(r"^([^:\n]+):\s*(\S+)", text, re.M))
            for field in ("overrun", "commit overrun", "dropped events"):
                require(field in fields, "MISSING_LOSS_STATISTIC")
                require(fields[field] == "0", "TRACE_BUFFER_LOSS")


def brackets(rows, cpus):
    """Constraints delta[target]-delta[source] in [remote-end, remote-begin].

    Intersecting independent causal constraints is not subtracting an observer
    minimum from guest measurements. This bounds the sampled state only; a
    caller must not silently extend it to an unobserved changing-clock epoch.
    """
    n = len(cpus)
    index = {cpu: i for i, cpu in enumerate(cpus)}
    distance = [[None] * n for _ in cpus]
    for i in range(n):
        distance[i][i] = 0
    admitted = []
    invalid = []
    for r in rows:
        if r["kind"] != "bracket":
            continue
        if (r["read_bytes"] != 8 or r["before_cpu"] != r["after_cpu"] or
                r["before_aux"] != r["after_aux"] or
                (r["before_aux"] & 0xfff) != r["before_cpu"] or
                (r["after_aux"] & 0xfff) != r["after_cpu"] or r["begin"] >= r["end"]):
            invalid.append(r)
            continue
        require(r["before_cpu"] in index and r["target_cpu"] in index, "BRACKET_CPU_COVERAGE")
        i, j = index[r["before_cpu"]], index[r["target_cpu"]]
        lo, hi = r["remote"] - r["end"], r["remote"] - r["begin"]
        for a, b, bound in ((i, j, hi), (j, i, -lo)):
            distance[a][b] = bound if distance[a][b] is None else min(distance[a][b], bound)
        admitted.append(r)
    for k in range(n):
        for i in range(n):
            for j in range(n):
                if distance[i][k] is not None and distance[k][j] is not None:
                    value = distance[i][k] + distance[k][j]
                    distance[i][j] = value if distance[i][j] is None else min(distance[i][j], value)
    require(all(distance[i][i] == 0 for i in range(n)), "INCONSISTENT_CLOCK_BRACKETS")
    require(all(v is not None for row in distance for v in row), "DISCONNECTED_CLOCK_BRACKETS")
    return {"sampled_state_only": True, "admitted": len(admitted), "invalid": invalid,
            "bounds": [{"source": a, "target": b, "lower": -distance[j][i], "upper": distance[i][j]}
                       for i, a in enumerate(cpus) for j, b in enumerate(cpus)]}


def descendants(events, seed, required):
    children = {}
    for e in events:
        if e["kind"] != "sched_process_fork":
            continue
        children.setdefault(e["child"], []).append(e["parent"])
    for tid in required:
        current = tid
        seen = set()
        while current != seed:
            require(current not in seen, "FORK_ANCESTRY_CYCLE")
            seen.add(current)
            require(current in children and len(children[current]) == 1, "MISSING_ANCESTRY_OR_PID_REUSE")
            current = children[current][0]
    return {str(tid): children.get(tid, []) for tid in required}


def unit_scale(events, owned, constant_tsc, native_khz=None):
    require(constant_tsc, "UNPROVEN_INITIAL_TSC_SCALE")
    requests = [e for e in events if e["pid"] in owned and e["kind"] == "sys_enter_ioctl" and e["cmd"] == 0xAEA2]
    if native_khz is None:
        require(all(e["arg"] == 0 for e in requests), "UNPROVEN_TSC_SCALE_CHANGE")
    else:
        require(isinstance(native_khz, int) and native_khz > 0, "INVALID_NATIVE_TSC_FREQUENCY")
        # KVM_SET_TSC_KHZ casts arg to u32. An explicit rate equal to the
        # source-proven host tsc_khz selects the default multiplier too.
        # This branch requires separate host-frequency evidence at the caller.
        require(all((e["arg"] & 0xffffffff) in (0, native_khz) for e in requests),
                "UNPROVEN_TSC_SCALE_CHANGE")
    nested = {"VMON", "VMLAUNCH", "VMRESUME", "VMPTRLD"}
    require(not any(e["pid"] in owned and e["kind"] == "kvm_exit" and
                    e["reason"].split()[0] in nested for e in events), "NESTED_TSC_DOMAIN")
    result = {"numerator": 1, "denominator": 1, "nonzero_frequency_requests": 0,
              "zero_frequency_requests": len(requests),
              "basis": "Version-bound KVM initializes default_tsc_khz from tsc_khz on constant-TSC hosts; zero SET_TSC_KHZ also selects host tsc_khz. Complete owned ancestry capture must cover VM creation."}
    if native_khz is not None:
        result.update(native_khz=native_khz,
            nonzero_frequency_requests=sum(bool(e['arg'] & 0xffffffff) for e in requests),
            zero_frequency_requests=sum(not(e['arg'] & 0xffffffff) for e in requests),
            basis="Version-bound KVM initializes the native rate. Every captured request casts to zero or exactly the proven host tsc_khz; the multiplier remains one. No arbitrary nonzero rate is admitted.")
    return result
