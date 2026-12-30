#!/usr/bin/env python3
"""Causal negative controls for temporary boot preparation, without host writes."""
from copy import deepcopy
import json
import host_tickless_boot as H


def main():
    topology = [{"cpu": c, "package": 0, "core": c, "siblings": str(c)} for c in range(12)]
    plan = {"entry_id": "hobbyos-observer-test", "kernel_release": "7.0.0-28-generic",
            "preparation_boot_id": "before", "experiment_cpus": "4-11",
            "housekeeping_cpus": "0-3", "guest_cpus": 8, "topology": topology}
    observed = {"kernel_release": plan["kernel_release"], "online": "0-11",
                "topology": topology, "boot_id": "after", "nohz_full": "4-11",
                "isolated": "4-11", "config": {k: "y" for k in
                    ("CONFIG_NO_HZ_FULL", "CONFIG_CPU_ISOLATION", "CONFIG_RCU_NOCB_CPU")},
                "cmdline": "quiet " + " ".join(H.arguments(plan)),
                "workqueue_mask": "f", "default_irq_mask": "f"}
    grub = '''set default="0"
save_env next_entry
menuentry 'Ubuntu' --id 'normal' {
\tlinux\t/boot/vmlinuz-7.0.0-28-generic root=UUID=abc ro quiet $vt_handoff
\tinitrd\t/boot/initrd.img-7.0.0-28-generic
}
source ${config_directory}/custom.cfg
'''
    rows = []

    def positive(name, call):
        call()
        rows.append({"case": name, "result": "PASS"})

    def negative(name, reason, call):
        try:
            call()
        except H.Rejected as error:
            assert str(error) == reason, (name, str(error), reason)
            rows.append({"case": name, "rejection": str(error), "result": "PASS"})
        else:
            raise AssertionError((name, "accepted mutation"))

    def check(observed_key, value):
        s = deepcopy(observed)
        s[observed_key] = value
        return H.readiness(plan, s)

    positive("valid layout", lambda: H.layout(plan, observed))
    positive("matching next boot", lambda: H.readiness(plan, observed))
    entry = H.render(plan, grub)
    assert entry.count("nohz_full=4-11") == 1 and "set default" not in entry
    assert entry.count("\tinitrd\t/boot/initrd.img-7.0.0-28-generic") == 1
    positive("render retains original root and initrd", lambda: H.render(plan, grub))
    assert H.readiness(plan, observed)["timing_acceptance"] is False
    assert H.readiness(plan, observed)["vm_admitted"] is False
    positive("configuration never grants timing authority", lambda: None)
    negative("same host boot", "REBOOT_REQUIRED", lambda: check("boot_id", "before"))
    negative("missing adaptive ticks", "NOHZ_MASK_MISMATCH", lambda: check("nohz_full", ""))
    negative("missing scheduling isolation", "ISOLATION_MASK_MISMATCH", lambda: check("isolated", ""))
    negative("different kernel", "HOST_KERNEL_CHANGED", lambda: check("kernel_release", "7.1"))
    negative("offline selected CPU", "ONLINE_CPU_COVERAGE", lambda: check("online", "0-10"))
    negative("workqueue on guest core", "HOUSEKEEPING_MASK_MISMATCH", lambda: check("workqueue_mask", "1f"))
    negative("IRQ defaults on guest core", "HOUSEKEEPING_MASK_MISMATCH", lambda: check("default_irq_mask", "fff"))
    negative("empty workqueue mask", "HOUSEKEEPING_MASK_MISMATCH", lambda: check("workqueue_mask", "0"))
    negative("duplicate contradictory argument", "BOOT_ARGUMENT_MISMATCH",
             lambda: check("cmdline", observed["cmdline"] + " nohz_full=0-3"))
    negative("omitted argument", "BOOT_ARGUMENT_MISMATCH",
             lambda: check("cmdline", observed["cmdline"].replace("irqaffinity=0-3", "")))
    config = dict(observed["config"], CONFIG_NO_HZ_FULL="n")
    negative("unsupported adaptive ticks", "MISSING_CONFIG_NO_HZ_FULL", lambda: check("config", config))
    t = deepcopy(topology); t[4]["siblings"] = "0,4"
    negative("SMT shares housekeeping core", "SHARED_SMT_CORE", lambda: check("topology", t))
    t = deepcopy(topology); t[5]["core"] = 4
    negative("duplicate physical core", "DUPLICATE_PHYSICAL_CORE", lambda: check("topology", t))
    t = deepcopy(topology); t[4]["core"] = 20
    negative("renumbered topology", "HOST_TOPOLOGY_CHANGED", lambda: check("topology", t))
    p = dict(plan, guest_cpus=4)
    negative("CPU reduction", "EIGHT_VCPUS_REQUIRED", lambda: H.arguments(p))
    p = dict(plan, housekeeping_cpus="0-4")
    negative("overlapping CPU sets", "HOUSEKEEPING_OVERLAP_OR_MISSING_BOOT_CPU", lambda: H.arguments(p))
    negative("duplicate CPU syntax", "DUPLICATE_CPU", lambda: H.cpus("0-3,3"))
    negative("reverse range", "INVALID_CPU_RANGE", lambda: H.cpus("7-3"))
    negative("shell syntax injection", "INVALID_CPU_LIST", lambda: H.cpus("4-11;reboot"))
    negative("changed default", "UNSUPPORTED_ONCE_ONLY_HEADER",
             lambda: H.render(plan, grub.replace('set default="0"', 'set default="1"')))
    negative("custom include missing", "CUSTOM_CONFIG_NOT_SOURCED",
             lambda: H.render(plan, grub.replace('source ${config_directory}/custom.cfg', '')))
    negative("wrong kernel path", "KERNEL_PATH_MISMATCH",
             lambda: H.render(plan, grub.replace('vmlinuz-7.0.0', 'vmlinuz-7.1.0')))
    negative("wrong initrd", "INITRD_PATH_MISMATCH",
             lambda: H.render(plan, grub.replace('initrd.img-7.0.0', 'initrd.img-7.1.0')))
    negative("existing host tuning", "EXISTING_EXPERIMENT_ARGUMENT",
             lambda: H.render(plan, grub.replace(' ro quiet', ' ro nohz_full=1 quiet')))
    negative("unsafe entry id", "INVALID_ENTRY_ID",
             lambda: H.render(dict(plan, entry_id="test' { reboot; }"), grub))
    print(json.dumps({"status": "PASS", "positive": 4, "negative": len(rows)-4,
                      "cases": rows, "boot_or_timing_credit": False}, indent=2))


if __name__ == "__main__":
    main()
