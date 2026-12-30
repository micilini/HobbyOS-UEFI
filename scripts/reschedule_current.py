"""Maintainer-approved reschedule notification successor to wake publication."""
import os
import memory_evidence as E

NAME = 'scheduler-reschedule-ipi'
BASE = '5b9e6075ec7f6b6e18c97259ca46242305c6a704'
TREE = 'cd0cd7c801f425d03fbc487faed6b9b6ecbf9e89'
BRANCH = 'feat/smp-concurrency'
FILE = 'scripts/reschedule-ipi-contract.json'
WORKLOAD = 'scripts/reschedule-ipi-workload-spec.json'
PREDECESSOR = 'scripts/scheduler-wake-contract.json'
LOADED_ITERATIONS = 4_000_000
LOADED_WORKERS = 4
LOADED_COMMANDS = ('schedtest ipi-load', 'schedtest ipi-load-status 1',
                   'taskdiag reschedule-ipi', 'schedtest ipi-load-status 1',
                   'schedtest async-wait 1 120000')


def enabled():
    value = os.environ.get('RESCHEDULE_IPI_CONTRACT')
    E.require(value in (None, NAME), 'RESCHEDULE_UNKNOWN_CONTRACT')
    return value == NAME
