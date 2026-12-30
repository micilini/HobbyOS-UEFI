"""Prepare and audit a bounded host boot; never install, arm or reboot it.

This is environment preparation, not guest timing qualification. The supported
GRUB layout is deliberately narrow: the existing first Ubuntu entry is retained
byte for byte except its title/ID and the three declared Linux arguments.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex


class Rejected(ValueError):
    def __init__(self, reason, details=None):
        super().__init__(reason)
        self.details = details or {}


def require(condition, reason):
    if not condition:
        raise Rejected(reason)


def cpus(text):
    require(bool(re.fullmatch(r"\d+(?:-\d+)?(?:,\d+(?:-\d+)?)*", text)),
            "INVALID_CPU_LIST")
    result = set()
    for item in text.split(","):
        ends = [int(v) for v in item.split("-")]
        first, last = ends[0], ends[-1]
        require(0 <= first <= last <= 4095, "INVALID_CPU_RANGE")
        values = set(range(first, last + 1))
        require(not result & values, "DUPLICATE_CPU")
        result |= values
    return result


def layout(plan, snapshot):
    isolated = cpus(plan["experiment_cpus"])
    housekeeping = cpus(plan["housekeeping_cpus"])
    online = cpus(snapshot["online"])
    require(len(isolated) == plan["guest_cpus"] == 8, "EIGHT_VCPUS_REQUIRED")
    require(not isolated & housekeeping and 0 in housekeeping,
            "HOUSEKEEPING_OVERLAP_OR_MISSING_BOOT_CPU")
    require(isolated | housekeeping == online, "ONLINE_CPU_COVERAGE")
    topology = snapshot["topology"]
    require({row["cpu"] for row in topology} == online and len(topology) == len(online),
            "TOPOLOGY_COVERAGE")
    cores = set()
    for row in topology:
        if row["cpu"] in isolated:
            require(cpus(row["siblings"]) == {row["cpu"]}, "SHARED_SMT_CORE")
            cores.add((row["package"], row["core"]))
    require(len(cores) == 8, "DUPLICATE_PHYSICAL_CORE")
    require(snapshot["kernel_release"] == plan["kernel_release"], "HOST_KERNEL_CHANGED")
    require(snapshot["topology"] == plan["topology"], "HOST_TOPOLOGY_CHANGED")
    for symbol in ("CONFIG_NO_HZ_FULL", "CONFIG_CPU_ISOLATION", "CONFIG_RCU_NOCB_CPU"):
        require(snapshot["config"].get(symbol) == "y", "MISSING_" + symbol)


def arguments(plan):
    isolated, housekeeping = plan["experiment_cpus"], plan["housekeeping_cpus"]
    chosen, other = cpus(isolated), cpus(housekeeping)
    require(len(chosen) == plan["guest_cpus"] == 8, "EIGHT_VCPUS_REQUIRED")
    require(not chosen & other and 0 in other, "HOUSEKEEPING_OVERLAP_OR_MISSING_BOOT_CPU")
    return ["nohz_full=" + isolated, "isolcpus=domain,managed_irq," + isolated,
            "irqaffinity=" + housekeeping]


def render(plan, grub):
    require(re.fullmatch(r"[a-z][a-z0-9-]+", plan["entry_id"]), "INVALID_ENTRY_ID")
    require(re.fullmatch(r"[0-9a-z.-]+", plan["kernel_release"]), "INVALID_KERNEL_RELEASE")
    require('set default="0"' in grub and "save_env next_entry" in grub,
            "UNSUPPORTED_ONCE_ONLY_HEADER")
    require("source ${config_directory}/custom.cfg" in grub or
            "source \"${config_directory}/custom.cfg\"" in grub,
            "CUSTOM_CONFIG_NOT_SOURCED")
    match = re.search(r"(?m)^menuentry 'Ubuntu' [^\n]+\{\n(?P<body>.*?)^}\n", grub, re.S)
    require(match is not None, "UNSUPPORTED_FIRST_ENTRY")
    require(grub.find("\nmenuentry ") == match.start() - 1, "UNEXPECTED_DEFAULT_ENTRY")
    body = match["body"]
    lines = body.splitlines(keepends=True)
    linux = [i for i, line in enumerate(lines) if line.lstrip().startswith("linux\t")]
    initrd = [line for line in lines if line.lstrip().startswith("initrd\t")]
    require(len(linux) == len(initrd) == 1, "AMBIGUOUS_BOOT_PAYLOAD")
    tokens = shlex.split(lines[linux[0]])
    require(tokens[1] == "/boot/vmlinuz-" + plan["kernel_release"], "KERNEL_PATH_MISMATCH")
    require(shlex.split(initrd[0]) == ["initrd", "/boot/initrd.img-" + plan["kernel_release"]],
            "INITRD_PATH_MISMATCH")
    protected = ("nohz", "nohz_full", "isolcpus", "rcu_nocbs", "irqaffinity", "maxcpus", "nosmp")
    require(not any(token.split("=")[0] in protected for token in tokens[2:]),
            "EXISTING_EXPERIMENT_ARGUMENT")
    require("ro" in tokens and sum(t.startswith("root=") for t in tokens) == 1,
            "UNSUPPORTED_ROOT_ARGUMENT")
    lines[linux[0]] = lines[linux[0]].rstrip("\n") + " " + " ".join(arguments(plan)) + "\n"
    title = "Ubuntu - temporary HobbyOS timing environment"
    header = f"menuentry '{title}' --id '{plan['entry_id']}' {{\n"
    return "# Task-owned optional entry; normal default is unchanged.\n" + header + "".join(lines) + "}\n"


def digest(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for data in iter(lambda: stream.read(1048576), b""):
            h.update(data)
    return h.hexdigest()


def snapshot():
    release = os.uname().release
    base = Path("/sys/devices/system/cpu")
    online = (base / "online").read_text().strip()
    config = {}
    for line in Path("/boot/config-" + release).read_text().splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            key, value = line.split("=", 1)
            config[key] = value
    topology = []
    for cpu in sorted(cpus(online)):
        t = base / f"cpu{cpu}" / "topology"
        topology.append({"cpu": cpu, "package": int((t / "physical_package_id").read_text()),
                         "core": int((t / "core_id").read_text()),
                         "siblings": (t / "thread_siblings_list").read_text().strip()})
    return {"kernel_release": release, "online": online, "topology": topology, "config": config,
            "boot_id": Path("/proc/sys/kernel/random/boot_id").read_text().strip(),
            "cmdline": Path("/proc/cmdline").read_text().strip(),
            "nohz_full": (base / "nohz_full").read_text().strip(),
            "isolated": (base / "isolated").read_text().strip(),
            "workqueue_mask": Path("/sys/devices/virtual/workqueue/cpumask").read_text().strip(),
            "default_irq_mask": Path("/proc/irq/default_smp_affinity").read_text().strip()}


def readiness(plan, observed):
    layout(plan, observed)
    require(observed["boot_id"] != plan["preparation_boot_id"], "REBOOT_REQUIRED")
    require(observed["nohz_full"] == plan["experiment_cpus"], "NOHZ_MASK_MISMATCH")
    require(observed["isolated"] == plan["experiment_cpus"], "ISOLATION_MASK_MISMATCH")
    tokens = shlex.split(observed["cmdline"])
    for expected in arguments(plan):
        require([v for v in tokens if v.split("=")[0] == expected.split("=")[0]] == [expected],
                "BOOT_ARGUMENT_MISMATCH")
    housekeeping = cpus(plan["housekeeping_cpus"])
    allowed = sum(1 << c for c in housekeeping)
    for field in ("workqueue_mask", "default_irq_mask"):
        value = int(observed[field].replace(",", ""), 16)
        require(value != 0 and not value & ~allowed, "HOUSEKEEPING_MASK_MISMATCH")
    return {"status": "BOOT_CONFIGURATION_MATCHES", "timing_acceptance": False,
            "vm_admitted": False,
            "remaining": ["owned QMP vCPU placement and capacity proof",
                          "actual IRQ delivery and trace coverage",
                          "unchanged native observer and timing predicates"]}


def assignment(plan, row):
    """Audit actual per-vCPU capacity separately from the default-placement gate.

    No existing timing receipt is rewritten or granted a new execution role.
    This additional predicate is available for a declared placement experiment;
    it cannot turn a rejected native timing run into an accepted one.
    """
    from irq_latency_authority import capacity
    isolated = sorted(cpus(plan["experiment_cpus"]))
    support = sorted(cpus(plan["housekeeping_cpus"]))
    expected_topology = [{"cpu": t["cpu"], "package": int(t["physical_package_id"]),
                          "core": int(t["core_id"]), "siblings": t["thread_siblings_list"]}
                         for t in row["topology"]]
    require(expected_topology == plan["topology"], "PLACEMENT_TOPOLOGY_MISMATCH")
    require(row["guest_cpus"] == len(isolated) == 8, "EIGHT_VCPUS_REQUIRED")
    identity = row["qmp_identity"]
    replies = [entry["receive"] for entry in identity["transcript"]
               if "receive" in entry and "id" in entry["receive"]]
    for name, expected in (("irq-host-query-uuid", {"UUID": identity["uuid"]}),
                           ("irq-host-query-cpus-fast", identity["cpus"])):
        matches = [r for r in replies if r["id"] == name]
        require(len(matches) == 1 and matches[0].get("return") == expected, "RAW_QMP_MISMATCH")
    require(len(row["qemu_processes"]) == 1 and
            row["qemu_processes"][0]["pid"] == row["vm_pid"] == row["observed_pid"],
            "VM_PROCESS_IDENTITY")
    argv = row["qemu_processes"][0]["argv"]
    require(argv.count("-uuid") == 1 and argv[argv.index("-uuid") + 1] == identity["uuid"],
            "VM_UUID_MISMATCH")
    vcpus = identity["cpus"]
    require(len(vcpus) == 8 and {c["cpu-index"] for c in vcpus} == set(range(8)),
            "VCPU_INDEX_COVERAGE")
    tids = {c["thread-id"] for c in vcpus}
    require(len(tids) == 8 and row["vm_pid"] not in tids, "VCPU_TID_COVERAGE")
    threads = row["threads"]
    require(len({t["tid"] for t in threads}) == len(threads) and
            tids | {row["vm_pid"]} <= {t["tid"] for t in threads}, "THREAD_COVERAGE")
    usable, rate = capacity(isolated, row["online"], row["cgroup"])
    require(usable == set(isolated) and rate >= 8, "PLACED_CPU_CAPACITY")
    expected_by_tid = {c["thread-id"]: [isolated[c["cpu-index"]]] for c in vcpus}
    lifetimes = []
    for thread in threads:
        expected = expected_by_tid.get(thread["tid"], support)
        if thread["affinity"] != expected:
            raise Rejected("THREAD_AFFINITY_MISMATCH", {
                "tid":thread["tid"], "expected":expected, "observed":thread["affinity"],
                "role":"vcpu" if thread["tid"] in tids else "support",
                "vm_pid":row["vm_pid"], "vm_id":identity["uuid"],
                "host_boot_id":row["host_boot_id"],
                "stat_begin":thread["stat_begin"], "stat":thread["stat"]})
        require(thread["cgroup"]["proc_cgroup"] == row["cgroup"]["proc_cgroup"],
                "THREAD_CGROUP_MISMATCH")
        granted, quota = capacity(isolated, row["online"], thread["cgroup"])
        require(granted == set(isolated) and quota >= 8, "THREAD_SHARED_CAPACITY")
        stats = []
        for key in ("stat_begin", "stat"):
            raw = thread[key]
            require(int(raw.split(" (", 1)[0]) == thread["tid"], "THREAD_STAT_IDENTITY")
            stats.append(int(raw.rsplit(") ", 1)[1].split()[19]))
        require(stats[0] == stats[1], "THREAD_LIFETIME_CHANGED")
        if thread["tid"] in tids:
            lifetimes.append({"tid": thread["tid"], "start_ticks": stats[0], "cpu": expected[0]})
    return {"status": "HOST_CPU_ASSIGNMENT_PROVED", "vm_id": identity["uuid"],
            "host_boot_id": row["host_boot_id"], "capacity": str(rate),
            "vcpu_lifetimes": sorted(lifetimes, key=lambda t: t["cpu"]),
            "scope": "POINT_OBSERVATION_NOT_CONTINUOUS_RESIDENCY",
            "timing_acceptance": False, "native_default_placement_gate_changed": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("snapshot", "render", "check"))
    parser.add_argument("--plan", type=Path)
    parser.add_argument("--grub", type=Path, default=Path("/boot/grub/grub.cfg"))
    parser.add_argument("--snapshot", type=Path)
    args = parser.parse_args()
    if args.action == "snapshot":
        result = snapshot()
    else:
        require(args.plan is not None, "PLAN_REQUIRED")
        plan = json.loads(args.plan.read_text())
        if args.action == "render":
            print(render(plan, args.grub.read_text()), end="")
            return
        observed = json.loads(args.snapshot.read_text()) if args.snapshot else snapshot()
        try:
            result = readiness(plan, observed)
        except Rejected as error:
            result = {"status": str(error), "timing_acceptance": False, "vm_admitted": False}
        result["observed"] = observed
    print(json.dumps(result, indent=2, sort_keys=True))
    if args.action == "check" and result["status"] != "BOOT_CONFIGURATION_MATCHES":
        raise SystemExit(2)


if __name__ == "__main__":
    main()
