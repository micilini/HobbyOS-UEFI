"""Immutable scheduler placement successor of the task lifecycle contract."""
import os

import memory_evidence as E
import task_lifecycle_current as LIFETIME

NAME = 'scheduler-load-balancing'
BASE = 'c9ad7dbb884774e8b4638627bf5e35fb130de1ba'
TREE = '3a9c5bbf4ecafbd28fc3db0127e9570b348f9868'
BRANCH = LIFETIME.BRANCH
FILE = 'scripts/load-balance-contract.json'
WORKLOAD = 'scripts/load-balance-workload-spec.json'
PREDECESSOR = LIFETIME.FILE
IDLE = LIFETIME.IDLE
CLASSES = LIFETIME.CLASSES
REMOTE = LIFETIME.REMOTE
COMMANDS = LIFETIME.COMMANDS
LOADED_COMMANDS = LIFETIME.LOADED_COMMANDS
LOADED_ITERATIONS = LIFETIME.LOADED_ITERATIONS
LOADED_WORKERS = LIFETIME.LOADED_WORKERS
CLASS_COMMANDS = LIFETIME.CLASS_COMMANDS
CLASS_LOADED = LIFETIME.CLASS_LOADED
IDLE_COMMANDS = LIFETIME.IDLE_COMMANDS


def enabled():
    selected = os.environ.get('LOAD_BALANCE_CONTRACT')
    E.require(selected in (None, NAME), 'LOAD_BALANCE_UNKNOWN_CONTRACT')
    E.require(not selected or LIFETIME.enabled(), 'LOAD_BALANCE_REQUIRES_LIFETIME')
    return selected == NAME
