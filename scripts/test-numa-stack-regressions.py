#!/usr/bin/env python3
"""Select the current scheduler adapters for the full existing stack suite."""
import argparse
import json
import os
from pathlib import Path

CONTRACTS=dict(PER_CPU_RUNQUEUE_CONTRACT='cpu-owned-runqueues',TASK_STATE_CONTRACT='task-state-serialization',
    SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT='task-registry-accounting',CPU_TOPOLOGY_CONTRACT='descriptive-cpu-topology',
    TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',LOCK_VALIDATOR_CONTRACT='lock-validation',
    PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption',HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks',
    SCHEDULER_WAKE_CONTRACT='scheduler-wake-publication',RESCHEDULE_IPI_CONTRACT='scheduler-reschedule-ipi',
    REMOTE_WAKE_CONTRACT='scheduler-remote-wake',GLOBAL_CLASS_CONTRACT='scheduler-global-class',
    IDLE_PULL_CONTRACT='scheduler-idle-pull',TASK_LIFECYCLE_CONTRACT='scheduler-task-lifecycle',
    LOAD_BALANCE_CONTRACT='scheduler-load-balancing')
os.environ.update(CONTRACTS)
import per_cpu_evidence as V

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('mode',choices=('run','verify'));p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();n=V.module('stack-guard-host')
    # Full current 2,048-slot geometry: 4 checks per slot plus 136 fixed checks.
    # The historical producer's 32-slot expectation remains its own baseline.
    n.EXPECTED['owners']=n.EXPECTED['owners'].replace('6792','39048')
    # 252 extra window tables, six observed construction checks each.
    n.EXPECTED['tables']=n.EXPECTED['tables'].replace('3738','5250')
    # Eleven extra slot observations per added CPU-stack slot and three per
    # additional window table: 96476 + 8064*11 + 252*3 = 185936.
    n.EXPECTED['runtime']=n.EXPECTED['runtime'].replace('96476','185936')
    if a.mode=='run':n.run(a.output)
    print(json.dumps(n.verify(a.output),sort_keys=True))

if __name__=='__main__':main()
