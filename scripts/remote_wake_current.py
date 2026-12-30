"""Per-CPU delivery successor. Preserve every historical contract byte."""
import os
import memory_evidence as E
import reschedule_current as IPI

NAME = 'scheduler-remote-wake'
BASE = '9592702f6d407ad8674064c741ecd88a0b37ce93'
TREE = '4164af5199d05dea4fe189361b577d92ba2540bd'
BRANCH = IPI.BRANCH
FILE = 'scripts/remote-wake-contract.json'
WORKLOAD = 'scripts/remote-wake-workload-spec.json'
PREDECESSOR = IPI.FILE
LOADED_COMMANDS = IPI.LOADED_COMMANDS
LOADED_ITERATIONS = IPI.LOADED_ITERATIONS
LOADED_WORKERS = IPI.LOADED_WORKERS
COMMANDS = ('taskdiag remote-wake', 'taskdiag reschedule-ipi')


def enabled():
    selected = os.environ.get('REMOTE_WAKE_CONTRACT')
    E.require(selected in (None, NAME), 'REMOTE_WAKE_UNKNOWN_CONTRACT')
    E.require(not selected or IPI.enabled(), 'REMOTE_WAKE_REQUIRES_IPI')
    return selected == NAME
